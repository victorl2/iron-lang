/* diag_report.h: how ironc prints the diagnostics of a run (#3249): as text
 * on standard error, or with `--format=json` one JSON object per line on
 * standard output. Both come from the same list, in the same order. The
 * format is documented in the manual, 10.7. */
#ifndef IRON_CLI_DIAG_REPORT_H
#define IRON_CLI_DIAG_REPORT_H

#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "cli/build.h"
#include "diagnostics/diagnostics.h"

#include <stdio.h>

/* One source file and how it is analyzed: what the fixes of a borrow-check
 * error are checked with, on an edited copy (borrow_fix.h). */
typedef struct {
    const char      *source_path;
    const char      *original;      /* the source as read, before the prelude */
    size_t           original_len;
    bool             packed;        /* a package packed into one source by `iron` */
    const char      *base_dir;
    IronAnalysisMode mode;
    IronBuildTarget  target;
} IronRecheck;

/* The Iron_BorrowRecheck of a IronRecheck, its `ctx`. What it analyzes is not
 * the package: from the first call on, no borrow result is stored. */
bool iron_recheck(void *ctx, const char *file, const char *text, size_t len, Iron_Arena *arena,
                  Iron_DiagList *diags, Iron_BorrowResult **borrow);

/* The text of the file a diagnostic is in: the source itself, or its part
 * of a packed source. */
bool iron_recheck_file_text(const IronRecheck *r, const char *file, const char **text, size_t *len);

/* ── The JSON stream ─────────────────────────────────────────────────── */

/* From here to iron_json_report_end standard output carries the JSON lines
 * and nothing else: what the compiler, the tools it starts and the tests
 * write to standard output goes to standard error. False after a message
 * when that is not possible. */
bool iron_json_report_begin(void);
bool iron_json_report_on(void);
/* The tests a run made, for the last line. */
void iron_json_report_tests(int passed, int failed, int filtered_out);
/* The last line (json_summary.h). `code` is the exit status; returns it. */
int iron_json_report_end(int code);

/* ── The diagnostics ─────────────────────────────────────────────────── */

typedef struct {
    const Iron_DiagList     *diags;
    const char              *source;    /* the compiled source, with the prelude */
    Iron_Program            *program;   /* NULL before the analysis */
    const Iron_BorrowResult *borrow;
    const IronRecheck           *recheck;
    /* More fields of the diagnostic `i`, each after a comma; NULL: none. */
    void                   (*extra)(FILE *out, int i, void *ctx);
    void                    *extra_ctx;
} IronDiagReport;

/* Print the diagnostics, as text or as JSON lines. */
void iron_diag_report(const IronDiagReport *r);

#endif /* IRON_CLI_DIAG_REPORT_H */
