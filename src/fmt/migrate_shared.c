#include "fmt/migrate.h"
#include "lexer/lexer.h"
#include "util/strbuf.h"
#include "vendor/stb_ds.h"

#include <string.h>

typedef struct { size_t start, end; } Range;

typedef struct {
    Range *expressions;
    Range *quoted_literals;
} Interpolations;

static void record_interpolation(void *context, size_t start, size_t end, bool quoted_literal) {
    Interpolations *parts = context;
    Range range = { start, end };
    if (quoted_literal) arrput(parts->quoted_literals, range);
    else arrput(parts->expressions, range);
}

typedef struct {
    Iron_Arena *arena;
    const char *filename;
    Iron_StrBuf out;
    bool rename_names;
    bool renamed, collision;
} Rewrite;

/* Newlines, including comment-carrying ones, are trivia between these tokens.
 * Keep their bytes in the output even when removing the rc in weak rc. */
static bool trivia(Iron_TokenKind k) {
    return k == IRON_TOK_NEWLINE || k == IRON_TOK_DOC_COMMENT;
}

/* Compact trivia out of a token vector without moving the source offsets. */
static int significant(Iron_Token *t) {
    int n = 0;
    for (ptrdiff_t i = 0; i < arrlen(t); i++)
        if (!trivia(t[i].kind)) t[n++] = t[i];
    return n;
}

static void declarations(Iron_Token *t, int n, bool globals_only, IronSharedNames *names) {
    int braces = 0, parens = 0;
    bool global_tuple = false;
    for (int i = 0; i + 1 < n; i++) {
        Iron_TokenKind k = t[i].kind;
        if (k == IRON_TOK_LBRACE) braces++;
        if (k == IRON_TOK_RBRACE) braces--;
        if (k == IRON_TOK_LPAREN) {
            if (parens == 0 && braces == 0 && i && t[i - 1].kind == IRON_TOK_VAL)
                global_tuple = true;
            parens++;
        }
        if (k == IRON_TOK_RPAREN && --parens == 0) global_tuple = false;
        if (k != IRON_TOK_SHARED || i == 0) continue;
        Iron_TokenKind prev = t[i - 1].kind;
        if (prev == IRON_TOK_FUNC) {
            if (braces) names->method = true;
            else names->function = true;
        } else if (prev == IRON_TOK_DOT && i >= 3 && t[i - 3].kind == IRON_TOK_FUNC) {
            names->method = true;
        } else if (braces && (prev == IRON_TOK_VAL || prev == IRON_TOK_VAR) &&
                   t[i + 1].kind == IRON_TOK_COLON && i + 2 < n && t[i + 2].kind == IRON_TOK_FUNC) {
            /* A call to a function stored in a field also looks like .shared(). */
            names->method = true;
            if (!globals_only) names->binding = true;
        } else if ((!globals_only || global_tuple || (!braces && !parens)) &&
                   (prev == IRON_TOK_VAL || prev == IRON_TOK_VAR || prev == IRON_TOK_FOR ||
                    t[i + 1].kind == IRON_TOK_COLON || t[i + 1].kind == IRON_TOK_IN ||
                    ((prev == IRON_TOK_LPAREN || prev == IRON_TOK_COMMA) &&
                     (t[i + 1].kind == IRON_TOK_COMMA || t[i + 1].kind == IRON_TOK_RPAREN)))) {
            names->binding = true;
        }
    }
}

void iron_collect_shared_names(const char *source, const char *filename, Iron_Arena *arena,
                               IronSharedNames *names) {
    if (!strstr(source, "shared")) return;
    Iron_DiagList d = iron_diaglist_create();
    Iron_Lexer lx = iron_lexer_create(source, filename, arena, &d);
    Iron_Token *t = iron_lex_all(&lx);
    declarations(t, significant(t), true, names);
    arrfree(t);
    iron_diaglist_free(&d);
}

static bool shared_name(const Iron_Token *t, int i, IronSharedNames names) {
    Iron_TokenKind prev = i ? t[i - 1].kind : IRON_TOK_EOF;
    Iron_TokenKind next = t[i + 1].kind;
    if (prev == IRON_TOK_DOT) return next != IRON_TOK_LPAREN || names.method;
    if (prev == IRON_TOK_FUNC || prev == IRON_TOK_VAR || prev == IRON_TOK_VAL) return true;
    if (prev == IRON_TOK_COLON || prev == IRON_TOK_ARROW) return false;
    if (next == IRON_TOK_LBRACKET) return names.binding || names.function;
    if (next == IRON_TOK_STAR) return names.binding;
    if (next == IRON_TOK_LPAREN) return names.binding || names.function;
    if ((names.binding || names.function) && t[i + 1].line > t[i].line) return true;
    /* These slots require a name even if its declaration lives outside
     * the selected files. Otherwise leave prefix expressions such as
     * shared self and shared (make()) intact on a second migration. */
    if (next == IRON_TOK_COLON || next == IRON_TOK_DOT || next == IRON_TOK_ASSIGN ||
        next == IRON_TOK_COMMA || next == IRON_TOK_RPAREN || next == IRON_TOK_RBRACKET ||
        next == IRON_TOK_RBRACE || next == IRON_TOK_EOF) return true;
    if (next == IRON_TOK_IDENTIFIER || next == IRON_TOK_SHARED || next == IRON_TOK_WEAK ||
        next == IRON_TOK_RC || next == IRON_TOK_SELF || next == IRON_TOK_FUNC) return false;
    return names.binding || names.function;
}

