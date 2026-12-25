/* test_runtime_collections.c — Unity tests for Iron generic collections.
 *
 * Tests the List[T] macro-generated implementation (Map/Set: test_runtime_hash.c).
 * The collection function names match the codegen monomorphization naming
 * from gen_types.c mangle_generic() exactly.
 */

#include "unity.h"
#include "runtime/iron_runtime.h"

#include <stdlib.h>
#include <string.h>

/* ── Unity boilerplate ───────────────────────────────────────────────────── */

void setUp(void)    { iron_runtime_init(0, NULL); }
void tearDown(void) { iron_runtime_shutdown(); }

/* ── Helper: make an Iron_String from a C string literal ─────────────────── */

static Iron_String S(const char *cstr) {
    return iron_string_from_literal(cstr, strlen(cstr));
}

/* ══════════════════════════════════════════════════════════════════════════
 * List[int64_t] tests
 * ══════════════════════════════════════════════════════════════════════════ */

void test_list_create_empty(void) {
    Iron_List_int64_t list = Iron_List_int64_t_create();
    TEST_ASSERT_EQUAL_INT64(0, Iron_List_int64_t_len(&list));
    Iron_List_int64_t_free(&list);
}

void test_list_alignment_through_growth_take_and_clone(void) {
    Iron_List_uint8_t xs = Iron_List_uint8_t_create();
    xs.storage_align = 4096;
    for (int i = 0; i < 128; i++) {
        Iron_List_uint8_t_push(&xs, (uint8_t)i);
        TEST_ASSERT_TRUE(((uintptr_t)xs.items % 4096) == 0);
    }
    Iron_List_uint8_t moved = Iron_List_uint8_t_take(&xs);
    Iron_List_uint8_t duplicate = Iron_List_uint8_t_clone(&moved);
    Iron_List_uint8_t_push(&xs, 1);
    TEST_ASSERT_TRUE(((uintptr_t)xs.items % 4096) == 0);
    TEST_ASSERT_TRUE(((uintptr_t)moved.items % 4096) == 0);
    TEST_ASSERT_TRUE(((uintptr_t)duplicate.items % 4096) == 0);
    TEST_ASSERT_EQUAL_UINT8(127, duplicate.items[127]);
    Iron_List_uint8_t_free(&xs);
    Iron_List_uint8_t_free(&moved);
    Iron_List_uint8_t_free(&duplicate);
}

void test_list_spare_reuses_growth_and_tracks_only_the_last_view(void) {
    typedef struct { int64_t *ptr; int64_t len; } WordView;
    Iron_List_int64_t words = {0};
    WordView empty = iron_t_list_spare(WordView, &words, 0);
    TEST_ASSERT_NULL(empty.ptr);
    iron_list_commit(&words, 0);
    TEST_ASSERT_EQUAL_INT64(0, words.capacity);

    int growths = 0;
    for (int batch = 0; batch < 1024; batch++) {
        int64_t before = words.capacity;
        WordView view = iron_t_list_spare(WordView, &words, 128);
        TEST_ASSERT_EQUAL_INT64(128, view.len);
        view.ptr[0] = batch;
        iron_list_commit(&words, 128);
        if (before != words.capacity) growths++;
    }
    TEST_ASSERT_EQUAL_INT(11, growths);
    TEST_ASSERT_EQUAL_INT64(131072, words.count);
    TEST_ASSERT_EQUAL_INT64(1023, words.items[words.count - 128]);
    int64_t kept = words.capacity;
    (void)iron_t_list_spare(WordView, &words, 8);
    WordView smaller = iron_t_list_spare(WordView, &words, 3);
    smaller.ptr[0] = 777;
    iron_list_commit(&words, 1);
    TEST_ASSERT_EQUAL_INT64(777, words.items[131072]);
    TEST_ASSERT_EQUAL_INT64(kept, words.capacity);
    (void)iron_t_list_spare(WordView, &words, 5);
    Iron_List_int64_t_push(&words, 88);
    TEST_ASSERT_EQUAL_INT64(88, words.items[131073]);
    TEST_ASSERT_EQUAL_INT64(kept, words.capacity);
    Iron_List_int64_t_free(&words);

    typedef struct { uint8_t *ptr; int64_t len; } ByteView;
    Iron_List_uint8_t bytes = {0};
    bytes.storage_align = 4096;
    for (int batch = 0; batch < 8; batch++) {
        ByteView view = iron_t_list_spare(ByteView, &bytes, 19);
        TEST_ASSERT_TRUE(((uintptr_t)bytes.items % 4096) == 0);
        for (int i = 0; i < 19; i++) view.ptr[i] = (uint8_t)(batch + i);
        iron_list_commit(&bytes, 19);
    }
    TEST_ASSERT_EQUAL_INT(25, bytes.items[151]);
    Iron_List_uint8_t_free(&bytes);
}

