#include "unity.h"
#include "lexer/lexer.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "stb_ds.h"

#include <string.h>

/* ── Module-level fixtures ───────────────────────────────────────────────── */

static Iron_Arena   arena;
static Iron_DiagList diags;

void setUp(void) {
    arena = iron_arena_create(8192);
    diags = iron_diaglist_create();
}

void tearDown(void) {
    iron_arena_free(&arena);
    iron_diaglist_free(&diags);
}

/* ── Helper ──────────────────────────────────────────────────────────────── */

static Iron_Token *lex(const char *src) {
    Iron_Lexer l = iron_lexer_create(src, "test.iron", &arena, &diags);
    return iron_lex_all(&l);
}

/* ── File markers ────────────────────────────────────────────────────────── */

/* The filename of the first identifier token spelled `name`; "?" if none. */
static const char *file_of(Iron_Token *toks, const char *name) {
    for (int i = 0; toks[i].kind != IRON_TOK_EOF; i++) {
        if (toks[i].kind == IRON_TOK_IDENTIFIER && strcmp(toks[i].value, name) == 0)
            return toks[i].filename ? toks[i].filename : "?";
    }
    return "?";
}

static uint32_t line_of(Iron_Token *toks, const char *name) {
    for (int i = 0; toks[i].kind != IRON_TOK_EOF; i++) {
        if (toks[i].kind == IRON_TOK_IDENTIFIER && strcmp(toks[i].value, name) == 0)
            return toks[i].line;
    }
    return 0;
}

/* `src` with every "@@" replaced by the comment introducer `intro`: the
 * marker tests run once per comment form. Arena-allocated. */
static const char *with_intro(const char *src, const char *intro) {
    size_t il = strlen(intro), n = 0;
    for (const char *c = src; *c; c++) n += (c[0] == '@' && c[1] == '@') ? (c++, il) : 1;
    char *out = (char *)iron_arena_alloc(&arena, n + 1, 1);
    size_t w = 0;
    for (const char *c = src; *c; c++) {
        if (c[0] == '@' && c[1] == '@') { memcpy(out + w, intro, il); w += il; c++; }
        else out[w++] = *c;
    }
    out[w] = '\0';
    return out;
}

static const char *const k_comment_forms[] = { "//", "--" };
#define FOR_EACH_COMMENT_FORM(intro) \
    for (size_t form_i = 0; form_i < 2; form_i++) \
        for (const char *intro = k_comment_forms[form_i]; intro; intro = NULL)

/* In user source an `@file:` comment is a comment: nothing after it is
 * retagged or renumbered, in any of the marker's spellings. */
void test_file_marker_is_plain_comment_in_user_source(void) {
    FOR_EACH_COMMENT_FORM(intro) {
        Iron_Token *toks = lex(with_intro(
            "val a = 1\n"
            "@@ @file: other.iron\n"
            "val b = 2\n"
            "@@ @file: \"quoted name.iron\" @line: 40\n"
            "val c = 3\n"
            "val d = 4 @@ @file: trailing.iron @line: 7 @lines: 1\n"
            "val e = 5\n", intro));
        TEST_ASSERT_EQUAL_STRING("test.iron", file_of(toks, "a"));
        TEST_ASSERT_EQUAL_STRING("test.iron", file_of(toks, "b"));
        TEST_ASSERT_EQUAL_STRING("test.iron", file_of(toks, "c"));
        TEST_ASSERT_EQUAL_STRING("test.iron", file_of(toks, "e"));
        TEST_ASSERT_EQUAL_UINT32(3, line_of(toks, "b"));
        TEST_ASSERT_EQUAL_UINT32(5, line_of(toks, "c"));
        TEST_ASSERT_EQUAL_UINT32(7, line_of(toks, "e"));
        TEST_ASSERT_EQUAL_INT(0, diags.error_count);
        arrfree(toks);
    }
}

/* Multi-file test mode: the harness's markers retag what follows them. */
void test_file_marker_honored_in_multi_file_test_mode(void) {
    FOR_EACH_COMMENT_FORM(intro) {
        iron_file_markers_set_test_mode(true);
        Iron_Token *toks = lex(with_intro(
            "@@ @file: lib.iron\n"
            "val a = 1\n"
            "@@ @file: \"my main.iron\" @line: 1\n"
            "val b = 2\n", intro));
        iron_file_markers_set_test_mode(false);
        TEST_ASSERT_EQUAL_STRING("lib.iron", file_of(toks, "a"));
        TEST_ASSERT_EQUAL_UINT32(2, line_of(toks, "a"));
        TEST_ASSERT_EQUAL_STRING("my main.iron", file_of(toks, "b"));
        TEST_ASSERT_EQUAL_UINT32(1, line_of(toks, "b"));
        arrfree(toks);
    }
}

/* The compiler's prelude: markers above the user's first line are honored,
 * the same text in the user's source is not. */
void test_file_marker_honored_only_in_the_prelude(void) {
    FOR_EACH_COMMENT_FORM(intro) {
        const char *src = with_intro(
            "@@ @file: \"stdlib/x.iron\" @line: 1\n"   /* 1 */
            "val a = 1\n"                              /* 2 */
            "@@ @file: \"test.iron\" @line: 1\n"       /* 3: the user's file */
            "@@ @file: \"evil.iron\" @line: 90\n"      /* 4: user line 1 */
            "val b = 2\n", intro);                             /* 5: user line 2 */
        Iron_Lexer l = iron_lexer_create(src, "test.iron", &arena, &diags);
        iron_lexer_set_user_start_line(&l, 4);
        Iron_Token *toks = iron_lex_all(&l);
        TEST_ASSERT_EQUAL_STRING("stdlib/x.iron", file_of(toks, "a"));
        TEST_ASSERT_EQUAL_STRING("test.iron", file_of(toks, "b"));
        TEST_ASSERT_EQUAL_UINT32(2, line_of(toks, "b"));
        arrfree(toks);
    }
}

