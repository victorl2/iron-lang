/* json_summary.h: the last line of `--format=json` (#3249), the totals and
 * whether the command succeeded. `ironc` and `iron` both print it: `iron`
 * in a package starts ironc once or twice, tells each run through the
 * environment to add its totals to a file, and prints the one last line. */
#ifndef IRON_CLI_JSON_SUMMARY_H
#define IRON_CLI_JSON_SUMMARY_H

#include <stdbool.h>
#include <stdio.h>

/* The version of the format, in every line: a change that takes a field away
 * or gives one another meaning raises it. */
#define IRON_DIAG_JSON_SCHEMA 1

/* Set by `iron` for ironc: the file to add the totals to. */
#define IRON_JSON_TOTALS_ENV "IRON_DIAG_JSON_TOTALS"

typedef struct {
    int errors, warnings;
    int fixes_tried, fixes_verified, fixes_keep_behaviour;   /* borrow-check fixes */
    int tests;                                               /* 1: tests were run */
    int tests_passed, tests_failed, tests_filtered;
} IronJsonTotals;

/* The value of the last --format= in the arguments of `check`, `build` or
 * `test` is json, and its output is a stream of diagnostics (--why and
 * --help have an output of their own). */
bool iron_json_stream_asked(int argc, char **argv);

void iron_json_summary_print(FILE *out, const IronJsonTotals *t, bool success);

/* Add the totals in the file to `t`; append `t` to the file. */
bool iron_json_totals_read(const char *path, IronJsonTotals *t);
bool iron_json_totals_append(const char *path, const IronJsonTotals *t);

#endif /* IRON_CLI_JSON_SUMMARY_H */
