#define _GNU_SOURCE

/* test_runtime_pool_lanes.c: jobs of a fixed pool that several threads
 * submit (#3580). Each worker has a queue of its own, and none of what is
 * asked here may show that: the order in which jobs start, that no worker
 * sleeps while a job waits, and that the end of a pool waits for all.
 *
 * tests/integration/pool_lanes_schedules.sh runs this program under
 * IRON_SCHEDULE with many seeds, where each of the three is broken by a
 * single thread that runs at the wrong moment. Then with few rounds. */

#include "unity.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_spin.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>

void setUp(void)    { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

static int rounds(int real, int scheduled) { return getenv("IRON_SCHEDULE") ? scheduled : real; }

static Iron_Pool *g_pool;

static void until(_Atomic int *word, int value) {
    unsigned round = 0;
    while (atomic_load(word) < value) iron_spin_wait(&round);
}

/* Three threads submit jobs in turn, two workers and one from outside, so
 * each submit ends before the next one begins and the jobs lie in three
 * queues. The third worker is the only one that is free. */
enum { TURNS = 3 };
static _Atomic int g_turn, g_started, g_out_of_order, g_let_go;
static int g_jobs;
static void in_order(void *arg) {
    if (atomic_fetch_add(&g_started, 1) != (int)(intptr_t)arg) atomic_fetch_add(&g_out_of_order, 1);
}
static void submit_in_turn(int me) {
    for (int i = me; i < g_jobs; i += TURNS) {
        until(&g_turn, i);
        Iron_pool_submit(g_pool, in_order, (void *)(intptr_t)i);
        atomic_store(&g_turn, i + 1);
    }
}
static void submitter(void *arg) {
    submit_in_turn((int)(intptr_t)arg);
    until(&g_started, g_jobs);
}
static void held(void *arg) {
    (void)arg;
    until(&g_let_go, 1);
}

static void order_of_three(bool taken_meanwhile) {
    g_jobs = rounds(30000, 24);
    atomic_store(&g_turn, 0);
    atomic_store(&g_started, 0);
    atomic_store(&g_out_of_order, 0);
    atomic_store(&g_let_go, taken_meanwhile);
    g_pool = Iron_pool_create("test-turns", TURNS);
    Iron_pool_submit(g_pool, held, NULL);
    Iron_pool_submit(g_pool, submitter, (void *)1);
    Iron_pool_submit(g_pool, submitter, (void *)2);
    submit_in_turn(0);
    until(&g_turn, g_jobs);
    atomic_store(&g_let_go, 1);
    Iron_pool_barrier(g_pool);
    Iron_pool_destroy(g_pool);
    TEST_ASSERT_EQUAL_INT(g_jobs, atomic_load(&g_started));
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&g_out_of_order));
}

/* The jobs wait until all are there. */
void test_order_of_jobs_that_wait(void) { order_of_three(false); }
/* The free worker takes them while they come. */
void test_order_of_jobs_that_come(void) { order_of_three(true); }

/* The second queue of a pool gets its first job while a worker is about to
 * take from the first queue, which was the only one until then: that job is
 * older than the one that comes into the first queue after it. One worker
 * runs `first` and one `second_queue` until both have started, so the third
 * takes both. A pool has this moment once, so there are many pools. */
static _Atomic int g_first_runs, g_go_on;
static void first(void *arg) {
    (void)arg;
    atomic_store(&g_first_runs, 1);
    until(&g_started, 2);
}
static void second_queue(void *arg) {
    (void)arg;
    until(&g_go_on, 1);
    Iron_pool_submit(g_pool, in_order, (void *)0);
    atomic_store(&g_go_on, 2);
    until(&g_started, 2);
}
void test_order_when_a_second_queue_begins(void) {
    atomic_store(&g_out_of_order, 0);
    for (int r = 0, n = rounds(100, 12); r < n; r++) {
        atomic_store(&g_started, 0);
        atomic_store(&g_first_runs, 0);
        atomic_store(&g_go_on, 0);
        g_pool = Iron_pool_create("test-second", 3);
        Iron_pool_submit(g_pool, second_queue, NULL);
        Iron_pool_submit(g_pool, first, NULL);
        until(&g_first_runs, 1);
        atomic_store(&g_go_on, 1);
        until(&g_go_on, 2);
        Iron_pool_submit(g_pool, in_order, (void *)1);
        Iron_pool_barrier(g_pool);
        Iron_pool_destroy(g_pool);
    }
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&g_out_of_order));
}