/* A source packed by `iron`: a marker is honored between files only. Each
 * gives the length of its file, and a marker inside a file is a comment. */
void test_file_marker_in_packed_source_honored_between_files(void) {
    FOR_EACH_COMMENT_FORM(intro) {
        const char *src = with_intro(
            "@@ project: pkg\n"                                   /* 1 */
            "@@ @file: \"src/a.iron\" @line: 1 @lines: 3\n"       /* 2 */
            "val a = 1\n"                                         /* 3 */
            "@@ @file: \"src/evil.iron\" @line: 50 @lines: 0\n"   /* 4: in a.iron */
            "val a2 = 1\n"                                        /* 5 */
            "@@ @file: \"src/b.iron\" @line: 1 @lines: 2\n"       /* 6 */
            "val b = 2\n"                                         /* 7 */
            "\n"                                                  /* 8 */
            "@@ @file: \"src/c.iron\" @line: 1\n"                 /* 9: to the end */
            "val c = 3\n"                                         /* 10 */
            "@@ @file: \"src/evil.iron\" @line: 1 @lines: 1\n"    /* 11: in c.iron */
            "val c2 = 3\n", intro);                                       /* 12 */
        iron_file_markers_set_packed_source(true);
        Iron_Lexer l = iron_lexer_create(src, "combined.iron", &arena, &diags);
        iron_lexer_set_user_start_line(&l, 1);
        Iron_Token *toks = iron_lex_all(&l);
        /* Only a lexer over the compile buffer reads a packed source. */
        Iron_Lexer plain = iron_lexer_create(src, "combined.iron", &arena, &diags);
        Iron_Token *plain_toks = iron_lex_all(&plain);
        iron_file_markers_set_packed_source(false);

        TEST_ASSERT_EQUAL_STRING("src/a.iron", file_of(toks, "a"));
        TEST_ASSERT_EQUAL_STRING("src/a.iron", file_of(toks, "a2"));
        TEST_ASSERT_EQUAL_UINT32(3, line_of(toks, "a2"));
        TEST_ASSERT_EQUAL_STRING("src/b.iron", file_of(toks, "b"));
        TEST_ASSERT_EQUAL_UINT32(1, line_of(toks, "b"));
        TEST_ASSERT_EQUAL_STRING("src/c.iron", file_of(toks, "c"));
        TEST_ASSERT_EQUAL_STRING("src/c.iron", file_of(toks, "c2"));
        TEST_ASSERT_EQUAL_UINT32(3, line_of(toks, "c2"));
        TEST_ASSERT_EQUAL_STRING("combined.iron", file_of(plain_toks, "c2"));
        arrfree(toks);
        arrfree(plain_toks);

        /* Without --packed-source the same text is one file. */
        Iron_Lexer l2 = iron_lexer_create(src, "combined.iron", &arena, &diags);
        iron_lexer_set_user_start_line(&l2, 1);
        Iron_Token *toks2 = iron_lex_all(&l2);
        TEST_ASSERT_EQUAL_STRING("combined.iron", file_of(toks2, "b"));
        TEST_ASSERT_EQUAL_UINT32(7, line_of(toks2, "b"));
        arrfree(toks2);
    }
}

/* The prelude's marker for the user's file can say the source under it is
 * a packed one (the language server packs a package this way, with no
 * process wide flag). */
void test_file_marker_prelude_declares_packed_source(void) {
    FOR_EACH_COMMENT_FORM(intro) {
        const char *src = with_intro(
            "@@ @file: \"stdlib/x.iron\" @line: 1\n"          /* 1 */
            "val a = 1\n"                                      /* 2 */
            "@@ @file: \"test.iron\" @line: 1 @packed\n"       /* 3 */
            "@@ @file: \"lib.iron\" @line: 1 @lines: 2\n"      /* 4 */
            "@@ @file: \"evil.iron\" @line: 1\n"               /* 5: in lib.iron */
            "val b = 2\n"                                      /* 6 */
            "@@ @file: \"test.iron\" @line: 1\n"               /* 7 */
            "val c = 3\n"                                      /* 8 */
            "@@ @file: \"evil.iron\" @line: 1\n"               /* 9: in test.iron */
            "val d = 4\n", intro);                                     /* 10 */
        Iron_Lexer l = iron_lexer_create(src, "test.iron", &arena, &diags);
        iron_lexer_set_user_start_line(&l, 4);
        Iron_Token *toks = iron_lex_all(&l);
        TEST_ASSERT_EQUAL_STRING("lib.iron", file_of(toks, "b"));
        TEST_ASSERT_EQUAL_UINT32(2, line_of(toks, "b"));
        TEST_ASSERT_EQUAL_STRING("test.iron", file_of(toks, "c"));
        TEST_ASSERT_EQUAL_STRING("test.iron", file_of(toks, "d"));
        TEST_ASSERT_EQUAL_UINT32(3, line_of(toks, "d"));
        arrfree(toks);

        /* Said in the user's source, `@packed` is part of a comment. */
        Iron_Lexer l2 = iron_lexer_create(src, "test.iron", &arena, &diags);
        iron_lexer_set_user_start_line(&l2, 3);
        Iron_Token *toks2 = iron_lex_all(&l2);
        TEST_ASSERT_EQUAL_STRING("stdlib/x.iron", file_of(toks2, "b"));
        arrfree(toks2);
    }
}

