#include "lexer/lexer.h"
#include "hir/stdlib_origin.h"
#include "stb_ds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>

/* ── Cancellation helper (HARD-05) ─────────────────────────────────────────── */
/* CONTEXT.md lock: NULL flag means never cancel; relaxed ordering ok.
 * This is a static inline helper so each translation unit can define its
 * own copy without ODR conflicts — grep-friendly across the codebase. */
static inline bool iron_cancel_requested(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

/* ── Keyword table ───────────────────────────────────────────────────────── */

typedef struct {
    const char    *name;
    Iron_TokenKind kind;
} KeywordEntry;

/* Must remain sorted for bsearch. */
static const KeywordEntry kw_table[] = {
    { "and",        IRON_TOK_AND        },
    { "await",      IRON_TOK_AWAIT      },
    { "break",      IRON_TOK_BREAK      },
    { "comptime",   IRON_TOK_COMPTIME   },
    { "continue",   IRON_TOK_CONTINUE   },
    { "copy",       IRON_TOK_COPY       },  /* Phase 16: v4 copy hook keyword */
    { "defer",      IRON_TOK_DEFER      },
    { "drop",       IRON_TOK_DROP       },  /* Phase 16: v4 destructor keyword */
    { "elif",       IRON_TOK_ELIF       },
    { "else",       IRON_TOK_ELSE       },
    { "enum",       IRON_TOK_ENUM       },
    { "extends",    IRON_TOK_EXTENDS    },
    { "extern",     IRON_TOK_EXTERN     },
    { "false",      IRON_TOK_FALSE      },
    { "for",        IRON_TOK_FOR        },
    { "free",       IRON_TOK_FREE       },
    { "func",       IRON_TOK_FUNC       },
    { "heap",       IRON_TOK_HEAP       },
    { "if",         IRON_TOK_IF         },
    { "impl",       IRON_TOK_IMPL       },
    { "import",     IRON_TOK_IMPORT     },
    { "in",         IRON_TOK_IN         },
    { "init",       IRON_TOK_INIT       },  /* Phase 85 INIT-03 */
    { "interface",  IRON_TOK_INTERFACE  },
    { "is",         IRON_TOK_IS         },
    { "leak",       IRON_TOK_LEAK       },
    { "match",      IRON_TOK_MATCH      },
    { "mut",        IRON_TOK_MUT        },
    { "nocopy",     IRON_TOK_NOCOPY     },  /* Phase 16: v4 nocopy object modifier */
    { "not",        IRON_TOK_NOT        },
    { "null",       IRON_TOK_NULL_KW    },
    { "object",     IRON_TOK_OBJECT     },
    { "or",         IRON_TOK_OR         },
    { "parallel",   IRON_TOK_PARALLEL   },
    { "patch",      IRON_TOK_PATCH      },  /* Phase 86 PATCH-01 */
    { "pool",       IRON_TOK_POOL       },
    { "private",    IRON_TOK_PRIVATE    },
    { "pub",        IRON_TOK_PUB        },
    { "pure",       IRON_TOK_PURE       },  /* Phase 84 MUTTIER-03 */
    { "readonly",   IRON_TOK_READONLY   },  /* Phase 84 MUTTIER-02 */
    { "return",     IRON_TOK_RETURN     },
    { "self",       IRON_TOK_SELF       },
    { "shared",     IRON_TOK_SHARED     },
    { "spawn",      IRON_TOK_SPAWN      },
    { "static",     IRON_TOK_STATIC     },
    { "super",      IRON_TOK_SUPER      },
    { "threadsafe", IRON_TOK_THREADSAFE },
    { "true",       IRON_TOK_TRUE       },
    { "try",        IRON_TOK_TRY        },  /* `try expr`: the Ok value, or return the Err (#2037) */
    { "unchecked",  IRON_TOK_UNCHECKED  },  /* Phase 16: v4 unchecked pointer regime keyword */
    { "val",        IRON_TOK_VAL        },
    { "var",        IRON_TOK_VAR        },
    { "weak",       IRON_TOK_WEAK       },  /* Phase 16: v4 weak keyword */
    { "while",      IRON_TOK_WHILE      },
};

#define KW_TABLE_SIZE ((int)(sizeof(kw_table) / sizeof(kw_table[0])))

/* Asked for every word of a program: most differ from a keyword in the first
 * letter, which is compared without a call. */
static Iron_TokenKind keyword_lookup(const char *name) {
    int lo = 0, hi = KW_TABLE_SIZE;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        const char *kw = kw_table[mid].name;
        int c = (unsigned char)name[0] - (unsigned char)kw[0];
        if (c == 0) c = strcmp(name, kw);
        if (c == 0) return kw_table[mid].kind;
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return IRON_TOK_IDENTIFIER;
}

/* ── Token kind names ────────────────────────────────────────────────────── */

static const char *kw_kind_names[IRON_TOK_COUNT] = {
    [IRON_TOK_INTEGER]       = "IRON_TOK_INTEGER",
    [IRON_TOK_FLOAT]         = "IRON_TOK_FLOAT",
    [IRON_TOK_STRING]        = "IRON_TOK_STRING",
    [IRON_TOK_INTERP_STRING] = "IRON_TOK_INTERP_STRING",
    [IRON_TOK_AND]           = "IRON_TOK_AND",
    [IRON_TOK_AWAIT]         = "IRON_TOK_AWAIT",
    [IRON_TOK_TRY]           = "IRON_TOK_TRY",
    [IRON_TOK_BREAK]         = "IRON_TOK_BREAK",
    [IRON_TOK_COMPTIME]      = "IRON_TOK_COMPTIME",
    [IRON_TOK_CONTINUE]      = "IRON_TOK_CONTINUE",
    [IRON_TOK_COPY]          = "IRON_TOK_COPY",
    [IRON_TOK_DEFER]         = "IRON_TOK_DEFER",
    [IRON_TOK_DROP]          = "IRON_TOK_DROP",
    [IRON_TOK_ELIF]          = "IRON_TOK_ELIF",
    [IRON_TOK_ELSE]          = "IRON_TOK_ELSE",
    [IRON_TOK_ENUM]          = "IRON_TOK_ENUM",
    [IRON_TOK_EXTENDS]       = "IRON_TOK_EXTENDS",
    [IRON_TOK_EXTERN]        = "IRON_TOK_EXTERN",
    [IRON_TOK_FALSE]         = "IRON_TOK_FALSE",
    [IRON_TOK_FOR]           = "IRON_TOK_FOR",
    [IRON_TOK_FREE]          = "IRON_TOK_FREE",
    [IRON_TOK_FUNC]          = "IRON_TOK_FUNC",
    [IRON_TOK_HEAP]          = "IRON_TOK_HEAP",
    [IRON_TOK_IF]            = "IRON_TOK_IF",
    [IRON_TOK_IMPL]          = "IRON_TOK_IMPL",
    [IRON_TOK_IMPORT]        = "IRON_TOK_IMPORT",
    [IRON_TOK_IN]            = "IRON_TOK_IN",
    [IRON_TOK_INIT]          = "IRON_TOK_INIT",
    [IRON_TOK_INTERFACE]     = "IRON_TOK_INTERFACE",
    [IRON_TOK_IS]            = "IRON_TOK_IS",
    [IRON_TOK_LEAK]          = "IRON_TOK_LEAK",
    [IRON_TOK_MATCH]         = "IRON_TOK_MATCH",
    [IRON_TOK_MUT]           = "IRON_TOK_MUT",
    [IRON_TOK_THREADSAFE] = "IRON_TOK_THREADSAFE",
    [IRON_TOK_NOCOPY]        = "IRON_TOK_NOCOPY",
    [IRON_TOK_NOT]           = "IRON_TOK_NOT",
    [IRON_TOK_NULL_KW]       = "IRON_TOK_NULL_KW",
    [IRON_TOK_OBJECT]        = "IRON_TOK_OBJECT",
    [IRON_TOK_OR]            = "IRON_TOK_OR",
    [IRON_TOK_PARALLEL]      = "IRON_TOK_PARALLEL",
    [IRON_TOK_PATCH]         = "IRON_TOK_PATCH",
    [IRON_TOK_POOL]          = "IRON_TOK_POOL",
    [IRON_TOK_PRIVATE]       = "IRON_TOK_PRIVATE",
    [IRON_TOK_PUB]           = "IRON_TOK_PUB",
    [IRON_TOK_PURE]          = "IRON_TOK_PURE",
    [IRON_TOK_SHARED]        = "IRON_TOK_SHARED",
    [IRON_TOK_READONLY]      = "IRON_TOK_READONLY",
    [IRON_TOK_STATIC]        = "IRON_TOK_STATIC",
    [IRON_TOK_RETURN]        = "IRON_TOK_RETURN",
    [IRON_TOK_SELF]          = "IRON_TOK_SELF",
    [IRON_TOK_SPAWN]         = "IRON_TOK_SPAWN",
    [IRON_TOK_SUPER]         = "IRON_TOK_SUPER",
    [IRON_TOK_TRUE]          = "IRON_TOK_TRUE",
    [IRON_TOK_UNCHECKED]     = "IRON_TOK_UNCHECKED",
    [IRON_TOK_VAL]           = "IRON_TOK_VAL",
    [IRON_TOK_VAR]           = "IRON_TOK_VAR",
    [IRON_TOK_WEAK]          = "IRON_TOK_WEAK",
    [IRON_TOK_WHILE]         = "IRON_TOK_WHILE",
    [IRON_TOK_PLUS]          = "IRON_TOK_PLUS",
    [IRON_TOK_MINUS]         = "IRON_TOK_MINUS",
    [IRON_TOK_STAR]          = "IRON_TOK_STAR",
    [IRON_TOK_SLASH]         = "IRON_TOK_SLASH",
    [IRON_TOK_PERCENT]       = "IRON_TOK_PERCENT",
    [IRON_TOK_ASSIGN]        = "IRON_TOK_ASSIGN",
    [IRON_TOK_EQUALS]        = "IRON_TOK_EQUALS",
    [IRON_TOK_NOT_EQUALS]    = "IRON_TOK_NOT_EQUALS",
    [IRON_TOK_LESS]          = "IRON_TOK_LESS",
    [IRON_TOK_GREATER]       = "IRON_TOK_GREATER",
    [IRON_TOK_LESS_EQ]       = "IRON_TOK_LESS_EQ",
    [IRON_TOK_GREATER_EQ]    = "IRON_TOK_GREATER_EQ",
    [IRON_TOK_DOT]           = "IRON_TOK_DOT",
    [IRON_TOK_DOTDOT]        = "IRON_TOK_DOTDOT",
    [IRON_TOK_COMMA]         = "IRON_TOK_COMMA",
    [IRON_TOK_COLON]         = "IRON_TOK_COLON",
    [IRON_TOK_ARROW]         = "IRON_TOK_ARROW",
    [IRON_TOK_QUESTION]      = "IRON_TOK_QUESTION",
    [IRON_TOK_PLUS_ASSIGN]   = "IRON_TOK_PLUS_ASSIGN",
    [IRON_TOK_MINUS_ASSIGN]  = "IRON_TOK_MINUS_ASSIGN",
    [IRON_TOK_STAR_ASSIGN]   = "IRON_TOK_STAR_ASSIGN",
    [IRON_TOK_SLASH_ASSIGN]  = "IRON_TOK_SLASH_ASSIGN",
    [IRON_TOK_SHL]           = "IRON_TOK_SHL",
    [IRON_TOK_SHR]           = "IRON_TOK_SHR",
    [IRON_TOK_AMP]           = "IRON_TOK_AMP",
    [IRON_TOK_PIPE]          = "IRON_TOK_PIPE",
    [IRON_TOK_CARET]         = "IRON_TOK_CARET",
    [IRON_TOK_TILDE]         = "IRON_TOK_TILDE",
    [IRON_TOK_SHL_ASSIGN]    = "IRON_TOK_SHL_ASSIGN",
    [IRON_TOK_SHR_ASSIGN]    = "IRON_TOK_SHR_ASSIGN",
    [IRON_TOK_AMP_ASSIGN]    = "IRON_TOK_AMP_ASSIGN",
    [IRON_TOK_PIPE_ASSIGN]   = "IRON_TOK_PIPE_ASSIGN",
    [IRON_TOK_CARET_ASSIGN]  = "IRON_TOK_CARET_ASSIGN",
    [IRON_TOK_LPAREN]        = "IRON_TOK_LPAREN",
    [IRON_TOK_RPAREN]        = "IRON_TOK_RPAREN",
    [IRON_TOK_LBRACKET]      = "IRON_TOK_LBRACKET",
    [IRON_TOK_RBRACKET]      = "IRON_TOK_RBRACKET",
    [IRON_TOK_LBRACE]        = "IRON_TOK_LBRACE",
    [IRON_TOK_RBRACE]        = "IRON_TOK_RBRACE",
    [IRON_TOK_SEMICOLON]     = "IRON_TOK_SEMICOLON",
    [IRON_TOK_NEWLINE]       = "IRON_TOK_NEWLINE",
    [IRON_TOK_EOF]           = "IRON_TOK_EOF",
    [IRON_TOK_ERROR]         = "IRON_TOK_ERROR",
    [IRON_TOK_IDENTIFIER]    = "IRON_TOK_IDENTIFIER",
    [IRON_TOK_WILDCARD]      = "IRON_TOK_WILDCARD",
    [IRON_TOK_AT]            = "IRON_TOK_AT",
    [IRON_TOK_DOC_COMMENT]   = "IRON_TOK_DOC_COMMENT",
};

const char *iron_token_kind_str(Iron_TokenKind kind) {
    if (kind < 0 || kind >= IRON_TOK_COUNT) return "IRON_TOK_UNKNOWN";
    const char *s = kw_kind_names[kind];
    return s ? s : "IRON_TOK_UNKNOWN";
}

/* ── Lexer creation ──────────────────────────────────────────────────────── */

Iron_Lexer iron_lexer_create(const char *src, const char *filename,
                              Iron_Arena *arena, Iron_DiagList *diags) {
    Iron_Lexer l = {0};
    l.src         = src;
    l.src_len     = src ? strlen(src) : 0;
    l.pos         = 0;
    l.line        = 1;
    l.col         = 1;
    l.filename    = filename;
    l.arena       = arena;
    l.diags       = diags;
    l.cancel_flag = NULL; /* HARD-05: default = never cancel */
    /* 2026-07 diagnostics remediation: physical line tracking + prepend
     * region state. See lexer.h field docs. */
    l.phys_line         = 1;
    /* No prelude and not a packed source until the caller says so
     * (iron_lexer_set_user_start_line): only multi-file test mode honors a
     * file marker here. */
    l.file_markers        = iron_file_marker_gate(1);
    l.file_markers.packed = false;
    return l;
}

/* See lexer.h. */
void iron_lexer_set_user_start_line(Iron_Lexer *l, uint32_t line) {
    if (l) l->file_markers = iron_file_marker_gate(line);
}

/* 2026-07 diagnostics remediation: see lexer.h. phys_line is seated too so a
 * later plain `-- @file:` marker resync stays self-consistent (interpolation
 * buffers never contain markers, so this is belt-and-suspenders). */
void iron_lexer_set_origin(Iron_Lexer *l, uint32_t line, uint32_t col) {
    if (!l) return;
    if (line > 0) { l->line = line; l->phys_line = line; }
    if (col  > 0) l->col = col;
}

/* HARD-05: caller attaches a cancel flag; subsequent calls to iron_lex_all
 * will poll it at safepoints. Passing NULL disables polling. */
void iron_lexer_set_cancel_flag(Iron_Lexer *l, const _Atomic bool *flag) {
    if (l) l->cancel_flag = flag;
}

/* ── Low-level helpers ───────────────────────────────────────────────────── */

static char iron_peek_char(Iron_Lexer *l) {
    if (l->pos >= l->src_len) return '\0';
    return l->src[l->pos];
}

static char iron_peek_next(Iron_Lexer *l) {
    if (l->pos + 1 >= l->src_len) return '\0';
    return l->src[l->pos + 1];
}

static char iron_advance_char(Iron_Lexer *l) {
    if (l->pos >= l->src_len) return '\0';
    char c = l->src[l->pos++];
    l->col++;
    return c;
}

/* Skip spaces and tabs only. Newlines are significant tokens. */
static void iron_skip_whitespace(Iron_Lexer *l) {
    while (l->pos < l->src_len) {
        char c = l->src[l->pos];
        if (c == ' ' || c == '\t' || c == '\r') {
            l->pos++;
            l->col++;
        } else if ((unsigned char)c == 0xEF && l->pos + 2 < l->src_len &&
                   (unsigned char)l->src[l->pos + 1] == 0xBB &&
                   (unsigned char)l->src[l->pos + 2] == 0xBF) {
            /* A UTF-8 byte-order mark, which Notepad and PowerShell's
             * `Set-Content -Encoding UTF8` write at the start of a file
             * (in a build, after the prepended standard library). Columns
             * count bytes: the mark is three of them (it counted none, so
             * every span after it on the line pointed three bytes early,
             * into the middle of characters). */
            l->pos += 3;
            l->col += 3;
        } else {
            break;
        }
    }
}

static Iron_Token iron_make_token(Iron_Lexer *l, Iron_TokenKind kind,
                                   const char *value,
                                   uint32_t start_line, uint32_t start_col,
                                   uint32_t len) {
    Iron_Token t;
    t.kind     = kind;
    t.value    = value;
    t.line     = start_line;
    t.col      = start_col;
    t.len      = len;
    t.value_len = 0;
    /* Phase 93 VIS-03 multi-file marker: tokens carry the lexer's current
     * filename so the parser's span builder can prefer the per-token value
     * over its own. The lexer mutates `l->filename` when it sees a
     * `-- @file: <name>` directive in the comment-handling branch. */
    t.filename = l->filename;
    t.comment     = 0;
    t.offset      = (uint32_t)l->pos;  /* set from the token start by iron_lex_all */
    return t;
}

/* ── String lexing ───────────────────────────────────────────────────────── */

static Iron_Token iron_lex_string(Iron_Lexer *l) {
    uint32_t start_line = l->line;
    uint32_t start_col  = l->col;
    size_t   start_pos  = l->pos;

    /* Consume opening quote(s). */
    iron_advance_char(l); /* first " */

    int multiline = 0;
    if (iron_peek_char(l) == '"' && iron_peek_next(l) == '"') {
        iron_advance_char(l); /* second " */
        iron_advance_char(l); /* third " */
        multiline = 1;
    }

    /* Buffer for string content (stored in arena later).
     * WR-06: previously this function allocated 256 bytes then immediately
     * re-allocated 4096 bytes without using the first block, wasting ~2.56 MB
     * of arena per 10K-string program. The 256-byte allocation has been
     * removed — we go straight to the 4 KB arena block. */
    size_t  buf_len  = 0;
    char   *buf      = (char *)iron_arena_alloc(l->arena, 4096, 1);
    if (!buf) {
        /* HARD-09 REPLACE (CR-01, lexer.c:iron_lex_string 4K scratch). */
        Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                         l->line, l->col);
        iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                       IRON_ERR_LEXER_OOM, span,
                       "out of memory while lexing string literal", NULL);
        return iron_make_token(l, IRON_TOK_ERROR, NULL,
                               start_line, start_col,
                               (uint32_t)(l->pos - start_pos));
    }
    size_t buf_max = 4096;

    int has_interp = 0;
    /* Brace depth inside an interpolation expression. Expression text is
     * copied raw (the parser re-lexes it), so string literals nested inside
     * `{...}` keep their own quotes and escapes and do not end this one. */
    int interp_depth = 0;
    size_t interp_start = 0;
    /* WR-07: track whether any bytes were dropped by PUSH_CHAR when the
     * literal exceeded buf_max-1 characters, so we can emit a single
     * IRON_ERR_STRING_TOO_LONG diagnostic per literal instead of silently
     * truncating. */
    bool overflowed = false;