void test_list_push_and_get(void) {
    Iron_List_int64_t list = Iron_List_int64_t_create();
    Iron_List_int64_t_push(&list, 1);
    Iron_List_int64_t_push(&list, 2);
    Iron_List_int64_t_push(&list, 3);
    TEST_ASSERT_EQUAL_INT64(1, Iron_List_int64_t_get(&list, 0));
    TEST_ASSERT_EQUAL_INT64(2, Iron_List_int64_t_get(&list, 1));
    TEST_ASSERT_EQUAL_INT64(3, Iron_List_int64_t_get(&list, 2));
    Iron_List_int64_t_free(&list);
}

void test_list_len(void) {
    Iron_List_int64_t list = Iron_List_int64_t_create();
    for (int64_t i = 0; i < 5; i++) {
        Iron_List_int64_t_push(&list, i * 10);
    }
    TEST_ASSERT_EQUAL_INT64(5, Iron_List_int64_t_len(&list));
    Iron_List_int64_t_free(&list);
}

void test_list_set(void) {
    Iron_List_int64_t list = Iron_List_int64_t_create();
    Iron_List_int64_t_push(&list, 1);
    Iron_List_int64_t_push(&list, 2);
    Iron_List_int64_t_push(&list, 3);
    Iron_List_int64_t_set(&list, 1, 99);
    TEST_ASSERT_EQUAL_INT64(99, Iron_List_int64_t_get(&list, 1));
    /* Other indices unchanged */
    TEST_ASSERT_EQUAL_INT64(1, Iron_List_int64_t_get(&list, 0));
    TEST_ASSERT_EQUAL_INT64(3, Iron_List_int64_t_get(&list, 2));
    Iron_List_int64_t_free(&list);
}

void test_list_pop(void) {
    Iron_List_int64_t list = Iron_List_int64_t_create();
    Iron_List_int64_t_push(&list, 1);
    Iron_List_int64_t_push(&list, 2);
    Iron_List_int64_t_push(&list, 3);
    int64_t val = Iron_List_int64_t_pop(&list);
    TEST_ASSERT_EQUAL_INT64(3, val);
    TEST_ASSERT_EQUAL_INT64(2, Iron_List_int64_t_len(&list));
    Iron_List_int64_t_free(&list);
}

void test_list_grow(void) {
    Iron_List_int64_t list = Iron_List_int64_t_create();
    /* Push 100 items — exercises multiple doublings (8 -> 16 -> 32 -> 64 -> 128) */
    for (int64_t i = 0; i < 100; i++) {
        Iron_List_int64_t_push(&list, i * 7);
    }
    TEST_ASSERT_EQUAL_INT64(100, Iron_List_int64_t_len(&list));
    /* Spot-check several values */
    TEST_ASSERT_EQUAL_INT64(0,   Iron_List_int64_t_get(&list, 0));
    TEST_ASSERT_EQUAL_INT64(7,   Iron_List_int64_t_get(&list, 1));
    TEST_ASSERT_EQUAL_INT64(49,  Iron_List_int64_t_get(&list, 7));
    TEST_ASSERT_EQUAL_INT64(693, Iron_List_int64_t_get(&list, 99));
    Iron_List_int64_t_free(&list);
}

void test_list_string(void) {
    Iron_List_Iron_String list = Iron_List_Iron_String_create();
    Iron_List_Iron_String_push(&list, S("hello"));
    Iron_List_Iron_String_push(&list, S("world"));
    Iron_List_Iron_String_push(&list, S("iron"));

    Iron_String a = Iron_List_Iron_String_get(&list, 0);
    Iron_String b = Iron_List_Iron_String_get(&list, 1);
    Iron_String c = Iron_List_Iron_String_get(&list, 2);
    Iron_String ex_hello = S("hello");
    Iron_String ex_world = S("world");
    Iron_String ex_iron  = S("iron");

    TEST_ASSERT_TRUE(iron_string_equals(&a, &ex_hello));
    TEST_ASSERT_TRUE(iron_string_equals(&b, &ex_world));
    TEST_ASSERT_TRUE(iron_string_equals(&c, &ex_iron));
    Iron_List_Iron_String_free(&list);
}

/* A slot the list gives up holds bytes that own nothing (#2772): a view
 * taken before the element left still reaches the slot, and the round of
 * a loop over it takes its keep from those bytes. */
static bool slot_is_zero(const Iron_String *slot) {
    static const Iron_String zero;
    return memcmp(slot, &zero, sizeof zero) == 0;
}

