#include "cli/check.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_cache.h"
#include "analyzer/borrow_fix.h"
#include "analyzer/borrow_why.h"
#include "analyzer/stdlib_prepend.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

static char *check_read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "error: cannot open '%s': %s\n", path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fprintf(stderr, "error: cannot seek '%s': %s\n", path, strerror(errno));
        fclose(f);
        return NULL;
    }
    long measured = ftell(f);
    if (measured < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fprintf(stderr, "error: cannot measure or rewind '%s': %s\n", path, strerror(errno));
        fclose(f);
        return NULL;
    }
    if ((uintmax_t)measured >= SIZE_MAX) {
        fprintf(stderr, "error: file '%s' is too large\n", path);
        fclose(f);
        return NULL;
    }
    size_t size = (size_t)measured;
    char *buf = malloc(size + 1);
    if (!buf) {
        fprintf(stderr, "error: out of memory reading '%s'\n", path);
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, size, f) != size) {
        fprintf(stderr, "error: cannot read complete source file '%s'\n", path);
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    buf[size] = '\0';
    return buf;
}


/* ── Analyzing an edited program (borrow_fix.h) ──────────────────────────── */

typedef struct {
    const char      *source_path;
    const char      *original;      /* the source as read, before the prelude */
    size_t           original_len;
    bool             packed;        /* a package packed into one source by `iron` */
    const char      *base_dir;
    IronAnalysisMode mode;
    IronBuildTarget  target;
} Recheck;

/* The source with `file` holding `text`: the whole source for one file,
 * the file's part of a packed one. malloc'd; NULL when `file` is not in it. */
static char *source_with(const Recheck *r, const char *file, const char *text, size_t len,
                         size_t *out_len) {
    if (!r->packed) {
        char *s = (char *)malloc(len + 1);
        if (!s) return NULL;
        memcpy(s, text, len);
        s[len] = '\0';
        *out_len = len;
        return s;
    }
    return iron_packed_replace_file(r->original, r->original_len, file, text, len, out_len);
}

static bool recheck(void *ctx, const char *file, const char *text, size_t len,
                    Iron_Arena *arena, Iron_DiagList *diags, Iron_BorrowResult **borrow) {
    const Recheck *r = (const Recheck *)ctx;
    size_t n = 0;
    char *source = source_with(r, file, text, len, &n);
    if (!source) return false;
    int prepended = iron_stdlib_prepend(&source, r->source_path, r->base_dir);
    Iron_AnalyzeResult result = iron_analyze_buffer_for_target(
        source, strlen(source), r->source_path, r->mode, arena, diags, NULL, prepended + 1,
        r->target);
    *borrow = result.borrow;
    free(source);
    return result.program != NULL;
}

/* The text of the file a diagnostic is in: the source itself, or its part
 * of a packed source. */