#define PUSH_CHAR(ch) do { \
    if (buf_len < buf_max - 1) { buf[buf_len++] = (ch); } \
    else { overflowed = true; } \
} while (0)

    for (;;) {
        char c = iron_peek_char(l);

        if (c == '\0') {
            /* EOF without closing quote. */
            Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                             l->line, l->col);
            iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNTERMINATED_STRING, span,
                           "unterminated string literal",
                           "add a closing `\"` at the end of the string");
            return iron_make_token(l, IRON_TOK_ERROR, NULL,
                                   start_line, start_col,
                                   (uint32_t)(l->pos - start_pos));
        }

        if (!multiline && c == '\n') {
            /* Newline inside non-multiline string — unterminated. */
            Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                             l->line, l->col);
            iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                           IRON_ERR_UNTERMINATED_STRING, span,
                           "unterminated string literal",
                           "add a closing `\"` at the end of the string");
            return iron_make_token(l, IRON_TOK_ERROR, NULL,
                                   start_line, start_col,
                                   (uint32_t)(l->pos - start_pos));
        }

        if (interp_depth > 0 && c == '"') {
            /* A string literal inside an interpolation expression: copy it
             * verbatim, escapes included, up to its closing quote. The
             * literal may itself interpolate (`"{"a{"}"}b"}"`): its `{...}`
             * expressions, and the literals inside those, are copied whole,
             * so a quote or brace in them does not end anything early. Each
             * stack entry is 0 inside a literal, or the brace depth inside
             * one of its interpolations. A newline or EOF leaves it open and
             * the outer checks report it. */
            int nest[64];
            int sp = 0;
            nest[sp++] = 0;
            iron_advance_char(l);
            PUSH_CHAR('"');
            while (sp > 0) {
                char d = iron_peek_char(l);
                if (d == '\0' || d == '\n') break;
                iron_advance_char(l);
                PUSH_CHAR(d);
                if (d == '\\') {
                    char e = iron_peek_char(l);
                    if (e != '\0' && e != '\n') { iron_advance_char(l); PUSH_CHAR(e); }
                    continue;
                }
                if (nest[sp - 1] == 0) {
                    if (d == '"') sp--;
                    else if (d == '{' && sp < 64) nest[sp++] = 1;
                } else {
                    if (d == '"' && sp < 64) nest[sp++] = 0;
                    else if (d == '{') nest[sp - 1]++;
                    else if (d == '}' && --nest[sp - 1] == 0) sp--;
                }
            }
            continue;
        }

        if (interp_depth > 0 && c == '\\' && iron_peek_next(l) == '"') {
            /* Before nested literals were allowed, `"{f(\"a\")}"` was the
             * way to put a string inside an interpolation. Keep accepting
             * it: `\"` opens a nested literal that closes at the next `\"`,
             * and both become plain quotes in the expression text. */
            size_t quoted_start = l->pos;
            iron_advance_char(l);
            iron_advance_char(l);
            PUSH_CHAR('"');
            for (;;) {
                char d = iron_peek_char(l);
                if (d == '\0' || d == '\n') break;
                if (d == '\\' && iron_peek_next(l) == '"') {
                    iron_advance_char(l);
                    iron_advance_char(l);
                    PUSH_CHAR('"');
                    if (l->on_interpolation)
                        l->on_interpolation(l->interpolation_context, quoted_start, l->pos, true);
                    break;
                }
                iron_advance_char(l);
                PUSH_CHAR(d);
            }
            continue;
        }

        if (interp_depth > 0 && c == '\\') {
            /* Expression text is re-lexed by the parser: keep escapes raw. */
            iron_advance_char(l);
            PUSH_CHAR('\\');
            char e = iron_peek_char(l);
            if (e != '\0' && e != '\n') { iron_advance_char(l); PUSH_CHAR(e); }
            continue;
        }

        if (c == '\\') {
            iron_advance_char(l);
            char esc = iron_advance_char(l);
            switch (esc) {
                case 'n':  PUSH_CHAR('\n'); break;
                case 't':  PUSH_CHAR('\t'); break;
                case 'r':  PUSH_CHAR('\r'); break;
                /* `\0` is the zero byte (#453). Literals carry their byte
                 * length, so it does not end the value; a digit after it
                 * is an ordinary character (no octal escapes). */
                case '0':  PUSH_CHAR('\0'); break;
                case 'x': {
                    /* \xHH: one byte, exactly two hex digits. Any value is
                     * allowed: strings hold bytes (binary data is a String,
                     * manual 9.12), and \u{...} is the escape for text. */
                    int hv[2];
                    int got = 0;
                    for (; got < 2; got++) {
                        char h = iron_peek_char(l);
                        hv[got] = (h >= '0' && h <= '9') ? h - '0'
                                : (h >= 'a' && h <= 'f') ? h - 'a' + 10
                                : (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
                        if (hv[got] < 0) break;
                        iron_advance_char(l);
                    }
                    if (got < 2) {
                        Iron_Span span = iron_span_make(l->filename, l->line, l->col,
                                                         l->line, l->col);
                        iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_INVALID_CHAR, span,
                                       "invalid byte escape",
                                       "write it as \\xHH with exactly two hex digits, "
                                       "as in \\x0A or \\xFF");
                        break;
                    }
                    char bv = (char)(unsigned char)(hv[0] * 16 + hv[1]);
                    /* A brace is a literal brace, as `\{` is, and a byte
                     * equal to a lexer marker is stored behind the marker
                     * prefix, as raw bytes are (lexer.h). */
                    if (bv == '{') { PUSH_CHAR(IRON_LEX_LITERAL_LBRACE); break; }
                    if (bv == '}') { PUSH_CHAR(IRON_LEX_LITERAL_RBRACE); break; }
                    if (bv == IRON_LEX_LITERAL_LBRACE || bv == IRON_LEX_LITERAL_RBRACE ||
                        bv == IRON_LEX_LITERAL_ESC)
                        PUSH_CHAR(IRON_LEX_LITERAL_ESC);
                    PUSH_CHAR(bv);
                    break;
                }
                case '\\': PUSH_CHAR('\\'); break;
                case '"':  PUSH_CHAR('"');  break;
                /* `\{` and `\}` escape the interpolation delimiters to a
                 * literal brace. The `\{` escape also prevents has_interp
                 * from firing (see the unescaped-`{` branch below), so a
                 * string containing ONLY `\{` / `\}` is tokenised as
                 * IRON_TOK_STRING and never re-scanned by the parser's
                 * interp-splitter. Needed for inline GLSL / JSON / C-like
                 * source text — the D6 residual before this fix. */
                /* Escaped braces are stored as marker bytes so the parser's
                 * interpolation splitter can tell them from real `{...}`
                 * delimiters; plain strings map them back below. */
                case '{':  PUSH_CHAR(IRON_LEX_LITERAL_LBRACE); break;
                case '}':  PUSH_CHAR(IRON_LEX_LITERAL_RBRACE); break;
                case 'u': {
                    /* \u{HEX}: a Unicode scalar value, stored as UTF-8. */
                    uint32_t cp = 0;
                    int digits = 0;
                    bool ok = iron_peek_char(l) == '{';
                    if (ok) {
                        iron_advance_char(l);
                        for (;;) {
                            char h = iron_peek_char(l);
                            int v = (h >= '0' && h <= '9') ? h - '0'
                                  : (h >= 'a' && h <= 'f') ? h - 'a' + 10
                                  : (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
                            if (v < 0) break;
                            iron_advance_char(l);
                            cp = cp * 16 + (uint32_t)v;
                            if (++digits > 6) break;
                        }
                        ok = digits > 0 && digits <= 6 && iron_peek_char(l) == '}' &&
                             cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF);
                        if (iron_peek_char(l) == '}') iron_advance_char(l);
                    }
                    if (!ok) {
                        Iron_Span span = iron_span_make(l->filename, l->line, l->col,
                                                         l->line, l->col);
                        iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                                       IRON_ERR_INVALID_CHAR, span,
                                       "invalid unicode escape",
                                       "write it as \\u{HEX} with 1 to 6 hex digits "
                                       "naming a Unicode scalar value");
                        break;
                    }
                    if (cp == '{' || cp == '}') {
                        /* A literal brace, as `\{` is: not a delimiter. */
                        PUSH_CHAR(cp == '{' ? IRON_LEX_LITERAL_LBRACE : IRON_LEX_LITERAL_RBRACE);
                    } else if (cp < 0x80) {
                        if (cp == (uint32_t)IRON_LEX_LITERAL_LBRACE ||
                            cp == (uint32_t)IRON_LEX_LITERAL_RBRACE)
                            PUSH_CHAR(IRON_LEX_LITERAL_ESC);
                        PUSH_CHAR((char)cp);
                    } else if (cp < 0x800) {
                        PUSH_CHAR((char)(0xC0 | (cp >> 6)));
                        PUSH_CHAR((char)(0x80 | (cp & 0x3F)));
                    } else if (cp < 0x10000) {
                        PUSH_CHAR((char)(0xE0 | (cp >> 12)));
                        PUSH_CHAR((char)(0x80 | ((cp >> 6) & 0x3F)));
                        PUSH_CHAR((char)(0x80 | (cp & 0x3F)));
                    } else {
                        PUSH_CHAR((char)(0xF0 | (cp >> 18)));
                        PUSH_CHAR((char)(0x80 | ((cp >> 12) & 0x3F)));
                        PUSH_CHAR((char)(0x80 | ((cp >> 6) & 0x3F)));
                        PUSH_CHAR((char)(0x80 | (cp & 0x3F)));
                    }
                    break;
                }
                default:   PUSH_CHAR('\\'); PUSH_CHAR(esc); break;
            }
            continue;
        }

        if (c == '{') {
            has_interp = 1;
            if (interp_depth == 0) interp_start = l->pos + 1;
            interp_depth++;
        } else if (c == '}' && interp_depth > 0) {
            interp_depth--;
            if (interp_depth == 0 && l->on_interpolation)
                l->on_interpolation(l->interpolation_context, interp_start, l->pos, false);
        }

        if (multiline) {
            if (c == '"' && iron_peek_next(l) == '"') {
                /* Check if third " */
                if (l->pos + 2 < l->src_len && l->src[l->pos + 2] == '"') {
                    iron_advance_char(l); /* " */
                    iron_advance_char(l); /* " */
                    iron_advance_char(l); /* " */
                    break;
                }
            }
        } else {
            if (c == '"') {
                iron_advance_char(l);
                break;
            }
        }

        /* Handle newlines in multiline strings. */
        if (c == '\n') {
            l->pos++;
            l->line++;
            l->phys_line++;
            l->col = 1;
            PUSH_CHAR('\n');
            continue;
        }

        iron_advance_char(l);
        if (interp_depth == 0 &&
            (c == IRON_LEX_LITERAL_LBRACE || c == IRON_LEX_LITERAL_RBRACE ||
             c == IRON_LEX_LITERAL_ESC))
            PUSH_CHAR(IRON_LEX_LITERAL_ESC);
        PUSH_CHAR(c);
    }

