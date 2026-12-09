#ifndef IRON_LEXER_H
#define IRON_LEXER_H

#include "util/arena.h"
#include "diagnostics/diagnostics.h"

#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdbool.h>

/* ── Token kinds ─────────────────────────────────────────────────────────── */

typedef enum {
    /* Literals */
    IRON_TOK_INTEGER,
    IRON_TOK_FLOAT,
    IRON_TOK_STRING,
    IRON_TOK_INTERP_STRING,

    /* Keywords (49 total, alphabetical) */
    IRON_TOK_AND,
    IRON_TOK_AWAIT,
    IRON_TOK_BREAK,
    IRON_TOK_COMPTIME,
    IRON_TOK_CONTINUE,
    IRON_TOK_COPY,       /* Phase 16: v4 copy hook keyword (semantics: Phase 24) */
    IRON_TOK_DEFER,
    IRON_TOK_DROP,       /* Phase 16: v4 destructor keyword (semantics: Phase 24) */
    IRON_TOK_ELIF,
    IRON_TOK_ELSE,
    IRON_TOK_ENUM,
    IRON_TOK_EXTENDS,
    IRON_TOK_EXTERN,
    IRON_TOK_FALSE,
    IRON_TOK_FOR,
    IRON_TOK_FREE,
    IRON_TOK_FUNC,
    IRON_TOK_HEAP,
    IRON_TOK_IF,
    IRON_TOK_IMPL,
    IRON_TOK_IMPORT,
    IRON_TOK_IN,
    IRON_TOK_INIT,       /* Phase 85 INIT-03: `init` method modifier for construction. */
    IRON_TOK_INTERFACE,
    IRON_TOK_IS,
    IRON_TOK_LEAK,
    IRON_TOK_MATCH,
    IRON_TOK_MUT,
    IRON_TOK_THREADSAFE,
    IRON_TOK_NOCOPY,     /* Phase 16: v4 nocopy object modifier (semantics: Phase 24) */
    IRON_TOK_NOT,
    IRON_TOK_NULL_KW,
    IRON_TOK_OBJECT,
    IRON_TOK_OR,
    IRON_TOK_PARALLEL,
    IRON_TOK_PATCH,      /* Phase 86 PATCH-01: open-extension block modifier. */
    IRON_TOK_POOL,
    IRON_TOK_PRIVATE,
    IRON_TOK_PUB,
    IRON_TOK_PURE,       /* Phase 84 MUTTIER-03: `pure` method modifier. */
    IRON_TOK_READONLY,   /* Phase 84 MUTTIER-02: `readonly` method modifier. */
    IRON_TOK_RETURN,
    IRON_TOK_SELF,
    IRON_TOK_SHARED,
    IRON_TOK_SPAWN,
    IRON_TOK_STATIC,     /* `static func`: a function of a type, called as Type.f() (#455). */
    IRON_TOK_SUPER,
    IRON_TOK_TRUE,
    IRON_TOK_UNCHECKED,  /* Phase 16: v4 unchecked pointer-regime keyword (semantics: Phase 25) */
    IRON_TOK_VAL,
    IRON_TOK_VAR,
    IRON_TOK_WEAK,       /* Phase 16: v4 weak keyword (semantics: Phase 27) */
    IRON_TOK_WHILE,

    /* Operators */
    IRON_TOK_PLUS,          /* + */
    IRON_TOK_MINUS,         /* - */
    IRON_TOK_STAR,          /* * */
    IRON_TOK_SLASH,         /* / */
    IRON_TOK_PERCENT,       /* % */
    IRON_TOK_ASSIGN,        /* = */
    IRON_TOK_EQUALS,        /* == */
    IRON_TOK_NOT_EQUALS,    /* != */
    IRON_TOK_LESS,          /* < */
    IRON_TOK_GREATER,       /* > */
    IRON_TOK_LESS_EQ,       /* <= */
    IRON_TOK_GREATER_EQ,    /* >= */
    IRON_TOK_DOT,           /* . */
    IRON_TOK_DOTDOT,        /* .. */
    IRON_TOK_COMMA,         /* , */
    IRON_TOK_COLON,         /* : */
    IRON_TOK_ARROW,         /* -> */
    IRON_TOK_QUESTION,      /* ? */
    IRON_TOK_PLUS_ASSIGN,   /* += */
    IRON_TOK_MINUS_ASSIGN,  /* -= */
    IRON_TOK_STAR_ASSIGN,   /* *= */
    IRON_TOK_SLASH_ASSIGN,  /* /= */

    /* Bitwise operators (Phase 59) */
    IRON_TOK_SHL,           /* <<  */
    IRON_TOK_SHR,           /* >>  */
    IRON_TOK_AMP,           /* &   */
    IRON_TOK_PIPE,          /* |   */
    IRON_TOK_CARET,         /* ^   */
    IRON_TOK_TILDE,         /* ~   */
    IRON_TOK_SHL_ASSIGN,    /* <<= */
    IRON_TOK_SHR_ASSIGN,    /* >>= */
    IRON_TOK_AMP_ASSIGN,    /* &=  */
    IRON_TOK_PIPE_ASSIGN,   /* |=  */
    IRON_TOK_CARET_ASSIGN,  /* ^=  */

    /* Delimiters */
    IRON_TOK_LPAREN,        /* ( */
    IRON_TOK_RPAREN,        /* ) */
    IRON_TOK_LBRACKET,      /* [ */
    IRON_TOK_RBRACKET,      /* ] */
    IRON_TOK_LBRACE,        /* { */
    IRON_TOK_RBRACE,        /* } */
    IRON_TOK_SEMICOLON,     /* ; */

    /* Special */
    IRON_TOK_AT,            /* @ */
    IRON_TOK_NEWLINE,
    IRON_TOK_EOF,
    IRON_TOK_ERROR,
    IRON_TOK_IDENTIFIER,
    IRON_TOK_WILDCARD,      /* _ (bare underscore) */

    /* Phase 3 NAV-14: triple-slash `///` doc-comment body. Token value is
     * the arena-interned trimmed body (one leading space stripped). Runs of
     * consecutive DOC_COMMENT tokens are aggregated by the parser onto the
     * following decl's `doc_comment` field. Appended immediately before the
     * COUNT sentinel to preserve the append-only enum invariant. */
    IRON_TOK_DOC_COMMENT,

    /* Sentinel */
    IRON_TOK_COUNT
} Iron_TokenKind;

