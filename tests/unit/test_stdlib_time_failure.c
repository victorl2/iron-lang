/* test_stdlib_time_failure.c: how the Time module reports failure (#1877).
 *
 *   - a clock the system cannot read stops the program with the clock, the
 *     errno and its message, instead of a time computed from an
 *     uninitialised timespec;
 *   - the four clock functions read the clock (they agree with it);
 *   - Time.sleep of zero or a negative time returns;
 *   - a signal whose handler runs in the sleeping thread ends a Time.sleep,
 *     and the next sleep is a whole one;
 *   - a signal the trap of OS.trap_shutdown_signals() recorded does not
 *     cut a later sleep. That the trap's own signal ends a sleep is
 *     tests/integration/time_failure_convention.sh, in a built program.
 *
 * No result depends on how long something took (docs/dev/ci-gates.md): a
 * sleep that should have ended and did not runs into the limit of the test.
 *
 * POSIX only (fork, pipe, signals): not built on Windows, where the sleep
 * of the main thread waits on an event the console handler sets
 * (tests/windows/sleep_signal).
 */
#include "unity.h"

#include "runtime/iron_runtime.h"
#include "stdlib/iron_time.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void    Iron_os_trap_shutdown_signals(void);
void    iron_os_note_main_thread(void);
int64_t Iron_os__shutdown_signal(void);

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

static int64_t wall_ms(void) {
    struct timespec ts;
    TEST_ASSERT_EQUAL_INT(0, clock_gettime(CLOCK_REALTIME, &ts));
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Each function is read between two reads of the clock it is defined by:
 * an order of clock values, not a length of time. */
void test_clock_functions_agree_with_the_clocks(void) {
    int64_t before = mono_ms();
    int64_t ms = Iron_time_now_ms();
    int64_t ns = Iron_time_now_ns();
    int64_t after = mono_ms();
    TEST_ASSERT_TRUE(before <= ms && ms <= after);
    TEST_ASSERT_TRUE(before <= ns / 1000000 && ns / 1000000 <= after);

    int64_t wall_before = wall_ms();
    int64_t unix_ms = Iron_time_unix_ms();
    double now = Iron_time_now();
    int64_t wall_after = wall_ms();
    TEST_ASSERT_TRUE(wall_before <= unix_ms && unix_ms <= wall_after);
    TEST_ASSERT_TRUE(now >= (double)wall_before / 1000.0 - 0.001 &&
                     now <= (double)wall_after / 1000.0 + 0.001);
    TEST_ASSERT_TRUE(Iron_time_since((double)wall_before / 1000.0 - 1.0) > 0.0);
}

/* "At once" is not measured: a sleep that did not return would run into
 * the limit of the test. */
void test_sleep_of_zero_or_less_returns(void) {
    Iron_time_sleep(0);
    Iron_time_sleep(-1);
    Iron_time_sleep(-5000);
    Iron_time_sleep(INT64_MIN);
}

void test_sleep_lasts_its_time_without_a_signal(void) {
    int64_t before = mono_ms();
    Iron_time_sleep(120);
    TEST_ASSERT_TRUE(mono_ms() - before >= 120);
}

/* A handler installed as OS.trap_shutdown_signals() installs its own
 * (SA_RESTART, which does not restart a sleep). The other thread sends the
 * signal again and again until the sleeper says it woke, so no moment has
 * to be hit: a signal that arrives before the sleep began is followed by
 * one that arrives inside it. The sleep is an hour; if a signal did not
 * end it, the test would run into its limit. */
#define AN_HOUR_MS (60 * 60 * 1000)

static pthread_t sleeper;
static atomic_int woke;
static atomic_int handled;

static void on_signal(int signo) {
    (void)signo;
    atomic_store(&handled, 1);
}

static void *signal_the_sleeper(void *arg) {
    (void)arg;
    while (!atomic_load(&woke)) {
        pthread_kill(sleeper, SIGUSR1);
        struct timespec pace = {0, 2 * 1000000L};
        nanosleep(&pace, NULL);
    }
    return NULL;
}

void test_signal_whose_handler_runs_ends_the_sleep(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    TEST_ASSERT_EQUAL_INT(0, sigaction(SIGUSR1, &sa, NULL));

    sleeper = pthread_self();
    pthread_t sender;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&sender, NULL, signal_the_sleeper, NULL));
    Iron_time_sleep(AN_HOUR_MS);
    atomic_store(&woke, 1);
    pthread_join(sender, NULL);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&handled));

    /* The sleep that was cut is not resumed, and the next one is whole. */
    int64_t before = mono_ms();
    Iron_time_sleep(120);
    TEST_ASSERT_TRUE(mono_ms() - before >= 120);
}

/* The handler of OS.trap_shutdown_signals() itself. Its second signal ends
 * the process, so it cannot be sent again and again as above; that its
 * signal ends a sleep is shown in a built program by
 * tests/integration/time_failure_convention.sh, which waits until the
 * program is asleep. Here: the handler records the signal, and a sleep
 * that starts after the program read it is a whole one. */
void test_sleep_after_a_trapped_signal_is_whole(void) {
    Iron_os_trap_shutdown_signals();
    TEST_ASSERT_EQUAL_INT64(0, Iron_os__shutdown_signal());
    raise(SIGTERM);
    TEST_ASSERT_EQUAL_INT64(SIGTERM, Iron_os__shutdown_signal());
    /* A sleep after the signal was read is a whole one: the signal is
     * recorded, not left pending. */
    int64_t before = mono_ms();
    Iron_time_sleep(120);
    TEST_ASSERT_TRUE(mono_ms() - before >= 120);
}

