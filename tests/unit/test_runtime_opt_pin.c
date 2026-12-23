/* test_runtime_opt_pin.c: the pins of a thread on the places its calls are
 * using where they are: the flag of an optional (#2336) and the length of
 * a bounded vector with the index of an element (#2483).
 *
 * Generated code relies on each property: an entry of a vector is gone
 * exactly when the length is at or below its index, an entry of an
 * optional when its flag is clear; the check names the newest entry that
 * is gone; a pin is let go by its address, the newest entry with that
 * address first, also when it is not the last one; a nest of calls deeper
 * than the entries kept in place moves on to the heap and comes back. */
#include "unity.h"
#include "runtime/iron_runtime.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

typedef struct { uint32_t len; int64_t data[4]; } Vec;
typedef struct { bool has_value; int64_t value; } Opt;

void test_element_is_gone_when_the_length_reaches_its_index(void) {
    Vec v = { 3, { 1, 2, 3, 0 } };
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
    iron_bvec_pin(&v.len, 1);
    TEST_ASSERT_EQUAL_UINT32(1, iron_opt_pin_count);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    v.len = 2;                                   /* a later element left */
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    v.len = 4;                                   /* the vector grew */
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    v.len = 1;                                   /* the element left */
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_TRUE(iron_opt_pinned_was_element());
    v.len = 0;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    v.len = 2;
    iron_opt_unpin(&v.len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
    v.len = 0;                                   /* nothing is pinned */
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
}

void test_first_element_and_last_element(void) {
    Vec v = { 4, { 1, 2, 3, 4 } };
    iron_bvec_pin(&v.len, 0);
    v.len = 1;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    v.len = 0;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    iron_opt_unpin(&v.len);
    v.len = 4;
    iron_bvec_pin(&v.len, 3);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    v.len = 3;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    iron_opt_unpin(&v.len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
}

void test_the_newest_entry_that_is_gone_is_named(void) {
    /* A vector in the value of an optional: the call pins the element,
     * then the optional. One write leaves both gone. */
    struct { bool has_value; Vec v; } o = { true, { 3, { 1, 2, 3, 0 } } };
    iron_bvec_pin(&o.v.len, 2);
    iron_opt_pin(&o.has_value);
    TEST_ASSERT_EQUAL_UINT32(2, iron_opt_pin_count);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    memset(&o, 0, sizeof(o));
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_FALSE(iron_opt_pinned_was_element());
    o.has_value = true;                          /* the optional holds a value again */
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_TRUE(iron_opt_pinned_was_element());
    o.v.len = 3;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    iron_opt_unpin(&o.has_value);
    iron_opt_unpin(&o.v.len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
}

void test_two_elements_of_one_vector_and_an_entry_that_is_not_the_last(void) {
    Vec v = { 3, { 1, 2, 3, 0 } };
    Vec w = { 2, { 1, 2, 0, 0 } };
    iron_bvec_pin(&v.len, 0);                    /* the call further out */
    iron_bvec_pin(&v.len, 2);                    /* a call under it, on the same vector */
    iron_opt_unpin(&v.len);                      /* lets go the newest: index 2 */
    v.len = 1;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());   /* index 0 is still there */
    v.len = 0;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    v.len = 3;
    /* Out of order: the entry let go is not the last one. */
    iron_bvec_pin(&w.len, 1);
    TEST_ASSERT_EQUAL_UINT32(2, iron_opt_pin_count);
    iron_opt_unpin(&v.len);
    TEST_ASSERT_EQUAL_UINT32(1, iron_opt_pin_count);
    v.len = 0;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());   /* only w is pinned now */
    w.len = 1;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    iron_opt_unpin(&w.len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
    /* An address that is not pinned changes nothing. */
    iron_opt_unpin(&w.len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
}

void test_a_deep_nest_moves_to_the_heap_and_back(void) {
    enum { DEPTH = 3 * IRON_OPT_PINS_INLINE + 5 };
    static Vec vs[DEPTH];
    static Opt os[DEPTH];
    for (int i = 0; i < DEPTH; i++) {
        vs[i].len = 2;
        os[i].has_value = true;
        iron_bvec_pin(&vs[i].len, 1);
        iron_opt_pin(&os[i].has_value);
    }
    TEST_ASSERT_EQUAL_UINT32(2 * DEPTH, iron_opt_pin_count);
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    vs[DEPTH - 1].len = 1;                       /* an entry kept on the heap */
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_TRUE(iron_opt_pinned_was_element());
    vs[DEPTH - 1].len = 2;
    vs[3].len = 0;                               /* an entry kept in place */
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    vs[3].len = 2;
    os[DEPTH / 2].has_value = false;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    TEST_ASSERT_FALSE(iron_opt_pinned_was_element());
    os[DEPTH / 2].has_value = true;
    TEST_ASSERT_FALSE(iron_opt_pinned_null());
    for (int i = DEPTH - 1; i >= 0; i--) {
        iron_opt_unpin(&os[i].has_value);
        iron_opt_unpin(&vs[i].len);
        TEST_ASSERT_EQUAL_UINT32((uint32_t)(2 * i), iron_opt_pin_count);
        TEST_ASSERT_FALSE(iron_opt_pinned_null());
    }
    /* And again from empty: the entries in place are used as before. */
    iron_bvec_pin(&vs[0].len, 1);
    vs[0].len = 1;
    TEST_ASSERT_TRUE(iron_opt_pinned_null());
    iron_opt_unpin(&vs[0].len);
    TEST_ASSERT_EQUAL_UINT32(0, iron_opt_pin_count);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_element_is_gone_when_the_length_reaches_its_index);
    RUN_TEST(test_first_element_and_last_element);
    RUN_TEST(test_the_newest_entry_that_is_gone_is_named);
    RUN_TEST(test_two_elements_of_one_vector_and_an_entry_that_is_not_the_last);
    RUN_TEST(test_a_deep_nest_moves_to_the_heap_and_back);
    return UNITY_END();
}
