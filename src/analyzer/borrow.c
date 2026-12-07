#include "analyzer/borrow.h"
#include "analyzer/borrow_summary.h"
#include "hir/stdlib_origin.h"

#include <stdlib.h>
#include <string.h>

static inline bool cancel_requested(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

const char *iron_borrow_stamp_name(Iron_BorrowStamp stamp) {
    switch (stamp) {
        case IRON_BORROW_STAMP_VERIFIED:   return "verified";
        case IRON_BORROW_STAMP_VOUCHED:    return "vouched";
        case IRON_BORROW_STAMP_UNVERIFIED: return "unverified";
        case IRON_BORROW_STAMP_FOREIGN:    return "foreign";
    }
    return "?";
}

static const char *group_name(Iron_BorrowGroup g) {
    return g == IRON_BORROW_GROUP_STDLIB ? "stdlib"
         : g == IRON_BORROW_GROUP_VENDOR ? "vendor" : "package";
}

/* ── Which declarations are analyzed ─────────────────────────────────────── */

static bool empty_block(const Iron_Node *body) {
    return body && body->kind == IRON_NODE_BLOCK && ((const Iron_Block *)body)->stmt_count == 0;
}

static bool is_stub_file(const char *filename) {
    size_t len = filename ? strlen(filename) : 0;
    if (len >= 10 && strcmp(filename + len - 10, ".iron-stub") == 0) return true;
    return iron_stdlib_origin_is_stub_file(filename);
}

/* No Iron body to analyze: an `extern func`, a runtime stub of the standard
 * library, a declaration read from a library's `.iron-stub`. The test for a
 * runtime stub is the one lowering uses (hir_lower.c). */
bool iron_borrow_decl_is_foreign(const Iron_Node *d) {
    if (d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        if (fd->is_extern || !fd->body) return true;
        return empty_block(fd->body) && is_stub_file(fd->span.filename);
    }
    if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        if (!md->body) return true;
        return empty_block(md->body) && is_stub_file(md->span.filename);
    }
    return false;
}

static bool decl_is_unit(const Iron_Node *d) {
    if (!d) return false;
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL:
        case IRON_NODE_METHOD_DECL:
            return true;
        case IRON_NODE_VAL_DECL:
            return ((const Iron_ValDecl *)d)->init != NULL;
        case IRON_NODE_VAR_DECL:
            return ((const Iron_VarDecl *)d)->init != NULL;
        default:
            return false;
    }
}

static const char *unit_name(const Iron_Node *d, Iron_Arena *arena) {
    char buf[512];
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL: {
            const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
            if (fd->is_test)
                snprintf(buf, sizeof(buf), "test \"%s\"", fd->test_name ? fd->test_name : "");
            else
                snprintf(buf, sizeof(buf), "%s", fd->name ? fd->name : "?");
            break;
        }
        case IRON_NODE_METHOD_DECL: {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
            snprintf(buf, sizeof(buf), "%s.%s", md->type_name ? md->type_name : "?",
                     md->is_drop ? "drop" : md->is_copy ? "copy"
                                 : md->method_name ? md->method_name : "?");
            break;
        }
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
            snprintf(buf, sizeof(buf), "global %s", vd->name ? vd->name : "(tuple)");
            break;
        }
        default: {
            const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
            snprintf(buf, sizeof(buf), "global %s", vd->name ? vd->name : "?");
            break;
        }
    }
    return iron_arena_strdup(arena, buf, strlen(buf));
}

static Iron_BorrowGroup unit_group(const char *filename) {
    if (!filename) return IRON_BORROW_GROUP_PACKAGE;
    if (iron_stdlib_origin_classify(filename) == 1) return IRON_BORROW_GROUP_STDLIB;
    if (strncmp(filename, "vendor/", 7) == 0) return IRON_BORROW_GROUP_VENDOR;
    return IRON_BORROW_GROUP_PACKAGE;
}

/* ── The pass ────────────────────────────────────────────────────────────── */

