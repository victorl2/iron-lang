/* test_borrow_structural.c — B3, no structural change while borrowed
 * (#962). Maps and sets need the standard library and are covered by
 * tests/compile_fail/borrow/structural_*.iron. */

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
    "object Bag {\n"                                                         \
    "    var xs: [Int]\n"                                                    \
    "    var ys: [Int]\n"                                                    \
    "    init() {\n"                                                         \
    "        self.xs = [1, 2, 3]\n"                                          \
    "        self.ys = []\n"                                                 \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func apply(g: func()) {\n"                                              \
    "    g()\n"                                                              \
    "}\n"                                                                    \
    "func keep(g: func()) -> func() {\n"                                     \
    "    return g\n"                                                         \
    "}\n"                                                                    \
    "func touch(var x: Int, g: func()) {\n"                                  \
    "    g()\n"                                                              \
    "    x += 1\n"                                                           \
    "}\n"                                                                    \
    "func read(p: *P, g: func()) -> Int {\n"                                 \
    "    g()\n"                                                              \
    "    return p.hp\n"                                                      \
    "}\n"                                                                    \
    "func peek(x: Int, g: func()) -> Int {\n"                                \
    "    g()\n"                                                              \
    "    return x\n"                                                         \
    "}\n"                                                                    \
    "func show(p: *Int) {\n"                                                 \
    "}\n"
#define TYPES_LINES 34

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

/* The function `f` of `body` (after TYPES) breaks B3 with this message. */
static Iron_BorrowFunc *expect_b3(const char *body, const char *message) {
    char src[8192];
    snprintf(src, sizeof(src), "%s%s", TYPES, body);
    Iron_BorrowResult *res = analyze(src);
    Iron_BorrowFunc *f = find(res, "f");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags.error_count, body);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_BORROW_STAMP_UNVERIFIED, f->stamp, body);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_STRUCTURAL, f->reason_code);
    TEST_ASSERT_EQUAL_STRING(message, f->reason_message);
    TEST_ASSERT_EQUAL_INT(1, f->violations);
    return f;
}

static void expect_verified(const char *body) {
    char src[8192];
    snprintf(src, sizeof(src), "%s%s", TYPES, body);
    Iron_BorrowResult *res = analyze(src);
    Iron_BorrowFunc *f = find(res, "f");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags.error_count, body);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_BORROW_STAMP_VERIFIED, f->stamp, body);
}

/* ── A `for` loop over the list ──────────────────────────────────────────── */

void test_field_list_grown_in_its_loop(void) {
    Iron_BorrowFunc *f = expect_b3(
        "func f() {\n"
        "    var b = Bag()\n"
        "    for x in b.xs {\n"
        "        b.xs.push(x)\n"
        "    }\n"
        "}\n",
        "cannot add to list `b.xs` while a `for` loop over it is running");
    TEST_ASSERT_EQUAL_INT(TYPES_LINES + 4, (int)f->reason_span.line);
}

void test_enforced_violation_is_an_error_with_the_loop_as_related(void) {
    const char *src = TYPES
        "//iron:borrow\n"
        "func f() {\n"
        "    var b = Bag()\n"
        "    for x in b.xs {\n"
        "        b.xs.remove(0)\n"
        "    }\n"
        "}\n";
    analyze(src);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    const Iron_Diagnostic *d = &diags.items[0];
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_STRUCTURAL, d->code);
    TEST_ASSERT_EQUAL_STRING("cannot remove from list `b.xs` while a `for` loop over it is running",
                             d->message);
    TEST_ASSERT_EQUAL_INT(TYPES_LINES + 5, (int)d->span.line);
}

void test_owner_replaced_in_the_loop(void) {
    expect_b3(
        "func f() {\n"
        "    var b = Bag()\n"
        "    for x in b.xs {\n"
        "        b = Bag()\n"
        "    }\n"
        "}\n",
        "cannot replace list `b.xs` while a `for` loop over it is running");
}

void test_field_list_replaced_in_the_loop(void) {
    expect_b3(
        "func f() {\n"
        "    var b = Bag()\n"
        "    for x in b.xs {\n"
        "        b.xs = [x]\n"
        "    }\n"
        "}\n",
        "cannot replace list `b.xs` while a `for` loop over it is running");
}

void test_lambda_run_by_the_callee_changes_the_iterated_list(void) {
    expect_b3(
        "func f() {\n"
        "    var xs = [1, 2, 3]\n"
        "    for x in xs {\n"
        "        apply(func() {\n"
        "            xs.push(x)\n"
        "        })\n"
        "    }\n"
        "}\n",
        "cannot add to list `xs` while a `for` loop over it is running");
}

/* E0346 reports the body of a loop over a plain binding on every build:
 * B3 adds nothing to it. */
void test_plain_binding_in_the_body_is_left_to_e0346(void) {
    const char *src = TYPES
        "//iron:borrow\n"
        "func f() {\n"
        "    var xs = [1, 2, 3]\n"
        "    for x in xs {\n"
        "        xs.push(x)\n"
        "    }\n"
        "}\n";
    Iron_BorrowResult *res = analyze(src);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_LIST_CHANGED_IN_LOOP, diags.items[0].code);
    TEST_ASSERT_EQUAL_INT(0, find(res, "f")->violations);
}

