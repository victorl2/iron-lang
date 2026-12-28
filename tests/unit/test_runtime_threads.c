#define _GNU_SOURCE

/* test_runtime_threads.c — Unity tests for Iron threading primitives.
 *
 * Tests Iron_Pool, Iron_Handle, Iron_Channel, Iron_Mutex, and the global pool.
 */

#include "unity.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_spin.h"

#include <stdatomic.h>
#include "support/posix_test.h"
#ifdef __linux__
#include <pthread.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Unity boilerplate ───────────────────────────────────────────────────── */

void setUp(void)    { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

/* ── Helpers ─────────────────────────────────────────────────────────────── */

typedef struct {
    atomic_int *counter;
    int         increment;
} IncrArgs;

static void increment_fn(void *arg) {
    IncrArgs *a = (IncrArgs *)arg;
    atomic_fetch_add(a->counter, a->increment);
}

/* Small busy-work to simulate non-trivial work items */
static void busy_work_fn(void *arg) {
    volatile int *done = (volatile int *)arg;
    /* ~1000 iterations of trivial arithmetic */
    volatile long x = 1;
    for (int i = 0; i < 1000; i++) { x *= 2; x /= 2; }
    (void)x;
    atomic_store((atomic_int *)done, 1);
}

/* ── Iron_Pool tests ─────────────────────────────────────────────────────── */

void test_pool_create_destroy(void) {
    Iron_Pool *pool = Iron_pool_create("test-cd", 2);
    TEST_ASSERT_NOT_NULL(pool);
    Iron_pool_destroy(pool);
    /* Should not crash */
}

void test_pool_submit_single(void) {
    Iron_Pool  *pool = Iron_pool_create("test-single", 2);
    atomic_int  counter;
    atomic_init(&counter, 0);

    IncrArgs args = { &counter, 1 };
    Iron_pool_submit(pool, increment_fn, &args);
    Iron_pool_barrier(pool);

    TEST_ASSERT_EQUAL_INT(1, atomic_load(&counter));
    Iron_pool_destroy(pool);
}

void test_pool_submit_many(void) {
    Iron_Pool  *pool = Iron_pool_create("test-many", 4);
    atomic_int  counter;
    atomic_init(&counter, 0);

    /* We need 100 separate arg structs since each points to counter */
    static IncrArgs all_args[100];
    for (int i = 0; i < 100; i++) {
        all_args[i].counter   = &counter;
        all_args[i].increment = 1;
        Iron_pool_submit(pool, increment_fn, &all_args[i]);
    }
    Iron_pool_barrier(pool);

    TEST_ASSERT_EQUAL_INT(100, atomic_load(&counter));
    Iron_pool_destroy(pool);
}

void test_pool_barrier_waits(void) {
    Iron_Pool  *pool = Iron_pool_create("test-barrier", 2);
    static atomic_int done_flags[10];

    for (int i = 0; i < 10; i++) {
        atomic_init(&done_flags[i], 0);
        Iron_pool_submit(pool, busy_work_fn, &done_flags[i]);
    }
    Iron_pool_barrier(pool);

    for (int i = 0; i < 10; i++) {
        TEST_ASSERT_EQUAL_INT(1, atomic_load(&done_flags[i]));
    }
    Iron_pool_destroy(pool);
}

void test_pool_thread_count(void) {
    Iron_Pool *pool = Iron_pool_create("test-count", 4);
    TEST_ASSERT_EQUAL_INT(4, Iron_pool_thread_count(pool));
    Iron_pool_destroy(pool);
}

/* ── Iron_Channel tests ──────────────────────────────────────────────────── */

typedef struct {
    Iron_Channel *ch;
    void         *value;
} ChanSendArgs;

static void channel_sender_fn(void *arg) {
    ChanSendArgs *a = (ChanSendArgs *)arg;
    Iron_channel_send(a->ch, a->value);
}

void test_channel_send_recv(void) {
    Iron_Channel *ch = Iron_channel_create(1);
    int value = 42;

    /* Send from a separate thread, recv on main thread */
    ChanSendArgs args = { ch, &value };
    Iron_Handle *h = Iron_handle_create(channel_sender_fn, &args, NULL);

    void *received = Iron_channel_recv(ch);
    Iron_handle_wait(h);
    Iron_handle_destroy(h);

    TEST_ASSERT_EQUAL_PTR(&value, received);
    Iron_channel_destroy(ch);
}

void test_channel_blocking(void) {
    Iron_Channel *ch = Iron_channel_create(2);
    int a = 100, b = 200;

    /* Send two items from two threads */
    ChanSendArgs args_a = { ch, &a };
    ChanSendArgs args_b = { ch, &b };
    Iron_Handle *ha = Iron_handle_create(channel_sender_fn, &args_a, NULL);
    Iron_Handle *hb = Iron_handle_create(channel_sender_fn, &args_b, NULL);

    Iron_handle_wait(ha);
    Iron_handle_wait(hb);
    Iron_handle_destroy(ha);
    Iron_handle_destroy(hb);

    void *r1 = Iron_channel_recv(ch);
    void *r2 = Iron_channel_recv(ch);

    /* Both a and b should have arrived (order not guaranteed) */
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_NOT_NULL(r2);
    int v1 = *(int *)r1;
    int v2 = *(int *)r2;
    TEST_ASSERT_TRUE((v1 == 100 && v2 == 200) || (v1 == 200 && v2 == 100));

    Iron_channel_destroy(ch);
}

void test_channel_try_recv_empty(void) {
    Iron_Channel *ch = Iron_channel_create(4);
    void *out = NULL;
    bool got = Iron_channel_try_recv(ch, &out);
    TEST_ASSERT_FALSE(got);
    TEST_ASSERT_NULL(out);
    Iron_channel_destroy(ch);
}

void test_channel_try_recv_has_item(void) {
    Iron_Channel *ch = Iron_channel_create(4);
    int value = 77;
    Iron_channel_send(ch, &value);

    void *out = NULL;
    bool got = Iron_channel_try_recv(ch, &out);
    TEST_ASSERT_TRUE(got);
    TEST_ASSERT_EQUAL_PTR(&value, out);

    Iron_channel_destroy(ch);
}

/* Items of 24 bytes cross in order while the ring wraps and grows: a ring
 * starts at 64 KiB, which is 2730 of them (#3542). */
typedef struct { int64_t n, twice, thrice; } Wide;

static void wide_put(Iron_Channel *ch, int64_t n) {
    Wide w = { n, 2 * n, 3 * n };
    Iron_channel_put(ch, &w);
}

static void wide_expect(Iron_Channel *ch, int64_t n) {
    Wide w = {0};
    Iron_channel_take(ch, &w);
    if (w.n != n || w.twice != 2 * n || w.thrice != 3 * n) {
        TEST_ASSERT_EQUAL_INT64(n, w.n);
        TEST_FAIL_MESSAGE("an item came out changed");
    }
}

void test_channel_ring_grows_in_order(void) {
    enum { CAPACITY = 100000 };
    Iron_Channel *ch = Iron_channel_create_of(CAPACITY, sizeof(Wide));
    int64_t in = 0, out = 0;
    /* the oldest item is not at the start of the ring when it grows */
    for (int i = 0; i < 2000; i++) wide_put(ch, in++);
    for (int i = 0; i < 1999; i++) wide_expect(ch, out++);
    while (in - out < CAPACITY) wide_put(ch, in++);
    /* full: one out, one in, once around */
    for (int i = 0; i < CAPACITY + 10; i++) {
        wide_expect(ch, out++);
        wide_put(ch, in++);
    }
    while (out < in) wide_expect(ch, out++);
    void *none;
    TEST_ASSERT_FALSE(Iron_channel_try_recv(ch, &none));
    Iron_channel_destroy(ch);
}

static int64_t g_dropped;
static void wide_drop(void *item) { g_dropped += ((Wide *)item)->n; }

void test_channel_drops_what_nobody_received(void) {
    Iron_Channel *ch = Iron_channel_create_of(4, sizeof(Wide));
    for (int64_t n = 1; n <= 4; n++) wide_put(ch, n);
    wide_expect(ch, 1);
    wide_expect(ch, 2);
    wide_put(ch, 10);       /* in the first slot again */
    g_dropped = 0;
    Iron_channel_destroy_with(ch, wide_drop);
    TEST_ASSERT_EQUAL_INT64(3 + 4 + 10, g_dropped);
}

/* Senders and receivers that all have to sleep: a wake-up that is skipped
 * because nobody seemed to wait would leave the test hanging. */
enum { CROWD = 4, CROWD_ITEMS = 5000 };
static Iron_Channel *g_crowd;
static _Atomic int64_t g_crowd_sum;

static void crowd_sender(void *arg) {
    (void)arg;
    for (int64_t n = 1; n <= CROWD_ITEMS; n++) wide_put(g_crowd, n);
}
static void crowd_receiver(void *arg) {
    (void)arg;
    for (int i = 0; i < CROWD_ITEMS; i++) {
        Wide w;
        Iron_channel_take(g_crowd, &w);
        atomic_fetch_add(&g_crowd_sum, w.thrice - w.twice);
    }
}

/* A close (#3611): what is queued comes out, put says that its item stayed
 * out, and what was written before the close is seen after take says that
 * nothing comes any more (the thread sanitizer looks at `plain`). */
typedef struct {
    Iron_Channel *ch;
    int           plain;
} CloseArgs;

static void close_after_a_write(void *arg) {
    CloseArgs *a = (CloseArgs *)arg;
    a->plain = 7;
    Iron_channel_close(a->ch);
}

void test_channel_close(void) {
    int v = 1, out = 0;
    Iron_Channel *ch = Iron_channel_create_of(2, sizeof(int));
    TEST_ASSERT_TRUE(Iron_channel_put(ch, &v));
    Iron_channel_close(ch);
    Iron_channel_close(ch);
    v = 2;
    TEST_ASSERT_FALSE(Iron_channel_put(ch, &v));
    TEST_ASSERT_FALSE(Iron_channel_send_or_stop(ch, &v));
    TEST_ASSERT_TRUE(Iron_channel_take(ch, &out));
    TEST_ASSERT_EQUAL_INT(1, out);
    TEST_ASSERT_FALSE(Iron_channel_take(ch, &out));
    TEST_ASSERT_FALSE(Iron_channel_next(ch, &out));
    TEST_ASSERT_FALSE(Iron_channel_recv_or_stop(ch, &out));
    TEST_ASSERT_EQUAL_INT(1, out);
    Iron_channel_destroy(ch);

    for (int i = 0; i < 200; i++) {
        CloseArgs args = {Iron_channel_create_of(1, sizeof(int)), 0};
        Iron_Handle *h = Iron_handle_create(close_after_a_write, &args, NULL);
        TEST_ASSERT_FALSE(Iron_channel_next(args.ch, &out));
        TEST_ASSERT_EQUAL_INT(7, args.plain);
        Iron_handle_wait(h);
        Iron_handle_destroy(h);
        Iron_channel_destroy(args.ch);
    }
}

void test_channel_many_senders_and_receivers(void) {
    g_crowd = Iron_channel_create_of(2, sizeof(Wide));
    atomic_store(&g_crowd_sum, 0);
    Iron_Handle *h[2 * CROWD];
    for (int i = 0; i < CROWD; i++) {
        h[2 * i]     = Iron_handle_create(crowd_sender, NULL, NULL);
        h[2 * i + 1] = Iron_handle_create(crowd_receiver, NULL, NULL);
    }
    for (int i = 0; i < 2 * CROWD; i++) {
        Iron_handle_wait(h[i]);
        Iron_handle_destroy(h[i]);
    }
    Iron_channel_destroy(g_crowd);
    TEST_ASSERT_EQUAL_INT64((int64_t)CROWD * CROWD_ITEMS * (CROWD_ITEMS + 1) / 2,
                            atomic_load(&g_crowd_sum));
}

/* ── Iron_Mutex tests ────────────────────────────────────────────────────── */

void test_mutex_lock_unlock(void) {
    int initial = 42;
    Iron_Mutex *m = Iron_mutex_create(&initial, sizeof(int));
    TEST_ASSERT_NOT_NULL(m);

    int *val = (int *)Iron_mutex_lock(m);
    TEST_ASSERT_EQUAL_INT(42, *val);
    *val = 99;
    Iron_mutex_unlock(m);

    val = (int *)Iron_mutex_lock(m);
    TEST_ASSERT_EQUAL_INT(99, *val);
    Iron_mutex_unlock(m);

    Iron_mutex_destroy(m);
}

typedef struct {
    Iron_Mutex *mutex;
    int         increments;
} MutexIncrArgs;

static void mutex_incr_fn(void *arg) {
    MutexIncrArgs *a = (MutexIncrArgs *)arg;
    for (int i = 0; i < a->increments; i++) {
        int *val = (int *)Iron_mutex_lock(a->mutex);
        (*val)++;
        Iron_mutex_unlock(a->mutex);
    }
}

void test_mutex_concurrent(void) {
    int initial = 0;
    Iron_Mutex *m = Iron_mutex_create(&initial, sizeof(int));

    /* 10 threads each increment the counter 100 times */
    const int NTHREADS = 10;
    const int ITERS    = 100;
    Iron_Handle *handles[10];
    MutexIncrArgs args[10];

    for (int i = 0; i < NTHREADS; i++) {
        args[i].mutex      = m;
        args[i].increments = ITERS;
        handles[i]         = Iron_handle_create(mutex_incr_fn, &args[i], NULL);
    }

    for (int i = 0; i < NTHREADS; i++) {
        Iron_handle_wait(handles[i]);
        Iron_handle_destroy(handles[i]);
    }

    int *final = (int *)Iron_mutex_lock(m);
    int result = *final;
    Iron_mutex_unlock(m);

    TEST_ASSERT_EQUAL_INT(NTHREADS * ITERS, result);
    Iron_mutex_destroy(m);
}

/* ── Iron_Handle tests ───────────────────────────────────────────────────── */

static atomic_int g_handle_executed;

static void handle_task_fn(void *arg) {
    (void)arg;
    atomic_store(&g_handle_executed, 1);
}

void test_handle_create_wait(void) {
    atomic_init(&g_handle_executed, 0);
    Iron_Handle *h = Iron_handle_create(handle_task_fn, NULL, NULL);
    TEST_ASSERT_NOT_NULL(h);
    Iron_handle_wait(h);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&g_handle_executed));
    Iron_handle_destroy(h);
}