Iron_BorrowResult *iron_borrow_check(Iron_Program *program, Iron_Arena *arena,
                                     Iron_DiagList *diags,
                                     const _Atomic bool *cancel_flag) {
    Iron_BorrowResult *result = ARENA_ALLOC(arena, Iron_BorrowResult);
    result->funcs = NULL;
    result->count = 0;
    result->summaries = NULL;
    if (!program || cancel_requested(cancel_flag)) return result;

    int total = program->decl_count + program->prelude_decl_count;
    result->summaries = iron_borrow_summaries_build(program, arena, diags);
    iron_borrow_summaries_infer(program, result->summaries, arena, cancel_flag);
    int units = 0;
    for (int i = 0; i < total; i++)
        if (decl_is_unit(program->decls[i])) units++;
    if (units == 0) return result;
    result->funcs = (Iron_BorrowFunc *)iron_arena_alloc(
        arena, sizeof(Iron_BorrowFunc) * (size_t)units, _Alignof(Iron_BorrowFunc));

    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!decl_is_unit(d)) continue;
        if (cancel_requested(cancel_flag)) break;
        Iron_BorrowFunc *fn = &result->funcs[result->count++];
        memset(fn, 0, sizeof(*fn));
        fn->decl = d;
        fn->name = unit_name(d, arena);
        fn->file = d->span.filename ? d->span.filename : "";
        fn->line = d->span.line;
        fn->group = unit_group(d->span.filename);
        fn->enforcement = iron_borrow_enforcement(program, d);
        fn->stamp = iron_borrow_decl_is_foreign(d)       ? IRON_BORROW_STAMP_FOREIGN
                  : fn->enforcement.vouched  ? IRON_BORROW_STAMP_VOUCHED
                                             : IRON_BORROW_STAMP_VERIFIED;
        const Iron_BorrowSummary *summary = iron_borrow_summary_of(result->summaries, d);
        fn->summary = iron_borrow_summary_text(summary, arena);
        fn->summary_declared = summary && summary->declared;
        if (fn->stamp == IRON_BORROW_STAMP_FOREIGN) continue;
        iron_borrow_rule_raw(fn, arena, diags);
        iron_borrow_rule_consume(fn, arena, diags, cancel_flag);
        iron_borrow_rule_loans(fn, program, result->summaries, arena, diags, cancel_flag);
        iron_borrow_rule_structural(fn, program, arena, diags);
        iron_borrow_rule_threads(fn, program, result->summaries, arena, diags, cancel_flag);
    }
    return result;
}

void iron_borrow_violation(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                           int code, Iron_Span span, const char *message, const char *hint) {
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    iron_borrow_violation_labeled(fn, arena, diags, code, span, message, NULL, none, NULL, hint);
}

void iron_borrow_violation_labeled(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                                   int code, Iron_Span span, const char *message,
                                   const char *label, Iron_Span related_span,
                                   const char *related_label, const char *hint) {
    if (!fn || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    if (fn->violations++ == 0) {
        fn->reason_code = code;
        fn->reason_span = span;
        fn->reason_message = message ? iron_arena_strdup(arena, message, strlen(message)) : NULL;
    }
    if (fn->enforcement.vouched) return;
    fn->stamp = IRON_BORROW_STAMP_UNVERIFIED;
    if (fn->enforcement.mode != IRON_BORROW_OFF)
        iron_diag_emit_labeled(diags, arena, IRON_DIAG_ERROR, code, span, message, label,
                               related_span, related_label, NULL, hint);
}

/* ── Report ──────────────────────────────────────────────────────────────── */

static int cmp_funcs(const void *a, const void *b) {
    const Iron_BorrowFunc *x = *(const Iron_BorrowFunc *const *)a;
    const Iron_BorrowFunc *y = *(const Iron_BorrowFunc *const *)b;
    if (x->group != y->group) return (int)x->group - (int)y->group;
    int c = strcmp(x->file, y->file);
    if (c) return c;
    if (x->line != y->line) return x->line < y->line ? -1 : 1;
    return strcmp(x->name, y->name);
}

static void json_string(FILE *out, const char *s) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(out, "\\%c", *p);
        else if (*p == '\n') fputs("\\n", out);
        else if (*p == '\t') fputs("\\t", out);
        else if (*p < 0x20) fprintf(out, "\\u%04x", *p);
        else fputc(*p, out);
    }
    fputc('"', out);
}

