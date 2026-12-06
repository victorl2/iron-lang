/* test_borrow_loans.c — the loan model and B1, a loan does not outlive its
 * origin (#961). The arena cases need the standard library and are covered
 * by tests/compile_fail/borrow/loan_arena_*.iron. */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "hir/stdlib_origin.h"
#include "util/arena.h"
#include "diagnostics/diagnostics.h"
#include "stb_ds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Iron_Arena    arena;
static Iron_DiagList diags;

void setUp(void) {
    arena = iron_arena_create(131072);
    diags = iron_diaglist_create();
    iron_borrow_config_reset();
    iron_stdlib_origin_reset();
}

void tearDown(void) {
    iron_borrow_config_reset();
    iron_stdlib_origin_reset();
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

#define TYPES                                                                \
    "object P {\n"                                                           \
    "    var hp: Int\n"                                                      \
    "    init(hp: Int) {\n"                                                  \
    "        self.hp = hp\n"                                                 \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "object Slot {\n"                                                        \
    "    var p: ?*P\n"                                                       \
    "    var uses: Int\n"                                                    \
    "    init() {\n"                                                         \
    "        self.p = null\n"                                                \
    "        self.uses = 0\n"                                                \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "object Holder {\n"                                                      \
    "    val p: *P\n"                                                        \
    "}\n"

static Iron_BorrowResult *analyze(const char *src) {
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), "src/main.iron",
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.borrow);
    return r.borrow;
}

static Iron_BorrowFunc *find(Iron_BorrowResult *res, const char *name) {
    for (int i = 0; i < res->count; i++)
        if (strcmp(res->funcs[i].name, name) == 0) return &res->funcs[i];
    TEST_FAIL_MESSAGE(name);
    return NULL;
}

static const Iron_Diagnostic *first_error(int code) {
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].level == IRON_DIAG_ERROR && diags.items[i].code == code)
            return &diags.items[i];
    return NULL;
}

/* The function `f` of `body` (after TYPES) breaks B1 with this message. */
static Iron_BorrowFunc *expect_b1(const char *body, const char *message) {
    char src[4096];
    snprintf(src, sizeof(src), "%s%s", TYPES, body);
    Iron_BorrowResult *res = analyze(src);
    Iron_BorrowFunc *f = find(res, "f");
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_BORROW_STAMP_UNVERIFIED, f->stamp, body);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_OUTLIVES, f->reason_code);
    TEST_ASSERT_EQUAL_STRING(message, f->reason_message);
    TEST_ASSERT_EQUAL_INT(1, f->violations);
    return f;
}

static void expect_verified(const char *body) {
    char src[4096];
    snprintf(src, sizeof(src), "%s%s", TYPES, body);
    Iron_BorrowResult *res = analyze(src);
    Iron_BorrowFunc *f = find(res, "f");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags.error_count, body);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_BORROW_STAMP_VERIFIED, f->stamp, body);
}

/* ── Locals ──────────────────────────────────────────────────────────────── */

void test_pointer_to_block_local_read_after_the_block(void) {
    Iron_BorrowFunc *f = expect_b1(
        "func f() -> Int {\n"
        "    var p: ?*P = null\n"
        "    {\n"
        "        val inner = P(5)\n"
        "        p = &inner\n"
        "    }\n"
        "    if p != null {\n"
        "        return p.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "`p` is used after `inner`, which it borrows from, went out of scope");
    /* Not enforced: recorded on the stamp, not reported. */
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(17 + 7, (int)f->reason_span.line);
}

void test_enforced_violation_is_an_error_that_points_at_the_end(void) {
    const char *src = TYPES
        "//iron:borrow\n"
        "func f() -> Int {\n"
        "    var slot = Slot()\n"
        "    {\n"
        "        val inner = P(5)\n"
        "        slot.p = &inner\n"
        "    }\n"
        "    val q = slot.p\n"
        "    if q != null {\n"
        "        return q.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n";
    analyze(src);
    const Iron_Diagnostic *d = first_error(IRON_ERR_BORROW_OUTLIVES);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_STRING(
        "`slot` is used after `inner`, which it borrows from, went out of scope", d->message);
    TEST_ASSERT_EQUAL_INT(17 + 8, (int)d->span.line);
    TEST_ASSERT_EQUAL_INT(17 + 7, (int)d->related_span.line);
    TEST_ASSERT_EQUAL_STRING("`inner` ends here", d->related_label);
}

void test_vouched_function_keeps_its_stamp(void) {
    const char *src = TYPES
        "//iron:noborrow\n"
        "func f() -> Int {\n"
        "    var p: ?*P = null\n"
        "    {\n"
        "        val inner = P(5)\n"
        "        p = &inner\n"
        "    }\n"
        "    if p != null {\n"
        "        return p.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n";
    Iron_BorrowFunc *f = find(analyze(src), "f");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VOUCHED, f->stamp);
    TEST_ASSERT_EQUAL_INT(1, f->violations);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
}

