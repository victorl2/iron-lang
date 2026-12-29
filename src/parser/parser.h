#ifndef IRON_PARSER_H
#define IRON_PARSER_H

#include "parser/ast.h"
#include "lexer/lexer.h"
#include "analyzer/analyzer.h" /* IronAnalysisMode — HARD-02 */

#include <stdatomic.h>
#include <stdbool.h>

/* ── Parser state ────────────────────────────────────────────────────────── */

typedef struct {
    Iron_Token         *tokens;       /* token array from iron_lex_all */
    int                 token_count;
    int                 pos;          /* current cursor position */
    Iron_Arena         *arena;
    Iron_DiagList      *diags;
    const char         *filename;
    const char         *source;       /* original source text for diagnostics */
    bool                in_error_recovery;
    bool                stmt_errored; /* the statement being parsed reported an error */
    /* BREAK gate -- default false; flip true after codemod sweep */
    bool                v3_strict_mode;
    IronAnalysisMode    mode;         /* HARD-02: gate cascade-suppression on LSP mode */
    const _Atomic bool *cancel_flag;  /* HARD-05: NULL means never cancel */
    int                 recur_depth;  /* HARD-08: current recursion depth */
    /* Stdlib carve-out: line number where the user's source begins. Set
     * by the build/check pipelines after all stdlib prepends complete;
     * copied into Iron_Program at parse exit and consulted by the
     * resolver to treat decls with span.line below this value as stdlib
     * (implicitly pub). For single-file user code with no stdlib
     * prepend, leave at 0 (no real source line satisfies the carve-out
     * condition). */
    int                 user_source_start_line;
    /* Set when the parser reads text the compiler printed from an AST it
     * already parsed (generic instances): the
     * `//iron:` hint warnings were reported on the original. */
    bool                quiet_hints;
    /* The text is an instance of a generic object or function, printed by
     * the compiler: the accessors of its `pub` fields are made here even
     * when the template is of a library stub (see iron_parse_object_decl). */
    bool                generic_instance;
    /* The tokens are compiler-generated source (reflection expansion):
     * method calls and field accesses are marked is_generated, which
     * allows the generated-code forms. An interface default copied into an
     * implementor is marked the same way by iron_ast_clone. */
    bool                generated;
    /* Note the text of every top-level declaration (parser/decl_text.h). */
    bool                want_text;
} Iron_Parser;

/* ── API ─────────────────────────────────────────────────────────────────── */

/* Create a parser. tokens must have IRON_TOK_EOF as its last element.
 * token_count includes the EOF token.
 * The parser is initialised with mode = IRON_ANALYSIS_MODE_CLI; callers that
 * need LSP semantics must call iron_parser_set_mode() immediately after. */
Iron_Parser iron_parser_create(Iron_Token *tokens, int token_count,
                                const char *source, const char *filename,
                                Iron_Arena *arena, Iron_DiagList *diags);

/* HARD-02: set the analysis mode on an existing parser. When mode is
 * IRON_ANALYSIS_MODE_LSP the cascade-suppression effect inside iron_emit_diag
 * is disabled so every diagnostic is reported (LSP clients dedupe). */
void iron_parser_set_mode(Iron_Parser *p, IronAnalysisMode mode);

/* HARD-05: attach a caller-owned _Atomic bool *cancel flag. NULL disables
 * polling (the default). When set and observed true at any poll site
 * inside iron_parse (and the static helper walkers it dispatches into),
 * the parser emits a single NOTE-level IRON_ERR_CANCELLED and unwinds at
 * the next safepoint. */
void iron_parser_set_cancel_flag(Iron_Parser *p, const _Atomic bool *flag);

/* Parse the full token stream and return an Iron_Program node.
 * Never returns NULL — uses ErrorNode on failures. */
Iron_Node *iron_parse(Iron_Parser *p);

#endif /* IRON_PARSER_H */
