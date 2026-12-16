/* test_runtime_match_hold.c: the holds an arm of a match has on the place
 * its subject was read from (iron_runtime.h, #1994).
 *
 * Generated code relies on each property: a release at a held place is
 * put off and the value handed to the last arm that was reading it, once;
 * a place nobody holds is released at once; an arm entered after the
 * replacement holds the new value; a hold follows an element that is
 * copied out to be released; an over-aligned value is parked aligned. */
#include "unity.h"
#include "runtime/iron_runtime.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

typedef struct { int64_t tag; int64_t payload; } Val;

/* What a generated <Enum>_free does with the place it is given. */
static int released;
static void val_free(Val *v) {
    if (iron_match_park(v, sizeof(*v), _Alignof(Val))) return;
    released++;
}

static void end_arm(const void *key, int64_t want_payload) {
    void *p = iron_match_unhold(key);
    if (want_payload < 0) {
        TEST_ASSERT_NULL(p);
        return;
    }
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_INT64(want_payload, ((Val *)p)->payload);
    val_free((Val *)p);
    iron_match_parked_free(p, _Alignof(Val));
}

void test_unheld_place_is_released_at_once(void) {
    Val place = { 1, 10 };
    released = 0;
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
    val_free(&place);
    TEST_ASSERT_EQUAL_INT(1, released);
}

void test_release_waits_for_the_arm(void) {
    Val place = { 1, 10 }, copy = place;
    released = 0;
    iron_match_hold(&place, &copy);
    val_free(&place);                       /* the arm replaces its subject */
    place = (Val){ 1, 20 };
    TEST_ASSERT_EQUAL_INT(0, released);
    val_free(&place);                       /* and again: nobody reads 20 */
    place = (Val){ 0, 0 };
    TEST_ASSERT_EQUAL_INT(1, released);
    end_arm(&copy, 10);
    TEST_ASSERT_EQUAL_INT(2, released);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

void test_arm_without_a_release_parks_nothing(void) {
    Val place = { 1, 10 }, copy = place;
    released = 0;
    iron_match_hold(&place, &copy);
    end_arm(&copy, -1);
    TEST_ASSERT_EQUAL_INT(0, released);
    val_free(&place);
    TEST_ASSERT_EQUAL_INT(1, released);
}

void test_two_arms_of_one_value_share_it(void) {
    Val place = { 1, 10 }, outer = place, inner = place;
    released = 0;
    iron_match_hold(&place, &outer);
    iron_match_hold(&place, &inner);        /* a callee matches the place again */
    val_free(&place);
    place = (Val){ 1, 20 };
    end_arm(&inner, -1);                    /* not the last reader */
    TEST_ASSERT_EQUAL_INT(0, released);
    end_arm(&outer, 10);
    TEST_ASSERT_EQUAL_INT(1, released);
}

void test_arm_entered_after_the_change_holds_the_new_value(void) {
    Val place = { 1, 10 }, outer = place;
    released = 0;
    iron_match_hold(&place, &outer);
    val_free(&place);
    place = (Val){ 1, 20 };
    for (int round = 0; round < 3; round++) {
        Val inner = place;
        iron_match_hold(&place, &inner);
        val_free(&place);
        place = (Val){ 1, 30 + round };
        end_arm(&inner, round == 0 ? 20 : 30 + round - 1);
    }
    TEST_ASSERT_EQUAL_INT(3, released);     /* one parked value at a time for the loop */
    end_arm(&outer, 10);
    TEST_ASSERT_EQUAL_INT(4, released);
}

void test_same_key_twice_ends_the_newest(void) {
    /* A recursion that comes back to the same frame address is not
     * possible, but a key is looked up newest first all the same. */
    Val a = { 1, 1 }, b = { 1, 2 }, key = a;
    released = 0;
    iron_match_hold(&a, &key);
    iron_match_hold(&b, &key);
    val_free(&b);
    end_arm(&key, 2);
    val_free(&a);
    end_arm(&key, 1);
    TEST_ASSERT_EQUAL_INT(2, released);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

void test_hold_follows_a_moved_element(void) {
    struct { int64_t n; Val v; } elems[2] = { { 1, { 1, 10 } }, { 2, { 1, 20 } } }, old;
    Val copy = elems[0].v, other = elems[1].v;
    released = 0;
    iron_match_hold(&elems[0].v, &copy);
    iron_match_hold(&elems[1].v, &other);
    old = elems[0];                         /* `elems[0] = ...`: copied out, stored, */
    IRON_MATCH_MOVED(&elems[0], &old, sizeof(old));
    elems[0].v = (Val){ 1, 99 };
    val_free(&old.v);                       /* released from the copy */
    TEST_ASSERT_EQUAL_INT(0, released);
    val_free(&elems[0].v);                  /* the new element is not held */
    TEST_ASSERT_EQUAL_INT(1, released);
    end_arm(&copy, 10);
    end_arm(&other, -1);                    /* the neighbour was not moved */
    val_free(&elems[1].v);
    TEST_ASSERT_EQUAL_INT(3, released);
}

void test_over_aligned_value_is_parked_aligned(void) {
    typedef struct { _Alignas(64) int64_t x[8]; } Wide;
    Wide place, copy;
    memset(&place, 7, sizeof(place));
    copy = place;
    iron_match_hold(&place, &copy);
    TEST_ASSERT_TRUE(iron_match_park(&place, sizeof(place), _Alignof(Wide)));
    void *p = iron_match_unhold(&copy);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL_UINT64(0, (uintptr_t)p % 64);
    TEST_ASSERT_EQUAL_INT(0, memcmp(p, &copy, sizeof(copy)));
    iron_match_parked_free(p, _Alignof(Wide));
}

void test_many_holds(void) {
    enum { N = 200 };
    static Val places[N], copies[N];
    released = 0;
    for (int i = 0; i < N; i++) {
        places[i] = (Val){ 1, i };
        copies[i] = places[i];
        iron_match_hold(&places[i], &copies[i]);
    }
    for (int i = 0; i < N; i += 2) val_free(&places[i]);
    TEST_ASSERT_EQUAL_INT(0, released);
    for (int i = N - 1; i >= 0; i--) end_arm(&copies[i], i % 2 == 0 ? i : -1);
    TEST_ASSERT_EQUAL_INT(N / 2, released);
    TEST_ASSERT_EQUAL_UINT64(0, atomic_load(&iron_match_hold_count));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_unheld_place_is_released_at_once);
    RUN_TEST(test_release_waits_for_the_arm);
    RUN_TEST(test_arm_without_a_release_parks_nothing);
    RUN_TEST(test_two_arms_of_one_value_share_it);
    RUN_TEST(test_arm_entered_after_the_change_holds_the_new_value);
    RUN_TEST(test_same_key_twice_ends_the_newest);
    RUN_TEST(test_hold_follows_a_moved_element);
    RUN_TEST(test_over_aligned_value_is_parked_aligned);
    RUN_TEST(test_many_holds);
    return UNITY_END();
}
