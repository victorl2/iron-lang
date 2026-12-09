/* Checked and unchecked pointers have distinct types. */
#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "stb_ds.h"

#include <string.h>

static Iron_Arena    arena;
static Iron_DiagList diags;

void setUp(void) {
    arena = iron_arena_create(131072);
    diags = iron_diaglist_create();
    iron_types_init(&arena);
}

void tearDown(void) {
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

/* PTR-01: *T and *unchecked T are distinct from each other (and from T). */
void test_ptr_kind_distinct(void) {
    Iron_Type *int_t = iron_type_make_primitive(IRON_TYPE_INT);
    TEST_ASSERT_NOT_NULL(int_t);
    Iron_Type *ptr_int      = iron_type_make_ptr(&arena, int_t, false); /* Phase 25: pass is_unchecked=false */
    Iron_Type *raw_int  = iron_type_make_ptr(&arena, int_t, true);
    TEST_ASSERT_NOT_NULL(ptr_int);
    TEST_ASSERT_NOT_NULL(raw_int);
    TEST_ASSERT_EQUAL_INT(IRON_TYPE_PTR, ptr_int->kind);
    TEST_ASSERT_EQUAL_INT(IRON_TYPE_PTR, raw_int->kind);
    /* `*Int` and `*unchecked Int` are NOT equal */
    TEST_ASSERT_FALSE(iron_type_equals(ptr_int, raw_int));
    /* `Int` and `*Int` are NOT equal */
    TEST_ASSERT_FALSE(iron_type_equals(int_t, ptr_int));
}

/* `*T` equals another `*T` with same pointee (structural equality). */
void test_ptr_kind_structural_equality(void) {
    Iron_Type *int_t = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *a = iron_type_make_ptr(&arena, int_t, false); /* Phase 25: pass is_unchecked=false */
    Iron_Type *b = iron_type_make_ptr(&arena, int_t, false);
    TEST_ASSERT_TRUE(iron_type_equals(a, b));
}

/* PTR-12 cross-pointee: `*Point -> *Player` rejected. */
void test_ptr_cross_pointee_rejected(void) {
    Iron_Type *int_t   = iron_type_make_primitive(IRON_TYPE_INT);
    Iron_Type *bool_t  = iron_type_make_primitive(IRON_TYPE_BOOL);
    Iron_Type *p_int   = iron_type_make_ptr(&arena, int_t, false); /* Phase 25: pass is_unchecked=false */
    Iron_Type *p_bool  = iron_type_make_ptr(&arena, bool_t, false);
    /* Different pointees: structural equality MUST be false. */
    TEST_ASSERT_FALSE(iron_type_equals(p_int, p_bool));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_ptr_kind_distinct);
    RUN_TEST(test_ptr_kind_structural_equality);
    RUN_TEST(test_ptr_cross_pointee_rejected);
    return UNITY_END();
}
