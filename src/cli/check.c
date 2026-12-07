#include "cli/check.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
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


/* ── Check: lex + parse + analyze, no codegen ────────────────────────────── */

int iron_check(const char *source_path, bool verbose, bool strict_v3,
               int report_borrow, IronBuildTarget target) {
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
    iron_diag_print_all(&diags, source);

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
    free(base_dir);
    return exit_code;
}