/* A trapped signal that the system gives to another thread than the main
 * one is recorded by that thread and sent on to the main thread, whose
 * sleep it then ends (#2224). A signal sent to the process goes to any
 * thread that does not block it; here a second thread sends SIGTERM to
 * itself, which is that case made certain. The main thread blocks SIGTERM
 * meanwhile, so what the handler did can be read without hitting a moment:
 * the signal is recorded although the main thread blocks it, a copy is
 * pending for the main thread, and when the main thread lets the copy in
 * it is not taken for a second signal, which would end the process. That a
 * handler which runs in the sleeping thread ends the sleep is the test
 * above. In a child process: the record of the trap is for the life of a
 * process. */
static void *signal_myself(void *arg) {
    (void)arg;
    /* The mask of the main thread came with the thread. */
    sigset_t term;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    pthread_sigmask(SIG_UNBLOCK, &term, NULL);
    pthread_kill(pthread_self(), SIGTERM);
    return NULL;
}

void test_trapped_signal_in_another_thread_goes_to_the_main_thread(void) {
    fflush(stdout);
    pid_t pid = fork();
    TEST_ASSERT_NOT_EQUAL(-1, pid);
    if (pid == 0) {
        sigset_t term, old, pending;
        sigemptyset(&term);
        sigaddset(&term, SIGTERM);
        iron_os_note_main_thread();
        Iron_os_trap_shutdown_signals();
        if (pthread_sigmask(SIG_BLOCK, &term, &old) != 0) _exit(10);
        pthread_t other;
        if (pthread_create(&other, NULL, signal_myself, NULL) != 0) _exit(11);
        if (pthread_join(other, NULL) != 0) _exit(12);
        if (Iron_os__shutdown_signal() != SIGTERM) _exit(13);   /* not recorded where it arrived */
        if (sigpending(&pending) != 0) _exit(14);
        if (sigismember(&pending, SIGTERM) != 1) _exit(15);     /* not sent on to this thread */
        if (pthread_sigmask(SIG_SETMASK, &old, NULL) != 0) _exit(16);   /* a second signal would end here */
        if (sigpending(&pending) != 0) _exit(17);
        if (sigismember(&pending, SIGTERM) != 0) _exit(18);     /* the copy did not arrive */
        if (Iron_os__shutdown_signal() != SIGTERM) _exit(19);
        /* The copy was counted as nothing: the next signal is the second
         * one and ends the process. */
        raise(SIGTERM);
        _exit(20);
    }
    int status = 0;
    TEST_ASSERT_EQUAL_INT(pid, waitpid(pid, &status, 0));
    TEST_ASSERT_FALSE_MESSAGE(WIFEXITED(status), "the child left by a check: see its exit status");
    TEST_ASSERT_TRUE(WIFSIGNALED(status));
    TEST_ASSERT_EQUAL_INT(SIGTERM, WTERMSIG(status));
}

/* A signal that arrived while the main thread was awake, and that nothing
 * has read, ends the next sleep of the main thread as it begins (#2531),
 * and only that one. A sleep that another signal cuts, or one the signal
 * itself cut, leaves nothing for the next. An alarm ends a child whose
 * sleep of an hour was not cut. In a child process: the record of the trap
 * is for the life of a process. */
static void *sleep_in_a_task(void *arg) {
    int64_t before = mono_ms();
    Iron_time_sleep(120);
    *(int64_t *)arg = mono_ms() - before;
    return NULL;
}

void test_unread_signal_ends_the_next_sleep(void) {
    fflush(stdout);
    pid_t pid = fork();
    TEST_ASSERT_NOT_EQUAL(-1, pid);
    if (pid == 0) {
        iron_os_note_main_thread();
        Iron_os_trap_shutdown_signals();
        raise(SIGTERM);
        /* A sleep of another thread is whole and leaves the signal to the
         * main thread. */
        pthread_t other;
        int64_t slept = 0;
        if (pthread_create(&other, NULL, sleep_in_a_task, &slept) != 0) _exit(10);
        if (pthread_join(other, NULL) != 0) _exit(11);
        if (slept < 120) _exit(12);
        alarm(120);
        Iron_time_sleep(0);             /* no sleep: notices nothing */
        Iron_time_sleep(AN_HOUR_MS);
        alarm(0);
        int64_t before = mono_ms();
        Iron_time_sleep(120);
        if (mono_ms() - before < 120) _exit(13);    /* a second sleep was cut */
        if (Iron_os__shutdown_signal() != SIGTERM) _exit(14);
        _exit(0);
    }
    int status = 0;
    TEST_ASSERT_EQUAL_INT(pid, waitpid(pid, &status, 0));
    TEST_ASSERT_FALSE_MESSAGE(WIFSIGNALED(status), "the signal did not end the sleep of an hour");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, WEXITSTATUS(status), "a check of the child failed");
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_unreadable_clock_stops_the_program);
    RUN_TEST(test_helper_reads_both_clocks);
    RUN_TEST(test_clock_functions_agree_with_the_clocks);
    RUN_TEST(test_sleep_of_zero_or_less_returns);
    RUN_TEST(test_sleep_lasts_its_time_without_a_signal);
    RUN_TEST(test_signal_whose_handler_runs_ends_the_sleep);
    RUN_TEST(test_trapped_signal_in_another_thread_goes_to_the_main_thread);
    RUN_TEST(test_unread_signal_ends_the_next_sleep);
    RUN_TEST(test_sleep_after_a_trapped_signal_is_whole);
    return UNITY_END();
}