/* The marker is the comment's text, whatever introduces the comment. */
void test_file_marker_parse_keys_on_comment_text(void) {
    Iron_FileMarker m;
    TEST_ASSERT_EQUAL_size_t(2, iron_comment_intro_len("-- x", 4));
    TEST_ASSERT_EQUAL_size_t(2, iron_comment_intro_len("// x", 4));
    TEST_ASSERT_EQUAL_size_t(0, iron_comment_intro_len("/// doc", 7));
    TEST_ASSERT_EQUAL_size_t(0, iron_comment_intro_len("- x", 3));

    const char *t = " @file: \"a b.iron\" @line: 12 @lines: 34";
    TEST_ASSERT_TRUE(iron_file_marker_parse(t, strlen(t), &m));
    TEST_ASSERT_EQUAL_size_t(8, m.name_len);
    TEST_ASSERT_EQUAL_INT(0, strncmp(m.name, "a b.iron", 8));
    TEST_ASSERT_EQUAL_UINT32(12, m.line_reset);
    TEST_ASSERT_TRUE(m.has_lines);
    TEST_ASSERT_EQUAL_UINT32(34, m.lines);
    TEST_ASSERT_FALSE(m.packed);
    t = "@file: a.iron @line: 1 @packed";
    TEST_ASSERT_TRUE(iron_file_marker_parse(t, strlen(t), &m));
    TEST_ASSERT_TRUE(m.packed);
    t = "@file: a.iron @packedx";
    TEST_ASSERT_TRUE(iron_file_marker_parse(t, strlen(t), &m));
    TEST_ASSERT_FALSE(m.packed);

    t = "@file:lib.iron";
    TEST_ASSERT_TRUE(iron_file_marker_parse(t, strlen(t), &m));
    TEST_ASSERT_EQUAL_size_t(8, m.name_len);
    TEST_ASSERT_EQUAL_UINT32(0, m.line_reset);
    TEST_ASSERT_FALSE(m.has_lines);

    t = " see @file: lib.iron";
    TEST_ASSERT_FALSE(iron_file_marker_parse(t, strlen(t), &m));
    t = " @file: \"unterminated";
    TEST_ASSERT_FALSE(iron_file_marker_parse(t, strlen(t), &m));
    t = " @file:";
    TEST_ASSERT_FALSE(iron_file_marker_parse(t, strlen(t), &m));
}

/* ── Keyword tests ───────────────────────────────────────────────────────── */

void test_keyword_val(void) {
    Iron_Token *toks = lex("val");
    TEST_ASSERT_EQUAL(IRON_TOK_VAL, toks[0].kind);
    arrfree(toks);
}

void test_keyword_func(void) {
    Iron_Token *toks = lex("func");
    TEST_ASSERT_EQUAL(IRON_TOK_FUNC, toks[0].kind);
    arrfree(toks);
}

/* Phase 16: renamed from test_all_37_keywords to test_all_keywords so future
 * keyword additions do not require a function rename. Count assertion updated
 * from 37 to 49 (44 pre-v4 keywords + 5 new v4 keywords: copy, drop, nocopy,
 * unchecked, weak). */
void test_all_keywords(void) {
    typedef struct { const char *word; Iron_TokenKind kind; } KW;
    KW cases[] = {
        { "and",        IRON_TOK_AND        },
        { "await",      IRON_TOK_AWAIT      },
        { "comptime",   IRON_TOK_COMPTIME   },
        { "copy",       IRON_TOK_COPY       },  /* Phase 16: v4 */
        { "defer",      IRON_TOK_DEFER      },
        { "drop",       IRON_TOK_DROP       },  /* Phase 16: v4 */
        { "elif",       IRON_TOK_ELIF       },
        { "else",       IRON_TOK_ELSE       },
        { "enum",       IRON_TOK_ENUM       },
        { "extends",    IRON_TOK_EXTENDS    },
        { "false",      IRON_TOK_FALSE      },
        { "for",        IRON_TOK_FOR        },
        { "free",       IRON_TOK_FREE       },
        { "func",       IRON_TOK_FUNC       },
        { "heap",       IRON_TOK_HEAP       },
        { "if",         IRON_TOK_IF         },
        { "impl",       IRON_TOK_IMPL       },
        { "import",     IRON_TOK_IMPORT     },
        { "in",         IRON_TOK_IN         },
        { "interface",  IRON_TOK_INTERFACE  },
        { "is",         IRON_TOK_IS         },
        { "leak",       IRON_TOK_LEAK       },
        { "match",      IRON_TOK_MATCH      },
        { "threadsafe", IRON_TOK_THREADSAFE },
        { "nocopy",     IRON_TOK_NOCOPY     },  /* Phase 16: v4 */
        { "not",        IRON_TOK_NOT        },
        { "null",       IRON_TOK_NULL_KW    },
        { "object",     IRON_TOK_OBJECT     },
        { "or",         IRON_TOK_OR         },
        { "parallel",   IRON_TOK_PARALLEL   },
        { "pool",       IRON_TOK_POOL       },
        { "private",    IRON_TOK_PRIVATE    },
        { "shared",     IRON_TOK_SHARED     },
        { "readonly",   IRON_TOK_READONLY   },
        { "return",     IRON_TOK_RETURN     },
        { "self",       IRON_TOK_SELF       },
        { "spawn",      IRON_TOK_SPAWN      },
        { "static",     IRON_TOK_STATIC     },
        { "super",      IRON_TOK_SUPER      },
        { "true",       IRON_TOK_TRUE       },
        { "unchecked",  IRON_TOK_UNCHECKED  },  /* Phase 16: v4 */
        { "val",        IRON_TOK_VAL        },
        { "var",        IRON_TOK_VAR        },
        { "weak",       IRON_TOK_WEAK       },  /* Phase 16: v4 */
        { "while",      IRON_TOK_WHILE      },
    };
    int count = (int)(sizeof(cases) / sizeof(cases[0]));
    TEST_ASSERT_EQUAL_INT(45, count);

    for (int i = 0; i < count; i++) {
        Iron_Arena   a = iron_arena_create(4096);
        Iron_DiagList d = iron_diaglist_create();
        Iron_Lexer l = iron_lexer_create(cases[i].word, "test.iron", &a, &d);
        Iron_Token *toks = iron_lex_all(&l);
        TEST_ASSERT_EQUAL_MESSAGE(cases[i].kind, toks[0].kind, cases[i].word);
        arrfree(toks);
        iron_arena_free(&a);
        iron_diaglist_free(&d);
    }
}