#undef PUSH_CHAR

    buf[buf_len] = '\0';

    /* Without interpolation there is no splitter to consume the escaped-
     * brace markers: turn them back into braces. */
    if (!has_interp) {
        size_t w = 0;
        for (size_t bi = 0; bi < buf_len; bi++) {
            char ch = buf[bi];
            if (ch == IRON_LEX_LITERAL_ESC && bi + 1 < buf_len) ch = buf[++bi];
            else if (ch == IRON_LEX_LITERAL_LBRACE) ch = '{';
            else if (ch == IRON_LEX_LITERAL_RBRACE) ch = '}';
            buf[w++] = ch;
        }
        buf_len = w;
        buf[buf_len] = '\0';
    }

    /* WR-07: if PUSH_CHAR dropped bytes past the 4KB buffer capacity, emit
     * a single diagnostic so the user sees the truncation rather than
     * silently getting a wrong string value. The token is still returned
     * (truncated) so downstream parsing continues on its best effort. */
    if (overflowed) {
        Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                         l->line, l->col);
        iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                       IRON_ERR_STRING_TOO_LONG, span,
                       "string literal exceeds 4095-character limit "
                       "and was truncated",
                       "split the string across multiple literals or "
                       "move it to a file read with comptime read_file()");
    }

    /* Copy final string into arena (fresh minimal allocation). */
    const char *value = iron_arena_strdup(l->arena, buf, buf_len);
    if (!value) {
        /* HARD-09 REPLACE (CR-01, lexer.c:iron_lex_string value). */
        Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                         l->line, l->col);
        iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                       IRON_ERR_LEXER_OOM, span,
                       "out of memory while lexing string literal", NULL);
        return iron_make_token(l, IRON_TOK_ERROR, NULL,
                               start_line, start_col,
                               (uint32_t)(l->pos - start_pos));
    }
    uint32_t tok_len = (uint32_t)(l->pos - start_pos);
    Iron_TokenKind kind = has_interp ? IRON_TOK_INTERP_STRING : IRON_TOK_STRING;
    Iron_Token tok = iron_make_token(l, kind, value, start_line, start_col, tok_len);
    /* The value may hold zero bytes (`\0`, `\x00`, `\u{0}`): its length
     * travels with it (#453). */
    tok.value_len = (uint32_t)buf_len;
    return tok;
}