void iron_borrow_report(const Iron_BorrowResult *result, FILE *out, bool json) {
    int count = result ? result->count : 0;
    const Iron_BorrowFunc **sorted =
        (const Iron_BorrowFunc **)malloc(sizeof(*sorted) * (size_t)(count ? count : 1));
    if (!sorted) return;
    int totals[3][4] = {{0}};
    for (int i = 0; i < count; i++) {
        sorted[i] = &result->funcs[i];
        totals[sorted[i]->group][sorted[i]->stamp]++;
    }
    qsort(sorted, (size_t)count, sizeof(*sorted), cmp_funcs);

    if (json) {
        fputs("{\n  \"version\": 1,\n  \"functions\": [", out);
        for (int i = 0; i < count; i++) {
            const Iron_BorrowFunc *f = sorted[i];
            fputs(i ? ",\n    {" : "\n    {", out);
            fputs("\"group\": ", out);        json_string(out, group_name(f->group));
            fputs(", \"file\": ", out);       json_string(out, f->file);
            fprintf(out, ", \"line\": %u", (unsigned)f->line);
            fputs(", \"name\": ", out);       json_string(out, f->name);
            fputs(", \"stamp\": ", out);      json_string(out, iron_borrow_stamp_name(f->stamp));
            fputs(", \"enforcement\": ", out);
            json_string(out, iron_borrow_mode_name(f->enforcement.mode));
            fputs(", \"summary\": ", out);
            json_string(out, f->summary ? f->summary : "none");
            fprintf(out, ", \"violations\": %d, \"reason\": ", f->violations);
            if (f->reason_code) {
                fprintf(out, "{\"code\": \"E%04d\", \"line\": %u, \"message\": ",
                        f->reason_code, (unsigned)f->reason_span.line);
                json_string(out, f->reason_message);
                fputc('}', out);
            } else {
                fputs("null", out);
            }
            fputc('}', out);
        }
        fputs(count ? "\n  ],\n" : "],\n", out);
        fputs("  \"totals\": {", out);
        for (int g = 0; g < 3; g++) {
            fprintf(out, "%s\n    \"%s\": {\"verified\": %d, \"vouched\": %d, "
                         "\"unverified\": %d, \"foreign\": %d}",
                    g ? "," : "", group_name((Iron_BorrowGroup)g),
                    totals[g][IRON_BORROW_STAMP_VERIFIED], totals[g][IRON_BORROW_STAMP_VOUCHED],
                    totals[g][IRON_BORROW_STAMP_UNVERIFIED], totals[g][IRON_BORROW_STAMP_FOREIGN]);
        }
        fputs("\n  }\n}\n", out);
        free(sorted);
        return;
    }

    /* Text: the functions the author can act on. The standard library is
     * some 1,400 lines of someone else's code, so it gets totals only. */
    int width = 4;
    for (int i = 0; i < count; i++) {
        if (sorted[i]->group == IRON_BORROW_GROUP_STDLIB) continue;
        int w = (int)strlen(sorted[i]->name);
        if (w > width) width = w;
    }
    if (width > 48) width = 48;
    for (int i = 0; i < count; i++) {
        const Iron_BorrowFunc *f = sorted[i];
        if (f->group == IRON_BORROW_GROUP_STDLIB) continue;
        char where[600];
        snprintf(where, sizeof(where), "%s:%u", f->file, (unsigned)f->line);
        fprintf(out, "%-10s  %-*s  %s", iron_borrow_stamp_name(f->stamp), width, f->name, where);
        if (f->enforcement.mode != IRON_BORROW_OFF)
            fprintf(out, "  [%s]", iron_borrow_mode_name(f->enforcement.mode));
        fputc('\n', out);
        if (f->summary_declared || (f->summary && strcmp(f->summary, "none") != 0))
            fprintf(out, "            summary: %s\n", f->summary ? f->summary : "none");
        if (f->reason_code && f->stamp == IRON_BORROW_STAMP_UNVERIFIED)
            fprintf(out, "            E%04d at line %u: %s\n", f->reason_code,
                    (unsigned)f->reason_span.line, f->reason_message ? f->reason_message : "");
    }
    static const char *const labels[3] = { "package", "vendored", "standard library" };
    for (int g = 0; g < 3; g++) {
        int sum = totals[g][0] + totals[g][1] + totals[g][2] + totals[g][3];
        if (sum == 0 && g != IRON_BORROW_GROUP_PACKAGE) continue;
        fprintf(out, "%s: %d verified, %d vouched, %d unverified, %d foreign\n", labels[g],
                totals[g][IRON_BORROW_STAMP_VERIFIED], totals[g][IRON_BORROW_STAMP_VOUCHED],
                totals[g][IRON_BORROW_STAMP_UNVERIFIED], totals[g][IRON_BORROW_STAMP_FOREIGN]);
    }
    free(sorted);
}