#ifdef __linux__
static atomic_int g_stack_nohuge;

static void inspect_stack_mapping(void *arg) {
    (void)arg;
    pthread_attr_t attr;
    void *stack = NULL;
    size_t stack_size = 0;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return;
    if (pthread_attr_getstack(&attr, &stack, &stack_size) != 0) {
        pthread_attr_destroy(&attr);
        return;
    }
    pthread_attr_destroy(&attr);
    unsigned long address = (unsigned long)(uintptr_t)stack + stack_size / 2;
    FILE *maps = fopen("/proc/self/smaps", "r");
    if (!maps) return;
    char line[512];
    int contains = 0;
    while (fgets(line, sizeof line, maps)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx", &lo, &hi) == 2) {
            contains = address >= lo && address < hi;
        } else if (contains && strncmp(line, "VmFlags:", 8) == 0) {
            if (strstr(line, " nh") != NULL) atomic_store(&g_stack_nohuge, 1);
            break;
        }
    }
    fclose(maps);
}

void test_worker_stack_disables_huge_pages(void) {
    atomic_init(&g_stack_nohuge, 0);
    Iron_Handle *h = Iron_handle_create(inspect_stack_mapping, NULL, NULL);
    TEST_ASSERT_NOT_NULL(h);
    Iron_handle_wait(h);
    Iron_handle_destroy(h);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, atomic_load(&g_stack_nohuge),
                                  "Linux worker stack must have MADV_NOHUGEPAGE");
}
#endif

