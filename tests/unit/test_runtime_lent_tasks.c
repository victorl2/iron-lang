/* test_runtime_lent_tasks.c: the bytes a running call was lent, as a task
 * is given them (#3029, iron_heap_track.c, iron_threads.c). What stops the
 * program is run by tests/integration/lent_list_changed/matrix.py (task_). */
#include "runtime/iron_runtime.h"
#include "unity.h"

static int64_t s_block[8];
static int64_t s_other[8];
static bool s_hit, s_hit_other;

void setUp(void) { s_hit = s_hit_other = false; }
void tearDown(void) {}

static void asks(void *arg) {
    (void)arg;
    s_hit = iron_lent_range_hit(&s_block[1]);
    s_hit_other = iron_lent_range_hit(&s_other[1]);
}

/* A worker waits for a task of its own pool that no worker has taken, and
 * runs it meanwhile. The task was started before the worker was lent
 * anything: it is not asked about what the worker reads now, as it would
 * not be on another worker, and neither is the join. */
static void waits_under_a_lend(void *arg) {
    Iron_Pool *pool = arg;
    Iron_Handle *child = iron_handle_start(pool, asks, NULL, NULL, false);
    int key = 0;
    iron_lent_range_pin(&key, s_block, sizeof(s_block));
    iron_future_await(child);
    TEST_ASSERT_TRUE(iron_lent_range_hit(&s_block[1]));     /* its own again */
    iron_lent_ranges_end(&key);
    TEST_ASSERT_EQUAL_UINT32(0, iron_lent_range_count);
    TEST_ASSERT_EQUAL_UINT64(0, iron_lent_range_span);
}

void test_a_task_run_by_its_waiter_does_not_see_its_entries(void) {
    Iron_Pool *pool = Iron_pool_create("one", 1);
    Iron_Handle *parent = iron_handle_start(pool, waits_under_a_lend, NULL, pool, false);
    iron_future_await(parent);
    Iron_pool_destroy(pool);
    TEST_ASSERT_FALSE(s_hit);
}

/* A task its block always waits for stops at the write; the mark is that of
 * one start. */
void test_an_awaited_task_is_given_what_its_starter_was_lent(void) {
    int key = 0;
    iron_lent_range_pin(&key, s_block, sizeof(s_block));
    iron_lent_task_awaited = true;
    Iron_Handle *t = Iron_handle_create(asks, NULL, NULL);
    iron_future_await(t);
    TEST_ASSERT_TRUE(s_hit);
    TEST_ASSERT_FALSE(s_hit_other);
    TEST_ASSERT_FALSE(iron_lent_task_awaited);
    iron_lent_ranges_end(&key);
}

/* Any other task writes on. When the call has ended by the time it is
 * waited for, nothing stops, also where the next call uses the same key
 * and the same bytes. */
void test_a_task_awaited_after_the_call_writes_freely(void) {
    int key = 0;
    iron_lent_range_pin(&key, s_block, sizeof(s_block));
    Iron_Handle *t = Iron_handle_create(asks, NULL, NULL);
    iron_lent_ranges_end(&key);
    iron_lent_range_pin(&key, s_block, sizeof(s_block));
    iron_future_await(t);
    TEST_ASSERT_FALSE(s_hit);
    iron_lent_ranges_end(&key);
}

/* Many starts under one lend, entries added and ended between them. */
void test_each_start_is_given_what_is_in_force(void) {
    int one = 0, two = 0;
    iron_lent_range_pin(&one, s_block, sizeof(s_block));
    for (int i = 0; i < 40; i++) {
        bool both = i % 3 == 0;
        if (both) iron_lent_range_pin(&two, s_other, sizeof(s_other));
        for (int k = 0; k < 2; k++) {
            iron_lent_task_awaited = true;
            iron_future_await(Iron_handle_create(asks, NULL, NULL));
            TEST_ASSERT_TRUE(s_hit);
            TEST_ASSERT_EQUAL(both, s_hit_other);
        }
        if (both) iron_lent_ranges_end(&two);
    }
    iron_lent_ranges_end(&one);
    iron_future_await(Iron_handle_create(asks, NULL, NULL));
    TEST_ASSERT_FALSE(s_hit);
}

/* What a thread tells and learns (#3088). The snapshots are given from one
 * thread to another by hand here. */
static void *s_told;
static bool s_learned;

static void learns_and_writes(void *arg) {
    (void)arg;
    s_learned = iron_lent_learn(s_told);
    s_hit = iron_lent_range_hit(&s_block[7]);       /* noted, not stopped */
    s_hit_other = iron_lent_range_hit(&s_other[1]);
}
static void learns(void *arg) { (void)arg; s_learned = iron_lent_learn(s_told); }

/* The write of a thread that was told of the entry by a message comes back
 * with what it tells, and stops only while the entry is in force. */