void test_list_slot_left_owns_nothing(void) {
    Iron_List_Iron_String list = Iron_List_Iron_String_create();
    Iron_List_Iron_String_push(&list, S("hello"));
    Iron_List_Iron_String_push(&list, S("world"));
    Iron_List_Iron_String_push(&list, S("iron"));
    const Iron_String *slots = list.items;

    /* pop: the slot handed out. */
    Iron_String last = Iron_List_Iron_String_pop(&list);
    Iron_String ex_iron = S("iron");
    TEST_ASSERT_TRUE(iron_string_equals(&last, &ex_iron));
    TEST_ASSERT_TRUE(slot_is_zero(&slots[2]));
    TEST_ASSERT_FALSE(slot_is_zero(&slots[1]));
    iron_string_release(&last);

    /* remove: the last slot after the shift; the one before it holds the
     * element that moved down. */
    Iron_String first = Iron_List_Iron_String_remove(&list, 0);
    Iron_String ex_hello = S("hello");
    Iron_String ex_world = S("world");
    TEST_ASSERT_TRUE(iron_string_equals(&first, &ex_hello));
    TEST_ASSERT_TRUE(iron_string_equals(&slots[0], &ex_world));
    TEST_ASSERT_TRUE(slot_is_zero(&slots[1]));
    iron_string_release(&first);

    /* A slot filled again holds an element again. */
    Iron_List_Iron_String_push(&list, S("again"));
    TEST_ASSERT_EQUAL_PTR(slots, list.items);
    TEST_ASSERT_FALSE(slot_is_zero(&slots[1]));

    /* clear: every slot; an empty list has none. */
    Iron_List_Iron_String_clear(&list);
    TEST_ASSERT_EQUAL_PTR(slots, list.items);
    TEST_ASSERT_TRUE(slot_is_zero(&slots[0]));
    TEST_ASSERT_TRUE(slot_is_zero(&slots[1]));
    Iron_List_Iron_String_clear(&list);
    Iron_List_Iron_String_free(&list);

    Iron_List_Iron_String none = Iron_List_Iron_String_create();
    Iron_List_Iron_String_clear(&none);
    TEST_ASSERT_NULL(none.items);
    Iron_List_Iron_String_free(&none);
}

void test_list_free(void) {
    /* Verifies that free does not crash and resets the list state.
     * ASan will catch any leaks or double-frees if they occur. */
    Iron_List_int64_t list = Iron_List_int64_t_create();
    for (int i = 0; i < 20; i++) {
        Iron_List_int64_t_push(&list, (int64_t)i);
    }
    Iron_List_int64_t_free(&list);
    TEST_ASSERT_EQUAL_INT64(0, list.count);
    TEST_ASSERT_EQUAL_INT64(0, list.capacity);
    TEST_ASSERT_NULL(list.items);
}

/* ══════════════════════════════════════════════════════════════════════════
 * List clone and create_with_capacity tests (COLL-01)
 * ══════════════════════════════════════════════════════════════════════════ */

void test_list_create_with_capacity(void) {
    Iron_List_int64_t list = Iron_List_int64_t_create_with_capacity(16);
    TEST_ASSERT_EQUAL_INT64(0, list.count);
    TEST_ASSERT_EQUAL_INT64(16, list.capacity);
    TEST_ASSERT_NOT_NULL(list.items);
    /* Push should not trigger realloc until capacity is exceeded */
    for (int64_t i = 0; i < 16; i++) {
        Iron_List_int64_t_push(&list, i);
    }
    TEST_ASSERT_EQUAL_INT64(16, list.count);
    TEST_ASSERT_EQUAL_INT64(16, list.capacity);
    Iron_List_int64_t_free(&list);
}

void test_list_create_with_capacity_zero(void) {
    Iron_List_int64_t list = Iron_List_int64_t_create_with_capacity(0);
    TEST_ASSERT_EQUAL_INT64(0, list.count);
    TEST_ASSERT_EQUAL_INT64(0, list.capacity);
    TEST_ASSERT_NULL(list.items);
    /* Should still work when pushing */
    Iron_List_int64_t_push(&list, 42);
    TEST_ASSERT_EQUAL_INT64(1, list.count);
    TEST_ASSERT_EQUAL_INT64(42, Iron_List_int64_t_get(&list, 0));
    Iron_List_int64_t_free(&list);
}