/* ── Global pool tests ───────────────────────────────────────────────────── */

void test_global_pool_exists(void) {
    /* iron_runtime_init() (setUp) should have created the global pool */
    TEST_ASSERT_NOT_NULL(Iron_global_pool);
    TEST_ASSERT_GREATER_THAN(0, Iron_pool_thread_count(Iron_global_pool));
}

/* ── Tasks on a pool (#3546) ─────────────────────────────────────────────── */

static Iron_Pool *g_pool;
static _Atomic int64_t g_sum;

static void add_one(void *arg) { atomic_fetch_add(&g_sum, (int64_t)(intptr_t)arg); }

static Iron_Handle *start_on_pool(void (*fn)(void *), void *arg) {
    return iron_handle_start(g_pool, fn, NULL, arg, false);
}

static void end_task(Iron_Handle *h) {
    Iron_handle_wait(h);
    Iron_handle_destroy(h);
}

/* The only worker awaits what it starts: it has to run each child itself,
 * the newest first, the oldest first and one at a time. */
static void parent_of_many(void *arg) {
    (void)arg;
    enum { N = 1000 };
    static Iron_Handle *h[N];
    for (int i = 0; i < N; i++) h[i] = start_on_pool(add_one, (void *)1);
    for (int i = N; i-- > 0;) end_task(h[i]);
    for (int i = 0; i < N; i++) h[i] = start_on_pool(add_one, (void *)1);
    for (int i = 0; i < N; i++) end_task(h[i]);
    for (int i = 0; i < 100000; i++) end_task(start_on_pool(add_one, (void *)1));
}

