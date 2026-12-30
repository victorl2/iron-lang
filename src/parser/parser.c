#include "parser/parser.h"
#include "parser/decl_text_note.h"
#include "parser/ast.h"
#include "lexer/lexer.h"
#include "hir/stdlib_origin.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "util/strbuf.h"
#include "stb_ds.h"

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdbool.h>

/* ── Cancellation helper (HARD-05) ─────────────────────────────────────────── */
/* CONTEXT.md lock: NULL flag means never cancel; relaxed ordering ok.
 * Duplicated static inline across TUs — grep-friendly, no ODR concerns. */
static inline bool iron_cancel_requested(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

/* ── PROT-05: recursion-depth guard (HARD-08) ────────────────────────────── */
/* Ceiling chosen per RESEARCH.md §Pitfall 5: worst-case ~3-5 frames per
 * syntactic level, 8 MB default stack with ~200-400 byte frames, safe
 * range 1000-5000. Grep of tests/integration `*.iron` confirms max observed
 * bracket/paren-depth well below 100, giving 10x headroom above any
 * legitimate input.
 *
 * On breach: iron_parser_depth_exceeded emits IRON_ERR_PARSE_DEPTH_EXCEEDED
 * (code 107, reserved by Plan 01), sets p->in_error_recovery = true, and
 * the caller returns an ErrorNode. NO SIGSEGV, NO abort — this is the
 * DoS mitigation T-01-04-02 in the plan's threat model.
 *
 * WR-03: spanning-set reachability argument.
 * Only five entry points bump `p->recur_depth`: iron_parse_type_annotation,
 * iron_parse_block, iron_parse_expr_prec, iron_parse_stmt, and iron_parse_decl
 * (at parser.c:330, 720, 1244, 2166, 2989 respectively). Statement-shaped
 * parsers such as iron_parse_if_stmt / _while_stmt / _for_stmt /
 * _match_stmt / _spawn_stmt / iron_parse_func_or_method /
 * iron_parse_object_decl / iron_parse_interface_decl / iron_parse_enum_decl
 * do NOT increment recur_depth themselves. This is SAFE because every
 * recursive edge in the grammar passes through at least one of the five
 * wrapped entries before reaching another instance of the same non-terminal:
 *
 *   - All statements enter through iron_parse_stmt (which wraps at 2166).
 *   - All declarations enter through iron_parse_decl (which wraps at 2989).
 *   - All block bodies enter through iron_parse_block (which wraps at 720).
 *   - All type annotations enter through iron_parse_type_annotation
 *     (which wraps at 330).
 *   - All expressions — including the operand slots of every statement and
 *     declaration — enter through iron_parse_expr_prec (which wraps at 1244).
 *
 * The five entry points form a SPANNING SET for the grammar's cycles: no
 * recursive chain of length > 1 can avoid all five. Therefore a runaway
 * input cannot climb recursion depth without crossing at least one wrap
 * per syntactic level, and the IRON_PARSER_MAX_DEPTH ceiling is hit
 * well before the 8 MB stack overflows. Grep invariant:
 *   grep -En 'iron_parser_depth_exceeded|p->recur_depth\+\+' src/parser/parser.c
 * must return exactly the five wrap sites listed above.
 *
 * Ceiling calibration note: the guard bounds PARSER stack only. The
 * historical failure attributed to this ceiling (test_parser_recursion_guard
 * SIGSEGV under Debug+ASan) also exposed a post-trip amplifier: the Pratt
 * climb loop is iterative, and during error recovery it wrapped the error
 * node in one call layer per leftover token — an AST whose depth was
 * bounded by INPUT LENGTH, not by this ceiling — and the analyzer (which
 * has no depth guard) overflowed on it. That amplifier is now closed at
 * the top of iron_parse_expr_prec_impl's climb loop (error nodes accrete
 * no postfix layers during recovery). Linux x86_64 Clang 14 ASan uses larger
 * frames than the earlier arm64 calibration and exhausted an 8 MB stack before
 * the former 1000 ceiling; a 512-deep recovered block AST could likewise
 * exhaust the uninstrumented analyzer recursion. The portable bound is
 * therefore 256, still more than 25 times the maximum integration-corpus
 * depth and above the 100-level moderate-nesting acceptance case.
 *
 * Defense-in-depth note (IN-07 flag): adding depth bumps to
 * func_or_method / object_decl would be harmless but redundant — these
 * are reached only through iron_parse_decl, already wrapped. */
#define IRON_PARSER_MAX_DEPTH 256
/* Operators and postfix layers one expression may stack (`a + b + c ...`,
 * `x.f().g()...`): the Pratt climb is iterative, but every layer is one
 * level of the AST, and each later pass recurses once per level. A chain
 * of a few thousand overflowed the 8 MB stack in check and build (release;
 * far fewer under the sanitizers). */
#define IRON_EXPR_MAX_LAYERS 1024

/* Forward decls for helpers used before their definitions. */
static Iron_Span   iron_token_span(Iron_Parser *p, Iron_Token *t);
static Iron_Token *iron_current(Iron_Parser *p);
static Iron_Span iron_token_span(Iron_Parser *p, Iron_Token *t);

/* HARD-08: check-and-emit helper. Returns true if the parser has reached
 * IRON_PARSER_MAX_DEPTH — the caller must then return an ErrorNode (or the
 * closest equivalent for its return type) without recursing further. The
 * single-site emit guarantees every depth-exceeded diagnostic carries the
 * same message and code, and suppresses cascade via in_error_recovery. */
static bool iron_parser_depth_exceeded(Iron_Parser *p) {
    if (p->recur_depth < IRON_PARSER_MAX_DEPTH) return false;
    /* Emit exactly once per runaway: after the first breach in_error_recovery
     * is already true, and iron_emit_diag (CLI mode) would suppress the
     * second emission anyway. In LSP mode (cascade-suppression disabled)
     * this may fire multiple times; that's acceptable — LSP clients dedupe
     * by (code, span). */
    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                   IRON_ERR_PARSE_DEPTH_EXCEEDED,
                   iron_token_span(p, iron_current(p)),
                   "expression nesting too deep", NULL);
    p->in_error_recovery = true;
    return true;
}

/* AST node arrays (block statements, call arguments, parameters, match
 * cases, interpolation parts, ...) are arena arrays: the parser builds each
 * one with stb_ds `arrput` in a local, then hands it to AST_ARR, which
 * copies it into the parser arena (behind an stb_ds-shaped header, see
 * iron_arena_arr_new) and frees the stb_ds buffer. Freeing the arena
 * therefore releases every node array, which the LSP (one analysis per
 * edit) and the fuzzers rely on.
 *
 * Arena arrays may be shared and moved between nodes freely (the analyzer
 * moves `args` between nodes and `[func(T) -> Void]` shares its element's
 * func_params), but never grown with stb_ds: code that appends to a node
 * array after parsing uses IRON_ARENA_ARR_PUSH. arrlen() on them is
 * correct; the node's count field remains the source of truth.
 *
 * The exception is Iron_Program.decls, which the generics and interface
 * default passes append to with arrput: it stays an stb_ds array, owned by
 * the arena through iron_arena_own_arr. */
#define AST_ARR(arr) iron_arena_arr_adopt(p->arena, (void *)(arr), sizeof *(arr))

/* ── Precedence levels (Pratt) ────────────────────────────────────────────── */

typedef enum {
    PREC_NONE       = 0,
    PREC_ASSIGN     = 1,
    PREC_IS         = 2,
    PREC_OR         = 3,   /* logical ||                (unchanged)        */
    PREC_AND        = 4,   /* logical &&                (unchanged)        */
    PREC_BIT_OR     = 5,   /* bitwise |                 (Phase 59)         */
    PREC_BIT_XOR    = 6,   /* bitwise ^                 (Phase 59)         */
    PREC_BIT_AND    = 7,   /* bitwise &                 (Phase 59)         */
    PREC_EQUALITY   = 8,   /* == !=                     (renumbered from 5)*/
    PREC_COMPARISON = 9,   /* < > <= >=                 (renumbered from 6)*/
    PREC_SHIFT      = 10,  /* << >>                     (Phase 59)         */
    PREC_TERM       = 11,  /* + -                       (renumbered from 7)*/
    PREC_FACTOR     = 12,  /* * / %                     (renumbered from 8)*/
    PREC_UNARY      = 13,  /* unary - ! ~               (renumbered from 9)*/
    PREC_CALL       = 14   /* . [] ()                   (renumbered from 10)*/
} Precedence;

/* ── Forward declarations ────────────────────────────────────────────────── */

/* HARD-08: public recursive-descent entries are thin wrappers over their
 * `_impl` bodies. The wrapper performs the depth check + inc/dec pair so the
 * impl body can return from any path without plumbing a cleanup label. */
static Iron_Node *iron_parse_expr_prec_impl(Iron_Parser *p, int min_prec);
static Iron_Node *iron_parse_expr_prec(Iron_Parser *p, int min_prec);
static Iron_Node *iron_parse_expr(Iron_Parser *p);
static Iron_Node *iron_parse_stmt_impl(Iron_Parser *p);
static Iron_Node *iron_parse_stmt(Iron_Parser *p);
static Iron_Node *iron_parse_block_impl(Iron_Parser *p);
static Iron_Node *iron_parse_block(Iron_Parser *p);
static Iron_Node *iron_parse_type_annotation_impl(Iron_Parser *p);
static const char *tokens_text(Iron_Parser *p, int from, int to);
static Iron_Node *iron_parse_type_annotation(Iron_Parser *p);
static Iron_Node *iron_parse_decl_impl(Iron_Parser *p, bool is_private, bool is_pub, bool is_nocopy, Iron_Node ***extra_decls_out);
static Iron_Node *iron_parse_decl(Iron_Parser *p, int start_pos, bool is_private, bool is_pub, bool is_nocopy, Iron_Node ***extra_decls_out);
/* NAV-14: forward decl for doc-comment attachment helper used by
 * iron_parse_decl's post-hook. Definition lives after iron_parse_decl_impl. */
static Iron_Node *iron_parse_func_or_method(Iron_Parser *p, bool is_private, bool is_pub);
static Iron_Node *iron_parse_object_decl(Iron_Parser *p, bool is_private, bool is_pub, bool is_nocopy, Iron_Node ***extra_decls_out);
static Iron_Node *iron_parse_patch_decl(Iron_Parser *p, bool is_pub, Iron_Node ***extra_decls_out);
static Iron_Node *iron_parse_interface_decl(Iron_Parser *p, bool is_private, bool is_pub);
static Iron_Node *iron_parse_enum_decl(Iron_Parser *p, bool is_pub);
static Iron_Node *iron_parse_import_decl(Iron_Parser *p);
static Iron_Node *iron_parse_val_decl(Iron_Parser *p);
static Iron_Node *iron_parse_var_decl(Iron_Parser *p);
static Iron_Node **iron_parse_generic_params(Iron_Parser *p, int *out_count, Iron_Arena *arena);
static Iron_Node **iron_parse_param_list(Iron_Parser *p, int *out_count);
static Iron_Node *iron_parse_lambda(Iron_Parser *p);
static Iron_Node *iron_parse_if_stmt(Iron_Parser *p);
static Iron_Node *iron_parse_while_stmt(Iron_Parser *p);
static Iron_Node *iron_parse_for_stmt(Iron_Parser *p);
static Iron_Node *iron_parse_match_stmt(Iron_Parser *p);
static Iron_Node *iron_parse_comptime_match_stmt(Iron_Parser *p,
                                                  Iron_Token *comptime_tok);
static Iron_Node *iron_parse_spawn_stmt(Iron_Parser *p);
static Iron_Node *iron_parse_interp_string(Iron_Parser *p, const char *raw_value,
                                           size_t raw_len, Iron_Span span);

/* ── Parser creation ─────────────────────────────────────────────────────── */

Iron_Parser iron_parser_create(Iron_Token *tokens, int token_count,
                                const char *source, const char *filename,
                                Iron_Arena *arena, Iron_DiagList *diags) {
    Iron_Parser p;
    p.tokens            = tokens;
    p.token_count       = token_count;
    p.pos               = 0;
    p.arena             = arena;
    p.diags             = diags;
    p.filename          = filename;
    p.source            = source;
    p.in_error_recovery = false;
    p.stmt_errored      = false;
    p.v3_strict_mode    = true;
    p.quiet_hints       = false;
    p.generic_instance  = false;
    p.mode              = IRON_ANALYSIS_MODE_CLI; /* HARD-02: default preserves legacy behaviour */
    p.cancel_flag       = NULL;                   /* HARD-05: default = never cancel */
    p.recur_depth       = 0;                      /* HARD-08: recursion-depth guard baseline */
    /* Default no-carve-out. build.c / check.c override after counting
     * prepended stdlib lines. */
    p.user_source_start_line = 0;
    p.generated = false;
    p.want_text = false;
    return p;
}

/* HARD-02: LSP mode disables the in_error_recovery effect on diagnostic
 * emission (see iron_emit_diag below), so LSP clients see every error. */
void iron_parser_set_mode(Iron_Parser *p, IronAnalysisMode mode) {
    if (p) p->mode = mode;
}

/* HARD-05: attach caller-owned cancel flag; subsequent poll sites in
 * iron_parse and its helpers observe this flag at relaxed atomic ordering. */
void iron_parser_set_cancel_flag(Iron_Parser *p, const _Atomic bool *flag) {
    if (p) p->cancel_flag = flag;
}

/* ── Low-level helpers ───────────────────────────────────────────────────── */

static Iron_Token *iron_current(Iron_Parser *p) {
    if (p->pos >= p->token_count) return &p->tokens[p->token_count - 1];
    return &p->tokens[p->pos];
}

/* `implements` (an identifier, not a keyword) where a conformance clause
 * may start: report it and let the caller parse the list as `impl`. */
static bool iron_check_implements_word(Iron_Parser *p) {
    Iron_Token *t = iron_current(p);
    if (!t || t->kind != IRON_TOK_IDENTIFIER || !t->value ||
        strcmp(t->value, "implements") != 0) return false;
    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                   IRON_ERR_UNEXPECTED_TOKEN, iron_token_span(p, t),
                   "use `impl` instead of `implements`",
                   "declare conformance with `impl`: object T impl I { ... }");
    return true;
}


static Iron_TokenKind iron_peek(Iron_Parser *p) {
    return iron_current(p)->kind;
}

/* Advance past newlines (and Phase 3 NAV-14 IRON_TOK_DOC_COMMENT runs)
 * without consuming the current token. Doc comments are stream-level
 * punctuation as far as the grammar is concerned — they are aggregated
 * by `collect_doc_run` at each decl entry point and written onto the
 * decl's `doc_comment` field. */
static void iron_skip_newlines(Iron_Parser *p) {
    while (p->pos < p->token_count) {
        Iron_TokenKind k = p->tokens[p->pos].kind;
        if (k == IRON_TOK_NEWLINE || k == IRON_TOK_DOC_COMMENT) {
            p->pos++;
        } else {
            break;
        }
    }
}

/* Documentation and directives (see Iron_Directive in ast.h).
 *
 * The comment run of a node is the maximal sequence of own-line comment
 * lines directly above its first token: walking back from that token,
 * every line must be a comment line (a NEWLINE token carrying an own-line
 * comment, or a `///` DOC_COMMENT token and the NEWLINE after it). A blank
 * line, a code line, a line with a trailing comment or a `@file:` marker
 * ends the run. Directive lines become directives; every other line is a
 * documentation line (one leading space removed; `///` bodies come
 * stripped from the lexer). A trailing `//key:value` at the end of the
 * line a field starts on is a directive of that field too. */
typedef struct {
    const char     *text;       /* documentation, NULL if none */
    Iron_Directive *dirs;       /* own-line directives, source order */
    int             dir_count;
    int             anchor;     /* token index of the node's first token */
} Iron_DocRun;

static void iron_directive_from_text(Iron_Arena *arena, const char *text,
                                     uint32_t line, bool trailing,
                                     Iron_Directive *out) {
    const char *colon = strchr(text, ':');
    size_t klen = colon ? (size_t)(colon - text) : strlen(text);
    out->key      = iron_arena_strdup(arena, text, klen);
    out->value    = iron_arena_strdup(arena, colon ? colon + 1 : "",
                                      colon ? strlen(colon + 1) : 0);
    if (!out->key) out->key = "";
    if (!out->value) out->value = "";
    out->line     = line;
    out->trailing = trailing;
}

static Iron_DocRun iron_collect_doc_run_at(Iron_Parser *p, Iron_Arena *arena,
                                           int anchor) {
    Iron_DocRun run = { NULL, NULL, 0, anchor };
    if (anchor <= 0 || anchor > p->token_count || arena == NULL) return run;

    /* Walk back to the first line of the run. */
    long long idx = (long long)anchor - 1;
    long long first = anchor;  /* first token index of the run */
    int lines = 0;
    while (idx >= 0) {
        const Iron_Token *t = &p->tokens[idx];
        if (t->kind == IRON_TOK_NEWLINE && (t->comment & IRON_COMMENT_PRESENT)) {
            if (!(t->comment & IRON_COMMENT_OWN_LINE) ||
                (t->comment & IRON_COMMENT_MARKER)) break;
            first = idx; lines++; idx--;
            continue;
        }
        if (t->kind == IRON_TOK_NEWLINE && t->comment == 0 && idx >= 1 &&
            p->tokens[idx - 1].kind == IRON_TOK_DOC_COMMENT &&
            (p->tokens[idx - 1].comment & IRON_COMMENT_OWN_LINE)) {
            first = idx - 1; lines++; idx -= 2;
            continue;
        }
        break;
    }
    if (lines == 0) return run;

    /* Gather in source order. */
    size_t total = 0;
    int doc_lines = 0, dir_lines = 0;
    for (long long i = first; i < anchor; i++) {
        const Iron_Token *t = &p->tokens[i];
        if (!(t->comment & IRON_COMMENT_PRESENT)) continue;
        if (t->comment & IRON_COMMENT_DIRECTIVE) { dir_lines++; continue; }
        const char *v = t->value ? t->value : "";
        if (t->kind == IRON_TOK_NEWLINE && v[0] == ' ') v++;
        total += strlen(v) + 1;
        doc_lines++;
    }
    if (dir_lines > 0) {
        run.dirs = (Iron_Directive *)iron_arena_alloc(
            arena, sizeof(Iron_Directive) * (size_t)dir_lines,
            _Alignof(Iron_Directive));
    }
    char *buf = doc_lines > 0 ? (char *)iron_arena_alloc(arena, total + 1, 1) : NULL;
    char *w = buf;
    for (long long i = first; i < anchor; i++) {
        const Iron_Token *t = &p->tokens[i];
        if (!(t->comment & IRON_COMMENT_PRESENT)) continue;
        const char *v = t->value ? t->value : "";
        if (t->comment & IRON_COMMENT_DIRECTIVE) {
            if (run.dirs) {
                iron_directive_from_text(arena, v, t->line, false,
                                         &run.dirs[run.dir_count++]);
            }
            continue;
        }
        if (!buf) continue;
        if (t->kind == IRON_TOK_NEWLINE && v[0] == ' ') v++;
        size_t vl = strlen(v);
        if (w != buf) *w++ = '\n';
        memcpy(w, v, vl);
        w += vl;
    }
    if (buf) { *w = '\0'; run.text = buf; }
    return run;
}

/* The comment run above the current token. Callers: iron_parse_decl
 * (top-level decls) and per-decl field/variant/method-sig loops. */
static Iron_DocRun iron_collect_doc_run(Iron_Parser *p, Iron_Arena *arena) {
    return iron_collect_doc_run_at(p, arena, p->pos);
}

/* The documentation and directive slots of a node, or false for a node
 * kind that has none. */
static bool iron_doc_slots(Iron_Node *n, const char ***doc,
                           Iron_Directive ***dirs, int **count) {
    if (!n) return false;
    switch ((int)n->kind) {
#define SLOTS(T) { T *x = (T *)n; *doc = &x->doc_comment; \
                   *dirs = &x->directives; *count = &x->directive_count; \
                   return true; }
        case IRON_NODE_IMPORT_DECL:    SLOTS(Iron_ImportDecl)
        case IRON_NODE_OBJECT_DECL:    SLOTS(Iron_ObjectDecl)
        case IRON_NODE_INTERFACE_DECL: SLOTS(Iron_InterfaceDecl)
        case IRON_NODE_ENUM_DECL:      SLOTS(Iron_EnumDecl)
        case IRON_NODE_FUNC_DECL:      SLOTS(Iron_FuncDecl)
        case IRON_NODE_METHOD_DECL:    SLOTS(Iron_MethodDecl)
        case IRON_NODE_VAL_DECL:       SLOTS(Iron_ValDecl)
        case IRON_NODE_VAR_DECL:       SLOTS(Iron_VarDecl)
        case IRON_NODE_FIELD:          SLOTS(Iron_Field)
        case IRON_NODE_ENUM_VARIANT:   SLOTS(Iron_EnumVariant)
#undef SLOTS
        default:
            /* Val / var / error nodes have no documentation. */
            return false;
    }
}

/* Compiler hints: `//iron:<hint>` directives. A hint changes only how the
 * compiler represents or optimizes a declaration, never what the program
 * does (manual section 1.2). Known hints:
 *   fusible   on a func or method: same as the `@fusible` annotation.
 * Any other name, or a hint on a declaration it does not apply to, gets
 * W0617 (a typo like `//iron:fusable` must not pass silently). */
static unsigned parse_alignment(const char *text, size_t length) {
    if (length == 9 && memcmp(text, "cacheline", 9) == 0) return IRON_ALIGN_CACHELINE;
    unsigned n = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] < '0' || text[i] > '9' || n > 4096) return 0;
        n = n * 10 + (unsigned)(text[i] - '0');
    }
    return n && n <= 4096 && (n & (n - 1)) == 0 ? n : 0;
}

static void iron_apply_iron_hints(Iron_Parser *p, Iron_Node *n,
                                  const Iron_Directive *dirs, int count) {
    for (int i = 0; i < count; i++) {
        if (strcmp(dirs[i].key, "iron") != 0) continue;
        const char *v = dirs[i].value;
        size_t vl = strlen(v);
        while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
        Iron_Span sp = iron_span_make(p->filename, dirs[i].line, 1,
                                      dirs[i].line, 1);
        /* The span takes the file of the node (stdlib prepend, markers). */
        if (n->span.filename) sp.filename = n->span.filename;
        char msg[256];
        /* A concrete implementor or global type the archive must describe
         * alongside the template. Only generated stubs have this marker. */
        if (vl == 8 && memcmp(v, "instance", 8) == 0 && !dirs[i].trailing &&
            n->kind == IRON_NODE_OBJECT_DECL && iron_origin_is_library_stub(sp.filename)) {
            ((Iron_ObjectDecl *)n)->is_generic_instance = true;
            continue;
        }
        /* A non-generic stub declares its getters with their stamps.
         * The parser does not synthesize these a second time (#1835). */
        if (vl == 15 && memcmp(v, "callback_getter", 15) == 0 && !dirs[i].trailing &&
            n->kind == IRON_NODE_METHOD_DECL && iron_origin_is_library_stub(sp.filename)) {
            Iron_MethodDecl *md = (Iron_MethodDecl *)n;
            if (md->is_pub && md->is_readonly && md->is_receiver_form && md->param_count == 1) {
                md->is_synth_accessor = true;
                continue;
            }
        }
        if (vl == 7 && memcmp(v, "fusible", 7) == 0) {
            if (!dirs[i].trailing && n->kind == IRON_NODE_FUNC_DECL) {
                ((Iron_FuncDecl *)n)->is_fusible = true;
                continue;
            }
            if (!dirs[i].trailing && n->kind == IRON_NODE_METHOD_DECL) {
                ((Iron_MethodDecl *)n)->is_fusible = true;
                continue;
            }
            if (p->quiet_hints) continue;
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_WARNING,
                           IRON_WARN_UNKNOWN_IRON_HINT, sp,
                           dirs[i].trailing
                               ? "`//iron:fusible` must be above a function or method"
                               : "`//iron:fusible` applies to a function or method",
                           "move it directly above the `func` it is for");
            continue;
        }
        bool target = vl >= 7 && !memcmp(v, "target=", 7);
        bool multi = vl >= 13 && !memcmp(v, "multiversion=", 13);
        if (target || multi) {
            unsigned features = 0;
            const char *pos = v + (target ? 7 : 13), *end = v + vl;
            bool valid = pos < end;
            while (valid && pos < end) {
                const char *comma = memchr(pos, ',', (size_t)(end - pos));
                const char *next = comma ? comma : end;
                size_t n = (size_t)(next - pos);
                unsigned feature = n == 9 && !memcmp(pos, "x86-64-v2", n) ? IRON_CPU_X86_V2 :
                                   n == 9 && !memcmp(pos, "x86-64-v3", n) ? IRON_CPU_X86_V3 :
                                   n == 9 && !memcmp(pos, "x86-64-v4", n) ? IRON_CPU_X86_V4 :
                                   n == 16 && !memcmp(pos, "x86-64-v3+pclmul", n) ? IRON_CPU_X86_V3_PCLMUL :
                                   n == 9 && !memcmp(pos, "arm64+aes", n) ? IRON_CPU_ARM_AES : 0;
                valid = feature && !(features & feature) && (!comma || (multi && comma + 1 < end));
                features |= feature;
                pos = comma ? comma + 1 : end;
            }
            Iron_FuncDecl *fd = n->kind == IRON_NODE_FUNC_DECL ? (Iron_FuncDecl *)n : NULL;
            if (!valid || !fd || fd->is_extern || dirs[i].trailing || fd->target_features || fd->multiversion) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_SIMD_TARGET, sp,
                               "invalid or conflicting SIMD target directive",
                               "use target=LEVEL or multiversion=LEVEL,... above a function definition");
            } else if (target) fd->target_features = (uint8_t)features;
            else fd->multiversion = (uint8_t)features;
            continue;
        }
        uint8_t fhint = (vl == 6 && memcmp(v, "inline", 6) == 0) ? IRON_HINT_INLINE
                      : (vl == 8 && memcmp(v, "noinline", 8) == 0) ? IRON_HINT_NOINLINE
                      : (vl == 4 && memcmp(v, "cold", 4) == 0) ? IRON_HINT_COLD : 0;
        if (fhint) {
            uint8_t *hp = n->kind == IRON_NODE_FUNC_DECL ? &((Iron_FuncDecl *)n)->hints
                        : n->kind == IRON_NODE_METHOD_DECL ? &((Iron_MethodDecl *)n)->hints
                        : NULL;
            if (hp && !dirs[i].trailing) {
                *hp |= fhint;
                if ((*hp & IRON_HINT_INLINE) && (*hp & IRON_HINT_NOINLINE) && !p->quiet_hints)
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_WARNING,
                                   IRON_WARN_UNKNOWN_IRON_HINT, sp,
                                   "`//iron:inline` and `//iron:noinline` contradict each other",
                                   "keep one of them");
                continue;
            }
            if (p->quiet_hints) continue;
            snprintf(msg, sizeof(msg), "`//iron:%.*s` applies to a function or method",
                     (int)vl, v);
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_WARNING,
                           IRON_WARN_UNKNOWN_IRON_HINT, sp,
                           iron_arena_strdup(p->arena, msg, strlen(msg)),
                           "move it directly above the `func` it is for");
            continue;
        }
        /* `//iron:noborrow: <reason>`: the reason stays in the directive,
         * where the borrow checker reads it (borrow_config.h). */
        uint8_t bhint = (vl == 6 && memcmp(v, "borrow", 6) == 0) ? IRON_HINT_BORROW
                      : ((vl == 8 || (vl > 8 && v[8] == ':')) && memcmp(v, "noborrow", 8) == 0)
                            ? IRON_HINT_NOBORROW : 0;
        if (bhint) {
            /* On a patch the hint would be ambiguous: its methods are
             * flattened next to the target's, so each takes its own. */
            uint8_t *hp = n->kind == IRON_NODE_FUNC_DECL ? &((Iron_FuncDecl *)n)->hints
                        : n->kind == IRON_NODE_METHOD_DECL ? &((Iron_MethodDecl *)n)->hints
                        : (n->kind == IRON_NODE_OBJECT_DECL && !((Iron_ObjectDecl *)n)->is_patch)
                              ? &((Iron_ObjectDecl *)n)->hints
                        : NULL;
            if (hp && !dirs[i].trailing) {
                bool had_both = (*hp & IRON_HINT_BORROW) && (*hp & IRON_HINT_NOBORROW);
                *hp |= bhint;
                if (!had_both && (*hp & IRON_HINT_BORROW) && (*hp & IRON_HINT_NOBORROW))
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_BORROW_CONFIG, sp,
                                   "`//iron:borrow` and `//iron:noborrow` contradict each other",
                                   "keep one of them");
                continue;
            }
            if (p->quiet_hints) continue;
            snprintf(msg, sizeof(msg),
                     "`//iron:%.*s` applies to a function, a method or an object", (int)vl, v);
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_WARNING,
                           IRON_WARN_UNKNOWN_IRON_HINT, sp,
                           iron_arena_strdup(p->arena, msg, strlen(msg)),
                           "move it directly above the `func` or `object` it is for");
            continue;
        }
        if (vl >= 4 && memcmp(v, "caps", 4) == 0 &&
            (vl == 4 || v[4] == ' ' || v[4] == '\t')) {
            /* A capability bound (analyzer/caps.h). The text stays in the
             * declaration's directives; the effects pass reads and checks
             * it, since what it means depends on whether the function has
             * an Iron body. */
            if (!dirs[i].trailing &&
                (n->kind == IRON_NODE_FUNC_DECL || n->kind == IRON_NODE_METHOD_DECL ||
                 n->kind == IRON_NODE_OBJECT_DECL))
                continue;
            if (p->quiet_hints) continue;
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_CAPS_HINT, sp,
                           dirs[i].trailing
                               ? "`//iron:caps` must be above the declaration it bounds"
                               : "`//iron:caps` applies to a function, a method or an object",
                           "move it directly above the `func` or `object` it is for");
            continue;
        }
        bool must_end = vl == 8 && memcmp(v, "must_end", 8) == 0;
        if (must_end || (vl == 5 && memcmp(v, "lends", 5) == 0)) {
            bool own = iron_origin_may_declare_summary(sp.filename);
            if (own && n->kind == IRON_NODE_METHOD_DECL && !dirs[i].trailing) {
                ((Iron_MethodDecl *)n)->hints |= must_end ? IRON_HINT_MUST_END : IRON_HINT_LENDS;
                continue;
            }
            if (p->quiet_hints) continue;
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_SUMMARY, sp,
                           own ? "this directive must be directly above a method"
                           : must_end ? "`//iron:must_end` outside the standard library: only the library "
                                        "can ask for its values to be ended by a call"
                                      : "`//iron:lends` outside the standard library: a method returns a "
                                        "view of a view, String or list parameter",
                           own ? "move it directly above the method" : "remove it");
            continue;
        }
        if (vl >= 7 && memcmp(v, "summary", 7) == 0 &&
            (vl == 7 || v[7] == ' ' || v[7] == '\t')) {
            /* A declared borrow-check summary. The text stays in the
             * declaration's directives; iron_borrow_summaries_build reads
             * and validates it, since that needs to know whether the
             * function has an Iron body. */
            if (!dirs[i].trailing &&
                (n->kind == IRON_NODE_FUNC_DECL || n->kind == IRON_NODE_METHOD_DECL))
                continue;
            if (p->quiet_hints) continue;
            if (!iron_origin_may_declare_summary(sp.filename)) {
                /* Outside the standard library and library stubs it is
                 * never right, wherever it stands (#1132). */
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_SUMMARY, sp,
                               "`//iron:summary` outside the standard library: summaries are "
                               "inferred for Iron code and declared only by the standard library",
                               "remove it");
                continue;
            }
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_SUMMARY, sp,
                           dirs[i].trailing
                               ? "`//iron:summary` must be above the function it describes"
                               : "`//iron:summary` applies to a function or method with no Iron body",
                           "move it directly above the runtime declaration it describes");
            continue;
        }
        if (vl >= 5 && memcmp(v, "stamp", 5) == 0 &&
            (vl == 5 || v[5] == ' ' || v[5] == '\t')) {
            /* The stamp a library's build recorded in its stub. Like a
             * summary it stays in the directives: iron_borrow_stub_check
             * validates it, since only a stub may carry one. */
            if (!dirs[i].trailing &&
                (n->kind == IRON_NODE_FUNC_DECL || n->kind == IRON_NODE_METHOD_DECL ||
                 n->kind == IRON_NODE_OBJECT_DECL ||
                 /* what a global that holds a function holds (#3420) */
                 ((n->kind == IRON_NODE_VAL_DECL || n->kind == IRON_NODE_VAR_DECL) &&
                  iron_origin_is_library_stub(sp.filename))))
                continue;
            if (p->quiet_hints) continue;
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_SUMMARY, sp,
                           dirs[i].trailing
                               ? "`//iron:stamp` must be above the function it describes"
                               : "`//iron:stamp` applies to a function, a method or an object of a library stub",
                           "the compiler writes it in the `.iron-stub` of a library");
            continue;
        }
        bool changes = vl >= 7 && memcmp(v, "changes", 7) == 0;
        if ((changes || (vl >= 7 && memcmp(v, "clashes", 7) == 0)) &&
            (vl == 7 || v[7] == ' ' || v[7] == '\t')) {
            /* What a function of a library changes, and what it holds
             * meanwhile, written by the library's build in its stub
             * (analyzer/borrow_stub.h); the borrow checker reads both from
             * the directives. */
            if (!dirs[i].trailing && iron_origin_is_library_stub(sp.filename) &&
                (n->kind == IRON_NODE_FUNC_DECL || n->kind == IRON_NODE_METHOD_DECL))
                continue;
            if (p->quiet_hints) continue;
            snprintf(msg, sizeof(msg),
                     !iron_origin_is_library_stub(sp.filename)
                         ? "`//iron:%s` outside a library stub"
                         : dirs[i].trailing
                               ? "`//iron:%s` must be above the function it describes"
                               : "`//iron:%s` applies to a function or a method of a library stub",
                     changes ? "changes" : "clashes");
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_SUMMARY, sp,
                           iron_arena_strdup(p->arena, msg, strlen(msg)),
                           changes
                               ? "the compiler writes it in the `.iron-stub` of a library; what a "
                                 "function changes is read from its body"
                               : "the compiler writes it in the `.iron-stub` of a library; what a "
                                 "function holds while it makes a change is read from its body");
            continue;
        }
        if (vl > 6 && memcmp(v, "align=", 6) == 0) {
            const char *av = v + 6;
            size_t al = vl - 6;
            uint16_t *ap = n->kind == IRON_NODE_OBJECT_DECL ? &((Iron_ObjectDecl *)n)->align
                         : n->kind == IRON_NODE_FIELD ? &((Iron_Field *)n)->align
                         : n->kind == IRON_NODE_VAL_DECL ? &((Iron_ValDecl *)n)->align
                         : n->kind == IRON_NODE_VAR_DECL ? &((Iron_VarDecl *)n)->align
                         : NULL;
            unsigned val = parse_alignment(av, al);
            if (!val) {
                snprintf(msg, sizeof(msg),
                         "invalid alignment `//iron:%.*s`: use a power of two from 1 to 4096, "
                         "or cacheline", (int)(vl > 120 ? 120 : vl), v);
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, sp,
                               iron_arena_strdup(p->arena, msg, strlen(msg)),
                               "for example //iron:align=64 or //iron:align=cacheline");
                continue;
            }
            if (ap && (!dirs[i].trailing || n->kind == IRON_NODE_FIELD)) {
                *ap = (uint16_t)val;
                continue;
            }
            if (p->quiet_hints) continue;
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_WARNING,
                           IRON_WARN_UNKNOWN_IRON_HINT, sp,
                           "`//iron:align` applies to an object, a field or a val / var binding",
                           "move it directly above the declaration it is for");
            continue;
        }
        if (p->quiet_hints) continue;
        snprintf(msg, sizeof(msg), "unknown compiler hint `//iron:%.*s`",
                 (int)(vl > 120 ? 120 : vl), v);
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_WARNING,
                       IRON_WARN_UNKNOWN_IRON_HINT, sp,
                       iron_arena_strdup(p->arena, msg, strlen(msg)),
                       "the known hints are: fusible, inline, noinline, cold, borrow, noborrow, caps, summary, align=N, target=LEVEL, multiversion=LEVEL,...");
    }
}

/* Attaches a comment run, and the trailing directive of the node's first
 * line, to `n`. A node that already has documentation or directives (a
 * member parsed by iron_parse_decl, then by its block loop) keeps them. */
static void iron_apply_doc_run(Iron_Parser *p, Iron_Node *n, Iron_DocRun run) {
    const char **doc; Iron_Directive **dirs; int *count;
    if (!iron_doc_slots(n, &doc, &dirs, &count)) {
        /* A hint above a declaration that takes none still gets checked. */
        if (n && n->kind != IRON_NODE_ERROR && run.dir_count > 0)
            iron_apply_iron_hints(p, n, run.dirs, run.dir_count);
        return;
    }
    if (!*doc && run.text) *doc = run.text;
    if (*count > 0) return;

    /* A field accepts a trailing directive even in a compact one-line object.
     * Other declarations are scanned only from the first token on their line,
     * solely so a misplaced trailing `//iron:` can be diagnosed. */
    const Iron_Token *trail = NULL;
    int a = run.anchor;
    if (a >= 0 && a < p->token_count &&
        (n->kind == IRON_NODE_FIELD || a == 0 ||
         p->tokens[a - 1].kind == IRON_TOK_NEWLINE)) {
        for (int j = a; j < p->token_count; j++) {
            Iron_TokenKind k = p->tokens[j].kind;
            if (k == IRON_TOK_EOF) break;
            if (k != IRON_TOK_NEWLINE) continue;
            uint8_t c = p->tokens[j].comment;
            if ((c & IRON_COMMENT_DIRECTIVE) && !(c & IRON_COMMENT_OWN_LINE))
                trail = &p->tokens[j];
            break;
        }
    }
    /* Only fields accept a trailing directive. Other declarations accept
     * directives from the own-line run above them. A trailing `//iron:` on
     * a non-field is still diagnosed as a misplaced compiler hint, but is
     * not stored on the declaration (#690, #691). */
    bool attach_trail = trail && n->kind == IRON_NODE_FIELD;
    int total = run.dir_count + (attach_trail ? 1 : 0);
    if (trail && !attach_trail && trail->value &&
        strncmp(trail->value, "iron:", 5) == 0) {
        Iron_Directive misplaced;
        iron_directive_from_text(p->arena, trail->value, trail->line, true,
                                 &misplaced);
        iron_apply_iron_hints(p, n, &misplaced, 1);
    }
    if (total == 0) return;
    Iron_Directive *all = (Iron_Directive *)iron_arena_alloc(
        p->arena, sizeof(Iron_Directive) * (size_t)total, _Alignof(Iron_Directive));
    if (!all) return;
    for (int i = 0; i < run.dir_count; i++) all[i] = run.dirs[i];
    if (attach_trail) {
        iron_directive_from_text(p->arena, trail->value ? trail->value : "",
                                 trail->line, true, &all[run.dir_count]);
    }
    *dirs  = all;
    *count = total;
    iron_apply_iron_hints(p, n, all, total);
}

/* Return current token and advance; automatically skips newlines after */
static Iron_Token *iron_advance(Iron_Parser *p) {
    Iron_Token *t = iron_current(p);
    if (p->pos < p->token_count - 1) p->pos++;
    /* skip newlines that immediately follow so callers don't have to */
    iron_skip_newlines(p);
    return t;
}

static bool iron_check(Iron_Parser *p, Iron_TokenKind kind) {
    return iron_peek(p) == kind;
}

/* True if the current token can appear as a function/method name. */
static bool iron_check_name(Iron_Parser *p) {
    Iron_TokenKind k = iron_peek(p);
    return k == IRON_TOK_IDENTIFIER;
}

/* Phase 85 INIT-03 + Phase 16 v4 keywords: accept IDENTIFIER, INIT, COPY,
 * and DROP as bare-name tokens in the slots where downstream code treats
 * the token as a name. The object-block body loop explicitly branches
 * on IRON_TOK_INIT, IRON_TOK_COPY, and IRON_TOK_DROP BEFORE calling this
 * helper so the keywords win as block-introducers inside `object X { ... }`.
 * NOCOPY is NOT included here — it is an object-decl modifier (parsed
 * at the top-level decl loop), not a name-position token. UNCHECKED and
 * WEAK are NOT included — they are pointer-type-position keywords that
 * never appear in name slots. */
static bool iron_check_name_or_block_kw(Iron_Parser *p) {
    Iron_TokenKind k = iron_peek(p);
    return k == IRON_TOK_IDENTIFIER
        || k == IRON_TOK_INIT
        || k == IRON_TOK_COPY
        || k == IRON_TOK_DROP;
}

/* Phase 33 STDLIB-05: decl-only widening of the method-name slot to also accept
 * the `null` and `free` KEYWORD tokens, so stdlib `func Box.null[T]()` /
 * `func Box.free[T]()` (box.iron) parse under the `patch object` form. This is
 * SEPARATE from iron_check_name_or_block_kw on purpose: that shared helper is
 * also used at expression-level field/method-access sites (e.g. parser.c ~1035,
 * ~1919) where widening to null/free would change user-code parse semantics
 * (`x.null` / `x.free` have user-code blast-radius). This predicate is used
 * ONLY at the two declaration/patch-body method-name sites (the standalone-form
 * decl site and the patch-body func site). Keyword tokens carry their lexeme as
 * `value` (lexer make-token), so downstream by-name dispatch (typecheck.c
 * strcmp(method,"free")/"null") works unchanged once the token reaches it. */
static bool iron_check_method_name_decl(Iron_Parser *p) {
    Iron_TokenKind k = iron_peek(p);
    return iron_check_name_or_block_kw(p)   /* IDENTIFIER/INIT/COPY/DROP */
        || k == IRON_TOK_NULL_KW            /* allow Box.null */
        || k == IRON_TOK_FREE;              /* allow Box.free */
}

/* Phase 37: expression-side counterpart of iron_check_method_name_decl for
 * the ONE Pratt `.`-postfix name slot (iron_parse_expr_prec_impl). Widens
 * the accepted set with the `null` / `free` KEYWORD tokens so calls to the
 * stdlib Box surface parse: `Box.null()`, `b.free()`. Scope is deliberately
 * limited to the token AFTER an already-consumed `.` in expression position:
 *  - bare `null` stays a primary (IRON_NODE_NULL_LIT, iron_parse_primary),
 *    so `x != null` comparisons are untouched;
 *  - statement-head `free <expr>` / `defer free <expr>` dispatch on
 *    IRON_TOK_FREE before any expression parsing starts and can never
 *    reach this slot;
 *  - decl-side name slots (param names ~1089, array-extension method
 *    names ~3578, in-block method names ~4186) keep the narrow
 *    iron_check_name_or_block_kw on purpose.
 * Keyword tokens carry their lexeme as `value` (lexer make-token), so the
 * postfix code's name strdup yields "null"/"free" for by-name dispatch. */
static bool iron_check_method_name_expr(Iron_Parser *p) {
    Iron_TokenKind k = iron_peek(p);
    if (k == IRON_TOK_WEAK || k == IRON_TOK_SHARED) {
        int next = p->pos + 1;
        while (next < p->token_count && p->tokens[next].kind == IRON_TOK_NEWLINE) next++;
        return next < p->token_count && p->tokens[next].kind == IRON_TOK_LPAREN;
    }
    return iron_check_name_or_block_kw(p)   /* IDENTIFIER/INIT/COPY/DROP */
        || k == IRON_TOK_NULL_KW            /* allow Box.null() / b.null */
        || k == IRON_TOK_FREE;              /* allow b.free() */
}

static bool iron_match(Iron_Parser *p, Iron_TokenKind kind) {
    if (iron_check(p, kind)) { iron_advance(p); return true; }
    return false;
}

/* Build an Iron_Span from a single token.
 * Phase 93 VIS-03: prefer t->filename when set (lexer recognized a
 * `-- @file: <name>` marker and re-tagged subsequent tokens). Falls back
 * to the parser's own filename for the common single-source case. */
static Iron_Span iron_token_span(Iron_Parser *p, Iron_Token *t) {
    const char *fname = (t->filename != NULL) ? t->filename : p->filename;
    return iron_span_make(fname,
                          t->line, t->col,
                          t->line, t->col + (t->len > 0 ? t->len - 1 : 0));
}

/* The span of the last token consumed (newlines and doc comments are
 * skipped), or `start` when nothing at or after `start` was consumed.
 * A node that ends where its last token ends uses this rather than the
 * current token, which is already the next construct (#362: a field's
 * span ran into the next declaration through its type annotation). */
static Iron_Span iron_prev_token_span(Iron_Parser *p, Iron_Span start) {
    int i = (p->pos < p->token_count ? p->pos : p->token_count) - 1;
    while (i >= 0 && (p->tokens[i].kind == IRON_TOK_NEWLINE ||
                      p->tokens[i].kind == IRON_TOK_DOC_COMMENT ||
                      p->tokens[i].kind == IRON_TOK_EOF)) i--;
    if (i < 0) return start;
    Iron_Token *t = &p->tokens[i];
    if (t->line < start.line || (t->line == start.line && t->col < start.col)) {
        return start;
    }
    return iron_token_span(p, t);
}

/* Emit a diagnostic. In CLI mode we suppress cascading errors while in
 * error-recovery so the user sees a clean error list (HARD-11 parity). In
 * LSP mode (HARD-02) suppression is disabled: LSP clients dedupe. */
static void iron_emit_diag_help(Iron_Parser *p, int code, Iron_Span sp, const char *msg,
                                const char *help) {
    /* Only the first error of a statement is reported: the rest of a
     * broken statement produces follow-on errors about the same mistake. */
    if ((p->in_error_recovery || p->stmt_errored) && p->mode != IRON_ANALYSIS_MODE_LSP) {
        return;
    }
    p->stmt_errored = true;
    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, code, sp, msg, help);
}

static void iron_emit_diag(Iron_Parser *p, int code, Iron_Span sp, const char *msg) {
    iron_emit_diag_help(p, code, sp, msg, NULL);
}

/* Skip what is left of a statement that reported an error, up to the end of
 * its line or the brace closing its block, stepping over nested brackets,
 * so the next statement starts at a statement boundary. */
static void iron_skip_rest_of_stmt(Iron_Parser *p) {
    int depth = 0;
    while (iron_peek(p) != IRON_TOK_EOF) {
        Iron_TokenKind k = iron_peek(p);
        if (depth == 0 && (k == IRON_TOK_NEWLINE || k == IRON_TOK_RBRACE)) return;
        if (k == IRON_TOK_LPAREN || k == IRON_TOK_LBRACKET || k == IRON_TOK_LBRACE) depth++;
        if (k == IRON_TOK_RPAREN || k == IRON_TOK_RBRACKET || k == IRON_TOK_RBRACE) depth--;
        if (depth < 0) depth = 0;   /* a stray closer: drop it */
        p->pos++;
    }
}

/* Emit a diagnostic and return NULL; used by iron_expect on failure */
static Iron_Token *iron_expect(Iron_Parser *p, Iron_TokenKind kind) {
    if (iron_check(p, kind)) return iron_advance(p);
    Iron_Token *cur = iron_current(p);
    Iron_Span   sp  = iron_token_span(p, cur);
    /* Choose an appropriate error code */
    int code = IRON_ERR_UNEXPECTED_TOKEN;
    if (kind == IRON_TOK_RBRACE) code = IRON_ERR_EXPECTED_RBRACE;
    if (kind == IRON_TOK_RPAREN) code = IRON_ERR_EXPECTED_RPAREN;
    if (kind == IRON_TOK_COLON)  code = IRON_ERR_EXPECTED_COLON;
    if (kind == IRON_TOK_ARROW)  code = IRON_ERR_EXPECTED_ARROW;
    /* Say what was found and what was expected: "unexpected token" alone
     * left the reader to guess both. */
    const char *found = cur->kind == IRON_TOK_NEWLINE ? "end of line"
                      : cur->kind == IRON_TOK_EOF     ? "end of file"
                      : (cur->value && cur->value[0]) ? cur->value
                      : iron_token_spelling(cur->kind);
    char msg[200];
    snprintf(msg, sizeof(msg), "unexpected %s%s%s, expected '%s'",
             (cur->kind == IRON_TOK_NEWLINE || cur->kind == IRON_TOK_EOF) ? "" : "token '",
             found,
             (cur->kind == IRON_TOK_NEWLINE || cur->kind == IRON_TOK_EOF) ? "" : "'",
             iron_token_spelling(kind));
    const char *msg_copy = iron_arena_strdup(p->arena, msg, strlen(msg));
    iron_emit_diag(p, code, sp, msg_copy ? msg_copy : "unexpected token");
    return NULL;
}

/* HARD-09: shared static ErrorNode sentinel used when arena allocation fails
 * inside iron_make_error itself — we cannot recurse into iron_make_error on
 * its own OOM path, so a process-wide zero-span sentinel is returned instead.
 * Consumers only read kind + span; both are valid on the sentinel.
 * The sentinel is never freed (static storage duration, init via C runtime). */
static Iron_ErrorNode s_parser_oom_sentinel = {
    .span = { .filename = NULL, .line = 0, .col = 0, .end_line = 0, .end_col = 0 },
    .kind = IRON_NODE_ERROR,
};

/* Create an ErrorNode at the current position.
 * HARD-09 REPLACE: on arena OOM, return the static sentinel rather than
 * aborting. The caller sees a valid IRON_NODE_ERROR node; downstream
 * passes already tolerate IRON_NODE_ERROR via the ErrorNode-tolerance
 * added in Plan 02. */
static Iron_Node *iron_make_error(Iron_Parser *p) {
    Iron_ErrorNode *n = ARENA_ALLOC(p->arena, Iron_ErrorNode);
    if (!n) {
        /* HARD-09 REPLACE (audit: parser.c:187 row) — OOM fallback to
         * process-wide sentinel. No recursion, no abort. */
        p->in_error_recovery = true;
        return (Iron_Node *)&s_parser_oom_sentinel;
    }
    n->span = iron_token_span(p, iron_current(p));
    n->kind = IRON_NODE_ERROR;
    n->resolved_type = NULL;
    return (Iron_Node *)n;
}

/* Synchronize to a top-level declaration boundary after an error */
static void iron_parser_sync_toplevel(Iron_Parser *p) {
    while (iron_peek(p) != IRON_TOK_EOF) {
        Iron_TokenKind k = iron_peek(p);
        if (k == IRON_TOK_FUNC      ||
            k == IRON_TOK_OBJECT    ||
            k == IRON_TOK_INTERFACE ||
            k == IRON_TOK_ENUM      ||
            k == IRON_TOK_IMPORT    ||
            k == IRON_TOK_VAL       ||
            k == IRON_TOK_VAR       ||
            k == IRON_TOK_PRIVATE) return;
        p->pos++;
        iron_skip_newlines(p);
    }
}

/* Synchronize to a statement boundary after an error */
static void iron_parser_sync_stmt(Iron_Parser *p) {
    while (iron_peek(p) != IRON_TOK_EOF) {
        Iron_TokenKind k = iron_peek(p);
        if (k == IRON_TOK_RBRACE ||
            k == IRON_TOK_VAL    ||
            k == IRON_TOK_VAR    ||
            k == IRON_TOK_IF     ||
            k == IRON_TOK_WHILE  ||
            k == IRON_TOK_FOR    ||
            k == IRON_TOK_MATCH  ||
            k == IRON_TOK_RETURN ||
            k == IRON_TOK_BREAK  ||
            k == IRON_TOK_CONTINUE ||
            k == IRON_TOK_DEFER  ||
            k == IRON_TOK_FREE   ||
            k == IRON_TOK_LEAK   ||
            k == IRON_TOK_SPAWN) return;
        p->pos++;
        iron_skip_newlines(p);
    }
}

/* Synchronize after an error inside a brace-delimited member body, guaranteeing
 * forward progress.
 *
 * iron_parser_sync_stmt returns immediately when the cursor already sits on a
 * sync token, so a body loop that emits a diagnostic and re-dispatches on the
 * same token spins forever. That is reachable from ordinary malformed input:
 * `object A { return 1 }` lands the cursor on RETURN, which the object-body
 * loop treats as a field with no val/var, emitting E0176 and re-syncing onto
 * RETURN without moving — an unbounded diagnostic stream that exhausts memory
 * and takes the whole process down.
 *
 * RBRACE and EOF are left alone: both terminate the caller's loop, so stepping
 * over them would swallow the body terminator instead of ending the spin. */
static void iron_parser_sync_member(Iron_Parser *p) {
    int before = p->pos;
    iron_parser_sync_stmt(p);
    if (p->pos != before) return;                 /* already made progress */
    if (iron_check(p, IRON_TOK_RBRACE) ||
        iron_check(p, IRON_TOK_EOF)) return;      /* caller's loop stops here */
    p->pos++;                                     /* step over the stuck token */
    iron_skip_newlines(p);
    iron_parser_sync_stmt(p);
}

/* ── Type annotation ─────────────────────────────────────────────────────── */

/* Parse: TypeName[?][GenericArgs] or [TypeName; Size] or [TypeName] or func(T)->R
 *        or (T0, T1, ...) — Phase 59 01d tuple type. */
/* HARD-08: wrapper performs the recursion-depth guard (increment on entry,
 * decrement on every return path from _impl). Callers still invoke the
 * unsuffixed name (iron_parse_type_annotation); the _impl body is the
 * pre-HARD-08 body verbatim. */
/* The type written after `->`: the result of a function, method, lambda,
 * interface method or function type. The one place a bare `Void` is a
 * type of its own (E0388 elsewhere). */
static Iron_Node *parse_result_type(Iron_Parser *p) {
    Iron_Node *n = iron_parse_type_annotation(p);
    if (n && n->kind == IRON_NODE_TYPE_ANNOTATION)
        ((Iron_TypeAnnotation *)n)->is_result = true;
    return n;
}

static Iron_Node *iron_parse_type_annotation(Iron_Parser *p) {
    if (iron_parser_depth_exceeded(p)) {
        return iron_make_error(p);
    }
    p->recur_depth++;
    Iron_Node *r = iron_parse_type_annotation_impl(p);
    p->recur_depth--;
    return r;
}

static Iron_Node *iron_parse_type_annotation_impl(Iron_Parser *p) {
    /* HARD-05: cancel poll at function entry (cheap, 1ns when flag is NULL). */
    if (iron_cancel_requested(p->cancel_flag)) {
        return iron_make_error(p);
    }

    /* Wrap the inner type annotation for resolve_type_annotation. */
    if (iron_check(p, IRON_TOK_WEAK)) {
        Iron_Token *weak_tok = iron_current(p);
        iron_advance(p);  /* consume `weak` */
        Iron_Node *inner_ann = iron_parse_type_annotation(p);
        Iron_TypeAnnotation *outer = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
        if (!outer) {
            p->in_error_recovery = true;
            return iron_make_error(p);
        }
        memset(outer, 0, sizeof(*outer));
        outer->kind         = IRON_NODE_TYPE_ANNOTATION;
        outer->span         = iron_span_merge(iron_token_span(p, weak_tok),
                                              inner_ann ? inner_ann->span
                                                        : iron_token_span(p, weak_tok));
        outer->is_weak_rc   = true;
        outer->weak_rc_inner = inner_ann;
        if (inner_ann && inner_ann->kind == IRON_NODE_TYPE_ANNOTATION &&
            ((Iron_TypeAnnotation *)inner_ann)->is_nullable) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_RC_BAD_POSITION, outer->span,
                           "a weak handle cannot be optional",
                           "use `weak T` and write `weak null` for an empty handle");
        }
        return (Iron_Node *)outer;
    }

    /* Phase 21 POL-03: heap keyword is illegal in type-annotation position.
     * Consume + recover so the rest of the annotation parses cleanly.
     * Placement: BEFORE the Phase 20 leading-`?` and leading-`*` guards so
     * that `?heap T` and `*heap T` also trigger this check via the recursive
     * call that re-enters this impl from the `?` / `*` handlers (Pitfall 6). */
    if (iron_check(p, IRON_TOK_HEAP)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_HEAP_BAD_POSITION,
                       iron_token_span(p, iron_current(p)),
                       "`heap` only valid at allocation expression"
                       " \342\200\224 got `heap` in type annotation",
                       NULL);
        iron_advance(p);  /* consume `heap`, re-parse as if absent */
    }

    /* `shared T`: a strong reference-counted handle. Stored in fields, passed
     * to parameters and returned like any other type; copies retain. */
    if (iron_check(p, IRON_TOK_SHARED)) {
        Iron_Token *rc_tok = iron_current(p);
        iron_advance(p);  /* consume `shared` */
        Iron_Node *inner_ann = iron_parse_type_annotation(p);
        Iron_TypeAnnotation *outer = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
        if (!outer) {
            p->in_error_recovery = true;
            return iron_make_error(p);
        }
        memset(outer, 0, sizeof(*outer));
        outer->kind     = IRON_NODE_TYPE_ANNOTATION;
        outer->span     = iron_span_merge(iron_token_span(p, rc_tok),
                                          inner_ann ? inner_ann->span
                                                    : iron_token_span(p, rc_tok));
        outer->is_rc    = true;
        outer->rc_inner = inner_ann;
        return (Iron_Node *)outer;
    }

    Iron_Token *start = iron_current(p);

    /* A leading question mark makes a pointer nullable. */
    if (iron_check(p, IRON_TOK_QUESTION)) {
        Iron_Span q_span = iron_token_span(p, iron_current(p));
        iron_advance(p);  /* consume `?` */
        /* Diagnose a nullable shared handle before parsing its inner type. */
        if (iron_check(p, IRON_TOK_SHARED)) {
            Iron_Span rc_span = iron_token_span(p, iron_current(p));
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_RC_BAD_POSITION,
                           iron_span_merge(q_span, rc_span),
                           "a shared handle cannot be nullable (`?shared T`); use `weak T`",
                           NULL);
            iron_advance(p);  /* consume `shared`; recover by parsing inner */
            /* Already reported: return the inner type so the leading-`?`
             * check below does not add a second error. */
            return iron_parse_type_annotation(p);
        }
        Iron_Node *inner = iron_parse_type_annotation(p);
        if (inner && inner->kind == IRON_NODE_TYPE_ANNOTATION) {
            Iron_TypeAnnotation *ia = (Iron_TypeAnnotation *)inner;
            if (ia->is_pointer && ia->is_nullable) {
                /* `??*T` read as `?*T`. */
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN, q_span,
                               "a pointer type takes one leading '?'", NULL);
                return inner;
            }
            /* Only the specializer can put a leading '?' on a function.
             * A trailing one in source still belongs to its result. */
            if (ia->is_pointer || (p->generic_instance && ia->is_func)) {
                ia->is_nullable = true;
                ia->span = iron_span_merge(q_span, ia->span);
                return inner;
            }
        }
        /* Leading `?` on a non-pointer is malformed — trailing-`?` is the
         * canonical form for `Int?` / `String?`. */
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN, q_span,
                       "leading '?' is only valid before a pointer type "
                       "(use 'T?' for nullable non-pointer types)", NULL);
        return inner ? inner : iron_make_error(p);
    }

    if (iron_check(p, IRON_TOK_STAR)) {
        Iron_Span star_span = iron_token_span(p, iron_current(p));
        iron_advance(p);  /* consume `*` */
        bool is_unchecked = iron_match(p, IRON_TOK_UNCHECKED);
        Iron_Node *pointee = iron_parse_type_annotation(p);
        Iron_TypeAnnotation *ann = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
        if (!ann) { /* HARD-09 REPLACE (iron_parse_type_annotation pointer) */ p->in_error_recovery = true; return iron_make_error(p); }
        memset(ann, 0, sizeof(*ann));
        ann->kind            = IRON_NODE_TYPE_ANNOTATION;
        ann->name            = "*";
        ann->is_pointer      = true;
        ann->is_unchecked    = is_unchecked; /* Phase 25 PTR-02 (Plan 25-01) */
        ann->pointer_pointee = pointee;
        ann->span = iron_span_merge(star_span,
                                    pointee ? pointee->span : star_span);
        return (Iron_Node *)ann;
    }

    /* Phase 59 01d: Tuple type (T0, T1, ...) — arity >= 2 enforced. */
    if (iron_check(p, IRON_TOK_LPAREN)) {
        Iron_Span start_span = iron_token_span(p, iron_current(p));
        iron_advance(p);  /* consume ( */
        iron_skip_newlines(p);
        Iron_Node **elems = NULL;  /* stb_ds */
        while (!iron_check(p, IRON_TOK_RPAREN) && !iron_check(p, IRON_TOK_EOF)) {
            /* HARD-05: cancel poll at top of tuple-elements loop. */
            if (iron_cancel_requested(p->cancel_flag)) { arrfree(elems); return iron_make_error(p); }
            Iron_Node *elem_ty = iron_parse_type_annotation(p);
            arrput(elems, elem_ty);
            iron_skip_newlines(p);
            if (!iron_check(p, IRON_TOK_COMMA)) break;
            iron_advance(p);  /* consume , */
            iron_skip_newlines(p);
        }
        iron_expect(p, IRON_TOK_RPAREN);
        int count = (int)arrlen(elems);
        if (count < 2) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN, start_span,
                           "tuple types must have arity >= 2; "
                           "use a plain type for single values", NULL);
            arrfree(elems);
            return iron_make_error(p);
        }
        Iron_Node **arena_elems = AST_ARR(elems);
        if (!arena_elems) { /* HARD-09 REPLACE (iron_parse_type_annotation tuple elems) */ p->in_error_recovery = true; return iron_make_error(p); }

        Iron_TypeAnnotation *ann = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
        if (!ann) { /* HARD-09 REPLACE (iron_parse_type_annotation tuple) */ p->in_error_recovery = true; return iron_make_error(p); }
        memset(ann, 0, sizeof(*ann));
        ann->kind             = IRON_NODE_TYPE_ANNOTATION;
        ann->span             = iron_span_merge(start_span,
                                                iron_prev_token_span(p, start_span));
        ann->is_tuple         = true;
        ann->tuple_elems      = arena_elems;
        ann->tuple_elem_count = count;
        /* `(A, B)?`: an optional tuple (#1479). One `?` only, as for a
         * named type: `(A, B)??` stays an error. */
        if (iron_match(p, IRON_TOK_QUESTION)) {
            ann->is_nullable = true;
            ann->span = iron_span_merge(start_span, iron_prev_token_span(p, start_span));
        }
        return (Iron_Node *)ann;
    }

    /* Array type: [T] or [T; N] or [func(T)->R] */
    if (iron_match(p, IRON_TOK_LBRACKET)) {
        Iron_TypeAnnotation *ann = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
        if (!ann) { /* HARD-09 REPLACE (iron_parse_type_annotation array) */ p->in_error_recovery = true; return iron_make_error(p); }
        memset(ann, 0, sizeof(*ann));
        ann->kind              = IRON_NODE_TYPE_ANNOTATION;
        ann->is_array          = true;
        ann->is_nullable       = false;
        ann->generic_args      = NULL;
        ann->generic_arg_count = 0;
        ann->array_size        = NULL;

        /* Initialize func-type fields */
        ann->is_func           = false;
        ann->func_params       = NULL;
        ann->func_param_count  = 0;
        ann->func_return       = NULL;

        /* Phase 48: Initialize layout annotation fields */
        ann->layout_hint       = IRON_LAYOUT_HINT_NONE;
        ann->is_unordered      = false;

        /* Parse the element before the array's layout, size and optional '?'. */
        if (iron_check(p, IRON_TOK_FUNC) || iron_check(p, IRON_TOK_THREADSAFE)) {
            /* Parse func type as array element: [func(T) -> R] */
            Iron_Node *elem = iron_parse_type_annotation(p);
            if (elem && elem->kind == IRON_NODE_TYPE_ANNOTATION) {
                Iron_TypeAnnotation *elem_ann = (Iron_TypeAnnotation *)elem;
                ann->name             = "func";
                ann->is_func          = elem_ann->is_func;
                ann->is_threadsafe    = elem_ann->is_threadsafe;
                ann->func_params      = elem_ann->func_params;
                ann->func_param_count = elem_ann->func_param_count;
                ann->func_return      = elem_ann->func_return;
            } else {
                ann->name = "<error>";
            }
        } else if (iron_check(p, IRON_TOK_SHARED) || iron_check(p, IRON_TOK_WEAK) ||
                   iron_check(p, IRON_TOK_LBRACKET) || iron_check(p, IRON_TOK_STAR) ||
                   iron_check(p, IRON_TOK_QUESTION) || iron_check(p, IRON_TOK_LPAREN)) {
            /* Keep the leading '?' of [?*T] on the pointer, even in [?*T]?. */
            ann->array_elem_ann = iron_parse_type_annotation(p);
            ann->name = NULL;
        } else if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected type name in array type", NULL);
            /* CRITICAL FIX: skip forward to ] to prevent infinite loop */
            while (!iron_check(p, IRON_TOK_RBRACKET) && !iron_check(p, IRON_TOK_EOF)) {
                iron_advance(p);
            }
            ann->name = "<error>";
        } else {
            int saved_pos = p->pos;
            Iron_Token *name_tok = iron_advance(p);
            if (iron_check(p, IRON_TOK_LBRACKET) || iron_check(p, IRON_TOK_QUESTION)) {
                /* A generic instance element: [Pair[Int]], [Map[String, Int]],
                 * or a nullable one: [Int?], [Pair[Int]?]. */
                p->pos = saved_pos;
                ann->array_elem_ann = iron_parse_type_annotation(p);
                ann->name = NULL;
            } else {
                ann->name = iron_arena_strdup(p->arena, name_tok->value,
                                              strlen(name_tok->value));
                if (!ann->name) { /* HARD-09 REPLACE (iron_parse_type_annotation array elem name) */ ann->name = "?"; }
            }
        }

        /* Phase 48: Parse optional layout attributes: [T, layout: soa/aos] [T, unordered] */
        Iron_Token *first_attr = NULL;
        while (iron_match(p, IRON_TOK_COMMA)) {
            Iron_Token *attr = iron_current(p);
            if (iron_check(p, IRON_TOK_IDENTIFIER)) {
                if (!first_attr) first_attr = attr;
                if (strcmp(attr->value, "layout") == 0) {
                    iron_advance(p);  /* consume "layout" */
                    iron_expect(p, IRON_TOK_COLON);
                    Iron_Token *val = iron_current(p);
                    if (iron_check(p, IRON_TOK_IDENTIFIER)) {
                        if (strcmp(val->value, "soa") == 0) {
                            ann->layout_hint = IRON_LAYOUT_HINT_SOA;
                            iron_advance(p);
                        } else if (strcmp(val->value, "aos") == 0) {
                            ann->layout_hint = IRON_LAYOUT_HINT_AOS;
                            iron_advance(p);
                        } else {
                            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                IRON_ERR_UNEXPECTED_TOKEN,
                                iron_token_span(p, val),
                                "expected 'soa' or 'aos' after 'layout:'", NULL);
                            iron_advance(p);
                        }
                    }
                } else if (strcmp(attr->value, "align") == 0) {
                    iron_advance(p);
                    iron_expect(p, IRON_TOK_COLON);
                    Iron_Token *v = iron_current(p);
                    unsigned align = 0;
                    if (iron_check(p, IRON_TOK_INTEGER) || iron_check(p, IRON_TOK_IDENTIFIER)) {
                        align = parse_alignment(v->value, strlen(v->value));
                        iron_advance(p);
                    }
                    if (!align || ann->storage_align)
                        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE,
                                       iron_token_span(p, v), "invalid or repeated list alignment",
                                       "use one power of two from 1 to 4096, or cacheline");
                    ann->storage_align = (uint16_t)align;
                } else if (strcmp(attr->value, "unordered") == 0) {
                    ann->is_unordered = true;
                    iron_advance(p);
                } else {
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                        IRON_ERR_UNEXPECTED_TOKEN,
                        iron_token_span(p, attr),
                        "expected 'layout', 'align' or 'unordered' in list type attribute", NULL);
                    iron_advance(p);
                }
            }
        }

        /* optional [T; Size] or [T; <=N] (bounded vector — Phase 23 VEC-01) */
        if (iron_match(p, IRON_TOK_SEMICOLON)) {
            /* Phase 23 VEC-01: detect <= before size literal */
            if (iron_match(p, IRON_TOK_LESS_EQ)) {
                ann->bounded = true;
            }
            ann->array_size = iron_parse_expr(p);
            /* `layout:` and `unordered` are list attributes (manual 2.3): a
             * fixed array and a bounded vector store their elements inline
             * and have no layout to choose (#841). */
            if (first_attr) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, first_attr),
                               ann->bounded
                                   ? "a bounded vector takes no list attributes"
                                   : "a fixed array takes no list attributes",
                               "`layout:` and `unordered` belong to a list: "
                               "`[T, layout: soa]`, `[T, unordered]`");
                ann->layout_hint  = IRON_LAYOUT_HINT_NONE;
                ann->storage_align = 0;
                ann->is_unordered = false;
            }
        }

        iron_expect(p, IRON_TOK_RBRACKET);
        /* `[T]?`: a nullable list (#452), section 2.2. The element moves to
         * array_elem_ann first: on an annotation that names its element
         * directly, is_nullable is read as the element's (`[Int?]`). */
        if (iron_check(p, IRON_TOK_QUESTION)) {
            iron_advance(p);
            if (!ann->array_elem_ann) {
                Iron_TypeAnnotation *elem = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
                if (!elem) { p->in_error_recovery = true; return iron_make_error(p); }
                memset(elem, 0, sizeof(*elem));
                elem->kind             = IRON_NODE_TYPE_ANNOTATION;
                elem->span             = iron_token_span(p, start);
                elem->name             = ann->name;
                elem->is_func          = ann->is_func;
                elem->func_params      = ann->func_params;
                elem->func_param_count = ann->func_param_count;
                elem->func_return      = ann->func_return;
                ann->array_elem_ann    = (Iron_Node *)elem;
                ann->name              = NULL;
                ann->is_func           = false;
                ann->func_params       = NULL;
                ann->func_param_count  = 0;
                ann->func_return       = NULL;
            }
            ann->is_nullable = true;
        }
        ann->span = iron_span_merge(iron_token_span(p, start),
                                    iron_prev_token_span(p, iron_token_span(p, start)));
        return (Iron_Node *)ann;
    }

    bool threadsafe = iron_match(p, IRON_TOK_THREADSAFE);
    if (threadsafe && !iron_check(p, IRON_TOK_FUNC)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, start), "expected a function type after `threadsafe`", NULL);
        return iron_make_error(p);
    }
    /* Standalone func type annotation: func(T, U) -> R */
    if (iron_check(p, IRON_TOK_FUNC)) {
        iron_advance(p);  /* consume 'func' */

        Iron_TypeAnnotation *ann = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
        if (!ann) { /* HARD-09 REPLACE (iron_parse_type_annotation func) */ p->in_error_recovery = true; return iron_make_error(p); }
        memset(ann, 0, sizeof(*ann));
        ann->kind              = IRON_NODE_TYPE_ANNOTATION;
        ann->is_array          = false;
        ann->array_size        = NULL;
        ann->is_nullable       = false;
        ann->generic_args      = NULL;
        ann->generic_arg_count = 0;
        ann->is_func           = true;
        ann->is_threadsafe     = threadsafe;
        ann->name              = "func";
        ann->layout_hint       = IRON_LAYOUT_HINT_NONE;
        ann->is_unordered      = false;

        /* Parse parameter types: ( [TypeAnn, ...] ) */
        ann->func_params      = NULL;
        ann->func_param_count = 0;
        Iron_Token *signature_end = &p->tokens[p->pos - 1];
        if (iron_match(p, IRON_TOK_LPAREN)) {
            Iron_Node **params = NULL;
            int param_count = 0;
            /* Stop at the first parameter not followed by a comma, as the
             * tuple and generic argument lists do: a token that is not a
             * type (`func(1`) is reported by the type parse without being
             * consumed, and looping until `)` spun on it forever. */
            iron_skip_newlines(p);
            while (!iron_check(p, IRON_TOK_RPAREN) && !iron_check(p, IRON_TOK_EOF)) {
                Iron_Node *param_type = iron_parse_type_annotation(p);
                arrput(params, param_type);
                param_count++;
                iron_skip_newlines(p);
                if (!iron_match(p, IRON_TOK_COMMA)) break;
                iron_skip_newlines(p);
            }
            signature_end = iron_expect(p, IRON_TOK_RPAREN);
            ann->func_params      = AST_ARR(params);
            ann->func_param_count = param_count;
        }

        /* A function type always states its result. */
        if (iron_match(p, IRON_TOK_ARROW)) {
            ann->func_return = parse_result_type(p);
        } else if (signature_end) {
            Iron_Span end = iron_token_span(p, signature_end);
            const char *signature = tokens_text(p, (int)(start - p->tokens), p->pos);
            char message[512];
            snprintf(message, sizeof(message), "a function type states what it returns: write `%s -> Void`",
                     signature && strlen(signature) < 440 ? signature : "func()");
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_FUNC_TYPE_RETURN,
                           end, message,
                           "insert ` -> Void` after the parameter list if it returns nothing");
        }

        ann->span = iron_span_merge(iron_token_span(p, start),
                                    iron_prev_token_span(p, iron_token_span(p, start)));
        return (Iron_Node *)ann;
    }

    /* Named type */
    if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected type name", NULL);
        return iron_make_error(p);
    }

    Iron_Token *name_tok = iron_advance(p);
    Iron_TypeAnnotation *ann = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
    if (!ann) { /* HARD-09 REPLACE (iron_parse_type_annotation named) */ p->in_error_recovery = true; return iron_make_error(p); }
    memset(ann, 0, sizeof(*ann));
    ann->kind              = IRON_NODE_TYPE_ANNOTATION;
    ann->span              = iron_token_span(p, name_tok);
    ann->is_array          = false;
    ann->array_size        = NULL;
    ann->name = iron_arena_strdup(p->arena, name_tok->value,
                                  strlen(name_tok->value));
    if (!ann->name) { /* HARD-09 REPLACE (iron_parse_type_annotation named name) */ ann->name = "?"; }
    /* Phase 87-02 SELF-01/02: mark "Self" as the contextual Self type.
     * "Self" lexes as IRON_TOK_IDENTIFIER (not a keyword) so we detect it
     * by string comparison here. The typechecker resolves is_self_type to
     * the enclosing ObjectDecl type or emits E0259. */
    ann->is_self_type = (strcmp(ann->name, "Self") == 0);

    /* A reflected field's declared type is usable anywhere a type
     * annotation is accepted: `f.type`, `read[f.type](...)`, and so on. */
    if (iron_match(p, IRON_TOK_DOT)) {
        if (!iron_check(p, IRON_TOK_IDENTIFIER) ||
            !iron_current(p)->value ||
            strcmp(iron_current(p)->value, "type") != 0) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected 'type' after reflected field name", NULL);
            return (Iron_Node *)ann;
        }
        Iron_Token *type_tok = iron_advance(p);
        ann->reflected_field = ann->name;
        ann->span = iron_span_merge(ann->span, iron_token_span(p, type_tok));
        return (Iron_Node *)ann;
    }

    /* nullable? */
    ann->is_nullable = iron_match(p, IRON_TOK_QUESTION);

    /* generic args: Type[T, U] where T, U are full type annotations (supports nested generics) */
    if (iron_check(p, IRON_TOK_LBRACKET)) {
        iron_advance(p);  /* consume '[' */
        iron_skip_newlines(p);
        ann->generic_args = NULL;
        ann->generic_arg_count = 0;
        while (!iron_check(p, IRON_TOK_RBRACKET) && !iron_check(p, IRON_TOK_EOF)) {
            Iron_Node *arg;
            if (ann->generic_arg_count == 1 && iron_check(p, IRON_TOK_INTEGER) &&
                (!strcmp(ann->name, "Simd") || !strcmp(ann->name, "Mask"))) {
                Iron_Token *tok = iron_advance(p);
                Iron_TypeAnnotation *width = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
                if (!width) return iron_make_error(p);
                memset(width, 0, sizeof(*width));
                width->kind = IRON_NODE_TYPE_ANNOTATION;
                width->span = iron_token_span(p, tok);
                width->name = iron_arena_strdup(p->arena, tok->value, strlen(tok->value));
                arg = (Iron_Node *)width;
            } else {
                arg = iron_parse_type_annotation(p);
            }
            arrput(ann->generic_args, arg);
            ann->generic_arg_count++;
            iron_skip_newlines(p);
            if (!iron_match(p, IRON_TOK_COMMA)) break;
            iron_skip_newlines(p);
        }
        IRON_ARENA_ARR_ADOPT(p->arena, ann->generic_args);
        if (ann->generic_arg_count == 0 && iron_check(p, IRON_TOK_RBRACKET)) {
            /* `T[]` was read as a plain `T` (a list is `[T]`). */
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected a type argument",
                           "a list of T is written [T]");
        }
        iron_expect(p, IRON_TOK_RBRACKET);
        /* `Name[T]?`: the `?` after the type arguments (the printer's form;
         * `Name?[T]` is still accepted above). */
        if (!ann->is_nullable) ann->is_nullable = iron_match(p, IRON_TOK_QUESTION);
    } else {
        ann->generic_args      = NULL;
        ann->generic_arg_count = 0;
    }

    /* Initialize func-type fields for named type */
    ann->is_func           = false;
    ann->func_params       = NULL;
    ann->func_param_count  = 0;
    ann->func_return       = NULL;

    /* Phase 48: no layout annotations on non-array types */
    ann->layout_hint       = IRON_LAYOUT_HINT_NONE;
    ann->is_unordered      = false;

    ann->span = iron_span_merge(iron_token_span(p, start),
                                iron_prev_token_span(p, iron_token_span(p, start)));
    return (Iron_Node *)ann;
}

/* ── Generic parameter list: [T, U, ...] ────────────────────────────────── */

static Iron_Node **iron_parse_generic_params(Iron_Parser *p, int *out_count,
                                              Iron_Arena *arena) {
    (void)arena;  /* we use p->arena directly */
    Iron_Node **arr = NULL;
    *out_count = 0;

    if (!iron_match(p, IRON_TOK_LBRACKET)) return NULL;
    iron_skip_newlines(p);

    while (!iron_check(p, IRON_TOK_RBRACKET) && !iron_check(p, IRON_TOK_EOF)) {
        iron_skip_newlines(p);
        if (iron_check(p, IRON_TOK_IDENTIFIER)) {
            Iron_Token *t  = iron_advance(p);
            Iron_Ident *id = ARENA_ALLOC(p->arena, Iron_Ident);
            if (!id) { /* HARD-09 REPLACE (audit: parser.c:509) */
                p->in_error_recovery = true;
                break;
            }
            id->span       = iron_token_span(p, t);
            id->kind       = IRON_NODE_IDENT;
            id->name       = iron_arena_strdup(p->arena, t->value, strlen(t->value));
            if (!id->name) { /* HARD-09 REPLACE (audit: parser.c:513) — strdup fallback to "?" */
                id->name = "?";
            }
            id->constraint_name = NULL;
            if (iron_match(p, IRON_TOK_COLON)) {
                if (iron_check(p, IRON_TOK_IDENTIFIER)) {
                    Iron_Token *ct = iron_advance(p);
                    id->constraint_name = iron_arena_strdup(p->arena, ct->value, strlen(ct->value));
                    id->constraint_col = ct->col;
                    if (!id->constraint_name) { /* HARD-09 REPLACE (audit: parser.c:519) — drop constraint */
                        id->constraint_name = NULL;
                    }
                }
            }
            arrput(arr, (Iron_Node *)id);
            (*out_count)++;
        } else {
            break;
        }
        iron_skip_newlines(p);
        if (!iron_match(p, IRON_TOK_COMMA)) break;
        iron_skip_newlines(p);
    }
    if (*out_count == 0 && iron_check(p, IRON_TOK_RBRACKET)) {
        /* `func f[]()` was read as a function with no type parameters. */
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected a type parameter name",
                       "drop the empty '[]'");
    }
    iron_expect(p, IRON_TOK_RBRACKET);
    return AST_ARR(arr);
}

/* ── Parameter list: (param, ...) ────────────────────────────────────────── */

static Iron_Node **iron_parse_param_list(Iron_Parser *p, int *out_count) {
    Iron_Node **arr = NULL;
    *out_count = 0;

    iron_expect(p, IRON_TOK_LPAREN);
    iron_skip_newlines(p);

    while (!iron_check(p, IRON_TOK_RPAREN) && !iron_check(p, IRON_TOK_EOF)) {
        iron_skip_newlines(p);

        bool is_var = false;
        if (iron_check(p, IRON_TOK_VAR)) {
            iron_advance(p);
            is_var = true;
        } else if (iron_check(p, IRON_TOK_VAL)) {
            iron_advance(p);
            /* val is default, just consume */
        }

        /* Phase 88 BREAK-04: reject 'mut' keyword in param position when strict-v3 gate is ON.
         * Consume 'mut' for recovery so the rest of the param list keeps parsing cleanly. */
        if (p->v3_strict_mode && iron_check(p, IRON_TOK_MUT)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_V3_MUT_KEYWORD,
                           iron_token_span(p, iron_current(p)),
                           "'mut' is not a keyword; use 'var' for mutable bindings "
                           "or declare a default in-object method to mutate self",
                           "write 'var name: T' for a mutable binding or parameter");
            iron_advance(p);  /* consume 'mut' for recovery */
        }

        /* Phase 21 POL-03: heap keyword is illegal as a parameter qualifier.
         * Consume + recover so the rest of the param list keeps parsing cleanly.
         * Placement: after val/var qualifier consumption, before name-token check. */
        if (iron_check(p, IRON_TOK_HEAP)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_HEAP_BAD_POSITION,
                           iron_token_span(p, iron_current(p)),
                           "`heap` only valid at allocation expression"
                           " \342\200\224 got `heap` in parameter declaration",
                           NULL);
            iron_advance(p);  /* consume `heap`, continue with name-token */
        }

        /* Phase 26 POL-11 (Plan 26-02): shared keyword is illegal as a parameter
         * qualifier. Mirrors POL-03 IRON_TOK_HEAP rejection above. */
        if (iron_check(p, IRON_TOK_SHARED)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_RC_BAD_POSITION,
                           iron_token_span(p, iron_current(p)),
                           "`shared` only valid at allocation expression"
                           " \342\200\224 got `shared` in parameter declaration",
                           NULL);
            iron_advance(p);  /* consume `shared`, continue with name-token */
        }

        /* Phase 85 INIT: accept IRON_TOK_INIT as a parameter name so stdlib
         * `reduce(init: U, ...)` lexes under pure-superset.
         * Phase 16: also accept IRON_TOK_COPY + IRON_TOK_DROP (via helper). */
        if (!iron_check_name_or_block_kw(p)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected parameter name");
            p->in_error_recovery = true;
            iron_parser_sync_stmt(p);
            break;
        }

        Iron_Token *name_tok = iron_advance(p);
        Iron_Param *param    = ARENA_ALLOC(p->arena, Iron_Param);
        if (!param) { /* HARD-09 REPLACE (audit: parser.c:567) */
            p->in_error_recovery = true;
            break;
        }
        param->kind            = IRON_NODE_PARAM;
        param->span            = iron_token_span(p, name_tok);
        param->is_var          = is_var;
        param->is_mut_receiver = false;  /* Phase 79: regular params never get mut */
        param->name = iron_arena_strdup(p->arena, name_tok->value,
                                        strlen(name_tok->value));
        if (!param->name) { /* HARD-09 REPLACE (audit: parser.c:573) — strdup fallback */
            param->name = "?";
        }

        /* optional type annotation: : Type */
        if (iron_match(p, IRON_TOK_COLON)) {
            param->type_ann = iron_parse_type_annotation(p);
        } else {
            param->type_ann = NULL;
        }

        arrput(arr, (Iron_Node *)param);
        (*out_count)++;

        iron_skip_newlines(p);
        if (!iron_match(p, IRON_TOK_COMMA)) break;
        iron_skip_newlines(p);
    }

    iron_expect(p, IRON_TOK_RPAREN);
    return AST_ARR(arr);
}

/* ── Block: { stmt* } ────────────────────────────────────────────────────── */

/* HARD-08: wrapper — see iron_parse_type_annotation for the pattern. */
/* CLI mode replaces a statement with a parse error by an error node, so
 * checking it adds no follow-on errors. A declaration keeps its names
 * (with an error initializer, which the checker accepts silently):
 * dropping it would turn every later use of the name into an "undefined
 * identifier" error that is only a consequence of the first. */
static Iron_Node *iron_drop_broken_stmt(Iron_Parser *p, Iron_Node *s) {
    if (s && s->kind == IRON_NODE_VAL_DECL) {
        Iron_ValDecl *d = (Iron_ValDecl *)s;
        if (d->name || d->binding_count > 0) {
            d->init = iron_make_error(p);
            return s;
        }
    } else if (s && s->kind == IRON_NODE_VAR_DECL) {
        Iron_VarDecl *d = (Iron_VarDecl *)s;
        if (d->name) {
            d->init = iron_make_error(p);
            d->requires_mutable = true;   /* its uses may be in the broken text */
            return s;
        }
    }
    return iron_make_error(p);
}

static Iron_Node *iron_parse_block(Iron_Parser *p) {
    if (iron_parser_depth_exceeded(p)) {
        return iron_make_error(p);
    }
    p->recur_depth++;
    Iron_Node *r = iron_parse_block_impl(p);
    p->recur_depth--;
    return r;
}

static Iron_Node *iron_parse_block_impl(Iron_Parser *p) {
    /* HARD-05: cancel poll at block entry. */
    if (iron_cancel_requested(p->cancel_flag)) {
        return iron_make_error(p);
    }
    Iron_Token *start = iron_current(p);
    if (!iron_expect(p, IRON_TOK_LBRACE)) {
        p->in_error_recovery = true;
        return iron_make_error(p);
    }

    iron_skip_newlines(p);

    Iron_Node **stmts = NULL;
    int stmt_count = 0;

    while (!iron_check(p, IRON_TOK_RBRACE) && !iron_check(p, IRON_TOK_EOF)) {
        /* HARD-05: cancel poll inside the no-progress-guarded block loop
         * (parser.c:605-627 per PATTERNS.md — MANDATORY site). */
        if (iron_cancel_requested(p->cancel_flag)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_NOTE,
                           IRON_ERR_CANCELLED,
                           iron_token_span(p, iron_current(p)),
                           "compilation cancelled", NULL);
            break;
        }
        int pos_before = p->pos;
        iron_skip_newlines(p);
        if (iron_check(p, IRON_TOK_RBRACE)) break;
        bool outer_errored = p->stmt_errored;
        p->stmt_errored = false;
        /* `//iron:` hints above a statement (`//iron:align=32` on a local). */
        Iron_DocRun stmt_doc = iron_collect_doc_run(p, p->arena);
        Iron_Node *s = iron_parse_stmt(p);
        if (s && s->kind != IRON_NODE_ERROR && stmt_doc.dir_count > 0)
            iron_apply_doc_run(p, s, stmt_doc);
        if (p->stmt_errored) {
            iron_skip_rest_of_stmt(p);
            /* The error is reported; checking what was parsed of the broken
             * statement would only add follow-on errors. The LSP keeps the
             * partial tree for hover and completion. */
            if (p->mode != IRON_ANALYSIS_MODE_LSP) s = iron_drop_broken_stmt(p, s);
        }
        p->stmt_errored = outer_errored;
        arrput(stmts, s);
        stmt_count++;
        iron_skip_newlines(p);
        /* No-progress guard: if iron_parse_stmt failed to advance the cursor,
         * emit one generic diagnostic, skip one token, and continue. This
         * prevents the 01c-class hang observed on tuple_return_smoke.iron where
         * a malformed `val (` produced an ErrorNode without consuming the `(`
         * and the outer loop re-entered iron_parse_stmt forever. */
        if (p->pos == pos_before) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "unexpected token in block; skipping", NULL);
            if (iron_peek(p) != IRON_TOK_EOF) iron_advance(p);
        }
    }

    Iron_Token *end = iron_current(p);
    bool block_at_eof = iron_check(p, IRON_TOK_EOF);
    int errors_before = p->diags->error_count;
    if (!iron_expect(p, IRON_TOK_RBRACE)) {
        /* incomplete block, return what we have. At the end of the file,
         * point at the '{' that was never closed: the error alone names
         * only the last line. */
        if (block_at_eof && p->diags->error_count > errors_before && start)
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_NOTE, IRON_ERR_EXPECTED_RBRACE,
                           iron_token_span(p, start),
                           "this '{' is never closed; add the '}' that ends it", NULL);
    }

    stmts = AST_ARR(stmts);
    Iron_Block *blk  = ARENA_ALLOC(p->arena, Iron_Block);
    if (!blk) { /* HARD-09 REPLACE (iron_parse_block) */ p->in_error_recovery = true; return iron_make_error(p); }
    blk->kind        = IRON_NODE_BLOCK;
    blk->span        = iron_span_merge(iron_token_span(p, start),
                                       iron_token_span(p, end));
    blk->stmts       = stmts;
    blk->stmt_count  = stmt_count;
    return (Iron_Node *)blk;
}

/* ── Call argument list: (expr, ...) ─────────────────────────────────────── */

/* Phase 5 Plan 05-05: `out_rparen_span` (optional) receives the span
 * of the closing `)` token. Callers that build CallExpr / MethodCallExpr
 * / EnumConstruct spans should pass a non-NULL pointer and merge with
 * their left-span -- the previous convention of using iron_current(p)
 * after iron_parse_call_args returned pointed at the NEXT token (which
 * may be on the following line), producing broken multi-line spans
 * that broke the D-07 quickfix fmt-clean gate. */
static Iron_Node **iron_parse_call_args_ex(Iron_Parser *p, int *out_count,
                                             Iron_Span *out_rparen_span) {
    Iron_Node **arr = NULL;
    *out_count = 0;

    iron_expect(p, IRON_TOK_LPAREN);
    iron_skip_newlines(p);

    while (!iron_check(p, IRON_TOK_RPAREN) && !iron_check(p, IRON_TOK_EOF)) {
        iron_skip_newlines(p);
        Iron_Node *arg = iron_parse_expr(p);
        arrput(arr, arg);
        (*out_count)++;
        iron_skip_newlines(p);
        if (arg && arg->kind == IRON_NODE_IDENT && iron_check(p, IRON_TOK_COLON)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "named arguments are not supported: pass arguments by position");
            break;
        }
        if (!iron_match(p, IRON_TOK_COMMA)) break;
        iron_skip_newlines(p);
    }

    /* Capture the RPAREN span BEFORE iron_expect consumes it. */
    if (out_rparen_span) {
        if (iron_check(p, IRON_TOK_RPAREN)) {
            *out_rparen_span = iron_token_span(p, iron_current(p));
        } else {
            /* Missing RPAREN (error recovery path): fall back to the
             * current token's span so at least filename + line are set. */
            *out_rparen_span = iron_token_span(p, iron_current(p));
        }
    }
    iron_expect(p, IRON_TOK_RPAREN);
    return AST_ARR(arr);
}


/* ── Lambda: func(params) [-> Type] { body } ─────────────────────────────── */

static Iron_Node *iron_parse_lambda(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'func' */

    int        param_count = 0;
    Iron_Node **params     = iron_parse_param_list(p, &param_count);

    Iron_Node *ret = NULL;
    if (iron_match(p, IRON_TOK_ARROW)) {
        ret = parse_result_type(p);
    }

    Iron_Node *body = iron_parse_block(p);

    Iron_LambdaExpr *lam = ARENA_ALLOC(p->arena, Iron_LambdaExpr);
    if (!lam) { /* HARD-09 REPLACE (iron_parse_lambda) */ p->in_error_recovery = true; return iron_make_error(p); }
    lam->kind            = IRON_NODE_LAMBDA;
    lam->span            = iron_span_merge(iron_token_span(p, start), body->span);
    lam->params          = params;
    lam->param_count     = param_count;
    lam->return_type     = ret;
    lam->body            = body;
    return (Iron_Node *)lam;
}

/* ── Expression: Pratt parser ────────────────────────────────────────────── */

/* Return the infix precedence of the current token, or PREC_NONE */
static int iron_infix_prec(Iron_TokenKind k) {
    /* -Wswitch-enum opt-out: Iron_TokenKind has ~80 variants; only the
     * infix-operator tokens carry precedence. Cast to int so the switch is
     * not an enum switch and the default arm is accepted by the strictness
     * posture added in Phase 66 Plan 02. */
    switch ((int)k) {
        case IRON_TOK_OR:         return PREC_OR;
        case IRON_TOK_AND:        return PREC_AND;
        case IRON_TOK_PIPE:       return PREC_BIT_OR;
        case IRON_TOK_CARET:      return PREC_BIT_XOR;
        case IRON_TOK_AMP:        return PREC_BIT_AND;
        case IRON_TOK_EQUALS:
        case IRON_TOK_NOT_EQUALS: return PREC_EQUALITY;
        case IRON_TOK_LESS:
        case IRON_TOK_GREATER:
        case IRON_TOK_LESS_EQ:
        case IRON_TOK_GREATER_EQ: return PREC_COMPARISON;
        case IRON_TOK_SHL:
        case IRON_TOK_SHR:        return PREC_SHIFT;
        case IRON_TOK_PLUS:
        case IRON_TOK_MINUS:      return PREC_TERM;
        case IRON_TOK_STAR:
        case IRON_TOK_SLASH:
        case IRON_TOK_PERCENT:    return PREC_FACTOR;
        case IRON_TOK_DOT:        return PREC_CALL;
        case IRON_TOK_LBRACKET:   return PREC_CALL;
        case IRON_TOK_LPAREN:     return PREC_CALL;
        case IRON_TOK_IS:         return PREC_IS;
        /* -Wswitch-enum opt-out: Iron_TokenKind has ~80 variants; only the
         * infix-operator tokens carry precedence. All other tokens (literals,
         * keywords, punctuation) intentionally return PREC_NONE so the Pratt
         * parser stops climbing. */
        default:                  return PREC_NONE;
    }
}

/* Parse a primary (prefix) expression */
/* `?` never appears in an expression, so an element of a bracketed list
 * that contains one at its own nesting level is a nullable type written in
 * expression position: `Map[String, Int?]()`, `Map[String, [Int?]]()`,
 * `Channel[Pair?](4)`. Such an element is parsed as a type annotation;
 * everything else as an expression. */
static bool iron_elem_is_nullable_type(Iron_Parser *p) {
    int depth = 0, parens = 0;
    for (int j = p->pos; j < p->token_count; j++) {
        Iron_TokenKind k = p->tokens[j].kind;
        if (k == IRON_TOK_EOF || k == IRON_TOK_NEWLINE || k == IRON_TOK_LBRACE)
            return false;
        if (k == IRON_TOK_LPAREN) { depth++; parens++; }
        else if (k == IRON_TOK_LBRACKET) depth++;
        else if (k == IRON_TOK_RBRACKET || k == IRON_TOK_RPAREN) {
            if (depth == 0) return false;
            depth--;
            if (k == IRON_TOK_RPAREN && parens > 0) parens--;
        } else if (depth == 0 && (k == IRON_TOK_COMMA || k == IRON_TOK_SEMICOLON))
            return false;
        else if (parens == 0 && (k == IRON_TOK_QUESTION ||
                 (k == IRON_TOK_COLON && depth > 0 && j > p->pos &&
                  p->tokens[j - 1].value &&
                  strcmp(p->tokens[j - 1].value, "layout") == 0))) {
            if (j == p->pos) return false;
            /* The type ends the element unless it is constructed or
             * called: `[Map[String, Int?]()]` and `[Box[Int?](x)]` are
             * expressions whose type arguments hold the `?`. */
            for (int m = j + 1; m < p->token_count; m++) {
                Iron_TokenKind km = p->tokens[m].kind;
                if (km == IRON_TOK_LBRACKET || (km == IRON_TOK_LPAREN && depth > 0)) depth++;
                else if (km == IRON_TOK_RBRACKET || km == IRON_TOK_RPAREN) {
                    if (depth == 0) return true;
                    depth--;
                    /* `]` then `(` or `.` at any depth constructs or calls
                     * the generic the `?` is an argument of: the element
                     * `[Gp[Int?, Int](1, 2)]` is a list literal. */
                    if (km == IRON_TOK_RBRACKET && m + 1 < p->token_count &&
                        (p->tokens[m + 1].kind == IRON_TOK_LPAREN ||
                         p->tokens[m + 1].kind == IRON_TOK_DOT))
                        return false;
                } else if (depth == 0 && (km == IRON_TOK_LPAREN || km == IRON_TOK_DOT))
                    return false;
                else if (depth == 0 && km != IRON_TOK_QUESTION)
                    return true;
            }
            return true;
        }
    }
    return false;
}

/* Whether the `func` at token `j` starts a function type rather than a
 * lambda. A lambda always has a body, so its signature is followed by `{`;
 * a type never contains a brace. The scan stops at the end of the element:
 * a `,`, `;` or closing bracket at its own nesting level. */
static bool iron_func_is_type_at(Iron_Parser *p, int j) {
    int depth = 0;
    for (; j < p->token_count; j++) {
        Iron_TokenKind k = p->tokens[j].kind;
        if (k == IRON_TOK_EOF || k == IRON_TOK_LBRACE) return false;
        if (k == IRON_TOK_LPAREN || k == IRON_TOK_LBRACKET) depth++;
        else if (k == IRON_TOK_RPAREN || k == IRON_TOK_RBRACKET) {
            if (depth == 0) return true;
            depth--;
        } else if (depth == 0 && (k == IRON_TOK_COMMA || k == IRON_TOK_SEMICOLON))
            return true;
    }
    return false;
}

/* A parenthesized element followed by a `?` (`Map[String, (Int, Int)?]`),
 * or holding a `?` and ending the element (`,` or `]` after its `)`), is a
 * tuple type in expression position: `Gp[Int, (Bool, Int?)](...)`. A type never calls, constructs
 * or reaches a member, and holds no value literal, so a `(` right after a
 * name, `]`, `)` or `?`, a `.` right after `]`, `)` or `?` (`Gb[Int?](1)`,
 * `Gb[Int?].make()`; `f.type` is a type) or a
 * literal anywhere inside makes the element a tuple literal:
 * `((Gb[Int?](1), false), 2)`. */
static bool iron_elem_is_nullable_tuple_type(Iron_Parser *p) {
    if (!iron_check(p, IRON_TOK_LPAREN)) return false;
    int depth = 0;
    bool has_q = false;
    for (int j = p->pos; j < p->token_count; j++) {
        Iron_TokenKind k = p->tokens[j].kind;
        if (k == IRON_TOK_EOF || k == IRON_TOK_NEWLINE || k == IRON_TOK_LBRACE) return false;
        if (k == IRON_TOK_TRUE || k == IRON_TOK_FALSE || k == IRON_TOK_NULL_KW ||
            k == IRON_TOK_STRING || k == IRON_TOK_INTERP_STRING || k == IRON_TOK_FLOAT)
            return false;
        if (j > p->pos && (k == IRON_TOK_LPAREN || k == IRON_TOK_DOT)) {
            Iron_TokenKind pk = p->tokens[j - 1].kind;
            if (pk == IRON_TOK_RBRACKET || pk == IRON_TOK_RPAREN ||
                pk == IRON_TOK_QUESTION ||
                (pk == IRON_TOK_IDENTIFIER && k == IRON_TOK_LPAREN))
                return false;
        }
        if (k == IRON_TOK_LPAREN || k == IRON_TOK_LBRACKET) depth++;
        else if (k == IRON_TOK_RPAREN || k == IRON_TOK_RBRACKET) {
            depth--;
            if (depth == 0) {
                Iron_TokenKind nk = j + 1 < p->token_count ? p->tokens[j + 1].kind : IRON_TOK_EOF;
                /* No expression is followed by `?`: `(A, B)?` is a type. */
                if (nk == IRON_TOK_QUESTION) return true;
                if (!has_q) return false;
                return nk == IRON_TOK_COMMA || nk == IRON_TOK_RBRACKET;
            }
        } else if (k == IRON_TOK_QUESTION) has_q = true;
    }
    return false;
}

/* Whether the element of a bracketed list that starts at the current token
 * is a type written in expression position (manual section 13). No
 * expression starts with `?` or `*` (there is no prefix `*` operator), a
 * `func` is a lambda only when a body follows its signature. `shared x` is an
 * expression (and `weak x` parses as one, to be rejected by the type
 * checker), so in a list literal (`postfix == false`) an element starting
 * with `shared` or `weak` is a type only when what follows cannot start an
 * expression (`[shared func(Int) -> Int]`, `[shared *T]`, `[shared T?]`); `[shared T]`
 * stays a `shared` expression, which reads as the list type where a type is
 * expected. In the brackets of a postfix (`X[...]`) nothing indexes by a
 * handle, so `shared` and `weak` always start a type there, except the
 * expression `weak null`. */
/* `[T; <=N]` starting at token j: a bounded vector type. No expression
 * has `; <=` directly inside its brackets, so this is a type wherever an
 * element may be one: a type argument of a construction
 * (`Map[String, [String; <=3]]()`, #1314), a tuple or list element. With
 * `fixed`, also `[T; N]`: in the brackets of a postfix (a type argument,
 * `ident[[Gb[Int]; 2]](v)`) nothing indexes by a typed array literal,
 * whose element could only be a plain name. */
static bool iron_bracket_is_vector_type(Iron_Parser *p, int j, bool fixed) {
    /* A list of such a vector, `[[T; <=N]]` or `[[T; N]?]`, is a type too. */
    if (j + 1 < p->token_count && p->tokens[j + 1].kind == IRON_TOK_LBRACKET &&
        iron_bracket_is_vector_type(p, j + 1, fixed)) {
        int d = 0, m = j + 1;
        for (; m < p->token_count; m++) {
            Iron_TokenKind k = p->tokens[m].kind;
            if (k == IRON_TOK_LBRACKET || k == IRON_TOK_LPAREN) d++;
            else if ((k == IRON_TOK_RBRACKET || k == IRON_TOK_RPAREN) && --d == 0) break;
        }
        m++;
        if (m < p->token_count && p->tokens[m].kind == IRON_TOK_QUESTION) m++;
        if (m < p->token_count && p->tokens[m].kind == IRON_TOK_RBRACKET) return true;
    }
    int depth = 0;
    for (int m = j; m < p->token_count; m++) {
        Iron_TokenKind k = p->tokens[m].kind;
        if (k == IRON_TOK_EOF || k == IRON_TOK_LBRACE) return false;
        if (k == IRON_TOK_LBRACKET || k == IRON_TOK_LPAREN) depth++;
        else if (k == IRON_TOK_RBRACKET || k == IRON_TOK_RPAREN) {
            if (--depth <= 0) return false;
        } else if (depth == 1 && k == IRON_TOK_SEMICOLON) {
            return m + 1 < p->token_count && (fixed || p->tokens[m + 1].kind == IRON_TOK_LESS_EQ);
        }
    }
    return false;
}

static bool iron_elem_is_type(Iron_Parser *p, bool postfix) {
    int j = p->pos;
    if (j >= p->token_count) return false;
    Iron_TokenKind k = p->tokens[j].kind;
    if (k == IRON_TOK_QUESTION || k == IRON_TOK_STAR || k == IRON_TOK_THREADSAFE) return true;
    if (k == IRON_TOK_FUNC) return iron_func_is_type_at(p, j);
    if (k == IRON_TOK_SHARED || k == IRON_TOK_WEAK) {
        int m = j;
        while (m < p->token_count &&
               (p->tokens[m].kind == IRON_TOK_SHARED || p->tokens[m].kind == IRON_TOK_WEAK))
            m++;
        if (m < p->token_count && p->tokens[m].kind == IRON_TOK_NULL_KW) return false;
        if (postfix) return true;
        if (m >= p->token_count) return false;
        Iron_TokenKind km = p->tokens[m].kind;
        if (km == IRON_TOK_STAR || km == IRON_TOK_QUESTION) return true;
        if (km == IRON_TOK_FUNC) return iron_func_is_type_at(p, m);
        return iron_elem_is_nullable_type(p);
    }
    if (k == IRON_TOK_LBRACKET && iron_bracket_is_vector_type(p, j, postfix))
        return true;
    if (k == IRON_TOK_IDENTIFIER || k == IRON_TOK_LBRACKET)
        return iron_elem_is_nullable_type(p);
    return false;
}

static Iron_Node *iron_parse_bracket_elem(Iron_Parser *p, bool postfix) {
    if (iron_elem_is_type(p, postfix))
        return iron_parse_type_annotation(p);
    if (iron_elem_is_nullable_tuple_type(p))
        return iron_parse_type_annotation(p);
    return iron_parse_expr(p);
}

static Iron_Node *iron_parse_primary(Iron_Parser *p) {
    iron_skip_newlines(p);
    Iron_Token *t = iron_current(p);

    switch ((int)t->kind) {
        /* Integer literal */
        case IRON_TOK_INTEGER: {
            iron_advance(p);
            Iron_IntLit *n = ARENA_ALLOC(p->arena, Iron_IntLit);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary IntLit) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind  = IRON_NODE_INT_LIT;
            n->span  = iron_token_span(p, t);
            n->value = iron_arena_strdup(p->arena, t->value, strlen(t->value));
            if (!n->value) { /* HARD-09 REPLACE (iron_parse_primary IntLit value) */ n->value = "0"; }
            return (Iron_Node *)n;
        }
        /* Float literal */
        case IRON_TOK_FLOAT: {
            iron_advance(p);
            Iron_FloatLit *n = ARENA_ALLOC(p->arena, Iron_FloatLit);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary FloatLit) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind  = IRON_NODE_FLOAT_LIT;
            n->span  = iron_token_span(p, t);
            n->value = iron_arena_strdup(p->arena, t->value, strlen(t->value));
            if (!n->value) { /* HARD-09 REPLACE (iron_parse_primary FloatLit value) */ n->value = "0.0"; }
            return (Iron_Node *)n;
        }
        /* String literal */
        case IRON_TOK_STRING: {
            iron_advance(p);
            Iron_StringLit *n = ARENA_ALLOC(p->arena, Iron_StringLit);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary StringLit) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind  = IRON_NODE_STRING_LIT;
            n->span  = iron_token_span(p, t);
            n->len   = t->value_len ? t->value_len : strlen(t->value);
            n->value = iron_arena_strdup(p->arena, t->value, n->len);
            if (!n->value) { /* HARD-09 REPLACE (iron_parse_primary StringLit value) */ n->value = ""; n->len = 0; }
            return (Iron_Node *)n;
        }
        /* Interpolated string — parse into alternating literal/expr segments */
        case IRON_TOK_INTERP_STRING: {
            iron_advance(p);
            return iron_parse_interp_string(p, t->value, t->value_len, iron_token_span(p, t));
        }
        /* true */
        case IRON_TOK_TRUE: {
            iron_advance(p);
            Iron_BoolLit *n = ARENA_ALLOC(p->arena, Iron_BoolLit);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary BoolLit true) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind  = IRON_NODE_BOOL_LIT;
            n->span  = iron_token_span(p, t);
            n->value = true;
            return (Iron_Node *)n;
        }
        /* false */
        case IRON_TOK_FALSE: {
            iron_advance(p);
            Iron_BoolLit *n = ARENA_ALLOC(p->arena, Iron_BoolLit);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary BoolLit false) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind  = IRON_NODE_BOOL_LIT;
            n->span  = iron_token_span(p, t);
            n->value = false;
            return (Iron_Node *)n;
        }
        /* null */
        case IRON_TOK_NULL_KW: {
            iron_advance(p);
            Iron_NullLit *n = ARENA_ALLOC(p->arena, Iron_NullLit);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary NullLit) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind = IRON_NODE_NULL_LIT;
            n->span = iron_token_span(p, t);
            return (Iron_Node *)n;
        }
        /* Unary minus */
        case IRON_TOK_MINUS: {
            iron_advance(p);
            Iron_Node *operand = iron_parse_expr_prec(p, PREC_UNARY);
            Iron_UnaryExpr *n  = ARENA_ALLOC(p->arena, Iron_UnaryExpr);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary UnaryExpr minus) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind            = IRON_NODE_UNARY;
            n->span            = iron_span_merge(iron_token_span(p, t), operand->span);
            n->op              = (Iron_OpKind)IRON_TOK_MINUS;
            n->operand         = operand;
            return (Iron_Node *)n;
        }
        /* Unary not */
        case IRON_TOK_NOT: {
            iron_advance(p);
            Iron_Node *operand = iron_parse_expr_prec(p, PREC_UNARY);
            Iron_UnaryExpr *n  = ARENA_ALLOC(p->arena, Iron_UnaryExpr);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary UnaryExpr not) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind            = IRON_NODE_UNARY;
            n->span            = iron_span_merge(iron_token_span(p, t), operand->span);
            n->op              = (Iron_OpKind)IRON_TOK_NOT;
            n->operand         = operand;
            return (Iron_Node *)n;
        }
        /* `try expr` (#2037): the value of an Ok, or return the Err to the
         * caller. A prefix operator with the binding of the other unary
         * operators: it takes the postfix chain after it (`try a.b().c()`)
         * and stops at a binary operator (`try f() + 1` is `(try f()) + 1`). */
        case IRON_TOK_TRY: {
            iron_advance(p);
            Iron_Node *operand = iron_parse_expr_prec(p, PREC_UNARY);
            Iron_UnaryExpr *n  = ARENA_ALLOC(p->arena, Iron_UnaryExpr);
            if (!n) { p->in_error_recovery = true; return iron_make_error(p); }
            n->kind            = IRON_NODE_UNARY;
            n->span            = iron_span_merge(iron_token_span(p, t), operand->span);
            n->op              = (Iron_OpKind)IRON_TOK_TRY;
            n->operand         = operand;
            return (Iron_Node *)n;
        }
        /* Unary bitwise NOT (Phase 59) */
        case IRON_TOK_TILDE: {
            iron_advance(p);
            Iron_Node *operand = iron_parse_expr_prec(p, PREC_UNARY);
            Iron_UnaryExpr *n  = ARENA_ALLOC(p->arena, Iron_UnaryExpr);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary UnaryExpr tilde) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind            = IRON_NODE_UNARY;
            n->span            = iron_span_merge(iron_token_span(p, t), operand->span);
            n->op              = (Iron_OpKind)IRON_TOK_TILDE;
            n->operand         = operand;
            return (Iron_Node *)n;
        }
        /* Grouped expression or tuple literal (Phase 59 01d) */
        case IRON_TOK_LPAREN: {
            Iron_Span lparen_span = iron_token_span(p, iron_current(p));
            iron_advance(p);
            iron_skip_newlines(p);
            /* A tuple element may be a type (`Channel[(Int, func(Int) -> Int)]`):
             * the list literal rules decide, and keep every expression. */
            Iron_Node *first = iron_parse_bracket_elem(p, false);
            iron_skip_newlines(p);
            if (iron_check(p, IRON_TOK_COMMA)) {
                /* Tuple literal: (e0, e1, ...) — arity >= 2 enforced. The
                 * parser lands this as an Iron_ArrayLit with a dedicated
                 * element type annotation flag (no new node kind) — the
                 * typechecker discriminates via resolved_type->kind ==
                 * IRON_TYPE_TUPLE. Research Decision 1 Option B. */
                Iron_Node **elems = NULL;
                arrput(elems, first);
                while (iron_check(p, IRON_TOK_COMMA)) {
                    iron_advance(p);  /* consume , */
                    iron_skip_newlines(p);
                    if (iron_check(p, IRON_TOK_RPAREN)) break;  /* trailing comma */
                    Iron_Node *e = iron_parse_bracket_elem(p, false);
                    arrput(elems, e);
                    iron_skip_newlines(p);
                }
                iron_expect(p, IRON_TOK_RPAREN);
                int count = (int)arrlen(elems);
                if (count < 2) {
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNEXPECTED_TOKEN, lparen_span,
                                   "tuple literals must have arity >= 2", NULL);
                    arrfree(elems);
                    return iron_make_error(p);
                }
                /* Reuse Iron_ArrayLit as the storage for the tuple literal —
                 * the type checker detects tuple-ness via context + elem_types.
                 * The alternative would be a dedicated IRON_NODE_TUPLE_LIT kind
                 * but that would require touching every AST walker. Mirror the
                 * existing ArrayLit element-list storage pattern. The tuple flag
                 * is indicated by is_tuple on the attached type annotation (set
                 * by the type checker during expected-type propagation) OR by
                 * resolved_type->kind == IRON_TYPE_TUPLE.
                 *
                 * To disambiguate from a regular array literal during lowering,
                 * we set a sentinel: type_ann points at an Iron_TypeAnnotation
                 * with is_tuple=true. Downstream consumers check this. */
                Iron_ArrayLit *al = ARENA_ALLOC(p->arena, Iron_ArrayLit);
                if (!al) { /* HARD-09 REPLACE (iron_parse_primary tuple ArrayLit) */ p->in_error_recovery = true; return iron_make_error(p); }
                memset(al, 0, sizeof(*al));
                al->kind          = IRON_NODE_ARRAY_LIT;
                al->span          = iron_span_merge(
                    lparen_span, iron_token_span(p, iron_current(p)));
                /* Transfer element ownership into arena. */
                Iron_Node **arena_elems = (Iron_Node **)iron_arena_arr_new(
                    p->arena, (size_t)count, sizeof(Iron_Node *));
                if (!arena_elems) { /* HARD-09 REPLACE (iron_parse_primary tuple elems) */ p->in_error_recovery = true; return iron_make_error(p); }
                memcpy(arena_elems, elems, sizeof(Iron_Node *) * (size_t)count);
                arrfree(elems);
                al->elements      = arena_elems;
                al->element_count = count;
                /* Tuple sentinel: attach an Iron_TypeAnnotation with
                 * is_tuple=true. The type checker reads this to know to
                 * treat the array lit as a tuple. */
                Iron_TypeAnnotation *tag = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
                if (!tag) { /* HARD-09 REPLACE (iron_parse_primary tuple tag) */ p->in_error_recovery = true; return iron_make_error(p); }
                memset(tag, 0, sizeof(*tag));
                tag->kind             = IRON_NODE_TYPE_ANNOTATION;
                tag->span             = al->span;
                tag->is_tuple         = true;
                /* The elements are al->elements (al->element_count); the tag
                 * has no element annotations of its own. A count without
                 * them made every walker that follows tuple_elems by its
                 * count read through NULL (#1359). */
                tag->tuple_elems      = NULL;
                tag->tuple_elem_count = 0;
                al->type_ann          = (Iron_Node *)tag;
                return (Iron_Node *)al;
            }
            /* Not a tuple — plain parenthesised expression. */
            iron_expect(p, IRON_TOK_RPAREN);
            return first;
        }
        /* heap expr */
        case IRON_TOK_HEAP: {
            iron_advance(p);
            /* Phase 28 ARENA-02 (Plan 28-03): optional named-option list after
             * `heap`. Forms:
             *   heap T(...)                                  (bare — unchanged)
             *   heap (expr)                                  (parenthesised inner — unchanged)
             *   heap(in: arena, allow_drop_skip: true) T(...) (named options)
             * Disambiguation: after consuming `heap`, IF the next token is `(`
             * AND the token after `(` is the `in` keyword (IRON_TOK_IN) or an
             * IDENTIFIER, AND that is followed by `:`, this is a named-option
             * list (keys `in:` and `allow_drop_skip:`, any order, both
             * optional). NOTE: `in` is the IRON_TOK_IN keyword (reused — `arena`
             * stays a non-keyword), while `allow_drop_skip` is a plain
             * IDENTIFIER. Otherwise leave the existing `heap (expr)` /
             * `heap T(...)` paths untouched. */
            Iron_Node *arena_expr  = NULL;
            bool       drop_skip   = false;
            if (iron_check(p, IRON_TOK_LPAREN) &&
                p->pos + 2 < p->token_count &&
                (p->tokens[p->pos + 1].kind == IRON_TOK_IN ||
                 p->tokens[p->pos + 1].kind == IRON_TOK_IDENTIFIER) &&
                p->tokens[p->pos + 2].kind == IRON_TOK_COLON) {
                iron_advance(p);  /* consume `(` */
                while (!iron_check(p, IRON_TOK_RPAREN) &&
                       !iron_check(p, IRON_TOK_EOF)) {
                    Iron_Token *key = iron_current(p);
                    bool is_in_key  = (key->kind == IRON_TOK_IN);
                    bool is_ident   = (key->kind == IRON_TOK_IDENTIFIER &&
                                       key->value);
                    if (!is_in_key && !is_ident) {
                        iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                                       iron_token_span(p, key),
                                       "expected `in` or `allow_drop_skip`"
                                       " option key in heap(...)");
                        break;
                    }
                    iron_advance(p);             /* consume key */
                    iron_expect(p, IRON_TOK_COLON);
                    if (is_in_key) {
                        arena_expr = iron_parse_expr(p);
                    } else if (strcmp(key->value, "allow_drop_skip") == 0) {
                        if (iron_check(p, IRON_TOK_TRUE)) {
                            drop_skip = true;
                            iron_advance(p);
                        } else if (iron_check(p, IRON_TOK_FALSE)) {
                            drop_skip = false;
                            iron_advance(p);
                        } else {
                            /* tolerate a general bool expr for recovery */
                            (void)iron_parse_expr(p);
                        }
                    } else {
                        iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                                       iron_token_span(p, key),
                                       "unknown heap(...) option;"
                                       " expected `in` or `allow_drop_skip`");
                        (void)iron_parse_expr(p);
                    }
                    if (iron_check(p, IRON_TOK_COMMA)) {
                        iron_advance(p);
                    } else {
                        break;
                    }
                }
                iron_expect(p, IRON_TOK_RPAREN);
            }
            /* Use PREC_UNARY (9) so PREC_CALL infix operators (., [], ()) are
             * captured as part of the inner expression (e.g. heap Enemy(args)) */
            Iron_Node *inner   = iron_parse_expr_prec(p, PREC_UNARY);
            Iron_HeapExpr *n   = ARENA_ALLOC(p->arena, Iron_HeapExpr);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary HeapExpr) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind            = IRON_NODE_HEAP;
            n->span            = iron_span_merge(iron_token_span(p, t), inner->span);
            n->inner           = inner;
            n->resolved_type   = NULL;   /* set by type checker */
            n->auto_free       = false;  /* set by escape analyzer */
            n->escapes         = false;  /* set by escape analyzer */
            n->arena_expr      = arena_expr;   /* Phase 28: NULL for bare heap */
            n->allow_drop_skip = drop_skip;    /* Phase 28: false for bare heap */
            return (Iron_Node *)n;
        }
        /* shared expr */
        case IRON_TOK_SHARED: {
            iron_advance(p);
            Iron_Node *inner = iron_parse_expr_prec(p, PREC_UNARY);
            Iron_RcExpr *n   = ARENA_ALLOC(p->arena, Iron_RcExpr);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary RcExpr) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind          = IRON_NODE_RC;
            n->span          = iron_span_merge(iron_token_span(p, t), inner->span);
            n->inner         = inner;
            return (Iron_Node *)n;
        }
        /* Phase 26 POL-11 (Plan 26-02): closed-policy guard for reserved
         * lifecycle-policy keywords that are NOT yet accepted at allocation
         * expression. `pool` is pre-tokenized (IRON_TOK_POOL, reserved in
         * Phase 16); `arena` is not yet a keyword (Phase 28 lands it; its
         * rejection lives in the IRON_TOK_IDENTIFIER arm below).
         *
         * Canonical closed set: {stack, heap, shared, weak}. `pool` is not in
         * the closed set. */
        case IRON_TOK_POOL: {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "lifecycle policy keyword in closed set"
                     " {stack, heap, shared, weak};"
                     " `pool` is not a recognized lifecycle"
                     " policy keyword at allocation expression");
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_CLOSED_POLICY_KEYWORD,
                           iron_token_span(p, t),
                           msg,
                           "the lifecycle policy closed set is"
                           " {stack, heap, shared, weak};"
                           " `pool` and `arena` not supported as"
                           " lifecycle policy keywords at allocation"
                           " expression");
            iron_advance(p);  /* consume the reserved keyword */
            /* Recover by parsing the following sub-expression as the body
             * — same recovery shape as the shared allocation arm. */
            Iron_Node *inner = iron_parse_expr_prec(p, PREC_UNARY);
            return inner ? inner : iron_make_error(p);
        }
        /* Phase 27 POL-08 (Plan 27-02): `weak` at expression position. Two
         * valid forms:
         *   (a) `weak null` → IRON_NODE_WEAK_RC_NULL constructor.
         *   (b) anything else → E0298 (closed-policy guard) with a hint
         *       redirecting to `.weak()` for value construction.
         * The `weak T` TYPE annotation lives in iron_parse_type_annotation
         * (above, gated by iron_check(p, IRON_TOK_WEAK) before the shared/heap
         * rejection arms). */
        case IRON_TOK_WEAK: {
            Iron_Token *weak_tok = t;
            iron_advance(p);  /* consume `weak` */
            if (iron_check(p, IRON_TOK_NULL_KW)) {
                Iron_Token *null_tok = iron_current(p);
                iron_advance(p);  /* consume `null` */
                Iron_WeakRcNullExpr *node = ARENA_ALLOC(p->arena,
                                                         Iron_WeakRcNullExpr);
                if (!node) {
                    p->in_error_recovery = true;
                    return iron_make_error(p);
                }
                node->kind = IRON_NODE_WEAK_RC_NULL;
                node->span = iron_span_merge(iron_token_span(p, weak_tok),
                                              iron_token_span(p, null_tok));
                node->resolved_type = NULL;  /* set by typecheck from context */
                node->is_alloc_form = false; /* true `weak null` */
                node->alloc_inner   = NULL;
                return (Iron_Node *)node;
            }
            /* Phase 28 ARENA-08 (Plan 28-03): `weak <expr>` allocation form
             * (e.g. `weak Texture.load(...)`). Bare weak allocation is
             * not a supported lifecycle form OUTSIDE an arena (it must be
             * constructed via `<owner>.weak()` or `weak null`); but
             * INSIDE an `in arena {}` block it must surface E0301 (ARENA-08).
             * The parser cannot know the lexical arena depth, so it parses the
             * form into a IRON_NODE_WEAK_RC_NULL node (consuming the inner for
             * recovery) and defers the E0301-vs-E0298 decision to typecheck.c
             * (the WEAK_RC_NULL arm reads ctx->in_arena_block_depth). */
            if (!iron_check(p, IRON_TOK_EOF) && !iron_check(p, IRON_TOK_RBRACE) &&
                !iron_check(p, IRON_TOK_RPAREN) && !iron_check(p, IRON_TOK_RBRACKET) &&
                !iron_check(p, IRON_TOK_COMMA)) {
                Iron_Node *inner = iron_parse_expr_prec(p, PREC_UNARY);
                Iron_WeakRcNullExpr *node = ARENA_ALLOC(p->arena,
                                                         Iron_WeakRcNullExpr);
                if (!node) {
                    p->in_error_recovery = true;
                    return iron_make_error(p);
                }
                node->kind = IRON_NODE_WEAK_RC_NULL;
                node->span = iron_span_merge(iron_token_span(p, weak_tok),
                                              inner ? inner->span
                                                    : iron_token_span(p, weak_tok));
                node->resolved_type = NULL;  /* set by typecheck */
                node->is_alloc_form = true;  /* `weak <expr>` alloc form */
                node->alloc_inner   = inner;
                return (Iron_Node *)node;
            }
            /* Not `weak null` nor `weak <expr>` — emit E0298. The legitimate value-form is
             * `weak null` constructor or `<owner>.weak()` method
             * call; bare `weak T(...)` is not a valid allocation form. */
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_CLOSED_POLICY_KEYWORD,
                           iron_token_span(p, weak_tok),
                           "weak allocation form is invalid; use"
                           " `weak null` or `<shared_value>.weak()`"
                           " to construct a weak reference",
                           "the lifecycle policy closed set is"
                           " {stack, heap, shared, weak};"
                           " weak values are constructed via"
                           " `weak null` (constructor) or"
                           " `<shared_value>.weak()` (method call)");
            /* Recover by parsing whatever follows as a primary expression. */
            Iron_Node *inner = iron_parse_expr_prec(p, PREC_UNARY);
            return inner ? inner : iron_make_error(p);
        }
        /* comptime expr */
        case IRON_TOK_COMPTIME: {
            iron_advance(p);
            Iron_Node *inner      = iron_parse_expr_prec(p, PREC_UNARY);
            Iron_ComptimeExpr *n  = ARENA_ALLOC(p->arena, Iron_ComptimeExpr);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary ComptimeExpr) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind               = IRON_NODE_COMPTIME;
            n->span               = iron_span_merge(iron_token_span(p, t), inner->span);
            n->inner              = inner;
            return (Iron_Node *)n;
        }
        /* await expr */
        case IRON_TOK_AWAIT: {
            iron_advance(p);
            Iron_Node *handle  = iron_parse_expr_prec(p, PREC_UNARY);
            Iron_AwaitExpr *n  = ARENA_ALLOC(p->arena, Iron_AwaitExpr);
            if (!n) { /* HARD-09 REPLACE (iron_parse_primary AwaitExpr) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind            = IRON_NODE_AWAIT;
            n->span            = iron_span_merge(iron_token_span(p, t), handle->span);
            n->handle          = handle;
            return (Iron_Node *)n;
        }
        /* Lambda: func(...) [-> T] { body } */
        case IRON_TOK_FUNC: {
            return iron_parse_lambda(p);
        }
        /* Array literal: [Type; Size] or [elem, elem, ...] */
        case IRON_TOK_LBRACKET: {
            Iron_Token *lb = iron_current(p);
            iron_advance(p);
            iron_skip_newlines(p);

            Iron_ArrayLit *arr = ARENA_ALLOC(p->arena, Iron_ArrayLit);
            if (!arr) { /* HARD-09 REPLACE (iron_parse_primary ArrayLit bracket) */ p->in_error_recovery = true; return iron_make_error(p); }
            arr->kind         = IRON_NODE_ARRAY_LIT;
            arr->type_ann     = NULL;
            arr->size         = NULL;
            arr->elements     = NULL;
            arr->element_count = 0;

            /* Check for [Type; Size] form */
            if (iron_check(p, IRON_TOK_IDENTIFIER)) {
                /* Peek: if identifier followed by semicolon, it's [Type; Size]
                 * (or [Type?; Size]) */
                int saved_pos = p->pos;
                iron_advance(p);  /* consume identifier */
                iron_match(p, IRON_TOK_QUESTION);
                if (iron_check(p, IRON_TOK_SEMICOLON)) {
                    /* restore and parse as [TypeAnnotation; Size] */
                    p->pos = saved_pos;
                    iron_skip_newlines(p);
                    arr->type_ann = iron_parse_type_annotation(p);
                    iron_expect(p, IRON_TOK_SEMICOLON);
                    arr->size = iron_parse_expr(p);
                    iron_expect(p, IRON_TOK_RBRACKET);
                    arr->span = iron_span_merge(iron_token_span(p, lb),
                                                iron_token_span(p, iron_current(p)));
                    return (Iron_Node *)arr;
                } else {
                    /* restore and parse as element list */
                    p->pos = saved_pos;
                }
            }

            /* Element list */
            Iron_Node **elems = NULL;
            int elem_count    = 0;
            while (!iron_check(p, IRON_TOK_RBRACKET) && !iron_check(p, IRON_TOK_EOF)) {
                iron_skip_newlines(p);
                if (iron_check(p, IRON_TOK_RBRACKET)) break;
                Iron_Node *elem = iron_parse_bracket_elem(p, false);
                arrput(elems, elem);
                elem_count++;
                iron_skip_newlines(p);
                if (!iron_match(p, IRON_TOK_COMMA)) break;
                iron_skip_newlines(p);
            }
            iron_expect(p, IRON_TOK_RBRACKET);
            arr->elements      = AST_ARR(elems);
            arr->element_count = elem_count;
            arr->span          = iron_span_merge(iron_token_span(p, lb),
                                                 iron_token_span(p, iron_current(p)));
            return (Iron_Node *)arr;
        }
        /* Identifier: name, or TypeName(...) construct */
        case IRON_TOK_IDENTIFIER: {
            /* Phase 26 POL-11 (Plan 26-02): closed-policy guard at lexer/
             * parser boundary.
             *
             * Canonical closed set per ROADMAP success criterion #4 +
             * REQUIREMENTS POL-11:
             *   {stack, heap, shared, weak}
             *
             * NOTE: `stack` is the implicit default at allocation expression
             *       (no keyword required — the absence of a keyword IS the
             *       stack policy).
             * NOTE: `weak` ships in Phase 27 — keyword-reserved here for
             *       closed-set fidelity.
             * NOTE: `arena` is keyword-reserved for the Phase 28 type-system
             *       Arena (the value-type, NOT a lifecycle policy). It
             *       appears in the rejection set below to give users a clear
             *       error if they mistake `arena` for a lifecycle policy
             *       keyword.
             *
             * Trigger condition: the identifier is followed by another
             * IDENTIFIER + `(` token sequence — pattern `pool Point(`,
             * `arena Point(`, `weak Point(`. The plain identifier (e.g.
             * just `pool` as a variable read) is NOT rejected here — only
             * the allocation-expression pattern is. */
            if (t->value && p->pos + 2 < p->token_count) {
                Iron_TokenKind next1 = p->tokens[p->pos + 1].kind;
                Iron_TokenKind next2 = p->tokens[p->pos + 2].kind;
                if (next1 == IRON_TOK_IDENTIFIER && next2 == IRON_TOK_LPAREN) {
                    size_t tlen = strlen(t->value);
                    static const char *const closed_set_rejections[] = {
                        "pool", "arena", "weak"
                    };
                    for (size_t i = 0;
                         i < sizeof(closed_set_rejections) /
                             sizeof(closed_set_rejections[0]);
                         i++) {
                        size_t rlen = strlen(closed_set_rejections[i]);
                        if (rlen == tlen &&
                            memcmp(t->value, closed_set_rejections[i], rlen) == 0) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "lifecycle policy keyword in closed set"
                                     " {stack, heap, shared, weak};"
                                     " `%s` is not a recognized lifecycle"
                                     " policy keyword",
                                     closed_set_rejections[i]);
                            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                           IRON_ERR_CLOSED_POLICY_KEYWORD,
                                           iron_token_span(p, t),
                                           msg,
                                           "the lifecycle policy closed set"
                                           " is {stack, heap, shared, weak};"
                                           " `pool`, `arena`, `weak` not"
                                           " supported as lifecycle policy"
                                           " keywords at allocation expression"
                                           " (weak ships in Phase 27)");
                            break;
                        }
                    }
                }
            }
            iron_advance(p);
            Iron_Ident *id = ARENA_ALLOC(p->arena, Iron_Ident);
            if (!id) { /* HARD-09 REPLACE (iron_parse_primary Ident) */ p->in_error_recovery = true; return iron_make_error(p); }
            id->kind            = IRON_NODE_IDENT;
            id->span            = iron_token_span(p, t);
            id->name            = iron_arena_strdup(p->arena, t->value, strlen(t->value));
            if (!id->name) { /* HARD-09 REPLACE (iron_parse_primary Ident name) */ id->name = "?"; }
            id->resolved_sym    = NULL;
            id->resolved_type   = NULL;
            id->constraint_name = NULL;
            return (Iron_Node *)id;
        }
        /* self and super are expression keywords that resolve to idents */
        case IRON_TOK_SELF: {
            iron_advance(p);
            Iron_Ident *id = ARENA_ALLOC(p->arena, Iron_Ident);
            if (!id) { /* HARD-09 REPLACE (iron_parse_primary Ident self) */ p->in_error_recovery = true; return iron_make_error(p); }
            id->kind            = IRON_NODE_IDENT;
            id->span            = iron_token_span(p, t);
            id->name            = "self";
            id->resolved_sym    = NULL;
            id->resolved_type   = NULL;
            id->constraint_name = NULL;
            return (Iron_Node *)id;
        }
        case IRON_TOK_SUPER: {
            /* `super` was removed along with inheritance. */
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN, iron_token_span(p, t),
                           "`super` is not supported: Iron has no inheritance",
                           "call the other type's method through a field that "
                           "holds it (composition)");
            iron_advance(p);
            return iron_make_error(p);
        }
        /* -Wswitch-enum opt-out: primary-expression switch only handles the
         * token kinds that can begin an expression; every other Iron_TokenKind
         * (punctuation, closers, keywords that are not prefix-position) falls
         * through to the "expected expression" diagnostic below. */
        default:
            break;
    }

    if (t->kind == IRON_TOK_MATCH) {
        /* `match` where a value is expected (manual 4.7.1): the same arms
         * as the statement, each ending in its value. */
        Iron_Node *ms = iron_parse_match_stmt(p);
        if (!ms || ms->kind != IRON_NODE_MATCH) return ms ? ms : iron_make_error(p);
        Iron_MatchExpr *me = ARENA_ALLOC(p->arena, Iron_MatchExpr);
        if (!me) { p->in_error_recovery = true; return iron_make_error(p); }
        me->kind          = IRON_NODE_MATCH_EXPR;
        me->span          = ms->span;
        me->resolved_type = NULL;
        me->match         = ms;
        return (Iron_Node *)me;
    }

    /* Unexpected token in expression position */
    if (t->kind == IRON_TOK_IF || t->kind == IRON_TOK_SPAWN) {
        /* `val s = match x { ... }` / `val s = if c { a } else { b }`: both
         * are statements (manual 4.7). Say so once and skip the whole
         * construct; parsing its arms as statements reported more errors
         * and left the binding undeclared. */
        if (t->kind == IRON_TOK_SPAWN)
            /* `[spawn("w") { ... }]`: a spawn starts a binding (manual 3.10,
             * `init_expr`); elsewhere it gave "expected expression" and
             * recovery lost the statements after it. */
            iron_emit_diag_help(p, IRON_ERR_EXPECTED_EXPR, iron_token_span(p, t),
                                "'spawn' can only start a binding",
                                "bind it first: `val h = spawn(\"name\") { ... }`, then use h");
        else
        iron_emit_diag_help(p, IRON_ERR_EXPECTED_EXPR, iron_token_span(p, t),
                            "'if' is a statement, not an expression",
                            "declare the binding with `var` first and assign it in "
                            "each branch, or use a `match`, which gives a value");
        for (;;) {
            while (!iron_check(p, IRON_TOK_LBRACE) && !iron_check(p, IRON_TOK_EOF))
                iron_advance(p);
            if (iron_check(p, IRON_TOK_EOF)) break;
            int depth = 0;
            do {
                if (iron_check(p, IRON_TOK_LBRACE)) depth++;
                else if (iron_check(p, IRON_TOK_RBRACE)) depth--;
                iron_advance(p);
            } while (depth > 0 && !iron_check(p, IRON_TOK_EOF));
            /* `} else {` / `} elif c {` continue an if chain. */
            int save = p->pos;
            iron_skip_newlines(p);
            if (iron_check(p, IRON_TOK_ELSE) || iron_check(p, IRON_TOK_ELIF)) {
                iron_advance(p);
                continue;
            }
            p->pos = save;
            break;
        }
        /* The construct is consumed and the statement goes on: the binding
         * keeps an error initializer (typed as an error, so its uses add
         * nothing) instead of the statement being dropped, which left the
         * name undeclared and let recovery swallow the next statement. */
        p->stmt_errored = false;
        return iron_make_error(p);
    }
    if (t->kind == IRON_TOK_ERROR) {
        /* The lexer already reported this token (`1e20`, a stray byte). */
    } else if (t->kind == IRON_TOK_ARROW) {
        iron_emit_diag_help(p, IRON_ERR_EXPECTED_EXPR,
                       iron_token_span(p, t),
                       "expected expression, found '->'",
                       "fields and methods are reached with '.', as in p.x; "
                       "'->' only introduces a return type or a match arm body");
    } else {
        iron_emit_diag(p, IRON_ERR_EXPECTED_EXPR,
                       iron_token_span(p, t),
                       "expected expression");
    }
    /* 2026-04-10 Phase 59 01d: advance past the offending token so callers
     * don't spin. Previous comment "let the caller handle recovery" was wrong —
     * no caller recovers, and the 01c hang on tuple_return_smoke.iron traced
     * back to this exact no-advance path. */
    if (iron_peek(p) != IRON_TOK_EOF) iron_advance(p);
    return iron_make_error(p);
}

/* HARD-08: wrapper — see iron_parse_type_annotation for the pattern. */
static Iron_Node *iron_parse_expr_prec(Iron_Parser *p, int min_prec) {
    if (iron_parser_depth_exceeded(p)) {
        return iron_make_error(p);
    }
    p->recur_depth++;
    Iron_Node *r = iron_parse_expr_prec_impl(p, min_prec);
    p->recur_depth--;
    return r;
}

/* Main Pratt expression parser */
static Iron_Node *iron_parse_expr_prec_impl(Iron_Parser *p, int min_prec) {
    /* HARD-05: cancel poll at expression-parser entry. */
    if (iron_cancel_requested(p->cancel_flag)) {
        return iron_make_error(p);
    }
    Iron_Node *left = iron_parse_primary(p);
    int layers = 0;

    for (;;) {
        /* HARD-08 companion: never attach postfix/infix layers to an error
         * node while recovering. The Pratt climb is ITERATIVE, so it costs
         * no parser recursion depth — during error recovery of pathological
         * input (e.g. thousands of unclosed '('), each leftover token used
         * to wrap the error node in one more call/postfix layer, building
         * an AST whose depth is bounded only by input length and bypassing
         * the recursion guard entirely. The ANALYZER then recursed once per
         * layer and overflowed the stack (check_expr, typecheck.c) even
         * though the parser guard had tripped. An error node accretes no
         * useful structure — stop climbing and let recovery consume tokens. */
        if (left && left->kind == IRON_NODE_ERROR && p->in_error_recovery) {
            return left;
        }
        /* HARD-05: cancel poll at top of Pratt climb loop. */
        if (iron_cancel_requested(p->cancel_flag)) {
            return left; /* propagate partial result */
        }
        iron_skip_newlines(p);
        Iron_TokenKind cur = iron_peek(p);
        int prec = iron_infix_prec(cur);
        if (prec <= min_prec && cur != IRON_TOK_IS) break;
        if (cur == IRON_TOK_IS && PREC_IS <= min_prec) break;
        if (++layers > IRON_EXPR_MAX_LAYERS) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_PARSE_DEPTH_EXCEEDED,
                           iron_token_span(p, iron_current(p)),
                           "expression too long: more than 1024 operators or calls in a row",
                           "split it with intermediate bindings");
            p->in_error_recovery = true;
            return iron_make_error(p);
        }

        /* Field access / method call: expr.name or expr.name(args) */
        if (cur == IRON_TOK_DOT) {
            iron_advance(p);
            /* Reflected access: `value.(f)`. It remains a distinct field
             * access until compile-time expansion chooses the direct member. */
            if (iron_match(p, IRON_TOK_LPAREN)) {
                if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNEXPECTED_TOKEN,
                                   iron_token_span(p, iron_current(p)),
                                   "expected reflected field name after '.('", NULL);
                    return iron_make_error(p);
                }
                Iron_Token *field_tok = iron_advance(p);
                const char *field_var = iron_arena_strdup(
                    p->arena, field_tok->value, strlen(field_tok->value));
                Iron_Token *end = iron_current(p);
                if (!iron_expect(p, IRON_TOK_RPAREN)) return iron_make_error(p);
                Iron_FieldAccess *fa = ARENA_ALLOC(p->arena, Iron_FieldAccess);
                if (!fa) { p->in_error_recovery = true; return iron_make_error(p); }
                memset(fa, 0, sizeof(*fa));
                fa->kind = IRON_NODE_FIELD_ACCESS;
                fa->span = iron_span_merge(left->span, iron_token_span(p, end));
                fa->object = left;
                fa->reflected_field = field_var ? field_var : "?";
                fa->is_generated = p->generated;
                left = (Iron_Node *)fa;
                continue;
            }
            /* Phase 85 INIT: accept IRON_TOK_INIT as a method name at call
             * sites so `Window.init(...)` and `Audio.init()` continue to
             * parse under pure-superset. The keyword is only hard inside
             * object-block / interface-block bodies; here it denotes the
             * method named "init" declared via `func Type.init(...)`.
             * Phase 16: also accept IRON_TOK_COPY + IRON_TOK_DROP so that
             * `Image.copy(...)` / `Wave.copy(...)` continue to parse.
             * Phase 37: also accept the `null` / `free` keyword tokens here
             * (expression `.`-postfix only) so `Box.null()` / `b.free()`
             * parse — see iron_check_method_name_expr. */
            if (!iron_check_method_name_expr(p)) {
                /* `t.0`: positional access is not part of Iron (tuples are
                 * taken apart by destructuring, manual 2.4). */
                Iron_TokenKind after = iron_current(p)->kind;
                bool positional = after == IRON_TOK_INTEGER || after == IRON_TOK_FLOAT;
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               positional
                                   ? "a tuple has no positional access ('.0', '.1')"
                                   : "expected field or method name after '.'",
                               positional
                                   ? "take the tuple apart with `val (a, b) = t`"
                                   : NULL);
                left = iron_make_error(p);
                continue;
            }
            Iron_Token *name_tok = iron_advance(p);
            const char *name = iron_arena_strdup(p->arena, name_tok->value,
                                                  strlen(name_tok->value));
            if (!name) { /* HARD-09 REPLACE (iron_parse_expr_prec dot name) */ name = "?"; }

            /* `x.m[Type, ...](args)` and `Type.f[Type, ...](args)`: explicit
             * type arguments of a generic method or static function. Told apart from indexing a field (`x.fs[i](a)`) by the
             * first token inside the brackets (a capitalised type name, a
             * `[` of a list type, or a token that starts only a type: `shared`,
             * `weak`, `*`, `?`, or a `func` with no body) and the `(` right
             * after the `]`. */
            Iron_Node **m_type_args = NULL;
            int m_type_arg_count = 0;
            bool type_namespace = left->kind == IRON_NODE_IDENT &&
                                  ((Iron_Ident *)left)->name &&
                                  ((Iron_Ident *)left)->name[0] >= 'A' &&
                                  ((Iron_Ident *)left)->name[0] <= 'Z';
            /* The cast target is a type annotation, including compound types. */
            bool ptr_cast = type_namespace && !strcmp(((Iron_Ident *)left)->name, "Ptr") &&
                            !strcmp(name, "cast");
            /* `Type.Variant` is a variant, not a function. */
            bool variant = type_namespace && name[0] >= 'A' && name[0] <= 'Z';
            if (!variant && iron_check(p, IRON_TOK_LBRACKET) && p->pos + 1 < p->token_count) {
                Iron_Token *first = &p->tokens[p->pos + 1];
                bool typeish = first->kind == IRON_TOK_LBRACKET ||
                               first->kind == IRON_TOK_SHARED ||
                               first->kind == IRON_TOK_WEAK ||
                               first->kind == IRON_TOK_STAR ||
                               first->kind == IRON_TOK_QUESTION ||
                               (first->kind == IRON_TOK_FUNC &&
                                iron_func_is_type_at(p, p->pos + 1)) ||
                               (first->kind == IRON_TOK_IDENTIFIER && first->value &&
                                first->value[0] >= 'A' && first->value[0] <= 'Z');
                int depth = 0, j = p->pos;
                for (; j < p->token_count; j++) {
                    if (p->tokens[j].kind == IRON_TOK_LBRACKET) depth++;
                    else if (p->tokens[j].kind == IRON_TOK_RBRACKET && --depth == 0) break;
                    else if (p->tokens[j].kind == IRON_TOK_NEWLINE ||
                             p->tokens[j].kind == IRON_TOK_EOF) break;
                }
                if ((typeish || ptr_cast) && j + 1 < p->token_count &&
                    p->tokens[j].kind == IRON_TOK_RBRACKET &&
                    p->tokens[j + 1].kind == IRON_TOK_LPAREN) {
                    iron_advance(p);  /* '[' */
                    while (!iron_check(p, IRON_TOK_RBRACKET) && !iron_check(p, IRON_TOK_EOF)) {
                        arrput(m_type_args, iron_parse_type_annotation(p));
                        m_type_arg_count++;
                        if (!iron_match(p, IRON_TOK_COMMA)) break;
                    }
                    iron_expect(p, IRON_TOK_RBRACKET);
                    m_type_args = AST_ARR(m_type_args);
                }
            }

            if (iron_check(p, IRON_TOK_LPAREN)) {
                /* Heuristic: if the LHS and member both start uppercase,
                 * treat as enum construction. Lowercase enum variants are
                 * initially method calls and the resolver reclassifies them
                 * once it knows the receiver is an enum.
                 *   EnumType.variant(args) -> IRON_NODE_ENUM_CONSTRUCT
                 * Otherwise treat as method call:
                 *   variable.method(args) -> IRON_NODE_METHOD_CALL
                 * The resolver in Phase 33 will reclassify if needed. */
                if (left->kind == IRON_NODE_IDENT) {
                    Iron_Ident *ident = (Iron_Ident *)left;
                    bool looks_like_type    = (ident->name[0] >= 'A' &&
                                               ident->name[0] <= 'Z');
                    bool looks_like_variant = (name[0] >= 'A' && name[0] <= 'Z');
                    if (looks_like_type && looks_like_variant) {
                        int arg_count = 0;
                        Iron_Span rp_sp = {0};
                        Iron_Node **args = iron_parse_call_args_ex(p, &arg_count, &rp_sp);
                        Iron_EnumConstruct *ec = ARENA_ALLOC(p->arena, Iron_EnumConstruct);
                        if (!ec) { /* HARD-09 REPLACE (iron_parse_expr_prec EnumConstruct call) */ p->in_error_recovery = true; return iron_make_error(p); }
                        ec->kind          = IRON_NODE_ENUM_CONSTRUCT;
                        /* Phase 5 Plan 05-05: span ends at RPAREN. */
                        ec->span          = iron_span_merge(left->span, rp_sp);
                        ec->resolved_type = NULL;
                        ec->enum_name     = ident->name;
                        ec->variant_name  = name;
                        ec->args          = args;
                        ec->arg_count     = arg_count;
                        ec->reserved_flags[0] = true; /* source had call parentheses */
                        ec->reserved_flags[1] = p->generated;
                        ec->reserved_generic_args = NULL;
                        ec->reserved_generic_arg_count = 0;
                        left = (Iron_Node *)ec;
                    } else {
                        int arg_count = 0;
                        Iron_Span rp_sp = {0};
                        Iron_Node **args = iron_parse_call_args_ex(p, &arg_count, &rp_sp);
                        Iron_MethodCallExpr *mc = ARENA_ALLOC(p->arena, Iron_MethodCallExpr);
                        if (!mc) { /* HARD-09 REPLACE (iron_parse_expr_prec MethodCall ident) */ p->in_error_recovery = true; return iron_make_error(p); }
                        mc->kind      = IRON_NODE_METHOD_CALL;
                        /* Phase 5 Plan 05-05: span ends at RPAREN. */
                        mc->span      = iron_span_merge(left->span, rp_sp);
                        mc->resolved_type = NULL;
                        mc->object    = left;
                        mc->method    = name;
                        mc->args      = args;
                        mc->arg_count = arg_count;
                        mc->generic_args      = m_type_args;
                        mc->generic_arg_count = m_type_arg_count;
                        mc->is_generated      = p->generated;
                        left = (Iron_Node *)mc;
                    }
                } else {
                    /* Non-ident LHS: always a method call */
                    int arg_count = 0;
                    Iron_Span rp_sp = {0};
                    Iron_Node **args = iron_parse_call_args_ex(p, &arg_count, &rp_sp);
                    Iron_MethodCallExpr *mc = ARENA_ALLOC(p->arena, Iron_MethodCallExpr);
                    if (!mc) { /* HARD-09 REPLACE (iron_parse_expr_prec MethodCall nonident) */ p->in_error_recovery = true; return iron_make_error(p); }
                    mc->kind      = IRON_NODE_METHOD_CALL;
                    /* Phase 5 Plan 05-05: span ends at RPAREN. */
                    mc->span      = iron_span_merge(left->span, rp_sp);
                    mc->resolved_type = NULL;
                    mc->object    = left;
                    mc->method    = name;
                    mc->args      = args;
                    mc->arg_count = arg_count;
                    mc->generic_args      = m_type_args;
                    mc->generic_arg_count = m_type_arg_count;
                    mc->is_generated      = p->generated;
                    left = (Iron_Node *)mc;
                }
            } else {
                /* Check for a unit enum variant: UppercaseType.UppercaseVariant. */
                if (left->kind == IRON_NODE_IDENT) {
                    Iron_Ident *ident_node = (Iron_Ident *)left;
                    bool looks_like_type    = (ident_node->name[0] >= 'A' && ident_node->name[0] <= 'Z');
                    bool looks_like_variant = (name[0] >= 'A' && name[0] <= 'Z');
                    if (looks_like_type && looks_like_variant) {
                        Iron_EnumConstruct *ec = ARENA_ALLOC(p->arena, Iron_EnumConstruct);
                        if (!ec) { /* HARD-09 REPLACE (iron_parse_expr_prec EnumConstruct unit) */ p->in_error_recovery = true; return iron_make_error(p); }
                        ec->kind          = IRON_NODE_ENUM_CONSTRUCT;
                        ec->span          = iron_span_merge(left->span,
                                                            iron_token_span(p, iron_current(p)));
                        ec->resolved_type = NULL;
                        ec->enum_name     = ident_node->name;
                        ec->variant_name  = name;
                        ec->args          = NULL;
                        ec->arg_count     = 0;
                        ec->reserved_flags[0] = false;
                        ec->reserved_flags[1] = false;
                        ec->reserved_generic_args = NULL;
                        ec->reserved_generic_arg_count = 0;
                        left = (Iron_Node *)ec;
                        continue;
                    }
                }
                /* Field access: obj.field */
                bool enum_candidate = left->kind == IRON_NODE_IDENT &&
                                      ((Iron_Ident *)left)->name[0] >= 'A' &&
                                      ((Iron_Ident *)left)->name[0] <= 'Z';
                /* A lowercase enum variant is represented as FieldAccess
                 * until name resolution. Reserve enough storage for the
                 * in-place EnumConstruct rewrite used there. */
                Iron_FieldAccess *fa = enum_candidate
                    ? (Iron_FieldAccess *)iron_arena_alloc(
                          p->arena, sizeof(Iron_EnumConstruct), _Alignof(Iron_EnumConstruct))
                    : ARENA_ALLOC(p->arena, Iron_FieldAccess);
                if (!fa) { /* HARD-09 REPLACE (iron_parse_expr_prec FieldAccess) */ p->in_error_recovery = true; return iron_make_error(p); }
                fa->kind          = IRON_NODE_FIELD_ACCESS;
                fa->span          = iron_span_merge(left->span,
                                             iron_token_span(p, iron_current(p)));
                fa->object        = left;
                fa->field         = name;
                /* Phase 83-02: defensive default; typecheck flips it for
                 * pub-field reads so HIR routes through synthesized getter. */
                fa->is_pub_access = false;
                fa->is_generated  = p->generated;
                fa->is_enum_candidate = enum_candidate;
                left = (Iron_Node *)fa;
            }
            continue;
        }

        /* Index / slice: expr[idx] or expr[start..end] */
        if (cur == IRON_TOK_LBRACKET) {
            iron_advance(p);
            iron_skip_newlines(p);
            Iron_Node *idx = iron_parse_bracket_elem(p, true);
            iron_skip_newlines(p);

            /* `X[A, B]`: several type arguments of a generic. */
            Iron_Node **targs = NULL;
            if (iron_check(p, IRON_TOK_COMMA)) {
                arrput(targs, idx);
                while (iron_match(p, IRON_TOK_COMMA)) {
                    iron_skip_newlines(p);
                    Iron_Node *more = iron_parse_bracket_elem(p, true);
                    arrput(targs, more);
                    iron_skip_newlines(p);
                }
            }

            if (!targs && iron_match(p, IRON_TOK_DOTDOT)) {
                /* Slice */
                Iron_Node *end_expr = NULL;
                if (!iron_check(p, IRON_TOK_RBRACKET)) {
                    end_expr = iron_parse_expr(p);
                }
                /* The span ends at the `]` (the token after it when it is
                 * missing). */
                Iron_Token *rb = iron_expect(p, IRON_TOK_RBRACKET);
                Iron_SliceExpr *sl = ARENA_ALLOC(p->arena, Iron_SliceExpr);
                if (!sl) { /* HARD-09 REPLACE (iron_parse_expr_prec SliceExpr) */ p->in_error_recovery = true; return iron_make_error(p); }
                sl->kind   = IRON_NODE_SLICE;
                sl->span   = iron_span_merge(left->span,
                                             iron_token_span(p, rb ? rb : iron_current(p)));
                sl->object = left;
                sl->start  = idx;
                sl->end    = end_expr;
                left = (Iron_Node *)sl;
            } else {
                Iron_Token *rb = iron_expect(p, IRON_TOK_RBRACKET);
                Iron_IndexExpr *ix = ARENA_ALLOC(p->arena, Iron_IndexExpr);
                if (!ix) { /* HARD-09 REPLACE (iron_parse_expr_prec IndexExpr) */ p->in_error_recovery = true; return iron_make_error(p); }
                ix->kind   = IRON_NODE_INDEX;
                ix->span   = iron_span_merge(left->span,
                                             iron_token_span(p, rb ? rb : iron_current(p)));
                ix->object = left;
                ix->index  = idx;
                if (targs) {
                    int n = (int)arrlen(targs);
                    Iron_Node **copy = (Iron_Node **)iron_arena_arr_new(
                        p->arena, (size_t)n, sizeof(Iron_Node *));
                    if (!copy) { p->in_error_recovery = true; arrfree(targs); return iron_make_error(p); }
                    memcpy(copy, targs, sizeof(Iron_Node *) * (size_t)n);
                    ix->type_args = copy;
                    ix->type_arg_count = n;
                    arrfree(targs);
                }
                left = (Iron_Node *)ix;
            }
            continue;
        }

        /* Function call: expr(args) */
        if (cur == IRON_TOK_LPAREN) {
            int arg_count = 0;
            Iron_Span rparen_sp = {0};
            Iron_Node **args = iron_parse_call_args_ex(p, &arg_count, &rparen_sp);

            /* If callee is an Ident, may be construct or call.
             * We emit a CallExpr regardless; semantic analysis disambiguates. */
            Iron_CallExpr *call = ARENA_ALLOC(p->arena, Iron_CallExpr);
            if (!call) { /* HARD-09 REPLACE (iron_parse_expr_prec CallExpr) */ p->in_error_recovery = true; return iron_make_error(p); }
            call->kind      = IRON_NODE_CALL;
            /* Phase 5 Plan 05-05: span ends at the RPAREN, not at
             * iron_current(p) which is the NEXT token (possibly on
             * the following line). */
            call->span      = iron_span_merge(left->span, rparen_sp);
            call->callee    = left;
            call->args      = args;
            call->arg_count = arg_count;
            left = (Iron_Node *)call;
            continue;
        }

        /* is expression */
        if (cur == IRON_TOK_IS) {
            iron_advance(p);
            if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "expected type name after 'is'", NULL);
                left = iron_make_error(p);
                continue;
            }
            Iron_Token *type_tok = iron_advance(p);
            const char *type_name = iron_arena_strdup(p->arena, type_tok->value,
                                                       strlen(type_tok->value));
            if (!type_name) { /* HARD-09 REPLACE (iron_parse_expr_prec IsExpr type_name) */ type_name = "?"; }
            Iron_IsExpr *is_n = ARENA_ALLOC(p->arena, Iron_IsExpr);
            if (!is_n) { /* HARD-09 REPLACE (iron_parse_expr_prec IsExpr) */ p->in_error_recovery = true; return iron_make_error(p); }
            is_n->kind      = IRON_NODE_IS;
            is_n->span      = iron_span_merge(left->span,
                                              iron_token_span(p, iron_current(p)));
            is_n->expr      = left;
            is_n->type_name = type_name;
            left = (Iron_Node *)is_n;
            continue;
        }

        /* Binary operators */
        Iron_Token *op_tok = iron_advance(p);
        /* `a ** b`: one error instead of "expected expression" at the
         * second `*` and another at b. */
        if (op_tok->kind == IRON_TOK_STAR && iron_check(p, IRON_TOK_STAR) &&
            iron_current(p)->line == op_tok->line &&
            iron_current(p)->col == op_tok->col + 1) {
            Iron_Span pw = iron_token_span(p, op_tok);
            iron_advance(p);
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN, pw,
                           "Iron has no power operator ('**')",
                           "use Math.pow(a, b) for Float values, or multiply");
        }
        iron_skip_newlines(p);
        Iron_Node *right = iron_parse_expr_prec(p, prec);

        Iron_BinaryExpr *bin = ARENA_ALLOC(p->arena, Iron_BinaryExpr);
        if (!bin) { /* HARD-09 REPLACE (iron_parse_expr_prec BinaryExpr) */ p->in_error_recovery = true; return iron_make_error(p); }
        bin->kind  = IRON_NODE_BINARY;
        bin->span  = iron_span_merge(left->span, right->span);
        bin->left  = left;
        bin->op    = (Iron_OpKind)op_tok->kind;
        bin->right = right;
        /* Phase 96 STR-01: explicit-assignment audit (mirrors the Phase 93
         * is_pub convention). ARENA_ALLOC zero-initialises the slot, but
         * the explicit set documents the contract so any future BinaryExpr
         * alloc site can be audited via grep for `is_string_concat`. */
        bin->is_string_concat = false;
        left = (Iron_Node *)bin;
    }

    return left;
}


/* ── assert_eq / assert_ne ─────────────────────────────────────────────── */

static Iron_Node *ae_ident(Iron_Parser *p, const char *name, Iron_Span sp) {
    Iron_Ident *id = ARENA_ALLOC(p->arena, Iron_Ident);
    if (!id) return NULL;
    memset(id, 0, sizeof(*id));
    id->kind = IRON_NODE_IDENT;
    id->span = sp;
    id->name = name;
    return (Iron_Node *)id;
}

static Iron_Node *ae_text(Iron_Parser *p, const char *text, Iron_Span sp) {
    Iron_StringLit *sl = ARENA_ALLOC(p->arena, Iron_StringLit);
    if (!sl) return NULL;
    memset(sl, 0, sizeof(*sl));
    sl->kind = IRON_NODE_STRING_LIT;
    sl->span = sp;
    sl->value = iron_arena_strdup(p->arena, text, strlen(text));
    return (Iron_Node *)sl;
}

/* `assert_eq(actual, expected)` / `assert_ne(a, b)` as a statement becomes
 *     { val a = actual; val b = expected
 *       assert(a == b, "assert_eq failed at file:line: expected {b}, got {a}") }
 * so each operand is evaluated once and the checker applies the usual
 * rules: the values must compare with == (E0202) and have a text form
 * (E0334). */
static Iron_Node *desugar_assert_eq(Iron_Parser *p, Iron_Node *expr) {
    if (!expr || expr->kind != IRON_NODE_CALL) return expr;
    Iron_CallExpr *ce = (Iron_CallExpr *)expr;
    if (!ce->callee || ce->callee->kind != IRON_NODE_IDENT || ce->arg_count != 2) return expr;
    const char *fn = ((Iron_Ident *)ce->callee)->name;
    bool eq = fn && strcmp(fn, "assert_eq") == 0;
    bool ne = fn && strcmp(fn, "assert_ne") == 0;
    if (!eq && !ne) return expr;
    Iron_Span sp = expr->span;
    char an[48], bn[48], where[1024];
    snprintf(an, sizeof(an), "iron__ae_%d_a", p->pos);
    snprintf(bn, sizeof(bn), "iron__ae_%d_b", p->pos);
    snprintf(where, sizeof(where), "%s at %s:%u: ", fn,
             sp.filename ? sp.filename : "?", (unsigned)sp.line);
    const char *a_name = iron_arena_strdup(p->arena, an, strlen(an));
    const char *b_name = iron_arena_strdup(p->arena, bn, strlen(bn));

    Iron_ValDecl *va = ARENA_ALLOC(p->arena, Iron_ValDecl);
    Iron_ValDecl *vb = ARENA_ALLOC(p->arena, Iron_ValDecl);
    Iron_BinaryExpr *cmp = ARENA_ALLOC(p->arena, Iron_BinaryExpr);
    Iron_InterpString *msg = ARENA_ALLOC(p->arena, Iron_InterpString);
    Iron_CallExpr *call = ARENA_ALLOC(p->arena, Iron_CallExpr);
    Iron_Block *blk = ARENA_ALLOC(p->arena, Iron_Block);
    Iron_Node **parts = iron_arena_arr_new(p->arena, 4, sizeof(Iron_Node *));
    Iron_Node **args = iron_arena_arr_new(p->arena, 2, sizeof(Iron_Node *));
    Iron_Node **stmts = iron_arena_arr_new(p->arena, 3, sizeof(Iron_Node *));
    if (!a_name || !b_name || !va || !vb || !cmp || !msg || !call || !blk || !parts || !args || !stmts)
        return expr;

    memset(va, 0, sizeof(*va));
    va->kind = IRON_NODE_VAL_DECL; va->span = sp; va->name = a_name; va->init = ce->args[0];
    memset(vb, 0, sizeof(*vb));
    vb->kind = IRON_NODE_VAL_DECL; vb->span = sp; vb->name = b_name; vb->init = ce->args[1];

    memset(cmp, 0, sizeof(*cmp));
    cmp->kind = IRON_NODE_BINARY; cmp->span = sp;
    cmp->op = (Iron_OpKind)(eq ? IRON_TOK_EQUALS : IRON_TOK_NOT_EQUALS);
    cmp->left = ae_ident(p, a_name, sp);
    cmp->right = ae_ident(p, b_name, sp);

    char head[1100];
    snprintf(head, sizeof(head), "%s%s", where, eq ? "expected " : "both are ");
    int np = 0;
    parts[np++] = ae_text(p, head, sp);
    if (eq) {
        parts[np++] = ae_ident(p, b_name, sp);
        parts[np++] = ae_text(p, ", got ", sp);
    }
    parts[np++] = ae_ident(p, a_name, sp);
    for (int i = 0; i < np; i++) if (!parts[i]) return expr;
    memset(msg, 0, sizeof(*msg));
    msg->kind = IRON_NODE_INTERP_STRING; msg->span = sp; msg->parts = parts; msg->part_count = np;

    args[0] = (Iron_Node *)cmp;
    args[1] = (Iron_Node *)msg;
    memset(call, 0, sizeof(*call));
    call->kind = IRON_NODE_CALL; call->span = sp;
    call->callee = ae_ident(p, "assert", sp);
    call->args = args; call->arg_count = 2;
    if (!cmp->left || !cmp->right || !call->callee) return expr;

    stmts[0] = (Iron_Node *)va;
    stmts[1] = (Iron_Node *)vb;
    stmts[2] = (Iron_Node *)call;
    memset(blk, 0, sizeof(*blk));
    blk->kind = IRON_NODE_BLOCK; blk->span = sp; blk->stmts = stmts; blk->stmt_count = 3;
    return (Iron_Node *)blk;
}

static Iron_Node *iron_parse_expr(Iron_Parser *p) {
    return iron_parse_expr_prec(p, PREC_ASSIGN);
}

/* ── Statements ──────────────────────────────────────────────────────────── */

static Iron_Node *iron_parse_if_stmt(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'if' */

    Iron_Node *cond = iron_parse_expr(p);
    Iron_Node *body = iron_parse_block(p);

    Iron_Node **elif_conds  = NULL;
    Iron_Node **elif_bodies = NULL;
    int         elif_count  = 0;
    Iron_Node  *else_body   = NULL;

    iron_skip_newlines(p);
    while (iron_check(p, IRON_TOK_ELIF)) {
        iron_advance(p);
        Iron_Node *ec = iron_parse_expr(p);
        Iron_Node *eb = iron_parse_block(p);
        arrput(elif_conds, ec);
        arrput(elif_bodies, eb);
        elif_count++;
        iron_skip_newlines(p);
    }

    if (iron_check(p, IRON_TOK_ELSE)) {
        iron_advance(p);
        else_body = iron_parse_block(p);
    }

    Iron_IfStmt *n  = ARENA_ALLOC(p->arena, Iron_IfStmt);
    if (!n) { /* HARD-09 REPLACE (iron_parse_if_stmt) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind         = IRON_NODE_IF;
    n->span         = iron_span_merge(iron_token_span(p, start),
                                       else_body ? else_body->span : body->span);
    n->condition    = cond;
    n->body         = body;
    n->elif_conds   = AST_ARR(elif_conds);
    n->elif_bodies  = AST_ARR(elif_bodies);
    n->elif_count   = elif_count;
    n->else_body    = else_body;
    return (Iron_Node *)n;
}

static Iron_Node *iron_parse_while_stmt(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'while' */

    Iron_Node *cond = iron_parse_expr(p);
    Iron_Node *body = iron_parse_block(p);

    Iron_WhileStmt *n = ARENA_ALLOC(p->arena, Iron_WhileStmt);
    if (!n) { /* HARD-09 REPLACE (iron_parse_while_stmt) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind           = IRON_NODE_WHILE;
    n->span           = iron_span_merge(iron_token_span(p, start), body->span);
    n->condition      = cond;
    n->body           = body;
    return (Iron_Node *)n;
}

static Iron_Node *iron_parse_for_stmt(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'for' */

    /* var_name, or `(key, value)` for a map */
    const char *var_name2 = NULL;
    bool tuple_form = iron_match(p, IRON_TOK_LPAREN);
    if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected loop variable name after 'for'", NULL);
        return iron_make_error(p);
    }
    Iron_Token *var_tok  = iron_advance(p);
    const char *var_name = iron_arena_strdup(p->arena, var_tok->value,
                                              strlen(var_tok->value));
    if (!var_name) { /* HARD-09 REPLACE (iron_parse_for_stmt var_name) */ var_name = "?"; }
    if (tuple_form) {
        if (!iron_expect(p, IRON_TOK_COMMA)) return iron_make_error(p);
        if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected the value variable name in 'for (key, value) in ...'", NULL);
            return iron_make_error(p);
        }
        Iron_Token *var2_tok = iron_advance(p);
        var_name2 = iron_arena_strdup(p->arena, var2_tok->value, strlen(var2_tok->value));
        if (!var_name2) var_name2 = "?";
        if (!iron_expect(p, IRON_TOK_RPAREN)) return iron_make_error(p);
    }

    /* 'in' */
    if (!iron_expect(p, IRON_TOK_IN)) return iron_make_error(p);

    Iron_Node *iterable = iron_parse_expr(p);

    /* `for i in 0..n`: Iron has no range literal. Report it once and, for a
     * start of 0, read it as `range(n)` so the body is still checked;
     * before, the block failed to parse and every use of the loop variable
     * reported again. */
    if (iron_check(p, IRON_TOK_DOTDOT)) {
        Iron_Span dd_span = iron_token_span(p, iron_current(p));
        iron_advance(p);
        Iron_Node *end_expr = iron_check(p, IRON_TOK_LBRACE) ? NULL : iron_parse_expr(p);
        bool from_zero = iterable && iterable->kind == IRON_NODE_INT_LIT &&
                         ((Iron_IntLit *)iterable)->value &&
                         strcmp(((Iron_IntLit *)iterable)->value, "0") == 0;
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN, dd_span,
                       "Iron has no range literal ('..')",
                       from_zero
                           ? "write `for i in range(n)`, which counts from 0 to n - 1"
                           : "write `for i in range(end - start)` and add start, or count with a while loop");
        /* Either way the loop counts with range(end): the error above
         * already says what to write, and an Int iterable would add a
         * second one. */
        if (end_expr) {
            Iron_Ident  *callee = ARENA_ALLOC(p->arena, Iron_Ident);
            Iron_CallExpr *call = ARENA_ALLOC(p->arena, Iron_CallExpr);
            Iron_Node  **args   = NULL;
            if (callee && call) {
                callee->kind = IRON_NODE_IDENT;
                callee->span = iterable->span;
                callee->name = "range";
                arrput(args, end_expr);
                call->kind      = IRON_NODE_CALL;
                call->span      = iron_span_merge(iterable->span, end_expr->span);
                call->callee    = (Iron_Node *)callee;
                call->args      = AST_ARR(args);
                call->arg_count = 1;
                iterable = (Iron_Node *)call;
            }
        }
    }

    /* optional: parallel [( pool )] */
    bool       is_parallel = false;
    Iron_Node *pool_expr   = NULL;

    iron_skip_newlines(p);
    if (iron_check(p, IRON_TOK_PARALLEL)) {
        iron_advance(p);
        is_parallel = true;
        if (iron_check(p, IRON_TOK_LPAREN)) {
            iron_advance(p);
            pool_expr = iron_parse_expr(p);
            iron_expect(p, IRON_TOK_RPAREN);
        }
    }

    Iron_Node *body = iron_parse_block(p);

    Iron_ForStmt *n = ARENA_ALLOC(p->arena, Iron_ForStmt);
    if (!n) { /* HARD-09 REPLACE (iron_parse_for_stmt) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind         = IRON_NODE_FOR;
    n->span         = iron_span_merge(iron_token_span(p, start), body->span);
    n->var_name     = var_name;
    n->var_name2    = var_name2;
    n->iterable     = iterable;
    n->body         = body;
    n->is_parallel  = is_parallel;
    n->pool_expr    = pool_expr;
    return (Iron_Node *)n;
}

/* Parse a variant pattern: EnumName.VariantName(bindings...)
 * Returns IRON_NODE_PATTERN or IRON_NODE_ERROR. */
static Iron_Node *iron_parse_pattern(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);

    /* enum_name */
    if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected enum name in pattern", NULL);
        return iron_make_error(p);
    }
    /* The qualifier is optional: `Shape.Circle(r)` or `Circle(c)` (a bare
     * variant, or an implementor in a type match over an interface). */
    Iron_Token *enum_tok = NULL;
    if (p->pos + 1 < p->token_count && p->tokens[p->pos + 1].kind == IRON_TOK_DOT) {
        enum_tok = iron_advance(p);
        if (!iron_expect(p, IRON_TOK_DOT)) return iron_make_error(p);
    }

    /* variant_name */
    if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected variant name after '.'", NULL);
        return iron_make_error(p);
    }
    Iron_Token *variant_tok = iron_advance(p);

    const char **binding_names   = NULL;
    Iron_Node  **nested_patterns = NULL;
    int          binding_count   = 0;

    /* Optional binding list: (name, _, name, ...) */
    if (iron_match(p, IRON_TOK_LPAREN)) {
        iron_skip_newlines(p);
        while (!iron_check(p, IRON_TOK_RPAREN) && !iron_check(p, IRON_TOK_EOF)) {
            if (iron_check(p, IRON_TOK_WILDCARD)) {
                /* Wildcard _ */
                iron_advance(p);
                arrput(binding_names,   (const char *)NULL);
                arrput(nested_patterns, (Iron_Node *)NULL);
            } else if (iron_check(p, IRON_TOK_IDENTIFIER)) {
                Iron_Token *name_tok = iron_current(p);
                /* Nested pattern: uppercase identifier followed by '.' is a sub-pattern */
                bool is_nested = (name_tok->value[0] >= 'A' && name_tok->value[0] <= 'Z')
                                  && (p->pos + 1 < p->token_count)
                                  && (p->tokens[p->pos + 1].kind == IRON_TOK_DOT);
                if (is_nested) {
                    /* Recursively parse nested pattern e.g. Inner.Val(n) */
                    Iron_Node *nested_pat = iron_parse_pattern(p);
                    arrput(binding_names,   (const char *)NULL);
                    arrput(nested_patterns, nested_pat);
                } else {
                    /* Simple name binding */
                    iron_advance(p);
                    const char *bname = iron_arena_strdup(p->arena, name_tok->value,
                                                           strlen(name_tok->value));
                    if (!bname) { /* HARD-09 REPLACE (iron_parse_pattern bname) */ bname = "?"; }
                    arrput(binding_names,   bname);
                    arrput(nested_patterns, (Iron_Node *)NULL);
                }
            } else {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "expected binding name or '_' in pattern", NULL);
                break;
            }
            binding_count++;
            iron_skip_newlines(p);
            if (!iron_match(p, IRON_TOK_COMMA)) break;
            iron_skip_newlines(p);
        }
        iron_expect(p, IRON_TOK_RPAREN);
    }

    Iron_Pattern *pat   = ARENA_ALLOC(p->arena, Iron_Pattern);
    if (!pat) { /* HARD-09 REPLACE (iron_parse_pattern) */ p->in_error_recovery = true; return iron_make_error(p); }
    pat->kind           = IRON_NODE_PATTERN;
    pat->span           = iron_span_merge(iron_token_span(p, start),
                                           iron_token_span(p, iron_current(p)));
    pat->enum_name      = enum_tok ? iron_arena_strdup(p->arena, enum_tok->value,
                                                        strlen(enum_tok->value)) : NULL;
    if (enum_tok && !pat->enum_name) { /* HARD-09 REPLACE (iron_parse_pattern enum_name) */ pat->enum_name = "?"; }
    pat->variant_name   = iron_arena_strdup(p->arena, variant_tok->value,
                                             strlen(variant_tok->value));
    if (!pat->variant_name) { /* HARD-09 REPLACE (iron_parse_pattern variant_name) */ pat->variant_name = "?"; }
    pat->binding_names  = AST_ARR(binding_names);
    pat->nested_patterns = AST_ARR(nested_patterns);
    pat->binding_count  = binding_count;
    return (Iron_Node *)pat;
}

static Iron_Node *iron_parse_match_stmt(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'match' */

    Iron_Node *subject = iron_parse_expr(p);

    if (!iron_expect(p, IRON_TOK_LBRACE)) return iron_make_error(p);
    iron_skip_newlines(p);

    Iron_Node **cases = NULL;
    int case_count    = 0;
    Iron_Node *else_body = NULL;

    int arm_start = -1;
    while (!iron_check(p, IRON_TOK_RBRACE) && !iron_check(p, IRON_TOK_EOF)) {
        iron_skip_newlines(p);
        if (iron_check(p, IRON_TOK_RBRACE)) break;
        /* No-progress guard: an arm that consumed nothing (an expression
         * past the nesting limit returns an error node in place) would be
         * parsed again forever, reporting the same error each time. */
        if (p->pos == arm_start) break;
        arm_start = p->pos;

        /* else -> body */
        if (iron_check(p, IRON_TOK_ELSE)) {
            iron_advance(p);
            if (iron_check(p, IRON_TOK_LBRACE)) {
                /* Old syntax: else { body } — emit error but recover */
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "match arm body must use '->' syntax; '{' arm syntax is no longer supported",
                               NULL);
                else_body = iron_parse_block(p);
            } else {
                if (!iron_expect(p, IRON_TOK_ARROW)) {
                    /* Can't recover here cleanly — skip to closing brace */
                    iron_skip_newlines(p);
                    break;
                }
                if (iron_check(p, IRON_TOK_LBRACE)) {
                    else_body = iron_parse_block(p);
                } else {
                    Iron_Node *single = iron_parse_stmt(p);
                    Iron_Block *blk = ARENA_ALLOC(p->arena, Iron_Block);
                    if (!blk) { /* HARD-09 REPLACE (iron_parse_match_stmt else Block) */ p->in_error_recovery = true; return iron_make_error(p); }
                    blk->kind       = IRON_NODE_BLOCK;
                    blk->span       = single->span;
                    blk->stmts      = NULL;
                    IRON_ARENA_ARR_PUSH(p->arena, blk->stmts, 0, single);
                    blk->stmt_count = 1;
                    else_body = (Iron_Node *)blk;
                }
            }
            iron_skip_newlines(p);
            break;
        }

        /* Decide pattern type by lookahead:
         * IDENTIFIER followed by DOT → ADT variant pattern (EnumName.Variant(...))
         * Anything else → expression pattern (integer literal, etc.) */
        Iron_Node *pattern;
        if (iron_check(p, IRON_TOK_IDENTIFIER) &&
            p->pos + 1 < p->token_count &&
            p->tokens[p->pos + 1].kind == IRON_TOK_DOT) {
            pattern = iron_parse_pattern(p);
        } else if (iron_check(p, IRON_TOK_IDENTIFIER) &&
                   iron_current(p)->value &&
                   iron_current(p)->value[0] >= 'A' && iron_current(p)->value[0] <= 'Z' &&
                   p->pos + 1 < p->token_count &&
                   p->tokens[p->pos + 1].kind == IRON_TOK_LPAREN) {
            /* `Circle(c) ->`: an unqualified pattern with bindings. */
            pattern = iron_parse_pattern(p);
        } else {
            pattern = iron_parse_expr(p);
        }

        /* Detect old { } arm syntax — emit error but recover */
        if (iron_check(p, IRON_TOK_LBRACE)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "match arm body must use '->' syntax; '{' arm syntax is no longer supported",
                           NULL);
            /* Error recovery: parse the block anyway to continue */
            Iron_Node *cbody = iron_parse_block(p);
            Iron_MatchCase *mc = ARENA_ALLOC(p->arena, Iron_MatchCase);
            if (!mc) { /* HARD-09 REPLACE (iron_parse_match_stmt MatchCase error recovery) */ p->in_error_recovery = true; return iron_make_error(p); }
            mc->kind    = IRON_NODE_MATCH_CASE;
            mc->span    = iron_span_merge(pattern->span, cbody->span);
            mc->pattern = pattern;
            mc->body    = cbody;
            arrput(cases, (Iron_Node *)mc);
            case_count++;
            iron_skip_newlines(p);
            continue;
        }

        if (!iron_expect(p, IRON_TOK_ARROW)) {
            iron_skip_newlines(p);
            continue;
        }

        /* Body: block { ... } or single statement (wrapped in synthetic block) */
        Iron_Node *cbody;
        if (iron_check(p, IRON_TOK_LBRACE)) {
            cbody = iron_parse_block(p);
        } else {
            Iron_Node *single = iron_parse_stmt(p);
            Iron_Block *blk = ARENA_ALLOC(p->arena, Iron_Block);
            if (!blk) { /* HARD-09 REPLACE (iron_parse_match_stmt case Block) */ p->in_error_recovery = true; return iron_make_error(p); }
            blk->kind       = IRON_NODE_BLOCK;
            blk->span       = single->span;
            blk->stmts      = NULL;
            IRON_ARENA_ARR_PUSH(p->arena, blk->stmts, 0, single);
            blk->stmt_count = 1;
            cbody = (Iron_Node *)blk;
        }

        Iron_MatchCase *mc = ARENA_ALLOC(p->arena, Iron_MatchCase);
        if (!mc) { /* HARD-09 REPLACE (iron_parse_match_stmt MatchCase) */ p->in_error_recovery = true; return iron_make_error(p); }
        mc->kind    = IRON_NODE_MATCH_CASE;
        mc->span    = iron_span_merge(pattern->span, cbody->span);
        mc->pattern = pattern;
        mc->body    = cbody;
        arrput(cases, (Iron_Node *)mc);
        case_count++;
        iron_skip_newlines(p);
    }

    Iron_Token *end = iron_current(p);
    iron_expect(p, IRON_TOK_RBRACE);

    Iron_MatchStmt *n = ARENA_ALLOC(p->arena, Iron_MatchStmt);
    if (!n) { /* HARD-09 REPLACE (iron_parse_match_stmt MatchStmt) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind           = IRON_NODE_MATCH;
    n->span           = iron_span_merge(iron_token_span(p, start),
                                         iron_token_span(p, end));
    n->subject        = subject;
    n->cases          = AST_ARR(cases);
    n->case_count     = case_count;
    n->else_body      = else_body;
    return (Iron_Node *)n;
}

/* Type-directed match used by reflection. Its subject and non-else patterns
 * are type annotations, so arms that are not selected never enter ordinary
 * resolution or type checking. */
static Iron_Node *iron_parse_comptime_match_stmt(Iron_Parser *p,
                                                  Iron_Token *comptime_tok) {
    Iron_Token *match_tok = iron_current(p);
    iron_advance(p); /* match */
    Iron_Node *subject = iron_parse_type_annotation(p);
    if (!iron_expect(p, IRON_TOK_LBRACE)) return iron_make_error(p);
    iron_skip_newlines(p);

    Iron_Node **cases = NULL;
    int case_count = 0;
    Iron_Node *else_body = NULL;
    while (!iron_check(p, IRON_TOK_RBRACE) && !iron_check(p, IRON_TOK_EOF)) {
        iron_skip_newlines(p);
        if (iron_check(p, IRON_TOK_RBRACE)) break;
        bool is_else = iron_check(p, IRON_TOK_ELSE);
        Iron_Node *pattern = NULL;
        if (is_else) iron_advance(p);
        else pattern = iron_parse_type_annotation(p);
        if (!iron_expect(p, IRON_TOK_ARROW)) break;

        Iron_Node *body;
        if (iron_check(p, IRON_TOK_LBRACE)) {
            body = iron_parse_block(p);
        } else {
            Iron_Node *single = iron_parse_stmt(p);
            Iron_Block *blk = ARENA_ALLOC(p->arena, Iron_Block);
            if (!blk) { p->in_error_recovery = true; return iron_make_error(p); }
            memset(blk, 0, sizeof(*blk));
            blk->kind = IRON_NODE_BLOCK;
            blk->span = single->span;
            IRON_ARENA_ARR_PUSH(p->arena, blk->stmts, 0, single);
            blk->stmt_count = 1;
            body = (Iron_Node *)blk;
        }
        if (is_else) {
            else_body = body;
        } else {
            Iron_MatchCase *mc = ARENA_ALLOC(p->arena, Iron_MatchCase);
            if (!mc) { p->in_error_recovery = true; return iron_make_error(p); }
            memset(mc, 0, sizeof(*mc));
            mc->kind = IRON_NODE_MATCH_CASE;
            mc->span = iron_span_merge(pattern->span, body->span);
            mc->pattern = pattern;
            mc->body = body;
            arrput(cases, (Iron_Node *)mc);
            case_count++;
        }
        iron_skip_newlines(p);
    }
    Iron_Token *end = iron_current(p);
    iron_expect(p, IRON_TOK_RBRACE);

    Iron_MatchStmt *n = ARENA_ALLOC(p->arena, Iron_MatchStmt);
    if (!n) { p->in_error_recovery = true; return iron_make_error(p); }
    memset(n, 0, sizeof(*n));
    n->kind = IRON_NODE_MATCH;
    n->span = iron_span_merge(iron_token_span(p, comptime_tok),
                              iron_token_span(p, end));
    n->subject = subject;
    n->cases = AST_ARR(cases);
    n->case_count = case_count;
    n->else_body = else_body;
    n->is_comptime = true;
    (void)match_tok;
    return (Iron_Node *)n;
}

static Iron_Node *iron_parse_spawn_stmt(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'spawn' */

    /* spawn("name" [, pool]) { body }
     * We only parse the basic form here; handle_name is set by caller if needed */
    iron_expect(p, IRON_TOK_LPAREN);

    const char *spawn_name = NULL;
    if (iron_check(p, IRON_TOK_STRING)) {
        Iron_Token *nt = iron_advance(p);
        spawn_name = iron_arena_strdup(p->arena, nt->value, strlen(nt->value));
        if (!spawn_name) { /* HARD-09 REPLACE (iron_parse_spawn_stmt name) */ spawn_name = "?"; }
    } else {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected string name as first argument to spawn", NULL);
        spawn_name = "<error>";
    }

    Iron_Node *pool_expr = NULL;
    if (iron_match(p, IRON_TOK_COMMA)) {
        pool_expr = iron_parse_expr(p);
    }
    iron_expect(p, IRON_TOK_RPAREN);

    Iron_Node *body = iron_parse_block(p);

    Iron_SpawnStmt *n = ARENA_ALLOC(p->arena, Iron_SpawnStmt);
    if (!n) { /* HARD-09 REPLACE (iron_parse_spawn_stmt SpawnStmt) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind           = IRON_NODE_SPAWN;
    n->span           = iron_span_merge(iron_token_span(p, start), body->span);
    n->name           = spawn_name;
    n->pool_expr      = pool_expr;
    n->body           = body;
    n->handle_name    = NULL;
    return (Iron_Node *)n;
}

/* ── String interpolation parsing ────────────────────────────────────────── */

static size_t interp_skip_expr(const char *s, size_t len, size_t i, int lvl);

/* s[i] is the opening quote of a string literal inside an interpolated
 * expression; returns the index just past its closing quote (or len). The
 * literal's own `{...}` interpolations are skipped whole, so a quote inside
 * one of them (`"{"a{"}"}b"}"`) does not end the literal. */
static size_t interp_skip_string(const char *s, size_t len, size_t i, int lvl) {
    i++;
    while (i < len && s[i] != '"') {
        if (s[i] == '\\' && i + 1 < len) { i += 2; continue; }
        if (s[i] == '{' && lvl < 64) {
            i = interp_skip_expr(s, len, i + 1, lvl + 1);
            if (i < len) i++;
            continue;
        }
        i++;
    }
    return i < len ? i + 1 : len;
}

/* i is just past an opening '{'; returns the index of the matching '}' (or
 * len), skipping string literals with interp_skip_string. */
static size_t interp_skip_expr(const char *s, size_t len, size_t i, int lvl) {
    int depth = 1;
    while (i < len) {
        if (s[i] == '"') { i = interp_skip_string(s, len, i, lvl); continue; }
        if (s[i] == '{') depth++;
        else if (s[i] == '}' && --depth == 0) return i;
        i++;
    }
    return len;
}

/* Parse an interpolated string token value into an InterpString node.
 * raw_value is the token text (already stripped of outer quotes by the lexer).
 * Splits on { } boundaries:
 *   literal text → Iron_StringLit node
 *   {expr}       → re-lex and parse as expression
 */
static Iron_Node *iron_parse_interp_string(Iron_Parser *p, const char *raw_value,
                                            size_t raw_len, Iron_Span span) {
    Iron_InterpString *n = ARENA_ALLOC(p->arena, Iron_InterpString);
    if (!n) { /* HARD-09 REPLACE (iron_parse_interp_string) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind       = IRON_NODE_INTERP_STRING;
    n->span       = span;
    n->parts      = NULL;
    n->part_count = 0;

    if (!raw_value) {
        return (Iron_Node *)n;
    }

    /* raw_len counts zero bytes in the literal text (#453). */
    const char *s   = raw_value;
    size_t      len = raw_len ? raw_len : strlen(s);

    /* Temporary buffer for accumulating literal segments */
    char *lit_buf = (char *)malloc(len + 1);
    if (!lit_buf) return (Iron_Node *)n;

    size_t lit_len = 0;

    size_t i = 0;
    while (i < len) {
        if (s[i] == '{') {
            /* Flush accumulated literal segment */
            if (lit_len > 0) {
                lit_buf[lit_len] = '\0';
                Iron_StringLit *sl = ARENA_ALLOC(p->arena, Iron_StringLit);
                if (!sl) { /* HARD-09 REPLACE (iron_parse_interp_string StringLit segment) */ p->in_error_recovery = true; return iron_make_error(p); }
                sl->kind  = IRON_NODE_STRING_LIT;
                sl->span  = span;
                sl->value = iron_arena_strdup(p->arena, lit_buf, lit_len);
                sl->len   = lit_len;
                if (!sl->value) { /* HARD-09 REPLACE (iron_parse_interp_string StringLit segment value) */ sl->value = ""; sl->len = 0; }
                arrput(n->parts, (Iron_Node *)sl);
                n->part_count++;
                lit_len = 0;
            }

            /* Find the matching closing brace. A string literal inside the
             * expression, and any interpolation inside that literal, is
             * skipped whole: its braces and quotes are not delimiters of
             * this one. */
            i++;  /* skip '{' */
            size_t expr_start = i;
            i = interp_skip_expr(s, len, i, 0);
            /* s[i] is now the closing '}' (or end of string) */
            size_t expr_len = i - expr_start;
            if (i < len) i++;  /* skip '}' */

            /* Extract expression text */
            char *expr_buf = (char *)malloc(expr_len + 1);
            if (expr_buf) {
                memcpy(expr_buf, s + expr_start, expr_len);
                expr_buf[expr_len] = '\0';

                /* Re-lex the expression. Phase 93 VIS-03: prefer the
                 * containing token's filename (carried on `span`) so that
                 * an interpolated identifier like `{describe(...)}` inside
                 * a multi-file fixture inherits the per-file source identity
                 * the lexer's `-- @file:` marker established. Falls back to
                 * the parser's filename when the span has no filename. */
                const char *interp_fname =
                    (span.filename != NULL) ? span.filename : p->filename;
                Iron_DiagList expr_diags = iron_diaglist_create();
                Iron_Lexer    el         = iron_lexer_create(expr_buf, interp_fname,
                                                              p->arena, &expr_diags);
                /* 2026-07 diagnostics remediation: seat the sub-lexer at the
                 * expression's position inside the CONTAINING source instead
                 * of (1,1). The old behavior stamped every node inside
                 * `"{...}"` with line 1, which surfaced as runtime panic
                 * lines `<file>:1` (emit_c.c bakes LIR spans into the
                 * deref-site strings) and line-1 compile diagnostics for
                 * errors inside interpolations. Line: string-token start
                 * line + newlines seen before the `{` (multiline strings).
                 * Column: exact only for escape-free single-line prefixes
                 * (raw_value holds the escape-PROCESSED text, so each escape
                 * before the `{` shifts the column left by one) — a
                 * deliberate approximation; the line is what the deref-site
                 * and caret rendering key on. */
                {
                    uint32_t sub_line = span.line;
                    size_t   last_nl  = (size_t)-1;
                    for (size_t sc = 0; sc < expr_start && sc < len; sc++) {
                        if (s[sc] == '\n') { sub_line++; last_nl = sc; }
                    }
                    uint32_t sub_col;
                    if (last_nl == (size_t)-1) {
                        /* Same line as the opening quote: skip the quote(s).
                         * span.col is the quote position; +1 for `"`. */
                        sub_col = span.col + 1 + (uint32_t)expr_start;
                    } else {
                        sub_col = (uint32_t)(expr_start - last_nl);
                    }
                    iron_lexer_set_origin(&el, sub_line, sub_col);
                }
                Iron_Token   *expr_toks  = iron_lex_all(&el);
                int           tok_count  = 0;
                while (expr_toks[tok_count].kind != IRON_TOK_EOF) tok_count++;
                tok_count++;  /* include EOF */

                /* Parse the expression using a sub-parser */
                Iron_Parser sub = iron_parser_create(expr_toks, tok_count,
                                                      expr_buf, interp_fname,
                                                      p->arena, p->diags);
                sub.generated = p->generated;
                int errors_before = p->diags->error_count;
                Iron_Node *expr_node = iron_parse_expr_prec(&sub, PREC_NONE);
                /* The sub-parser reported why (`{t.0}`): no generic error. */
                bool interp_parse_reported = p->diags->error_count > errors_before;
                bool interp_extra_reported = false;
                /* One expression fills the braces: anything after it (`{x y}`,
                 * `{p->x}`) was dropped without a word. */
                while (sub.pos < sub.token_count &&
                       sub.tokens[sub.pos].kind == IRON_TOK_NEWLINE) sub.pos++;
                if (expr_node && expr_node->kind != IRON_NODE_ERROR &&
                    sub.pos < sub.token_count &&
                    sub.tokens[sub.pos].kind != IRON_TOK_EOF) {
                    Iron_Token *extra = &sub.tokens[sub.pos];
                    char emsg[160];
                    snprintf(emsg, sizeof(emsg),
                             "unexpected '%s' after the interpolated expression",
                             extra->value ? extra->value
                                          : iron_token_spelling(extra->kind));
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNEXPECTED_TOKEN, iron_token_span(&sub, extra),
                                   emsg,
                                   extra->kind == IRON_TOK_ARROW
                                       ? "fields are reached with '.', as in {p.x}"
                                       : "one expression goes between { and }; to show "
                                         "two values write \"{x} {y}\"");
                    expr_node = iron_make_error(p);
                    interp_extra_reported = true;
                }
                /* What the sub-lexer reported (`{1e20}`) belongs to the
                 * program; its positions are already the source's. */
                bool interp_lex_failed = false;
                for (int di = 0; di < expr_diags.count; di++) {
                    Iron_Diagnostic *d = &expr_diags.items[di];
                    iron_diag_emit(p->diags, p->arena, d->level, d->code, d->span,
                                   d->message, d->suggestion);
                    if (d->level == IRON_DIAG_ERROR) interp_lex_failed = true;
                }
                arrfree(expr_toks);
                iron_diaglist_free(&expr_diags);
                free(expr_buf);

                if (expr_node && expr_node->kind != IRON_NODE_ERROR) {
                    arrput(n->parts, expr_node);
                    n->part_count++;
                } else {
                    /* Failed to parse expression: emit diagnostic and insert ErrorNode */
                    if (!interp_extra_reported && !interp_lex_failed && !interp_parse_reported)
                        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_EXPECTED_EXPR, span,
                                       "failed to parse interpolated expression", NULL);
                    arrput(n->parts, iron_make_error(p));
                    n->part_count++;
                }
            }
        } else {
            /* Escaped braces arrive as lexer marker bytes. */
            char ch = s[i++];
            if (ch == IRON_LEX_LITERAL_ESC && i < len) ch = s[i++];
            else if (ch == IRON_LEX_LITERAL_LBRACE) ch = '{';
            else if (ch == IRON_LEX_LITERAL_RBRACE) ch = '}';
            lit_buf[lit_len++] = ch;
        }
    }

    /* Flush trailing literal */
    if (lit_len > 0) {
        lit_buf[lit_len] = '\0';
        Iron_StringLit *sl = ARENA_ALLOC(p->arena, Iron_StringLit);
        if (!sl) { /* HARD-09 REPLACE (iron_parse_interp_string StringLit tail) */ p->in_error_recovery = true; return iron_make_error(p); }
        sl->kind  = IRON_NODE_STRING_LIT;
        sl->span  = span;
        sl->value = iron_arena_strdup(p->arena, lit_buf, lit_len);
        sl->len   = lit_len;
        if (!sl->value) { /* HARD-09 REPLACE (iron_parse_interp_string StringLit tail value) */ sl->value = ""; sl->len = 0; }
        arrput(n->parts, (Iron_Node *)sl);
        n->part_count++;
        lit_len = 0;
    }
    (void)lit_len;

    free(lit_buf);
    IRON_ARENA_ARR_ADOPT(p->arena, n->parts);
    return (Iron_Node *)n;
}

/* `val match = 3`: any keyword where a binding name goes is E0175 (only
 * copy / drop / nocopy / unchecked / weak were; `match`, `type`, `in` and
 * the rest gave "expected variable name" and "expected expression"). The
 * keyword is then read as the name so the declaration parses on. */
static void iron_keyword_as_binding_name(Iron_Parser *p) {
    Iron_Token *t = iron_current(p);
    /* Only a keyword: anything else (the EOF token after `var`, whose
     * spelling used to be the alphabetic "IRON_TOK_EOF") turned into an
     * identifier lost the end of the token stream, and error recovery
     * then walked past the end of the token array. */
    if (!iron_token_is_keyword(t->kind)) return;
    const char *sp = iron_token_spelling(t->kind);
    if (!sp) return;
    char msg[160], help[160];
    snprintf(msg, sizeof(msg), "'%s' is a keyword and cannot name a binding", sp);
    snprintf(help, sizeof(help), "rename it, for example '%s_' or a more specific name", sp);
    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_KEYWORD_NOT_BINDING_NAME,
                   iron_token_span(p, t),
                   iron_arena_strdup(p->arena, msg, strlen(msg)),
                   iron_arena_strdup(p->arena, help, strlen(help)));
    t->kind  = IRON_TOK_IDENTIFIER;
    t->value = sp;
}

/* The `: T` of a binding. `val b S = ...` (the colon missing) parsed as
 * `val b` and then the statement `S = ...`: "cannot assign to val 'S'", or
 * nothing at all for `val b Box[T] = ...`, an index assignment. Report the
 * colon once and read the type, so the binding is declared as meant. */
static Iron_Node *iron_parse_binding_type(Iron_Parser *p, Iron_Token *name_tok,
                                          const char *kw) {
    if (iron_match(p, IRON_TOK_COLON)) return iron_parse_type_annotation(p);
    if ((iron_check(p, IRON_TOK_IDENTIFIER) || iron_check(p, IRON_TOK_LBRACKET)) &&
        iron_current(p)->line == name_tok->line) {
        char msg[200], help[200];
        snprintf(msg, sizeof(msg), "expected ':' between '%s' and its type",
                 name_tok->value ? name_tok->value : "?");
        snprintf(help, sizeof(help), "write '%s %s: %s'", kw,
                 name_tok->value ? name_tok->value : "x",
                 iron_current(p)->value ? iron_current(p)->value : "Type");
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_EXPECTED_COLON,
                       iron_token_span(p, iron_current(p)),
                       iron_arena_strdup(p->arena, msg, strlen(msg)),
                       iron_arena_strdup(p->arena, help, strlen(help)));
        return iron_parse_type_annotation(p);
    }
    return NULL;
}

static Iron_Node *iron_parse_val_decl(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'val' */

    /* Phase 59 01d: tuple destructure form — val (a, b, ...) [: Ty] = expr. */
    if (iron_check(p, IRON_TOK_LPAREN)) {
        iron_advance(p);  /* consume ( */
        iron_skip_newlines(p);
        const char **names = NULL;  /* stb_ds, NULL entries = wildcard */
        while (!iron_check(p, IRON_TOK_RPAREN) && !iron_check(p, IRON_TOK_EOF)) {
            if (iron_check(p, IRON_TOK_IDENTIFIER)) {
                Iron_Token *id = iron_advance(p);
                const char *tuple_name = iron_arena_strdup(p->arena, id->value,
                                                            strlen(id->value));
                if (!tuple_name) { /* HARD-09 REPLACE (iron_parse_val_decl tuple binding name) */ tuple_name = "?"; }
                arrput(names, tuple_name);
            } else if (iron_check(p, IRON_TOK_WILDCARD)) {
                iron_advance(p);
                arrput(names, NULL);  /* sentinel for wildcard */
            } else {
                iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "expected identifier or '_' in tuple destructure binding");
                /* Skip the bad element and keep it as a wildcard, so the
                 * names after it still bind and the arity is kept. */
                while (!iron_check(p, IRON_TOK_COMMA) && !iron_check(p, IRON_TOK_RPAREN) &&
                       !iron_check(p, IRON_TOK_ASSIGN) && !iron_check(p, IRON_TOK_NEWLINE) &&
                       !iron_check(p, IRON_TOK_EOF))
                    iron_advance(p);
                if (!iron_check(p, IRON_TOK_COMMA) && !iron_check(p, IRON_TOK_RPAREN)) break;
                arrput(names, NULL);
            }
            iron_skip_newlines(p);
            if (!iron_check(p, IRON_TOK_COMMA)) break;
            iron_advance(p);
            iron_skip_newlines(p);
        }
        iron_expect(p, IRON_TOK_RPAREN);
        int count = (int)arrlen(names);
        if (count < 2) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN, iron_token_span(p, start),
                           "tuple destructure requires at least 2 binding names");
            /* Bind a lone name anyway (`val (a, = 1`, `val (a) = 1`), so its
             * uses are not reported as undefined. */
            const char *only = count == 1 ? names[0] : NULL;
            arrfree(names);
            Iron_Node *init = NULL;
            if (iron_match(p, IRON_TOK_ASSIGN)) init = iron_parse_expr(p);
            if (!only) return iron_make_error(p);
            Iron_ValDecl *n = ARENA_ALLOC(p->arena, Iron_ValDecl);
            if (!n) { p->in_error_recovery = true; return iron_make_error(p); }
            memset(n, 0, sizeof(*n));
            n->kind = IRON_NODE_VAL_DECL;
            n->span = iron_span_merge(iron_token_span(p, start),
                                      init ? init->span : iron_token_span(p, iron_current(p)));
            n->name = only;
            n->init = init ? init : iron_make_error(p);
            return (Iron_Node *)n;
        }
        /* Transfer binding names into arena. */
        const char **arena_names = (const char **)iron_arena_arr_new(
            p->arena, (size_t)count, sizeof(const char *));
        if (!arena_names) { /* HARD-09 REPLACE (iron_parse_val_decl tuple arena_names) */ p->in_error_recovery = true; arrfree(names); return iron_make_error(p); }
        memcpy(arena_names, names, sizeof(const char *) * (size_t)count);
        arrfree(names);

        /* Optional type annotation : Ty (for symmetry, though rarely used). */
        Iron_Node *type_ann = NULL;
        if (iron_match(p, IRON_TOK_COLON)) {
            type_ann = iron_parse_type_annotation(p);
        }
        /* Required initializer. */
        Iron_Node *init = NULL;
        if (iron_match(p, IRON_TOK_ASSIGN)) {
            init = iron_parse_expr(p);
        } else {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "destructure binding requires an initializer '= expr'", NULL);
            if (iron_peek(p) != IRON_TOK_EOF) iron_advance(p);
            return iron_make_error(p);
        }

        Iron_ValDecl *n = ARENA_ALLOC(p->arena, Iron_ValDecl);
        if (!n) { /* HARD-09 REPLACE (iron_parse_val_decl tuple ValDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
        memset(n, 0, sizeof(*n));
        n->kind          = IRON_NODE_VAL_DECL;
        n->span          = iron_span_merge(iron_token_span(p, start),
                                            init ? init->span
                                                 : iron_token_span(p, iron_current(p)));
        n->name          = NULL;
        n->type_ann      = type_ann;
        n->init          = init;
        n->declared_type = NULL;
        n->binding_names = arena_names;
        n->binding_count = count;
        return (Iron_Node *)n;
    }

    /* Phase 16: emit a sharp diagnostic when a v4 reserved keyword appears
     * as a val binding name (e.g., `val copy = 1`). The keyword-specific
     * error code IRON_ERR_KEYWORD_NOT_BINDING_NAME (175) gives users a
     * clearer message than the generic IRON_ERR_UNEXPECTED_TOKEN.
     * Fall through to the existing IDENTIFIER check for recovery. */
    iron_keyword_as_binding_name(p);
    if (!iron_check(p, IRON_TOK_IDENTIFIER) && !iron_check(p, IRON_TOK_WILDCARD)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected variable name or tuple destructure pattern after 'val'", NULL);
        /* 2026-04-10 Phase 59 01d: advance past the offending token. Paired
         * with the no-progress guard in iron_parse_block this is belt-and-
         * braces, but it also guarantees forward progress even if this path
         * is reached from an outer caller that doesn't run the guard. */
        if (iron_peek(p) != IRON_TOK_EOF) iron_advance(p);
        return iron_make_error(p);
    }
    Iron_Token *name_tok = iron_advance(p);

    Iron_Node *type_ann = iron_parse_binding_type(p, name_tok, "val");

    Iron_Node *init = NULL;
    if (iron_match(p, IRON_TOK_ASSIGN)) {
        if (iron_check(p, IRON_TOK_SPAWN)) {
            /* val h = spawn("name") { body } -- spawn as expression */
            Iron_Node *spawn_node = iron_parse_spawn_stmt(p);
            if (spawn_node && spawn_node->kind == IRON_NODE_SPAWN) {
                Iron_SpawnStmt *ss = (Iron_SpawnStmt *)spawn_node;
                ss->handle_name = iron_arena_strdup(p->arena, name_tok->value,
                                                     strlen(name_tok->value));
                if (!ss->handle_name) { /* HARD-09 REPLACE (iron_parse_val_decl spawn handle_name) */ ss->handle_name = "?"; }
            }
            init = spawn_node;
        } else {
            init = iron_parse_expr(p);
        }
    }

    Iron_ValDecl *n = ARENA_ALLOC(p->arena, Iron_ValDecl);
    if (!n) { /* HARD-09 REPLACE (iron_parse_val_decl ValDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind          = IRON_NODE_VAL_DECL;
    n->span          = iron_span_merge(iron_token_span(p, start),
                                       init ? init->span : iron_token_span(p, name_tok));
    n->name          = iron_arena_strdup(p->arena, name_tok->value,
                                         strlen(name_tok->value));
    if (!n->name) { /* HARD-09 REPLACE (iron_parse_val_decl ValDecl name) */ n->name = "?"; }
    n->type_ann      = type_ann;
    n->init          = init;
    n->declared_type = NULL;  /* set by type checker */
    /* Phase 59 01d: destructure bindings default off; populated below if we
     * add a LPAREN branch in Task 2. */
    n->binding_names = NULL;
    n->binding_count = 0;
    return (Iron_Node *)n;
}

static bool iron_is_fields_builder_expr(Iron_Node *n) {
    if (!n) return false;
    if (n->kind == IRON_NODE_CALL)
        return iron_is_fields_builder_expr(((Iron_CallExpr *)n)->callee);
    if (n->kind == IRON_NODE_INDEX)
        return iron_is_fields_builder_expr(((Iron_IndexExpr *)n)->object);
    return n->kind == IRON_NODE_IDENT && ((Iron_Ident *)n)->name &&
           strcmp(((Iron_Ident *)n)->name, "Fields") == 0;
}

static Iron_Node *iron_parse_var_decl(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'var' */

    /* Phase 16: emit a sharp diagnostic when a v4 reserved keyword appears
     * as a var binding name (e.g., `var drop = 1`). Same pattern as val. */
    iron_keyword_as_binding_name(p);
    if (!iron_check(p, IRON_TOK_IDENTIFIER) && !iron_check(p, IRON_TOK_WILDCARD)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected variable name after 'var'", NULL);
        return iron_make_error(p);
    }
    Iron_Token *name_tok = iron_advance(p);

    Iron_Node *type_ann = iron_parse_binding_type(p, name_tok, "var");

    Iron_Node *init = NULL;
    if (iron_match(p, IRON_TOK_ASSIGN)) {
        if (iron_check(p, IRON_TOK_SPAWN)) {
            /* var h = spawn("name") { body } -- spawn as expression */
            Iron_Node *spawn_node = iron_parse_spawn_stmt(p);
            if (spawn_node && spawn_node->kind == IRON_NODE_SPAWN) {
                Iron_SpawnStmt *ss = (Iron_SpawnStmt *)spawn_node;
                ss->handle_name = iron_arena_strdup(p->arena, name_tok->value,
                                                     strlen(name_tok->value));
                if (!ss->handle_name) { /* HARD-09 REPLACE (iron_parse_var_decl spawn handle_name) */ ss->handle_name = "?"; }
            }
            init = spawn_node;
        } else {
            init = iron_parse_expr(p);
        }
    }

    Iron_VarDecl *n = ARENA_ALLOC(p->arena, Iron_VarDecl);
    if (!n) { /* HARD-09 REPLACE (iron_parse_var_decl VarDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind          = IRON_NODE_VAR_DECL;
    n->span          = iron_span_merge(iron_token_span(p, start),
                                       init ? init->span : iron_token_span(p, name_tok));
    n->name          = iron_arena_strdup(p->arena, name_tok->value,
                                         strlen(name_tok->value));
    if (!n->name) { /* HARD-09 REPLACE (iron_parse_var_decl VarDecl name) */ n->name = "?"; }
    n->type_ann      = type_ann;
    n->init          = init;
    n->declared_type = NULL;  /* set by type checker */
    n->is_reflection_builder = iron_is_fields_builder_expr(init);
    return (Iron_Node *)n;
}

/* HARD-08: wrapper — see iron_parse_type_annotation for the pattern. */
static Iron_Node *iron_parse_stmt(Iron_Parser *p) {
    if (iron_parser_depth_exceeded(p)) {
        return iron_make_error(p);
    }
    p->recur_depth++;
    Iron_Node *r = iron_parse_stmt_impl(p);
    p->recur_depth--;
    return r;
}

/* Parse a single statement */
static Iron_Node *iron_parse_stmt_impl(Iron_Parser *p) {
    /* HARD-05: cancel poll at statement parser entry. */
    if (iron_cancel_requested(p->cancel_flag)) {
        return iron_make_error(p);
    }
    iron_skip_newlines(p);

    if (iron_peek(p) == IRON_TOK_COMPTIME && p->pos + 1 < p->token_count) {
        Iron_TokenKind next = p->tokens[p->pos + 1].kind;
        if (next == IRON_TOK_FOR || next == IRON_TOK_IF || next == IRON_TOK_MATCH) {
            Iron_Token *ct = iron_advance(p);
            if (next == IRON_TOK_MATCH)
                return iron_parse_comptime_match_stmt(p, ct);
            Iron_Node *node = next == IRON_TOK_FOR
                                ? iron_parse_for_stmt(p)
                                : iron_parse_if_stmt(p);
            if (node && node->kind == IRON_NODE_FOR)
                ((Iron_ForStmt *)node)->is_comptime = true;
            else if (node && node->kind == IRON_NODE_IF)
                ((Iron_IfStmt *)node)->is_comptime = true;
            if (node) node->span = iron_span_merge(iron_token_span(p, ct), node->span);
            return node;
        }
    }

    /* Phase 21 POL-03 (Pitfall 5): `heap val p = ...` or `heap var p = ...`
     * is illegal — `heap` is not a binding modifier.
     * Token stream: [HEAP][VAL|VAR][IDENT]...
     * Intercept BEFORE the switch so the expression-statement fallthrough
     * (which routes `heap T(...)` through iron_parse_primary) is NOT taken.
     * When the peek is NOT val/var the token IS a legal `heap T(...)` expr;
     * fall through normally so the expression-statement path handles it. */
    if (iron_peek(p) == IRON_TOK_HEAP &&
        p->pos + 1 < p->token_count &&
        (p->tokens[p->pos + 1].kind == IRON_TOK_VAL ||
         p->tokens[p->pos + 1].kind == IRON_TOK_VAR)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_HEAP_BAD_POSITION,
                       iron_token_span(p, iron_current(p)),
                       "`heap` only valid at allocation expression"
                       " \342\200\224 got `heap` in binding declaration",
                       NULL);
        iron_advance(p);  /* consume `heap`, re-dispatch to val/var */
        /* fall through: switch below sees IRON_TOK_VAL or IRON_TOK_VAR */
    }

    /* A shared allocation belongs on the right-hand side of a binding. */
    if (iron_check(p, IRON_TOK_SHARED) &&
        p->pos + 1 < p->token_count) {
        Iron_TokenKind next = p->tokens[p->pos + 1].kind;
        Iron_TokenKind after = (p->pos + 2 < p->token_count)
                               ? p->tokens[p->pos + 2].kind
                               : IRON_TOK_EOF;
        bool is_bad_binding =
            /* (a) shared {val|var} ... */
            (next == IRON_TOK_VAL || next == IRON_TOK_VAR) ||
            /* (b) shared IDENT = ... (binding form without val/var keyword) */
            (next == IRON_TOK_IDENTIFIER && after == IRON_TOK_ASSIGN);
        if (is_bad_binding) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_RC_BAD_POSITION,
                           iron_token_span(p, iron_current(p)),
                           "`shared` only valid at allocation expression"
                           " \342\200\224 got `shared` in binding declaration",
                           NULL);
            iron_advance(p);  /* consume `shared`, re-dispatch */
            /* fall through: switch below picks up the next token */
        }
    }

    Iron_Token *t = iron_current(p);

    switch ((int)t->kind) {
        case IRON_TOK_VAL:
            return iron_parse_val_decl(p);
        case IRON_TOK_VAR:
            return iron_parse_var_decl(p);
        case IRON_TOK_RETURN: {
            iron_advance(p);
            Iron_Node *val = NULL;
            /* Return without value if next is } or newline/eof */
            if (!iron_check(p, IRON_TOK_RBRACE) && !iron_check(p, IRON_TOK_EOF)) {
                val = iron_parse_expr(p);
            }
            Iron_ReturnStmt *n = ARENA_ALLOC(p->arena, Iron_ReturnStmt);
            if (!n) { /* HARD-09 REPLACE (iron_parse_stmt ReturnStmt) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind  = IRON_NODE_RETURN;
            n->span  = iron_span_merge(iron_token_span(p, t),
                                        val ? val->span : iron_token_span(p, t));
            n->value = val;
            return (Iron_Node *)n;
        }
        case IRON_TOK_BREAK:
        case IRON_TOK_CONTINUE: {
            iron_advance(p);
            Iron_LoopJumpStmt *n = ARENA_ALLOC(p->arena, Iron_LoopJumpStmt);
            if (!n) { p->in_error_recovery = true; return iron_make_error(p); }
            n->kind = t->kind == IRON_TOK_BREAK ? IRON_NODE_BREAK : IRON_NODE_CONTINUE;
            n->span = iron_token_span(p, t);
            return (Iron_Node *)n;
        }
        case IRON_TOK_IF:
            return iron_parse_if_stmt(p);
        case IRON_TOK_WHILE:
            return iron_parse_while_stmt(p);
        case IRON_TOK_FOR:
            return iron_parse_for_stmt(p);
        case IRON_TOK_MATCH:
            return iron_parse_match_stmt(p);
        case IRON_TOK_DEFER: {
            iron_advance(p);
            /* Phase 32 DEFER-01: `defer` accepts ANY statement. The
             * `defer free <ident>` idiom (DEFER-02, Phase 21) keeps its
             * special-case parse into an Iron_FreeStmt so the downstream
             * structural fast-path (ds->expr->kind == IRON_NODE_FREE) in
             * hir_lower.c stays byte-identical to Phase 21. Every other
             * form is parsed as a general statement: a `{ ... }` block via
             * iron_parse_block, otherwise iron_parse_stmt (so `defer return`,
             * `defer foo()`, `defer x = 1`, etc. all parse). Iron_DeferStmt.expr
             * is `Iron_Node *` and holds any statement node. */
            Iron_Node *expr;
            if (iron_check(p, IRON_TOK_FREE)) {
                Iron_Token *free_tok = iron_current(p);
                iron_advance(p);  /* consume `free` */
                Iron_Node *free_target = iron_parse_expr(p);
                Iron_FreeStmt *fs = ARENA_ALLOC(p->arena, Iron_FreeStmt);
                if (!fs) { p->in_error_recovery = true; return iron_make_error(p); }
                fs->kind = IRON_NODE_FREE;
                fs->span = iron_span_merge(iron_token_span(p, free_tok), free_target->span);
                fs->expr = free_target;
                expr = (Iron_Node *)fs;
            } else if (iron_check(p, IRON_TOK_LBRACE)) {
                expr = iron_parse_block(p);   /* `defer { ... }` block body */
            } else {
                expr = iron_parse_stmt(p);    /* `defer <statement>` general body */
            }
            if (!expr) { /* HARD-09 REPLACE (iron_parse_stmt DeferStmt body) */ p->in_error_recovery = true; return iron_make_error(p); }
            Iron_DeferStmt *n = ARENA_ALLOC(p->arena, Iron_DeferStmt);
            if (!n) { /* HARD-09 REPLACE (iron_parse_stmt DeferStmt) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind           = IRON_NODE_DEFER;
            n->span           = iron_span_merge(iron_token_span(p, t), expr->span);
            n->expr           = expr;
            return (Iron_Node *)n;
        }
        case IRON_TOK_FREE: {
            iron_advance(p);
            Iron_Node *expr = iron_parse_expr(p);
            Iron_FreeStmt *n = ARENA_ALLOC(p->arena, Iron_FreeStmt);
            if (!n) { /* HARD-09 REPLACE (iron_parse_stmt FreeStmt) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind          = IRON_NODE_FREE;
            n->span          = iron_span_merge(iron_token_span(p, t), expr->span);
            n->expr          = expr;
            return (Iron_Node *)n;
        }
        case IRON_TOK_LEAK: {
            iron_advance(p);
            Iron_Node *expr = iron_parse_expr(p);
            Iron_LeakStmt *n = ARENA_ALLOC(p->arena, Iron_LeakStmt);
            if (!n) { /* HARD-09 REPLACE (iron_parse_stmt LeakStmt) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind          = IRON_NODE_LEAK;
            n->span          = iron_span_merge(iron_token_span(p, t), expr->span);
            n->expr          = expr;
            return (Iron_Node *)n;
        }
        case IRON_TOK_SPAWN:
            return iron_parse_spawn_stmt(p);
        case IRON_TOK_LBRACE:
            return iron_parse_block(p);
        case IRON_TOK_IN: {
            /* Phase 28 ARENA-02 (Plan 28-03): `in <arena_expr> { ... }`
             * default-arena block. Reuses IRON_TOK_IN — `arena` is NOT a
             * keyword. The for-header consumes its own `in` internally (see
             * iron_parse_for_stmt) and never reaches statement dispatch, so
             * this arm only fires for statement-position `in`. */
            Iron_Token *in_tok = t;
            iron_advance(p);  /* consume `in` */
            Iron_Node *arena_expr = iron_parse_expr(p);
            iron_skip_newlines(p);
            Iron_Node *body = iron_parse_block(p);
            Iron_InArenaBlock *n = ARENA_ALLOC(p->arena, Iron_InArenaBlock);
            if (!n) { /* HARD-09 REPLACE (iron_parse_stmt InArenaBlock) */ p->in_error_recovery = true; return iron_make_error(p); }
            n->kind       = IRON_NODE_IN_ARENA;
            n->span       = iron_span_merge(iron_token_span(p, in_tok),
                                            body ? body->span
                                                 : iron_token_span(p, in_tok));
            n->arena_expr = arena_expr;
            n->body       = body;
            return (Iron_Node *)n;
        }
        case IRON_TOK_MUT:
            /* Phase 88 BREAK-04: 'mut' as a statement-level prefix is removed in v3.0.
             * When strict-v3 is ON emit E0263; consume 'mut' and parse the remainder
             * as an expression statement for recovery.
             * Gate OFF: fall through to expression-statement / default path so
             * existing gate-off behavior is completely unchanged. */
            if (p->v3_strict_mode) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_V3_MUT_KEYWORD,
                               iron_token_span(p, t),
                               "'mut' is not a keyword; use 'var' for mutable bindings "
                               "or declare a default in-object method to mutate self",
                               "write 'var name = value' for a mutable binding");
                iron_advance(p);  /* consume 'mut' for recovery */
                return iron_parse_expr(p);
            }
            __attribute__((fallthrough));
        /* -Wswitch-enum opt-out: statement switch only handles the token kinds
         * that begin a statement keyword; every other Iron_TokenKind falls
         * through to the expression-statement / assignment default below. */
        default: {
            /* Expression statement, or assignment */
            Iron_Node *expr = iron_parse_expr(p);

            iron_skip_newlines(p);

            /* Check for assignment operators */
            Iron_TokenKind op = iron_peek(p);
            if (op == IRON_TOK_ASSIGN       ||
                op == IRON_TOK_PLUS_ASSIGN  ||
                op == IRON_TOK_MINUS_ASSIGN ||
                op == IRON_TOK_STAR_ASSIGN  ||
                op == IRON_TOK_SLASH_ASSIGN ||
                op == IRON_TOK_SHL_ASSIGN   ||
                op == IRON_TOK_SHR_ASSIGN   ||
                op == IRON_TOK_AMP_ASSIGN   ||
                op == IRON_TOK_PIPE_ASSIGN  ||
                op == IRON_TOK_CARET_ASSIGN) {
                iron_advance(p);
                iron_skip_newlines(p);
                Iron_Node *val = iron_parse_expr(p);
                Iron_AssignStmt *a = ARENA_ALLOC(p->arena, Iron_AssignStmt);
                if (!a) { /* HARD-09 REPLACE (iron_parse_stmt AssignStmt) */ p->in_error_recovery = true; return iron_make_error(p); }
                a->kind          = IRON_NODE_ASSIGN;
                a->span          = iron_span_merge(expr->span, val->span);
                a->target        = expr;
                a->value         = val;
                a->op            = (Iron_OpKind)op;
                return (Iron_Node *)a;
            }

            return desugar_assert_eq(p, expr);
        }
    }
}

/* ── Top-level declarations ──────────────────────────────────────────────── */

static Iron_Node *iron_parse_import_decl(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'import' */

    /* path: one or more identifier separated by dots */
    if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected module path after 'import'", NULL);
        return iron_make_error(p);
    }

    /* Build path string: "a.b.c" */
    char   path_buf[256];
    size_t path_len = 0;
    Iron_Token *first = iron_advance(p);
    Iron_Token *last = first;
    size_t flen = strlen(first->value);
    /* Bound the first segment copy: an identifier >= sizeof(path_buf) would
     * otherwise overflow the fixed buffer (later segments are already
     * guarded below). Truncate with a clean diagnostic instead. */
    if (flen > sizeof(path_buf) - 1) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, first),
                       "import path segment is too long (maximum 255 characters)",
                       NULL);
        flen = sizeof(path_buf) - 1;
    }
    memcpy(path_buf, first->value, flen);
    path_len = flen;

    while (iron_check(p, IRON_TOK_DOT)) {
        /* lookahead: next must be identifier */
        if (p->pos + 1 < p->token_count &&
            p->tokens[p->pos + 1].kind == IRON_TOK_IDENTIFIER) {
            iron_advance(p);  /* consume '.' */
            Iron_Token *seg = iron_advance(p);
            last = seg;
            if (path_len < sizeof(path_buf) - 2) {
                path_buf[path_len++] = '.';
                size_t slen = strlen(seg->value);
                if (path_len + slen < sizeof(path_buf) - 1) {
                    memcpy(path_buf + path_len, seg->value, slen);
                    path_len += slen;
                }
            }
        } else {
            break;
        }
    }
    path_buf[path_len] = '\0';
    const char *path = iron_arena_strdup(p->arena, path_buf, path_len);
    if (!path) { /* HARD-09 REPLACE (iron_parse_import_decl path) */ path = "?"; }

    /* optional: as alias */
    const char *alias = NULL;
    if (iron_check(p, IRON_TOK_IDENTIFIER) &&
        strcmp(iron_current(p)->value, "as") == 0) {
        iron_advance(p);  /* consume 'as' */
        if (iron_check(p, IRON_TOK_IDENTIFIER)) {
            Iron_Token *at = iron_advance(p);
            alias = iron_arena_strdup(p->arena, at->value, strlen(at->value));
            if (!alias) { /* HARD-09 REPLACE (iron_parse_import_decl alias) */ alias = "?"; }
        }
    }

    Iron_ImportDecl *n = ARENA_ALLOC(p->arena, Iron_ImportDecl);
    if (!n) { /* HARD-09 REPLACE (iron_parse_import_decl ImportDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind            = IRON_NODE_IMPORT_DECL;
    n->span            = iron_span_merge(iron_token_span(p, start),
                                          iron_token_span(p, iron_current(p)));
    n->path_span       = iron_span_merge(iron_token_span(p, first), iron_token_span(p, last));
    n->path            = path;
    n->alias           = alias;
    return (Iron_Node *)n;
}

/* ── Helper: convert Iron snake_case name to C CamelCase ─────────────────── */

/* e.g. "init_window" -> "InitWindow", "draw_text" -> "DrawText"
 * Names with no underscores are returned unchanged so that lowercase C
 * library functions like "puts" or "printf" are not accidentally capitalized. */
static const char *iron_snake_to_camel(Iron_Arena *arena, const char *name) {
    if (!name) return name;
    /* Only apply conversion when the name contains underscores */
    if (strchr(name, '_') == NULL) return name;

    size_t len = strlen(name);
    /* Output can be at most len bytes (we remove underscores, add nothing) */
    char *buf = (char *)iron_arena_alloc(arena, len + 1, 1);
    if (!buf) { /* HARD-09 REPLACE (iron_snake_to_camel) */ buf = "?"; }

    size_t out = 0;
    bool capitalize_next = true;  /* capitalize first letter */

    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (c == '_') {
            capitalize_next = true;
        } else {
            if (capitalize_next && c >= 'a' && c <= 'z') {
                buf[out++] = (char)(c - 'a' + 'A');
            } else {
                buf[out++] = c;
            }
            capitalize_next = false;
        }
    }
    buf[out] = '\0';
    return buf;
}

/* ── Parse extern func declaration ───────────────────────────────────────── */

static Iron_Node *iron_parse_extern_func(Iron_Parser *p, bool is_private, bool is_pub) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'extern' */

    if (!iron_check(p, IRON_TOK_FUNC)) {
        iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected 'func' after 'extern'");
        p->in_error_recovery = true;
        iron_parser_sync_toplevel(p);
        return iron_make_error(p);
    }
    iron_advance(p);  /* consume 'func' */

    if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
        iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected function name after 'extern func'");
        p->in_error_recovery = true;
        iron_parser_sync_toplevel(p);
        return iron_make_error(p);
    }
    Iron_Token *name_tok = iron_advance(p);
    const char *iron_name = iron_arena_strdup(p->arena, name_tok->value,
                                               strlen(name_tok->value));
    if (!iron_name) { /* HARD-09 REPLACE (iron_parse_extern_func iron_name) */ iron_name = "?"; }
    /* Derive C name: snake_case -> CamelCase */
    const char *c_name = iron_snake_to_camel(p->arena, iron_name);

    /* Parse parameter list (may be empty) */
    int         param_count = 0;
    Iron_Node **params      = iron_parse_param_list(p, &param_count);

    /* Optional return type */
    Iron_Node *ret = NULL;
    if (iron_match(p, IRON_TOK_ARROW)) {
        ret = parse_result_type(p);
    }

    /* No body for extern funcs */
    Iron_FuncDecl *f        = ARENA_ALLOC(p->arena, Iron_FuncDecl);
    if (!f) { /* HARD-09 REPLACE (iron_parse_extern_func FuncDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
    f->kind                 = IRON_NODE_FUNC_DECL;
    f->span                 = iron_span_merge(iron_token_span(p, start),
                                              ret ? ret->span
                                                  : iron_token_span(p, name_tok));
    f->name                 = iron_name;
    f->params               = params;
    f->param_count          = param_count;
    f->return_type          = ret;
    f->body                 = NULL;        /* extern funcs have no body */
    f->is_private           = is_private;
    /* `pub extern func` is visible from the package's other files, like
     * any other top-level declaration (#842). */
    f->is_pub               = is_pub;
    f->is_extern            = true;
    f->extern_c_name        = c_name;
    f->generic_params       = NULL;
    f->generic_param_count  = 0;
    f->resolved_return_type = NULL;
    f->is_readonly          = false;  /* Phase 87: readonly/pure only valid on iface sigs */
    f->is_pure              = false;
    return (Iron_Node *)f;
}

static Iron_Node *iron_parse_func_or_method(Iron_Parser *p, bool is_private, bool is_pub) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'func' */

    /* v2.1 receiver-method form: `func (name: Type) method(...) {...}`.
     * Desugars to the existing `func Type.method(name: Type, ...)`
     * MethodDecl — the receiver becomes the first positional param, and
     * the body references it by the declared name the same way that
     * Duration.to_ms (stdlib/time.iron) already does. Zero HIR/LIR
     * changes required; the resolver and lowerer see an ordinary method
     * declaration. See `.planning/REQUIREMENTS.md` GRAMMAR-01..05. */
    if (iron_check(p, IRON_TOK_LPAREN)) {
        iron_advance(p);  /* consume '(' */

        /* Receiver-binding prefix: `var` (mutable binding, v2.1), `val`
         * (immutable binding, v2.1 default, explicit form), or `mut`
         * (Phase 79 MUT-01: mutable receiver capability). These three
         * are mutually exclusive — `mut var` and `var mut` fail at the
         * name check below because the second keyword is not a valid
         * identifier.
         *
         * Semantic interpretation of the flags is Phase 80's job:
         *   - is_var           = true  → binding is mutable (v2.1 behavior unchanged)
         *   - is_mut_receiver  = true  → receiver has mutable capability (Phase 80
         *                                resolver grants this, typechecker enforces)
         *   - both false               → v2.1 val-receiver (default, immutable) */
        bool recv_is_var = false;
        bool recv_is_mut = false;
        if (iron_check(p, IRON_TOK_VAR)) {
            iron_advance(p);
            recv_is_var = true;
        } else if (iron_check(p, IRON_TOK_VAL)) {
            iron_advance(p);
        } else if (iron_check(p, IRON_TOK_MUT)) {
            iron_advance(p);
            recv_is_mut = true;
        }

        /* Phase 88 BREAK-01/02: reject receiver-method form when strict-v3 gate is ON.
         * E0260 for plain receiver, E0261 for mut-receiver. Both forms removed in v3.0. */
        if (p->v3_strict_mode) {
            int code = recv_is_mut ? IRON_ERR_V3_MUT_RECEIVER : IRON_ERR_V3_RECEIVER_SYNTAX;
            const char *msg = recv_is_mut
                ? "mut-receiver syntax 'func (mut recv: T) name()' is not supported; "
                  "declare as a default method inside 'object T { func name() { ... } }'"
                : "receiver-method syntax 'func (recv: T) name()' is not supported; "
                  "declare as a method inside 'object T { func name() { ... } }'";
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, code,
                           iron_token_span(p, start),
                           msg,
                           "move the method into the object block: object T { func name() { ... } }");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }

        if (!iron_check_name(p)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected receiver parameter name after 'func ('");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }
        Iron_Token *recv_name_tok = iron_advance(p);

        if (!iron_match(p, IRON_TOK_COLON)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected ':' after receiver name — "
                           "receiver syntax is `func (name: Type) method(...)`");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }

        Iron_Node *recv_type_ann = iron_parse_type_annotation(p);
        if (!recv_type_ann ||
            recv_type_ann->kind != IRON_NODE_TYPE_ANNOTATION) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected receiver type after ':'");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }

        /* Receiver type must be a simple named type — no tuples, arrays,
         * func types, or generics. Rejecting these early gives clear
         * diagnostics (GRAMMAR-05) instead of a cryptic downstream error. */
        Iron_TypeAnnotation *recv_ann = (Iron_TypeAnnotation *)recv_type_ann;
        if (recv_ann->is_tuple || recv_ann->is_array || recv_ann->is_func ||
            !recv_ann->name || recv_ann->generic_arg_count > 0) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN, recv_ann->span,
                           "receiver type must be a named object or enum type "
                           "(tuples, arrays, function types, and generics are not receivers)");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }

        if (!iron_match(p, IRON_TOK_RPAREN)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected ')' after receiver type");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }

        if (!iron_check_name(p)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected method name after '(receiver: Type)'");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }
        Iron_Token *recv_method_tok = iron_advance(p);

        /* Optional method-level generics (e.g. `func (l: List) map[U](...)`) */
        int         recv_generic_count  = 0;
        Iron_Node **recv_generic_params = NULL;
        if (iron_check(p, IRON_TOK_LBRACKET)) {
            recv_generic_params = iron_parse_generic_params(p, &recv_generic_count, p->arena);
        }

        int recv_explicit_count = 0;
        Iron_Node **recv_explicit_params = iron_parse_param_list(p, &recv_explicit_count);

        Iron_Node *recv_ret = NULL;
        if (iron_match(p, IRON_TOK_ARROW)) {
            recv_ret = parse_result_type(p);
        }

        Iron_Node *recv_body = iron_parse_block(p);

        /* Build the synthetic receiver Param node and prepend it to the
         * params list. The result is a MethodDecl that looks identical
         * to writing `func <Type>.<method>(<receiver_name>: <Type>, ...)`. */
        Iron_Param *synth_recv = ARENA_ALLOC(p->arena, Iron_Param);
        if (!synth_recv) iron_oom_abort("parser.c:iron_parse_func_or_method receiver param");
        synth_recv->kind            = IRON_NODE_PARAM;
        synth_recv->span            = iron_token_span(p, recv_name_tok);
        synth_recv->is_var          = recv_is_var;
        synth_recv->is_mut_receiver = recv_is_mut;  /* Phase 79 MUT-01: mut-receiver capability flag */
        synth_recv->name            = iron_arena_strdup(p->arena, recv_name_tok->value,
                                                  strlen(recv_name_tok->value));
        if (!synth_recv->name) iron_oom_abort("parser.c:iron_parse_func_or_method receiver name");
        synth_recv->type_ann = recv_type_ann;

        int recv_total = recv_explicit_count + 1;
        Iron_Node **recv_all_params = (Iron_Node **)iron_arena_arr_new(
            p->arena, (size_t)recv_total, sizeof(Iron_Node *));
        if (!recv_all_params) iron_oom_abort("parser.c:iron_parse_func_or_method receiver params");
        recv_all_params[0] = (Iron_Node *)synth_recv;
        for (int i = 0; i < recv_explicit_count; i++) {
            recv_all_params[i + 1] = recv_explicit_params[i];
        }

        Iron_MethodDecl *rm = ARENA_ALLOC(p->arena, Iron_MethodDecl);
        if (!rm) iron_oom_abort("parser.c:iron_parse_func_or_method receiver MethodDecl");
        rm->kind                 = IRON_NODE_METHOD_DECL;
        rm->span                 = iron_span_merge(iron_token_span(p, start), recv_body->span);
        rm->type_name            = iron_arena_strdup(p->arena, recv_ann->name,
                                                      strlen(recv_ann->name));
        if (!rm->type_name) iron_oom_abort("parser.c:iron_parse_func_or_method receiver type_name");
        rm->method_name          = iron_arena_strdup(p->arena, recv_method_tok->value,
                                                      strlen(recv_method_tok->value));
        if (!rm->method_name) iron_oom_abort("parser.c:iron_parse_func_or_method receiver method_name");
        rm->params               = recv_all_params;
        rm->param_count          = recv_total;
        rm->return_type          = recv_ret;
        rm->body                 = recv_body;
        rm->is_private           = is_private;
        /* Phase 93 VIS-01: top-level pub does not flow into receiver-form
         * methods; v3-strict rejects this form anyway. Default false. */
        rm->is_pub               = false;
        (void)is_pub;
        rm->generic_params       = recv_generic_params;
        rm->generic_param_count  = recv_generic_count;
        rm->resolved_return_type = NULL;
        rm->owner_sym            = NULL;
        rm->is_array_extension   = false;
        rm->elem_type_name       = NULL;
        rm->is_fusible           = false;
        rm->is_receiver_form     = true;
        rm->is_synth_accessor    = false;  /* Phase 83-01: default; 83-02 writes */
        rm->is_readonly          = false;  /* Phase 84: receiver form has no tier modifier */
        rm->is_pure              = false;
        rm->is_init              = false;  /* Phase 85: receiver form is never init */
        rm->init_name            = NULL;
        rm->is_patch_member      = false;  /* Phase 94 LIB-02 */
        return (Iron_Node *)rm;
    }

    /* Check for array extension method: func [T].method_name(...) */
    if (iron_check(p, IRON_TOK_LBRACKET)) {
        iron_advance(p);  /* consume '[' */

        /* Parse element type parameter name (e.g., T) */
        if (!iron_check_name(p)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected element type parameter in array extension method");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }
        Iron_Token *elem_type_tok = iron_advance(p);

        if (!iron_match(p, IRON_TOK_RBRACKET)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected ']' after element type in array extension method");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }

        if (!iron_match(p, IRON_TOK_DOT)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected '.' after array type in extension method");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }

        /* Phase 85 INIT: accept IRON_TOK_INIT for array extension method
         * name to keep stdlib list.iron / set.iron room to use `init` if
         * needed in future extensions. Currently no in-tree file exercises
         * this branch but the symmetry with classic Type.method form is
         * worth preserving.
         * Phase 16: also accept IRON_TOK_COPY + IRON_TOK_DROP (via helper). */
        if (!iron_check_name_or_block_kw(p)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected method name after '[T].'");
            p->in_error_recovery = true;
            iron_parser_sync_toplevel(p);
            return iron_make_error(p);
        }
        Iron_Token *method_tok = iron_advance(p);

        /* Method-level generic params (e.g., [U] in func [T].map[U](...)) */
        int         generic_count  = 0;
        Iron_Node **generic_params = NULL;
        if (iron_check(p, IRON_TOK_LBRACKET)) {
            generic_params = iron_parse_generic_params(p, &generic_count, p->arena);
        }

        int param_count = 0;
        Iron_Node **params = iron_parse_param_list(p, &param_count);

        Iron_Node *ret = NULL;
        if (iron_match(p, IRON_TOK_ARROW)) {
            ret = parse_result_type(p);
        }

        Iron_Node *body = iron_parse_block(p);

        Iron_MethodDecl *m      = ARENA_ALLOC(p->arena, Iron_MethodDecl);
        if (!m) { /* HARD-09 REPLACE (iron_parse_func_or_method array MethodDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
        m->kind                 = IRON_NODE_METHOD_DECL;
        m->span                 = iron_span_merge(iron_token_span(p, start), body->span);
        m->type_name            = "__Array";  /* sentinel: marks this as array extension */
        m->method_name          = iron_arena_strdup(p->arena, method_tok->value,
                                                     strlen(method_tok->value));
        if (!m->method_name) { /* HARD-09 REPLACE (iron_parse_func_or_method array method_name) */ m->method_name = "?"; }
        m->params               = params;
        m->param_count          = param_count;
        m->return_type          = ret;
        m->body                 = body;
        m->is_private           = is_private;
        /* Phase 93 VIS-01: top-level pub does not propagate to array-extension
         * methods; visibility flows from the array element type. Default false. */
        m->is_pub               = false;
        m->generic_params       = generic_params;
        m->generic_param_count  = generic_count;
        m->resolved_return_type = NULL;
        m->owner_sym            = NULL;
        m->is_array_extension   = true;
        m->elem_type_name       = iron_arena_strdup(p->arena, elem_type_tok->value,
                                                     strlen(elem_type_tok->value));
        if (!m->elem_type_name) { /* HARD-09 REPLACE (iron_parse_func_or_method array elem_type_name) */ m->elem_type_name = "?"; }
        m->is_receiver_form     = false;
        m->is_synth_accessor    = false;  /* Phase 83-01: default; 83-02 writes */
        m->is_readonly          = false;  /* Phase 84: array extension has no tier modifier */
        m->is_pure              = false;
        m->is_init              = false;  /* Phase 85: array extension is never init */
        m->init_name            = NULL;
        m->is_patch_member      = false;  /* Phase 94 LIB-02 */
        return (Iron_Node *)m;
    }

    /* Check for generic method: Pool[T].method or just name.
     * Accept both identifiers and 'draw' keyword (common method name). */
    if (!iron_check_name(p)) {
        iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected function name");
        p->in_error_recovery = true;
        iron_parser_sync_toplevel(p);
        return iron_make_error(p);
    }
    Iron_Token *name_tok = iron_advance(p);

    /* Generic params on the name itself: func find[T](...) */
    int         generic_count  = 0;
    Iron_Node **generic_params = NULL;
    if (iron_check(p, IRON_TOK_LBRACKET)) {
        generic_params = iron_parse_generic_params(p, &generic_count, p->arena);
    }

    /* Check for method: TypeName.method_name */
    if (iron_check(p, IRON_TOK_DOT)) {
        iron_advance(p);  /* consume '.' */

        /* The standalone form `func TypeName.method()` was removed in v3.2.
         * It is rejected everywhere, the prepended standard library
         * included: a type's functions go in its body or in a `patch object`
         * (`static func` for one without a receiver). */
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_STANDALONE_METHOD_FORM,
                       iron_token_span(p, start),
                       "the standalone form `func TypeName.method()` is "
                       "removed in v3.2",
                       "rewrite as `patch object TypeName { func method() "
                       "{ ... } }`; use `patch object` for new code");
        p->in_error_recovery = true;
        iron_parser_sync_toplevel(p);
        return iron_make_error(p);
    }

    /* Regular function */
    int param_count = 0;
    Iron_Node **params = iron_parse_param_list(p, &param_count);

    Iron_Node *ret = NULL;
    if (iron_match(p, IRON_TOK_ARROW)) {
        ret = parse_result_type(p);
    }

    Iron_Node *body = iron_parse_block(p);

    Iron_FuncDecl *f        = ARENA_ALLOC(p->arena, Iron_FuncDecl);
    if (!f) { /* HARD-09 REPLACE (iron_parse_func_or_method FuncDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
    f->kind                 = IRON_NODE_FUNC_DECL;
    f->span                 = iron_span_merge(iron_token_span(p, start), body->span);
    f->name                 = iron_arena_strdup(p->arena, name_tok->value,
                                               strlen(name_tok->value));
    if (!f->name) { /* HARD-09 REPLACE (iron_parse_func_or_method FuncDecl name) */ f->name = "?"; }
    f->params               = params;
    f->param_count          = param_count;
    f->return_type          = ret;
    f->body                 = body;
    f->is_private           = is_private;
    /* Phase 93 VIS-01: regular top-level function carries the threaded pub bit. */
    f->is_pub               = is_pub;
    f->is_extern            = false;
    f->extern_c_name        = NULL;
    f->generic_params       = generic_params;
    f->generic_param_count  = generic_count;
    f->resolved_return_type = NULL;  /* set by type checker */
    f->is_readonly          = false;  /* Phase 87: readonly/pure only valid on iface sigs */
    f->is_pure              = false;
    return (Iron_Node *)f;
}

/* Source spelling of the tokens in a signature. */
static const char *tokens_text(Iron_Parser *p, int from, int to) {
    Iron_StrBuf sb = iron_strbuf_create(32);
    bool prev_word = false;
    for (int i = from; i < to; i++) {
        Iron_Token *t = &p->tokens[i];
        if (t->kind == IRON_TOK_NEWLINE) continue;
        const char *w = t->value ? t->value : iron_token_spelling(t->kind);
        if (!w) continue;
        bool word = isalnum((unsigned char)w[0]) || w[0] == '_';
        if (word && prev_word) iron_strbuf_appendf(&sb, " ");
        iron_strbuf_appendf(&sb, "%s", w);
        if (t->kind == IRON_TOK_COMMA) iron_strbuf_appendf(&sb, " ");
        prev_word = word;
    }
    const char *r = iron_arena_strdup(p->arena, iron_strbuf_get(&sb), sb.len);
    iron_strbuf_free(&sb);
    return r;
}

/* `static` before `func` in an object, patch or interface body (#455): a
 * function of the type, called as `Type.f(args)`, with no receiver. It is
 * written after `pub` and before `func`; a tier modifier on either side of
 * it is an error (there is no `self` for the tier to restrict), and only a
 * function can be static. Returns true when the member is a static func. */
static bool iron_parse_static_modifier(Iron_Parser *p, bool *is_readonly, bool *is_pure) {
    bool tier_before = *is_readonly || *is_pure;
    if (!iron_check(p, IRON_TOK_STATIC)) return false;
    Iron_Token *st = iron_advance(p);
    bool tier_after = false;
    if (iron_check(p, IRON_TOK_READONLY) || iron_check(p, IRON_TOK_PURE)) {
        tier_after = true;
        iron_advance(p);
        if (iron_check(p, IRON_TOK_READONLY) || iron_check(p, IRON_TOK_PURE)) iron_advance(p);
    }
    if (tier_before || tier_after) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_TIER_MODIFIER_PLACEMENT,
                       iron_token_span(p, st),
                       "a static function has no receiver: 'readonly' and "
                       "'pure' do not apply to it",
                       "remove the modifier, or drop `static` to declare a method");
        *is_readonly = false;
        *is_pure     = false;
    }
    if (!iron_check(p, IRON_TOK_FUNC)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_TIER_MODIFIER_PLACEMENT,
                       iron_token_span(p, st),
                       "only a function can be static",
                       "write `static func name(params) -> T { ... }`");
        return false;
    }
    return true;
}

static Iron_Node *iron_parse_object_decl(Iron_Parser *p, bool is_private, bool is_pub,
                                         bool is_nocopy, Iron_Node ***extra_decls_out) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'object' */

    if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
        iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected object name");
        p->in_error_recovery = true;
        iron_parser_sync_toplevel(p);
        return iron_make_error(p);
    }
    Iron_Token *name_tok = iron_advance(p);

    /* Optional generic params */
    int generic_count = 0;
    Iron_Node **generic_params = NULL;
    if (iron_check(p, IRON_TOK_LBRACKET)) {
        generic_params = iron_parse_generic_params(p, &generic_count, p->arena);
    }

    /* `extends` was removed: Iron has no inheritance. Report it once and
     * skip the parent name so the rest of the declaration still parses. */
    const char *extends_name = NULL;
    if (iron_check(p, IRON_TOK_EXTENDS)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "`extends` is not supported: Iron has no inheritance",
                       "use `impl` to conform to an interface, and composition "
                       "(a field of the other type) to reuse state and behavior");
        iron_advance(p);
        if (iron_check(p, IRON_TOK_IDENTIFIER)) iron_advance(p);
    }

    /* Optional: impl I1, I2 (`implements` is reported and accepted for
     * recovery). */
    const char **impl_names = NULL;
    int          impl_count = 0;
    Iron_Span   *impl_spans = NULL;
    if (iron_check_implements_word(p) || iron_check(p, IRON_TOK_IMPL)) {
        iron_advance(p);
        while (iron_check(p, IRON_TOK_IDENTIFIER)) {
            Iron_Token *it = iron_advance(p);
            const char *iname = iron_arena_strdup(p->arena, it->value,
                                                   strlen(it->value));
            if (!iname) { /* HARD-09 REPLACE (iron_parse_object_decl impl iname) */ iname = "?"; }
            arrput(impl_names, iname);
            arrput(impl_spans, iron_token_span(p, it));
            impl_count++;
            if (!iron_match(p, IRON_TOK_COMMA)) break;
        }
    }
    impl_names = AST_ARR(impl_names);
    impl_spans = AST_ARR(impl_spans);

    /* Body: { field* } */
    if (!iron_expect(p, IRON_TOK_LBRACE)) return iron_make_error(p);
    iron_skip_newlines(p);

    Iron_Node **fields = NULL;
    int field_count    = 0;
    int var_field_count = 0;  /* mutable (var) fields only — used for E0264 */
    bool missing_init = false;

    while (!iron_check(p, IRON_TOK_RBRACE) && !iron_check(p, IRON_TOK_EOF)) {
        iron_skip_newlines(p);
        if (iron_check(p, IRON_TOK_RBRACE)) break;
        /* The `///` run above a member documents it: methods dropped it, so
         * hover showed nothing and a deprecated no-op could not be told
         * apart (#322). */
        Iron_DocRun member_doc = iron_collect_doc_run(p, p->arena);

        /* Phase 83 ACCESS-02: optional `pub` modifier on fields and methods.
         * At method level in Plan 83-01 the bit is silently accepted but has
         * no AST effect — methods default public in v2.2; Phase 88 flips the
         * default. At field level the bit lands on Iron_Field.is_pub and
         * drives accessor synthesis in Plan 83-02. */
        bool member_is_pub = false;
        if (iron_check(p, IRON_TOK_PUB)) {
            iron_advance(p);
            member_is_pub = true;
        }

        /* Phase 84 MUTTIER-01/02/03: optional tier modifier after pub, before
         * func. `readonly` XOR `pure` — never both. Valid only on object-block
         * methods; top-level placement is rejected by the top-level decl loop
         * via IRON_ERR_TIER_MODIFIER_PLACEMENT. */
        bool member_is_readonly = false;
        bool member_is_pure     = false;
        if (iron_check(p, IRON_TOK_READONLY)) {
            iron_advance(p);
            member_is_readonly = true;
            if (iron_check(p, IRON_TOK_PURE)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_TIER_MODIFIER_PLACEMENT,
                               iron_token_span(p, iron_current(p)),
                               "method cannot be both 'readonly' and 'pure' "
                               "- pick one tier", NULL);
                iron_advance(p);  /* consume 'pure' to recover */
            }
        } else if (iron_check(p, IRON_TOK_PURE)) {
            iron_advance(p);
            member_is_pure = true;
            if (iron_check(p, IRON_TOK_READONLY)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_TIER_MODIFIER_PLACEMENT,
                               iron_token_span(p, iron_current(p)),
                               "method cannot be both 'pure' and 'readonly' "
                               "- pick one tier", NULL);
                iron_advance(p);  /* consume 'readonly' to recover */
            }
        }

        bool member_is_static =
            iron_parse_static_modifier(p, &member_is_readonly, &member_is_pure);

        /* Phase 85 INIT-03/07/08/11: init declaration inside object body.
         *
         * Two forms are accepted:
         *   Anonymous: `init(params) { body }`        -> init_name = NULL
         *   Named:     `init <ident>(params) { body }` -> init_name = <ident>
         *
         * Flag interactions with previously-consumed modifiers:
         *   `readonly init` / `pure init`: Phase 84 E0245 already rejected
         *     these at the modifier-consumption block above (the modifier
         *     keyword was consumed but `init` is not `func`, so we fall
         *     through and the readonly/pure flags would be silently dropped).
         *     To honor MUTTIER-07 we emit E0245 here when a tier flag is
         *     set - the modifier is a placement violation on an init.
         *   `pub init`: init visibility is tied to the object; reject with
         *     IRON_ERR_UNEXPECTED_TOKEN and a locked message. Recovery
         *     continues parsing the init so one diagnostic = one signal.
         *
         * Return-type rejection (INIT-11 parser side): `init() -> T` is a
         * parse error; the `->` token is consumed and the type annotation
         * discarded so the rest of the object body keeps parsing cleanly.
         *
         * The resulting Iron_MethodDecl mirrors the Phase 82 in-block shape
         * (is_receiver_form = true, synthesized self param) so Phase 79's
         * resolver path handles it without modification. Plan 85-02 reads
         * is_init to gate definite-assignment and delegation-rejection. */
        /* Phase 16: `copy { ... }` and `drop { ... }` inside an object body
         * are block-introducing keywords (semantics reserved for Phase 24).
         * Parse them as MethodDecl stubs with is_receiver_form=true and
         * is_init=false. These branches must come BEFORE the helper-based
         * name check so the keywords win as block-introducers inside
         * `object X { ... }`. */
        if (iron_check(p, IRON_TOK_COPY) || iron_check(p, IRON_TOK_DROP)) {
            Iron_Token *kw_tok = iron_current(p);
            const char *kw_name = iron_check(p, IRON_TOK_COPY) ? "copy" : "drop";
            iron_advance(p);  /* consume 'copy' or 'drop' */

            /* Parse the block body: `copy { ... }` or `drop { ... }` */
            Iron_Node *kw_body = iron_parse_block(p);

            /* Synthesize self receiver param (same pattern as INIT branch). */
            Iron_Param *synth_self = ARENA_ALLOC(p->arena, Iron_Param);
            if (!synth_self) iron_oom_abort("parser.c:iron_parse_object_decl copy/drop synth self");
            synth_self->kind            = IRON_NODE_PARAM;
            synth_self->span            = iron_token_span(p, kw_tok);
            synth_self->is_var          = false;
            synth_self->is_mut_receiver = true;
            synth_self->name            = iron_arena_strdup(p->arena, "self", 4);
            if (!synth_self->name) iron_oom_abort("parser.c:iron_parse_object_decl copy/drop self name");

            Iron_TypeAnnotation *self_type = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
            if (!self_type) iron_oom_abort("parser.c:iron_parse_object_decl copy/drop self type");
            memset(self_type, 0, sizeof(*self_type));
            self_type->kind = IRON_NODE_TYPE_ANNOTATION;
            self_type->span = iron_token_span(p, kw_tok);
            self_type->name = iron_arena_strdup(p->arena, name_tok->value,
                                                 strlen(name_tok->value));
            if (!self_type->name) iron_oom_abort("parser.c:iron_parse_object_decl copy/drop self type name");
            synth_self->type_ann = (Iron_Node *)self_type;

            Iron_Node **all_params = (Iron_Node **)iron_arena_arr_new(
                p->arena, 1, sizeof(Iron_Node *));
            if (!all_params) iron_oom_abort("parser.c:iron_parse_object_decl copy/drop params array");
            all_params[0] = (Iron_Node *)synth_self;

            Iron_MethodDecl *m = ARENA_ALLOC(p->arena, Iron_MethodDecl);
            if (!m) iron_oom_abort("parser.c:iron_parse_object_decl copy/drop MethodDecl");
            m->kind                 = IRON_NODE_METHOD_DECL;
            m->span                 = iron_span_merge(iron_token_span(p, kw_tok),
                                                       kw_body ? kw_body->span
                                                               : iron_token_span(p, kw_tok));
            m->type_name            = iron_arena_strdup(p->arena, name_tok->value,
                                                         strlen(name_tok->value));
            if (!m->type_name) iron_oom_abort("parser.c:iron_parse_object_decl copy/drop type_name");
            m->method_name          = iron_arena_strdup(p->arena, kw_name, strlen(kw_name));
            if (!m->method_name) iron_oom_abort("parser.c:iron_parse_object_decl copy/drop method_name");
            m->params               = all_params;
            m->param_count          = 1;
            m->return_type          = NULL;
            m->body                 = kw_body;
            m->is_private           = false;
            m->is_pub               = member_is_pub;
            m->generic_params       = NULL;
            m->generic_param_count  = 0;
            m->resolved_return_type = NULL;
            m->owner_sym            = NULL;
            m->is_array_extension   = false;
            m->elem_type_name       = NULL;
            m->is_fusible           = false;
            m->is_receiver_form     = true;
            m->is_synth_accessor    = false;
            /* Phase 24 Plan 24-02 E0287: honour readonly/pure modifiers consumed
             * above so `readonly drop { ... }` sets is_readonly=true and typecheck
             * can emit IRON_ERR_DROP_NOT_READONLY at check_method_decl. */
            m->is_readonly          = member_is_readonly;
            m->is_pure              = member_is_pure;
            m->is_init              = false;
            m->init_name            = NULL;
            m->is_patch_member      = false;
            /* Phase 24 DROP-01/06 (Plan 24-01): flag drop/copy blocks */
            m->is_drop              = (strcmp(kw_name, "drop") == 0);
            m->is_copy              = (strcmp(kw_name, "copy") == 0);

            iron_apply_doc_run(p, (Iron_Node *)m, member_doc);
            if (extra_decls_out) {
                arrput(*extra_decls_out, (Iron_Node *)m);
            }
            iron_skip_newlines(p);
            continue;
        }

        if (iron_check(p, IRON_TOK_INIT)) {
            Iron_Token *istart = iron_current(p);
            /* Phase 93 VIS-04 (Plan 93-02): `pub init` is only valid when the
             * enclosing object itself is `pub`. The function parameter `is_pub`
             * is the truth source for the enclosing-object visibility (Plan
             * 93-01 added it). Two cases:
             *
             *   member_is_pub && !is_pub: emit a diagnostic that points at
             *     the enclosing visibility so the user knows which knob to
             *     flip. The message includes the enclosing object's name to
             *     stay unambiguous in multi-object files; the locked
             *     substrings "`pub init` is only valid inside a `pub object`"
             *     and "the enclosing" are matched verbatim by Plan 93-04's
             *     compile_fail fixture.
             *
             *   member_is_pub && is_pub: accept silently. The MethodDecl
             *     ARENA_ALLOC site below already sets `m->is_pub =
             *     member_is_pub`, which is now true and the enclosing object
             *     is pub - exactly the case VIS-04 requires.
             *
             * member_is_pub == false on either branch keeps the existing
             * behavior (init defaults to is_pub == false, even inside a
             * `pub object`; CONTEXT: pub-on-type does NOT propagate). */
            if (member_is_pub && !is_pub) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "`pub init` is only valid inside a `pub object`; "
                         "the enclosing `object %s` is private - mark it "
                         "`pub` or remove `pub` from this init",
                         name_tok && name_tok->value ? name_tok->value
                                                     : "<unnamed>");
                const char *msg_copy = iron_arena_strdup(p->arena, msg,
                                                          strlen(msg));
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, istart),
                               msg_copy ? msg_copy
                                        : "`pub init` requires a `pub object` "
                                          "enclosing",
                               NULL);
                /* Recover: continue parsing the init body so one diagnostic
                 * represents the pub-init violation; matches the pre-Plan-93
                 * recovery shape. */
            }
            if (member_is_readonly || member_is_pure) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_TIER_MODIFIER_PLACEMENT,
                               iron_token_span(p, istart),
                               "init cannot be 'readonly' or 'pure' - init "
                               "always writes self to initialize fields",
                               NULL);
                /* Drop the tier flags; init is always default-mutating. */
                member_is_readonly = false;
                member_is_pure     = false;
            }
            iron_advance(p);  /* consume 'init' */

            /* Named vs anonymous: named form has IDENTIFIER before `(`. */
            const char *init_name = NULL;
            const char *method_name = NULL;
            if (iron_check(p, IRON_TOK_IDENTIFIER)) {
                Iron_Token *nt = iron_advance(p);
                init_name = iron_arena_strdup(p->arena, nt->value,
                                               strlen(nt->value));
                if (!init_name) iron_oom_abort("parser.c:iron_parse_object_decl init name");
                /* Named init uses its name for call-site dispatch. */
                method_name = init_name;
            } else {
                /* Anonymous init: method_name is the literal "init" so the
                 * resolver finds it under Type.init and Plan 85-02 can match
                 * on method_name == "init" when is_init is true. */
                method_name = iron_arena_strdup(p->arena, "init", 4);
                if (!method_name) iron_oom_abort("parser.c:iron_parse_object_decl anon init name");
            }

            /* Explicit params (no receiver in source; synth self below). */
            int explicit_count = 0;
            Iron_Node **explicit_params = iron_parse_param_list(p, &explicit_count);

            /* INIT-11 parser branch: explicit return type is forbidden on
             * init. Emit a diagnostic and consume the `-> T` so later tokens
             * still parse as an init body. */
            if (iron_check(p, IRON_TOK_ARROW)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "init cannot declare a return type - init "
                               "always returns Self", NULL);
                iron_advance(p);  /* consume '->' */
                (void)iron_parse_type_annotation(p);  /* discard the type */
            }

            Iron_Node *ibody = iron_parse_block(p);

            /* Synthesize self param; mirrors Phase 82 in-block synthesis. */
            Iron_Param *synth_self = ARENA_ALLOC(p->arena, Iron_Param);
            if (!synth_self) iron_oom_abort("parser.c:iron_parse_object_decl init synth self");
            synth_self->kind            = IRON_NODE_PARAM;
            synth_self->span            = iron_token_span(p, istart);
            synth_self->is_var          = false;
            /* Init ALWAYS writes self.field to establish initial values;
             * the receiver is mutating regardless of any tier modifier that
             * might have been rejected above. Plan 85-02 relies on this. */
            synth_self->is_mut_receiver = true;
            synth_self->name            = iron_arena_strdup(p->arena, "self", 4);
            if (!synth_self->name) iron_oom_abort("parser.c:iron_parse_object_decl init self name");

            Iron_TypeAnnotation *self_type = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
            if (!self_type) iron_oom_abort("parser.c:iron_parse_object_decl init self type");
            memset(self_type, 0, sizeof(*self_type));
            self_type->kind = IRON_NODE_TYPE_ANNOTATION;
            self_type->span = iron_token_span(p, istart);
            self_type->name = iron_arena_strdup(p->arena, name_tok->value,
                                                 strlen(name_tok->value));
            if (!self_type->name) iron_oom_abort("parser.c:iron_parse_object_decl init self type name");
            synth_self->type_ann = (Iron_Node *)self_type;

            int total = explicit_count + 1;
            Iron_Node **all_params = (Iron_Node **)iron_arena_arr_new(
                p->arena, (size_t)total, sizeof(Iron_Node *));
            if (!all_params) iron_oom_abort("parser.c:iron_parse_object_decl init params array");
            all_params[0] = (Iron_Node *)synth_self;
            for (int i = 0; i < explicit_count; i++) {
                all_params[i + 1] = explicit_params[i];
            }

            Iron_MethodDecl *m = ARENA_ALLOC(p->arena, Iron_MethodDecl);
            if (!m) iron_oom_abort("parser.c:iron_parse_object_decl init MethodDecl");
            m->kind                 = IRON_NODE_METHOD_DECL;
            m->span                 = iron_span_merge(iron_token_span(p, istart),
                                                       ibody ? ibody->span
                                                             : iron_token_span(p, istart));
            m->type_name            = iron_arena_strdup(p->arena, name_tok->value,
                                                         strlen(name_tok->value));
            if (!m->type_name) iron_oom_abort("parser.c:iron_parse_object_decl init type_name");
            m->method_name          = method_name;
            m->params               = all_params;
            m->param_count          = total;
            m->return_type          = NULL;   /* INIT-11: always NULL */
            m->body                 = ibody;
            m->is_private           = false;
            /* Phase 93 VIS-01/04: store the in-source `pub` bit on the init
             * MethodDecl. Plan 93-02 enforces the gate that this is valid
             * only when the enclosing object is `pub`; this plan only stores
             * the bit so it round-trips through the printer. */
            m->is_pub               = member_is_pub;
            m->generic_params       = NULL;
            m->generic_param_count  = 0;
            m->resolved_return_type = NULL;
            m->owner_sym            = NULL;
            m->is_array_extension   = false;
            m->elem_type_name       = NULL;
            m->is_fusible           = false;
            m->is_receiver_form     = true;   /* triggers Phase 79 resolver */
            m->is_synth_accessor    = false;
            m->is_readonly          = false;
            m->is_pure              = false;
            m->is_init              = true;
            m->init_name            = init_name;  /* NULL for anonymous */
            m->is_patch_member      = false;  /* Phase 94 LIB-02: in-block init on regular object */

            iron_apply_doc_run(p, (Iron_Node *)m, member_doc);
            if (extra_decls_out) {
                arrput(*extra_decls_out, (Iron_Node *)m);
            }
            iron_skip_newlines(p);
            continue;
        }

        /* Phase 82 GRAMMAR-01..04: in-block method declaration.
         * `func name(params) [-> ret] { body }` inside an object body
         * desugars to a top-level Iron_MethodDecl with is_receiver_form=true,
         * identical in shape to `func (r: T) name()` from Phase 79. The
         * synthesized `self` param is prepended to the explicit param list.
         * The resulting MethodDecl is pushed into *extra_decls_out; the
         * top-level iron_parse loop flushes it into program->decls
         * immediately after this ObjectDecl. */
        if (iron_check(p, IRON_TOK_FUNC)) {
            Iron_Token *fstart = iron_current(p);
            iron_advance(p);  /* consume 'func' */

            /* The block-introducer keywords are also legal method names once
             * `func` has been consumed: the body loop branches on a bare
             * COPY/DROP/INIT above, so `copy {}` still wins as a block and only
             * `func copy()` reaches here. Keyword tokens carry their lexeme as
             * `value`, so downstream by-name dispatch works unchanged. */
            if (!iron_check_name_or_block_kw(p)) {
                iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "expected method name in object body");
                iron_parser_sync_member(p);
                iron_skip_newlines(p);
                continue;
            }
            Iron_Token *mname_tok = iron_advance(p);

            /* Optional method type parameters: func name[T](...) */
            int m_generic_count = 0;
            Iron_Node **m_generic_params = NULL;
            if (iron_check(p, IRON_TOK_LBRACKET)) {
                m_generic_params = iron_parse_generic_params(p, &m_generic_count, p->arena);
            }

            /* Explicit params (no receiver in source; we synthesize self). */
            int explicit_count = 0;
            Iron_Node **explicit_params = iron_parse_param_list(p, &explicit_count);

            /* Optional return type */
            Iron_Node *mret = NULL;
            if (iron_match(p, IRON_TOK_ARROW)) {
                mret = parse_result_type(p);
            }

            /* Body */
            Iron_Node *mbody = iron_parse_block(p);

            /* Synthesize the implicit `self` receiver param. Mirrors the
             * receiver-param synthesis pattern at parser.c:2392-2411. */
            Iron_Param *synth_self = ARENA_ALLOC(p->arena, Iron_Param);
            if (!synth_self) iron_oom_abort("parser.c:iron_parse_object_decl in-block synth self");
            synth_self->kind            = IRON_NODE_PARAM;
            synth_self->span            = iron_token_span(p, fstart);
            synth_self->is_var          = false;
            /* Phase 82 in-block method receivers are default-mutating per
             * CONTEXT.md: "Default-mutating receiver ABI uses pointer-receiver
             * from Phase 82 onward — matches v2.2 `mut` path." Phase 84 MUTTIER
             * flips is_mut_receiver off for readonly/pure methods: those tiers
             * cannot write self, so the receiver binding is logically non-mut
             * and MUT-04 (E0235) must NOT fire when a val-bound receiver calls
             * a readonly/pure method (MUTTIER-05 lock). Mutable-default methods
             * keep is_mut_receiver=true; readonly/pure methods get false. */
            synth_self->is_mut_receiver = !(member_is_readonly || member_is_pure);
            synth_self->name            = iron_arena_strdup(p->arena, "self", 4);
            if (!synth_self->name) iron_oom_abort("parser.c:iron_parse_object_decl in-block self name");

            /* Type annotation for self: the enclosing object type. */
            Iron_TypeAnnotation *self_type = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
            if (!self_type) iron_oom_abort("parser.c:iron_parse_object_decl in-block self type");
            memset(self_type, 0, sizeof(*self_type));
            self_type->kind = IRON_NODE_TYPE_ANNOTATION;
            self_type->span = iron_token_span(p, fstart);
            self_type->name = iron_arena_strdup(p->arena, name_tok->value,
                                                 strlen(name_tok->value));
            if (!self_type->name) iron_oom_abort("parser.c:iron_parse_object_decl in-block self type name");
            synth_self->type_ann = (Iron_Node *)self_type;

            /* Prepend synth_self to explicit params. */
            int total = explicit_count + 1;
            Iron_Node **all_params = (Iron_Node **)iron_arena_arr_new(
                p->arena, (size_t)total, sizeof(Iron_Node *));
            if (!all_params) iron_oom_abort("parser.c:iron_parse_object_decl in-block params array");
            all_params[0] = (Iron_Node *)synth_self;
            for (int i = 0; i < explicit_count; i++) {
                all_params[i + 1] = explicit_params[i];
            }
            if (member_is_static) {
                /* No receiver: the declared parameters only. */
                all_params = explicit_params;
                total      = explicit_count;
            }

            /* Build the Iron_MethodDecl; mirror parser.c:2413-2436. */
            Iron_MethodDecl *m = ARENA_ALLOC(p->arena, Iron_MethodDecl);
            if (!m) iron_oom_abort("parser.c:iron_parse_object_decl in-block MethodDecl");
            m->kind                 = IRON_NODE_METHOD_DECL;
            m->span                 = iron_span_merge(iron_token_span(p, fstart),
                                                       mbody ? mbody->span
                                                             : iron_token_span(p, fstart));
            m->type_name            = iron_arena_strdup(p->arena, name_tok->value,
                                                         strlen(name_tok->value));
            if (!m->type_name) iron_oom_abort("parser.c:iron_parse_object_decl in-block type_name");
            m->method_name          = iron_arena_strdup(p->arena, mname_tok->value,
                                                         strlen(mname_tok->value));
            if (!m->method_name) iron_oom_abort("parser.c:iron_parse_object_decl in-block method_name");
            m->params               = all_params;
            m->param_count          = total;
            m->return_type          = mret;
            m->body                 = mbody;
            m->is_private           = false;  /* Phase 82: default public; Phase 83 adds pub opt-in */
            m->generic_params       = m_generic_params;
            m->generic_param_count  = m_generic_count;
            m->resolved_return_type = NULL;
            m->owner_sym            = NULL;
            m->is_array_extension   = false;
            m->elem_type_name       = NULL;
            m->is_fusible           = false;
            m->is_receiver_form     = true;   /* CRITICAL: triggers Phase 79 resolver path */
            /* Phase 93 VIS-01/04: in-block `pub func` lands the bit on the
             * MethodDecl. Plan 93-02 enforces that this is only valid when
             * the enclosing object is `pub`; here we just store the bit so
             * the printer round-trips it. */
            m->is_pub               = member_is_pub;
            /* Phase 83-01: default; Plan 83-02 flips on for synthesized
             * accessor methods; Phase 84 MUTTIER reads the bit. */
            m->is_synth_accessor    = false;
            /* Phase 84 MUTTIER-01/02/03: carry the tier modifier consumed by
             * the object body loop onto the AST. Plan 84-02 reads these bits
             * to fire tier-violation diagnostics (E0238..E0244). */
            m->is_readonly          = member_is_readonly;
            m->is_pure              = member_is_pure;
            /* Phase 85 INIT: Phase 82 in-block `func` is never init; the init
             * branch lives separately above. Defaults here for defensive
             * clarity so grep for is_init finds intent at every site. */
            m->is_init              = false;
            m->init_name            = NULL;
            m->is_patch_member      = false;  /* Phase 94 LIB-02: in-block func on regular object */
            m->is_static            = member_is_static;

            iron_apply_doc_run(p, (Iron_Node *)m, member_doc);
            if (extra_decls_out) {
                arrput(*extra_decls_out, (Iron_Node *)m);
            }
            iron_skip_newlines(p);
            continue;
        }

        /* `private` is not a member modifier: members are private by
         * default. It used to fall into the field path and report "must
         * specify val or var". Report it and parse the member without it. */
        if (iron_check(p, IRON_TOK_PRIVATE)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "`private` is not a member modifier",
                           "members are private by default; use `pub` to export one");
            iron_advance(p);
            continue;
        }


        bool is_var = false;
        Iron_Token *field_start = iron_current(p);
        if (iron_check(p, IRON_TOK_VAR)) {
            iron_advance(p);
            is_var = true;
        } else if (iron_check(p, IRON_TOK_VAL)) {
            iron_advance(p);
        } else {
            /* Phase 17 VAL-02: field declaration without 'val' or 'var' modifier.
             * Spec §5.2 requires every field to specify val or var explicitly;
             * shares IRON_ERR_MISSING_VAL_VAR with VAL-01 (the local-binding
             * lookahead at iron_parse_stmt_impl) so Phase 34 LSP-06 quickfix can
             * route both sites through one code. Spec-locked message
             * "must specify val or var" matches the v4-fail corpus
             * missing_val_var_field.expected substring. */
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_MISSING_VAL_VAR,
                           iron_token_span(p, iron_current(p)),
                           "must specify val or var",
                           "insert 'val' for an immutable binding "
                           "(or 'var' to allow reassignment)");
            iron_parser_sync_member(p);
            continue;
        }

        if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected field name", NULL);
            iron_parser_sync_member(p);
            continue;
        }
        Iron_Token *fname = iron_advance(p);
        Iron_Node  *ftype = NULL;
        bool field_threadsafe = false;
        if (iron_match(p, IRON_TOK_COLON)) {
            field_threadsafe = iron_check(p, IRON_TOK_THREADSAFE);
            if (field_threadsafe && (p->pos + 1 >= p->token_count || p->tokens[p->pos + 1].kind != IRON_TOK_FUNC))
                iron_advance(p);
            ftype = iron_parse_type_annotation(p);
        } else if ((iron_check(p, IRON_TOK_IDENTIFIER) || iron_check(p, IRON_TOK_LBRACKET)) &&
                   iron_current(p)->line == fname->line) {
            /* `val x Int`: the colon is missing. It was reported as a second
             * field without val or var, pointing at the type. */
            char cmsg[200], chelp[200];
            snprintf(cmsg, sizeof(cmsg), "expected ':' between field '%s' and its type",
                     fname->value ? fname->value : "?");
            snprintf(chelp, sizeof(chelp), "write '%s %s: %s'", is_var ? "var" : "val",
                     fname->value ? fname->value : "x",
                     iron_current(p)->value ? iron_current(p)->value : "Type");
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_EXPECTED_COLON,
                           iron_token_span(p, iron_current(p)),
                           iron_arena_strdup(p->arena, cmsg, strlen(cmsg)),
                           iron_arena_strdup(p->arena, chelp, strlen(chelp)));
            ftype = iron_parse_type_annotation(p);
        }

        /* Phase 88 BREAK-03: reject inline field defaults 'var x: T = expr' when
         * strict-v3 gate is ON. Consume and discard the initializer for recovery. */
        if (p->v3_strict_mode && iron_check(p, IRON_TOK_ASSIGN)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_V3_INLINE_DEFAULT,
                           iron_token_span(p, iron_current(p)),
                           "inline field defaults 'var x: T = expr' are not supported; "
                           "assign fields in an init instead",
                           "remove '= expr' and assign the field in init: init() { self.x = expr }");
            iron_advance(p);  /* consume '=' */
            (void)iron_parse_expr(p);  /* discard initializer expression for recovery */
        }

        Iron_Field *field = ARENA_ALLOC(p->arena, Iron_Field);
        if (!field) { /* HARD-09 REPLACE (iron_parse_object_decl Field) */ p->in_error_recovery = true; return iron_make_error(p); }
        field->kind       = IRON_NODE_FIELD;
        field->span       = iron_span_merge(iron_token_span(p, field_start),
                                             ftype ? ftype->span
                                                   : iron_token_span(p, fname));
        field->name       = iron_arena_strdup(p->arena, fname->value,
                                               strlen(fname->value));
        if (!field->name) { /* HARD-09 REPLACE (iron_parse_object_decl Field name) */ field->name = "?"; }
        field->is_threadsafe = field_threadsafe;
        field->type_ann   = ftype;
        field->is_var     = is_var;
        /* Phase 83 ACCESS-02: is_pub carries the optional `pub` modifier
         * consumed earlier in this iteration. Plan 83-02 reads it to drive
         * accessor synthesis. */
        field->is_pub     = member_is_pub;
        /* The comment run above the member, collected before its `pub`
         * (collecting it here, after `pub`, lost the docs of pub fields). */
        iron_apply_doc_run(p, (Iron_Node *)field, member_doc);
        arrput(fields, (Iron_Node *)field);
        field_count++;
        if (is_var) var_field_count++;
        iron_skip_newlines(p);
    }
    fields = AST_ARR(fields);

    /* Phase 83-02 ACCESS-03/04/06: synthesize accessor methods for every
     * `pub val` and `pub var` field, then scan for user-declared methods that
     * collide with a synthesized name.
     *
     * Accessors are standard receiver-form Iron_MethodDecl nodes pushed into
     * *extra_decls_out — identical in shape to Phase 82 in-block methods —
     * so they ride the existing resolver / typecheck / HIR / LIR / emit
     * pipeline unchanged. Phase 84 MUTTIER reads is_synth_accessor to
     * retrofit `readonly` on getters.
     *
     * Getter  (pub val or pub var): `return self.<field>`  (1 param: self; return_type = field type)
     * Setter  (pub var only):       `self.<field> = _v`    (2 params: self + _v; return_type NULL)
     *
     * Collision scan runs AFTER synthesis so user methods flushed earlier in
     * this iteration are still reachable via *extra_decls_out. We compare
     * type_name + method_name and only emit on user-declared (non-synth)
     * methods whose type_name matches the enclosing object. */
    if (extra_decls_out) {
        /* Record the extra_decls_out range covered by this object so the
         * collision scan below does not pick up methods from earlier objects
         * in the program. The synthesis loop appends to the array; the scan
         * walks the full range and filters by type_name == enclosing. */
        const char *enclosing = name_tok->value;
        size_t enclosing_len  = strlen(enclosing);

        for (int fi = 0; fi < field_count; fi++) {
            Iron_Field *field = (Iron_Field *)fields[fi];
            if (!field->is_pub) continue;
            /* A library stub declares the accessors of an object that is
             * not generic, with the stamps the library's build gave them:
             * they are defined in the library's archive. Those of a
             * generic object are made here for each instance, as its
             * methods are (#1615). */
            if (generic_count == 0 && !p->generic_instance &&
                iron_origin_is_library_stub(field->span.filename))
                continue;

            Iron_Span field_span = field->span;

            /* ── Getter ─────────────────────────────────────────────────── */
            Iron_Param *g_self = ARENA_ALLOC(p->arena, Iron_Param);
            if (!g_self) iron_oom_abort("parser.c:iron_parse_object_decl synth getter self");
            g_self->kind            = IRON_NODE_PARAM;
            g_self->span            = field_span;
            g_self->is_var          = false;
            /* Getter: read-only receiver. Phase 84 will read this bit via
             * is_synth_accessor + is_mut_receiver to confirm readonly. */
            g_self->is_mut_receiver = false;
            g_self->name            = iron_arena_strdup(p->arena, "self", 4);
            if (!g_self->name) iron_oom_abort("parser.c:iron_parse_object_decl synth getter self name");

            Iron_TypeAnnotation *g_self_ty = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
            if (!g_self_ty) iron_oom_abort("parser.c:iron_parse_object_decl synth getter self type");
            memset(g_self_ty, 0, sizeof(*g_self_ty));
            g_self_ty->kind = IRON_NODE_TYPE_ANNOTATION;
            g_self_ty->span = field_span;
            g_self_ty->name = iron_arena_strdup(p->arena, enclosing, enclosing_len);
            if (!g_self_ty->name) iron_oom_abort("parser.c:iron_parse_object_decl synth getter self type name");
            g_self->type_ann = (Iron_Node *)g_self_ty;

            /* Getter body: `return self.<field>` */
            Iron_Ident *g_self_ref = ARENA_ALLOC(p->arena, Iron_Ident);
            if (!g_self_ref) iron_oom_abort("parser.c:iron_parse_object_decl synth getter self ref");
            g_self_ref->kind             = IRON_NODE_IDENT;
            g_self_ref->span             = field_span;
            g_self_ref->resolved_type    = NULL;
            g_self_ref->name             = iron_arena_strdup(p->arena, "self", 4);
            if (!g_self_ref->name) iron_oom_abort("parser.c:iron_parse_object_decl synth getter self ref name");
            g_self_ref->resolved_sym     = NULL;
            g_self_ref->constraint_name  = NULL;

            Iron_FieldAccess *g_fa = ARENA_ALLOC(p->arena, Iron_FieldAccess);
            if (!g_fa) iron_oom_abort("parser.c:iron_parse_object_decl synth getter field access");
            g_fa->kind          = IRON_NODE_FIELD_ACCESS;
            g_fa->span          = field_span;
            g_fa->resolved_type = NULL;
            g_fa->object        = (Iron_Node *)g_self_ref;
            g_fa->field         = field->name;
            /* Synth getter body: direct field load, is_pub_access stays
             * false so HIR does NOT recurse through this same getter. */
            g_fa->is_pub_access = false;

            Iron_ReturnStmt *g_ret = ARENA_ALLOC(p->arena, Iron_ReturnStmt);
            if (!g_ret) iron_oom_abort("parser.c:iron_parse_object_decl synth getter return");
            g_ret->kind  = IRON_NODE_RETURN;
            g_ret->span  = field_span;
            g_ret->value = (Iron_Node *)g_fa;

            Iron_Block *g_body = ARENA_ALLOC(p->arena, Iron_Block);
            if (!g_body) iron_oom_abort("parser.c:iron_parse_object_decl synth getter body");
            g_body->kind       = IRON_NODE_BLOCK;
            g_body->span       = field_span;
            g_body->stmts      = NULL;
            g_body->stmt_count = 0;
            IRON_ARENA_ARR_PUSH(p->arena, g_body->stmts, 0, (Iron_Node *)g_ret);
            g_body->stmt_count = 1;

            /* Getter params array: [self] */
            Iron_Node **g_params = (Iron_Node **)iron_arena_arr_new(
                p->arena, 1, sizeof(Iron_Node *));
            if (!g_params) iron_oom_abort("parser.c:iron_parse_object_decl synth getter params");
            g_params[0] = (Iron_Node *)g_self;

            Iron_MethodDecl *g_m = ARENA_ALLOC(p->arena, Iron_MethodDecl);
            if (!g_m) iron_oom_abort("parser.c:iron_parse_object_decl synth getter MethodDecl");
            g_m->kind                 = IRON_NODE_METHOD_DECL;
            g_m->span                 = field_span;
            g_m->type_name            = iron_arena_strdup(p->arena, enclosing, enclosing_len);
            if (!g_m->type_name) iron_oom_abort("parser.c:iron_parse_object_decl synth getter type_name");
            g_m->method_name          = field->name;  /* arena-owned, safe to share */
            g_m->params               = g_params;
            g_m->param_count          = 1;
            /* Sharing field->type_ann is safe: types are read-only post-parse
             * so the AST printer and downstream passes treat this as a fresh
             * read of the same annotation. Matches Phase 82's shared-type
             * pattern for in-block method receivers. */
            g_m->return_type          = field->type_ann;
            g_m->body                 = (Iron_Node *)g_body;
            g_m->is_private           = false;
            /* Phase 93 VIS-01: synth accessor visibility tracks the field's
             * pub bit. Synth accessors only exist for pub fields, so this is
             * effectively always true at this site, but spell it out for
             * audit clarity and to allow Plan 93-03 cross-module reads. */
            g_m->is_pub               = field->is_pub;
            g_m->generic_params       = NULL;
            g_m->generic_param_count  = 0;
            g_m->resolved_return_type = NULL;
            g_m->owner_sym            = NULL;
            g_m->is_array_extension   = false;
            g_m->elem_type_name       = NULL;
            g_m->is_fusible           = false;
            g_m->is_receiver_form     = true;
            g_m->is_synth_accessor    = true;  /* Phase 83-02 marker */
            /* Phase 84 MUTTIER retrofit: a synthesized getter is a read-only
             * field load. Mark both tiers true so readonly AND pure methods
             * can call `obj.field` through this getter without tripping
             * E0239 (readonly calls mutating) or E0242 (pure calls non-pure)
             * in Plan 84-02. */
            g_m->is_readonly          = true;
            g_m->is_pure              = true;
            /* Phase 85 INIT: synth getter is never init - it's an accessor
             * over a pre-existing field, not a constructor. */
            g_m->is_init              = false;
            g_m->init_name            = NULL;
            g_m->is_patch_member      = false;  /* Phase 94 LIB-02 */
            arrput(*extra_decls_out, (Iron_Node *)g_m);

            if (!field->is_var) continue;

            /* ── Setter (pub var only) ──────────────────────────────────── */
            Iron_Param *s_self = ARENA_ALLOC(p->arena, Iron_Param);
            if (!s_self) iron_oom_abort("parser.c:iron_parse_object_decl synth setter self");
            s_self->kind            = IRON_NODE_PARAM;
            s_self->span            = field_span;
            s_self->is_var          = false;
            s_self->is_mut_receiver = true;   /* setter mutates self.field */
            s_self->name            = iron_arena_strdup(p->arena, "self", 4);
            if (!s_self->name) iron_oom_abort("parser.c:iron_parse_object_decl synth setter self name");

            Iron_TypeAnnotation *s_self_ty = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
            if (!s_self_ty) iron_oom_abort("parser.c:iron_parse_object_decl synth setter self type");
            memset(s_self_ty, 0, sizeof(*s_self_ty));
            s_self_ty->kind = IRON_NODE_TYPE_ANNOTATION;
            s_self_ty->span = field_span;
            s_self_ty->name = iron_arena_strdup(p->arena, enclosing, enclosing_len);
            if (!s_self_ty->name) iron_oom_abort("parser.c:iron_parse_object_decl synth setter self type name");
            s_self->type_ann = (Iron_Node *)s_self_ty;

            Iron_Param *s_v = ARENA_ALLOC(p->arena, Iron_Param);
            if (!s_v) iron_oom_abort("parser.c:iron_parse_object_decl synth setter v");
            s_v->kind            = IRON_NODE_PARAM;
            s_v->span            = field_span;
            s_v->is_var          = false;
            s_v->is_mut_receiver = false;
            s_v->name            = iron_arena_strdup(p->arena, "_v", 2);
            if (!s_v->name) iron_oom_abort("parser.c:iron_parse_object_decl synth setter v name");
            /* Reuse the field's type_ann for `_v` — read-only shared. */
            s_v->type_ann = field->type_ann;

            /* Setter body: `self.<field> = _v` */
            Iron_Ident *s_self_ref = ARENA_ALLOC(p->arena, Iron_Ident);
            if (!s_self_ref) iron_oom_abort("parser.c:iron_parse_object_decl synth setter self ref");
            s_self_ref->kind            = IRON_NODE_IDENT;
            s_self_ref->span            = field_span;
            s_self_ref->resolved_type   = NULL;
            s_self_ref->name            = iron_arena_strdup(p->arena, "self", 4);
            if (!s_self_ref->name) iron_oom_abort("parser.c:iron_parse_object_decl synth setter self ref name");
            s_self_ref->resolved_sym    = NULL;
            s_self_ref->constraint_name = NULL;

            Iron_FieldAccess *s_fa = ARENA_ALLOC(p->arena, Iron_FieldAccess);
            if (!s_fa) iron_oom_abort("parser.c:iron_parse_object_decl synth setter field access");
            s_fa->kind          = IRON_NODE_FIELD_ACCESS;
            s_fa->span          = field_span;
            s_fa->resolved_type = NULL;
            s_fa->object        = (Iron_Node *)s_self_ref;
            s_fa->field         = field->name;
            /* Synth setter body: direct field store target; the typechecker
             * path inside a synth accessor suppresses the rewrite so this
             * stays false and HIR emits a plain store, not a re-dispatch. */
            s_fa->is_pub_access = false;

            Iron_Ident *s_v_ref = ARENA_ALLOC(p->arena, Iron_Ident);
            if (!s_v_ref) iron_oom_abort("parser.c:iron_parse_object_decl synth setter v ref");
            s_v_ref->kind            = IRON_NODE_IDENT;
            s_v_ref->span            = field_span;
            s_v_ref->resolved_type   = NULL;
            s_v_ref->name            = iron_arena_strdup(p->arena, "_v", 2);
            if (!s_v_ref->name) iron_oom_abort("parser.c:iron_parse_object_decl synth setter v ref name");
            s_v_ref->resolved_sym    = NULL;
            s_v_ref->constraint_name = NULL;

            Iron_AssignStmt *s_as = ARENA_ALLOC(p->arena, Iron_AssignStmt);
            if (!s_as) iron_oom_abort("parser.c:iron_parse_object_decl synth setter assign");
            s_as->kind          = IRON_NODE_ASSIGN;
            s_as->span          = field_span;
            s_as->target        = (Iron_Node *)s_fa;
            s_as->value         = (Iron_Node *)s_v_ref;
            s_as->op            = IRON_TOK_ASSIGN;

            Iron_Block *s_body = ARENA_ALLOC(p->arena, Iron_Block);
            if (!s_body) iron_oom_abort("parser.c:iron_parse_object_decl synth setter body");
            s_body->kind       = IRON_NODE_BLOCK;
            s_body->span       = field_span;
            s_body->stmts      = NULL;
            s_body->stmt_count = 0;
            IRON_ARENA_ARR_PUSH(p->arena, s_body->stmts, 0, (Iron_Node *)s_as);
            s_body->stmt_count = 1;

            Iron_Node **s_params = (Iron_Node **)iron_arena_arr_new(
                p->arena, 2, sizeof(Iron_Node *));
            if (!s_params) iron_oom_abort("parser.c:iron_parse_object_decl synth setter params array");
            s_params[0] = (Iron_Node *)s_self;
            s_params[1] = (Iron_Node *)s_v;

            /* method_name = "set_<field>" */
            size_t fname_len = strlen(field->name);
            char  *setter_name = (char *)iron_arena_alloc(
                p->arena, fname_len + 5 /* "set_" + NUL */,
                _Alignof(char));
            if (!setter_name) iron_oom_abort("parser.c:iron_parse_object_decl synth setter name");
            snprintf(setter_name, fname_len + 5, "set_%s", field->name);

            Iron_MethodDecl *s_m = ARENA_ALLOC(p->arena, Iron_MethodDecl);
            if (!s_m) iron_oom_abort("parser.c:iron_parse_object_decl synth setter MethodDecl");
            s_m->kind                 = IRON_NODE_METHOD_DECL;
            s_m->span                 = field_span;
            s_m->type_name            = iron_arena_strdup(p->arena, enclosing, enclosing_len);
            if (!s_m->type_name) iron_oom_abort("parser.c:iron_parse_object_decl synth setter type_name");
            s_m->method_name          = setter_name;
            s_m->params               = s_params;
            s_m->param_count          = 2;
            s_m->return_type          = NULL;  /* setter returns void */
            s_m->body                 = (Iron_Node *)s_body;
            s_m->is_private           = false;
            /* Phase 93 VIS-01: synth setter mirrors the field's pub bit;
             * setters only exist for pub var fields. */
            s_m->is_pub               = field->is_pub;
            s_m->generic_params       = NULL;
            s_m->generic_param_count  = 0;
            s_m->resolved_return_type = NULL;
            s_m->owner_sym            = NULL;
            s_m->is_array_extension   = false;
            s_m->elem_type_name       = NULL;
            s_m->is_fusible           = false;
            s_m->is_receiver_form     = true;
            s_m->is_synth_accessor    = true;
            /* Phase 84 MUTTIER: synth setter writes self.field — default
             * mutating. Spell the false-false explicitly for audit; arena
             * zero-init already gives this, but future readers should see
             * the intent on the line, not inferred. */
            s_m->is_readonly          = false;
            s_m->is_pure              = false;
            /* Phase 85 INIT: synth setter is never init - it writes a single
             * field rather than constructing the object. */
            s_m->is_init              = false;
            s_m->init_name            = NULL;
            s_m->is_patch_member      = false;  /* Phase 94 LIB-02 */
            arrput(*extra_decls_out, (Iron_Node *)s_m);
        }

        /* ── Collision scan (ACCESS-06) ─────────────────────────────────────
         * Walk the *extra_decls_out array. For every user-declared
         * (is_synth_accessor == false) Iron_MethodDecl whose type_name
         * matches the enclosing object, check whether its method_name
         * collides with any synthesized accessor's method_name in the same
         * object. On collision, emit IRON_ERR_ACCESSOR_NAME_RESERVED (237)
         * with the locked message text.
         *
         * Both the synthesized node and the user node remain in the AST;
         * the diagnostic blocks compilation downstream. A duplicate-method
         * detection in the resolver is subsumed by this cleaner message. */
        int extra_count = (int)arrlen(*extra_decls_out);
        for (int ui = 0; ui < extra_count; ui++) {
            Iron_Node *un = (*extra_decls_out)[ui];
            if (!un || un->kind != IRON_NODE_METHOD_DECL) continue;
            Iron_MethodDecl *um = (Iron_MethodDecl *)un;
            if (um->is_synth_accessor) continue;
            if (!um->type_name || strcmp(um->type_name, enclosing) != 0) continue;

            for (int si = 0; si < extra_count; si++) {
                if (si == ui) continue;
                Iron_Node *sn = (*extra_decls_out)[si];
                if (!sn || sn->kind != IRON_NODE_METHOD_DECL) continue;
                Iron_MethodDecl *sm = (Iron_MethodDecl *)sn;
                if (!sm->is_synth_accessor) continue;
                if (!sm->type_name || strcmp(sm->type_name, enclosing) != 0) continue;
                if (!sm->method_name || !um->method_name) continue;
                if (strcmp(sm->method_name, um->method_name) != 0) continue;

                char msg[256];
                snprintf(msg, sizeof(msg),
                         "name '%s' reserved by synthesized accessor from pub field",
                         um->method_name);
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_ACCESSOR_NAME_RESERVED,
                               um->span, msg, NULL);
                break;  /* one diagnostic per colliding user method */
            }
        }

        /* Phase 85 INIT-07: duplicate-init detection scan.
         *
         * After the accessor collision scan (which already walked
         * extra_decls_out), we run a second O(N^2) pass restricted to
         * is_init=true MethodDecls whose type_name matches the enclosing
         * object. Two classes of duplicate:
         *   (1) two anonymous inits (init_name NULL on both) -> E0201 with
         *       "duplicate anonymous init; only one allowed per object"
         *   (2) two named inits with the same init_name -> E0201 with
         *       "duplicate named init '<name>'"
         *
         * A diagnostic fires on the LATER of each duplicate pair (ui > si)
         * so the first-declared init is the "canonical" one referenced by
         * any Plan 85-02 downstream analysis that walks the array. */
        int init_scan_count = (int)arrlen(*extra_decls_out);
        for (int ui = 0; ui < init_scan_count; ui++) {
            Iron_Node *un = (*extra_decls_out)[ui];
            if (!un || un->kind != IRON_NODE_METHOD_DECL) continue;
            Iron_MethodDecl *um = (Iron_MethodDecl *)un;
            if (!um->is_init) continue;
            if (!um->type_name || strcmp(um->type_name, enclosing) != 0) continue;

            for (int si = 0; si < ui; si++) {
                Iron_Node *sn = (*extra_decls_out)[si];
                if (!sn || sn->kind != IRON_NODE_METHOD_DECL) continue;
                Iron_MethodDecl *sm = (Iron_MethodDecl *)sn;
                if (!sm->is_init) continue;
                if (!sm->type_name || strcmp(sm->type_name, enclosing) != 0) continue;

                /* Both anonymous (init_name NULL on both)? */
                if (sm->init_name == NULL && um->init_name == NULL) {
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_DUPLICATE_DECL,
                                   um->span,
                                   "duplicate anonymous init; only one "
                                   "allowed per object", NULL);
                    break;
                }
                /* Both named with same init_name? */
                if (sm->init_name && um->init_name &&
                    strcmp(sm->init_name, um->init_name) == 0) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "duplicate named init '%s'",
                             um->init_name);
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_DUPLICATE_DECL,
                                   um->span, msg, NULL);
                    break;
                }
            }
        }

        /* Phase 85 INIT-13: field-less auto-synth.
         *
         * An object with zero fields AND zero user-declared inits receives
         * a synthesized empty `init() {}` so every object has exactly one
         * callable init even before Phase 88 flips the mandatory-init gate.
         * This preserves pure-superset during Phase 85-87: v2.2 field-less
         * objects still "just work" via the positional-constructor path;
         * adding the synth here makes is_init visible on the AST so later
         * phases can rely on it.
         *
         * The synth shape mirrors user-declared anonymous init:
         *   is_init = true, init_name = NULL, method_name = "init",
         *   param_count = 1 (synth self), body = empty Iron_Block,
         *   is_receiver_form = true, is_mut_receiver on self. */
        if (field_count == 0) {
            bool has_user_init = false;
            for (int i = 0; i < (int)arrlen(*extra_decls_out); i++) {
                Iron_Node *d = (*extra_decls_out)[i];
                if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
                Iron_MethodDecl *mm = (Iron_MethodDecl *)d;
                if (mm->is_init && mm->type_name &&
                    strcmp(mm->type_name, enclosing) == 0) {
                    has_user_init = true;
                    break;
                }
            }
            if (!has_user_init) {
                Iron_Span ospan = iron_token_span(p, name_tok);

                Iron_Block *empty_body = ARENA_ALLOC(p->arena, Iron_Block);
                if (!empty_body) iron_oom_abort("parser.c:iron_parse_object_decl fieldless init body");
                empty_body->kind       = IRON_NODE_BLOCK;
                empty_body->span       = ospan;
                empty_body->stmts      = NULL;
                empty_body->stmt_count = 0;

                Iron_Param *ss = ARENA_ALLOC(p->arena, Iron_Param);
                if (!ss) iron_oom_abort("parser.c:iron_parse_object_decl fieldless self");
                ss->kind            = IRON_NODE_PARAM;
                ss->span            = ospan;
                ss->is_var          = false;
                ss->is_mut_receiver = true;
                ss->name            = iron_arena_strdup(p->arena, "self", 4);
                if (!ss->name) iron_oom_abort("parser.c:iron_parse_object_decl fieldless self name");

                Iron_TypeAnnotation *sty = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
                if (!sty) iron_oom_abort("parser.c:iron_parse_object_decl fieldless self ty");
                memset(sty, 0, sizeof(*sty));
                sty->kind = IRON_NODE_TYPE_ANNOTATION;
                sty->span = ospan;
                sty->name = iron_arena_strdup(p->arena, enclosing, enclosing_len);
                if (!sty->name) iron_oom_abort("parser.c:iron_parse_object_decl fieldless self ty name");
                ss->type_ann = (Iron_Node *)sty;

                Iron_Node **sparams = (Iron_Node **)iron_arena_arr_new(
                    p->arena, 1, sizeof(Iron_Node *));
                if (!sparams) iron_oom_abort("parser.c:iron_parse_object_decl fieldless params");
                sparams[0] = (Iron_Node *)ss;

                Iron_MethodDecl *synth = ARENA_ALLOC(p->arena, Iron_MethodDecl);
                if (!synth) iron_oom_abort("parser.c:iron_parse_object_decl fieldless synth init");
                synth->kind                 = IRON_NODE_METHOD_DECL;
                synth->span                 = ospan;
                synth->type_name            = iron_arena_strdup(p->arena, enclosing, enclosing_len);
                if (!synth->type_name) iron_oom_abort("parser.c:iron_parse_object_decl fieldless synth type_name");
                synth->method_name          = iron_arena_strdup(p->arena, "init", 4);
                if (!synth->method_name) iron_oom_abort("parser.c:iron_parse_object_decl fieldless synth method_name");
                synth->params               = sparams;
                synth->param_count          = 1;
                synth->return_type          = NULL;
                synth->body                 = (Iron_Node *)empty_body;
                synth->is_private           = false;
                /* Phase 93 VIS-01: fieldless synth init defaults non-pub.
                 * CONTEXT decision: pub on the enclosing type does NOT
                 * propagate to members. Cross-module construction of a pub
                 * type works automatically because Type(args) resolves the
                 * type symbol (pub) then dispatches through the method
                 * table without re-checking visibility. */
                synth->is_pub               = false;
                synth->generic_params       = NULL;
                synth->generic_param_count  = 0;
                synth->resolved_return_type = NULL;
                synth->owner_sym            = NULL;
                synth->is_array_extension   = false;
                synth->elem_type_name       = NULL;
                synth->is_fusible           = false;
                synth->is_receiver_form     = true;
                synth->is_synth_accessor    = false;
                synth->is_readonly          = false;
                synth->is_pure              = false;
                synth->is_init              = true;
                synth->init_name            = NULL;  /* anonymous */
                synth->is_patch_member      = false;  /* Phase 94 LIB-02 */
                arrput(*extra_decls_out, (Iron_Node *)synth);
            }
        }

        /* Phase 88 INIT-02: when strict-v3 gate is ON, an object with mutable (var)
         * fields but no user-declared init is an error. val-only objects are treated as
         * C-layout types whose lifetime is managed by C (e.g. raylib structs); they do
         * not need an Iron init constructor because they are never constructed from Iron
         * code directly. Only var fields require assignment in an init body. */
        if (p->v3_strict_mode && var_field_count > 0) {
            bool has_user_init = false;
            for (int i = 0; i < (int)arrlen(*extra_decls_out); i++) {
                Iron_Node *d = (*extra_decls_out)[i];
                if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
                Iron_MethodDecl *mm = (Iron_MethodDecl *)d;
                if (mm->is_init && !mm->is_synth_accessor && mm->type_name &&
                    strcmp(mm->type_name, enclosing) == 0) {
                    has_user_init = true;
                    break;
                }
            }
            missing_init = !has_user_init;
            if (missing_init) {
                char msg[256];
                snprintf(msg, sizeof(msg), "object '%s' has %d mutable field(s) but no init; "
                         "an object with mutable fields needs an explicit init", enclosing, var_field_count);
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_V3_NO_INIT,
                               iron_token_span(p, name_tok), msg,
                               "write an init that initializes each field with a fresh or moved value");
            }
        }
    }

    Iron_Token *end = iron_current(p);
    iron_expect(p, IRON_TOK_RBRACE);

    Iron_ObjectDecl *n         = ARENA_ALLOC(p->arena, Iron_ObjectDecl);
    if (!n) { /* HARD-09 REPLACE (iron_parse_object_decl ObjectDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind                    = IRON_NODE_OBJECT_DECL;
    n->span                    = iron_span_merge(iron_token_span(p, start),
                                                  iron_token_span(p, end));
    n->name                    = iron_arena_strdup(p->arena, name_tok->value,
                                                    strlen(name_tok->value));
    if (!n->name) { /* HARD-09 REPLACE (iron_parse_object_decl ObjectDecl name) */ n->name = "?"; }
    if (missing_init) n->missing_init_at = iron_token_span(p, name_tok);
    n->fields                  = fields;
    n->field_count             = field_count;
    n->extends_name            = extends_name;
    n->implements_names        = impl_names;
    n->implements_count        = impl_count;
    n->implements_spans        = impl_spans;
    n->own_implements_count    = impl_count;
    n->generic_params          = generic_params;
    n->generic_param_count     = generic_count;
    /* Phase 86 PATCH-01: classic `object T {}` is never a patch. Defensive
     * explicit defaults so Plan 86-02 resolver walking decls for
     * is_patch=true has no uninitialized reads. ARENA_ALLOC zeroes the
     * struct, but spelling these out documents intent at the only classic
     * alloc site. */
    n->is_patch                = false;
    n->target_type_name        = NULL;
    /* Phase 93 VIS-01: top-level pub bit lands on the ObjectDecl. Plan 93-03
     * reads it onto Iron_Symbol.is_pub for the cross-module check. */
    n->is_pub                  = is_pub;
    n->is_nocopy               = is_nocopy;  /* Phase 24 DROP-08 (Plan 24-01) */
    (void)is_private;  /* stored but not used in AST yet */
    return (Iron_Node *)n;
}

/* ── Phase 86 PATCH-01/02/05: patch object T { ... } ─────────────────────── */
/*
 * `patch object T { methods+inits }` contributes methods (and optionally
 * inits) to an existing type T without modifying T's original decl. The
 * resulting AST node is an Iron_ObjectDecl with is_patch=true,
 * target_type_name=T, field_count=0 — Plan 86-02 walks program decls
 * keying on is_patch to wire the type-patch registry and extend dispatch.
 *
 * Body grammar mirrors the object-body method/init branches (Phase 82 in-
 * block func, Phase 83 pub, Phase 84 readonly/pure, Phase 85 init). The
 * difference: field declarations (val/var) inside a patch body emit E0253
 * IRON_ERR_PATCH_ADDS_FIELD and are consumed-and-dropped for recovery;
 * the resulting ObjectDecl always has field_count=0.
 *
 * Generic patch targets (`patch object List[T] { ... }`) are deferred to
 * v3.1+ per 86-CONTEXT.md Deferred Ideas and rejected with a locked
 * IRON_ERR_UNEXPECTED_TOKEN message.
 *
 * Body-consumption is an inline replay of the object-body loop rather
 * than a shared helper. The plan's <interfaces> block permits either
 * "extracted helper or inline replay"; replay keeps iron_parse_object_decl
 * 100% untouched (strongest regression guarantee for the 70+ existing
 * object/method parser tests) at the cost of ~duplicating the body-
 * consumption arm. Phase 87+ may refactor to a shared helper if another
 * consumer appears (`trait` extension would be the candidate).
 */
static Iron_Node *iron_parse_patch_decl(Iron_Parser *p, bool is_pub,
                                        Iron_Node ***extra_decls_out) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'patch' */

    /* Expect `object` next. Locked diagnostic on mismatch. */
    if (!iron_check(p, IRON_TOK_OBJECT)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected 'object' after 'patch'", NULL);
        p->in_error_recovery = true;
        iron_parser_sync_toplevel(p);
        return iron_make_error(p);
    }
    iron_advance(p);  /* consume 'object' */

    /* Patch target name. */
    if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected patch target name", NULL);
        p->in_error_recovery = true;
        iron_parser_sync_toplevel(p);
        return iron_make_error(p);
    }
    Iron_Token *name_tok = iron_advance(p);
    const char *target_name = iron_arena_strdup(p->arena, name_tok->value,
                                                 strlen(name_tok->value));
    if (!target_name) iron_oom_abort("parser.c:iron_parse_patch_decl target_name");

    /* Generic patch targets (`patch object List[T] { ... }`) are deferred
     * to v3.1+ per 86-CONTEXT.md. Emit locked rejection and consume the
     * [T] tokens so the body still parses cleanly. */
    if (iron_check(p, IRON_TOK_LBRACKET)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "generic patch targets are not supported", NULL);
        int generic_count = 0;
        (void)iron_parse_generic_params(p, &generic_count, p->arena);
    }

    /* Phase 87-02 PATCH-08: optional `impl I, J, K` clause, the same
     * conformance keyword object declarations use. Patches do NOT accept
     * `extends`. */
    const char **impl_names = NULL;
    int          impl_count = 0;
    Iron_Span   *impl_spans = NULL;
    if (iron_check_implements_word(p) || iron_check(p, IRON_TOK_IMPL)) {
        iron_advance(p);  /* consume 'impl' */
        iron_skip_newlines(p);
        while (iron_check(p, IRON_TOK_IDENTIFIER)) {
            Iron_Token *it = iron_advance(p);
            const char *iname = iron_arena_strdup(p->arena, it->value,
                                                   strlen(it->value));
            if (!iname) iron_oom_abort("parser.c:iron_parse_patch_decl impl iname");
            arrput(impl_names, iname);
            arrput(impl_spans, iron_token_span(p, it));
            impl_count++;
            iron_skip_newlines(p);
            if (!iron_match(p, IRON_TOK_COMMA)) break;
            iron_skip_newlines(p);
        }
    }
    impl_names = AST_ARR(impl_names);
    impl_spans = AST_ARR(impl_spans);

    /* Body. Patches do NOT accept `extends`. */
    if (!iron_expect(p, IRON_TOK_LBRACE)) return iron_make_error(p);
    iron_skip_newlines(p);

    while (!iron_check(p, IRON_TOK_RBRACE) && !iron_check(p, IRON_TOK_EOF)) {
        iron_skip_newlines(p);
        if (iron_check(p, IRON_TOK_RBRACE)) break;
        Iron_DocRun member_doc = iron_collect_doc_run(p, p->arena);  /* #322 */

        /* Optional pub modifier (Phase 83). */
        bool member_is_pub = false;
        if (iron_check(p, IRON_TOK_PUB)) {
            iron_advance(p);
            member_is_pub = true;
        }

        /* Optional readonly/pure modifier (Phase 84). */
        bool member_is_readonly = false;
        bool member_is_pure     = false;
        if (iron_check(p, IRON_TOK_READONLY)) {
            iron_advance(p);
            member_is_readonly = true;
            if (iron_check(p, IRON_TOK_PURE)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_TIER_MODIFIER_PLACEMENT,
                               iron_token_span(p, iron_current(p)),
                               "method cannot be both 'readonly' and 'pure' "
                               "- pick one tier", NULL);
                iron_advance(p);
            }
        } else if (iron_check(p, IRON_TOK_PURE)) {
            iron_advance(p);
            member_is_pure = true;
            if (iron_check(p, IRON_TOK_READONLY)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_TIER_MODIFIER_PLACEMENT,
                               iron_token_span(p, iron_current(p)),
                               "method cannot be both 'pure' and 'readonly' "
                               "- pick one tier", NULL);
                iron_advance(p);
            }
        }

        bool member_is_static =
            iron_parse_static_modifier(p, &member_is_readonly, &member_is_pure);

        /* Phase 16: `copy { ... }` and `drop { ... }` inside a patch body
         * mirror the object-body branches above. Semantics reserved for Phase 24. */
        if (iron_check(p, IRON_TOK_COPY) || iron_check(p, IRON_TOK_DROP)) {
            Iron_Token *kw_tok = iron_current(p);
            const char *kw_name = iron_check(p, IRON_TOK_COPY) ? "copy" : "drop";
            iron_advance(p);  /* consume 'copy' or 'drop' */

            Iron_Node *kw_body = iron_parse_block(p);

            Iron_Param *synth_self = ARENA_ALLOC(p->arena, Iron_Param);
            if (!synth_self) iron_oom_abort("parser.c:iron_parse_patch_decl copy/drop synth self");
            synth_self->kind            = IRON_NODE_PARAM;
            synth_self->span            = iron_token_span(p, kw_tok);
            synth_self->is_var          = false;
            synth_self->is_mut_receiver = true;
            synth_self->name            = iron_arena_strdup(p->arena, "self", 4);
            if (!synth_self->name) iron_oom_abort("parser.c:iron_parse_patch_decl copy/drop self name");

            Iron_TypeAnnotation *self_type = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
            if (!self_type) iron_oom_abort("parser.c:iron_parse_patch_decl copy/drop self type");
            memset(self_type, 0, sizeof(*self_type));
            self_type->kind = IRON_NODE_TYPE_ANNOTATION;
            self_type->span = iron_token_span(p, kw_tok);
            self_type->name = iron_arena_strdup(p->arena, target_name, strlen(target_name));
            if (!self_type->name) iron_oom_abort("parser.c:iron_parse_patch_decl copy/drop self type name");
            synth_self->type_ann = (Iron_Node *)self_type;

            Iron_Node **all_params = (Iron_Node **)iron_arena_arr_new(
                p->arena, 1, sizeof(Iron_Node *));
            if (!all_params) iron_oom_abort("parser.c:iron_parse_patch_decl copy/drop params array");
            all_params[0] = (Iron_Node *)synth_self;

            Iron_MethodDecl *m = ARENA_ALLOC(p->arena, Iron_MethodDecl);
            if (!m) iron_oom_abort("parser.c:iron_parse_patch_decl copy/drop MethodDecl");
            m->kind                 = IRON_NODE_METHOD_DECL;
            m->span                 = iron_span_merge(iron_token_span(p, kw_tok),
                                                       kw_body ? kw_body->span
                                                               : iron_token_span(p, kw_tok));
            m->type_name            = iron_arena_strdup(p->arena, target_name, strlen(target_name));
            if (!m->type_name) iron_oom_abort("parser.c:iron_parse_patch_decl copy/drop type_name");
            m->method_name          = iron_arena_strdup(p->arena, kw_name, strlen(kw_name));
            if (!m->method_name) iron_oom_abort("parser.c:iron_parse_patch_decl copy/drop method_name");
            m->params               = all_params;
            m->param_count          = 1;
            m->return_type          = NULL;
            m->body                 = kw_body;
            m->is_private           = false;
            m->is_pub               = member_is_pub;
            m->generic_params       = NULL;
            m->generic_param_count  = 0;
            m->resolved_return_type = NULL;
            m->owner_sym            = NULL;
            m->is_array_extension   = false;
            m->elem_type_name       = NULL;
            m->is_fusible           = false;
            m->is_receiver_form     = true;
            m->is_synth_accessor    = false;
            m->is_readonly          = false;
            m->is_pure              = false;
            m->is_init              = false;
            m->init_name            = NULL;
            m->is_patch_member      = true;
            /* Phase 24 DROP-01/06 (Plan 24-01): flag drop/copy blocks — patch-body mirror (Pitfall 1) */
            m->is_drop              = (strcmp(kw_name, "drop") == 0);
            m->is_copy              = (strcmp(kw_name, "copy") == 0);

            iron_apply_doc_run(p, (Iron_Node *)m, member_doc);
            if (extra_decls_out) {
                arrput(*extra_decls_out, (Iron_Node *)m);
            }
            iron_skip_newlines(p);
            continue;
        }

        /* Phase 85 INIT inside a patch body: same grammar as classic
         * object body. Phase 93 VIS-04 (Plan 93-02): `pub init` mirrors the
         * iron_parse_object_decl gate - accepted when the enclosing
         * `pub patch object T` is itself pub, rejected with the locked
         * substring otherwise. The patch's `is_pub` parameter (threaded
         * by Plan 93-01) is the truth source. `name_tok` here holds the
         * patch target name (e.g. `Foo` in `pub patch object Foo`). */
        if (iron_check(p, IRON_TOK_INIT)) {
            Iron_Token *istart = iron_current(p);
            if (member_is_pub && !is_pub) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "`pub init` is only valid inside a `pub object`; "
                         "the enclosing `object %s` is private - mark it "
                         "`pub` or remove `pub` from this init",
                         name_tok && name_tok->value ? name_tok->value
                                                     : "<unnamed>");
                const char *msg_copy = iron_arena_strdup(p->arena, msg,
                                                          strlen(msg));
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, istart),
                               msg_copy ? msg_copy
                                        : "`pub init` requires a `pub object` "
                                          "enclosing",
                               NULL);
            }
            if (member_is_readonly || member_is_pure) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_TIER_MODIFIER_PLACEMENT,
                               iron_token_span(p, istart),
                               "init cannot be 'readonly' or 'pure' - init "
                               "always writes self to initialize fields",
                               NULL);
                member_is_readonly = false;
                member_is_pure     = false;
            }
            iron_advance(p);  /* consume 'init' */

            const char *init_name   = NULL;
            const char *method_name = NULL;
            if (iron_check(p, IRON_TOK_IDENTIFIER)) {
                Iron_Token *nt = iron_advance(p);
                init_name = iron_arena_strdup(p->arena, nt->value,
                                               strlen(nt->value));
                if (!init_name) iron_oom_abort("parser.c:iron_parse_patch_decl init name");
                method_name = init_name;
            } else {
                method_name = iron_arena_strdup(p->arena, "init", 4);
                if (!method_name) iron_oom_abort("parser.c:iron_parse_patch_decl anon init name");
            }

            int explicit_count = 0;
            Iron_Node **explicit_params = iron_parse_param_list(p, &explicit_count);

            if (iron_check(p, IRON_TOK_ARROW)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "init cannot declare a return type - init "
                               "always returns Self", NULL);
                iron_advance(p);
                (void)iron_parse_type_annotation(p);
            }

            Iron_Node *ibody = iron_parse_block(p);

            Iron_Param *synth_self = ARENA_ALLOC(p->arena, Iron_Param);
            if (!synth_self) iron_oom_abort("parser.c:iron_parse_patch_decl init synth self");
            synth_self->kind            = IRON_NODE_PARAM;
            synth_self->span            = iron_token_span(p, istart);
            synth_self->is_var          = false;
            synth_self->is_mut_receiver = true;
            synth_self->name            = iron_arena_strdup(p->arena, "self", 4);
            if (!synth_self->name) iron_oom_abort("parser.c:iron_parse_patch_decl init self name");

            Iron_TypeAnnotation *self_type = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
            if (!self_type) iron_oom_abort("parser.c:iron_parse_patch_decl init self type");
            memset(self_type, 0, sizeof(*self_type));
            self_type->kind = IRON_NODE_TYPE_ANNOTATION;
            self_type->span = iron_token_span(p, istart);
            self_type->name = iron_arena_strdup(p->arena, target_name,
                                                 strlen(target_name));
            if (!self_type->name) iron_oom_abort("parser.c:iron_parse_patch_decl init self type name");
            synth_self->type_ann = (Iron_Node *)self_type;

            int total = explicit_count + 1;
            Iron_Node **all_params = (Iron_Node **)iron_arena_arr_new(
                p->arena, (size_t)total, sizeof(Iron_Node *));
            if (!all_params) iron_oom_abort("parser.c:iron_parse_patch_decl init params array");
            all_params[0] = (Iron_Node *)synth_self;
            for (int i = 0; i < explicit_count; i++) {
                all_params[i + 1] = explicit_params[i];
            }

            Iron_MethodDecl *m = ARENA_ALLOC(p->arena, Iron_MethodDecl);
            if (!m) iron_oom_abort("parser.c:iron_parse_patch_decl init MethodDecl");
            m->kind                 = IRON_NODE_METHOD_DECL;
            m->span                 = iron_span_merge(iron_token_span(p, istart),
                                                       ibody ? ibody->span
                                                             : iron_token_span(p, istart));
            m->type_name            = iron_arena_strdup(p->arena, target_name,
                                                         strlen(target_name));
            if (!m->type_name) iron_oom_abort("parser.c:iron_parse_patch_decl init type_name");
            m->method_name          = method_name;
            m->params               = all_params;
            m->param_count          = total;
            m->return_type          = NULL;
            m->body                 = ibody;
            m->is_private           = false;
            /* Phase 93 VIS-04 (Plan 93-02): mirror iron_parse_object_decl.
             * `pub init` inside a `pub patch object T { ... }` is accepted
             * and the bit lands here; `pub init` inside a non-pub patch is
             * rejected above and the recovery path still allocates the
             * MethodDecl with member_is_pub == true (the build already
             * failed - no downstream phase runs). */
            m->is_pub               = member_is_pub;
            m->generic_params       = NULL;
            m->generic_param_count  = 0;
            m->resolved_return_type = NULL;
            m->owner_sym            = NULL;
            m->is_array_extension   = false;
            m->elem_type_name       = NULL;
            m->is_fusible           = false;
            m->is_receiver_form     = true;
            m->is_synth_accessor    = false;
            m->is_readonly          = false;
            m->is_pure              = false;
            m->is_init              = true;
            m->init_name            = init_name;
            m->is_patch_member      = true;  /* Phase 94 LIB-02: stub generator suppresses */

            iron_apply_doc_run(p, (Iron_Node *)m, member_doc);
            if (extra_decls_out) {
                arrput(*extra_decls_out, (Iron_Node *)m);
            }
            iron_skip_newlines(p);
            continue;
        }

        /* Phase 82 in-block func inside patch body. */
        if (iron_check(p, IRON_TOK_FUNC)) {
            Iron_Token *fstart = iron_current(p);
            iron_advance(p);  /* consume 'func' */

            /* Phase 98 PATCH-01: accept either IDENTIFIER or INIT as the
             * method name slot. The latter is required for migrating
             * `func TYPE.init(...)` standalone-form declarations
             * (Window.init, Audio.init in raylib.iron) into patch-body
             * form. The migrated source reads `func init(...)` inside
             * `patch object TYPE { }` and the call site
             * `Type.init(args)` resolves through the regular method
             * dispatch path - NOT through the named-init `init NAME`
             * keyword, which would collide with the parser auto-synth
             * anonymous init at parser.c:3652.
             * Phase 16: also accept IRON_TOK_COPY + IRON_TOK_DROP (via helper). */
            if (!iron_check_method_name_decl(p)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "expected method name in patch body", NULL);
                iron_parser_sync_stmt(p);
                iron_skip_newlines(p);
                continue;
            }
            Iron_Token *mname_tok = iron_advance(p);

            /* Phase 33 STDLIB-05: optional per-method generic params after the
             * name (`func new[T](...)`), mirroring the standalone-form decl
             * site. Required so generic stdlib associated funcs (box.iron's
             * Box.new[T] / Box.null[T] / ...) migrate into a NON-generic
             * `patch object Box { ... }` body — the per-method `[T]` carries
             * the type parameter (generic patch TARGETS are v3.0-rejected). */
            Iron_Node **method_generic_params = NULL;
            int         method_generic_count  = 0;
            if (iron_check(p, IRON_TOK_LBRACKET)) {
                method_generic_params =
                    iron_parse_generic_params(p, &method_generic_count, p->arena);
            }

            int explicit_count = 0;
            Iron_Node **explicit_params = iron_parse_param_list(p, &explicit_count);

            Iron_Node *mret = NULL;
            if (iron_match(p, IRON_TOK_ARROW)) {
                mret = parse_result_type(p);
            }

            Iron_Node *mbody = iron_parse_block(p);

            Iron_Param *synth_self = ARENA_ALLOC(p->arena, Iron_Param);
            if (!synth_self) iron_oom_abort("parser.c:iron_parse_patch_decl method synth self");
            synth_self->kind            = IRON_NODE_PARAM;
            synth_self->span            = iron_token_span(p, fstart);
            synth_self->is_var          = false;
            /* Mirror Phase 82 in-block receiver mutability: default-mutating
             * unless readonly/pure, matching iron_parse_object_decl. */
            synth_self->is_mut_receiver = !(member_is_readonly || member_is_pure);
            synth_self->name            = iron_arena_strdup(p->arena, "self", 4);
            if (!synth_self->name) iron_oom_abort("parser.c:iron_parse_patch_decl method self name");

            Iron_TypeAnnotation *self_type = ARENA_ALLOC(p->arena, Iron_TypeAnnotation);
            if (!self_type) iron_oom_abort("parser.c:iron_parse_patch_decl method self type");
            memset(self_type, 0, sizeof(*self_type));
            self_type->kind = IRON_NODE_TYPE_ANNOTATION;
            self_type->span = iron_token_span(p, fstart);
            self_type->name = iron_arena_strdup(p->arena, target_name,
                                                 strlen(target_name));
            if (!self_type->name) iron_oom_abort("parser.c:iron_parse_patch_decl method self type name");
            synth_self->type_ann = (Iron_Node *)self_type;

            int total = explicit_count + 1;
            Iron_Node **all_params = (Iron_Node **)iron_arena_arr_new(
                p->arena, (size_t)total, sizeof(Iron_Node *));
            if (!all_params) iron_oom_abort("parser.c:iron_parse_patch_decl method params array");
            all_params[0] = (Iron_Node *)synth_self;
            for (int i = 0; i < explicit_count; i++) {
                all_params[i + 1] = explicit_params[i];
            }
            if (member_is_static) {
                all_params = explicit_params;
                total      = explicit_count;
            }

            Iron_MethodDecl *m = ARENA_ALLOC(p->arena, Iron_MethodDecl);
            if (!m) iron_oom_abort("parser.c:iron_parse_patch_decl method MethodDecl");
            m->kind                 = IRON_NODE_METHOD_DECL;
            m->span                 = iron_span_merge(iron_token_span(p, fstart),
                                                       mbody ? mbody->span
                                                             : iron_token_span(p, fstart));
            m->type_name            = iron_arena_strdup(p->arena, target_name,
                                                         strlen(target_name));
            if (!m->type_name) iron_oom_abort("parser.c:iron_parse_patch_decl method type_name");
            m->method_name          = iron_arena_strdup(p->arena, mname_tok->value,
                                                         strlen(mname_tok->value));
            if (!m->method_name) iron_oom_abort("parser.c:iron_parse_patch_decl method method_name");
            m->params               = all_params;
            m->param_count          = total;
            m->return_type          = mret;
            m->body                 = mbody;
            m->is_private           = false;
            m->generic_params       = method_generic_params;
            m->generic_param_count  = method_generic_count;
            m->resolved_return_type = NULL;
            m->owner_sym            = NULL;
            m->is_array_extension   = false;
            m->elem_type_name       = NULL;
            m->is_fusible           = false;
            m->is_receiver_form     = true;
            /* Phase 93 VIS-01: in-patch methods do NOT carry per-method
             * pub (CONTEXT: patched-type pub bit is what governs cross-
             * module reachability). Store member_is_pub for round-trip
             * fidelity even though the resolver will not read it. */
            m->is_pub               = member_is_pub;
            m->is_synth_accessor    = false;
            m->is_readonly          = member_is_readonly;
            m->is_pure              = member_is_pure;
            m->is_init              = false;
            m->init_name            = NULL;
            m->is_patch_member      = true;  /* Phase 94 LIB-02: stub generator suppresses */
            m->is_static            = member_is_static;

            iron_apply_doc_run(p, (Iron_Node *)m, member_doc);
            if (extra_decls_out) {
                arrput(*extra_decls_out, (Iron_Node *)m);
            }
            iron_skip_newlines(p);
            continue;
        }

        /* PATCH-05: var/val at patch body position. Emit E0253, consume
         * the declaration, drop it. field_count stays 0. */
        if (iron_check(p, IRON_TOK_VAR) || iron_check(p, IRON_TOK_VAL)) {
            Iron_Token *ftok = iron_current(p);
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_PATCH_ADDS_FIELD,
                           iron_token_span(p, ftok),
                           "patches may only add methods and inits; "
                           "fields must be declared on the original object",
                           NULL);
            iron_advance(p);  /* consume var/val */
            /* Consume the rest of the field declaration: name [: type]
             * [= expr]. Stop at newline/RBRACE/EOF. */
            iron_parser_sync_stmt(p);
            iron_skip_newlines(p);
            continue;
        }

        /* Unknown token at patch body position. */
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected method or init declaration in patch body",
                       NULL);
        /* sync_member always moves forward; sync_stmt stops on a statement
         * keyword such as `if` without consuming it, and the loop then
         * reported this error forever. */
        iron_parser_sync_member(p);
        iron_skip_newlines(p);
    }

    Iron_Token *end = iron_current(p);
    iron_expect(p, IRON_TOK_RBRACE);

    Iron_ObjectDecl *n     = ARENA_ALLOC(p->arena, Iron_ObjectDecl);
    if (!n) iron_oom_abort("parser.c:iron_parse_patch_decl ObjectDecl");
    n->kind                = IRON_NODE_OBJECT_DECL;
    n->span                = iron_span_merge(iron_token_span(p, start),
                                              iron_token_span(p, end));
    n->name                = target_name;
    n->fields              = NULL;
    n->field_count         = 0;
    n->extends_name        = NULL;
    /* Phase 87-02 PATCH-08: populate implements clause if present. */
    n->implements_names    = impl_names;
    n->implements_count    = impl_count;
    n->implements_spans    = impl_spans;
    n->own_implements_count = impl_count;
    n->generic_params      = NULL;
    n->generic_param_count = 0;
    /* PATCH-01/02: the is_patch bit is the resolver's dispatch key; both
     * target_type_name and name point to the same arena-strdup so Plan
     * 86-02 can key the registry via either field. */
    n->is_patch            = true;
    n->target_type_name    = target_name;
    /* Phase 93 VIS-01: `pub patch object T {...}` makes the patch's added
     * methods cross-module-reachable when T itself is reachable. Plan 93-03
     * reads this bit for the patch-method visibility check. */
    n->is_pub              = is_pub;
    return (Iron_Node *)n;
}

static void iron_set_token_hash(Iron_Parser *p, Iron_Node *d, int first, int end);

static Iron_Node *iron_parse_interface_decl(Iron_Parser *p, bool is_private, bool is_pub) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'interface' */

    if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected interface name", NULL);
        return iron_make_error(p);
    }
    Iron_Token *name_tok = iron_advance(p);

    if (!iron_expect(p, IRON_TOK_LBRACE)) return iron_make_error(p);
    iron_skip_newlines(p);

    Iron_Node **method_sigs = NULL;
    int method_count        = 0;

    while (!iron_check(p, IRON_TOK_RBRACE) && !iron_check(p, IRON_TOK_EOF)) {
        iron_skip_newlines(p);
        if (iron_check(p, IRON_TOK_RBRACE)) break;

        /* Phase 3 NAV-14: capture doc-comment run for this method signature. */
        Iron_DocRun sig_doc = iron_collect_doc_run(p, p->arena);

        /* Phase 85 INIT-15 / Phase 87 IFACE-04: interfaces describe behavior,
         * not construction. Reject `init` in interface bodies with a clear
         * message pointing at the Self-returning factory alternative.
         * Phase 87 upgrades the error code from the generic
         * IRON_ERR_UNEXPECTED_TOKEN to the dedicated
         * IRON_ERR_IFACE_CANNOT_DECLARE_INIT (E0256). */
        if (iron_check(p, IRON_TOK_INIT)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_IFACE_CANNOT_DECLARE_INIT,
                           iron_token_span(p, iron_current(p)),
                           "interfaces may not declare init; use "
                           "Self-returning methods for factory patterns",
                           NULL);
            iron_advance(p);  /* consume 'init' */
            iron_parser_sync_member(p);
            continue;
        }

        /* Phase 87 IFACE-01: consume optional readonly/pure tier modifier before
         * func in interface body. Mirrors the pattern in iron_parse_object_decl
         * body loop (parser.c:2756) and iron_parse_patch_decl (parser.c:3688).
         * First-wins XOR recovery: emit E0245 and consume the second modifier
         * if both appear together. */
        bool member_is_readonly = false;
        bool member_is_pure     = false;
        if (iron_check(p, IRON_TOK_READONLY)) {
            iron_advance(p);
            member_is_readonly = true;
            if (iron_check(p, IRON_TOK_PURE)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_TIER_MODIFIER_PLACEMENT,
                               iron_token_span(p, iron_current(p)),
                               "method cannot be both 'readonly' and 'pure' "
                               "- pick one tier", NULL);
                iron_advance(p);  /* consume 'pure' to recover */
            }
        } else if (iron_check(p, IRON_TOK_PURE)) {
            iron_advance(p);
            member_is_pure = true;
            if (iron_check(p, IRON_TOK_READONLY)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_TIER_MODIFIER_PLACEMENT,
                               iron_token_span(p, iron_current(p)),
                               "method cannot be both 'pure' and 'readonly' "
                               "- pick one tier", NULL);
                iron_advance(p);  /* consume 'readonly' to recover */
            }
        }

        bool member_is_static =
            iron_parse_static_modifier(p, &member_is_readonly, &member_is_pure);

        /* Method signature: [static] [readonly|pure] func name(params) [-> Type] [{ body }] */
        if (!iron_check(p, IRON_TOK_FUNC)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected method signature in interface", NULL);
            iron_parser_sync_member(p);
            continue;
        }
        Iron_Token *fsig_start = iron_current(p);
        int fsig_start_pos = p->pos;
        iron_advance(p);  /* consume 'func' */

        /* Method name: must be a regular identifier (it was skipped without
         * a word, so `func func area()` passed). */
        if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected method name after 'func'");
            iron_parser_sync_member(p);
            continue;
        }
        Iron_Token *sig_name = iron_advance(p);

        int sig_param_count = 0;
        Iron_Node **sig_params = iron_parse_param_list(p, &sig_param_count);

        Iron_Node *sig_ret = NULL;
        if (iron_match(p, IRON_TOK_ARROW)) {
            sig_ret = parse_result_type(p);
        }

        /* Phase 87 IFACE-03: accept an optional default body after the return
         * type annotation. body != NULL is the has_default_body signal per
         * the ast.h Iron_FuncDecl invariant documented above. */
        Iron_Node *sig_body = NULL;
        if (iron_check(p, IRON_TOK_LBRACE)) {
            sig_body = iron_parse_block(p);
        }

        /* Store as a FuncDecl. body == NULL means signature-only; body != NULL
         * means has_default_body (Phase 87 IFACE-03 invariant). */
        Iron_FuncDecl *sig        = ARENA_ALLOC(p->arena, Iron_FuncDecl);
        if (!sig) { /* HARD-09 REPLACE (iron_parse_interface_decl sig FuncDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
        sig->kind                 = IRON_NODE_FUNC_DECL;
        sig->span                 = iron_span_merge(iron_token_span(p, fsig_start),
                                                     iron_prev_token_span(p, iron_token_span(p, fsig_start)));
        sig->name                 = iron_arena_strdup(p->arena, sig_name->value,
                                                       strlen(sig_name->value));
        if (!sig->name) { /* HARD-09 REPLACE (iron_parse_interface_decl sig name) */ sig->name = "?"; }
        sig->params               = sig_params;
        sig->param_count          = sig_param_count;
        sig->return_type          = sig_ret;
        sig->body                 = sig_body;  /* NULL = sig-only; non-NULL = default body */
        sig->is_private           = false;
        /* Phase 93 VIS-01: interface method signatures do NOT carry pub in
         * Phase 93 (deferred per RESEARCH Open Question 3). Default false. */
        sig->is_pub               = false;
        sig->is_extern            = false;
        sig->extern_c_name        = NULL;
        sig->generic_params       = NULL;
        sig->generic_param_count  = 0;
        sig->resolved_return_type = NULL;  /* set by type checker */
        sig->resolved_param_types = NULL;
        sig->is_fusible           = false;
        /* Phase 87 IFACE-01: tier modifier bits from the pre-func consumption above. */
        sig->is_readonly          = member_is_readonly;
        sig->is_pure              = member_is_pure;
        sig->is_static            = member_is_static;
        iron_apply_doc_run(p, (Iron_Node *)sig, sig_doc);
        /* A default body is copied into each implementor that lacks the
         * method (iface_defaults.c); the copies key the borrow cache with
         * the hash of these tokens. */
        if (sig_body) iron_set_token_hash(p, (Iron_Node *)sig, fsig_start_pos, p->pos);
        arrput(method_sigs, (Iron_Node *)sig);
        method_count++;
        iron_skip_newlines(p);
    }

    Iron_Token *end = iron_current(p);
    iron_expect(p, IRON_TOK_RBRACE);

    Iron_InterfaceDecl *n = ARENA_ALLOC(p->arena, Iron_InterfaceDecl);
    if (!n) { /* HARD-09 REPLACE (iron_parse_interface_decl InterfaceDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind               = IRON_NODE_INTERFACE_DECL;
    n->span               = iron_span_merge(iron_token_span(p, start),
                                             iron_token_span(p, end));
    n->name               = iron_arena_strdup(p->arena, name_tok->value,
                                               strlen(name_tok->value));
    if (!n->name) { /* HARD-09 REPLACE (iron_parse_interface_decl InterfaceDecl name) */ n->name = "?"; }
    n->method_sigs        = AST_ARR(method_sigs);
    n->method_count       = method_count;
    n->is_pub             = is_pub;
    (void)is_private;
    return (Iron_Node *)n;
}

static Iron_Node *iron_parse_enum_decl(Iron_Parser *p, bool is_pub) {
    Iron_Token *start = iron_current(p);
    iron_advance(p);  /* consume 'enum' */

    if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, iron_current(p)),
                       "expected enum name", NULL);
        return iron_make_error(p);
    }
    Iron_Token *name_tok = iron_advance(p);

    /* Optional generic params: [T, E, ...] */
    Iron_Node **generic_params = NULL;
    int generic_count = 0;
    if (iron_check(p, IRON_TOK_LBRACKET)) {
        generic_params = iron_parse_generic_params(p, &generic_count, p->arena);
    }

    if (!iron_expect(p, IRON_TOK_LBRACE)) return iron_make_error(p);
    iron_skip_newlines(p);

    Iron_Node **variants = NULL;
    int variant_count    = 0;

    while (!iron_check(p, IRON_TOK_RBRACE) && !iron_check(p, IRON_TOK_EOF)) {
        iron_skip_newlines(p);
        if (iron_check(p, IRON_TOK_RBRACE)) break;
        /* Phase 3 NAV-14: capture doc-comment run for this variant BEFORE
         * consuming its identifier. */
        Iron_DocRun variant_doc = iron_collect_doc_run(p, p->arena);
        /* `func flip() -> Dir { ... }` in an enum body: enums have no
         * methods (manual 5.6). Say so, then skip the whole method so the
         * rest of the enum and the file parse normally. */
        if (iron_check(p, IRON_TOK_FUNC) || iron_check(p, IRON_TOK_READONLY) ||
            iron_check(p, IRON_TOK_PURE) || iron_check(p, IRON_TOK_PUB)) {
            Iron_Token *at = iron_current(p);
            const char *mname = NULL;
            int depth = 0;
            while (!iron_check(p, IRON_TOK_EOF)) {
                if (!mname && iron_check(p, IRON_TOK_IDENTIFIER)) mname = iron_current(p)->value;
                if (iron_check(p, IRON_TOK_LBRACE)) depth++;
                if (iron_check(p, IRON_TOK_RBRACE)) {
                    if (depth == 0) break;        /* the enum's own `}` */
                    if (--depth == 0) { iron_advance(p); break; }
                }
                iron_advance(p);
            }
            const char *ename = name_tok && name_tok->value ? name_tok->value : "E";
            char help[256];
            char lower[64];
            snprintf(lower, sizeof(lower), "%c", (char)tolower((unsigned char)ename[0]));
            snprintf(help, sizeof(help),
                     "put the behavior in a function that takes the enum: "
                     "`func %s(%s: %s) ...`",
                     mname ? mname : "f", lower, ename);
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN, iron_token_span(p, at),
                           "enums have no methods",
                           iron_arena_strdup(p->arena, help, strlen(help)));
            continue;
        }
        if (!iron_check(p, IRON_TOK_IDENTIFIER)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected enum variant name", NULL);
            break;
        }
        Iron_Token *vt  = iron_advance(p);
        Iron_EnumVariant *v = ARENA_ALLOC(p->arena, Iron_EnumVariant);
        if (!v) { /* HARD-09 REPLACE (iron_parse_enum_decl EnumVariant) */ p->in_error_recovery = true; return iron_make_error(p); }
        v->kind               = IRON_NODE_ENUM_VARIANT;
        v->span               = iron_token_span(p, vt);
        v->name               = iron_arena_strdup(p->arena, vt->value, strlen(vt->value));
        if (!v->name) { /* HARD-09 REPLACE (iron_parse_enum_decl EnumVariant name) */ v->name = "?"; }
        v->has_explicit_value = false;
        v->explicit_value     = 0;
        v->payload_type_anns  = NULL;
        v->payload_count      = 0;
        iron_apply_doc_run(p, (Iron_Node *)v, variant_doc);

        /* Check for payload types: VariantName(Type, Type, ...) */
        if (iron_match(p, IRON_TOK_LPAREN)) {
            iron_skip_newlines(p);
            while (!iron_check(p, IRON_TOK_RPAREN) && !iron_check(p, IRON_TOK_EOF)) {
                Iron_Node *type_ann = iron_parse_type_annotation(p);
                arrput(v->payload_type_anns, type_ann);
                v->payload_count++;
                iron_skip_newlines(p);
                if (!iron_match(p, IRON_TOK_COMMA)) break;
                iron_skip_newlines(p);
            }
            iron_expect(p, IRON_TOK_RPAREN);
            IRON_ARENA_ARR_ADOPT(p->arena, v->payload_type_anns);
            v->span = iron_span_merge(iron_token_span(p, vt),
                                      iron_prev_token_span(p, iron_token_span(p, vt)));
        } else if (iron_check(p, IRON_TOK_ASSIGN)) {
            /* Optional explicit ordinal: VARIANT = INTEGER */
            iron_advance(p);  /* consume '=' */
            if (iron_check(p, IRON_TOK_INTEGER)) {
                Iron_Token *num = iron_advance(p);
                v->has_explicit_value = true;
                /* FIX-01 rank 19: atoi has UB on overflow and no range
                 * validation (C11 7.22.1.1p2). Use strtol + errno/ERANGE
                 * + INT_MIN/INT_MAX bounds so out-of-range enum variant
                 * values become a parse error instead of silently
                 * producing wrong tags on optimizer upgrade. */
                errno = 0;
                char *end = NULL;
                long parsed = strtol(num->value, &end, 10);
                bool consumed_all = (end != NULL && *end == '\0' && end != num->value);
                if (errno == ERANGE || !consumed_all ||
                    parsed > (long)INT_MAX || parsed < (long)INT_MIN) {
                    char msg[160];
                    snprintf(msg, sizeof(msg),
                             "enum variant value '%s' out of range (expected int32 in [INT_MIN, INT_MAX])",
                             num->value);
                    iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                                   iron_token_span(p, num), msg);
                    v->explicit_value = 0;  /* defensive fallback keeps parse tree well-formed */
                } else {
                    v->explicit_value = (int)parsed;
                }
            } else {
                /* `P =` with no ordinal was accepted as a plain `P`. */
                iron_emit_diag_help(p, IRON_ERR_EXPECTED_EXPR,
                                    iron_token_span(p, iron_current(p)),
                                    "expected an integer after '=' in an enum variant",
                                    "write the ordinal, as in 'Red = 1', or drop the '='");
            }
        }
        arrput(variants, (Iron_Node *)v);
        variant_count++;
        iron_skip_newlines(p);
        if (!iron_match(p, IRON_TOK_COMMA)) break;
        iron_skip_newlines(p);
    }

    /* Compute has_payloads: true if any variant has associated data */
    bool has_payloads = false;
    for (int i = 0; i < variant_count; i++) {
        Iron_EnumVariant *v = (Iron_EnumVariant *)variants[i];
        if (v->payload_count > 0) { has_payloads = true; break; }
    }

    Iron_Token *end = iron_current(p);
    iron_expect(p, IRON_TOK_RBRACE);

    Iron_EnumDecl *n   = ARENA_ALLOC(p->arena, Iron_EnumDecl);
    if (!n) { /* HARD-09 REPLACE (iron_parse_enum_decl EnumDecl) */ p->in_error_recovery = true; return iron_make_error(p); }
    n->kind            = IRON_NODE_ENUM_DECL;
    n->span            = iron_span_merge(iron_token_span(p, start),
                                          iron_token_span(p, end));
    n->name            = iron_arena_strdup(p->arena, name_tok->value,
                                            strlen(name_tok->value));
    if (!n->name) { /* HARD-09 REPLACE (iron_parse_enum_decl EnumDecl name) */ n->name = "?"; }
    n->variants             = AST_ARR(variants);
    n->variant_count        = variant_count;
    n->has_payloads         = has_payloads;
    n->generic_params       = generic_params;
    n->generic_param_count  = generic_count;
    /* Phase 93 VIS-01: top-level pub bit lands on the EnumDecl. Plan 93-03
     * reads it onto Iron_Symbol.is_pub for both the enum and its variants. */
    n->is_pub               = is_pub;
    return (Iron_Node *)n;
}

/* HARD-08: wrapper — see iron_parse_type_annotation for the pattern.
 * NAV-14: after the decl is built, attach any aggregated doc comment run
 * to it. iron_parse_decl_impl captures the run at entry (before p->pos
 * advances). */
static Iron_Node *iron_parse_decl(Iron_Parser *p, int start_pos, bool is_private,
                                  bool is_pub, bool is_nocopy,
                                  Iron_Node ***extra_decls_out) {
    if (iron_parser_depth_exceeded(p)) {
        return iron_make_error(p);
    }
    p->recur_depth++;
    /* Collect the comment run NOW, before any advance inside _impl moves
     * p->pos. It is anchored at the declaration's first token, its first
     * modifier when it has any (`start_pos`): anchored after `pub`, a
     * `pub func` lost its documentation. */
    Iron_DocRun doc = iron_collect_doc_run_at(p, p->arena, start_pos);
    Iron_Node *r = iron_parse_decl_impl(p, is_private, is_pub, is_nocopy, extra_decls_out);
    iron_apply_doc_run(p, r, doc);
    p->recur_depth--;
    return r;
}

static Iron_Node *iron_parse_decl_impl(Iron_Parser *p, bool is_private, bool is_pub,
                                       bool is_nocopy, Iron_Node ***extra_decls_out) {
    /* HARD-05: cancel poll at declaration parser entry. */
    if (iron_cancel_requested(p->cancel_flag)) {
        return iron_make_error(p);
    }
    /* Reject `pub init`, `pub val`, `pub var` at top level. Standalone
     * init outside an object body would resurrect a removed grammar
     * form. Module-level mutable/immutable globals with explicit
     * visibility are deferred (init-order semantics unresolved). These
     * checks fire BEFORE the dispatch switch so the locked hint
     * substrings always win over the generic VAL/VAR arms. */
    if (is_pub && iron_check(p, IRON_TOK_INIT)) {
        Iron_Token *tok = iron_current(p);
        iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                       IRON_ERR_UNEXPECTED_TOKEN,
                       iron_token_span(p, tok),
                       "standalone `pub init` is not a valid top-level form; "
                       "use `pub init(...)` inside a `pub object T { ... }` body",
                       NULL);
        iron_advance(p);
        iron_parser_sync_toplevel(p);
        return iron_make_error(p);
    }
    /* `pub val` / `pub var` share a global with the package's other files
     * (#547); other globals are private to their file, like every other
     * top-level declaration. */
    if (is_pub && (iron_check(p, IRON_TOK_VAL) || iron_check(p, IRON_TOK_VAR))) {
        bool is_val = iron_check(p, IRON_TOK_VAL);
        Iron_Node *n = is_val ? iron_parse_val_decl(p) : iron_parse_var_decl(p);
        if (n && n->kind == IRON_NODE_VAL_DECL) {
            ((Iron_ValDecl *)n)->is_global = true;
            ((Iron_ValDecl *)n)->is_pub = true;
        } else if (n && n->kind == IRON_NODE_VAR_DECL) {
            ((Iron_VarDecl *)n)->is_global = true;
            ((Iron_VarDecl *)n)->is_pub = true;
        }
        p->in_error_recovery = false;
        p->stmt_errored = false;
        return n;
    }

    /* `test "name" { ... }`: `test` is a keyword only here, before a string. */
    if (iron_check(p, IRON_TOK_IDENTIFIER) && iron_current(p)->value &&
        strcmp(iron_current(p)->value, "test") == 0 &&
        p->pos + 1 < p->token_count && p->tokens[p->pos + 1].kind == IRON_TOK_STRING) {
        Iron_Token *kw = iron_advance(p);
        Iron_Token *name_tok = iron_advance(p);
        iron_skip_newlines(p);
        Iron_Node *body = iron_parse_block(p);
        Iron_FuncDecl *fd = ARENA_ALLOC(p->arena, Iron_FuncDecl);
        if (!fd) { p->in_error_recovery = true; return iron_make_error(p); }
        memset(fd, 0, sizeof(*fd));
        char fname[48];
        snprintf(fname, sizeof(fname), "iron__test_%d", p->pos);
        fd->kind = IRON_NODE_FUNC_DECL;
        fd->span = iron_span_merge(iron_token_span(p, kw),
                                   body ? body->span : iron_token_span(p, name_tok));
        fd->name = iron_arena_strdup(p->arena, fname, strlen(fname));
        fd->body = body;
        fd->is_test = true;
        fd->test_name = name_tok->value ? name_tok->value : "";
        p->in_error_recovery = false;
        p->stmt_errored = false;
        return (Iron_Node *)fd;
    }

    switch ((int)iron_peek(p)) {
        case IRON_TOK_AT: {
            iron_advance(p);  /* consume '@' */
            Iron_Token *ann_tok = iron_current(p);
            bool is_fusible_ann = false;
            if (iron_check_name(p) && strcmp(ann_tok->value, "fusible") == 0) {
                is_fusible_ann = true;
                iron_advance(p);  /* consume 'fusible' */
                iron_skip_newlines(p);
            } else {
                iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, ann_tok),
                               "expected 'fusible' after '@'");
                iron_advance(p);
            }
            if (iron_check(p, IRON_TOK_FUNC)) {
                Iron_Node *n = iron_parse_func_or_method(p, is_private, is_pub);
                if (is_fusible_ann && n) {
                    if (n->kind == IRON_NODE_FUNC_DECL) {
                        ((Iron_FuncDecl *)n)->is_fusible = true;
                    } else if (n->kind == IRON_NODE_METHOD_DECL) {
                        ((Iron_MethodDecl *)n)->is_fusible = true;
                    }
                }
                p->in_error_recovery = false;
                p->stmt_errored = false;
                return n;
            }
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "expected 'func' after '@fusible'");
            return iron_make_error(p);
        }
        case IRON_TOK_EXTERN:    {
            Iron_Node *n = iron_parse_extern_func(p, is_private, is_pub);
            p->in_error_recovery = false;
            p->stmt_errored = false;
            return n;
        }
        case IRON_TOK_FUNC:      {
            Iron_Node *n = iron_parse_func_or_method(p, is_private, is_pub);
            p->in_error_recovery = false;
            p->stmt_errored = false;
            return n;
        }
        case IRON_TOK_OBJECT:    {
            Iron_Node *n = iron_parse_object_decl(p, is_private, is_pub, is_nocopy, extra_decls_out);
            p->in_error_recovery = false;
            p->stmt_errored = false;
            return n;
        }
        case IRON_TOK_PATCH:     {
            /* Phase 86 PATCH-01: `patch object T { methods+inits }`. */
            Iron_Node *n = iron_parse_patch_decl(p, is_pub, extra_decls_out);
            p->in_error_recovery = false;
            p->stmt_errored = false;
            return n;
        }
        case IRON_TOK_INTERFACE: {
            Iron_Node *n = iron_parse_interface_decl(p, is_private, is_pub);
            p->in_error_recovery = false;
            p->stmt_errored = false;
            return n;
        }
        case IRON_TOK_ENUM:      {
            Iron_Node *n = iron_parse_enum_decl(p, is_pub);
            p->in_error_recovery = false;
            p->stmt_errored = false;
            return n;
        }
        case IRON_TOK_IMPORT:    {
            Iron_Node *n = iron_parse_import_decl(p);
            p->in_error_recovery = false;
            p->stmt_errored = false;
            return n;
        }
        case IRON_TOK_VAL:       {
            Iron_Node *n = iron_parse_val_decl(p);
            if (n && n->kind == IRON_NODE_VAL_DECL) ((Iron_ValDecl *)n)->is_global = true;
            p->in_error_recovery = false;
            p->stmt_errored = false;
            return n;
        }
        case IRON_TOK_VAR:       {
            Iron_Node *n = iron_parse_var_decl(p);
            if (n && n->kind == IRON_NODE_VAR_DECL) ((Iron_VarDecl *)n)->is_global = true;
            p->in_error_recovery = false;
            p->stmt_errored = false;
            return n;
        }
        /* -Wswitch-enum opt-out: top-level declaration switch handles only
         * the token kinds that introduce a declaration; every other
         * Iron_TokenKind is a parse error routed through the default arm. */
        default: {
            iron_emit_diag(p, IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "unexpected token at top level");
            p->in_error_recovery = true;
            Iron_Node *err = iron_make_error(p);
            iron_advance(p);  /* consume bad token */
            iron_parser_sync_toplevel(p);
            return err;
        }
    }
}

/* ── Entry point ─────────────────────────────────────────────────────────── */

/* ── Token hash of a function or method ──────────────────────────────────── */

static bool tok_before(const Iron_Token *t, uint32_t line, uint32_t col) {
    return t->line < line || (t->line == line && t->col < col);
}

/* The first token of [lo, hi) at or after (line, col). One top-level
 * declaration lies in one file, so its tokens are in position order. */
static int tok_lower_bound(const Iron_Parser *p, int lo, int hi, uint32_t line, uint32_t col) {
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (tok_before(&p->tokens[mid], line, col)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Records on a function or method the hash of its own tokens: what it
 * says, not where or how it is laid out. Comments are not tokens. Runs of
 * newlines count as one, since a newline can end a statement.
 *
 * `d` was produced by the top-level declaration whose tokens are
 * [first, end). A method written in an object's body gets the part its
 * span and its body's cover; a declaration with no usable span (a
 * synthesized `init`) gets the whole range, which holds everything it was
 * made from. */
static void iron_set_token_hash(Iron_Parser *p, Iron_Node *d, int first, int end) {
    if (!d) return;
    uint64_t *slot;
    Iron_Node *body;
    if (d->kind == IRON_NODE_FUNC_DECL) {
        slot = &((Iron_FuncDecl *)d)->token_hash;
        body = ((Iron_FuncDecl *)d)->body;
    } else if (d->kind == IRON_NODE_METHOD_DECL) {
        slot = &((Iron_MethodDecl *)d)->token_hash;
        body = ((Iron_MethodDecl *)d)->body;
    } else {
        return;
    }
    if (end > p->token_count) end = p->token_count;
    if (first < 0 || first >= end) return;

    int lo = first, hi = end;
    Iron_Span sp = d->span;
    uint32_t end_line = sp.end_line, end_col = sp.end_col;
    if (body && (body->span.end_line > end_line ||
                 (body->span.end_line == end_line && body->span.end_col > end_col))) {
        end_line = body->span.end_line;
        end_col = body->span.end_col;
    }
    if (sp.line > 0 && end_line >= sp.line) {
        int a = tok_lower_bound(p, first, end, sp.line, sp.col);
        int b = tok_lower_bound(p, first, end, end_line, end_col);
        /* The body must lie inside, or the span is not the declaration's
         * extent and the whole range is used. */
        bool body_inside = !body || body->span.line == 0 ||
                           body->span.line > sp.line ||
                           (body->span.line == sp.line && body->span.col >= sp.col);
        if (a < b && body_inside) {
            lo = a;
            hi = b;
        }
    }

    uint64_t h = 0xcbf29ce484222325ull;
    bool pending_newline = false, any = false;
    for (int i = lo; i < hi; i++) {
        const Iron_Token *t = &p->tokens[i];
        if (t->kind == IRON_TOK_NEWLINE) { pending_newline = any; continue; }
        if (pending_newline) { h = (h ^ 0x0a) * 0x100000001b3ull; pending_newline = false; }
        any = true;
        h = (h ^ (uint64_t)t->kind) * 0x100000001b3ull;
        if (t->value) {
            size_t n = t->value_len ? t->value_len : strlen(t->value);
            for (size_t k = 0; k < n; k++)
                h = (h ^ (unsigned char)t->value[k]) * 0x100000001b3ull;
        }
        h = (h ^ 0xff) * 0x100000001b3ull;
    }
    /* The range is the whole declaration for a method without a span of
     * its own: tell two such methods of one object apart. */
    if (lo == first && hi == end && d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)d;
        const char *name = m->is_drop ? "drop" : m->is_copy ? "copy"
                         : m->method_name ? m->method_name : "";
        for (const char *c = name; *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
        h = (h ^ (uint64_t)(m->is_init ? 2 : 1)) * 0x100000001b3ull;
    }
    *slot = h ? h : 1;
}

Iron_Node *iron_parse(Iron_Parser *p) {
    Iron_Token *start = iron_current(p);
    iron_skip_newlines(p);

    Iron_Node **decls = NULL;
    int decl_count    = 0;

    /* Phase 82 GRAMMAR: in-block methods synthesized by iron_parse_object_decl
     * are delivered here via this extra-decls channel. Each call to
     * iron_parse_decl may append zero or more Iron_MethodDecl nodes to
     * *extra_decls; we flush them into `decls` after every iteration so they
     * appear at program->decls ordered after their enclosing ObjectDecl. The
     * storage is reused across iterations (arrsetlen(..., 0)). */
    Iron_Node **extra_decls = NULL;
    /* The texts noted (decl_text.h), and where the last one ended. */
    Iron_DeclText *texts = NULL, *last_text = NULL;
    int text_from = p->pos;

    while (!iron_check(p, IRON_TOK_EOF)) {
        /* HARD-05: cancel poll inside the no-progress-guarded top-level loop
         * (parser.c:2895-2937 per PATTERNS.md — MANDATORY site). */
        if (iron_cancel_requested(p->cancel_flag)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_NOTE,
                           IRON_ERR_CANCELLED,
                           iron_token_span(p, iron_current(p)),
                           "compilation cancelled", NULL);
            break;
        }
        int pos_before = p->pos;
        iron_skip_newlines(p);
        if (iron_check(p, IRON_TOK_EOF)) break;
        int decl_start = p->pos;  /* before any modifier */

        /* Skip stray closing braces from incomplete declarations. In a file
         * with no error so far the brace is the error itself (it used to be
         * skipped silently, so `}` alone was a valid file); after an error
         * it is recovery debris, not worth a report. */
        if (iron_check(p, IRON_TOK_RBRACE)) {
            if (p->diags->error_count == 0) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "unexpected '}' at top level",
                               "remove it, or check the braces of the declaration above");
            }
            iron_advance(p);
            iron_skip_newlines(p);
            continue;
        }

        /* Phase 84 MUTTIER-01/02/03: `readonly` and `pure` are only valid on
         * object-block methods. At top level fail fast with E0245
         * (IRON_ERR_TIER_MODIFIER_PLACEMENT) so the user gets a clear
         * pointer to the actual usage site. */
        if (iron_check(p, IRON_TOK_READONLY)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_TIER_MODIFIER_PLACEMENT,
                           iron_token_span(p, iron_current(p)),
                           "'readonly' modifier only valid on object-block methods",
                           NULL);
            iron_advance(p);
            iron_parser_sync_toplevel(p);
            continue;
        }
        if (iron_check(p, IRON_TOK_PURE)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_TIER_MODIFIER_PLACEMENT,
                           iron_token_span(p, iron_current(p)),
                           "'pure' modifier only valid on object-block methods",
                           NULL);
            iron_advance(p);
            iron_parser_sync_toplevel(p);
            continue;
        }
        /* `static func` belongs in an object, patch or interface body; a
         * top-level function already has no receiver. Report it and parse
         * the function that follows. */
        if (iron_check(p, IRON_TOK_STATIC)) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_TIER_MODIFIER_PLACEMENT,
                           iron_token_span(p, iron_current(p)),
                           "'static' is only valid on a function inside an "
                           "object, patch or interface body",
                           "a top-level function has no receiver already: remove `static`");
            iron_advance(p);
            continue;
        }
        /* Phase 93 VIS-01: accept `pub` and `private` at top level in either
         * order. Mutual exclusion: `pub` + `private` together is a hard
         * error with the caret on the second-seen modifier. Duplicates
         * (`pub pub`, `private private`) are also rejected. */
        bool is_pub     = false;
        bool is_private = false;
        for (;;) {
            if (iron_check(p, IRON_TOK_PUB)) {
                Iron_Token *tok = iron_current(p);
                if (is_pub) {
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNEXPECTED_TOKEN,
                                   iron_token_span(p, tok),
                                   "duplicate `pub` modifier", NULL);
                } else if (is_private) {
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNEXPECTED_TOKEN,
                                   iron_token_span(p, tok),
                                   "`pub` and `private` cannot be combined",
                                   NULL);
                }
                iron_advance(p);
                is_pub = true;
                continue;
            }
            if (iron_check(p, IRON_TOK_PRIVATE)) {
                Iron_Token *tok = iron_current(p);
                /* `private` was removed: declarations are private to their
                 * file by default. Report it once, then parse on as if it
                 * were absent. */
                if (!is_private && !is_pub) {
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNEXPECTED_TOKEN,
                                   iron_token_span(p, tok),
                                   "`private` is not a keyword",
                                   "declarations are private to their file by "
                                   "default; use `pub` to export one");
                }
                if (is_private) {
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNEXPECTED_TOKEN,
                                   iron_token_span(p, tok),
                                   "duplicate `private` modifier", NULL);
                } else if (is_pub) {
                    iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_UNEXPECTED_TOKEN,
                                   iron_token_span(p, tok),
                                   "`pub` and `private` cannot be combined",
                                   NULL);
                }
                iron_advance(p);
                is_private = true;
                continue;
            }
            break;
        }

        /* `nocopy object T { ... }`: the modifier sits next to `object`, after
         * the visibility (`pub nocopy object`, the one accepted order, #840).
         * Threads is_nocopy into iron_parse_decl -> iron_parse_object_decl. */
        bool threadsafe = iron_match(p, IRON_TOK_THREADSAFE);
        bool is_nocopy = false;
        if (iron_check(p, IRON_TOK_NOCOPY)) {
            is_nocopy = true;
            iron_advance(p);  /* consume 'nocopy' */
            if (iron_check(p, IRON_TOK_PUB)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "`pub` comes before `nocopy`",
                               "write `pub nocopy object`");
                iron_advance(p);  /* consume 'pub' and parse on */
                is_pub = true;
            }
            if (!iron_check(p, IRON_TOK_OBJECT)) {
                iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                               IRON_ERR_UNEXPECTED_TOKEN,
                               iron_token_span(p, iron_current(p)),
                               "'nocopy' modifier only valid on `object` declarations",
                               NULL);
                iron_parser_sync_toplevel(p);
                continue;
            }
        }

        Iron_Node *d = iron_parse_decl(p, decl_start, is_private, is_pub,
                                       is_nocopy, &extra_decls);
        if (threadsafe) {
            if (d && d->kind == IRON_NODE_OBJECT_DECL) ((Iron_ObjectDecl *)d)->is_threadsafe = true;
            else if (d && d->kind == IRON_NODE_INTERFACE_DECL) ((Iron_InterfaceDecl *)d)->is_threadsafe = true;
            else iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR, IRON_ERR_UNEXPECTED_TOKEN,
                                iron_token_span(p, p->tokens + decl_start),
                                "`threadsafe` requires an object or interface declaration", NULL);
        }
        arrput(decls, d);
        decl_count++;
        iron_set_token_hash(p, d, decl_start, p->pos);
        /* Phase 82: flush any in-block methods synthesized during this decl
         * so they live at top level right after their enclosing ObjectDecl. */
        for (int i = 0; i < (int)arrlen(extra_decls); i++) {
            arrput(decls, extra_decls[i]);
            decl_count++;
            iron_set_token_hash(p, extra_decls[i], decl_start, p->pos);
        }
        int noted = decl_count - 1 - (int)arrlen(extra_decls);
        if (arrlen(extra_decls) > 0) arrsetlen(extra_decls, 0);
        iron_skip_newlines(p);
        if (p->want_text) {
            /* The comments between two declarations are part of both: a
             * directive there is about the next one. Not those before the
             * marker of another file. */
            Iron_DeclText *t = iron_decl_text_note(p->arena, p->tokens + text_from,
                                                   p->pos - text_from, p->filename,
                                                   p->generic_instance, decls + noted,
                                                   decl_count - noted);
            if (last_text) last_text->next = t;
            else texts = t;
            last_text = t;
            text_from = p->pos;
            while (text_from > decl_start && p->tokens[text_from - 1].kind == IRON_TOK_NEWLINE &&
                   !(p->tokens[text_from - 1].comment & IRON_COMMENT_MARKER))
                text_from--;
        }
        /* No-progress guard at the top level: if iron_parse_decl failed to
         * consume any tokens, emit one generic diagnostic and skip one token.
         * This keeps the parser bounded even when a declaration parser leaves
         * the cursor stuck. Defense-in-depth for the 01c-class hang. */
        if (p->pos == pos_before) {
            iron_diag_emit(p->diags, p->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNEXPECTED_TOKEN,
                           iron_token_span(p, iron_current(p)),
                           "unexpected token at top level; skipping", NULL);
            if (iron_peek(p) != IRON_TOK_EOF) iron_advance(p);
        }
    }
    arrfree(extra_decls);

    /* Phase 85 INIT-13 post-parse cleanup: drop any field-less auto-synth
     * init that collides with a user-declared classic-form method
     * `func Type.init(...)`. This keeps pure-superset alive for stdlib
     * raylib bindings that define `func Window.init(...)` AND declare
     * `object Window {}` in the same module. The auto-synth fires at
     * object-body finalization time (before the user classic init is
     * visible to the loop) so this post-parse scan is the cleanest place
     * to reconcile. Identification markers for the synth:
     *   - is_init == true
     *   - body is an empty Iron_Block (stmt_count == 0) with span equal
     *     to the ObjectDecl's name-token span (matches what INIT-13
     *     writes; user-written empty `init() {}` is distinguishable
     *     because its span covers the `init` keyword, not the object
     *     name). A classic-form user init has is_init=false because it
     *     comes through iron_parse_func_or_method, not the object-body
     *     init branch.
     *
     * Collision rule: same type_name + method_name=="init" + one side
     * has is_init=true (the synth) and the other has is_init=false (the
     * classic user decl). The synth yields. */
    for (int i = 0; i < decl_count; i++) {
        Iron_Node *n = decls[i];
        if (!n || n->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *synth = (Iron_MethodDecl *)n;
        if (!synth->is_init) continue;
        if (synth->init_name != NULL) continue;  /* only anonymous synth */
        /* A user-written anonymous init has the SAME shape as the synth;
         * we must only drop the synth when a CLASSIC user init
         * (is_init=false) collides. Check the synth's body is empty:
         * the INIT-13 auto-synth always emits an empty block. A user
         * init with non-empty body cannot have fired INIT-13 (has_user_init
         * would have been true). A user init with empty body `init() {}`
         * is indistinguishable at the AST level - but in that case the
         * duplicate-scan in iron_parse_object_decl already rejected any
         * true duplicate, so we rely on the classic-form collision being
         * the only residual case to clean up here. */
        if (!synth->body || synth->body->kind != IRON_NODE_BLOCK) continue;
        Iron_Block *b = (Iron_Block *)synth->body;
        if (b->stmt_count != 0) continue;

        /* Look for a classic-form user init on the same type. */
        bool classic_exists = false;
        for (int j = 0; j < decl_count; j++) {
            if (j == i) continue;
            Iron_Node *m = decls[j];
            if (!m || m->kind != IRON_NODE_METHOD_DECL) continue;
            Iron_MethodDecl *mm = (Iron_MethodDecl *)m;
            if (mm->is_init) continue;  /* another init-keyword decl is not "classic" */
            if (!mm->type_name || !synth->type_name) continue;
            if (strcmp(mm->type_name, synth->type_name) != 0) continue;
            if (!mm->method_name) continue;
            if (strcmp(mm->method_name, "init") != 0) continue;
            classic_exists = true;
            break;
        }
        if (classic_exists) {
            /* Drop the synth: shift tail left. */
            for (int k = i; k < decl_count - 1; k++) {
                decls[k] = decls[k + 1];
            }
            decl_count--;
            i--;  /* recheck this index after shift */
        }
    }
    /* The array ends where the count does: a pass appending with arrput
     * (interface default bodies) would otherwise append after the stale
     * tail the drops left, and the count would take in that tail (the
     * last declaration again) instead of what was appended. */
    if (decls) arrsetlen(decls, decl_count);

    Iron_Program *prog  = ARENA_ALLOC(p->arena, Iron_Program);
    if (!prog) { /* HARD-09 REPLACE (iron_parse Program) */ p->in_error_recovery = true; return iron_make_error(p); }
    prog->kind          = IRON_NODE_PROGRAM;
#if defined(__aarch64__) || defined(_M_ARM64)
    prog->target_arch = "aarch64";
#elif defined(__wasm32__)
    prog->target_arch = "wasm32";
#else
    prog->target_arch = "x86_64";
#endif
#if defined(_WIN32)
    prog->target_os = "windows";
#elif defined(__APPLE__)
    prog->target_os = "macos";
#elif defined(__EMSCRIPTEN__)
    prog->target_os = "web";
#else
    prog->target_os = "linux";
#endif
    prog->span          = iron_span_merge(iron_token_span(p, start),
                                           iron_token_span(p, iron_current(p)));
    prog->decls         = decls;
    /* decls is an stb_ds array; passes may still append to it (generic
     * instantiations, interface defaults), so the arena frees whatever the
     * field holds when it is freed. */
    iron_arena_own_arr(p->arena, (void **)&prog->decls);
    prog->decl_count    = decl_count;
    /* Phase 93 VIS-03 stdlib carve-out: ferry the parser's
     * user_source_start_line into Iron_Program so the resolver can pick it
     * up at iron_resolve entry. */
    prog->user_source_start_line = p->user_source_start_line;
    prog->texts = texts;
    prog->last_text = last_text;
    return (Iron_Node *)prog;
}