void test_list_clone_independent(void) {
    Iron_List_int64_t orig = Iron_List_int64_t_create();
    Iron_List_int64_t_push(&orig, 10);
    Iron_List_int64_t_push(&orig, 20);
    Iron_List_int64_t_push(&orig, 30);

    Iron_List_int64_t clone = Iron_List_int64_t_clone(&orig);

    /* Clone should have same contents */
    TEST_ASSERT_EQUAL_INT64(3, clone.count);
    TEST_ASSERT_EQUAL_INT64(10, Iron_List_int64_t_get(&clone, 0));
    TEST_ASSERT_EQUAL_INT64(20, Iron_List_int64_t_get(&clone, 1));
    TEST_ASSERT_EQUAL_INT64(30, Iron_List_int64_t_get(&clone, 2));

    /* Modify clone — original should be unchanged */
    Iron_List_int64_t_set(&clone, 0, 999);
    TEST_ASSERT_EQUAL_INT64(999, Iron_List_int64_t_get(&clone, 0));
    TEST_ASSERT_EQUAL_INT64(10,  Iron_List_int64_t_get(&orig, 0));

    /* Modify original — clone should be unchanged */
    Iron_List_int64_t_push(&orig, 40);
    TEST_ASSERT_EQUAL_INT64(4, orig.count);
    TEST_ASSERT_EQUAL_INT64(3, clone.count);

    /* Items pointers must be different (deep copy) */
    TEST_ASSERT_NOT_EQUAL(orig.items, clone.items);

    Iron_List_int64_t_free(&orig);
    Iron_List_int64_t_free(&clone);
}

void test_list_clone_empty(void) {
    Iron_List_int64_t orig = Iron_List_int64_t_create();
    Iron_List_int64_t clone = Iron_List_int64_t_clone(&orig);
    TEST_ASSERT_EQUAL_INT64(0, clone.count);
    TEST_ASSERT_NULL(clone.items);
    Iron_List_int64_t_free(&orig);
    Iron_List_int64_t_free(&clone);
}

void test_list_clone_string(void) {
    Iron_List_Iron_String orig = Iron_List_Iron_String_create();
    Iron_List_Iron_String_push(&orig, S("hello"));
    Iron_List_Iron_String_push(&orig, S("world"));

    Iron_List_Iron_String clone = Iron_List_Iron_String_clone(&orig);
    TEST_ASSERT_EQUAL_INT64(2, clone.count);

    Iron_String ex_hello = S("hello");
    Iron_String ex_world = S("world");
    Iron_String c0 = Iron_List_Iron_String_get(&clone, 0);
    Iron_String c1 = Iron_List_Iron_String_get(&clone, 1);
    TEST_ASSERT_TRUE(iron_string_equals(&c0, &ex_hello));
    TEST_ASSERT_TRUE(iron_string_equals(&c1, &ex_world));

    Iron_List_Iron_String_free(&orig);
    Iron_List_Iron_String_free(&clone);
}

/* ══════════════════════════════════════════════════════════════════════════
 * Free semantics tests
 * ══════════════════════════════════════════════════════════════════════════ */

void test_list_free_resets_state(void) {
    Iron_List_int64_t list = Iron_List_int64_t_create();
    for (int i = 0; i < 20; i++) Iron_List_int64_t_push(&list, (int64_t)i);
    Iron_List_int64_t_free(&list);
    TEST_ASSERT_NULL(list.items);
    TEST_ASSERT_EQUAL_INT64(0, list.count);
    TEST_ASSERT_EQUAL_INT64(0, list.capacity);
    /* Double-free on a zeroed list should be safe (free(NULL) is no-op) */
    Iron_List_int64_t_free(&list);
    TEST_ASSERT_NULL(list.items);
}

/* ══════════════════════════════════════════════════════════════════════════
 * main
 * ══════════════════════════════════════════════════════════════════════════ */

int main(void) {
    UNITY_BEGIN();

    /* List tests */
    RUN_TEST(test_list_create_empty);
    RUN_TEST(test_list_alignment_through_growth_take_and_clone);
    RUN_TEST(test_list_spare_reuses_growth_and_tracks_only_the_last_view);
    RUN_TEST(test_list_push_and_get);
    RUN_TEST(test_list_len);
    RUN_TEST(test_list_set);
    RUN_TEST(test_list_pop);
    RUN_TEST(test_list_grow);
    RUN_TEST(test_list_string);
    RUN_TEST(test_list_slot_left_owns_nothing);
    RUN_TEST(test_list_free);

    /* List lifecycle (COLL-01) */
    RUN_TEST(test_list_create_with_capacity);
    RUN_TEST(test_list_create_with_capacity_zero);
    RUN_TEST(test_list_clone_independent);
    RUN_TEST(test_list_clone_empty);
    RUN_TEST(test_list_clone_string);





    /* Free semantics */
    RUN_TEST(test_list_free_resets_state);

    /* Additional types */

    return UNITY_END();
}