/* ── Token ───────────────────────────────────────────────────────────────── */

/* A single lexed token.
 * - kind: what type of token this is
 * - value: arena-allocated copy of the token text (NULL for punctuation/delimiters)
 * - line, col: 1-indexed source position of the first character
 * - len: byte length of the token in the source
 * - filename: optional per-token filename override. NULL by default; the
 *   parser falls back to its own filename for span construction. Set by
 *   the lexer's `-- @file: <name>` directive (Phase 93 multi-file fixture
 *   support) so concatenated test sources can carry per-decl source
 *   identity for the resolver's cross-module check.
 * - from_stdlib_prepend: true when the token originates from a synthetic
 *   prepend region introduced by a `-- @file: <name> @line: <n>` marker
 *   whose <name> differs from the lexer's entry filename (2026-07
 *   diagnostics remediation: build.c / check.c wrap each prepended stdlib
 *   file in such a marker). The parser's E0321 standalone-method-form
 *   carve-out keys on this bit instead of the old TU-wide line threshold,
 *   which per-file line numbering made meaningless.
 */
typedef struct {
    Iron_TokenKind  kind;
    const char     *value;  /* NULL for punctuation; arena-copied string for literals/identifiers/keywords */
    uint32_t        line;
    uint32_t        col;
    uint32_t        len;
    /* Byte length of value for string literals, which may hold zero bytes
     * (`\0`, `\x00`, #453); 0 means strlen(value). */
    uint32_t        value_len;
    const char     *filename;  /* NULL = inherit from parser */
    bool            from_stdlib_prepend; /* token lies in a stdlib prepend region */
    /* Comments. Iron has one comment form, `//` to the end of the line
     * (`--` and `///` are still accepted while code migrates; see
     * docs/language_definition.md section 1.2). A line comment never makes
     * a token of its own: it is folded into the NEWLINE token that ends its
     * line, which then carries `comment` flags, the comment text after the
     * two-character marker in `value` (trailing whitespace and '\r'
     * removed, nothing else); its `offset` is that of the marker. A `///`
     * line keeps its IRON_TOK_DOC_COMMENT token
     * (value: the body with one leading space removed), flagged
     * IRON_COMMENT_PRESENT | IRON_COMMENT_TRIPLE. `comment` is 0 on every
     * other token. */
    uint8_t         comment;      /* IRON_COMMENT_* flags */
    uint32_t        offset;       /* byte offset of the token's first
                                   * character in the lexed buffer */
} Iron_Token;

/* Iron_Token.comment flags. */
enum {
    IRON_COMMENT_PRESENT   = 1u << 0, /* the token carries a comment */
    IRON_COMMENT_OWN_LINE  = 1u << 1, /* only whitespace precedes it on its line */
    IRON_COMMENT_DIRECTIVE = 1u << 2, /* `//key:value`: no space after `//`, key
                                       * matches [a-z][a-z0-9_]* and is followed
                                       * directly by ':' */
    IRON_COMMENT_MARKER    = 1u << 3, /* a `@file:` line marker the toolchain
                                       * inserts; never documentation */
    IRON_COMMENT_DASH      = 1u << 4, /* written `--` (transitional spelling) */
    IRON_COMMENT_TRIPLE    = 1u << 5  /* written `///` (transitional spelling) */
};

