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

int main(void) {
    iron_runtime_init(0, NULL);
    UNITY_BEGIN();
    RUN_TEST(test_a_task_run_by_its_waiter_does_not_see_its_entries);
    RUN_TEST(test_an_awaited_task_is_given_what_its_starter_was_lent);
    RUN_TEST(test_a_task_awaited_after_the_call_writes_freely);
    RUN_TEST(test_each_start_is_given_what_is_in_force);
    return UNITY_END();
}
