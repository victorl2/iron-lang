/* test_type_mismatch_literal.c — Phase 4 Plan 04-01 Task 02 (EDIT-07).
 *
 * LIVE — exercises the emit_type_mismatch_maybe_literal helper in
 * src/analyzer/typecheck.c. Asserts that a literal-position RHS
 * emits IRON_ERR_TYPE_MISMATCH_LITERAL (code 235, not 202) with a
 * retyped-literal .suggestion, and that a non-literal RHS continues
 * to emit IRON_ERR_TYPE_MISMATCH (code 202) with .suggestion NULL.
 */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static Iron_Arena    g_arena;
static Iron_DiagList g_diags;

void setUp(void) {
    g_arena = iron_arena_create(1024 * 256);
    g_diags = iron_diaglist_create();
}

void tearDown(void) {
    iron_arena_free(&g_arena);
    iron_diaglist_free(&g_diags);
}

static const Iron_Diagnostic *find_diag(const Iron_DiagList *dl, int code) {
    for (int i = 0; i < dl->count; i++) {
        if (dl->items[i].code == code) return &dl->items[i];
    }
    return NULL;
}

static void analyze(const char *src) {
    (void)iron_analyze_buffer(src, strlen(src), "test.iron",
                               IRON_ANALYSIS_MODE_CLI,
                               &g_arena, &g_diags, NULL,
        0);
}

/* Int literal RHS bound to Float-typed var -> code 235 + "42.0" suggestion. */
static void test_int_to_float_literal_emits_235(void) {
    const char *src =
        "func main() {\n"
        "  val x: Float = 42\n"
        "}\n";
    analyze(src);
    const Iron_Diagnostic *d235 = find_diag(&g_diags, IRON_ERR_TYPE_MISMATCH_LITERAL);
    TEST_ASSERT_NOT_NULL(d235);
    TEST_ASSERT_NOT_NULL(d235->suggestion);
    TEST_ASSERT_EQUAL_STRING("42.0", d235->suggestion);

    /* And code 202 must NOT be emitted for the same fixture. */
    TEST_ASSERT_NULL(find_diag(&g_diags, IRON_ERR_TYPE_MISMATCH));
}

/* Non-literal RHS (a bool-typed variable) bound to Int annotation stays at
 * code 202 (general type-mismatch) with .suggestion==NULL. */
static void test_non_literal_mismatch_stays_202(void) {
    const char *src =
        "func main() {\n"
        "  val b: Bool = true\n"
        "  val x: Int = b\n"
        "}\n";
    analyze(src);
    const Iron_Diagnostic *d202 = find_diag(&g_diags, IRON_ERR_TYPE_MISMATCH);
    TEST_ASSERT_NOT_NULL(d202);
    TEST_ASSERT_NULL(d202->suggestion);
    TEST_ASSERT_NULL(find_diag(&g_diags, IRON_ERR_TYPE_MISMATCH_LITERAL));
}

/* The number of error diagnostics, and of those with `code`. */
static int count_errors(void) {
    int n = 0;
    for (int i = 0; i < g_diags.count; i++)
        if (g_diags.items[i].level == IRON_DIAG_ERROR) n++;
    return n;
}

static int count_code(int code) {
    int n = 0;
    for (int i = 0; i < g_diags.count; i++)
        if (g_diags.items[i].code == code) n++;
    return n;
}

/* An integer match arm outside the subject's type is E0292 with the type's
 * range, exactly once per arm (#1599): the arm check and the end-of-check
 * report of a literal above the largest Int must not both report it. */
