/* test_runtime_thread_adopt.c: iron_thread_adopt (iron_runtime.h) for a
 * thread the runtime did not start, such as a native library's callback
 * thread running Iron code (the ml module's hooks on LibTorch's device
 * threads, #1100).
 *
 * A thread that enters a scope takes a stack scope number. A runtime
 * thread gives it back when it ends; a foreign thread gives it back only
 * when it was adopted. So after an adopted thread exits, the next thread
 * takes the same number, and after one that was not adopted it does not. */
#include "unity.h"
#include "runtime/iron_runtime.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

void setUp(void) {}
void tearDown(void) {}

typedef struct {
    bool     adopt;
    uint32_t number;
} Run;

static void *body(void *p) {
    Run *r = (Run *)p;
    if (r->adopt) {
        iron_thread_adopt();
        iron_thread_adopt();   /* idempotent */
    }
    uint64_t saved = iron_stack_enter();
    r->number = iron_stack_thread_no();
    iron_stack_leave(saved);
    return NULL;
}

static uint32_t run_thread(bool adopt) {
    Run r = { adopt, 0 };
    pthread_t t;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, body, &r));
    TEST_ASSERT_EQUAL_INT(0, pthread_join(t, NULL));
    TEST_ASSERT_TRUE(r.number != 0);
    return r.number;
}

void test_foreign_thread_keeps_its_number_without_adopt(void) {
    uint32_t a = run_thread(false);
    uint32_t b = run_thread(false);
    TEST_ASSERT_TRUE(a != b);
}

void test_adopted_thread_gives_its_number_back(void) {
    uint32_t a = run_thread(true);
    uint32_t b = run_thread(true);
    TEST_ASSERT_EQUAL_UINT32(a, b);
    uint32_t c = run_thread(false);
    TEST_ASSERT_EQUAL_UINT32(a, c);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_foreign_thread_keeps_its_number_without_adopt);
    RUN_TEST(test_adopted_thread_gives_its_number_back);
    return UNITY_END();
}