void test_pointer_carried_into_the_next_iteration(void) {
    expect_b1(
        "func f() -> Int {\n"
        "    var last: ?*P = null\n"
        "    var total = 0\n"
        "    var i = 0\n"
        "    while i < 3 {\n"
        "        if last != null {\n"
        "            total += last.hp\n"
        "        }\n"
        "        val cur = P(i)\n"
        "        last = &cur\n"
        "        i += 1\n"
        "    }\n"
        "    return total\n"
        "}\n",
        "`last` may be used after `cur`, which it borrows from, went out of scope");
}

void test_break_leaves_the_block_too(void) {
    expect_b1(
        "func f() -> Int {\n"
        "    var last: ?*P = null\n"
        "    while true {\n"
        "        val cur = P(1)\n"
        "        last = &cur\n"
        "        break\n"
        "    }\n"
        "    if last != null {\n"
        "        return last.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        /* `while true` is not known to run: the loop may be skipped. */
        "`last` may be used after `cur`, which it borrows from, went out of scope");
}

void test_copy_of_a_pointer_carries_the_loan(void) {
    expect_b1(
        "func f() -> Int {\n"
        "    var kept: ?*P = null\n"
        "    {\n"
        "        val inner = P(5)\n"
        "        val p = &inner\n"
        "        val h = Holder(p)\n"
        "        kept = h.p\n"
        "    }\n"
        "    if kept != null {\n"
        "        return kept.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "`kept` is used after `inner`, which it borrows from, went out of scope");
}

void test_pointer_through_a_pointer_borrows_from_the_same_origin(void) {
    expect_b1(
        "func f() -> Int {\n"
        "    var field: ?*var Int = null\n"
        "    {\n"
        "        var inner = P(5)\n"
        "        val p = &inner\n"
        "        field = &p.hp\n"
        "    }\n"
        "    if field != null {\n"
        "        return 1\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "`field` is used after `inner`, which it borrows from, went out of scope");
}

/* ── Returned values ─────────────────────────────────────────────────────── */

void test_returned_object_holds_a_pointer_to_a_local(void) {
    Iron_BorrowFunc *f = expect_b1(
        "func f() -> Holder {\n"
        "    val x = P(5)\n"
        "    val h = Holder(&x)\n"
        "    return h\n"
        "}\n",
        "the returned value borrows from `x`, which ends when the function returns");
    TEST_ASSERT_EQUAL_INT(17 + 4, (int)f->reason_span.line);
}

void test_returning_the_address_directly_is_left_to_E0271(void) {
    const char *src = TYPES
        "//iron:borrow\n"
        "func f() -> *P {\n"
        "    val x = P(5)\n"
        "    return &x\n"
        "}\n";
    analyze(src);
    TEST_ASSERT_NOT_NULL(first_error(IRON_ERR_PTR_ESCAPE_STACK_REF));
    TEST_ASSERT_NULL(first_error(IRON_ERR_BORROW_OUTLIVES));
}

void test_returning_a_pointer_from_a_parameter_is_fine(void) {
    expect_verified(
        "func f(p: *P, own: P) -> *P {\n"
        "    val same = p\n"
        "    val q = &own.hp\n"
        "    if q != null {\n"
        "        return same\n"
        "    }\n"
        "    return same\n"
        "}\n");
}

/* ── Heap ────────────────────────────────────────────────────────────────── */

void test_pointer_into_heap_value_read_after_free(void) {
    Iron_BorrowFunc *f = expect_b1(
        "func f() -> Int {\n"
        "    var h = heap P(7)\n"
        "    val v = Holder(&h)\n"
        "    free h\n"
        "    return v.p.hp\n"
        "}\n",
        "`v` is used after `h`, which it borrows from, was freed");
    TEST_ASSERT_EQUAL_INT(17 + 5, (int)f->reason_span.line);
}

void test_free_on_one_path(void) {
    expect_b1(
        "func f(early: Bool) -> Int {\n"
        "    var h = heap P(7)\n"
        "    val p = &h\n"
        "    if early {\n"
        "        free h\n"
        "    } else {\n"
        "        leak h\n"
        "    }\n"
        "    return p.hp\n"
        "}\n",
        "`p` may be used after `h`, which it borrows from, was freed");
}

void test_deferred_free_ends_what_is_returned(void) {
    expect_b1(
        "func f() -> *var Int {\n"
        "    var h = heap P(7)\n"
        "    defer free h\n"
        "    val field = &h.hp\n"
        "    return field\n"
        "}\n",
        "the returned value borrows from `h`, which is freed before the function returns");
}

void test_heap_value_is_not_ended_by_its_block(void) {
    /* A heap value lives until it is freed, whatever block declared it. */
    expect_verified(
        "func f() -> Int {\n"
        "    var p: ?*P = null\n"
        "    {\n"
        "        val h = heap P(7)\n"
        "        leak h\n"
        "        p = &h\n"
        "    }\n"
        "    if p != null {\n"
        "        return p.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n");
}

/* ── Near misses ─────────────────────────────────────────────────────────── */

void test_outer_origin_is_still_alive(void) {
    expect_verified(
        "func f() -> Int {\n"
        "    var slot = Slot()\n"
        "    val outer = P(7)\n"
        "    {\n"
        "        val inner = P(8)\n"
        "        slot.p = &outer\n"
        "        slot.uses = inner.hp\n"
        "    }\n"
        "    val q = slot.p\n"
        "    if q != null {\n"
        "        return q.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n");
}

void test_new_target_before_the_next_use(void) {
    expect_verified(
        "func f() -> Int {\n"
        "    var total = 0\n"
        "    var cur: ?*P = null\n"
        "    var i = 0\n"
        "    while i < 3 {\n"
        "        val item = P(i)\n"
        "        cur = &item\n"
        "        if cur != null {\n"
        "            total += cur.hp\n"
        "        }\n"
        "        i += 1\n"
        "    }\n"
        "    cur = null\n"
        "    return total\n"
        "}\n");
}

void test_field_that_holds_no_borrow_can_still_be_read(void) {
    expect_verified(
        "func f() -> Int {\n"
        "    var slot = Slot()\n"
        "    {\n"
        "        val inner = P(5)\n"
        "        slot.p = &inner\n"
        "        slot.uses += 1\n"
        "    }\n"
        "    slot.uses += 1\n"
        "    slot.p = null\n"
        "    val q = slot.p\n"
        "    if q != null {\n"
        "        return q.hp\n"
        "    }\n"
        "    return slot.uses\n"
        "}\n");
}

void test_free_after_the_last_use(void) {
    expect_verified(
        "func f() -> Int {\n"
        "    var h = heap P(7)\n"
        "    val v = Holder(&h)\n"
        "    val hp = v.p.hp\n"
        "    free h\n"
        "    return hp\n"
        "}\n");
}

void test_closure_called_inside_the_block(void) {
    expect_verified(
        "func f() -> Int {\n"
        "    var total = 0\n"
        "    {\n"
        "        val x = P(5)\n"
        "        val p = &x\n"
        "        val read = func() -> Int { return p.hp }\n"
        "        total = read()\n"
        "    }\n"
        "    return total\n"
        "}\n");
}

void test_closure_called_after_the_block(void) {
    expect_b1(
        "func f() -> Int {\n"
        "    var read: func() -> Int = func() -> Int { return 0 }\n"
        "    {\n"
        "        val x = P(5)\n"
        "        val p = &x\n"
        "        read = func() -> Int { return p.hp }\n"
        "    }\n"
        "    return read()\n"
        "}\n",
        "`read` is used after `x`, which it borrows from, went out of scope");
}

/* ── drop ────────────────────────────────────────────────────────────────── */

#define GUARD                                                                \
    "object Guard {\n"                                                       \
    "    var p: ?*P\n"                                                       \
    "    init() {\n"                                                         \
    "        self.p = null\n"                                                \
    "    }\n"                                                                \
    "    drop {\n"                                                           \
    "        val q = self.p\n"                                               \
    "    }\n"                                                                \
    "}\n"

void test_value_with_drop_outlives_what_it_points_to(void) {
    expect_b1(GUARD
        "func f() {\n"
        "    var g = Guard()\n"
        "    val target = P(4)\n"
        "    g.p = &target\n"
        "}\n",
        "`g` still borrows from `target` when its `drop` block runs, and `target` is "
        "destroyed first");
}

void test_value_with_drop_declared_after_its_target(void) {
    expect_verified(GUARD
        "func f() {\n"
        "    val target = P(4)\n"
        "    var g = Guard()\n"
        "    g.p = &target\n"
        "}\n");
}

void test_value_without_drop_may_dangle_unused(void) {
    expect_verified(
        "func f() {\n"
        "    var slot = Slot()\n"
        "    val target = P(4)\n"
        "    slot.p = &target\n"
        "}\n");
}

void test_function_without_borrows_is_verified(void) {
    expect_verified(
        "func f() -> Int {\n"
        "    val a = P(1)\n"
        "    var total = 0\n"
        "    var i = 0\n"
        "    while i < 4 {\n"
        "        total += a.hp + i\n"
        "        i += 1\n"
        "    }\n"
        "    return total\n"
        "}\n");
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_pointer_to_block_local_read_after_the_block);
    RUN_TEST(test_enforced_violation_is_an_error_that_points_at_the_end);
    RUN_TEST(test_vouched_function_keeps_its_stamp);
    RUN_TEST(test_pointer_carried_into_the_next_iteration);
    RUN_TEST(test_break_leaves_the_block_too);
    RUN_TEST(test_copy_of_a_pointer_carries_the_loan);
    RUN_TEST(test_pointer_through_a_pointer_borrows_from_the_same_origin);
    RUN_TEST(test_returned_object_holds_a_pointer_to_a_local);
    RUN_TEST(test_returning_the_address_directly_is_left_to_E0271);
    RUN_TEST(test_returning_a_pointer_from_a_parameter_is_fine);
    RUN_TEST(test_pointer_into_heap_value_read_after_free);
    RUN_TEST(test_free_on_one_path);
    RUN_TEST(test_deferred_free_ends_what_is_returned);
    RUN_TEST(test_heap_value_is_not_ended_by_its_block);
    RUN_TEST(test_outer_origin_is_still_alive);
    RUN_TEST(test_new_target_before_the_next_use);
    RUN_TEST(test_field_that_holds_no_borrow_can_still_be_read);
    RUN_TEST(test_free_after_the_last_use);
    RUN_TEST(test_closure_called_inside_the_block);
    RUN_TEST(test_closure_called_after_the_block);
    RUN_TEST(test_value_with_drop_outlives_what_it_points_to);
    RUN_TEST(test_value_with_drop_declared_after_its_target);
    RUN_TEST(test_value_without_drop_may_dangle_unused);
    RUN_TEST(test_function_without_borrows_is_verified);
    return UNITY_END();
}