static void test_match_arm_outside_subject_type_is_one_e0292(void) {
    const char *src =
        "func f(n: UInt8, m: Int32, k: Int, u: UInt64, s: Int8) {\n"
        "  match n { 300 -> { println(\"a\") } else -> { println(\"b\") } }\n"
        "  match m { 4294967297 -> { println(\"a\") } else -> { println(\"b\") } }\n"
        "  match k { 9223372036854775808 -> { println(\"a\") } else -> { println(\"b\") } }\n"
        "  match u { -1 -> { println(\"a\") } else -> { println(\"b\") } }\n"
        "  match s { 127 + 1 -> { println(\"a\") } else -> { println(\"b\") } }\n"
        "  match m { 18446744073709551615 - 1 -> { println(\"a\") } else -> { println(\"b\") } }\n"
        "}\n"
        "func main() { f(1, 1, 1, 1, 1) }\n";
    analyze(src);
    TEST_ASSERT_EQUAL_INT(6, count_errors());
    TEST_ASSERT_EQUAL_INT(6, count_code(IRON_ERR_TYPE_MISMATCH_LITERAL));
    const char *want[] = {
        "literal 300 does not fit in UInt8 (0..255)",
        "literal 4294967297 does not fit in Int32 (-2147483648..2147483647)",
        "literal 9223372036854775808 does not fit in Int (-9223372036854775808..9223372036854775807)",
        "literal -1 does not fit in UInt64 (0..18446744073709551615)",
        "constant expression 128 does not fit in Int8 (-128..127)",
        "constant expression 18446744073709551614 does not fit in Int32 (-2147483648..2147483647)",
    };
    for (int w = 0; w < 6; w++) {
        bool found = false;
        for (int i = 0; i < g_diags.count; i++)
            if (g_diags.items[i].message && strcmp(g_diags.items[i].message, want[w]) == 0)
                found = true;
        TEST_ASSERT_TRUE_MESSAGE(found, want[w]);
    }
}

/* A UInt64 or UInt arm above the largest Int is a value of the subject and
 * is accepted (#1599); so is -9223372036854775808 on an Int. */
static void test_match_arm_above_int_on_uint64_is_accepted(void) {
    const char *src =
        "func f(u: UInt64, w: UInt, k: Int) {\n"
        "  match u {\n"
        "    18446744073709551615 -> { println(\"a\") }\n"
        "    0x8000000000000000 + 1 -> { println(\"b\") }\n"
        "    1 << 63 -> { println(\"c\") }\n"
        "    else -> { println(\"d\") }\n"
        "  }\n"
        "  match w { 9223372036854775808 -> { println(\"a\") } else -> { println(\"b\") } }\n"
        "  match k { -9223372036854775808 -> { println(\"a\") } else -> { println(\"b\") } }\n"
        "}\n"
        "func main() { f(1, 1, 1) }\n";
    analyze(src);
    TEST_ASSERT_EQUAL_INT(0, count_errors());
}

/* The same value twice above the largest Int, or INT64_MIN twice, is an
 * unreachable arm, not a duplicate C case label. */
static void test_match_arm_duplicate_64bit_extremes(void) {
    const char *src =
        "func f(u: UInt64, k: Int) {\n"
        "  match u { 18446744073709551615 -> { println(\"a\") } 0xFFFFFFFFFFFFFFFF -> { println(\"b\") } else -> { println(\"c\") } }\n"
        "  match k { -9223372036854775808 -> { println(\"a\") } -9223372036854775808 -> { println(\"b\") } else -> { println(\"c\") } }\n"
        "}\n"
        "func main() { f(1, 1) }\n";
    analyze(src);
    TEST_ASSERT_EQUAL_INT(2, count_errors());
    TEST_ASSERT_EQUAL_INT(2, count_code(IRON_ERR_UNREACHABLE_ARM));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_int_to_float_literal_emits_235);
    RUN_TEST(test_non_literal_mismatch_stays_202);
    RUN_TEST(test_match_arm_outside_subject_type_is_one_e0292);
    RUN_TEST(test_match_arm_above_int_on_uint64_is_accepted);
    RUN_TEST(test_match_arm_duplicate_64bit_extremes);
    return UNITY_END();
}
