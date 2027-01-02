/* test_runtime_grow_pin.c: the pin of a list while one of its elements is
 * lent by value (iron_list_grow_pin, #2310).
 *
 * Generated code relies on each property: the pin answers the check of
 * every operation that frees or moves a buffer (iron_list_is_pinned) and
 * not the check of the operations that take the holds along
 * (iron_list_is_pinned_hard); a buffer that grows takes its pin and the
 * holds that lie in it along; a buffer that another pin holds as well is
 * not let go for the growth; the pin is let go by the address it was
 * taken at, also when the buffer has moved and another list has come to
 * lie at that address, in the order the generated code ends two pins of
 * one operation (the first taken first) and for a pin taken at the same
 * address by an operation further out. */
#include "unity.h"
#include "runtime/iron_runtime.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

typedef struct { int64_t tag; int64_t payload; } Val;

void test_pin_answers_the_checks_that_free_or_move(void) {
    Val *buf = malloc(4 * sizeof(Val));
    TEST_ASSERT_FALSE(iron_list_is_pinned(buf));
    iron_list_grow_pin(buf);
    TEST_ASSERT_TRUE(iron_list_is_pinned(buf));
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(buf));
    TEST_ASSERT_FALSE(iron_list_is_pinned_hard(buf));
    iron_list_grow_unpin(buf);
    TEST_ASSERT_FALSE(iron_list_is_pinned(buf));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    free(buf);
}

void test_pin_and_holds_follow_a_buffer_that_grows(void) {
    size_t old_bytes = 4 * sizeof(Val);
    Val *buf = iron_list_alloc_bytes(old_bytes, _Alignof(Val));
    memset(buf, 0, old_bytes);
    Val key = { 0, 0 };
    iron_list_grow_pin(buf);
    iron_match_hold(&buf[2].payload, &key);
    /* Large enough that the allocator moves the block; when it does not,
     * nothing has to follow and the checks below still hold. */
    Val *grown = iron_list_grow_bytes(buf, old_bytes, 4096 * sizeof(Val), _Alignof(Val));
    TEST_ASSERT_NOT_NULL(grown);
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(grown));
    TEST_ASSERT_TRUE(iron_match_held_in(&grown[2], sizeof(Val)));
    TEST_ASSERT_FALSE(iron_match_held_in(&grown[1], sizeof(Val)));
    if (grown != buf) {
        TEST_ASSERT_FALSE(iron_list_is_grow_pinned(buf));
        TEST_ASSERT_FALSE(iron_match_held_in(buf, old_bytes));
    }
    /* let go by the address the pin was taken at */
    iron_list_grow_unpin(buf);
    TEST_ASSERT_FALSE(iron_list_is_pinned(grown));
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    iron_list_free_bytes(grown, _Alignof(Val));
}

void test_unpinned_buffer_takes_its_holds_along(void) {
    /* The order of a list of interface values is pinned by the registry
     * of the list, not by its own address. */
    size_t old_bytes = 4 * sizeof(Val);
    Val *buf = iron_list_alloc_bytes(old_bytes, _Alignof(Val));
    Val key = { 0, 0 };
    iron_match_hold(&buf[3], &key);
    Val *grown = iron_list_grow_bytes(buf, old_bytes, 4096 * sizeof(Val), _Alignof(Val));
    TEST_ASSERT_NOT_NULL(grown);
    TEST_ASSERT_TRUE(iron_match_held_in(&grown[3], sizeof(Val)));
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    iron_list_free_bytes(grown, _Alignof(Val));
}

void test_buffer_with_another_pin_is_not_let_go(void) {
    Val *buf = malloc(4 * sizeof(Val));
    iron_list_grow_pin(buf);
    iron_list_iter_pin(buf);
    /* the growth is left to the allocator, which stops the program */
    TEST_ASSERT_FALSE(iron_list_grow_begin(buf));
    TEST_ASSERT_TRUE(iron_list_is_pinned(buf));
    iron_list_iter_unpin(buf);
    TEST_ASSERT_TRUE(iron_list_grow_begin(buf));
    /* while it moves, the allocator may free it */
    TEST_ASSERT_FALSE(iron_list_is_pinned(buf));
    iron_list_grow_end(buf, NULL);      /* the allocation failed: still here */
    TEST_ASSERT_TRUE(iron_list_is_pinned(buf));
    iron_list_grow_unpin(buf);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    free(buf);
}

