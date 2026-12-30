#ifndef IRON_TIME_H
#define IRON_TIME_H

#include <stdint.h>
#include <stdbool.h>

/* ── Monotonic time ──────────────────────────────────────────────────────── */
double  Iron_time_now(void);         /* wall-clock seconds as double */
int64_t Iron_time_now_ms(void);      /* monotonic milliseconds */
int64_t Iron_time_unix_ms(void);     /* wall-clock milliseconds since the Unix epoch */
int64_t Iron_time_now_ns(void);      /* monotonic nanoseconds */
void    Iron_time_sleep(int64_t ms); /* sleep for given milliseconds */
void    Iron_time_sleep_ns(int64_t ns);
double  Iron_time_since(double start); /* elapsed seconds since start */

/* Reads the clock `clock_id` (CLOCK_REALTIME or CLOCK_MONOTONIC) into
 * `out`, or stops the program with the clock, errno and its message when
 * the system refuses. Every function above that reads a clock goes through
 * it; it is declared here for the unit test that gives it a clock that
 * does not exist.
 *
 * <time.h> is not included: the generated C of every program includes this
 * header, and a freestanding build has no such file (test_freestanding). */
struct timespec;
void    iron_time_read_clock(int clock_id, struct timespec *out);

/* ── Timer (accumulator style) ───────────────────────────────────────────── */
/* IRON_TIMER_STRUCT_DEFINED is set by Iron codegen before including this
 * header.  In that case the struct body is emitted from the Iron 'object Timer'
 * declaration; we emit only the forward typedef to avoid redefinition. */
#ifndef IRON_TIMER_STRUCT_DEFINED
typedef struct Iron_Timer { int64_t elapsed_ms; int64_t duration_ms; } Iron_Timer;
#else
typedef struct Iron_Timer Iron_Timer;  /* codegen emits the struct body */
#endif

Iron_Timer Iron_time_Timer(double duration_s);  /* constructor: time.Timer(2.0) */
bool       Iron_timer_done(Iron_Timer t);
void       Iron_timer_update(Iron_Timer *t, double dt);
void       Iron_timer_reset(Iron_Timer *t);

#endif /* IRON_TIME_H */
