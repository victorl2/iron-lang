/* Phase 5 Plan 05-01 (D-01, FMT-01): single library entry for Iron
 * source formatting. Both `iron fmt` CLI and the LSP facade route
 * through here. Mirrors src/cli/fmt.c:50-86 (lex+parse+refuse) but
 * caller-owns-arena per HARD-06. */

#include "analyzer/types.h"
#include "fmt/format.h"
#include "fmt/options.h"
#include "fmt/layout.h"

#include "lexer/lexer.h"
#include "parser/parser.h"
#include "parser/printer.h"
#include "parser/ast.h"
#include "fmt/migrate.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "vendor/stb_ds.h"

#include <string.h>

bool iron_fmt_same_tokens(const Iron_Token *tokens, int count, const char *text,
                          const char *filename, Iron_Arena *arena) {
    Iron_DiagList d = iron_diaglist_create();
    Iron_Lexer    lx = iron_lexer_create(text, filename, arena, &d);
    Iron_Token   *again = iron_lex_all(&lx);
    bool same = d.error_count == 0;
    int i = 0, j = 0, m = (int)arrlen(again);
    while (same) {
        /* Line breaks may change; comments (carried by NEWLINE tokens)
         * may not. */
        while (i < count && tokens[i].kind == IRON_TOK_NEWLINE && tokens[i].comment == 0) i++;
        while (j < m && again[j].kind == IRON_TOK_NEWLINE && again[j].comment == 0) j++;
        if (i >= count || j >= m) { same = i >= count && j >= m; break; }
        const Iron_Token *a = &tokens[i++], *b = &again[j++];
        if (a->kind != b->kind) same = false;
        else if ((a->value == NULL) != (b->value == NULL)) same = false;
        else if (a->value && a->kind == IRON_TOK_DOC_COMMENT) {
            size_t la = strlen(a->value), lb = strlen(b->value);
            while (la > 0 && (a->value[la - 1] == ' ' || a->value[la - 1] == '\t' ||
                              a->value[la - 1] == '\r')) la--;
            while (lb > 0 && (b->value[lb - 1] == ' ' || b->value[lb - 1] == '\t' ||
                              b->value[lb - 1] == '\r')) lb--;
            same = la == lb && memcmp(a->value, b->value, la) == 0;
        } else if (a->value && strcmp(a->value, b->value) != 0) same = false;
    }
    arrfree(again);
    iron_diaglist_free(&d);
    return same;
}

/* Break only a single-line SIMD lane literal. Comments and expressions stay
 * with the user's source. The normal layout pass computes indentation. */
static const char *wrap_simd_literals(const char *source, Iron_Token *tokens, int count,
                                      Iron_Arena *arena) {
    bool imported = false;
    for (int i = 0; i + 1 < count; i++)
        if (tokens[i].kind == IRON_TOK_IMPORT && tokens[i + 1].value &&
            !strcmp(tokens[i + 1].value, "simd")) imported = true;
    if (!imported) return source;
    iron_types_init(arena);

    size_t *breaks = NULL;
    for (int i = 0; i + 2 < count; i++) {
        if (tokens[i].kind != IRON_TOK_IDENTIFIER || tokens[i + 1].kind != IRON_TOK_LPAREN)
            continue;
        const char *name = tokens[i].value;
        if (!name || !strchr("UIF", *name) || !strchr(name, 'x')) continue;
        Iron_Type *v = iron_type_simd_alias(arena, name);
        if (!v || v->simd.lanes <= 16) continue;
        int j = i + 2;
        size_t start = arrlen(breaks);
        unsigned lane = 0;
        while (j < count && lane < v->simd.lanes) {
            if (!(lane % 16)) arrput(breaks, tokens[j].offset);
            if (tokens[j].kind == IRON_TOK_MINUS) j++;
            if (j >= count || (tokens[j].kind != IRON_TOK_INTEGER && tokens[j].kind != IRON_TOK_FLOAT))
                break;
            lane++;
            j++;
            if (j >= count || tokens[j].kind != IRON_TOK_COMMA) break;
            j++;
        }
        if (lane != v->simd.lanes || j >= count || tokens[j].kind != IRON_TOK_RPAREN) {
            if (breaks) arrsetlen(breaks, start);
            continue;
        }
        arrput(breaks, tokens[j].offset);
        i = j;
    }
    if (!arrlen(breaks)) { arrfree(breaks); return source; }
    size_t len = strlen(source), n = arrlen(breaks);
    char *wrapped = iron_arena_alloc(arena, len + n + 1, 1);
    if (!wrapped) { arrfree(breaks); return source; }
    size_t prev = 0, written = 0;
    for (size_t i = 0; i < n; i++) {
        size_t part = breaks[i] - prev;
        memcpy(wrapped + written, source + prev, part);
        written += part;
        wrapped[written++] = '\n';
        prev = breaks[i];
    }
    memcpy(wrapped + written, source + prev, len - prev + 1);
    arrfree(breaks);
    return wrapped;
}