/* ── Number lexing ───────────────────────────────────────────────────────── */

static Iron_Token iron_lex_number(Iron_Lexer *l) {
    uint32_t start_line = l->line;
    uint32_t start_col  = l->col;
    size_t   start_pos  = l->pos;
    int      is_float   = 0;

    /* Hex / binary prefix: 0x, 0X, 0b, 0B. Must run BEFORE the decimal digit
     * loop AND before the "invalid suffix" check so that `0xFF` is not lexed
     * as decimal `0` followed by alpha-suffix error. */
    if (l->pos + 1 < l->src_len && l->src[l->pos] == '0') {
        char next = l->src[l->pos + 1];
        if (next == 'x' || next == 'X') {
            iron_advance_char(l); /* consume '0' */
            iron_advance_char(l); /* consume 'x' / 'X' */
            size_t digits_start = l->pos;
            while (l->pos < l->src_len &&
                   isxdigit((unsigned char)l->src[l->pos])) {
                iron_advance_char(l);
            }
            if (l->pos == digits_start) {
                /* "0x" with no hex digits. */
                Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                                 l->line, l->col);
                iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                               IRON_ERR_INVALID_NUMBER, span,
                               "invalid hex literal: no digits after '0x'",
                               NULL);
                uint32_t bad_len = (uint32_t)(l->pos - start_pos);
                return iron_make_token(l, IRON_TOK_ERROR, NULL,
                                       start_line, start_col, bad_len);
            }
            size_t digits_len = l->pos - digits_start;
            char hexbuf[64];
            size_t copy_len = digits_len < sizeof(hexbuf) - 1
                                  ? digits_len
                                  : sizeof(hexbuf) - 1;
            memcpy(hexbuf, l->src + digits_start, copy_len);
            hexbuf[copy_len] = '\0';
            errno = 0;
            /* Hexadecimal literals must fit in 64 bits (manual 1.4), not in
             * an Int: 0xFFFFFFFFFFFFFFFF is a UInt64 constant. */
            unsigned long long v = strtoull(hexbuf, NULL, 16);
            if (errno == ERANGE) {
                Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                                 l->line, l->col);
                iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                               IRON_ERR_INVALID_NUMBER, span,
                               "hex literal does not fit in 64 bits",
                               NULL);
                uint32_t bad_len = (uint32_t)(l->pos - start_pos);
                return iron_make_token(l, IRON_TOK_ERROR, NULL,
                                       start_line, start_col, bad_len);
            }
            char decbuf[32];
            snprintf(decbuf, sizeof(decbuf), "%llu", v);
            const char *value = iron_arena_strdup(l->arena, decbuf, strlen(decbuf));
            if (!value) {
                /* HARD-09 REPLACE (CR-01, lexer.c:iron_lex_number hex value). */
                Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                                 l->line, l->col);
                iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                               IRON_ERR_LEXER_OOM, span,
                               "out of memory while lexing hex literal", NULL);
                uint32_t bad_len = (uint32_t)(l->pos - start_pos);
                return iron_make_token(l, IRON_TOK_ERROR, NULL,
                                       start_line, start_col, bad_len);
            }
            uint32_t tok_len = (uint32_t)(l->pos - start_pos);
            return iron_make_token(l, IRON_TOK_INTEGER, value,
                                   start_line, start_col, tok_len);
        }
        if (next == 'b' || next == 'B') {
            iron_advance_char(l); /* consume '0' */
            iron_advance_char(l); /* consume 'b' / 'B' */
            size_t digits_start = l->pos;
            while (l->pos < l->src_len &&
                   (l->src[l->pos] == '0' || l->src[l->pos] == '1')) {
                iron_advance_char(l);
            }
            if (l->pos == digits_start) {
                Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                                 l->line, l->col);
                iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                               IRON_ERR_INVALID_NUMBER, span,
                               "invalid binary literal: no digits after '0b'",
                               NULL);
                uint32_t bad_len = (uint32_t)(l->pos - start_pos);
                return iron_make_token(l, IRON_TOK_ERROR, NULL,
                                       start_line, start_col, bad_len);
            }
            size_t digits_len = l->pos - digits_start;
            char binbuf[128];
            size_t copy_len = digits_len < sizeof(binbuf) - 1
                                  ? digits_len
                                  : sizeof(binbuf) - 1;
            memcpy(binbuf, l->src + digits_start, copy_len);
            binbuf[copy_len] = '\0';
            errno = 0;
            unsigned long long v = strtoull(binbuf, NULL, 2);
            if (errno == ERANGE) {
                Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                                 l->line, l->col);
                iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                               IRON_ERR_INVALID_NUMBER, span,
                               "binary literal does not fit in 64 bits",
                               NULL);
                uint32_t bad_len = (uint32_t)(l->pos - start_pos);
                return iron_make_token(l, IRON_TOK_ERROR, NULL,
                                       start_line, start_col, bad_len);
            }
            char decbuf[32];
            snprintf(decbuf, sizeof(decbuf), "%llu", v);
            const char *value = iron_arena_strdup(l->arena, decbuf, strlen(decbuf));
            if (!value) {
                /* HARD-09 REPLACE (CR-01, lexer.c:iron_lex_number binary value). */
                Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                                 l->line, l->col);
                iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                               IRON_ERR_LEXER_OOM, span,
                               "out of memory while lexing binary literal", NULL);
                uint32_t bad_len = (uint32_t)(l->pos - start_pos);
                return iron_make_token(l, IRON_TOK_ERROR, NULL,
                                       start_line, start_col, bad_len);
            }
            uint32_t tok_len = (uint32_t)(l->pos - start_pos);
            return iron_make_token(l, IRON_TOK_INTEGER, value,
                                   start_line, start_col, tok_len);
        }
    }

    while (l->pos < l->src_len && isdigit((unsigned char)l->src[l->pos])) {
        iron_advance_char(l);
    }

    /* Check for float: digit '.' digit */
    if (iron_peek_char(l) == '.' && l->pos + 1 < l->src_len &&
        isdigit((unsigned char)l->src[l->pos + 1])) {
        is_float = 1;
        iron_advance_char(l); /* . */
        while (l->pos < l->src_len && isdigit((unsigned char)l->src[l->pos])) {
            iron_advance_char(l);
        }
    }

    uint32_t tok_len = (uint32_t)(l->pos - start_pos);

    /* `1_000_000`: Iron has no digit separators (manual 1.4). The `_000_000`
     * lexed as an identifier and the error named it as stray text. */
    if (l->pos + 1 < l->src_len && l->src[l->pos] == '_' &&
        isdigit((unsigned char)l->src[l->pos + 1])) {
        Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                         l->line, l->col);
        while (l->pos < l->src_len &&
               (isalnum((unsigned char)l->src[l->pos]) || l->src[l->pos] == '_' ||
                (l->src[l->pos] == '.' && l->pos + 1 < l->src_len &&
                 isdigit((unsigned char)l->src[l->pos + 1]))))
            iron_advance_char(l);
        char num[96]; size_t n = 0;
        for (size_t k = start_pos; k < l->pos && n + 1 < sizeof(num); k++)
            if (l->src[k] != '_') num[n++] = l->src[k];
        num[n] = '\0';
        char help[160];
        snprintf(help, sizeof(help), "write %s", num);
        iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                       IRON_ERR_INVALID_NUMBER, span,
                       "invalid numeric literal: digit separators ('_') are not supported",
                       iron_arena_strdup(l->arena, help, strlen(help)));
        tok_len = (uint32_t)(l->pos - start_pos);
        return iron_make_token(l, IRON_TOK_ERROR, NULL, start_line, start_col, tok_len);
    }

    /* Invalid suffix: letter immediately after number. */
    if (l->pos < l->src_len && isalpha((unsigned char)l->src[l->pos])) {
        Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                         l->line, l->col);
        /* Consume the bad suffix to aid recovery (`1e-5` takes its sign). */
        bool exponent = (l->src[l->pos] == 'e' || l->src[l->pos] == 'E');
        iron_advance_char(l);
        if (exponent && l->pos < l->src_len &&
            (l->src[l->pos] == '+' || l->src[l->pos] == '-') &&
            l->pos + 1 < l->src_len && isdigit((unsigned char)l->src[l->pos + 1])) {
            iron_advance_char(l);
        }
        while (l->pos < l->src_len && isalnum((unsigned char)l->src[l->pos])) {
            iron_advance_char(l);
        }
        /* `1e20`, `2.5E-3`: Iron has no exponent form (manual 1.4); say
         * what to write instead. */
        char help[160] = "";
        if (exponent) {
            char lit[64];
            size_t n = l->pos - start_pos;
            if (n < sizeof(lit)) {
                memcpy(lit, l->src + start_pos, n);
                lit[n] = '\0';
                char *end = NULL;
                double v = strtod(lit, &end);
                /* No libm: the unit tests link the lexer without -lm. Every
                 * double at or above 2^52 is integral; below it the cast
                 * round-trips exactly. */
                double a = v < 0 ? -v : v;
                if (end && *end == '\0' && v != 0.0 && a < 1e21 && a >= 1e-9) {
                    char num[64];
                    bool integral = a >= 4503599627370496.0 || v == (double)(long long)v;
                    if (integral) snprintf(num, sizeof(num), "%.1f", v);
                    else {
                        snprintf(num, sizeof(num), "%.12f", v);
                        size_t k = strlen(num);
                        while (k > 0 && num[k - 1] == '0' && num[k - 2] != '.') num[--k] = '\0';
                    }
                    snprintf(help, sizeof(help),
                             "Iron float literals have no exponent form; write %s", num);
                } else {
                    snprintf(help, sizeof(help),
                             "Iron float literals have no exponent form; write the digits out");
                }
            }
        }
        iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                       IRON_ERR_INVALID_NUMBER, span,
                       exponent ? "invalid numeric literal: exponent notation is not supported"
                                : "invalid numeric literal: unexpected character after number",
                       help[0] ? iron_arena_strdup(l->arena, help, strlen(help)) : NULL);
        tok_len = (uint32_t)(l->pos - start_pos);
        return iron_make_token(l, IRON_TOK_ERROR, NULL,
                               start_line, start_col, tok_len);
    }

    const char *value = iron_arena_strdup(l->arena, l->src + start_pos, tok_len);
    if (!value) {
        /* HARD-09 REPLACE (CR-01, lexer.c:iron_lex_number value). */
        Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                         l->line, l->col);
        iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                       IRON_ERR_LEXER_OOM, span,
                       "out of memory while lexing numeric literal", NULL);
        return iron_make_token(l, IRON_TOK_ERROR, NULL,
                               start_line, start_col, tok_len);
    }
    Iron_TokenKind kind = is_float ? IRON_TOK_FLOAT : IRON_TOK_INTEGER;
    return iron_make_token(l, kind, value, start_line, start_col, tok_len);
}

