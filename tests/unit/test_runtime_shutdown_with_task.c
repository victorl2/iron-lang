/* test_runtime_shutdown_with_task.c: the runtime's worker pools at program
 * end while a task is still running (#2049).
 *
 * A task that is still running when main returns is stopped with the
 * program and uses the runtime until then. iron_runtime_shutdown kept the
 * globals and the interned strings for it (#1929) and still freed the io
 * pool always and the global pool whenever it was idle, so a spawn on its
 * own thread that then ran a parallel for or resolved a name used freed
 * memory. Here the task is held at a gate across the shutdown, so each
 * step happens in a known order on every machine:
 *
 *   1. a task on its own thread, both pools idle: the shutdown keeps both
 *      pools, the task then runs a group of items on the global pool and
 *      an item on the io pool, and a shutdown after the task has ended
 *      releases both;
 *   2. the same with a job of the global pool as the task that is left;
 *   3. iron_threads_shutdown called on its own keeps the pools too;
 *   4. with no task running the shutdown releases both pools.
 */

#include "unity.h"
#include "runtime/iron_runtime.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

extern void iron_threads_shutdown(void);

void setUp(void)    { iron_runtime_init(0, NULL); }
/* Every test ends with the one shutdown that releases the runtime. */
void tearDown(void) {}

typedef struct {
    Iron_Channel *entered;   /* the task tells the test it is running */
    Iron_Channel *go;        /* the test lets the task use the pools */
    Iron_Channel *finished;  /* the task tells the test it is done */
    atomic_int group_hits;
    atomic_int io_hits;
    int io_wait_result;
} LateTask;

static int g_token;

static void late_init(LateTask *t) {
    t->entered = Iron_channel_create(1);
    t->go = Iron_channel_create(1);
    t->finished = Iron_channel_create(1);
    atomic_store(&t->group_hits, 0);
    atomic_store(&t->io_hits, 0);
    t->io_wait_result = -1;
}

static void late_free(LateTask *t) {
    Iron_channel_destroy(t->entered);
    Iron_channel_destroy(t->go);
    Iron_channel_destroy(t->finished);
}

static void group_item(void *arg) {
    atomic_fetch_add(&((LateTask *)arg)->group_hits, 1);
}

static void io_item(void *arg) {
    atomic_fetch_add(&((LateTask *)arg)->io_hits, 1);
}

/* What a task does after main has returned: a parallel for (a group of
 * items on the global pool) and a name lookup (an item on the io pool the
 * caller waits for). */
static void late_body(void *arg) {
    LateTask *t = (LateTask *)arg;
    Iron_channel_send(t->entered, &g_token);
    (void)Iron_channel_recv(t->go);

    if (Iron_global_pool) {
        Iron_PoolGroup group = {0};
        for (int i = 0; i < 8; i++) Iron_pool_submit_group(Iron_global_pool, group_item, t, &group);
        Iron_pool_group_wait(Iron_global_pool, &group);
    }
    if (Iron_io_pool) {
        Iron_PoolWait *w = Iron_poolwait_create();
        Iron_pool_submit_wait(Iron_io_pool, io_item, t, w);
        t->io_wait_result = Iron_poolwait_wait_ms(w, 30000);
        if (t->io_wait_result == 1) Iron_poolwait_destroy(w);
    }
    Iron_channel_send(t->finished, &g_token);
}

static void expect_pools_used(LateTask *t) {
    TEST_ASSERT_EQUAL_INT(8, atomic_load(&t->group_hits));
    TEST_ASSERT_EQUAL_INT(1, t->io_wait_result);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&t->io_hits));
}

/* A job of the global pool has left the count of running tasks before its
 * worker is back at the queue; the barrier returns once it is. */
static void expect_released_once_idle(void) {
    TEST_ASSERT_FALSE(iron_runtime_tasks_running());
    iron_runtime_shutdown();
    TEST_ASSERT_NULL(Iron_io_pool);
    TEST_ASSERT_NULL(Iron_global_pool);
}

void test_pools_kept_for_task_on_own_thread(void) {
    LateTask t;
    late_init(&t);
    Iron_Pool *global = Iron_global_pool, *io = Iron_io_pool;
    Iron_Handle *h = Iron_handle_create(late_body, &t, NULL);
    (void)Iron_channel_recv(t.entered);

    /* main returns here: both pools are idle and the task is running. */
    iron_runtime_shutdown();
    TEST_ASSERT_TRUE(iron_runtime_exit_with_tasks());
    TEST_ASSERT_EQUAL_PTR(io, Iron_io_pool);
    TEST_ASSERT_EQUAL_PTR(global, Iron_global_pool);

    Iron_channel_send(t.go, &g_token);
    (void)Iron_channel_recv(t.finished);
    (void)iron_future_await(h);
    expect_pools_used(&t);

    expect_released_once_idle();
    late_free(&t);
}

void test_pools_kept_for_job_of_global_pool(void) {
    LateTask t;
    late_init(&t);
    Iron_Pool *global = Iron_global_pool, *io = Iron_io_pool;
    Iron_pool_submit(Iron_global_pool, late_body, &t);
    (void)Iron_channel_recv(t.entered);

    iron_runtime_shutdown();
    TEST_ASSERT_EQUAL_PTR(io, Iron_io_pool);
    TEST_ASSERT_EQUAL_PTR(global, Iron_global_pool);

    Iron_channel_send(t.go, &g_token);
    (void)Iron_channel_recv(t.finished);
    Iron_pool_barrier(global);
    expect_pools_used(&t);

    expect_released_once_idle();
    late_free(&t);
}

void test_threads_shutdown_alone_keeps_pools_for_task(void) {
    LateTask t;
    late_init(&t);
    Iron_Pool *global = Iron_global_pool, *io = Iron_io_pool;
    Iron_Handle *h = Iron_handle_create(late_body, &t, NULL);
    (void)Iron_channel_recv(t.entered);

    iron_threads_shutdown();
    TEST_ASSERT_EQUAL_PTR(io, Iron_io_pool);
    TEST_ASSERT_EQUAL_PTR(global, Iron_global_pool);

    Iron_channel_send(t.go, &g_token);
    (void)Iron_channel_recv(t.finished);
    (void)iron_future_await(h);
    expect_pools_used(&t);

    iron_threads_shutdown();
    TEST_ASSERT_NULL(Iron_io_pool);
    TEST_ASSERT_NULL(Iron_global_pool);
    iron_runtime_shutdown();
    late_free(&t);
}

void test_pools_released_without_task(void) {
    TEST_ASSERT_NOT_NULL(Iron_io_pool);
    TEST_ASSERT_NOT_NULL(Iron_global_pool);
    /* an item that has ended leaves nothing running */
    LateTask t;
    late_init(&t);
    Iron_PoolGroup group = {0};
    for (int i = 0; i < 8; i++) Iron_pool_submit_group(Iron_global_pool, group_item, &t, &group);
    Iron_pool_group_wait(Iron_global_pool, &group);
    TEST_ASSERT_EQUAL_INT(8, atomic_load(&t.group_hits));
    expect_released_once_idle();
    late_free(&t);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_pools_kept_for_task_on_own_thread);
    RUN_TEST(test_pools_kept_for_job_of_global_pool);
    RUN_TEST(test_threads_shutdown_alone_keeps_pools_for_task);
    RUN_TEST(test_pools_released_without_task);
    return UNITY_END();
}