/* Jobs that a worker submits run beside it, one on each other worker: they
 * all wait for each other. A worker left asleep hangs the test. */
enum { MEETING = 4 };
static _Atomic int g_met;
static void meet(void *arg) {
    atomic_fetch_add(&g_met, 1);
    until(&g_met, (int)(intptr_t)arg);
}
static void call_meeting(void *arg) {
    for (int i = 1; i < MEETING; i++) Iron_pool_submit(g_pool, meet, arg);
    meet(arg);
}
void test_worker_wakes_others_for_its_jobs(void) {
    g_pool = Iron_pool_create("test-meet", MEETING);
    atomic_store(&g_met, 0);
    for (int r = 1, n = rounds(3000, 6); r <= n; r++) {
        Iron_pool_submit(g_pool, call_meeting, (void *)(intptr_t)(r * MEETING));
        until(&g_met, r * MEETING);
    }
    Iron_pool_barrier(g_pool);
    Iron_pool_destroy(g_pool);
}

/* Each worker submits one job while all workers are here. The starts
 * observed by each must advance by one, not by MEETING (#3614). No job
 * can finish until all the readings have been taken. */
static _Atomic int g_arrived, g_sampled, g_submitted, g_read;
static uint64_t g_delta[MEETING];
static void submit_at_meeting(void *arg) {
    int i = (int)(intptr_t)arg;
    atomic_fetch_add(&g_arrived, 1);
    until(&g_arrived, MEETING);
    uint64_t before = iron_pool_test_starts();
    atomic_fetch_add(&g_sampled, 1);
    until(&g_sampled, MEETING);
    Iron_pool_submit(g_pool, held, NULL);
    atomic_fetch_add(&g_submitted, 1);
    until(&g_submitted, MEETING);
    g_delta[i] = iron_pool_test_starts() - before;
    atomic_fetch_add(&g_read, 1);
    until(&g_read, MEETING);
}

void test_jobs_counted_on_the_submitting_workers(void) {
    g_pool = Iron_pool_create("test-counts", MEETING);
    atomic_store(&g_arrived, 0);
    atomic_store(&g_sampled, 0);
    atomic_store(&g_submitted, 0);
    atomic_store(&g_read, 0);
    atomic_store(&g_let_go, 1);
    for (int i = 0; i < MEETING; i++)
        Iron_pool_submit(g_pool, submit_at_meeting, (void *)(intptr_t)i);
    TEST_ASSERT_FALSE(iron_runtime_tasks_running());
    Iron_pool_destroy(g_pool);
    for (int i = 0; i < MEETING; i++) TEST_ASSERT_EQUAL_UINT64(1, g_delta[i]);
}

/* The barrier waits for jobs that jobs submit, on whatever worker each of
 * them runs, and nothing starts after it. */
static _Atomic int g_ran;
static void chain(void *arg) {
    intptr_t left = (intptr_t)arg;
    if (left > 0) Iron_pool_submit(g_pool, chain, (void *)(left - 1));
    if (left > 0 && left % 4 == 0) Iron_pool_submit(g_pool, chain, (void *)0);
    atomic_fetch_add(&g_ran, 1);
}
void test_barrier_waits_for_jobs_of_jobs(void) {
    for (int workers = 1; workers <= 3; workers++) {
        g_pool = Iron_pool_create("test-chain", workers);
        for (int r = 0, n = rounds(3000, 4); r < n; r++) {
            atomic_store(&g_ran, 0);
            Iron_pool_submit(g_pool, chain, (void *)8);
            Iron_pool_submit(g_pool, chain, (void *)8);
            Iron_pool_barrier(g_pool);
            TEST_ASSERT_EQUAL_INT(22, atomic_load(&g_ran));
        }
        Iron_pool_destroy(g_pool);
    }
}