/* ── Identifier / keyword lexing ─────────────────────────────────────────── */

static Iron_Token iron_lex_identifier(Iron_Lexer *l) {
    uint32_t start_line = l->line;
    uint32_t start_col  = l->col;
    size_t   start_pos  = l->pos;

    while (l->pos < l->src_len) {
        char c = l->src[l->pos];
        if (isalnum((unsigned char)c) || c == '_') {
            iron_advance_char(l);
        } else {
            break;
        }
    }

    uint32_t tok_len = (uint32_t)(l->pos - start_pos);
    const char *text = iron_arena_strdup(l->arena, l->src + start_pos, tok_len);
    if (!text) {
        /* HARD-09 REPLACE (CR-01, lexer.c:iron_lex_identifier text). */
        Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                         l->line, l->col);
        iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                       IRON_ERR_LEXER_OOM, span,
                       "out of memory while lexing identifier", NULL);
        return iron_make_token(l, IRON_TOK_ERROR, NULL,
                               start_line, start_col, tok_len);
    }

    if (tok_len == 1 && text[0] == '_') {
        return iron_make_token(l, IRON_TOK_WILDCARD, text, start_line, start_col, tok_len);
    }

    Iron_TokenKind kind = keyword_lookup(text);
    return iron_make_token(l, kind, text, start_line, start_col, tok_len);
}

/* ── Punctuation / operator lexing ───────────────────────────────────────── */


/* `&&`, `||` and `!` from C-family languages: report the Iron spelling and
 * return the keyword's token, so the expression still parses and one slip
 * gives one error (`&&` used to read as two address-of operators, E0270). */
static Iron_Token iron_lex_c_operator(Iron_Lexer *l, Iron_TokenKind kind,
                                      const char *op, const char *word,
                                      uint32_t start_line, uint32_t start_col,
                                      uint32_t len) {
    char msg[64], help[64];
    snprintf(msg, sizeof(msg), "'%s' is not an Iron operator", op);
    snprintf(help, sizeof(help), "write `%s`", word);
    const char *arena_msg = iron_arena_strdup(l->arena, msg, strlen(msg));
    const char *arena_help = iron_arena_strdup(l->arena, help, strlen(help));
    if (!arena_msg) arena_msg = "invalid character";
    Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                     start_line, start_col + len);
    iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                   IRON_ERR_INVALID_CHAR, span, arena_msg, arena_help);
    return iron_make_token(l, kind, NULL, start_line, start_col, len);
}