void test_pool_worker_awaits_its_children(void) {
    g_pool = Iron_pool_create("test-parent", 1);
    atomic_store(&g_sum, 0);
    end_task(start_on_pool(parent_of_many, NULL));
    TEST_ASSERT_EQUAL_INT64(102000, atomic_load(&g_sum));
    /* what the worker ran out of turn left nothing behind to wait for */
    Iron_pool_barrier(g_pool);
    Iron_pool_destroy(g_pool);
}

/* A tree of tasks on more workers than one: a child is claimed by the
 * worker that takes it from the queue or by its parent, never by both. */
static void tree_node(void *arg) {
    intptr_t depth = (intptr_t)arg;
    atomic_fetch_add(&g_sum, 1);
    if (depth == 0) return;
    Iron_Handle *left = start_on_pool(tree_node, (void *)(depth - 1));
    Iron_Handle *right = start_on_pool(tree_node, (void *)(depth - 1));
    end_task(left);
    end_task(right);
}

void test_pool_tree_runs_every_task_once(void) {
    for (int workers = 1; workers <= 4; workers++) {
        g_pool = Iron_pool_create("test-tree", workers);
        atomic_store(&g_sum, 0);
        end_task(start_on_pool(tree_node, (void *)13));
        Iron_pool_destroy(g_pool);
        TEST_ASSERT_EQUAL_INT64((1 << 14) - 1, atomic_load(&g_sum));
    }
}

