/* test_runtime_elastic_pool.c — Unity tests for the Phase 59 P01b elastic
 * Iron_Pool extension, Iron_io_pool global, Iron_PoolWait abandoned-flag
 * coordination primitive, and Iron_pool_mark_leaked bookkeeping.
 *
 * Covers:
 *   1. test_iron_io_pool_wired       — iron_threads_init() wires Iron_io_pool
 *      as an elastic pool with max_threads=64 and thread_count==0.
 *   2. test_elastic_grow_shrink      — submit 3 quick no-ops to a small
 *      elastic pool, assert thread_count grew > 0 during submit and shrank
 *      back toward 0 within ~300ms of idle.
 *   3. test_poolwait_timeout         — Iron_poolwait_wait_ms(100) with no
 *      signaler returns 0 after ~100ms.
 *   4. test_poolwait_completes       — worker finishes, wait returns 1,
 *      Iron_poolwait_completed() is true.
 *   5. test_poolwait_woken_without_a_signal: a wake-up that completes
 *      nothing does not end the wait before its time is up.
 *   6. test_pool_leaked_worker_is_counted_out_once,
 *      test_pool_mark_leaked_without_a_stuck_worker: what
 *      Iron_pool_mark_leaked counts out, and what it leaves alone.
 *   7. test_elastic_two_jobs_for_one_idle_worker: a job that finds the
 *      idle worker woken for another one gets a worker of its own.
 *
 * Uses the existing iron_threads_init / iron_threads_shutdown lifecycle
 * (not iron_runtime_init — that wiring lives in P01c).
 */

#include "unity.h"
#include "support/test_timeouts.h"
#include "runtime/iron_runtime.h"

#include "support/posix_test.h"
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>

/* iron_threads_init / iron_threads_shutdown are internal lifecycle hooks
 * not yet exposed in iron_runtime.h — declare locally. */
extern void iron_threads_init(void);
extern void iron_threads_shutdown(void);

/* ── Internal accessors ──────────────────────────────────────────────────────
 * P01b ships a small read accessor so tests can observe elastic pool state
 * without depending on the internal struct layout. These live in
 * iron_threads.c alongside the elastic impl.
 */
extern bool Iron_pool_is_elastic(const Iron_Pool *p);
extern int  Iron_pool_max_threads(const Iron_Pool *p);
extern int  Iron_pool_live_thread_count(const Iron_Pool *p);
extern int  Iron_pool_leaked_count(const Iron_Pool *p);
extern int  Iron_pool_idle_count(const Iron_Pool *p);

/* ── Unity boilerplate ───────────────────────────────────────────────────── */

static void gate_init(void);

void setUp(void)    { iron_threads_init(); gate_init(); }
void tearDown(void) { iron_threads_shutdown(); }

/* ── Helpers ─────────────────────────────────────────────────────────────── */

/* Work that stays on its worker until the test opens the gate: the test
 * reads the pool while a worker is known to be alive, whatever the speed
 * of the machine (#1825).
 *
 * The gate uses the runtime's own mutex and condition variable, which exist
 * on every platform: the Windows shim for pthread in tests has threads and
 * mutexes but no condition variables (#1904). They have no static
 * initializer, so setUp initializes them once, before any worker exists. */
static iron_mutex_t g_gate_mu;
static iron_cond_t  g_gate_cv;
static int g_gate_ready;
static int g_gate_open;
static int g_gate_entered;

static void gate_init(void) {
    if (g_gate_ready) return;
    iron_mutex_init(&g_gate_mu);
    iron_cond_init(&g_gate_cv);
    g_gate_ready = 1;
}

static void gated_work_fn(void *arg) {
    (void)arg;
    iron_mutex_lock(&g_gate_mu);
    g_gate_entered++;
    iron_cond_broadcast(&g_gate_cv);
    while (!g_gate_open) iron_cond_wait(&g_gate_cv, &g_gate_mu);
    iron_mutex_unlock(&g_gate_mu);
}

/* A wait that only a hang ends: no test result depends on it being short. */
#define HANG_GUARD_MS 120000

static void short_sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec  = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* ── Tests ───────────────────────────────────────────────────────────────── */

void test_iron_io_pool_wired(void) {
    TEST_ASSERT_NOT_NULL_MESSAGE(Iron_io_pool,
        "iron_threads_init should have created Iron_io_pool");
    TEST_ASSERT_TRUE_MESSAGE(Iron_pool_is_elastic(Iron_io_pool),
        "Iron_io_pool should be elastic");
    TEST_ASSERT_EQUAL_INT_MESSAGE(64, Iron_pool_max_threads(Iron_io_pool),
        "Iron_io_pool max_threads should be 64");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, Iron_pool_live_thread_count(Iron_io_pool),
        "Iron_io_pool should start with 0 live worker threads");
}