/* ── File markers ────────────────────────────────────────────────────────── */

/* A line comment's text starts at src[text_start] (just past the comment
 * introducer, whichever form it has). When that text is a file marker
 * (`@file: <name> [@line: <n>] [@lines: <count>]`, see diagnostics.h) that
 * the lexer's gate honors, re-tag the tokens after it with <name>. In user
 * source the gate honors none and the comment is only a comment. Consumes
 * nothing: the caller skips the comment to the end of the line either way.
 * Returns whether the comment was honored as a marker.
 *
 * Every line comment form must call this, so the marker does not depend on
 * how comments are written. */
static bool iron_lex_comment_marker(Iron_Lexer *l, size_t text_start) {
    if (text_start > l->src_len) return false;
    size_t eol = text_start;
    while (eol < l->src_len && l->src[eol] != '\n') eol++;

    /* A library stub states the version of its borrow-check hints on a
     * line of its own (printer.c); the borrow pass asks for it by file. */
    {
        static const char k_key[] = "iron-stub-borrow:";
        size_t klen = sizeof(k_key) - 1, s = text_start;
        while (s < eol && (l->src[s] == ' ' || l->src[s] == '\t')) s++;
        if (eol - s > klen && memcmp(l->src + s, k_key, klen) == 0) {
            size_t flen = l->filename ? strlen(l->filename) : 0;
            if (flen >= 10 && strcmp(l->filename + flen - 10, ".iron-stub") == 0) {
                s += klen;
                while (s < eol && (l->src[s] == ' ' || l->src[s] == '\t')) s++;
                int version = 0, digits = 0;
                while (s < eol && l->src[s] >= '0' && l->src[s] <= '9' && digits < 6) {
                    version = version * 10 + (l->src[s] - '0');
                    s++;
                    digits++;
                }
                if (digits > 0) iron_stub_borrow_version_set(l->filename, version);
            }
            return false;
        }
    }

    Iron_FileMarker m;
    if (!iron_file_marker_parse(l->src + text_start, eol - text_start, &m)) return false;
    if (!iron_file_marker_admit(&l->file_markers, l->phys_line, &m)) return false;

    char *new_filename = iron_arena_strdup(l->arena, m.name, m.name_len);
    if (!new_filename) return false;
    l->filename = new_filename;
    iron_source_marker_add(new_filename);

    if (m.line_reset > 0) {
        /* `@line: <n>` also RESETS the logical line counter, so the next
         * physical line is reported as line <n> of <name>. The compiler
         * writes it around each prepended stdlib file (and once more, naming
         * the entry file, where the user's own source resumes) so spans
         * carry per-file 1-based line numbers end-to-end (compile
         * diagnostics AND the runtime deref-site strings emit_c.c bakes
         * from LIR spans). The comment's trailing '\n' increments l->line,
         * so seat it at n-1. */
        l->line = m.line_reset - 1;
    } else {
        /* A marker WITHOUT `@line:` (the multi-file test harness) re-tags
         * the filename only: line numbering is resynced to the physical
         * (TU-wide) count, which is what `line` always was before any
         * `@line:` marker diverged it, and the files are user code. That
         * preserves the resolver's line-threshold stdlib carve-out
         * (resolve.c:is_stdlib_decl) for harness-concatenated files. */
        l->line = l->phys_line;
    }
    return true;
}

/* ── Line comments ───────────────────────────────────────────────────────── */

/* True when only spaces, tabs, '\r' or a UTF-8 byte-order mark precede
 * byte `pos` on its line. */
static bool iron_comment_is_own_line(const Iron_Lexer *l, size_t pos) {
    size_t i = pos;
    while (i > 0) {
        unsigned char c = (unsigned char)l->src[i - 1];
        if (c == '\n') return true;
        if (c == ' ' || c == '\t' || c == '\r') { i--; continue; }
        if (c == 0xBF && i >= 3 && (unsigned char)l->src[i - 2] == 0xBB &&
            (unsigned char)l->src[i - 3] == 0xEF) { i -= 3; continue; }
        return false;
    }
    return true;
}

/* A comment whose text (after `//`) starts `key:` with key matching
 * [a-z][a-z0-9_]* is a directive (`//json:id`). */
static bool iron_comment_is_directive(const char *text, size_t len) {
    if (len == 0 || text[0] < 'a' || text[0] > 'z') return false;
    size_t i = 1;
    while (i < len && ((text[i] >= 'a' && text[i] <= 'z') ||
                       (text[i] >= '0' && text[i] <= '9') || text[i] == '_')) {
        i++;
    }
    return i < len && text[i] == ':';
}

/* Lexes a line comment. The first marker character (`-` or `/`) is
 * consumed and the second one is next. Consumes the comment and the '\n'
 * that ends its line and returns that NEWLINE token, carrying the comment
 * (see Iron_Token.comment in lexer.h). `spelling` is IRON_COMMENT_DASH for
 * `--` and 0 for `//`. */
static Iron_Token iron_lex_line_comment(Iron_Lexer *l, uint32_t start_line,
                                        uint32_t start_col, size_t start_pos,
                                        uint8_t spelling) {
    /* The comment's text starts after the second marker character; it
     * may be a file marker, in either spelling. */
    bool is_marker = iron_lex_comment_marker(l, l->pos + 1);

    iron_advance_char(l); /* the second marker character */
    size_t text_start = l->pos;
    while (l->pos < l->src_len && l->src[l->pos] != '\n') {
        l->pos++;
        l->col++;
    }
    size_t text_len = l->pos - text_start;
    while (text_len > 0 && (l->src[text_start + text_len - 1] == ' ' ||
                            l->src[text_start + text_len - 1] == '\t' ||
                            l->src[text_start + text_len - 1] == '\r')) {
        text_len--;
    }
    uint8_t flags = (uint8_t)(IRON_COMMENT_PRESENT | spelling);
    if (iron_comment_is_own_line(l, start_pos)) flags |= IRON_COMMENT_OWN_LINE;
    if (is_marker) flags |= IRON_COMMENT_MARKER;
    else if (spelling == 0 &&
             iron_comment_is_directive(l->src + text_start, text_len)) {
        flags |= IRON_COMMENT_DIRECTIVE;
    }
    /* Same cap as a `///` body (T-03-01). */
    if (text_len > 8192) {
        text_len = 8192;
        Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                        l->line, l->col);
        iron_diag_emit(l->diags, l->arena, IRON_DIAG_NOTE,
                       IRON_WARN_DOC_COMMENT_TRUNCATED, span,
                       "comment truncated to 8 KB", NULL);
    }
    const char *text = iron_arena_strdup(l->arena, l->src + text_start, text_len);
    if (!text) text = "";
    /* Return NEWLINE token (comment consumed). */
    if (l->pos < l->src_len && l->src[l->pos] == '\n') {
        l->pos++;
        l->line++;
        l->phys_line++;
        l->col = 1;
    }
    Iron_Token t = iron_make_token(l, IRON_TOK_NEWLINE, text, start_line,
                                   start_col, (uint32_t)(l->pos - start_pos));
    t.comment     = flags;
    return t;
}