IronFmtResult iron_format_source(const char           *source,
                                 const char           *filename,
                                 const IronFmtOptions *opts,
                                 Iron_Arena           *arena,
                                 Iron_DiagList        *diags) {
    IronFmtResult out;
    out.formatted     = "";
    out.formatted_len = 0;
    out.ok            = false;
    out.error_count   = 0;

    /* Defensive: caller-owns contract. Bad inputs return ok=false. */
    if (!source || !arena || !diags) return out;

    IronFmtOptions effective = opts ? *opts : iron_fmt_options_default();

    /* 1. Lex */
    Iron_Lexer  lexer  = iron_lexer_create(source, filename, arena, diags);
    Iron_Token *tokens = iron_lex_all(&lexer);

    if (diags->error_count > 0) {
        arrfree(tokens);
        out.error_count = diags->error_count;
        return out;   /* REFUSE (D-03) */
    }

    /* 2. Parse */
    int         token_count = (int)arrlen(tokens);
    Iron_Parser parser      = iron_parser_create(tokens, token_count,
                                                 source, filename,
                                                 arena, diags);
    (void)iron_parse(&parser);

    if (diags->error_count > 0) {
        arrfree(tokens);
        out.error_count = diags->error_count;
        return out;   /* REFUSE (D-03) */
    }

    IronMigrateResult spelling = iron_migrate_shared(source, strlen(source), filename, arena, NULL);
    if (!spelling.ok) {
        arrfree(tokens);
        return out;
    }
    if (spelling.changed) {
        source = spelling.text;
        arrfree(tokens);
        lexer = iron_lexer_create(source, filename, arena, diags);
        tokens = iron_lex_all(&lexer);
        token_count = (int)arrlen(tokens);
    }

    /* 3. Lay out. Only whitespace changes: indentation, trailing blanks
     * and runs of blank lines. Comments and tokens stay as written (the
     * old AST printer dropped comments and lost tuples, escapes, patch
     * members, `extern`, `nocopy` and more). */
    const char *wrapped = wrap_simd_literals(source, tokens, token_count, arena);
    char *formatted = iron_fmt_layout(wrapped, &effective, arena, 0, 0);

    /* 4. The formatted text must lex to the same tokens; anything else is
     * a formatter bug, and the source is left alone. */
    if (formatted && !iron_fmt_same_tokens(tokens, token_count, formatted,
                                           filename, arena)) {
        iron_diag_emit(diags, arena, IRON_DIAG_ERROR, 0,
                       iron_span_make(filename, 1, 1, 1, 1),
                       "internal formatter error: formatting would change the "
                       "program, so the file was left as it is",
                       "please report this file");
        arrfree(tokens);
        out.error_count = diags->error_count;
        return out;
    }
    arrfree(tokens);   /* FIX-03 ownership: stb_ds header is heap-owned */

    out.formatted     = formatted ? formatted : "";
    out.formatted_len = formatted ? strlen(formatted) : 0;
    out.ok            = true;
    out.error_count   = 0;
    return out;
}
