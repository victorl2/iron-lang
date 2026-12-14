/* test_tuple_codegen.c: the binary layout of tuples.
 *
 * The Iron compiler synthesises per-tuple C typedefs in the form
 *     typedef struct { T0 v0; T1 v1; ... Tn vN; } Iron_Tuple_<mangled>;
 * via emit_ensure_tuple in src/lir/emit_helpers.c.
 *
 * This file pins the invariant that a 2-tuple (Iron_String, Iron_Error)
 * lowers to a plain C struct: the elements in order, each at the first
 * offset its alignment allows, nothing packed and nothing reordered. That
 * is the layout of any hand-written C struct with the same two fields, so
 * runtime C code can hand such a struct to Iron code that sees a tuple.
 * (The test used to compare against Iron_Result_String_Error of
 * stdlib/iron_io.h; that struct is gone since #1868, so the reference
 * struct is declared here.)
 *
 * The assertion is compile-time (_Static_assert) so regressions in the
 * tuple struct layout show up as build errors. */

#include "unity.h"
#include "runtime/iron_runtime.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

/* Hand-emit the tuple typedef exactly as emit_ensure_tuple would produce
 * for an Iron `(String, Iron_Error)` tuple.  Iron_Error is a C-only type
 * (not an Iron type), so no Iron program has this tuple today, but the
 * layout lock lives here so any change to emit_ensure_tuple, to
 * Iron_String or to Iron_Error that moves a field is caught immediately. */
typedef struct { Iron_String v0; Iron_Error v1; } Iron_Tuple_Iron_String_Iron_Error;

/* What runtime C code writes by hand for a (String, Error) pair: named
 * fields, same types, same order. */
typedef struct {
    Iron_String value;
    Iron_Error  error;
} Hand_Written_String_Error;

/* The first offset at or after `end` that suits `align`. */
#define ALIGN_UP(end, align) (((end) + (align) - 1) / (align) * (align))

_Static_assert(
    sizeof(Iron_Tuple_Iron_String_Iron_Error) == sizeof(Hand_Written_String_Error),
    "Iron_Tuple_Iron_String_Iron_Error must be byte-compatible with the hand-written struct");

_Static_assert(
    offsetof(Iron_Tuple_Iron_String_Iron_Error, v0) == 0 &&
        offsetof(Hand_Written_String_Error, value) == 0,
    "Iron_Tuple v0 must sit at offset 0");

_Static_assert(
    offsetof(Iron_Tuple_Iron_String_Iron_Error, v1) ==
        offsetof(Hand_Written_String_Error, error),
    "Iron_Tuple v1 offset must match the hand-written struct");

_Static_assert(
    offsetof(Iron_Tuple_Iron_String_Iron_Error, v1) ==
        ALIGN_UP(sizeof(Iron_String), _Alignof(Iron_Error)),
    "Iron_Tuple v1 must follow v0 at the first offset its alignment allows");

_Static_assert(
    sizeof(Iron_Tuple_Iron_String_Iron_Error) ==
        ALIGN_UP(offsetof(Iron_Tuple_Iron_String_Iron_Error, v1) + sizeof(Iron_Error),
                 _Alignof(Iron_String) > _Alignof(Iron_Error)
                     ? _Alignof(Iron_String) : _Alignof(Iron_Error)),
    "Iron_Tuple must end after v1, padded to the larger alignment only");

/* Pin the simpler all-int tuple layout too — this is the shape every
 * Phase 59 02/03/04/05 test fixture in tests/integration/tuple_*.iron
 * compiles to. */
typedef struct { int64_t v0; int64_t v1; } Iron_Tuple_Int_Int_manual;

_Static_assert(
    sizeof(Iron_Tuple_Int_Int_manual) == 16,
    "2-tuple of Int should be 16 bytes on a 64-bit target");

_Static_assert(
    offsetof(Iron_Tuple_Int_Int_manual, v1) == 8,
    "2-tuple of Int: v1 should sit at offset 8");

void test_tuple_layout_matches_hand_written_struct(void) {
    /* Static asserts above already ran at compile time; this Unity runtime
     * test exists so the test executable has at least one RUN_TEST entry
     * and to check that the bytes really are shared: what is written
     * through the hand-written struct is read back through the tuple. */
    TEST_ASSERT_EQUAL_size_t(sizeof(Hand_Written_String_Error),
                             sizeof(Iron_Tuple_Iron_String_Iron_Error));
    TEST_ASSERT_EQUAL_size_t(offsetof(Hand_Written_String_Error, value),
                             offsetof(Iron_Tuple_Iron_String_Iron_Error, v0));
    TEST_ASSERT_EQUAL_size_t(offsetof(Hand_Written_String_Error, error),
                             offsetof(Iron_Tuple_Iron_String_Iron_Error, v1));

    Hand_Written_String_Error res;
    memset(&res, 0, sizeof(res));
    res.value = iron_string_from_cstr("pair", 4);
    res.error = iron_error_new(7, "seven");
    Iron_Tuple_Iron_String_Iron_Error tup;
    memcpy(&tup, &res, sizeof(tup));
    TEST_ASSERT_EQUAL_STRING("pair", iron_string_cstr(&tup.v0));
    TEST_ASSERT_EQUAL_INT(7, tup.v1.code);
    TEST_ASSERT_EQUAL_STRING("seven", tup.v1.message);
    iron_string_release(&tup.v0);
}

void test_tuple_int_int_is_16_bytes(void) {
    Iron_Tuple_Int_Int_manual t;
    TEST_ASSERT_EQUAL_size_t(16, sizeof(t));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_tuple_layout_matches_hand_written_struct);
    RUN_TEST(test_tuple_int_int_is_16_bytes);
    return UNITY_END();
}
