/* json_summary.c: see json_summary.h. */
#include "cli/json_summary.h"

#include <string.h>

bool iron_json_stream_asked(int argc, char **argv) {
    if (argc < 2 || (strcmp(argv[1], "check") != 0 && strcmp(argv[1], "build") != 0 &&
                     strcmp(argv[1], "test") != 0))
        return false;
    bool json = false;
    for (int i = 2; i < argc; i++) {
        if (strncmp(argv[i], "--format=", 9) == 0) json = strcmp(argv[i] + 9, "json") == 0;
        else if (strncmp(argv[i], "--why", 5) == 0 || strcmp(argv[i], "--help") == 0 ||
                 strcmp(argv[i], "-h") == 0) return false;
        else if (strcmp(argv[i], "--") == 0) break;
    }
    return json;
}

void iron_json_summary_print(FILE *out, const IronJsonTotals *t, bool success) {
    fprintf(out, "{\"schema_version\": %d, \"type\": \"summary\", \"success\": %s, "
                 "\"errors\": %d, \"warnings\": %d, "
                 "\"fixes\": {\"tried\": %d, \"verified\": %d, \"keeps_behaviour\": %d}, "
                 "\"tests\": ",
            IRON_DIAG_JSON_SCHEMA, success ? "true" : "false", t->errors, t->warnings,
            t->fixes_tried, t->fixes_verified, t->fixes_keep_behaviour);
    if (t->tests)
        fprintf(out, "{\"passed\": %d, \"failed\": %d, \"filtered_out\": %d}", t->tests_passed,
                t->tests_failed, t->tests_filtered);
    else
        fputs("null", out);
    fputs("}\n", out);
    fflush(out);
}

bool iron_json_totals_read(const char *path, IronJsonTotals *t) {
    /* What the test programs of this run wrote for it, not an input. */
    FILE *f = (fopen)(path, "r");
    if (!f) return false;
    IronJsonTotals a;
    while (fscanf(f, "%d %d %d %d %d %d %d %d %d", &a.errors, &a.warnings, &a.fixes_tried,
                  &a.fixes_verified, &a.fixes_keep_behaviour, &a.tests, &a.tests_passed,
                  &a.tests_failed, &a.tests_filtered) == 9) {
        t->errors += a.errors;
        t->warnings += a.warnings;
        t->fixes_tried += a.fixes_tried;
        t->fixes_verified += a.fixes_verified;
        t->fixes_keep_behaviour += a.fixes_keep_behaviour;
        t->tests |= a.tests;
        t->tests_passed += a.tests_passed;
        t->tests_failed += a.tests_failed;
        t->tests_filtered += a.tests_filtered;
    }
    fclose(f);
    return true;
}

bool iron_json_totals_append(const char *path, const IronJsonTotals *t) {
    /* Handed to the command that started this one, not a result. */
    FILE *f = (fopen)(path, "a");
    if (!f) return false;
    fprintf(f, "%d %d %d %d %d %d %d %d %d\n", t->errors, t->warnings, t->fixes_tried,
            t->fixes_verified, t->fixes_keep_behaviour, t->tests, t->tests_passed,
            t->tests_failed, t->tests_filtered);
    return fclose(f) == 0;
}
