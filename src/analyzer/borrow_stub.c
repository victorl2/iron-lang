/* borrow_stub.c — stamps and summaries in library stubs (#965). */
#include "analyzer/borrow_stub.h"

#include "hir/stdlib_origin.h"

#include <stdio.h>
#include <string.h>

static bool is_library_stub(const char *filename) {
    size_t len = filename ? strlen(filename) : 0;
    return len >= 10 && strcmp(filename + len - 10, ".iron-stub") == 0;
}

bool iron_borrow_stub_unreadable(const char *filename) {
    return is_library_stub(filename) &&
           iron_stub_borrow_version(filename) > IRON_STUB_BORROW_VERSION;
}

/* ── Reading ─────────────────────────────────────────────────────────────── */

static const Iron_Directive *decl_directives(const Iron_Node *d, int *count) {
    if (d && d->kind == IRON_NODE_FUNC_DECL) {
        *count = ((const Iron_FuncDecl *)d)->directive_count;
        return ((const Iron_FuncDecl *)d)->directives;
    }
    if (d && d->kind == IRON_NODE_METHOD_DECL) {
        *count = ((const Iron_MethodDecl *)d)->directive_count;
        return ((const Iron_MethodDecl *)d)->directives;
    }
    *count = 0;
    return NULL;
}

/* The text after `stamp` of an `//iron:` directive, or NULL when the
 * directive is another one. */
static const char *stamp_text(const Iron_Directive *d) {
    if (!d->key || strcmp(d->key, "iron") != 0 || !d->value) return NULL;
    const char *v = d->value;
    if (strncmp(v, "stamp", 5) != 0) return NULL;
    if (v[5] != '\0' && v[5] != ' ' && v[5] != '\t') return NULL;
    return v + 5;
}

static bool is_blank(char c) { return c == ' ' || c == '\t'; }

/* `verified`, `vouched` or `unverified`, then ` full` on one that is not
 * `unverified`. */
static bool parse_stamp(const char *text, Iron_BorrowStamp *stamp, bool *full) {
    static const struct { const char *word; Iron_BorrowStamp stamp; } k_words[] = {
        { "verified",   IRON_BORROW_STAMP_VERIFIED },
        { "vouched",    IRON_BORROW_STAMP_VOUCHED },
        { "unverified", IRON_BORROW_STAMP_UNVERIFIED },
    };
    while (is_blank(*text)) text++;
    size_t len = 0;
    while (text[len] && !is_blank(text[len])) len++;
    bool found = false;
    for (size_t i = 0; i < sizeof(k_words) / sizeof(k_words[0]); i++) {
        if (strlen(k_words[i].word) == len && memcmp(text, k_words[i].word, len) == 0) {
            *stamp = k_words[i].stamp;
            found = true;
        }
    }
    if (!found) return false;
    text += len;
    while (is_blank(*text)) text++;
    *full = false;
    if (*text == '\0') return true;
    if (strncmp(text, "full", 4) != 0 || *stamp == IRON_BORROW_STAMP_UNVERIFIED) return false;
    text += 4;
    while (is_blank(*text)) text++;
    if (*text != '\0') return false;
    *full = true;
    return true;
}

bool iron_borrow_stub_stamp(const Iron_Node *decl, Iron_BorrowStamp *stamp, bool *full) {
    if (!decl || !is_library_stub(decl->span.filename)) return false;
    if (iron_borrow_stub_unreadable(decl->span.filename)) return false;
    int count = 0, stated = 0;
    const Iron_Directive *dirs = decl_directives(decl, &count);
    Iron_BorrowStamp found = IRON_BORROW_STAMP_FOREIGN;
    bool found_full = false;
    for (int i = 0; i < count; i++) {
        const char *text = stamp_text(&dirs[i]);
        if (!text || dirs[i].trailing) continue;
        if (!parse_stamp(text, &found, &found_full)) return false;
        stated++;
    }
    if (stated != 1) return false;
    *stamp = found;
    *full = found_full;
    return true;
}

