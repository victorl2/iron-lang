#ifndef IRON_CLI_CHECK_H
#define IRON_CLI_CHECK_H

#include <stdbool.h>

#include "cli/build.h"

/* Type-check a .iron source file without invoking clang.
 * Runs: lex -> parse -> analyze, then prints diagnostics.
 * Returns 0 if no errors, 1 if errors found.
 * strict_v3: when true, enables Phase 88 BREAK rejections (E0260..E0264).
 */
/* What `check` prints besides the diagnostics. */
typedef struct {
    int  report_borrow;   /* --report-borrow: 1 text, 2 json */
    const char *borrow_entry;   /* --borrow-entry, or NULL for `main` */
    int  report_caps;     /* --report-caps: 1 text, 2 json */
    int  report_allocs;   /* --report-allocs: the same */
    int  report_panics;   /* --report-panics: the same */
    bool json;            /* --format=json: the diagnostics as JSON lines on
                             stdout (diag_report.h); with --why, its answer */
    /* --why <file>:<line>[:<col>]: the live loans after that line
     * (borrow_why.h); why_file NULL when not asked. */
    const char *why_file;
    unsigned    why_line, why_col;
    /* --why-summary <func>: how that function's summary is derived. */
    const char *why_summary;
    /* --emit-witness[=DIR]: run the program to confirm each borrow-check
     * error (cli/borrow_witness.h); with DIR, store the confirmed ones. */
    bool        witness;
    const char *witness_dir;
    /* --extern-header=FILE: the C header of the program's extern funcs
     * (cli/extern_header.h), written when the program has no error. */
    const char *extern_header;
} IronCheckOpts;

int iron_check(const char *source_path, bool verbose, bool strict_v3,
               const IronCheckOpts *opts,
               IronBuildTarget target);

#endif /* IRON_CLI_CHECK_H */
