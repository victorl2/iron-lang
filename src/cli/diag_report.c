/* diag_report.c: see diag_report.h. */
#include "cli/diag_report.h"

#include "analyzer/borrow_cache.h"
#include "analyzer/diag_fix.h"
#include "analyzer/diag_json.h"
#include "analyzer/stdlib_prepend.h"
#include "cli/json_summary.h"
#include "util/arena.h"
#include "util/os.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <fcntl.h>
#endif

/* ── Analyzing an edited program ─────────────────────────────────────── */

/* The source with `file` holding `text`: the whole source for one file,
 * the file's part of a packed one. malloc'd; NULL when `file` is not in it. */
static char *source_with(const IronRecheck *r, const char *file, const char *text, size_t len,
                         size_t *out_len) {
    if (r->packed)
        return iron_packed_replace_file(r->original, r->original_len, file, text, len, out_len);
    char *s = (char *)malloc(len + 1);
    if (!s) return NULL;
    memcpy(s, text, len);
    s[len] = '\0';
    *out_len = len;
    return s;
}

bool iron_recheck(void *ctx, const char *file, const char *text, size_t len, Iron_Arena *arena,
                  Iron_DiagList *diags, Iron_BorrowResult **borrow) {
    const IronRecheck *r = (const IronRecheck *)ctx;
    size_t n = 0;
    char *source = source_with(r, file, text, len, &n);
    if (!source) return false;
    iron_borrow_cache_config_disable();
    int prepended = iron_stdlib_prepend(&source, r->source_path, r->base_dir);
    Iron_AnalyzeResult result = iron_analyze_buffer_for_target(
        source, strlen(source), r->source_path, r->mode, arena, diags, NULL, prepended + 1,
        r->target);
    *borrow = result.borrow;
    free(source);
    return result.program != NULL;
}

bool iron_recheck_file_text(const IronRecheck *r, const char *file, const char **text, size_t *len) {
    if (!file) return false;
    if (!r->packed) {
        if (strcmp(file, r->source_path) != 0) return false;
        *text = r->original;
        *len = r->original_len;
        return true;
    }
    size_t start, count;
    if (!iron_packed_file_range(r->original, r->original_len, file, &start, &count)) return false;
    *text = r->original + start;
    *len = count;
    return true;
}

/* ── The JSON stream ─────────────────────────────────────────────────── */

static FILE          *g_out;
static IronJsonTotals g_totals;
static char          *g_totals_file;   /* IRON_JSON_TOTALS_ENV, for `iron` */

bool iron_json_report_begin(void) {
    const char *file = getenv(IRON_JSON_TOTALS_ENV);
    if (file && *file) {
        g_totals_file = strdup(file);
        /* Not for what this run starts. */
#ifdef _WIN32
        _putenv_s(IRON_JSON_TOTALS_ENV, "");
#else
        unsetenv(IRON_JSON_TOTALS_ENV);
#endif
    }
    fflush(stdout);
#ifdef _WIN32
    int fd = _dup(1);
    bool moved = fd >= 0 && _dup2(2, 1) == 0;
#else
    int fd = fcntl(1, F_DUPFD_CLOEXEC, 3);
    bool moved = fd >= 0 && dup2(2, 1) == 1;
#endif
    g_out = moved ? fdopen(fd, "w") : NULL;
    if (!g_out) fprintf(stderr, "error: --format=json: cannot use standard output: %s\n",
                        strerror(errno));
    return g_out != NULL;
}

bool iron_json_report_on(void) { return g_out != NULL; }

void iron_json_report_tests(int passed, int failed, int filtered_out) {
    g_totals.tests = 1;
    g_totals.tests_passed += passed;
    g_totals.tests_failed += failed;
    g_totals.tests_filtered += filtered_out;
}

int iron_json_report_end(int code) {
    if (!g_out) return code;
    if (!g_totals_file || !iron_json_totals_append(g_totals_file, &g_totals))
        iron_json_summary_print(g_out, &g_totals, code == 0);
    /* A reader that got half of the lines must not take the run for good. */
    bool failed = ferror(g_out) != 0;
    if (fclose(g_out) != 0) failed = true;
    g_out = NULL;
    free(g_totals_file);
    g_totals_file = NULL;
    if (!failed) return code;
    fprintf(stderr, "error: --format=json: cannot write to standard output\n");
    return code ? code : 1;
}

/* ── The diagnostics ─────────────────────────────────────────────────── */

void iron_diag_report(const IronDiagReport *r) {
    if (!g_out) {
        iron_diag_print_all(r->diags, r->source);
        return;
    }
    Iron_Arena arena = iron_arena_create(64 * 1024);
    Iron_DiagSource *source = iron_diag_source_open(r->source);
    Iron_BorrowFixStats stats = { 0, 0, 0 };
    for (int i = 0; i < r->diags->count; i++) {
        const Iron_Diagnostic *d = &r->diags->items[i];
        Iron_FixSource from = { NULL, 0, r->program, r->diags, r->borrow, iron_recheck,
                                (void *)r->recheck };
        Iron_DiagFix *fixes = NULL;
        int count = 0;
        if (iron_diag_fix_known(d->code) && r->recheck && r->recheck->original &&
            iron_recheck_file_text(r->recheck, d->span.filename, &from.text, &from.len))
            count = iron_diag_fixes(d, &from, &arena, &fixes, &stats);
        Iron_DiagJson with = { r->borrow, source, fixes, count };
        fprintf(g_out, "{\"schema_version\": %d, \"type\": \"diagnostic\", ",
                IRON_DIAG_JSON_SCHEMA);
        iron_diag_json_fields(g_out, d, &with);
        if (r->extra) r->extra(g_out, i, r->extra_ctx);
        fputs("}\n", g_out);
        fflush(g_out);
    }
    g_totals.errors += r->diags->error_count;
    g_totals.warnings += r->diags->warning_count;
    g_totals.fixes_tried += stats.tried;
    g_totals.fixes_verified += stats.verified;
    g_totals.fixes_keep_behaviour += stats.keeps_behaviour;
    iron_diag_source_close(source);
    iron_arena_free(&arena);
}
