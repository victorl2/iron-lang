/* iron_sched.h: tasks run in an order chosen by a seed (#3259).
 *
 * IRON_SCHEDULE=<seed> in the environment of a program makes its threads run
 * one at a time. The running thread gives way only at a switch point, and a
 * generator started from the seed chooses who goes on, so the same seed gives
 * the same interleaving. Clocks and timed waits use a time of their own that
 * jumps to the next deadline when every thread waits. docs/dev/schedules.md.
 *
 * Without the variable iron_sched_on stays false, and each hook costs the
 * test of it. Included by the runtime's and the library's .c files, not by
 * generated code. */
#ifndef IRON_SCHED_H
#define IRON_SCHED_H

#include <stdbool.h>
#include <stdint.h>

/* Set once, before the program starts a thread. */
extern bool iron_sched_on;

/* Reads IRON_SCHEDULE; the caller becomes the first scheduled thread. */
void iron_sched_init_from_env(void);

/* Another thread may run here. */
void iron_sched_point_slow(void);
static inline void iron_sched_point(void) {
    if (__builtin_expect(iron_sched_on, 0)) iron_sched_point_slow();
}

/* What the next wait of this thread is for, for the report of a deadlock.
 * `what` and `name` outlive the wait; `name` may be NULL. */
void iron_sched_why_slow(const char *what, const char *name);
static inline void iron_sched_why(const char *what, const char *name) {
    if (__builtin_expect(iron_sched_on, 0)) iron_sched_why_slow(what, name);
}

/* True when the schedule did the sleep. */
bool iron_sched_sleep_ns(int64_t ns);

/* The time of the schedule in nanoseconds, true when there is one. The wall
 * clock starts at 2026-01-01T00:00:00Z. */
bool iron_sched_clock(bool wall, uint64_t *ns);

/* A wait that ends when something outside the program happens (a socket)
 * cannot be scheduled: stops the program with a message that names it. */
void iron_sched_refuse_slow(const char *what);
static inline void iron_sched_refuse(const char *what) {
    if (__builtin_expect(iron_sched_on, 0)) iron_sched_refuse_slow(what);
}

#endif /* IRON_SCHED_H */