void test_identifier_not_keyword(void) {
    Iron_Token *toks = lex("value");
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("value", toks[0].value);
    arrfree(toks);
}

/* ── Phase 83 ACCESS-02 / ACCESS-07: `pub` keyword + non-keywords ────────── */
/* Phase 83 introduces `pub` as the sole visibility-opt-in keyword.
 * `priv` and `public` must remain plain identifiers (ACCESS-07 guard:
 * `priv` is NOT a keyword in v3.0; the v2.2 `private` keyword is preserved
 * through Phase 83 and may be removed in Phase 88). */

void test_lexer_pub_keyword(void) {
    Iron_Token *toks = lex("pub");
    TEST_ASSERT_EQUAL(IRON_TOK_PUB, toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_EOF, toks[1].kind);
    arrfree(toks);
}

void test_lexer_priv_not_keyword(void) {
    /* ACCESS-07 guard: `priv` is NOT a keyword in v3.0 — only `pub` opts in. */
    Iron_Token *toks = lex("priv");
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("priv", toks[0].value);
    arrfree(toks);
}

void test_lexer_public_not_keyword(void) {
    /* Only `pub` is the keyword; `public` is a plain identifier. */
    Iron_Token *toks = lex("public");
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("public", toks[0].value);
    arrfree(toks);
}

void test_lexer_private_still_keyword(void) {
    /* v2.2 `private` keyword preserved through Phase 83 for pure-superset
     * guard; Phase 88 may remove it. */
    Iron_Token *toks = lex("private");
    TEST_ASSERT_EQUAL(IRON_TOK_PRIVATE, toks[0].kind);
    arrfree(toks);
}

void test_lexer_pub_kind_str(void) {
    TEST_ASSERT_EQUAL_STRING("IRON_TOK_PUB", iron_token_kind_str(IRON_TOK_PUB));
}

/* ── Phase 84 MUTTIER-01: `readonly` + `pure` keyword tokens ─────────────── */
/* Phase 84 introduces two new modifier keywords on object-block methods.
 * `readonly` forbids self-field writes; `pure` is readonly plus no-I/O and
 * no-mutable-global. Both are keywords: lexing them on their own must yield
 * IRON_TOK_READONLY / IRON_TOK_PURE, never IRON_TOK_IDENTIFIER. Plan 84-02
 * consumes the AST flags wired up here to fire tier-violation diagnostics. */

void test_lexer_readonly_keyword(void) {
    Iron_Token *toks = lex("readonly");
    TEST_ASSERT_EQUAL(IRON_TOK_READONLY, toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_EOF, toks[1].kind);
    arrfree(toks);
}

void test_lexer_pure_keyword(void) {
    Iron_Token *toks = lex("pure");
    TEST_ASSERT_EQUAL(IRON_TOK_PURE, toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_EOF, toks[1].kind);
    arrfree(toks);
}

void test_lexer_readonly_kind_str(void) {
    TEST_ASSERT_EQUAL_STRING("IRON_TOK_READONLY",
                             iron_token_kind_str(IRON_TOK_READONLY));
}

void test_lexer_pure_kind_str(void) {
    TEST_ASSERT_EQUAL_STRING("IRON_TOK_PURE",
                             iron_token_kind_str(IRON_TOK_PURE));
}

/* ── Phase 85 INIT-03: `init` keyword token ──────────────────────────────── */
/* Phase 85 introduces `init` as the mandatory-construction keyword inside
 * object blocks. Lexing `init` on its own MUST yield IRON_TOK_INIT, never
 * IRON_TOK_IDENTIFIER. The parser (Task 2) consumes IRON_TOK_INIT inside
 * `iron_parse_object_decl` to build MethodDecls with is_init=true. The
 * `init_in_val_position_still_keyword` guard prevents the keyword from
 * degrading to an identifier in token contexts where the parser would
 * otherwise accept `val init = 1` as a legal declaration. */

void test_lexer_init_keyword(void) {
    Iron_Token *toks = lex("init");
    TEST_ASSERT_EQUAL(IRON_TOK_INIT, toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_EOF, toks[1].kind);
    arrfree(toks);
}

void test_lexer_init_kind_str(void) {
    TEST_ASSERT_EQUAL_STRING("IRON_TOK_INIT",
                             iron_token_kind_str(IRON_TOK_INIT));
}

void test_lexer_init_in_val_position_still_keyword(void) {
    /* `val init = 1` must lex as [VAL, INIT, ASSIGN, INTEGER] so the parser
     * rejects `init` as an identifier in a val/var/func name position.
     * Downstream (Task 2) dispatch treats the keyword as a hard constraint. */
    Iron_Token *toks = lex("val init = 1");
    TEST_ASSERT_EQUAL(IRON_TOK_VAL,     toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_INIT,    toks[1].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_ASSIGN,  toks[2].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_INTEGER, toks[3].kind);
    arrfree(toks);
}

/* ── Phase 86 PATCH-01: `patch` keyword token ────────────────────────────── */
/* Phase 86 introduces `patch` as the open-extension block modifier. The
 * grammar is `patch object T { methods+inits }` — no fields allowed inside
 * the block (Plan 86-01 rejects them with E0253). Lexing `patch` on its
 * own must yield IRON_TOK_PATCH, never IRON_TOK_IDENTIFIER. The adjacency
 * test guards the parser's expected lookahead: `patch object Foo` must
 * yield three consecutive tokens [PATCH, OBJECT, IDENTIFIER]. Plan 86-02
 * consumes the resulting Iron_ObjectDecl(is_patch=true) to wire the
 * type-patch registry without touching the parser again. */