/* The end of a pool with jobs that still submit. */
void test_end_with_jobs_of_jobs(void) {
    for (int r = 0, n = rounds(500, 4); r < n; r++) {
        atomic_store(&g_ran, 0);
        g_pool = Iron_pool_create("test-end", 3);
        for (int i = 0; i < 3; i++) Iron_pool_submit(g_pool, chain, (void *)8);
        Iron_pool_barrier(g_pool);
        Iron_pool_destroy(g_pool);
        TEST_ASSERT_EQUAL_INT(33, atomic_load(&g_ran));
    }
}

/* The queue of a worker is swept and grows while others take from it. */
static void nothing(void *arg) { (void)arg; atomic_fetch_add(&g_ran, 1); }
static Iron_Handle *start_task(void (*fn)(void *), void *arg) {
    return iron_handle_start(g_pool, fn, NULL, arg, false);
}
static void end_task(Iron_Handle *h) {
    Iron_handle_wait(h);
    Iron_handle_destroy(h);
}
static void many_children(void *arg) {
    enum { N = 300 };
    Iron_Handle *h[N];
    int n = (int)(intptr_t)arg;
    for (int i = 0; i < n; i++) h[i] = start_task(nothing, NULL);
    for (int i = n; i-- > 0;) end_task(h[i]);
    for (int i = 0; i < n; i++) h[i] = start_task(nothing, NULL);
    for (int i = 0; i < n; i++) end_task(h[i]);
}
void test_children_of_several_workers(void) {
    int n = rounds(300, 9);
    g_pool = Iron_pool_create("test-children", 3);
    for (int r = 0, all = rounds(30, 2); r < all; r++) {
        Iron_Handle *h[4];
        atomic_store(&g_ran, 0);
        for (int i = 0; i < 4; i++) h[i] = start_task(many_children, (void *)(intptr_t)n);
        for (int i = 0; i < 4; i++) end_task(h[i]);
        TEST_ASSERT_EQUAL_INT(8 * n, atomic_load(&g_ran));
        TEST_ASSERT_FALSE(iron_runtime_tasks_running());
        Iron_pool_barrier(g_pool);
    }
    Iron_pool_destroy(g_pool);
}

/* The turns of a parallel for, started on a worker and by a thread from
 * outside, with other jobs before and after them in the same queue. */
static void loop_of(void *arg) {
    Iron_PoolGroup group = {0};
    int n = (int)(intptr_t)arg;
    for (int i = 0; i < n; i++) {
        Iron_pool_submit(g_pool, nothing, NULL);
        Iron_pool_submit_group(g_pool, nothing, NULL, &group);
    }
    Iron_pool_group_wait(g_pool, &group);
    TEST_ASSERT_EQUAL_INT(0, group.pending);
}
void test_turns_of_loops_on_several_threads(void) {
    int n = rounds(40, 4);
    g_pool = Iron_pool_create("test-loops", 2);
    for (int r = 0, all = rounds(300, 3); r < all; r++) {
        atomic_store(&g_ran, 0);
        for (int i = 0; i < 3; i++) Iron_pool_submit(g_pool, loop_of, (void *)(intptr_t)n);
        loop_of((void *)(intptr_t)n);
        Iron_pool_barrier(g_pool);
        TEST_ASSERT_EQUAL_INT(8 * n, atomic_load(&g_ran));
        TEST_ASSERT_FALSE(iron_runtime_tasks_running());
    }
    Iron_pool_destroy(g_pool);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_order_of_jobs_that_wait);
    RUN_TEST(test_order_of_jobs_that_come);
    RUN_TEST(test_order_when_a_second_queue_begins);
    RUN_TEST(test_worker_wakes_others_for_its_jobs);
    RUN_TEST(test_jobs_counted_on_the_submitting_workers);
    RUN_TEST(test_barrier_waits_for_jobs_of_jobs);
    RUN_TEST(test_end_with_jobs_of_jobs);
    RUN_TEST(test_children_of_several_workers);
    RUN_TEST(test_turns_of_loops_on_several_threads);
    return UNITY_END();
}