/* Jobs with and without a handle start in the order they were submitted. */
static int g_order[300];
static int g_order_count;
static void note_order(void *arg) { g_order[g_order_count++] = (int)(intptr_t)arg; }

void test_pool_starts_jobs_in_order(void) {
    g_pool = Iron_pool_create("test-order", 1);
    g_order_count = 0;
    Iron_Handle *h[300] = {0};
    for (int i = 0; i < 300; i++) {
        if (i % 3 == 0) Iron_pool_submit(g_pool, note_order, (void *)(intptr_t)i);
        else h[i] = start_on_pool(note_order, (void *)(intptr_t)i);
    }
    for (int i = 0; i < 300; i++) if (h[i]) end_task(h[i]);
    Iron_pool_destroy(g_pool);
    TEST_ASSERT_EQUAL_INT(300, g_order_count);
    for (int i = 0; i < 300; i++) TEST_ASSERT_EQUAL_INT(i, g_order[i]);
}

/* As many jobs as the pool has workers wait for each other: all of them
 * must be running at once, however the submits and the workers that go to
 * sleep or come back meet. One wake-up too few hangs the test. */
enum { MEETING = 4 };
static _Atomic int g_met;
static void meet(void *arg) {
    int all = (int)(intptr_t)arg;
    atomic_fetch_add(&g_met, 1);
    unsigned round = 0;
    while (atomic_load(&g_met) < all) iron_spin_wait(&round);
}