/* ── Lexer ───────────────────────────────────────────────────────────────── */

typedef struct {
    const char         *src;       /* source text (not owned) */
    size_t              src_len;   /* length in bytes */
    size_t              pos;       /* current byte position */
    uint32_t            line;      /* current 1-indexed LOGICAL line (resettable
                                    * by `-- @file: <name> @line: <n>` markers;
                                    * equals phys_line when no marker diverged it) */
    uint32_t            col;       /* current 1-indexed column */
    const char         *filename;  /* source file name for diagnostics */
    Iron_Arena         *arena;     /* arena for token values and diagnostic messages */
    Iron_DiagList      *diags;     /* diagnostic list to emit errors into */
    const _Atomic bool *cancel_flag; /* HARD-05: NULL means never cancel */

    /* 2026-07 diagnostics remediation (stdlib-prepend line mapping): */
    uint32_t            phys_line;      /* physical 1-indexed line in the buffer;
                                         * never reset by markers. Plain
                                         * `-- @file: <name>` markers (Phase 93
                                         * multi-file harness) resync `line` to
                                         * this value, preserving their original
                                         * TU-wide numbering semantics. */
    const char         *entry_filename; /* filename passed to iron_lexer_create;
                                         * a `@line:`-carrying marker naming this
                                         * exact string re-enters user code
                                         * (from_stdlib_prepend = false). */
    bool                in_stdlib_prepend; /* current region is a synthetic
                                            * stdlib prepend (see Iron_Token) */
    /* Optional source ranges within interpolated strings. For a legacy
     * backslash-quoted nested literal the range includes both delimiters. */
    void (*on_interpolation)(void *context, size_t start, size_t end, bool quoted_literal);
    void *interpolation_context;
    Iron_FileMarkerGate file_markers;   /* which `@file:` comments are file
                                         * markers (diagnostics.h); in user
                                         * source, none */
} Iron_Lexer;

/* ── API ─────────────────────────────────────────────────────────────────── */

/* Create a lexer over `src` (not copied; must outlive the lexer). */
Iron_Lexer iron_lexer_create(const char *src, const char *filename,
                              Iron_Arena *arena, Iron_DiagList *diags);

/* The buffer has a compiler-written prelude above the user's source (the
 * prepended standard library and the marker naming the user's file): the
 * user's part starts on physical line `line`. The file markers before that
 * line are honored; so are, when the source was packed by `iron`
 * (--packed-source), those between its files. Without this call (and
 * outside multi-file test mode) an `@file:` comment is a plain comment. */
void iron_lexer_set_user_start_line(Iron_Lexer *l, uint32_t line);

/* HARD-05: attach a caller-owned _Atomic bool *cancel flag to the lexer.
 * NULL means "never cancel" (the default from iron_lexer_create). When the
 * flag becomes true during iron_lex_all, lexing stops at the next safepoint
 * and emits a single NOTE-level IRON_ERR_CANCELLED diagnostic. */
void iron_lexer_set_cancel_flag(Iron_Lexer *l, const _Atomic bool *flag);

/* 2026-07 diagnostics remediation: seat the lexer's starting position at an
 * arbitrary (line, col) instead of (1, 1). Used by the parser's string-
 * interpolation sub-lexer so expressions inside `"{...}"` carry the span of
 * their position inside the CONTAINING source file rather than line 1 of the
 * re-lexed expression buffer (the old behavior put every runtime deref site
 * inside an interpolation at `<file>:1`). */
void iron_lexer_set_origin(Iron_Lexer *l, uint32_t line, uint32_t col);

/* Lex all tokens from the source. Returns a stb_ds dynamic array of tokens.
 * The final token is always IRON_TOK_EOF.
 * The caller owns the array; call arrfree() when done.
 */
Iron_Token *iron_lex_all(Iron_Lexer *l);

/* Return a human-readable name for the token kind, e.g. "IRON_TOK_VAL". */
const char *iron_token_kind_str(Iron_TokenKind kind);
/* Source spelling of a keyword or punctuation token, for messages. */
const char *iron_token_spelling(Iron_TokenKind kind);

/* True for the reserved words (the keyword table). */
bool iron_token_is_keyword(Iron_TokenKind kind);

/* In an IRON_TOK_INTERP_STRING value, `\{` and `\}` are stored as these
 * marker bytes so they are not mistaken for interpolation delimiters. The
 * parser's interpolation splitter turns them back into braces. */
#define IRON_LEX_LITERAL_LBRACE '\x01'
#define IRON_LEX_LITERAL_RBRACE '\x02'
/* A content byte equal to one of the markers (or to this prefix) is stored
 * after this prefix byte, which never occurs in UTF-8: "\u{1}" is the
 * pair 0xFF 0x01, not a brace. Both decoders drop the prefix. */
#define IRON_LEX_LITERAL_ESC    '\xFF'

#endif /* IRON_LEXER_H */