void test_elastic_grow_shrink(void) {
    Iron_Pool *p = Iron_elastic_pool_create("test-grow", 4, 100);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_TRUE(Iron_pool_is_elastic(p));
    TEST_ASSERT_EQUAL_INT(4, Iron_pool_max_threads(p));
    TEST_ASSERT_EQUAL_INT(0, Iron_pool_live_thread_count(p));

    /* Submit three items that wait on the gate: elastic math should spawn
     * at least one worker, and that worker is alive while it waits. */
    iron_mutex_lock(&g_gate_mu);
    g_gate_open = 0;
    g_gate_entered = 0;
    iron_mutex_unlock(&g_gate_mu);
    Iron_pool_submit(p, gated_work_fn, NULL);
    Iron_pool_submit(p, gated_work_fn, NULL);
    Iron_pool_submit(p, gated_work_fn, NULL);

    iron_mutex_lock(&g_gate_mu);
    while (g_gate_entered == 0) iron_cond_wait(&g_gate_cv, &g_gate_mu);
    iron_mutex_unlock(&g_gate_mu);

    int peak = Iron_pool_live_thread_count(p);

    iron_mutex_lock(&g_gate_mu);
    g_gate_open = 1;
    iron_cond_broadcast(&g_gate_cv);
    iron_mutex_unlock(&g_gate_mu);

    /* The barrier returns once pending == 0. */
    Iron_pool_barrier(p);

    /* At least one worker must have been spawned to run the work. */
    TEST_ASSERT_TRUE_MESSAGE(peak > 0,
        "elastic pool should grow thread_count > 0 on submit");
    TEST_ASSERT_TRUE_MESSAGE(peak <= 4,
        "elastic pool should not exceed max_threads");

    /* Workers retire themselves from their slots on IRON_TIMEDWAIT_EXPIRED
     * (idle_timeout_ms, 100) with an empty queue. Wait until they have: how
     * long that takes is the machine's business, and only a pool that never
     * shrinks runs into the guard. */
    uint64_t t0 = Iron_monotonic_now_ms();
    int after = Iron_pool_live_thread_count(p);
    while (after != 0 && Iron_monotonic_now_ms() - t0 < HANG_GUARD_MS) {
        TEST_ASSERT_TRUE_MESSAGE(after <= peak,
            "elastic pool thread_count should not grow while idle");
        short_sleep_ms(10);
        after = Iron_pool_live_thread_count(p);
    }
    TEST_ASSERT_TRUE_MESSAGE(after == 0,
        "hung: elastic pool did not shrink back to 0 within 120 s of idle");

    Iron_pool_destroy(p);
}

void test_poolwait_timeout(void) {
    Iron_PoolWait *w = Iron_poolwait_create();
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_FALSE(Iron_poolwait_completed(w));

    uint64_t t0 = Iron_monotonic_now_ms();
    int rc = Iron_poolwait_wait_ms(w, 100);
    uint64_t t1 = Iron_monotonic_now_ms();

    TEST_ASSERT_EQUAL_INT_MESSAGE(0, rc,
        "Iron_poolwait_wait_ms should return 0 (timeout) with no signaler");

    uint64_t elapsed = t1 - t0;
    TEST_ASSERT_TRUE_MESSAGE(elapsed >= 100,
        "Iron_poolwait_wait_ms returned too early (< 100ms)");
    /* How late a timed wait returns is up to the scheduler: the upper
     * limit is a performance check (perf-manual). */
    if (test_perf_assert()) {
        TEST_ASSERT_TRUE_MESSAGE(elapsed <= 400,
            "Iron_poolwait_wait_ms returned too late (> 400ms)");
    }

    TEST_ASSERT_FALSE(Iron_poolwait_completed(w));
    Iron_poolwait_destroy(w);
}

/* Background thread used by test_poolwait_completes: sleeps then signals. */
static void *signaler_thread_fn(void *arg) {
    Iron_PoolWait *w = (Iron_PoolWait *)arg;
    short_sleep_ms(50);
    Iron_poolwait_worker_finish(w, NULL, NULL);
    return NULL;
}

void test_poolwait_completes(void) {
    Iron_PoolWait *w = Iron_poolwait_create();
    TEST_ASSERT_NOT_NULL(w);

    pthread_t signaler;
    int err = pthread_create(&signaler, NULL, signaler_thread_fn, w);
    TEST_ASSERT_EQUAL_INT(0, err);

    int rc = Iron_poolwait_wait_ms(w, HANG_GUARD_MS);

    TEST_ASSERT_EQUAL_INT_MESSAGE(1, rc,
        "Iron_poolwait_wait_ms should return 1 (completed) once signaled");
    TEST_ASSERT_TRUE_MESSAGE(Iron_poolwait_completed(w),
        "Iron_poolwait_completed should be true after worker_finish");

    pthread_join(signaler, NULL);
    Iron_poolwait_destroy(w);
}

