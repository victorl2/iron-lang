#include "iron_time.h"
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime/iron_runtime.h"
#include "runtime/iron_sched.h"
#include "util/os.h"   /* clock_gettime / nanosleep on Windows */

/* ── Reading a clock ─────────────────────────────────────────────────────── */

/* The one place the system clock is read. A clock that cannot be read stops
 * the program (#1877): the timespec would otherwise be used uninitialised,
 * and a program that goes on with a garbage timestamp is worse than one
 * that stops. CLOCK_REALTIME and CLOCK_MONOTONIC do not fail on the
 * supported systems, so this is a guard, not a path a program can recover
 * from; the Windows shim in util/os.h always returns 0. */
void iron_time_read_clock(int clock_id, struct timespec *out) {
    uint64_t ns;
    if (iron_sched_clock(clock_id == (int)CLOCK_REALTIME, &ns)) {
        out->tv_sec = (time_t)(ns / 1000000000u);
        out->tv_nsec = (long)(ns % 1000000000u);
        return;
    }
    if (clock_gettime((clockid_t)clock_id, out) == 0) return;
    int code = errno;
    const char *name = clock_id == (int)CLOCK_REALTIME  ? "CLOCK_REALTIME"
                     : clock_id == (int)CLOCK_MONOTONIC ? "CLOCK_MONOTONIC"
                     : "clock";
    fflush(stdout);
    fprintf(stderr, "iron: panic: cannot read the system clock %s (id %d): %s (%d)\n",
            name, clock_id, strerror(code), code);
    fflush(stderr);
    abort();
}

/* ── Wall-clock time (seconds) ───────────────────────────────────────────── */

double Iron_time_now(void) {
    struct timespec ts;
    iron_time_read_clock(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1.0e9;
}

/* ── Wall-clock time (milliseconds since the Unix epoch) ─────────────── */

int64_t Iron_time_unix_ms(void) {
    struct timespec ts;
    iron_time_read_clock(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}

/* ── Monotonic time (milliseconds) ──────────────────────────────────────── */

int64_t Iron_time_now_ms(void) {
    struct timespec ts;
    iron_time_read_clock(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}

/* ── Monotonic time (nanoseconds) ───────────────────────────────────────── */

int64_t Iron_time_now_ns(void) {
    struct timespec ts;
    iron_time_read_clock(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + (int64_t)ts.tv_nsec;
}

/* ── Sleep ───────────────────────────────────────────────────────────────── */

/* Zero or a negative time returns at once, decided here and not left to the
 * system call: the Windows shim (util/os.h) hands the time to Sleep as an
 * unsigned count, where a negative one is a sleep of weeks.
 *
 * The result of nanosleep is ignored on purpose (manual 9.6). With a
 * positive time its only failure is EINTR: a signal whose handler ran in
 * this thread ends the sleep early, and the sleep is not resumed. The
 * handler of OS.trap_shutdown_signals() always runs in the main thread
 * (iron_os.c sends the signal on to it from any other thread), so the
 * loop of the main thread that sleeps and polls OS.shutdown_signal()
 * wakes at once. On Windows a console control handler interrupts nothing:
 * the sleep is iron_os_sleep_ns (iron_os.c), which for the main thread
 * waits on the event that handler sets (#2224). */
#ifdef _WIN32
void iron_os_sleep_ns(int64_t ns);
#endif
void Iron_time_sleep_ns(int64_t ns) {
    /* A task of a TaskGroup wakes when it is asked to stop (#3348): it waits
     * for that until the last two milliseconds, which it sleeps. */
    if (ns > 0 && iron_task_in_group()) {
        if (iron_task_cancelled()) return;
        int64_t ms = ns / 1000000;
        if (ms >= 2) {
            if (ns > INT64_MAX / 2) ns = INT64_MAX / 2;   /* (146 years) */
            int64_t due = Iron_time_now_ns() + ns;
            iron_task_sleep_ms(ms - 1);
            if (iron_task_cancelled()) return;
            ns = due - Iron_time_now_ns();
        }
    }
#ifdef IRON_TASKS_VIRTUAL
    if (iron_task_sleep_ns(ns)) return;
#endif
    if (iron_sched_sleep_ns(ns)) return;
    if (ns <= 0) return;
#ifdef _WIN32
    iron_os_sleep_ns(ns);
#else
    struct timespec ts;
    ts.tv_sec  = (time_t)(ns / 1000000000);
    ts.tv_nsec = (long)(ns % 1000000000);
    (void)nanosleep(&ts, NULL);
#endif
}

/* A count of milliseconds past what nanoseconds hold is 292 years. */
void Iron_time_sleep(int64_t ms) {
    if (ms < 0) ms = 0;
    Iron_time_sleep_ns(ms > INT64_MAX / 1000000 ? INT64_MAX : ms * 1000000);
}

/* ── Elapsed time ────────────────────────────────────────────────────────── */

double Iron_time_since(double start) {
    return Iron_time_now() - start;
}

/* ── Timer (accumulator style) ───────────────────────────────────────────── */

/* Seconds to whole milliseconds like an Iron Float to Int conversion
 * (manual 2.9): truncating, saturating at the Int limits, NaN to 0. A
 * plain C cast is undefined for those values (#574). */
static int64_t timer_ms(double seconds) {
    double ms = seconds * 1000.0;
    if (ms != ms) return 0;
    if (ms >= 9223372036854775807.0) return INT64_MAX;
    if (ms <= -9223372036854775808.0) return INT64_MIN;
    return (int64_t)ms;
}

Iron_Timer Iron_time_Timer(double duration_s) {
    Iron_Timer t;
    t.elapsed_ms  = 0;
    t.duration_ms = timer_ms(duration_s);
    return t;
}

bool Iron_timer_done(Iron_Timer t) {
    return t.elapsed_ms >= t.duration_ms;
}

void Iron_timer_update(Iron_Timer *t, double dt) {
    int64_t d = timer_ms(dt);
    if (d > 0 && t->elapsed_ms > INT64_MAX - d) t->elapsed_ms = INT64_MAX;
    else if (d < 0 && t->elapsed_ms < INT64_MIN - d) t->elapsed_ms = INT64_MIN;
    else t->elapsed_ms += d;
}

void Iron_timer_reset(Iron_Timer *t) {
    t->elapsed_ms = 0;
}
