/* test_runtime_elastic_pool.c — Unity tests for the Phase 59 P01b elastic
 * Iron_Pool extension, Iron_io_pool global, Iron_PoolWait abandoned-flag
 * coordination primitive, and Iron_pool_mark_one_leaked bookkeeping.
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
 *   5. test_pool_mark_one_leaked     — Iron_pool_mark_one_leaked increments
 *      pool->leaked_count.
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

/* ── Unity boilerplate ───────────────────────────────────────────────────── */

static void gate_init(void);

void setUp(void)    { iron_threads_init(); gate_init(); }
void tearDown(void) { iron_threads_shutdown(); }

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static void noop_work_fn(void *arg) {
    (void)arg;
    /* intentionally trivial — just let the worker finish fast */
}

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
    TEST_ASSERT_TRUE_MESSAGE(elapsed >= 50,
        "Iron_poolwait_wait_ms returned too early (< 50ms)");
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

void test_pool_mark_one_leaked(void) {
    Iron_Pool *p = Iron_elastic_pool_create("test-leaked", 4, 100);
    TEST_ASSERT_NOT_NULL(p);

    int before = Iron_pool_leaked_count(p);

    /* Submit a no-op so pending > 0 and a worker spawns (otherwise the
     * pending-- inside mark_one_leaked would be clamped). */
    Iron_pool_submit(p, noop_work_fn, NULL);
    Iron_pool_barrier(p);

    /* Now artificially flag one worker as leaked. */
    Iron_pool_mark_one_leaked(p);

    int after = Iron_pool_leaked_count(p);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before + 1, after,
        "Iron_pool_mark_one_leaked should increment leaked_count by 1");

    /* Pool must still be destroyable without hanging or crashing. */
    Iron_pool_destroy(p);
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
    RUN_TEST(test_pool_mark_one_leaked);
    return UNITY_END();
}