static void stamp_error(Iron_Arena *arena, Iron_DiagList *diags, const Iron_Node *d,
                        uint32_t line, const char *message, const char *hint) {
    Iron_Span span = iron_span_make(d->span.filename, line, 1, line, 1);
    iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_SUMMARY, span,
                   iron_arena_strdup(arena, message, strlen(message)), hint);
}

void iron_borrow_stub_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    if (!program) return;
    int total = program->decl_count + program->prelude_decl_count;
    const char *warned[16];
    int warned_count = 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d) continue;
        const char *file = d->span.filename;
        if (iron_borrow_stub_unreadable(file)) {
            bool seen = false;
            for (int w = 0; w < warned_count; w++)
                if (strcmp(warned[w], file) == 0) seen = true;
            if (!seen) {
                if (warned_count < 16) warned[warned_count++] = file;
                char msg[512];
                snprintf(msg, sizeof(msg),
                         "`%s` states borrow format %d and this compiler reads up to %d: "
                         "the stamps and summaries of the library are not used",
                         file, iron_stub_borrow_version(file), IRON_STUB_BORROW_VERSION);
                Iron_Span span = iron_span_make(file, 1, 1, 1, 1);
                iron_diag_emit(diags, arena, IRON_DIAG_WARNING, IRON_WARN_UNKNOWN_IRON_HINT,
                               span, iron_arena_strdup(arena, msg, strlen(msg)),
                               "its functions are treated as foreign code; build with the "
                               "compiler that built the library to check calls into it");
            }
            continue;
        }
        int count = 0, stated = 0;
        const Iron_Directive *dirs = decl_directives(d, &count);
        for (int k = 0; k < count; k++) {
            const char *text = stamp_text(&dirs[k]);
            if (!text || dirs[k].trailing) continue;
            if (!is_library_stub(file)) {
                stamp_error(arena, diags, d, dirs[k].line,
                            "`//iron:stamp` outside a library stub",
                            "the compiler writes it in the `.iron-stub` of a library; a "
                            "function's stamp comes from checking its body");
                break;
            }
            Iron_BorrowStamp stamp;
            bool full;
            if (!parse_stamp(text, &stamp, &full)) {
                char msg[256];
                while (is_blank(*text)) text++;
                snprintf(msg, sizeof(msg), "`//iron:stamp %.*s` is not a stamp",
                         (int)(strlen(text) > 80 ? 80 : strlen(text)), text);
                stamp_error(arena, diags, d, dirs[k].line, msg,
                            "a stamp is `verified`, `vouched` or `unverified`, with ` full` "
                            "after one of the first two");
                break;
            }
            if (++stated > 1) {
                stamp_error(arena, diags, d, dirs[k].line,
                            "`//iron:stamp` is stated twice for one declaration",
                            "keep one of them");
                break;
            }
        }
    }
}

/* ── Writing ─────────────────────────────────────────────────────────────── */

/* Whether everything the function can reach is verified too: the reach
 * pass decides it at the end of the borrow check (borrow_reach.c). */
static bool stub_fully_verified(const Iron_BorrowFunc *fn) {
    return fn->full;
}

static void writer_emit(void *ctx, const Iron_Node *decl, const char *indent, FILE *out) {
    const Iron_BorrowResult *result = (const Iron_BorrowResult *)ctx;
    if (!result || !decl) return;
    const Iron_BorrowFunc *fn = NULL;
    for (int i = 0; i < result->count; i++)
        if (result->funcs[i].decl == decl) { fn = &result->funcs[i]; break; }
    if (!fn || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    fprintf(out, "%s//iron:stamp %s%s\n", indent, iron_borrow_stamp_name(fn->stamp),
            fn->stamp != IRON_BORROW_STAMP_UNVERIFIED && stub_fully_verified(fn) ? " full" : "");
    if (fn->summary && strcmp(fn->summary, "none") != 0)
        fprintf(out, "%s//iron:summary %s\n", indent, fn->summary);
}

Iron_StubBorrow iron_borrow_stub_writer(const Iron_BorrowResult *result) {
    Iron_StubBorrow w;
    w.version = IRON_STUB_BORROW_VERSION;
    w.ctx = (void *)result;
    w.emit = writer_emit;
    return w;
}