/* Who owns the result when the caller stops waiting (#1852): the worker
 * when it has not finished, the caller when it has. */
static int g_destroyed;
static void count_destroyed(void *p) { (void)p; g_destroyed++; }

void test_poolwait_abandoned_before_the_worker_finishes(void) {
    Iron_PoolWait *w = Iron_poolwait_create();
    int result = 0;
    g_destroyed = 0;
    TEST_ASSERT_TRUE_MESSAGE(Iron_poolwait_set_abandoned(w),
        "the worker has not finished: the result is the worker's");
    Iron_poolwait_worker_finish(w, &result, count_destroyed);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, g_destroyed, "the worker destroys the result");
    Iron_poolwait_destroy(w);
}

void test_poolwait_abandoned_after_the_worker_finished(void) {
    Iron_PoolWait *w = Iron_poolwait_create();
    int result = 0;
    g_destroyed = 0;
    Iron_poolwait_worker_finish(w, &result, count_destroyed);
    TEST_ASSERT_FALSE_MESSAGE(Iron_poolwait_set_abandoned(w),
        "the worker has finished: the result is the caller's");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, g_destroyed, "nothing destroyed it");
    Iron_poolwait_destroy(w);
}

/* A wake-up that nothing signalled is not the end of the time (#1852). */
static int g_waker_stop;
static void *waker_thread_fn(void *arg) {
    for (;;) {
        iron_mutex_lock(&g_gate_mu);
        int stop = g_waker_stop;
        iron_mutex_unlock(&g_gate_mu);
        if (stop) return NULL;
        iron_poolwait_test_wake((Iron_PoolWait *)arg);
        short_sleep_ms(1);
    }
}

void test_poolwait_woken_without_a_signal(void) {
    Iron_PoolWait *w = Iron_poolwait_create();
    g_waker_stop = 0;
    pthread_t waker;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&waker, NULL, waker_thread_fn, w));

    uint64_t t0 = Iron_monotonic_now_ms();
    int rc = Iron_poolwait_wait_ms(w, 200);
    uint64_t elapsed = Iron_monotonic_now_ms() - t0;

    iron_mutex_lock(&g_gate_mu);
    g_waker_stop = 1;
    iron_mutex_unlock(&g_gate_mu);
    pthread_join(waker, NULL);
    Iron_poolwait_destroy(w);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, rc, "nobody completed the wait");
    TEST_ASSERT_TRUE_MESSAGE(elapsed >= 200, "the wait returned 0 before its time was up");
}

/* Work that stays on its worker until its own gate opens. */
typedef struct { int entered, open, done; } Held;

static void held_work_fn(void *arg) {
    Held *h = (Held *)arg;
    iron_mutex_lock(&g_gate_mu);
    h->entered = 1;
    iron_cond_broadcast(&g_gate_cv);
    while (!h->open) iron_cond_wait(&g_gate_cv, &g_gate_mu);
    h->done = 1;
    iron_mutex_unlock(&g_gate_mu);
}

static void held_wait_entered(Held *h) {
    iron_mutex_lock(&g_gate_mu);
    while (!h->entered) iron_cond_wait(&g_gate_cv, &g_gate_mu);
    iron_mutex_unlock(&g_gate_mu);
}

static void held_open(Held *h) {
    iron_mutex_lock(&g_gate_mu);
    h->open = 1;
    iron_cond_broadcast(&g_gate_cv);
    iron_mutex_unlock(&g_gate_mu);
}

static int held_done(Held *h) {
    iron_mutex_lock(&g_gate_mu);
    int d = h->done;
    iron_mutex_unlock(&g_gate_mu);
    return d;
}

static void *open_later_fn(void *arg) {
    short_sleep_ms(100);
    held_open((Held *)arg);
    return NULL;
}

static void wait_live(Iron_Pool *p, int n, const char *hung) {
    uint64_t t0 = Iron_monotonic_now_ms();
    while (Iron_pool_live_thread_count(p) != n && Iron_monotonic_now_ms() - t0 < HANG_GUARD_MS)
        short_sleep_ms(1);
    TEST_ASSERT_EQUAL_INT_MESSAGE(n, Iron_pool_live_thread_count(p), hung);
}

/* A worker that is stuck is counted out once, with its work, and is one of
 * the pool's again when it comes back (#1852). */