void test_a_write_after_a_message_is_told(void) {
    for (int ended = 0; ended < 2; ended++) {
        int key = 0;
        Iron_Handle *t;
        iron_lent_range_pin(&key, s_block, sizeof(s_block[0]));
        iron_lent_range_pin(&key, &s_block[4], 4 * sizeof(s_block[0]));
        s_told = iron_lent_tell();
        TEST_ASSERT_NOT_NULL(s_told);
        /* (the start tells as well: the entries are hidden from it here) */
        IronLentTask was = iron_lent_task_begin(NULL, false);
        t = Iron_handle_create(learns_and_writes, NULL, NULL);
        TEST_ASSERT_NULL(iron_lent_task_end(was, NULL));
        Iron_handle_wait(t);
        TEST_ASSERT_FALSE(s_learned);
        TEST_ASSERT_FALSE(s_hit);
        TEST_ASSERT_FALSE(s_hit_other);
        iron_lent_told_free(s_told);
        s_told = t->lent;
        t->lent = NULL;
        Iron_handle_destroy(t);
        TEST_ASSERT_NOT_NULL(s_told);
        if (ended) {
            iron_lent_ranges_end(&key);
            iron_lent_range_pin(&key, s_block, sizeof(s_block));
        }
        TEST_ASSERT_EQUAL(!ended, iron_lent_learn(s_told));
        /* A third thread hands it on and does not stop. */
        was = iron_lent_task_begin(NULL, false);
        iron_future_await(Iron_handle_create(learns, NULL, NULL));
        TEST_ASSERT_FALSE(s_learned);
        iron_lent_told_free(iron_lent_task_end(was, NULL));
        iron_lent_told_free(s_told);
        iron_lent_ranges_end(&key);
        TEST_ASSERT_EQUAL_UINT64(0, iron_lent_range_span);
        TEST_ASSERT_NULL(iron_lent_tell());
    }
}

/* Two that are put together say what either says. */
void test_what_two_tasks_tell_is_put_together(void) {
    int one = 0, two = 0;
    iron_lent_range_pin(&one, s_block, sizeof(s_block));
    iron_lent_range_pin(&two, s_other, sizeof(s_other));
    void *given = iron_lent_tell(), *sum = NULL;
    TEST_ASSERT_EQUAL_PTR(given, iron_lent_tell());         /* the same one */
    iron_lent_told_free(given);
    const int64_t *at[] = { &s_block[0], &s_other[7] };
    for (int i = 0; i < 2; i++) {
        IronLentTask was = iron_lent_task_begin(given, false);
        TEST_ASSERT_FALSE(iron_lent_range_hit(at[i]));
        iron_lent_told_add(&sum, iron_lent_task_end(was, NULL));
    }
    iron_lent_told_free(given);
    /* The first keep ends: what is left of it is forgotten, the write in
     * the bytes of the second is still told. */
    iron_lent_ranges_end(&one);
    TEST_ASSERT_TRUE(iron_lent_learn(sum));
    iron_lent_ranges_end(&two);
    TEST_ASSERT_FALSE(iron_lent_learn(sum));
    iron_lent_told_free(sum);
}

/* A write between two entries is remembered, and an entry that comes there
 * later is found all the same, also one another thread told of. */
void test_a_free_gap_is_forgotten_when_an_entry_comes(void) {
    int one = 0, two = 0;
    iron_lent_range_pin(&one, &s_block[0], sizeof(s_block[0]));
    iron_lent_range_pin(&one, &s_block[6], sizeof(s_block[0]));
    for (int k = 0; k < 8; k++) TEST_ASSERT_EQUAL(k == 0 || k == 6, iron_lent_range_hit(&s_block[k]));
    TEST_ASSERT_FALSE(iron_lent_range_hit(&s_block[3]));
    iron_lent_range_pin(&two, &s_block[3], sizeof(s_block[0]));
    TEST_ASSERT_TRUE(iron_lent_range_hit(&s_block[3]));
    void *told = iron_lent_tell();
    iron_lent_ranges_end(&two);
    TEST_ASSERT_FALSE(iron_lent_range_hit(&s_block[3]));
    iron_lent_told_free(told);
    told = iron_lent_tell();
    IronLentTask was = iron_lent_task_begin(NULL, false);
    iron_lent_range_pin(&two, &s_block[2], sizeof(s_block[0]));
    iron_lent_range_pin(&two, &s_block[7], sizeof(s_block[0]));
    TEST_ASSERT_FALSE(iron_lent_range_hit(&s_block[6]));
    TEST_ASSERT_FALSE(iron_lent_learn(told));
    TEST_ASSERT_FALSE(iron_lent_range_hit(&s_block[6]));    /* noted now */
    iron_lent_ranges_end(&two);
    void *back = iron_lent_task_end(was, NULL);
    TEST_ASSERT_TRUE(iron_lent_learn(back));
    iron_lent_told_free(back);
    iron_lent_told_free(told);
    iron_lent_ranges_end(&one);
}

int main(void) {
    iron_runtime_init(0, NULL);
    UNITY_BEGIN();
    RUN_TEST(test_a_task_run_by_its_waiter_does_not_see_its_entries);
    RUN_TEST(test_an_awaited_task_is_given_what_its_starter_was_lent);
    RUN_TEST(test_a_task_awaited_after_the_call_writes_freely);
    RUN_TEST(test_each_start_is_given_what_is_in_force);
    RUN_TEST(test_a_write_after_a_message_is_told);
    RUN_TEST(test_what_two_tasks_tell_is_put_together);
    RUN_TEST(test_a_free_gap_is_forgotten_when_an_entry_comes);
    return UNITY_END();
}