/* Addresses only: nothing is read through them. */
static char spots[4][16];
#define A ((const void *)spots[0])
#define B ((const void *)spots[1])
#define C ((const void *)spots[2])
#define D ((const void *)spots[3])

static void moved(const void *from, const void *to) {
    TEST_ASSERT_TRUE(iron_list_grow_begin(from));
    iron_list_grow_end(from, to);
}

void test_two_pins_of_one_operation_when_an_address_is_reused(void) {
    /* f(xs[0].s, ys[0].s): xs at A, ys at B. Under the call xs grows to C
     * and ys grows into the block xs left. The pins end first taken
     * first, each by the address it was taken at. */
    iron_list_grow_pin(A);
    iron_list_grow_pin(B);
    moved(A, C);
    moved(B, A);
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(C));
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(A));
    iron_list_grow_unpin(A);                       /* xs */
    TEST_ASSERT_FALSE(iron_list_is_grow_pinned(C));
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(A)); /* ys, where it lies now */
    iron_list_grow_unpin(B);                       /* ys */
    TEST_ASSERT_FALSE(iron_list_is_grow_pinned(A));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
}

void test_pin_of_an_outer_operation_at_the_same_address(void) {
    /* An outer call pinned ws at A; ws grew to D. An inner call pins ys,
     * which now lies at A, and ends: the outer pin stays. */
    iron_list_grow_pin(A);
    moved(A, D);
    iron_list_grow_pin(A);
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(A));
    iron_list_grow_unpin(A);                       /* the inner one */
    TEST_ASSERT_FALSE(iron_list_is_grow_pinned(A));
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(D));
    iron_list_grow_unpin(A);                       /* the outer one */
    TEST_ASSERT_FALSE(iron_list_is_grow_pinned(D));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
}

void test_address_a_buffer_has_now_ends_no_pin(void) {
    /* xs pinned at A grew to B. An address that is only where a buffer
     * lies now names no pin. */
    iron_list_grow_pin(A);
    moved(A, B);
    iron_list_grow_unpin(B);
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(B));
    iron_list_grow_unpin(A);
    TEST_ASSERT_FALSE(iron_list_is_grow_pinned(B));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
}

void test_same_list_pinned_twice(void) {
    /* f(xs[0].s, xs[1].s): two pins of one buffer; both follow it. */
    iron_list_grow_pin(A);
    iron_list_grow_pin(A);
    moved(A, C);
    iron_list_grow_unpin(A);
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(C));
    iron_list_grow_unpin(A);
    TEST_ASSERT_FALSE(iron_list_is_grow_pinned(C));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
}

/* While something is held the old block is given back only after the pin
 * and the holds have moved, so it is never the block that comes back: a
 * growth that realloc would do where the block lies gets a new block. No
 * other thread can be handed the old address while a hold is still on it. */
void test_growth_under_a_hold_frees_the_old_block_last(void) {
    size_t old_bytes = 100, bytes = 104;
    char *buf = iron_list_alloc_bytes(old_bytes, 8);
    memset(buf, 7, old_bytes);
    int64_t key = 0;
    iron_list_grow_pin(buf);
    iron_match_hold(buf + 40, &key);
    char *grown = iron_list_grow_bytes(buf, old_bytes, bytes, 8);
    TEST_ASSERT_NOT_NULL(grown);
    TEST_ASSERT_TRUE(grown != buf);
    TEST_ASSERT_EQUAL_INT(7, grown[99]);
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(grown));
    TEST_ASSERT_TRUE(iron_match_held_in(grown + 40, 8));
    TEST_ASSERT_FALSE(iron_match_held_in(grown, 40));
    iron_list_grow_unpin(buf);
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    iron_list_free_bytes(grown, 8);
}