static Iron_Token iron_lex_punctuation(Iron_Lexer *l) {
    uint32_t start_line = l->line;
    uint32_t start_col  = l->col;
    size_t   start_pos  = l->pos;

    char c = iron_advance_char(l);

    switch (c) {
        case '+':
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_PLUS_ASSIGN, NULL,
                                       start_line, start_col, 2);
            }
            return iron_make_token(l, IRON_TOK_PLUS, NULL,
                                   start_line, start_col, 1);

        case '-':
            if (iron_peek_char(l) == '>') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_ARROW, NULL,
                                       start_line, start_col, 2);
            }
            if (iron_peek_char(l) == '-') {
                /* `--` line comment (transitional spelling of `//`). */
                return iron_lex_line_comment(l, start_line, start_col,
                                             start_pos, IRON_COMMENT_DASH);
            }
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_MINUS_ASSIGN, NULL,
                                       start_line, start_col, 2);
            }
            return iron_make_token(l, IRON_TOK_MINUS, NULL,
                                   start_line, start_col, 1);

        case '*':
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_STAR_ASSIGN, NULL,
                                       start_line, start_col, 2);
            }
            return iron_make_token(l, IRON_TOK_STAR, NULL,
                                   start_line, start_col, 1);

        case '/':
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_SLASH_ASSIGN, NULL,
                                       start_line, start_col, 2);
            }
            /* Phase 3 NAV-14: `///` triple-slash doc-comment line. Consume
             * the next two slashes, collect the body to EOL (not consuming
             * the newline), strip one leading space if present, arena-intern
             * as the token value. Cap body at 8192 bytes (T-03-01); truncate
             * and emit a NOTE-level diagnostic if the user exceeds it. The
             * newline itself is consumed by the top-level loop and emitted
             * as IRON_TOK_NEWLINE in the normal flow. `///` is the
             * transitional spelling of a `//` documentation line. */
            if (iron_peek_char(l) == '/' && iron_peek_next(l) == '/') {
                iron_advance_char(l); /* consume 2nd '/' */
                iron_advance_char(l); /* consume 3rd '/' */
                /* Optional single leading space: `/// foo` -> "foo". */
                if (iron_peek_char(l) == ' ') {
                    iron_advance_char(l);
                }
                size_t body_start = l->pos;
                while (l->pos < l->src_len && l->src[l->pos] != '\n') {
                    l->pos++;
                    l->col++;
                }
                size_t body_len = l->pos - body_start;
                /* Trailing whitespace and '\r' are not part of the text,
                 * as for a `//` comment (a `///` line migrated to `//` must
                 * keep its documentation text). */
                while (body_len > 0 && (l->src[body_start + body_len - 1] == ' ' ||
                                        l->src[body_start + body_len - 1] == '\t' ||
                                        l->src[body_start + body_len - 1] == '\r')) {
                    body_len--;
                }
                /* T-03-01: cap at 8192 bytes. If user wrote a pathological
                 * line, truncate and emit a NOTE. */
                bool truncated = false;
                if (body_len > 8192) {
                    body_len = 8192;
                    truncated = true;
                }
                const char *body = iron_arena_strdup(l->arena,
                                                      &l->src[body_start],
                                                      body_len);
                if (!body) body = "";
                if (truncated) {
                    Iron_Span span = iron_span_make(l->filename,
                                                     start_line, start_col,
                                                     l->line, l->col);
                    iron_diag_emit(l->diags, l->arena, IRON_DIAG_NOTE,
                                   IRON_WARN_DOC_COMMENT_TRUNCATED, span,
                                   "doc comment truncated to 8 KB",
                                   NULL);
                }
                Iron_Token dt = iron_make_token(l, IRON_TOK_DOC_COMMENT, body,
                                                start_line, start_col,
                                                (uint32_t)(l->pos - start_pos));
                dt.comment = (uint8_t)(IRON_COMMENT_PRESENT | IRON_COMMENT_TRIPLE);
                if (iron_comment_is_own_line(l, start_pos))
                    dt.comment |= IRON_COMMENT_OWN_LINE;
                return dt;
            }
            if (iron_peek_char(l) == '/') {
                /* `//` line comment. */
                return iron_lex_line_comment(l, start_line, start_col,
                                             start_pos, 0);
            }
            return iron_make_token(l, IRON_TOK_SLASH, NULL,
                                   start_line, start_col, 1);

        case '%':
            return iron_make_token(l, IRON_TOK_PERCENT, NULL,
                                   start_line, start_col, 1);

        case '=':
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_EQUALS, NULL,
                                       start_line, start_col, 2);
            }
            return iron_make_token(l, IRON_TOK_ASSIGN, NULL,
                                   start_line, start_col, 1);

        case '!':
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_NOT_EQUALS, NULL,
                                       start_line, start_col, 2);
            }
            /* Bare '!' is not valid Iron: logical negation is `not`. */
            return iron_lex_c_operator(l, IRON_TOK_NOT, "!", "not",
                                       start_line, start_col, 1);

        case '<':
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_LESS_EQ, NULL,
                                       start_line, start_col, 2);
            }
            if (iron_peek_char(l) == '<') {
                iron_advance_char(l); /* consume second '<' */
                if (iron_peek_char(l) == '=') {
                    iron_advance_char(l); /* consume '=' */
                    return iron_make_token(l, IRON_TOK_SHL_ASSIGN, NULL,
                                           start_line, start_col, 3);
                }
                return iron_make_token(l, IRON_TOK_SHL, NULL,
                                       start_line, start_col, 2);
            }
            return iron_make_token(l, IRON_TOK_LESS, NULL,
                                   start_line, start_col, 1);

        case '>':
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_GREATER_EQ, NULL,
                                       start_line, start_col, 2);
            }
            if (iron_peek_char(l) == '>') {
                iron_advance_char(l); /* consume second '>' */
                if (iron_peek_char(l) == '=') {
                    iron_advance_char(l); /* consume '=' */
                    return iron_make_token(l, IRON_TOK_SHR_ASSIGN, NULL,
                                           start_line, start_col, 3);
                }
                return iron_make_token(l, IRON_TOK_SHR, NULL,
                                       start_line, start_col, 2);
            }
            return iron_make_token(l, IRON_TOK_GREATER, NULL,
                                   start_line, start_col, 1);

        case '&':
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_AMP_ASSIGN, NULL,
                                       start_line, start_col, 2);
            }
            if (iron_peek_char(l) == '&') {
                iron_advance_char(l);
                return iron_lex_c_operator(l, IRON_TOK_AND, "&&", "and",
                                           start_line, start_col, 2);
            }
            return iron_make_token(l, IRON_TOK_AMP, NULL,
                                   start_line, start_col, 1);

        case '|':
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_PIPE_ASSIGN, NULL,
                                       start_line, start_col, 2);
            }
            if (iron_peek_char(l) == '|') {
                iron_advance_char(l);
                return iron_lex_c_operator(l, IRON_TOK_OR, "||", "or",
                                           start_line, start_col, 2);
            }
            return iron_make_token(l, IRON_TOK_PIPE, NULL,
                                   start_line, start_col, 1);

        case '^':
            if (iron_peek_char(l) == '=') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_CARET_ASSIGN, NULL,
                                       start_line, start_col, 2);
            }
            return iron_make_token(l, IRON_TOK_CARET, NULL,
                                   start_line, start_col, 1);

        case '~':
            return iron_make_token(l, IRON_TOK_TILDE, NULL,
                                   start_line, start_col, 1);

        case '.':
            if (iron_peek_char(l) == '.') {
                iron_advance_char(l);
                return iron_make_token(l, IRON_TOK_DOTDOT, NULL,
                                       start_line, start_col, 2);
            }
            return iron_make_token(l, IRON_TOK_DOT, NULL,
                                   start_line, start_col, 1);

        case ',':
            return iron_make_token(l, IRON_TOK_COMMA, NULL,
                                   start_line, start_col, 1);
        case ':':
            return iron_make_token(l, IRON_TOK_COLON, NULL,
                                   start_line, start_col, 1);
        case '?':
            return iron_make_token(l, IRON_TOK_QUESTION, NULL,
                                   start_line, start_col, 1);
        case '@':
            return iron_make_token(l, IRON_TOK_AT, NULL,
                                   start_line, start_col, 1);
        case '(':
            return iron_make_token(l, IRON_TOK_LPAREN, NULL,
                                   start_line, start_col, 1);
        case ')':
            return iron_make_token(l, IRON_TOK_RPAREN, NULL,
                                   start_line, start_col, 1);
        case '[':
            return iron_make_token(l, IRON_TOK_LBRACKET, NULL,
                                   start_line, start_col, 1);
        case ']':
            return iron_make_token(l, IRON_TOK_RBRACKET, NULL,
                                   start_line, start_col, 1);
        case '{':
            return iron_make_token(l, IRON_TOK_LBRACE, NULL,
                                   start_line, start_col, 1);
        case '}':
            return iron_make_token(l, IRON_TOK_RBRACE, NULL,
                                   start_line, start_col, 1);
        case ';':
            return iron_make_token(l, IRON_TOK_SEMICOLON, NULL,
                                   start_line, start_col, 1);

        default: {
            /* Unrecognized character — emit E0002 and return ERROR token. */
            char msg[64];
            /* A whole UTF-8 sequence is one character: one diagnostic for
             * it, not one per byte (three for an `é` typed in code, which an
             * editor then shows stacked on the same character). */
            unsigned char lead = (unsigned char)c;
            size_t need = lead >= 0xF0 && lead <= 0xF4 ? 3
                        : lead >= 0xE0 && lead <= 0xEF ? 2
                        : lead >= 0xC2 && lead <= 0xDF ? 1 : 0;
            bool whole = need > 0 && l->pos + need <= l->src_len;
            for (size_t k = 0; whole && k < need; k++)
                if (((unsigned char)l->src[l->pos + k] & 0xC0) != 0x80) whole = false;
            if (whole) {
                uint32_t cp = lead & (need == 1 ? 0x1F : need == 2 ? 0x0F : 0x07);
                for (size_t k = 0; k < need; k++)
                    cp = (cp << 6) | ((unsigned char)l->src[l->pos + k] & 0x3F);
                snprintf(msg, sizeof(msg), "invalid character '%.*s' (U+%04X)",
                         (int)(need + 1), l->src + start_pos, (unsigned)cp);
                for (size_t k = 0; k < need; k++) iron_advance_char(l);
            } else if (c >= 32 && c < 127) {
                snprintf(msg, sizeof(msg), "invalid character '%c'", c);
            } else {
                snprintf(msg, sizeof(msg), "invalid character (0x%02x)", (unsigned char)c);
            }
            const char *arena_msg = iron_arena_strdup(l->arena, msg, strlen(msg));
            /* HARD-09 REPLACE (CR-01, lexer.c:iron_lex_punctuation invalid char msg):
             * fall back to a static message on OOM so lexing stays fallible. */
            if (!arena_msg) arena_msg = "invalid character";
            /* end_col is inclusive: the last byte of the character */
            Iron_Span span = iron_span_make(l->filename, start_line, start_col,
                                             start_line,
                                             start_col + (uint32_t)(l->pos - start_pos) - 1);
            iron_diag_emit(l->diags, l->arena, IRON_DIAG_ERROR,
                           IRON_ERR_INVALID_CHAR, span, arena_msg, NULL);
            return iron_make_token(l, IRON_TOK_ERROR, NULL,
                                   start_line, start_col,
                                   (uint32_t)(l->pos - start_pos));
        }
    }
}

/* ── Main lex loop ───────────────────────────────────────────────────────── */