void test_pool_wakes_a_worker_for_every_job(void) {
    g_pool = Iron_pool_create("test-meet", MEETING);
    atomic_store(&g_met, 0);
    for (int round = 1; round <= 3000; round++) {
        Iron_Handle *h[MEETING];
        for (int i = 0; i < MEETING; i++) h[i] = start_on_pool(meet, (void *)(intptr_t)(round * MEETING));
        for (int i = 0; i < MEETING; i++) end_task(h[i]);
    }
    Iron_pool_destroy(g_pool);
}

/* A handle is let go of while its task runs, ends or waits in the queue. */
void test_pool_tasks_without_a_handle(void) {
    g_pool = Iron_pool_create("test-detach", 3);
    atomic_store(&g_sum, 0);
    for (int i = 0; i < 20000; i++) iron_handle_detach(start_on_pool(add_one, (void *)1));
    Iron_pool_barrier(g_pool);
    TEST_ASSERT_EQUAL_INT64(20000, atomic_load(&g_sum));
    for (int i = 0; i < 200; i++) iron_handle_detach(Iron_handle_create(add_one, (void *)1, NULL));
    Iron_pool_destroy(g_pool);
    unsigned round = 0;
    while (atomic_load(&g_sum) < 20200) iron_spin_wait(&round);
}

/* A job that names nothing runs under the pool's name, whatever the task
 * before it was called, and a waiting worker has its own name back after
 * the child it ran. */
static iron_thread_name_t g_names[2];
static void named_child(void *arg) { (void)arg; iron_thread_set_name("child"); }
static void named_parent(void *arg) {
    (void)arg;
    iron_thread_set_name("parent");
    end_task(start_on_pool(named_child, NULL));
    iron_thread_get_name(&g_names[0]);
}
static void unnamed_job(void *arg) { iron_thread_get_name((iron_thread_name_t *)arg); }

void test_pool_thread_names(void) {
    g_pool = Iron_pool_create("test-names", 1);
    Iron_Handle *h = start_on_pool(named_parent, NULL);
    Iron_pool_submit(g_pool, unnamed_job, &g_names[1]);
    end_task(h);
    Iron_pool_destroy(g_pool);
    TEST_ASSERT_EQUAL_STRING("parent", g_names[0].text);
    TEST_ASSERT_EQUAL_STRING("test-names", g_names[1].text);
}

/* ── main ────────────────────────────────────────────────────────────────── */

int main(void) {
    UNITY_BEGIN();

    /* Iron_Pool */
    RUN_TEST(test_pool_create_destroy);
    RUN_TEST(test_pool_submit_single);
    RUN_TEST(test_pool_submit_many);
    RUN_TEST(test_pool_barrier_waits);
    RUN_TEST(test_pool_thread_count);

    /* Iron_Channel */
    RUN_TEST(test_channel_send_recv);
    RUN_TEST(test_channel_blocking);
    RUN_TEST(test_channel_try_recv_empty);
    RUN_TEST(test_channel_try_recv_has_item);
    RUN_TEST(test_channel_close);
    RUN_TEST(test_channel_ring_grows_in_order);
    RUN_TEST(test_channel_drops_what_nobody_received);
    RUN_TEST(test_channel_many_senders_and_receivers);

    /* Iron_Mutex */
    RUN_TEST(test_mutex_lock_unlock);
    RUN_TEST(test_mutex_concurrent);

    /* Iron_Handle */
    RUN_TEST(test_handle_create_wait);
#ifdef __linux__
    RUN_TEST(test_worker_stack_disables_huge_pages);
#endif

    /* Tasks on a pool */
    RUN_TEST(test_pool_worker_awaits_its_children);
    RUN_TEST(test_pool_tree_runs_every_task_once);
    RUN_TEST(test_pool_starts_jobs_in_order);
    RUN_TEST(test_pool_wakes_a_worker_for_every_job);
    RUN_TEST(test_pool_tasks_without_a_handle);
    RUN_TEST(test_pool_thread_names);

    /* Global pool */
    RUN_TEST(test_global_pool_exists);

    return UNITY_END();
}