void test_lexer_patch_keyword(void) {
    Iron_Token *toks = lex("patch");
    TEST_ASSERT_EQUAL(IRON_TOK_PATCH, toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_EOF, toks[1].kind);
    arrfree(toks);
}

void test_lexer_patch_kind_str(void) {
    TEST_ASSERT_EQUAL_STRING("IRON_TOK_PATCH",
                             iron_token_kind_str(IRON_TOK_PATCH));
}

void test_lexer_patch_adjacent_to_object(void) {
    /* Parser expects this exact token sequence to dispatch to
     * iron_parse_patch_decl in Plan 86-01 Task 2. */
    Iron_Token *toks = lex("patch object Foo");
    TEST_ASSERT_EQUAL(IRON_TOK_PATCH,      toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_OBJECT,     toks[1].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[2].kind);
    TEST_ASSERT_EQUAL_STRING("Foo",        toks[2].value);
    arrfree(toks);
}

/* ── Literal tests ───────────────────────────────────────────────────────── */

void test_integer_literal(void) {
    Iron_Token *toks = lex("123");
    TEST_ASSERT_EQUAL(IRON_TOK_INTEGER, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("123", toks[0].value);
    arrfree(toks);
}

void test_float_literal(void) {
    Iron_Token *toks = lex("3.14");
    TEST_ASSERT_EQUAL(IRON_TOK_FLOAT, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("3.14", toks[0].value);
    arrfree(toks);
}

void test_decimal_exponents(void) {
    Iron_Token *toks = lex("1e-9 2.5E+10 3e0-4 0x1e");
    const char *forms[] = {"1e-9", "2.5E+10", "3e0"};
    for (int i = 0; i < 3; i++) {
        TEST_ASSERT_EQUAL(IRON_TOK_FLOAT, toks[i].kind);
        TEST_ASSERT_EQUAL_STRING(forms[i], toks[i].value);
    }
    TEST_ASSERT_EQUAL(IRON_TOK_MINUS, toks[3].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_INTEGER, toks[4].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_INTEGER, toks[5].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_EOF, toks[6].kind);
    TEST_ASSERT_EQUAL(0, diags.error_count);
    arrfree(toks);
}

void test_invalid_exponents(void) {
    Iron_Token *toks = lex("1e 2E+ 3.0e- 1e_2 1e2E3 1e2x 1e2_3");
    TEST_ASSERT_EQUAL(7, diags.error_count);
    for (int i = 0; i < 7; i++) {
        TEST_ASSERT_EQUAL(IRON_TOK_ERROR, toks[i].kind);
        TEST_ASSERT_EQUAL(IRON_ERR_INVALID_NUMBER, diags.items[i].code);
    }
    arrfree(toks);
}

void test_string_literal(void) {
    Iron_Token *toks = lex("\"hello\"");
    TEST_ASSERT_EQUAL(IRON_TOK_STRING, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("hello", toks[0].value);
    arrfree(toks);
}

void test_interpolated_string(void) {
    Iron_Token *toks = lex("\"Hello {name}\"");
    TEST_ASSERT_EQUAL(IRON_TOK_INTERP_STRING, toks[0].kind);
    arrfree(toks);
}

void test_interp_nested_string_does_not_end_outer(void) {
    Iron_Token *toks = lex("\"a {f(\"b\")} c\" x");
    TEST_ASSERT_EQUAL(IRON_TOK_INTERP_STRING, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("a {f(\"b\")} c", toks[0].value);
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[1].kind);
    arrfree(toks);
}

void test_interp_expression_escapes_kept_raw(void) {
    Iron_Token *toks = lex("\"{f(\"q\\\"\")}\"");
    TEST_ASSERT_EQUAL(IRON_TOK_INTERP_STRING, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("{f(\"q\\\"\")}", toks[0].value);
    arrfree(toks);
}

void test_interp_escaped_quotes_still_accepted(void) {
    Iron_Token *toks = lex("\"{f(\\\"a\\\")}\"");
    TEST_ASSERT_EQUAL(IRON_TOK_INTERP_STRING, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("{f(\"a\")}", toks[0].value);
    TEST_ASSERT_EQUAL(0, diags.error_count);
    arrfree(toks);
}

void test_escaped_braces_marked_in_interp_string(void) {
    Iron_Token *toks = lex("\"\\{ {x} \\}\"");
    TEST_ASSERT_EQUAL(IRON_TOK_INTERP_STRING, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("\x01 {x} \x02", toks[0].value);
    arrfree(toks);
}

void test_escaped_braces_plain_string(void) {
    Iron_Token *toks = lex("\"\\{json\\}\"");
    TEST_ASSERT_EQUAL(IRON_TOK_STRING, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("{json}", toks[0].value);
    arrfree(toks);
}

void test_unicode_escape(void) {
    Iron_Token *toks = lex("\"A\\u{42}\\u{e9}\\u{1F600}\"");
    TEST_ASSERT_EQUAL(IRON_TOK_STRING, toks[0].kind);
    TEST_ASSERT_EQUAL_STRING("AB\xc3\xa9\xf0\x9f\x98\x80", toks[0].value);
    TEST_ASSERT_EQUAL(0, diags.error_count);
    arrfree(toks);
}

void test_unicode_escape_invalid(void) {
    Iron_Token *toks = lex("\"\\u{D800}\"");
    TEST_ASSERT_EQUAL(1, diags.error_count);
    TEST_ASSERT_EQUAL(IRON_ERR_INVALID_CHAR, diags.items[0].code);
    arrfree(toks);
}

/* #453 / #507: \r, \0 and \xHH. The value carries its byte length, so
 * zero bytes do not end it. */
void test_byte_escapes(void) {
    Iron_Token *toks = lex("\"a\\0b\\x41\\x7f\\xFF\\r\\n\\012\"");
    TEST_ASSERT_EQUAL(IRON_TOK_STRING, toks[0].kind);
    TEST_ASSERT_EQUAL(0, diags.error_count);
    TEST_ASSERT_EQUAL_UINT32(11, toks[0].value_len);
    TEST_ASSERT_EQUAL_MEMORY("a\0bA\x7f\xff\r\n\0" "12", toks[0].value, 11);
    arrfree(toks);
}

void test_unicode_escape_zero_allowed(void) {
    Iron_Token *toks = lex("\"a\\u{0}b\"");
    TEST_ASSERT_EQUAL(0, diags.error_count);
    TEST_ASSERT_EQUAL_UINT32(3, toks[0].value_len);
    TEST_ASSERT_EQUAL_MEMORY("a\0b", toks[0].value, 3);
    arrfree(toks);
}

/* A brace written as a byte or Unicode escape is a literal brace, not an
 * interpolation delimiter; marker bytes are stored behind the prefix. */
void test_byte_escape_braces_and_markers(void) {
    Iron_Token *toks = lex("\"{x}\\x7b\\u{7D}\\x01\\xff\\x00\"");
    TEST_ASSERT_EQUAL(IRON_TOK_INTERP_STRING, toks[0].kind);
    TEST_ASSERT_EQUAL(0, diags.error_count);
    TEST_ASSERT_EQUAL_UINT32(10, toks[0].value_len);
    TEST_ASSERT_EQUAL_MEMORY("{x}\x01\x02\xff\x01\xff\xff\0", toks[0].value, 10);
    arrfree(toks);
}

void test_byte_escape_invalid(void) {
    Iron_Token *toks = lex("\"\\x4\"");
    TEST_ASSERT_EQUAL(1, diags.error_count);
    TEST_ASSERT_EQUAL(IRON_ERR_INVALID_CHAR, diags.items[0].code);
    arrfree(toks);
}

void test_bool_true(void) {
    Iron_Token *toks = lex("true");
    TEST_ASSERT_EQUAL(IRON_TOK_TRUE, toks[0].kind);
    arrfree(toks);
}

void test_bool_false(void) {
    Iron_Token *toks = lex("false");
    TEST_ASSERT_EQUAL(IRON_TOK_FALSE, toks[0].kind);
    arrfree(toks);
}

void test_null_literal(void) {
    Iron_Token *toks = lex("null");
    TEST_ASSERT_EQUAL(IRON_TOK_NULL_KW, toks[0].kind);
    arrfree(toks);
}

/* ── Operator tests ──────────────────────────────────────────────────────── */

void test_all_operators(void) {
    typedef struct { const char *op; Iron_TokenKind kind; } OP;
    OP cases[] = {
        { "+",  IRON_TOK_PLUS        },
        { "-",  IRON_TOK_MINUS       },
        { "*",  IRON_TOK_STAR        },
        { "/",  IRON_TOK_SLASH       },
        { "%",  IRON_TOK_PERCENT     },
        { "=",  IRON_TOK_ASSIGN      },
        { "==", IRON_TOK_EQUALS      },
        { "!=", IRON_TOK_NOT_EQUALS  },
        { "<",  IRON_TOK_LESS        },
        { ">",  IRON_TOK_GREATER     },
        { "<=", IRON_TOK_LESS_EQ     },
        { ">=", IRON_TOK_GREATER_EQ  },
        { ".",  IRON_TOK_DOT         },
        { "..", IRON_TOK_DOTDOT      },
        { ",",  IRON_TOK_COMMA       },
        { ":",  IRON_TOK_COLON       },
        { "->", IRON_TOK_ARROW       },
        { "?",  IRON_TOK_QUESTION    },
        { "+=", IRON_TOK_PLUS_ASSIGN  },
        { "-=", IRON_TOK_MINUS_ASSIGN },
        { "*=", IRON_TOK_STAR_ASSIGN  },
        { "/=", IRON_TOK_SLASH_ASSIGN },
    };
    int count = (int)(sizeof(cases) / sizeof(cases[0]));

    for (int i = 0; i < count; i++) {
        Iron_Arena   a = iron_arena_create(4096);
        Iron_DiagList d = iron_diaglist_create();
        Iron_Lexer l = iron_lexer_create(cases[i].op, "test.iron", &a, &d);
        Iron_Token *toks = iron_lex_all(&l);
        TEST_ASSERT_EQUAL_MESSAGE(cases[i].kind, toks[0].kind, cases[i].op);
        arrfree(toks);
        iron_arena_free(&a);
        iron_diaglist_free(&d);
    }
}

void test_arrow_operator(void) {
    Iron_Token *toks = lex("->");
    TEST_ASSERT_EQUAL(IRON_TOK_ARROW, toks[0].kind);
    arrfree(toks);
}

void test_dotdot_operator(void) {
    Iron_Token *toks = lex("..");
    TEST_ASSERT_EQUAL(IRON_TOK_DOTDOT, toks[0].kind);
    arrfree(toks);
}

void test_compound_assign(void) {
    Iron_Token *toks = lex("+=");
    TEST_ASSERT_EQUAL(IRON_TOK_PLUS_ASSIGN, toks[0].kind);
    arrfree(toks);

    toks = lex("-=");
    TEST_ASSERT_EQUAL(IRON_TOK_MINUS_ASSIGN, toks[0].kind);
    arrfree(toks);

    toks = lex("*=");
    TEST_ASSERT_EQUAL(IRON_TOK_STAR_ASSIGN, toks[0].kind);
    arrfree(toks);

    toks = lex("/=");
    TEST_ASSERT_EQUAL(IRON_TOK_SLASH_ASSIGN, toks[0].kind);
    arrfree(toks);
}

/* ── Delimiter tests ─────────────────────────────────────────────────────── */

void test_all_delimiters(void) {
    typedef struct { const char *ch; Iron_TokenKind kind; } DL;
    DL cases[] = {
        { "(",  IRON_TOK_LPAREN    },
        { ")",  IRON_TOK_RPAREN    },
        { "[",  IRON_TOK_LBRACKET  },
        { "]",  IRON_TOK_RBRACKET  },
        { "{",  IRON_TOK_LBRACE    },
        { "}",  IRON_TOK_RBRACE    },
        { ";",  IRON_TOK_SEMICOLON },
    };
    int count = (int)(sizeof(cases) / sizeof(cases[0]));

    for (int i = 0; i < count; i++) {
        Iron_Arena   a = iron_arena_create(4096);
        Iron_DiagList d = iron_diaglist_create();
        Iron_Lexer l = iron_lexer_create(cases[i].ch, "test.iron", &a, &d);
        Iron_Token *toks = iron_lex_all(&l);
        TEST_ASSERT_EQUAL_MESSAGE(cases[i].kind, toks[0].kind, cases[i].ch);
        arrfree(toks);
        iron_arena_free(&a);
        iron_diaglist_free(&d);
    }
}

/* ── Comment tests ───────────────────────────────────────────────────────── */

void test_comment_skipped(void) {
    /* "val x = 10 -- comment" -> val, x, =, 10, then newline (from comment), then EOF */
    Iron_Token *toks = lex("val x = 10 -- comment");
    TEST_ASSERT_EQUAL(IRON_TOK_VAL,        toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[1].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_ASSIGN,     toks[2].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_INTEGER,    toks[3].kind);
    /* Comment + its trailing newline become NEWLINE token(s).
     * No comment text in token stream. Last non-EOF token before EOF is NEWLINE. */
    /* Last token must be EOF. */
    int n = (int)arrlen(toks);
    TEST_ASSERT_EQUAL(IRON_TOK_EOF, toks[n - 1].kind);
    /* Ensure no token has a string value containing "comment". */
    for (int i = 0; i < n; i++) {
        if (toks[i].value != NULL) {
            TEST_ASSERT_NOT_EQUAL(0, strcmp(toks[i].value, "comment"));
        }
    }
    arrfree(toks);
}

void test_comment_only_line(void) {
    /* "-- this is a comment" on its own line: no identifier tokens. */
    Iron_Token *toks = lex("-- this is a comment");
    int n = (int)arrlen(toks);
    /* Should produce at most a NEWLINE then EOF (no identifier tokens). */
    TEST_ASSERT_EQUAL(IRON_TOK_EOF, toks[n - 1].kind);
    for (int i = 0; i < n - 1; i++) {
        TEST_ASSERT_EQUAL(IRON_TOK_NEWLINE, toks[i].kind);
    }
    arrfree(toks);
}

/* ── Span tests ──────────────────────────────────────────────────────────── */

void test_span_line_col(void) {
    /* "val x = 10" -> val@1:1, x@1:5, =@1:7, 10@1:9 */
    Iron_Token *toks = lex("val x = 10");
    /* val */
    TEST_ASSERT_EQUAL_UINT32(1, toks[0].line);
    TEST_ASSERT_EQUAL_UINT32(1, toks[0].col);
    /* x */
    TEST_ASSERT_EQUAL_UINT32(1, toks[1].line);
    TEST_ASSERT_EQUAL_UINT32(5, toks[1].col);
    /* = */
    TEST_ASSERT_EQUAL_UINT32(1, toks[2].line);
    TEST_ASSERT_EQUAL_UINT32(7, toks[2].col);
    /* 10 */
    TEST_ASSERT_EQUAL_UINT32(1, toks[3].line);
    TEST_ASSERT_EQUAL_UINT32(9, toks[3].col);
    arrfree(toks);
}

void test_span_multiline(void) {
    /* Line 1: "val x = 1" -> line 1 tokens
     * Line 2: "var y = 2" -> line 2 tokens */
    Iron_Token *toks = lex("val x = 1\nvar y = 2");
    /* val on line 1 */
    TEST_ASSERT_EQUAL_UINT32(1, toks[0].line);
    /* After newline, var on line 2 */
    /* Find the VAR token. */
    int found = 0;
    int n = (int)arrlen(toks);
    for (int i = 0; i < n; i++) {
        if (toks[i].kind == IRON_TOK_VAR) {
            TEST_ASSERT_EQUAL_UINT32(2, toks[i].line);
            TEST_ASSERT_EQUAL_UINT32(1, toks[i].col);
            found = 1;
            break;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(found, "VAR token not found on line 2");
    arrfree(toks);
}

/* ── Error tests ─────────────────────────────────────────────────────────── */

void test_unterminated_string_error(void) {
    Iron_Token *toks = lex("\"hello");
    TEST_ASSERT_EQUAL(1, diags.error_count);
    TEST_ASSERT_EQUAL(IRON_ERR_UNTERMINATED_STRING, diags.items[0].code);
    /* Span should point to start of string: line 1, col 1. */
    TEST_ASSERT_EQUAL_UINT32(1, diags.items[0].span.line);
    TEST_ASSERT_EQUAL_UINT32(1, diags.items[0].span.col);
    arrfree(toks);
}

/* `&&`, `||` and `!` report the Iron word and lex as its keyword token,
 * so the parser goes on with one error (#333 follow-up). */
void test_c_logical_operators(void) {
    Iron_Token *toks = lex("a && b || !c");
    TEST_ASSERT_EQUAL(3, diags.error_count);
    TEST_ASSERT_EQUAL(IRON_ERR_INVALID_CHAR, diags.items[0].code);
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_AND, toks[1].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[2].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_OR, toks[3].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_NOT, toks[4].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[5].kind);
    arrfree(toks);
}

void test_invalid_char_error(void) {
    Iron_Token *toks = lex("$");
    TEST_ASSERT_EQUAL(1, diags.error_count);
    TEST_ASSERT_EQUAL(IRON_ERR_INVALID_CHAR, diags.items[0].code);
    arrfree(toks);
}

void test_three_independent_errors(void) {
    /* Three independent invalid characters, each on its own — lexer must continue
     * and produce exactly 3 diagnostics. Note: `~` became a valid bitwise-NOT
     * token in Phase 59, so this test uses a backtick instead as the third
     * invalid character. */
    Iron_Token *toks = lex("$ # `");
    TEST_ASSERT_EQUAL_INT(3, diags.error_count);
    arrfree(toks);
}

/* ── Sequence tests ──────────────────────────────────────────────────────── */

void test_val_x_assign_10(void) {
    /* "val x = 10" -> [VAL, IDENTIFIER("x"), ASSIGN, INTEGER("10"), EOF] */
    Iron_Token *toks = lex("val x = 10");
    TEST_ASSERT_EQUAL(IRON_TOK_VAL,        toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[1].kind);
    TEST_ASSERT_EQUAL_STRING("x",          toks[1].value);
    TEST_ASSERT_EQUAL(IRON_TOK_ASSIGN,     toks[2].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_INTEGER,    toks[3].kind);
    TEST_ASSERT_EQUAL_STRING("10",         toks[3].value);
    TEST_ASSERT_EQUAL(IRON_TOK_EOF,        toks[4].kind);
    arrfree(toks);
}

void test_multiline_string(void) {
    /* Triple-quoted string. */
    Iron_Token *toks = lex("\"\"\"multi\nline\"\"\"");
    TEST_ASSERT_EQUAL(IRON_TOK_STRING, toks[0].kind);
    TEST_ASSERT_NOT_NULL(toks[0].value);
    arrfree(toks);
}

void test_minus_vs_comment(void) {
    /* "x - --comment" -> [IDENTIFIER, MINUS, NEWLINE, EOF] */
    Iron_Token *toks = lex("x - --comment");
    TEST_ASSERT_EQUAL(IRON_TOK_IDENTIFIER, toks[0].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_MINUS,      toks[1].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_NEWLINE,    toks[2].kind);
    TEST_ASSERT_EQUAL(IRON_TOK_EOF,        toks[3].kind);
    arrfree(toks);
}

/* ── Main ────────────────────────────────────────────────────────────────── */

int main(void) {
    UNITY_BEGIN();

    RUN_TEST(test_keyword_val);
    RUN_TEST(test_keyword_func);
    RUN_TEST(test_all_keywords);  /* Phase 16: renamed from test_all_37_keywords */
    RUN_TEST(test_identifier_not_keyword);

    /* Phase 83 ACCESS-02 / ACCESS-07: `pub` keyword + non-keyword guards */
    RUN_TEST(test_lexer_pub_keyword);
    RUN_TEST(test_lexer_priv_not_keyword);
    RUN_TEST(test_lexer_public_not_keyword);
    RUN_TEST(test_lexer_private_still_keyword);
    RUN_TEST(test_lexer_pub_kind_str);

    /* Phase 84 MUTTIER-01: readonly + pure keyword recognition. */
    RUN_TEST(test_lexer_readonly_keyword);
    RUN_TEST(test_lexer_pure_keyword);
    RUN_TEST(test_lexer_readonly_kind_str);
    RUN_TEST(test_lexer_pure_kind_str);

    /* Phase 85 INIT-03: init keyword recognition. */
    RUN_TEST(test_lexer_init_keyword);
    RUN_TEST(test_lexer_init_kind_str);
    RUN_TEST(test_lexer_init_in_val_position_still_keyword);

    /* Phase 86 PATCH-01: patch keyword recognition. */
    RUN_TEST(test_lexer_patch_keyword);
    RUN_TEST(test_lexer_patch_kind_str);
    RUN_TEST(test_lexer_patch_adjacent_to_object);

    RUN_TEST(test_integer_literal);
    RUN_TEST(test_float_literal);
    RUN_TEST(test_decimal_exponents);
    RUN_TEST(test_invalid_exponents);
    RUN_TEST(test_string_literal);
    RUN_TEST(test_interpolated_string);
    RUN_TEST(test_interp_nested_string_does_not_end_outer);
    RUN_TEST(test_interp_expression_escapes_kept_raw);
    RUN_TEST(test_interp_escaped_quotes_still_accepted);
    RUN_TEST(test_escaped_braces_marked_in_interp_string);
    RUN_TEST(test_escaped_braces_plain_string);
    RUN_TEST(test_unicode_escape);
    RUN_TEST(test_unicode_escape_invalid);
    RUN_TEST(test_byte_escapes);
    RUN_TEST(test_unicode_escape_zero_allowed);
    RUN_TEST(test_byte_escape_braces_and_markers);
    RUN_TEST(test_byte_escape_invalid);
    RUN_TEST(test_bool_true);
    RUN_TEST(test_bool_false);
    RUN_TEST(test_null_literal);

    RUN_TEST(test_all_operators);
    RUN_TEST(test_arrow_operator);
    RUN_TEST(test_dotdot_operator);
    RUN_TEST(test_compound_assign);

    RUN_TEST(test_all_delimiters);

    RUN_TEST(test_comment_skipped);
    RUN_TEST(test_comment_only_line);

    RUN_TEST(test_span_line_col);
    RUN_TEST(test_span_multiline);

    RUN_TEST(test_unterminated_string_error);
    RUN_TEST(test_invalid_char_error);
    RUN_TEST(test_c_logical_operators);
    RUN_TEST(test_three_independent_errors);

    RUN_TEST(test_val_x_assign_10);
    RUN_TEST(test_multiline_string);
    RUN_TEST(test_minus_vs_comment);

    RUN_TEST(test_file_marker_is_plain_comment_in_user_source);
    RUN_TEST(test_file_marker_honored_in_multi_file_test_mode);
    RUN_TEST(test_file_marker_honored_only_in_the_prelude);
    RUN_TEST(test_file_marker_in_packed_source_honored_between_files);
    RUN_TEST(test_file_marker_prelude_declares_packed_source);
    RUN_TEST(test_file_marker_parse_keys_on_comment_text);

    return UNITY_END();
}