/* What a byte can start, for iron_lex_imports: a word (1), a number (2), or
 * something that is looked at (3: a line break, a quote, `-`, `/` and what is
 * not ASCII). An operator (0) holds none of these inside. */
enum { BYTE_OTHER = 0, BYTE_WORD = 1, BYTE_DIGIT = 2 };
static const unsigned char k_byte[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 3,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 0, 0, 0, 0, 0, 0,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
};
static inline int byte_kind(char c) { return k_byte[(unsigned char)c]; }
static inline bool word_start(char c) { return byte_kind(c) == BYTE_WORD; }
static inline bool word_char(char c) { return (unsigned)(byte_kind(c) - 1) < 2u; }

/* See lexer.h. The loop of iron_lex_all without its tokens: whatever can
 * hold a quote, a comment or a word inside goes through the function that
 * lexes it there. No operator does, so those are passed byte by byte. */
const char **iron_lex_imports(Iron_Lexer *l) {
    const char **names = NULL;
    const char *src = l->src;
    size_t len = l->src_len;
    while (l->pos < len) {
        size_t at = l->pos;
        int kind = byte_kind(src[at]);
        while (kind == BYTE_OTHER && ++at < len) kind = byte_kind(src[at]);
        l->pos = at;
        if (at >= len) break;
        char c = src[at];
        if (kind == BYTE_WORD) {
            size_t end = at + 1;
            while (end < len && word_char(src[end])) end++;
            l->pos = end;
            if (c != 'i' || end - at != 6 || memcmp(src + at, "import", 6) != 0) continue;
            iron_skip_whitespace(l);
            /* The next word is looked at again: it may be `import` itself. */
            size_t next = l->pos, stop = next;
            if (next >= len || !word_start(src[next])) continue;
            while (stop < len && word_char(src[stop])) stop++;
            const char *name = iron_arena_strdup(l->arena, src + next, stop - next);
            if (name && strcmp(name, "_") != 0 && keyword_lookup(name) == IRON_TOK_IDENTIFIER)
                arrput(names, name);
        } else if (c == '\n') {
            l->pos++;
            l->line++;
            l->phys_line++;
        } else if (c == '"') {
            (void)iron_lex_string(l);
        } else if (kind == BYTE_DIGIT) {
            size_t end = at + 1;
            while (end < len && byte_kind(src[end]) == BYTE_DIGIT) end++;
            if (end < len && (word_char(src[end]) || src[end] == '.')) (void)iron_lex_number(l);
            else l->pos = end;
        } else if ((c == '-' || c == '/') && at + 1 < len && src[at + 1] == c) {
            /* A comment, a documentation comment or a directive: to the end
             * of the line, which is the next token either way. */
            (void)iron_lex_comment_marker(l, at + 2);
            const char *nl = memchr(src + at, '\n', len - at);
            l->pos = nl ? (size_t)(nl - src) : len;
        } else if ((unsigned char)c >= 0x80) {
            iron_skip_whitespace(l);   /* a byte-order mark */
            if (l->pos == at) (void)iron_lex_punctuation(l);
        } else {
            l->pos++;
        }
    }
    return names;
}

Iron_Token *iron_lex_all(Iron_Lexer *l) {
    Iron_Token *tokens = NULL; /* stb_ds array */

    for (;;) {
        /* HARD-05: cooperative cancellation poll at top of tokenization loop.
         * Cadence: every iteration — atomic_load with NULL check is ~1ns and
         * measured overhead is negligible. On observation emit a single
         * NOTE-level IRON_ERR_CANCELLED and return partial tokens. Ensures
         * an EOF is appended so downstream callers (parser) see a valid
         * terminator rather than running off the end of the array. */
        if (iron_cancel_requested(l->cancel_flag)) {
            iron_diag_emit(l->diags, l->arena, IRON_DIAG_NOTE,
                           IRON_ERR_CANCELLED,
                           iron_span_make(l->filename, l->line, l->col,
                                          l->line, l->col),
                           "compilation cancelled", NULL);
            Iron_Token eof = iron_make_token(l, IRON_TOK_EOF, NULL,
                                              l->line, l->col, 0);
            arrput(tokens, eof);
            break;
        }

        iron_skip_whitespace(l);

        char c = iron_peek_char(l);

        /* EOF */
        if (c == '\0') {
            Iron_Token eof = iron_make_token(l, IRON_TOK_EOF, NULL,
                                              l->line, l->col, 0);
            arrput(tokens, eof);
            break;
        }

        /* Newline */
        if (c == '\n') {
            uint32_t nl_line = l->line;
            uint32_t nl_col  = l->col;
            l->pos++;
            l->line++;
            l->phys_line++;
            l->col = 1;
            Iron_Token nl = iron_make_token(l, IRON_TOK_NEWLINE, NULL,
                                             nl_line, nl_col, 1);
            nl.offset = (uint32_t)(l->pos - 1);
            arrput(tokens, nl);
            continue;
        }

        Iron_Token tok;
        size_t tok_start = l->pos;

        /* String literal */
        if (c == '"') {
            tok = iron_lex_string(l);
        }
        /* Number */
        else if (isdigit((unsigned char)c)) {
            tok = iron_lex_number(l);
        }
        /* Identifier or keyword */
        else if (isalpha((unsigned char)c) || c == '_') {
            tok = iron_lex_identifier(l);
        }
        /* Punctuation / operators */
        else {
            tok = iron_lex_punctuation(l);
        }

        tok.offset = (uint32_t)tok_start;
        arrput(tokens, tok);

        /* After a comment (which returned NEWLINE), we already advanced past
         * the '\n', so just continue normally. */
    }

    return tokens;
}

/* How a token is written in source, for messages ("unexpected ')'"): the
 * keyword or punctuation text, else the kind's name. */
const char *iron_token_spelling(Iron_TokenKind kind) {
    static const struct { Iron_TokenKind kind; const char *text; } punct[] = {
        { IRON_TOK_PLUS, "+" },
        { IRON_TOK_MINUS, "-" },
        { IRON_TOK_STAR, "*" },
        { IRON_TOK_SLASH, "/" },
        { IRON_TOK_PERCENT, "%" },
        { IRON_TOK_ASSIGN, "=" },
        { IRON_TOK_EQUALS, "==" },
        { IRON_TOK_NOT_EQUALS, "!=" },
        { IRON_TOK_LESS, "<" },
        { IRON_TOK_GREATER, ">" },
        { IRON_TOK_LESS_EQ, "<=" },
        { IRON_TOK_GREATER_EQ, ">=" },
        { IRON_TOK_DOT, "." },
        { IRON_TOK_DOTDOT, ".." },
        { IRON_TOK_COMMA, "," },
        { IRON_TOK_COLON, ":" },
        { IRON_TOK_ARROW, "->" },
        { IRON_TOK_QUESTION, "?" },
        { IRON_TOK_PLUS_ASSIGN, "+=" },
        { IRON_TOK_MINUS_ASSIGN, "-=" },
        { IRON_TOK_STAR_ASSIGN, "*=" },
        { IRON_TOK_SLASH_ASSIGN, "/=" },
        { IRON_TOK_SHL, "<<" },
        { IRON_TOK_SHR, ">>" },
        { IRON_TOK_AMP, "&" },
        { IRON_TOK_PIPE, "|" },
        { IRON_TOK_CARET, "^" },
        { IRON_TOK_TILDE, "~" },
        { IRON_TOK_SHL_ASSIGN, "<<=" },
        { IRON_TOK_SHR_ASSIGN, ">>=" },
        { IRON_TOK_AMP_ASSIGN, "&=" },
        { IRON_TOK_PIPE_ASSIGN, "|=" },
        { IRON_TOK_CARET_ASSIGN, "^=" },
        { IRON_TOK_LPAREN, "(" },
        { IRON_TOK_RPAREN, ")" },
        { IRON_TOK_LBRACKET, "[" },
        { IRON_TOK_RBRACKET, "]" },
        { IRON_TOK_LBRACE, "{" },
        { IRON_TOK_RBRACE, "}" },
        { IRON_TOK_SEMICOLON, ";" },
        { IRON_TOK_AT, "@" },
        { IRON_TOK_NEWLINE, "\n" },
    };
    for (int i = 0; i < KW_TABLE_SIZE; i++)
        if (kw_table[i].kind == kind) return kw_table[i].name;
    for (size_t i = 0; i < sizeof(punct) / sizeof(punct[0]); i++)
        if (punct[i].kind == kind) return punct[i].text;
    /* Diagnostics quote these ("unexpected token '...'"): say what the
     * token is, not its enumerator name. */
    switch ((int)kind) {
    case IRON_TOK_INTEGER:       return "integer literal";
    case IRON_TOK_FLOAT:         return "float literal";
    case IRON_TOK_STRING:
    case IRON_TOK_INTERP_STRING: return "string literal";
    case IRON_TOK_EOF:           return "end of file";
    case IRON_TOK_ERROR:         return "invalid token";
    case IRON_TOK_IDENTIFIER:    return "identifier";
    case IRON_TOK_WILDCARD:      return "_";
    case IRON_TOK_DOC_COMMENT:   return "doc comment";
    default:                     break;
    }
    return iron_token_kind_str(kind);
}

bool iron_token_is_keyword(Iron_TokenKind kind) {
    for (int i = 0; i < KW_TABLE_SIZE; i++)
        if (kw_table[i].kind == kind) return true;
    return false;
}
