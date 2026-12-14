/* test_timeouts.h — the one time limit of tests that wait for something
 * that must happen (a loopback connect, an accept, a read of bytes already
 * sent, a thread reaching a point).
 *
 * Such a limit exists to end a hang. It is not a statement about how fast
 * the operation is: on a machine busy with other work a loopback accept can
 * take seconds, and a test must not fail for that (#1825,
 * docs/dev/ci-gates.md "No test asserts on wall-clock time"). So the limit
 * is far above anything a working run takes, and it is the same everywhere.
 *
 * A wait that is expected to time out (accept on a listener nobody dials)
 * keeps its own short value: that value is the thing under test, and only
 * its lower bound is ever asserted. */
#ifndef IRON_TESTS_TEST_TIMEOUTS_H
#define IRON_TESTS_TEST_TIMEOUTS_H

#define TEST_IO_TIMEOUT_MS 120000

/* True when the performance checks are asked for (IRON_PERF_ASSERT=1, set
 * by the tests of the CTest label perf-manual, scripts/perf_manual.sh).
 * An upper limit on a measured time ("the timed wait returned no later
 * than 400 ms") is such a check: it holds on an idle machine only, so it
 * is not asserted in the suite. */
#include <stdlib.h>
static inline int test_perf_assert(void) {
    const char *e = getenv("IRON_PERF_ASSERT");
    return e && e[0] == '1' && e[1] == '\0';
}

#endif /* IRON_TESTS_TEST_TIMEOUTS_H */
