#ifndef IRON_CLI_TEST_RUNNER_H
#define IRON_CLI_TEST_RUNNER_H

/* Discover test_*.iron files in dir_path and run each as a compiled binary.
 * dir_path: directory to search (NULL means current directory ".")
 * Returns 0 if all tests passed, 1 if any failed. */
#include <stdbool.h>
#include <stdint.h>

int iron_test(const char *dir_path, bool dev);

/* Whether the file declares `func main(` at the start of a line. */
bool iron_file_defines_main(const char *path);

typedef struct {
    const char *filter;   /* only the tests whose name contains it; NULL: all */
    const char *fuzz;     /* --fuzz: a count or a time, NULL without it */
    const char *replay;   /* --replay: a token, NULL without it */
    bool        allocations;  /* --allocations */
    const char *warmup;       /* its value: passes of a region that do not count */
    const char *replay_command;   /* what the report puts before `--replay` */
    bool        dev;      /* --dev: the C is compiled without optimization */
} IronTestOpts;

/* Builds `source` as a test binary (`test "name" { ... }` blocks), runs each
 * selected test in its own process, several at a time, and reports per
 * test. A test that draws generated input (`import testing`) runs on a
 * fixed set of seeds, and with `fuzz` on new ones after them. Returns 0
 * when all pass.
 *
 * With `allocations` each test runs alone, once in a build that counts and
 * once in an ordinary one for the times, and the reports of its regions
 * follow its verdict (runtime/iron_alloc_count.h). */
int iron_test_file(const char *source, const IronTestOpts *opts);

/* `5000` is a count, `30s`, `10m` and `2h` are times; one of the two is set
 * and the other 0. False for anything else. */
bool iron_test_parse_fuzz(const char *text, uint64_t *count, double *seconds);

#endif /* IRON_CLI_TEST_RUNNER_H */