static bool rewrite(Rewrite *r, const char *src, const char *lex_src, size_t len, IronSharedNames names,
                    unsigned depth) {
    if (depth > 64) return false;
    Iron_DiagList d = iron_diaglist_create();
    Iron_Lexer lx = iron_lexer_create(lex_src, r->filename, r->arena, &d);
    Interpolations parts = {0};
    lx.on_interpolation = record_interpolation;
    lx.interpolation_context = &parts;
    Iron_Token *t = iron_lex_all(&lx);
    bool ok = !d.error_count;
    iron_diaglist_free(&d);
    /* Re-lex the old backslash-quoted nested string syntax with ordinary
     * quotes. Padding the delimiters preserves byte offsets into src. */
    if (parts.quoted_literals) {
        char *normalized = iron_arena_strdup(r->arena, lex_src, len);
        if (normalized) {
            for (ptrdiff_t i = 0; i < arrlen(parts.quoted_literals); i++) {
                Range q = parts.quoted_literals[i];
                normalized[q.start] = ' ';
                normalized[q.end - 2] = '"';
                normalized[q.end - 1] = ' ';
            }
            lex_src = normalized;
        } else ok = false;
    }
    int n = significant(t);
    if (r->rename_names) declarations(t, n, false, &names);
    size_t at = 0;
    ptrdiff_t range = 0;
    for (int i = 0; ok && i + 1 < n; i++) {
        Iron_TokenKind k = t[i].kind;
        Iron_TokenKind prev = i ? t[i - 1].kind : IRON_TOK_EOF;
        Iron_TokenKind next = t[i + 1].kind;
        size_t start = t[i].offset, end = start + t[i].len;
        const char *with = NULL;
        if (k == IRON_TOK_RC) {
            with = prev == IRON_TOK_WEAK ? "" : "shared";
            if (prev == IRON_TOK_WEAK)
                while (start > at && (src[start - 1] == ' ' || src[start - 1] == '\t')) start--;
        } else if (k == IRON_TOK_IDENTIFIER) {
            if (prev == IRON_TOK_DOT && next == IRON_TOK_LPAREN) {
                if (!strcmp(t[i].value, "downgrade")) with = "weak";
                if (!strcmp(t[i].value, "upgrade")) with = "shared";
            }
            if (!strcmp(t[i].value, "shared_")) r->collision = true;
        } else if (k == IRON_TOK_SHARED && r->rename_names &&
                   shared_name(t, i, names)) {
            with = "shared_";
            r->renamed = true;
        } else if (k == IRON_TOK_INTERP_STRING) {
            while (range < arrlen(parts.expressions) && parts.expressions[range].end < end) {
                Range expr = parts.expressions[range++];
                iron_strbuf_append(&r->out, src + at, expr.start - at);
                size_t bytes = expr.end - expr.start;
                const char *inner = iron_arena_strdup(r->arena, lex_src + expr.start, bytes);
                ok = inner && rewrite(r, src + expr.start, inner, bytes, names, depth + 1);
                at = expr.end;
                if (!ok) break;
            }
        }
        if (with) {
            iron_strbuf_append(&r->out, src + at, start - at);
            iron_strbuf_append(&r->out, with, strlen(with));
            at = end;
        }
    }
    if (ok) iron_strbuf_append(&r->out, src + at, len - at);
    arrfree(parts.expressions);
    arrfree(parts.quoted_literals);
    arrfree(t);
    return ok;
}

IronMigrateResult iron_migrate_shared(const char *source, size_t len, const char *filename,
                                      Iron_Arena *arena, const IronSharedNames *names) {
    IronMigrateResult result = { .text = source, .len = len };
    if (strlen(source) != len) {
        result.error = "the file contains a NUL byte";
        return result;
    }
    if (!strstr(source, "rc") && !strstr(source, "grade") &&
        !(names && strstr(source, "shared"))) {
        result.ok = true;
        return result;
    }
    Rewrite r = { .arena = arena, .filename = filename, .rename_names = names != NULL,
                  .out = iron_strbuf_create(len + 32) };
    IronSharedNames visible = names ? *names : (IronSharedNames){0};
    if (!r.out.data || !rewrite(&r, source, source, len, visible, 0) || !r.out.data) {
        result.error = "could not tokenize the source";
    } else if (r.renamed && r.collision) {
        result.error = "shared_ is already used in this file";
    } else {
        const char *out = iron_strbuf_get(&r.out);
        result.changed = r.out.len != len || memcmp(source, out, len) != 0;
        if (result.changed) {
            result.text = iron_arena_strdup(arena, out, r.out.len);
            result.len = r.out.len;
        }
        result.ok = result.text != NULL;
    }
    iron_strbuf_free(&r.out);
    return result;
}