void test_loop_near_misses(void) {
    expect_verified(
        "func f() {\n"
        "    var b = Bag()\n"
        "    var others = [0]\n"
        "    for x in b.xs {\n"
        "        b.xs[0] = x\n"             /* an element write */
        "        b.ys.push(x)\n"            /* another list of the same object */
        "        apply(func() {\n"
        "            others.push(x)\n"      /* another list, in a lambda */
        "        })\n"
        "    }\n"
        "    b.xs.push(4)\n"                /* after the loop */
        "    for x in b.xs.copy() {\n"
        "        b.xs.push(x)\n"            /* the loop is over a copy */
        "    }\n"
        "    var i = 0\n"
        "    while i < 3 {\n"
        "        b.xs.push(i)\n"            /* an index loop borrows nothing */
        "        i += 1\n"
        "    }\n"
        "    for x in b.xs {\n"
        "        var c = Bag()\n"
        "        c.xs.push(x)\n"            /* the same field of another object */
        "    }\n"
        "}\n");
}

/* A handle pointed at another object in the loop names another list from
 * then on: nothing is claimed about it. */
void test_handle_pointed_elsewhere_is_not_followed(void) {
    expect_verified(
        "func f(first: *var Bag, second: *var Bag) {\n"
        "    var p = first\n"
        "    for x in p.xs {\n"
        "        p = second\n"
        "        p.xs.push(x)\n"
        "    }\n"
        "}\n");
}

/* ── An element borrowed by a call ───────────────────────────────────────── */

void test_element_pointer_and_a_lambda_that_grows_the_list(void) {
    expect_b3(
        "func f() -> Int {\n"
        "    var xs = [P(1), P(2)]\n"
        "    return read(&xs[0], func() {\n"
        "        xs.push(P(4))\n"
        "    })\n"
        "}\n",
        "cannot add to list `xs` while a pointer to one of its elements is in use");
}

void test_element_passed_to_a_var_parameter(void) {
    expect_b3(
        "func f() {\n"
        "    var xs = [1, 2, 3]\n"
        "    touch(xs[0], func() {\n"
        "        xs.clear()\n"
        "    })\n"
        "}\n",
        "cannot remove from list `xs` while a pointer to one of its elements is in use");
}

void test_element_of_a_field_list(void) {
    expect_b3(
        "func f() {\n"
        "    var b = Bag()\n"
        "    touch(b.xs[1], func() {\n"
        "        b.xs.pop()\n"
        "    })\n"
        "}\n",
        "cannot remove from list `b.xs` while a pointer to one of its elements is in use");
}

void test_element_near_misses(void) {
    expect_verified(
        "func f() -> Int {\n"
        "    var xs = [1, 2, 3]\n"
        "    var others = [0]\n"
        "    touch(xs[0], func() {\n"
        "        others.push(1)\n"          /* another list */
        "    })\n"
        "    xs.push(4)\n"                  /* after the call */
        "    val n = peek(xs[0], func() {\n"
        "        xs.push(5)\n"              /* the element was copied, not borrowed */
        "    })\n"
        "    var ps = [P(1), P(2)]\n"
        "    return n + read(&ps[0], func() {\n"
        "        ps[1] = P(9)\n"            /* an element write */
        "    })\n"
        "}\n");
}

/* ── A pointer into a nullable ───────────────────────────────────────────── */

void test_pointer_into_a_nullable_set_to_null(void) {
    Iron_BorrowFunc *f = expect_b3(
        "func f() {\n"
        "    var opt: P? = P(1)\n"
        "    if opt != null {\n"
        "        val p = &opt.hp\n"
        "        opt = null\n"
        "        show(p)\n"
        "    }\n"
        "}\n",
        "`p` is used after `opt`, which it points into, was set to a value that may be null");
    TEST_ASSERT_EQUAL_INT(TYPES_LINES + 6, (int)f->reason_span.line);
}

void test_nullable_near_misses(void) {
    expect_verified(
        "func f() {\n"
        "    var opt: P? = P(1)\n"
        "    if opt != null {\n"
        "        val p = &opt.hp\n"
        "        opt = P(2)\n"              /* still a value to point into */
        "        show(p)\n"
        "    }\n"
        "    if opt != null {\n"
        "        val q = &opt.hp\n"
        "        show(q)\n"
        "        opt = null\n"              /* q is not used again */
        "    }\n"
        "    var plain = P(3)\n"
        "    val r = &plain.hp\n"
        "    plain = P(4)\n"                /* not a nullable */
        "    show(r)\n"
        "}\n");
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_field_list_grown_in_its_loop);
    RUN_TEST(test_enforced_violation_is_an_error_with_the_loop_as_related);
    RUN_TEST(test_owner_replaced_in_the_loop);
    RUN_TEST(test_field_list_replaced_in_the_loop);
    RUN_TEST(test_lambda_run_by_the_callee_changes_the_iterated_list);
    RUN_TEST(test_plain_binding_in_the_body_is_left_to_e0346);
    RUN_TEST(test_loop_near_misses);
    RUN_TEST(test_handle_pointed_elsewhere_is_not_followed);
    RUN_TEST(test_element_pointer_and_a_lambda_that_grows_the_list);
    RUN_TEST(test_element_passed_to_a_var_parameter);
    RUN_TEST(test_element_of_a_field_list);
    RUN_TEST(test_element_near_misses);
    RUN_TEST(test_pointer_into_a_nullable_set_to_null);
    RUN_TEST(test_nullable_near_misses);
    return UNITY_END();
}