/* The same for storage aligned above 16 bytes. */
void test_growth_under_a_hold_of_aligned_storage(void) {
    size_t old_bytes = 256, bytes = 1024;
    uint16_t stored = 64;
    char *buf = iron_list_alloc_bytes(old_bytes, 64);
    memset(buf, 5, old_bytes);
    int64_t key = 0;
    iron_list_grow_pin(buf);
    iron_match_hold(buf + 128, &key);
    char *grown = iron_list_grow_storage(buf, old_bytes, bytes, 8, &stored);
    TEST_ASSERT_NOT_NULL(grown);
    TEST_ASSERT_TRUE(grown != buf);
    TEST_ASSERT_EQUAL_UINT64(0, (uintptr_t)grown % 64);
    TEST_ASSERT_EQUAL_UINT16(64, stored);
    TEST_ASSERT_EQUAL_INT(5, grown[255]);
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(grown));
    TEST_ASSERT_TRUE(iron_match_held_in(grown + 128, 8));
    iron_list_grow_unpin(buf);
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    iron_list_free_bytes(grown, 64);
}

/* A list kept in columns (#2917): each column moves on its own, then the
 * block. The pin, the hold of a part and the guard of a member follow. */
void test_pin_holds_and_guards_follow_the_columns(void) {
    int64_t *old = calloc(8, sizeof *old), *grown = calloc(16, sizeof *grown);
    Val key = { 0, 0 };
    iron_list_grow_pin(old);
    iron_match_hold(&old[1], &key);                 /* column 0, row 1 */
    iron_lent_guard_object(&key, &old[4 + 1], sizeof *old);     /* column 1, row 1 */
    IRON_LIST_GROW_CHECK(old);
    IRON_LIST_COLUMN_GROWN(&old[0], &grown[0], 4 * sizeof *old);
    IRON_LIST_COLUMN_GROWN(&old[4], &grown[8], 4 * sizeof *old);
    IRON_LIST_COLUMNS_GROWN(old, grown);
    TEST_ASSERT_FALSE(iron_list_is_pinned(old));
    TEST_ASSERT_FALSE(iron_match_held_in(old, 8 * sizeof *old));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(old, 8 * sizeof *old));
    free(old);
    TEST_ASSERT_TRUE(iron_list_is_grow_pinned(grown));
    TEST_ASSERT_TRUE(iron_match_held_in(&grown[1], sizeof *grown));
    TEST_ASSERT_TRUE(iron_lent_guarded_in(&grown[8 + 1], sizeof *grown));
    TEST_ASSERT_FALSE(iron_lent_guarded_in(&grown[8], sizeof *grown));
    iron_list_grow_unpin(old);          /* by the address it was taken at */
    TEST_ASSERT_FALSE(iron_list_is_pinned(grown));
    TEST_ASSERT_NULL(iron_match_unhold(&key));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_lent_guard_count));
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_list_pin_count));
    free(grown);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_pin_answers_the_checks_that_free_or_move);
    RUN_TEST(test_pin_and_holds_follow_a_buffer_that_grows);
    RUN_TEST(test_unpinned_buffer_takes_its_holds_along);
    RUN_TEST(test_buffer_with_another_pin_is_not_let_go);
    RUN_TEST(test_two_pins_of_one_operation_when_an_address_is_reused);
    RUN_TEST(test_pin_of_an_outer_operation_at_the_same_address);
    RUN_TEST(test_address_a_buffer_has_now_ends_no_pin);
    RUN_TEST(test_same_list_pinned_twice);
    RUN_TEST(test_growth_under_a_hold_frees_the_old_block_last);
    RUN_TEST(test_growth_under_a_hold_of_aligned_storage);
    RUN_TEST(test_pin_holds_and_guards_follow_the_columns);
    return UNITY_END();
}