void test_pool_leaked_worker_is_counted_out_once(void) {
    Iron_Pool *p = Iron_elastic_pool_create("test-leaked", 2, HANG_GUARD_MS);
    Held a = {0}, b = {0};
    uint64_t ta = Iron_pool_submit(p, held_work_fn, &a);
    held_wait_entered(&a);
    TEST_ASSERT_EQUAL_INT(1, Iron_pool_live_thread_count(p));

    TEST_ASSERT_TRUE_MESSAGE(Iron_pool_mark_leaked(p, ta), "a worker is in the work");
    TEST_ASSERT_FALSE_MESSAGE(Iron_pool_mark_leaked(p, ta), "it is counted out already");
    TEST_ASSERT_EQUAL_INT(1, Iron_pool_leaked_count(p));
    TEST_ASSERT_EQUAL_INT(0, Iron_pool_live_thread_count(p));
    Iron_pool_barrier(p);   /* does not wait for the stuck work */

    /* Another worker takes its place. */
    Iron_pool_submit(p, held_work_fn, &b);
    held_wait_entered(&b);
    TEST_ASSERT_EQUAL_INT(1, Iron_pool_live_thread_count(p));

    /* The stuck one comes back while the other is at work. */
    held_open(&a);
    wait_live(p, 2, "the worker that came back is not counted in");

    /* Its work was counted out before: the barrier still waits for b. */
    pthread_t opener;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&opener, NULL, open_later_fn, &b));
    Iron_pool_barrier(p);
    int done = held_done(&b);
    pthread_join(opener, NULL);
    TEST_ASSERT_TRUE_MESSAGE(done, "the barrier returned while work was running");

    Iron_pool_destroy(p);
}

/* With every thread of the pool stuck, work waits for the first to come
 * back; work that is queued or done has no worker to count out. */
void test_pool_mark_leaked_without_a_stuck_worker(void) {
    Iron_Pool *p = Iron_elastic_pool_create("test-leaked-1", 1, HANG_GUARD_MS);
    Held a = {0}, b = {0};
    uint64_t ta = Iron_pool_submit(p, held_work_fn, &a);
    held_wait_entered(&a);
    uint64_t tb = Iron_pool_submit(p, held_work_fn, &b);
    TEST_ASSERT_FALSE_MESSAGE(Iron_pool_mark_leaked(p, tb), "b is still queued");
    TEST_ASSERT_TRUE(Iron_pool_mark_leaked(p, ta));
    held_open(&a);
    held_wait_entered(&b);
    held_open(&b);
    Iron_pool_barrier(p);
    TEST_ASSERT_TRUE(held_done(&b));
    TEST_ASSERT_FALSE_MESSAGE(Iron_pool_mark_leaked(p, tb), "b is done");
    TEST_ASSERT_EQUAL_INT(1, Iron_pool_leaked_count(p));
    TEST_ASSERT_EQUAL_INT(1, Iron_pool_live_thread_count(p));
    Iron_pool_destroy(p);
}

/* One worker is idle and two jobs come at once: both run at the same time.
 * The first job wakes the idle worker, which still counts as idle until it
 * runs; the second used to be left for it, and waited until the first job
 * was over, however long that took. Each job here stays until both have
 * started. */
void test_elastic_two_jobs_for_one_idle_worker(void) {
    for (int round = 0; round < 50; round++) {
        Iron_Pool *p = Iron_elastic_pool_create("test-two", 4, HANG_GUARD_MS);
        Held first = {0}, a = {0}, b = {0};
        Iron_pool_submit(p, held_work_fn, &first);
        held_wait_entered(&first);
        held_open(&first);
        Iron_pool_barrier(p);
        /* (the worker goes to wait for work after the barrier is done) */
        while (Iron_pool_idle_count(p) == 0) short_sleep_ms(1);

        Iron_pool_submit(p, held_work_fn, &a);
        Iron_pool_submit(p, held_work_fn, &b);
        held_wait_entered(&a);
        held_wait_entered(&b);
        held_open(&a);
        held_open(&b);
        Iron_pool_barrier(p);
        Iron_pool_destroy(p);
    }
}

/* ── main ────────────────────────────────────────────────────────────────── */

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_iron_io_pool_wired);
    RUN_TEST(test_elastic_grow_shrink);
    RUN_TEST(test_poolwait_timeout);
    RUN_TEST(test_poolwait_completes);
    RUN_TEST(test_poolwait_abandoned_before_the_worker_finishes);
    RUN_TEST(test_poolwait_abandoned_after_the_worker_finished);
    RUN_TEST(test_poolwait_woken_without_a_signal);
    RUN_TEST(test_pool_leaked_worker_is_counted_out_once);
    RUN_TEST(test_pool_mark_leaked_without_a_stuck_worker);
    RUN_TEST(test_elastic_two_jobs_for_one_idle_worker);
    return UNITY_END();
}
