/* test_stdlib_time_failure.c: how the Time module reports failure (#1877).
 *
 *   - a clock the system cannot read stops the program with the clock, the
 *     errno and its message, instead of a time computed from an
 *     uninitialised timespec;
 *   - the four clock functions read the clock (they agree with it);
 *   - Time.sleep of zero or a negative time returns at once;
 *   - a signal trapped by OS.trap_shutdown_signals() ends a Time.sleep in
 *     the thread its handler runs in, and the next sleep is a whole one.
 *
 * POSIX only (fork, pipe, signals): not built on Windows, where nothing
 * ends a sleep early.
 */
#include "unity.h"

#include "runtime/iron_runtime.h"
#include "stdlib/iron_time.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void    Iron_os_trap_shutdown_signals(void);
int64_t Iron_os_shutdown_signal(void);

void setUp(void)    {}
void tearDown(void) {}

/* A clock id no system has: clock_gettime answers EINVAL. */
#define NO_SUCH_CLOCK 12345

static int64_t mono_ms(void) {
    struct timespec ts;
    TEST_ASSERT_EQUAL_INT(0, clock_gettime(CLOCK_MONOTONIC, &ts));
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void test_unreadable_clock_stops_the_program(void) {
    struct timespec probe;
    errno = 0;
    TEST_ASSERT_EQUAL_INT(-1, clock_gettime((clockid_t)NO_SUCH_CLOCK, &probe));
    int want = errno;
    TEST_ASSERT_NOT_EQUAL(0, want);

    int err_pipe[2];
    TEST_ASSERT_EQUAL_INT(0, pipe(err_pipe));
    fflush(stdout);
    pid_t pid = fork();
    TEST_ASSERT_NOT_EQUAL(-1, pid);
    if (pid == 0) {
        close(err_pipe[0]);
        dup2(err_pipe[1], 2);
        close(err_pipe[1]);
        struct timespec ts;
        iron_time_read_clock(NO_SUCH_CLOCK, &ts);
        _exit(99);   /* the read must not return */
    }
    close(err_pipe[1]);
    char buf[512];
    size_t total = 0;
    ssize_t n;
    while (total + 1 < sizeof buf &&
           (n = read(err_pipe[0], buf + total, sizeof buf - 1 - total)) > 0) {
        total += (size_t)n;
    }
    buf[total] = '\0';
    close(err_pipe[0]);
    int status = 0;
    TEST_ASSERT_EQUAL_INT(pid, waitpid(pid, &status, 0));
    TEST_ASSERT_TRUE_MESSAGE(WIFSIGNALED(status), buf);
    TEST_ASSERT_EQUAL_INT(SIGABRT, WTERMSIG(status));

    char expected[256];
    snprintf(expected, sizeof expected,
             "iron: panic: cannot read the system clock clock (id %d): %s (%d)\n",
             NO_SUCH_CLOCK, strerror(want), want);
    TEST_ASSERT_EQUAL_STRING(expected, buf);
}

void test_helper_reads_both_clocks(void) {
    struct timespec ts = {-1, -1};
    iron_time_read_clock(CLOCK_MONOTONIC, &ts);
    TEST_ASSERT_TRUE(ts.tv_sec >= 0 && ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000L);
    ts = (struct timespec){-1, -1};
    iron_time_read_clock(CLOCK_REALTIME, &ts);
    TEST_ASSERT_TRUE(ts.tv_sec > 1704067200);   /* after 2024 */
}

void test_clock_functions_agree_with_the_clocks(void) {
    int64_t before = mono_ms();
    int64_t ms = Iron_time_now_ms();
    int64_t ns = Iron_time_now_ns();
    int64_t after = mono_ms();
    TEST_ASSERT_TRUE(before <= ms && ms <= after);
    TEST_ASSERT_TRUE(before <= ns / 1000000 && ns / 1000000 <= after);

    time_t wall = time(NULL);
    int64_t unix_ms = Iron_time_unix_ms();
    double now = Iron_time_now();
    TEST_ASSERT_TRUE(unix_ms / 1000 >= (int64_t)wall - 1 && unix_ms / 1000 <= (int64_t)wall + 5);
    TEST_ASSERT_TRUE(now >= (double)wall - 1.0 && now <= (double)wall + 5.0);
    double since = Iron_time_since(now);
    TEST_ASSERT_TRUE(since >= -1.0 && since < 5.0);
}

void test_sleep_of_zero_or_less_returns_at_once(void) {
    int64_t before = mono_ms();
    Iron_time_sleep(0);
    Iron_time_sleep(-1);
    Iron_time_sleep(-5000);
    Iron_time_sleep(INT64_MIN);
    TEST_ASSERT_TRUE(mono_ms() - before < 1000);
}

void test_sleep_lasts_its_time_without_a_signal(void) {
    int64_t before = mono_ms();
    Iron_time_sleep(120);
    TEST_ASSERT_TRUE(mono_ms() - before >= 120);
}

static pthread_t sleeper;

static void *signal_the_sleeper(void *arg) {
    (void)arg;
    struct timespec wait = {0, 300 * 1000000L};
    while (nanosleep(&wait, &wait) != 0) {}
    pthread_kill(sleeper, SIGTERM);
    return NULL;
}

void test_trapped_signal_ends_the_sleep_early(void) {
    Iron_os_trap_shutdown_signals();
    TEST_ASSERT_EQUAL_INT64(0, Iron_os_shutdown_signal());
    sleeper = pthread_self();
    pthread_t killer;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&killer, NULL, signal_the_sleeper, NULL));

    int64_t before = mono_ms();
    Iron_time_sleep(60000);
    int64_t took = mono_ms() - before;
    pthread_join(killer, NULL);

    TEST_ASSERT_EQUAL_INT64(SIGTERM, Iron_os_shutdown_signal());
    TEST_ASSERT_TRUE_MESSAGE(took >= 250, "the sleep ended before the signal");
    TEST_ASSERT_TRUE_MESSAGE(took < 30000, "the trapped signal did not end the sleep");

    /* The sleep that was cut is not resumed and the next one is whole:
     * the signal is recorded, not left pending. */
    before = mono_ms();
    Iron_time_sleep(120);
    TEST_ASSERT_TRUE(mono_ms() - before >= 120);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_unreadable_clock_stops_the_program);
    RUN_TEST(test_helper_reads_both_clocks);
    RUN_TEST(test_clock_functions_agree_with_the_clocks);
    RUN_TEST(test_sleep_of_zero_or_less_returns_at_once);
    RUN_TEST(test_sleep_lasts_its_time_without_a_signal);
    RUN_TEST(test_trapped_signal_ends_the_sleep_early);
    return UNITY_END();
}