static bool file_text(const Recheck *r, const char *file, const char **text, size_t *len) {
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

/* `--format=json`: every diagnostic, and for each borrow-check error its
 * loan path and the fixes that pass the checker. */
static void print_json(const char *source_path, const Iron_DiagList *diags,
                       const Iron_AnalyzeResult *result, const Recheck *r) {
    /* What a fix is checked with must not be stored as a result of this
     * package: an edited program is not the package. */
    iron_borrow_cache_config_disable();
    Iron_Arena arena = iron_arena_create(64 * 1024);
    Iron_BorrowFixStats stats = { 0, 0 };
    fputs("{\n  \"version\": 1,\n  \"file\": ", stdout);
    iron_json_string(stdout, source_path);
    fputs(",\n  \"diagnostics\": [", stdout);
    for (int i = 0; i < diags->count; i++) {
        const Iron_Diagnostic *d = &diags->items[i];
        Iron_BorrowFix *fixes = NULL;
        int nfix = -1;
        if (iron_borrow_rule_of_code(d->code) && d->level == IRON_DIAG_ERROR) {
            const char *text = NULL;
            size_t len = 0;
            nfix = 0;
            if (file_text(r, d->span.filename, &text, &len))
                nfix = iron_borrow_fixes(d, diags, result->program, result->borrow, text, len,
                                         recheck, (void *)r, &arena, &fixes, &stats);
        }
        fputs(i ? ",\n    " : "\n    ", stdout);
        iron_diag_json(stdout, d, result->borrow, fixes, nfix);
    }
    fputs(diags->count ? "\n  ],\n" : "],\n", stdout);
    fprintf(stdout, "  \"errors\": %d,\n  \"warnings\": %d,\n", diags->error_count,
            diags->warning_count);
    fprintf(stdout, "  \"fixes\": {\"tried\": %d, \"verified\": %d}\n}\n", stats.tried,
            stats.verified);
    iron_arena_free(&arena);
}

/* ── Check: lex + parse + analyze, no codegen ────────────────────────────── */

int iron_check(const char *source_path, bool verbose, bool strict_v3,
               const IronCheckOpts *opts, IronBuildTarget target) {
    int report_borrow = opts ? opts->report_borrow : 0;
    bool json = opts && opts->json;
    /* Phase 9 D-11 (Option A): the strict_v3 flag is now threaded into
     * iron_analyze_buffer via the IronAnalysisMode enum. CLI mode keeps
     * the legacy strict-v3 grammar enforcement; CLI_LENIENT honors
     * `ironc check --lenient`. Mapping below; consumed at the
     * iron_analyze_buffer call site near the bottom of this function. */
    IronAnalysisMode analysis_mode = strict_v3 ? IRON_ANALYSIS_MODE_CLI
                                                : IRON_ANALYSIS_MODE_CLI_LENIENT;
    /* The lib/ (installed) or src/ (dev build) directory holding stdlib/ */
    char *base_dir = iron_stdlib_lib_dir();
    if (!base_dir) return 1;

    /* 1. Read source file */
    char *source = check_read_file(source_path);
    if (!source) { free(base_dir); return 1; }

    /* The source as read, for the fixes of --format=json to edit. */
    char *original = json ? strdup(source) : NULL;

    /* The stdlib prelude, shared with the language server */
    int stdlib_prepended_lines = iron_stdlib_prepend(&source, source_path, base_dir);

    /* 2. Set up arena and diagnostics */
    Iron_Arena arena = iron_arena_create(64 * 1024);
    Iron_DiagList diags = iron_diaglist_create();

    /* 3. Analyze — single call, no bypass paths (HARD-01).
     * Phase 9 D-11: analysis_mode encodes strict_v3 via the
     * IronAnalysisMode enum (CLI for strict, CLI_LENIENT for lenient). */
    Iron_AnalyzeResult result = iron_analyze_buffer_for_target(
        source, strlen(source), source_path,
        analysis_mode,
        &arena, &diags,
        NULL,
        stdlib_prepended_lines + 1,
        target);

    /* 4. Print all diagnostics (the excerpts follow the prelude's file
     * markers, as the lexer did) */
    iron_diag_set_user_start_line((uint32_t)stdlib_prepended_lines + 1);
    if (opts && (opts->why_file || opts->why_summary)) {
        /* Only what was asked: the diagnostics at the line go with it. */
        Iron_Arena why_arena = iron_arena_create(64 * 1024);
        bool found;
        if (opts->why_file) {
            Iron_BorrowWhy w;
            found = iron_borrow_why(result.program, result.borrow, opts->why_file,
                                    opts->why_line, opts->why_col, &why_arena, &w);
            w.at.filename = opts->why_file;
            if (json) iron_borrow_why_json(stdout, &w, &diags);
            else iron_borrow_why_text(stdout, &w, &diags);
        } else {
            Iron_BorrowWhySummary w;
            found = iron_borrow_why_summary(result.program, result.borrow, opts->why_summary,
                                            &why_arena, &w);
            if (!found)
                fprintf(stderr, "error: no function `%s` in this program\n", opts->why_summary);
            else if (json) iron_borrow_why_summary_json(stdout, &w);
            else iron_borrow_why_summary_text(stdout, &w);
        }
        iron_arena_free(&why_arena);
        iron_diaglist_free(&diags);
        iron_arena_free(&arena);
        free(source);
        free(original);
        free(base_dir);
        return found ? 0 : 1;
    }
    if (json && original) {
        Recheck r = { source_path, original, strlen(original),
                      iron_file_markers_packed_source(), base_dir, analysis_mode, target };
        print_json(source_path, &diags, &result, &r);
    } else {
        iron_diag_print_all(&diags, source);
    }

    /* `--report-borrow`: on standard output, apart from the diagnostics. */
    if (report_borrow && result.borrow)
        iron_borrow_report(result.borrow, stdout, report_borrow == 2);

    /* 5. Verbose: print analysis summary */
    if (verbose) {
        fprintf(stderr, "check: %s\n", source_path);
        fprintf(stderr, "  errors:   %d\n", diags.error_count);
        fprintf(stderr, "  warnings: %d\n", diags.warning_count);
        if (result.global_scope) {
            fprintf(stderr, "  analysis: complete (global scope established)\n");
        }
    }

    int exit_code = (diags.error_count > 0 || result.has_errors) ? 1 : 0;

    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    free(source);
    free(original);
    free(base_dir);
    return exit_code;
}
