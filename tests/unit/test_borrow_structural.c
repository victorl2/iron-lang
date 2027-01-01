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
    iron_borrow_config_set_default(IRON_BORROW_OFF);   /* a test turns the checker on itself */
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
    "func apply(g: func() -> Void) {\n"                                              \
    "    g()\n"                                                              \
    "}\n"                                                                    \
    "func keep(g: func() -> Void) -> func() -> Void {\n"                                     \
    "    return g\n"                                                         \
    "}\n"                                                                    \
    "func touch(var x: Int, g: func() -> Void) {\n"                                  \
    "    g()\n"                                                              \
    "    x += 1\n"                                                           \
    "}\n"                                                                    \
    "func read(p: *P, g: func() -> Void) -> Int {\n"                                 \
    "    g()\n"                                                              \
    "    return p.hp\n"                                                      \
    "}\n"                                                                    \
    "func peek(x: Int, g: func() -> Void) -> Int {\n"                                \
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

/* The same, where the report is an error of every build (#2840): the view
 * is of a global, of a part of one, of a local that a closure captured or
 * of what lies behind a `shared` handle (#2963). */
static Iron_BorrowFunc *expect_b3_always(const char *body, const char *message) {
    char src[8192];
    snprintf(src, sizeof(src), "%s%s", TYPES, body);
    Iron_BorrowResult *res = analyze(src);
    Iron_BorrowFunc *f = find(res, "f");
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, diags.error_count, body);
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level != IRON_DIAG_ERROR) continue;
        TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_STRUCTURAL, diags.items[i].code);
        TEST_ASSERT_EQUAL_STRING(message, diags.items[i].message);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_BORROW_STAMP_UNVERIFIED, f->stamp, body);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_STRUCTURAL, f->reason_code);
    TEST_ASSERT_EQUAL_STRING(message, f->reason_message);
    TEST_ASSERT_EQUAL_INT(1, f->violations);
    /* (The next program of the test starts with no error.) */
    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();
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
        "func f(first: shared Bag, second: shared Bag) {\n"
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
        "    return read(xs[0], func() {\n"
        "        xs.push(P(4))\n"
        "    })\n"
        "}\n",
        "cannot add to list `xs` while a pointer to one of its elements is in use");
}

void test_lent_nocopy_element_and_a_lambda_that_clears_the_list(void) {
    expect_b3(
        "nocopy object Token { val n: Int }\n"
        "func sample(t: Token, cb: func() -> Void) -> Int { cb()\n    return t.n\n}\n"
        "func f() -> Int {\n"
        "    var xs = [Token(1)]\n"
        "    return sample(xs[0], func() { xs.clear() })\n"
        "}\n",
        "cannot remove from list `xs` while a pointer to one of its elements is in use");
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
        "    return n + read(ps[0], func() {\n"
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
        "        val p: *Int = opt.hp\n"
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
        "        val p: *Int = opt.hp\n"
        "        opt = P(2)\n"              /* still a value to point into */
        "        show(p)\n"
        "    }\n"
        "    if opt != null {\n"
        "        val q: *Int = opt.hp\n"
        "        show(q)\n"
        "        opt = null\n"              /* q is not used again */
        "    }\n"
        "    var plain = P(3)\n"
        "    val r: *Int = plain.hp\n"
        "    plain = P(4)\n"                /* not a nullable */
        "    show(r)\n"
        "}\n");
}

/* ── Changes made by a called function ───────────────────────────────────── */

#define SACK                                                                 \
    "var shared_: [Int] = [1, 2]\n"                                           \
    "object Sack {\n"                                                        \
    "    var xs: [Int]\n"                                                    \
    "    var ys: [Int]\n"                                                    \
    "    init() {\n"                                                         \
    "        self.xs = [1, 2, 3]\n"                                          \
    "        self.ys = []\n"                                                 \
    "    }\n"                                                                \
    "    func wipe() {\n"                                                    \
    "        self.xs.clear()\n"                                              \
    "    }\n"                                                                \
    "    func note(x: Int) {\n"                                              \
    "        self.ys.push(x)\n"                                              \
    "    }\n"                                                                \
    "    func wipe_twice() {\n"                                              \
    "        self.wipe()\n"                                                  \
    "        self.wipe()\n"                                                  \
    "    }\n"                                                                \
    "    func renew() {\n"                                                   \
    "        self.xs = [9]\n"                                                \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func grow(var xs: [Int]) {\n"                                           \
    "    xs.push(1)\n"                                                       \
    "}\n"                                                                    \
    "func total(xs: [Int]) -> Int {\n"                                       \
    "    return xs.len()\n"                                                  \
    "}\n"                                                                    \
    "func empty(var s: Sack) {\n"                                           \
    "    s.wipe()\n"                                                         \
    "}\n"                                                                    \
    "func ping(n: Int) {\n"                                                  \
    "    if n > 0 {\n"                                                       \
    "        pong(n - 1)\n"                                                  \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func pong(n: Int) {\n"                                                  \
    "    ping(n)\n"                                                          \
    "    shared_.push(n)\n"                                                   \
    "}\n"
#define SACK_LINES 40

void test_method_of_the_owner_changes_the_iterated_list(void) {
    Iron_BorrowFunc *f = expect_b3(
        SACK
        "func f() {\n"
        "    var s = Sack()\n"
        "    for x in s.xs {\n"
        "        s.wipe()\n"
        "    }\n"
        "}\n",
        "cannot call `Sack.wipe`, which changes list `s.xs`, while a `for` loop over it is "
        "running");
    TEST_ASSERT_EQUAL_INT(TYPES_LINES + SACK_LINES + 4, (int)f->reason_span.line);
}

void test_the_label_names_the_callee_and_its_line(void) {
    const char *src = TYPES SACK
        "//iron:borrow\n"
        "func f() {\n"
        "    var s = Sack()\n"
        "    for x in s.xs {\n"
        "        s.wipe_twice()\n"
        "    }\n"
        "}\n";
    analyze(src);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    const Iron_Diagnostic *d = &diags.items[0];
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_STRUCTURAL, d->code);
    TEST_ASSERT_EQUAL_STRING(
        "cannot call `Sack.wipe_twice`, which changes list `s.xs`, while a `for` loop over it "
        "is running", d->message);
    /* The line of wipe_twice that does it: its first call of wipe(). */
    char want[160];
    snprintf(want, sizeof(want), "`Sack.wipe_twice` adds to or removes from it, main.iron:%d",
             TYPES_LINES + 16);
    TEST_ASSERT_NOT_NULL(d->label);
    TEST_ASSERT_EQUAL_STRING(want, d->label);
}

void test_helper_given_the_list_by_var(void) {
    expect_b3(
        SACK
        "func f() {\n"
        "    var xs = [1, 2, 3]\n"
        "    for x in xs {\n"
        "        grow(xs)\n"
        "    }\n"
        "}\n",
        "cannot call `grow`, which changes list `xs`, while a `for` loop over it is running");
}

void test_callee_reaches_the_list_through_a_pointer(void) {
    expect_b3(
        SACK
        "func f() {\n"
        "    var s = Sack()\n"
        "    for x in s.xs {\n"
        "        empty(s)\n"
        "    }\n"
        "}\n",
        "cannot call `empty`, which changes list `s.xs`, while a `for` loop over it is running");
}

void test_callee_replaces_the_list(void) {
    expect_b3(
        SACK
        "func f() {\n"
        "    var s = Sack()\n"
        "    for x in s.xs {\n"
        "        s.renew()\n"
        "    }\n"
        "}\n",
        "cannot call `Sack.renew`, which changes list `s.xs`, while a `for` loop over it is "
        "running");
}

void test_global_list_changed_by_functions_that_call_each_other(void) {
    expect_b3(
        SACK
        "func f() {\n"
        "    for x in shared_ {\n"
        "        ping(x)\n"
        "    }\n"
        "}\n",
        "cannot call `ping`, which changes list `shared_`, while a `for` loop over it is running");
}

void test_element_held_while_the_callee_grows_the_list(void) {
    /* The list itself in the same call is E0330's. */
    expect_b3(
        SACK
        "func both(p: *Int, s: shared Sack) {\n"
        "    s.wipe()\n"
        "}\n"
        "func f() {\n"
        "    val s = shared Sack()\n"
        "    both(s.xs[0], s)\n"
        "}\n",
        "cannot call `both`, which changes list `s.xs`, while a pointer to one of its elements "
        "is in use");
}

void test_same_call_growing_the_list_is_left_to_e0330(void) {
    /* E0330 rejects this on every build; B3 does not say it a second time. */
    static const char *const bodies[] = {
        "func both(p: *Int, var xs: [Int]) {\n"
        "    xs.push(1)\n"
        "}\n"
        "func f() {\n"
        "    var xs = [1, 2, 3]\n"
        "    both(xs[0], xs)\n"
        "}\n",
        "object Sack2 {\n"
        "    var items: [Int]\n"
        "    init() {\n"
        "        self.items = [1, 2]\n"
        "    }\n"
        "    func grow(p: *Int) {\n"
        "        self.items.push(1)\n"
        "    }\n"
        "}\n"
        "func f() {\n"
        "    var s = Sack2()\n"
        "    s.grow(s.items[0])\n"
        "}\n",
    };
    for (int b = 0; b < 2; b++) {
        iron_diaglist_free(&diags);
        diags = iron_diaglist_create();
        iron_borrow_config_reset();
        iron_borrow_config_set_default(IRON_BORROW_ON);
        Iron_BorrowResult *res = analyze(bodies[b]);
        Iron_BorrowFunc *f = find(res, "f");
        int e0330 = 0, e0377 = 0;
        for (int i = 0; i < diags.count; i++) {
            if (diags.items[i].code == IRON_ERR_PTR_INTO_LIST) e0330++;
            if (diags.items[i].code == IRON_ERR_BORROW_STRUCTURAL) e0377++;
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, e0330, bodies[b]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, e0377, bodies[b]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, f->violations, bodies[b]);
    }
}

void test_call_near_misses(void) {
    expect_verified(
        SACK
        "func f() {\n"
        "    var s = Sack()\n"
        "    var t = Sack()\n"
        "    for x in s.xs {\n"
        "        s.note(x)\n"               /* another list of the same object */
        "        t.wipe()\n"                /* the same list of another object */
        "        val n = total(s.xs)\n"     /* passed by value: the callee has a copy */
        "        grow(s.ys)\n"
        "        empty(t)\n"
        "    }\n"
        "    s.wipe()\n"                    /* after the loop */
        "    var xs = [1, 2, 3]\n"
        "    for x in xs {\n"
        "        ping(x)\n"                 /* changes the global list, not this one */
        "        apply(func() {\n"
        "            s.wipe()\n"
        "        })\n"
        "    }\n"
        "    for x in shared_.copy() {\n"
        "        ping(x)\n"
        "    }\n"
        "}\n");
}

void test_unused_callback_and_distinct_destructured_roots(void) {
    expect_verified(
        "func ignore(f: func() -> Void) {}\n"
        "\n"
        "var xs: [Int] = [1]\n"
        "func grow(n: Int) { xs.push(n) }\n"
        "\n"
        "func unused_callback() {\n"
        "    for x in xs {\n"
        "        ignore(func() { grow(x) })\n"
        "    }\n"
        "    println(\"{xs.len()}\")\n"
        "}\n"
        "\n"
        "func empty(r: shared [Int]) { r.clear() }\n"
        "\n"
        "func f() {\n"
        "    unused_callback()\n"
        "    val a: shared [Int] = shared [1]\n"
        "    val b: shared [Int] = shared [2]\n"
        "    val (left, right) = (a, b)\n"
        "    for x in left {\n"
        "        empty(right)\n"
        "        println(\"{x} {right.len()}\")\n"
        "    }\n"
        "}\n");
}

void test_zero_executions_do_not_call_a_callback(void) {
    expect_verified(
        "var items: [Int] = [1]\nfunc grow(n: Int) { items.push(n) }\n"
        "func never(cb: func() -> Void) { for i in range(0) { cb() } }\n"
        "func f() { for n in items { never(func() { grow(n) }) } }\n");
}

/* A function given to a callee runs during the call when the callee may
 * call it, whatever else the callee does with it (#1723): the fact is the
 * `calls` of the callee's summary, not a reading of its body. */
void test_callback_the_callee_calls_and_keeps(void) {
    expect_b3(
        "var items: [Int] = [1]\nvar kept: func() -> Void = func() { }\n"
        "func empty() { items = [] }\n"
        "func both(cb: func() -> Void) {\n    cb()\n    kept = cb\n}\n"
        "func f() { for n in items { both(func() { empty() }) } }\n",
        "cannot call `empty`, which changes list `items`, while a `for` loop over it is running");
    expect_b3(
        "var items: [Int] = [1]\nvar kept: func() -> Void = func() { }\n"
        "func empty() { items = [] }\n"
        "func both(cb: func() -> Void) {\n    kept = cb\n    cb()\n}\n"
        "func f() { for n in items { both(empty) } }\n",
        "cannot call `empty`, which changes list `items`, while a `for` loop over it is running");
    /* Kept and not called: it does not run during the call. */
    expect_verified(
        "var items: [Int] = [1]\nvar kept: func() -> Void = func() { }\n"
        "func empty() { items = [] }\n"
        "func later(cb: func() -> Void) { kept = cb }\n"
        "func f() { for n in items { later(func() { empty() }) } }\n");
}

/* The callee hands it to a method of an interface, or the call is one:
 * the signature's summary joins what the implementations do. */
void test_callback_called_through_an_interface(void) {
    const char *iface =
        "var items: [Int] = [1]\nfunc empty() { items = [] }\n"
        "interface Runner { readonly func run(cb: func() -> Void) }\n"
        "object Direct impl Runner {\n    val k: Int\n"
        "    readonly func run(cb: func() -> Void) { cb() }\n}\n"
        "object Idle impl Runner {\n    val k: Int\n"
        "    readonly func run(cb: func() -> Void) { }\n}\n"
        "func through(r: Runner, cb: func() -> Void) { r.run(cb) }\n";
    char body[4096];
    snprintf(body, sizeof(body), "%s%s", iface,
             "func f() {\n    val d = Direct(1)\n"
             "    for n in items { through(d, func() { empty() }) }\n}\n");
    expect_b3(body, "cannot call `empty`, which changes list `items`, while a `for` loop over it is running");
    snprintf(body, sizeof(body), "%s%s", iface,
             "func f() {\n    val d: Runner = Direct(1)\n"
             "    for n in items { d.run(func() { empty() }) }\n}\n");
    expect_b3(body, "cannot call `empty`, which changes list `items`, while a `for` loop over it is running");
    snprintf(body, sizeof(body), "%s%s", iface,
             "func f() {\n    val d: Runner = Direct(1)\n"
             "    for n in items { d.run(empty) }\n}\n");
    expect_b3(body, "cannot call `empty`, which changes list `items`, while a `for` loop over it is running");
    /* No implementation calls it. */
    expect_verified(
        "var items: [Int] = [1]\nfunc empty() { items = [] }\n"
        "interface Sitter { readonly func sit(cb: func() -> Void) }\n"
        "object Still impl Sitter {\n    val k: Int\n"
        "    readonly func sit(cb: func() -> Void) { }\n}\n"
        "func f() {\n    val s: Sitter = Still(1)\n"
        "    for n in items { s.sit(func() { empty() }) }\n}\n");
}

/* ── Two names of one list across a call (#1765) ─────────────────────────── */

#define CLASH                                                                \
    "object CG {\n"                                                          \
    "    var xs: [Int]\n"                                                    \
    "    var quiet: [Int]\n"                                                 \
    "    var n: Int\n"                                                       \
    "    init() {\n"                                                         \
    "        self.xs = [1, 2]\n"                                             \
    "        self.quiet = []\n"                                              \
    "        self.n = 0\n"                                                   \
    "    }\n"                                                                \
    "    func walk() {\n"                                                    \
    "        for x in self.xs {\n"                                           \
    "            cwipe()\n"                                                  \
    "            self.n += x\n"                                              \
    "        }\n"                                                            \
    "    }\n"                                                                \
    "    func relay() {\n"                                                   \
    "        self.walk()\n"                                                  \
    "    }\n"                                                                \
    "    func drain(var o: CG) {\n"                                          \
    "        for x in self.xs {\n"                                           \
    "            o.xs = []\n"                                                \
    "            self.n += x\n"                                              \
    "        }\n"                                                            \
    "    }\n"                                                                \
    "    func tally() {\n"                                                   \
    "        for x in self.xs {\n"                                           \
    "            cg.quiet.push(x)\n"                                         \
    "        }\n"                                                            \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "var cg: CG = CG()\n"                                                    \
    "var cg2: CG = CG()\n"                                                   \
    "func cwipe() {\n"                                                       \
    "    cg.xs = []\n"                                                       \
    "}\n"                                                                    \
    "func cping(var o: CG, n: Int) {\n"                                      \
    "    o.n += 1\n"                                                         \
    "    if n > 0 {\n"                                                       \
    "        cpong(o, n - 1)\n"                                              \
    "    }\n"                                                                \
    "    for x in o.xs {\n"                                                  \
    "        cwipe()\n"                                                      \
    "        o.n += x\n"                                                     \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func cpong(var o: CG, n: Int) {\n"                                      \
    "    o.n += 1\n"                                                         \
    "    cping(o, n)\n"                                                      \
    "}\n"                                                                    \
    "func cboth(a: shared CG, b: shared CG) {\n"                             \
    "    for x in a.xs {\n"                                                  \
    "        b.xs = []\n"                                                    \
    "        a.n += x\n"                                                     \
    "    }\n"                                                                \
    "}\n"

void test_receiver_is_the_global_its_method_changes(void) {
    expect_b3(CLASH
              "func f() {\n"
              "    cg.walk()\n"
              "}\n",
              "cannot call `CG.walk` here: it changes list `cg.xs` while its own `for` loop over "
              "it is running");
}

void test_clash_reaches_the_call_through_a_method_that_hands_the_receiver_on(void) {
    expect_b3(CLASH
              "func f() {\n"
              "    cg.relay()\n"
              "}\n",
              "cannot call `CG.relay` here: it changes list `cg.xs` while its own `for` loop over "
              "it is running");
}

void test_clash_through_functions_that_call_each_other(void) {
    expect_b3(CLASH
              "func f() {\n"
              "    cpong(cg, 2)\n"
              "}\n",
              "cannot call `cpong` here: it changes list `cg.xs` while its own `for` loop over it "
              "is running");
}

void test_receiver_given_again_as_a_var_argument(void) {
    expect_b3(CLASH
              "func f() {\n"
              "    var l = CG()\n"
              "    l.drain(l)\n"
              "}\n",
              "cannot call `CG.drain` here: it changes list `l.xs` while its own `for` loop over "
              "it is running");
}

void test_one_handle_given_for_two_parameters(void) {
    expect_b3(CLASH
              "func f() {\n"
              "    val k = shared CG()\n"
              "    cboth(k, k)\n"
              "}\n",
              "cannot call `cboth` here: it changes list `k.xs` while its own `for` loop over it "
              "is running");
}

void test_clash_near_misses(void) {
    /* Another receiver, another global of the type, two places, another
     * list of the same object. */
    expect_verified(CLASH
                    "func f() {\n"
                    "    var l = CG()\n"
                    "    var m = CG()\n"
                    "    l.walk()\n"
                    "    l.relay()\n"
                    "    cg2.walk()\n"
                    "    cpong(l, 2)\n"
                    "    cpong(cg2, 2)\n"
                    "    l.drain(m)\n"
                    "    l.drain(cg)\n"
                    "    cg.tally()\n"
                    "    val k = shared CG()\n"
                    "    val j = shared CG()\n"
                    "    cboth(k, j)\n"
                    "}\n");
}

/* ── A function value the code can see (#1763) ───────────────────────────── */

#define WIPE                                                                 \
    "var items: [Int] = [1, 2]\n"                                            \
    "var quiet: [Int] = [3]\n"                                               \
    "func wipe() {\n"                                                        \
    "    items = []\n"                                                       \
    "}\n"                                                                    \
    "func wipe_at(n: Int) {\n"                                               \
    "    items = []\n"                                                       \
    "}\n"                                                                    \
    "func hush() {\n"                                                        \
    "    quiet = []\n"                                                       \
    "}\n"                                                                    \
    "func hold(g: func() -> Void) {\n"                                       \
    "}\n"                                                                    \
    "func each(g: func(Int) -> Void) {\n"                                    \
    "    val h = g\n"                                                        \
    "    for it in items {\n"                                                \
    "        h(it)\n"                                                        \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func each_wrapped(g: func(Int) -> Void) {\n"                            \
    "    val h = func(n: Int) {\n"                                           \
    "        g(n)\n"                                                         \
    "    }\n"                                                                \
    "    for it in items {\n"                                                \
    "        h(it)\n"                                                        \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func indirect() {\n"                                                    \
    "    val w = wipe\n"                                                     \
    "    w()\n"                                                              \
    "}\n"                                                                    \
    "func hands_on() {\n"                                                    \
    "    apply(wipe)\n"                                                      \
    "}\n"

#define WIPED "cannot call `wipe`, which changes list `items`, while a `for` loop over it is running"

void test_val_bound_to_a_function_is_that_function(void) {
    static const char *const bodies[] = {
        /* called by the `val` */
        "func f() {\n    val w = wipe\n    for x in items {\n        w()\n    }\n}\n",
        /* through a second `val` */
        "func f() {\n    val w = wipe\n    val v = w\n    for x in items {\n        v()\n    }\n}\n",
        /* given to a callee that calls it */
        "func f() {\n    val w = wipe\n    for x in items {\n        apply(w)\n    }\n}\n",
        /* the callee is called through a `val` */
        "func f() {\n    val a = apply\n    for x in items {\n        a(wipe)\n    }\n}\n",
        /* bound in the loop */
        "func f() {\n    for x in items {\n        val w = wipe\n        w()\n    }\n}\n",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        char body[4096];
        snprintf(body, sizeof(body), "%s%s", WIPE, bodies[i]);
        expect_b3(body, WIPED);
    }
}

void test_val_bound_to_a_lambda_runs_where_it_is_called(void) {
    static const char *const bodies[] = {
        "func f() {\n    val l = func() {\n        wipe()\n    }\n    for x in items {\n        l()\n    }\n}\n",
        "func f() {\n    val l = func() {\n        wipe()\n    }\n    for x in items {\n        apply(l)\n    }\n}\n",
        /* one lambda calls another */
        "func f() {\n    val l = func() {\n        wipe()\n    }\n    val m = func() {\n        l()\n    }\n    for x in items {\n        m()\n    }\n}\n",
        /* the same lambda twice under one loop: read once, reported once */
        "func f() {\n    val l = func() {\n        wipe()\n    }\n    for x in items {\n        l()\n        l()\n    }\n}\n",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        char body[4096];
        snprintf(body, sizeof(body), "%s%s", WIPE, bodies[i]);
        expect_b3(body, WIPED);
    }
}

void test_what_a_function_does_through_a_function_value(void) {
    static const char *const bodies[] = {
        "func f() {\n    for x in items {\n        indirect()\n    }\n}\n",
        "func f() {\n    for x in items {\n        hands_on()\n    }\n}\n",
    };
    static const char *const messages[] = {
        "cannot call `indirect`, which changes list `items`, while a `for` loop over it is running",
        "cannot call `hands_on`, which changes list `items`, while a `for` loop over it is running",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        char body[4096];
        snprintf(body, sizeof(body), "%s%s", WIPE, bodies[i]);
        expect_b3(body, messages[i]);
    }
}

void test_callee_runs_its_parameter_through_a_val(void) {
    static const char *const bodies[] = {
        "func f() {\n    each(wipe_at)\n}\n",
        "func f() {\n    each_wrapped(wipe_at)\n}\n",
        "func f() {\n    val w = wipe_at\n    each(w)\n}\n",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        char body[4096];
        snprintf(body, sizeof(body), "%s%s", WIPE, bodies[i]);
        expect_b3(body, "cannot call `wipe_at`, which changes list `items`, while a `for` loop over it "
                        "is running");
    }
    char body[4096];
    snprintf(body, sizeof(body), "%s%s", WIPE,
             "func f() {\n    val l = func(n: Int) {\n        wipe()\n    }\n    each(l)\n}\n");
    expect_b3(body, WIPED);
}

void test_function_value_near_misses(void) {
    static const char *const bodies[] = {
        /* another list */
        "func f() {\n    val h = hush\n    val l = func() {\n        hush()\n    }\n    for x in items {\n        h()\n        l()\n        apply(h)\n        apply(l)\n    }\n}\n",
        /* only bound, or given to a callee that never calls it */
        "func f() {\n    val w = wipe\n    val l = func() {\n        wipe()\n    }\n    for x in items {\n        val v = w\n        hold(w)\n        hold(l)\n    }\n}\n",
        /* after the loop */
        "func f() {\n    val w = wipe\n    for x in items {\n    }\n    w()\n}\n",
        /* a loop over another list */
        "func f() {\n    val w = wipe\n    for x in quiet {\n        w()\n    }\n}\n",
        /* many lambdas that call each other twice: each is read once */
        "func f() {\n    val a = func() {\n        hush()\n    }\n    val b = func() {\n        a()\n        a()\n    }\n    val c = func() {\n        b()\n        b()\n    }\n    val d = func() {\n        c()\n        c()\n    }\n    for x in items {\n        d()\n        d()\n    }\n}\n",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        char body[4096];
        snprintf(body, sizeof(body), "%s%s", WIPE, bodies[i]);
        expect_verified(body);
    }
}

/* A list inside an element of another list (#1764). */
#define GROUPS                                                                                     \
    "object In {\n"                                                                                \
    "    var list: [Int]\n"                                                                        \
    "    init() {\n"                                                                               \
    "        self.list = [1, 2]\n"                                                                 \
    "    }\n"                                                                                      \
    "}\n"                                                                                          \
    "var gs: [In] = [In(), In()]\n"                                                                \
    "var others: [In] = [In()]\n"                                                                  \
    "var rows: [[Int]] = [[1, 2], [3]]\n"                                                          \
    "func wipe() {\n"                                                                              \
    "    gs = []\n"                                                                                \
    "}\n"                                                                                          \
    "func shorten() {\n"                                                                           \
    "    gs.pop()\n"                                                                               \
    "}\n"                                                                                          \
    "func grow_outer() {\n"                                                                        \
    "    gs.push(In())\n"                                                                          \
    "}\n"

void test_outer_list_replaced_under_a_loop_over_an_inner_list(void) {
    expect_b3(
        GROUPS
        "func f() {\n"
        "    for x in gs[0].list {\n"
        "        gs = []\n"
        "    }\n"
        "}\n",
        "cannot replace list `gs[..].list` while a `for` loop over it is running");
    expect_b3(
        GROUPS
        "func f() {\n"
        "    for x in gs[0].list {\n"
        "        wipe()\n"
        "    }\n"
        "}\n",
        "cannot call `wipe`, which changes list `gs[..].list`, while a `for` loop over it is "
        "running");
    expect_b3(
        GROUPS
        "func f() {\n"
        "    for x in rows.get(0) {\n"
        "        rows = []\n"
        "    }\n"
        "}\n",
        "cannot replace list `rows[..]` while a `for` loop over it is running");
}

void test_outer_list_shrunk_under_a_loop_over_an_inner_list(void) {
    expect_b3(
        GROUPS
        "func f() {\n"
        "    for x in gs[0].list {\n"
        "        gs.remove(0)\n"
        "    }\n"
        "}\n",
        "cannot remove an element on the way to list `gs[..].list` while a `for` loop over it "
        "is running");
    expect_b3(
        GROUPS
        "func f() {\n"
        "    for x in gs[0].list {\n"
        "        shorten()\n"
        "    }\n"
        "}\n",
        "cannot call `shorten`, which changes list `gs[..].list`, while a `for` loop over it is "
        "running");
}

void test_inner_list_changed_through_the_loop_variable_s_list(void) {
    expect_b3(
        GROUPS
        "func f() {\n"
        "    for g in gs {\n"
        "        for x in g.list {\n"
        "            gs[0].list = []\n"
        "        }\n"
        "    }\n"
        "}\n",
        "cannot replace list `gs[..].list` while a `for` loop over it is running");
    expect_b3(
        GROUPS
        "func f() {\n"
        "    for x in gs[0].list {\n"
        "        gs[1] = In()\n"             /* an element is named without its index */
        "    }\n"
        "}\n",
        "cannot replace list `gs[..].list` while a `for` loop over it is running");
}

void test_element_path_near_misses(void) {
    expect_verified(
        GROUPS
        "func f() {\n"
        "    for x in gs[0].list {\n"
        "        gs.push(In())\n"            /* grows: the elements move, none ends */
        "        gs.insert(0, In())\n"
        "        grow_outer()\n"
        "        others = []\n"              /* another list */
        "        rows[0][0] = x\n"
        "    }\n"
        "    for g in gs {\n"
        "        for x in g.list {\n"
        "            others.clear()\n"
        "        }\n"
        "    }\n"
        "    for x in rows[0] {\n"
        "        rows[0][1] = 5\n"           /* a number written into the row */
        "    }\n"
        "    wipe()\n"                       /* after the loops */
        "    rows = []\n"
        "}\n");
}

/* ── A local copy of a global handle (#1769) ─────────────────────────────── */

#define HCOPY                                                                \
    "object HG {\n"                                                          \
    "    var xs: [Int]\n"                                                    \
    "    var quiet: [Int]\n"                                                 \
    "    init() {\n"                                                         \
    "        self.xs = [1, 2]\n"                                             \
    "        self.quiet = []\n"                                              \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "var hh: shared HG = shared HG()\n"                                      \
    "val hv: shared HG = shared HG()\n"                                      \
    "val hv2: shared HG = hv\n"                                              \
    "func hwipe() {\n"                                                       \
    "    hh.xs = []\n"                                                       \
    "}\n"                                                                    \
    "func hvwipe() {\n"                                                      \
    "    hv.xs = []\n"                                                       \
    "}\n"                                                                    \
    "func hrepoint() {\n"                                                    \
    "    hh = shared HG()\n"                                                 \
    "}\n"                                                                    \
    "func hset(var a: shared HG) {\n"                                        \
    "    a = shared HG()\n"                                                  \
    "}\n"                                                                    \
    "func hrun(g: func() -> Void) {\n"                                       \
    "    g()\n"                                                              \
    "}\n"                                                                    \
    "func hwalk(a: shared HG) {\n"                                           \
    "    for x in a.xs {\n"                                                  \
    "        hwipe()\n"                                                      \
    "    }\n"                                                                \
    "}\n"

void test_local_copy_of_a_global_handle_names_its_object(void) {
    expect_b3(HCOPY
              "func f() {\n"
              "    val k = hh\n"
              "    for x in k.xs {\n"
              "        hwipe()\n"
              "    }\n"
              "}\n",
              "cannot call `hwipe`, which changes list `hh.xs`, while a `for` loop over it is "
              "running");
    /* The loop over the global, the change through a copy of the copy. */
    expect_b3(HCOPY
              "func f() {\n"
              "    val k0 = hh\n"
              "    val k = k0\n"
              "    for x in hh.xs {\n"
              "        k.xs = []\n"
              "    }\n"
              "}\n",
              "cannot replace list `hh.xs` while a `for` loop over it is running");
    /* The global is assigned before the copy, not after it. */
    expect_b3(HCOPY
              "func f() {\n"
              "    hrepoint()\n"
              "    val k = hh\n"
              "    for x in k.xs {\n"
              "        hrun(func() {\n"
              "            hh.xs = []\n"
              "        })\n"
              "    }\n"
              "}\n",
              "cannot replace list `hh.xs` while a `for` loop over it is running");
}

void test_local_copy_of_a_global_handle_given_to_a_function(void) {
    expect_b3(HCOPY
              "func f() {\n"
              "    val k = hh\n"
              "    hwalk(k)\n"
              "}\n",
              "cannot call `hwalk` here: it changes list `hh.xs` while its own `for` loop over "
              "it is running");
}

void test_global_val_that_copies_a_global_val(void) {
    expect_b3(HCOPY
              "func f() {\n"
              "    for x in hv2.xs {\n"
              "        hvwipe()\n"
              "    }\n"
              "}\n",
              "cannot call `hvwipe`, which changes list `hv.xs`, while a `for` loop over it is "
              "running");
}

void test_global_copy_near_misses(void) {
    /* The global is assigned while the copy is in use: by the function, by
     * a callee, through a `var` parameter, in a lambda, through a `val`
     * bound to a function. The copy is then a name of its own. */
    expect_verified(HCOPY
                    "func f() {\n"
                    "    val k = hh\n"
                    "    hh = shared HG()\n"
                    "    for x in k.xs {\n"
                    "        hwipe()\n"
                    "    }\n"
                    "}\n");
    expect_verified(HCOPY
                    "func f() {\n"
                    "    val k = hh\n"
                    "    hrepoint()\n"
                    "    for x in k.xs {\n"
                    "        hwipe()\n"
                    "    }\n"
                    "}\n");
    expect_verified(HCOPY
                    "func f() {\n"
                    "    val k = hh\n"
                    "    hset(hh)\n"
                    "    for x in k.xs {\n"
                    "        hh.xs = []\n"
                    "    }\n"
                    "}\n");
    expect_verified(HCOPY
                    "func f() {\n"
                    "    val k = hh\n"
                    "    hrun(func() {\n"
                    "        hh = shared HG()\n"
                    "    })\n"
                    "    hwalk(k)\n"
                    "}\n");
    expect_verified(HCOPY
                    "func f() {\n"
                    "    val g = hrepoint\n"
                    "    val k = hh\n"
                    "    g()\n"
                    "    for x in hh.xs {\n"
                    "        k.xs = []\n"
                    "    }\n"
                    "}\n");
    /* Another list of the object, and a change after the loop. */
    expect_verified(HCOPY
                    "func f() {\n"
                    "    val k = hh\n"
                    "    for x in k.xs {\n"
                    "        hh.quiet = []\n"
                    "    }\n"
                    "    hwipe()\n"
                    "}\n");
}

/* A copy names the global's object up to the assignment of the global, not
 * only when nothing in the block assigns it (#1826). */
void test_global_copy_up_to_the_assignment(void) {
    const char *call = "cannot call `hwipe`, which changes list `hh.xs`, while a `for` loop over "
                       "it is running";
    const char *replace = "cannot replace list `hh.xs` while a `for` loop over it is running";
    expect_b3(HCOPY
              "func f() {\n"
              "    val k = hh\n"
              "    for x in k.xs {\n"
              "        hwipe()\n"
              "    }\n"
              "    hh = shared HG()\n"
              "}\n",
              call);
    expect_b3(HCOPY
              "func f() {\n"
              "    val k = hh\n"
              "    for x in hh.xs {\n"
              "        hrun(func() {\n"
              "            k.xs = []\n"
              "        })\n"
              "    }\n"
              "}\n",
              replace);
    /* In the turn that assigns the global: before the assignment. */
    expect_b3(HCOPY
              "func f() {\n"
              "    val k = hh\n"
              "    for x in k.xs {\n"
              "        hwipe()\n"
              "        hrepoint()\n"
              "    }\n"
              "}\n",
              call);
    expect_verified(HCOPY
                    "func f() {\n"
                    "    val k = hh\n"
                    "    for x in k.xs {\n"
                    "        hrepoint()\n"
                    "        hwipe()\n"
                    "    }\n"
                    "}\n");
    /* A lambda bound to a `val` runs where it is called. */
    expect_b3(HCOPY
              "func f() {\n"
              "    val k = hh\n"
              "    val w = func() {\n"
              "        hh.xs = []\n"
              "    }\n"
              "    for x in k.xs {\n"
              "        w()\n"
              "    }\n"
              "    hrepoint()\n"
              "}\n",
              replace);
    expect_verified(HCOPY
                    "func f() {\n"
                    "    val k = hh\n"
                    "    val w = func() {\n"
                    "        hh.xs = []\n"
                    "    }\n"
                    "    hrepoint()\n"
                    "    for x in k.xs {\n"
                    "        w()\n"
                    "    }\n"
                    "}\n");
}

/* The callee's copy, and the function the caller gives it (#1826). */
void test_global_copy_under_a_given_function(void) {
#define HEACH                                                                \
    "func heach(g: func(Int) -> Void) {\n"                                   \
    "    val k = hh\n"                                                       \
    "    for x in k.xs {\n"                                                  \
    "        g(x)\n"                                                         \
    "    }\n"                                                                \
    "}\n"
    expect_b3(HCOPY HEACH
              "func f() {\n"
              "    heach(func(x: Int) {\n"
              "        hh.xs = []\n"
              "        hrepoint()\n"
              "    })\n"
              "}\n",
              "cannot replace list `hh.xs` while `heach` iterates it");
    expect_verified(HCOPY HEACH
                    "func f() {\n"
                    "    heach(func(x: Int) {\n"
                    "        hrepoint()\n"
                    "        hh.xs = []\n"
                    "    })\n"
                    "}\n");
#undef HEACH
}

/* ── A view is named by the list it is a view of (#2204) ─────────────────── */

#define VIEWS                                                                \
    "var vg: [Int] = [1, 2, 3]\n"                                            \
    "var vother: [Int] = [1, 2, 3]\n"                                        \
    "func vgrow() {\n"                                                       \
    "    vg.push(4)\n"                                                       \
    "}\n"                                                                    \
    "func vgrow_other() {\n"                                                 \
    "    vother.push(4)\n"                                                   \
    "}\n"                                                                    \
    "func vwalk(v: View[Int]) {\n"                                           \
    "    for x in v {\n"                                                     \
    "        vgrow()\n"                                                      \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func vtail(v: View[Int]) -> View[Int] {\n"                              \
    "    return v.slice(1, v.len())\n"                                       \
    "}\n"

void test_loop_over_a_view_holds_the_list(void) {
    const char *msg =
        "cannot call `vgrow`, which changes list `vg`, while a `for` loop over it is running";
    /* The view the loop reads is of a global: the report of the loop is an
     * error of every build (#2840). */
    expect_b3_always(VIEWS "func f() {\n    for x in vg.view() {\n        vgrow()\n    }\n}\n", msg);
    expect_b3_always(VIEWS "func f() {\n    val v = vg.view()\n    val w = v.slice(0, 2)\n"
                    "    for x in w {\n        vgrow()\n    }\n}\n", msg);
    expect_b3_always(VIEWS "func f() {\n    for x in vg.view_mut().as_view() {\n        vgrow()\n"
                    "    }\n}\n", msg);
    expect_b3_always(VIEWS "func f() {\n    for x in vtail(vg.view()) {\n        vgrow()\n    }\n}\n",
              msg);
    /* A `var` that nothing assigns is bound once. */
    expect_b3_always(VIEWS "func f() {\n    var v = vg.view()\n    for x in v {\n        vgrow()\n"
                    "    }\n}\n", msg);
}

void test_callee_loops_over_the_view_it_is_given(void) {
    const char *msg = "cannot call `vwalk` here: it changes list `vg` while its own `for` loop "
                      "over it is running";
    /* The loop of the callee pins nothing, and the list is a global: an
     * error of every build (#2840). */
    expect_b3_always(VIEWS "func f() {\n    vwalk(vg.view())\n}\n", msg);
    expect_b3_always(VIEWS "func f() {\n    vwalk(vg)\n}\n", msg);
    expect_b3_always(VIEWS "func f() {\n    val v = vg.view()\n    vwalk(v.slice(0, 1))\n}\n", msg);
}

void test_view_near_misses(void) {
    /* Another list is changed; the view is of another list; a number is
     * written through a writable view. */
    expect_verified(VIEWS "func f() {\n    for x in vg.view() {\n        vgrow_other()\n"
                          "    }\n}\n");
    expect_verified(VIEWS "func f() {\n    vwalk(vother.view())\n}\n");
    expect_verified(VIEWS "func f() {\n    var ys = [1, 2, 3]\n    val m = ys.view_mut()\n"
                          "    for x in m {\n        m[0] = x\n    }\n}\n");
}

/* ── A change under a pointer to an element reached through a view (#2821) ─ */

#define LENT                                                                 \
    "func lgrow(var l: [Int]) -> Int {\n"                                    \
    "    l.push(4)\n"                                                        \
    "    return 1\n"                                                         \
    "}\n"                                                                    \
    "func lnone() -> Int {\n"                                                \
    "    return 1\n"                                                         \
    "}\n"                                                                    \
    "func ltake(p: *Int, n: Int) {\n"                                        \
    "}\n"                                                                    \
    "func lfirst(n: Int, p: *Int) {\n"                                       \
    "}\n"                                                                    \
    "func lgrows(p: *Int, var l: [Int]) {\n"                                 \
    "    l.push(4)\n"                                                        \
    "}\n"

void test_change_under_a_pointer_through_a_view_of_a_local(void) {
    /* A view carries no list to pin: an error of every build, whatever it
     * is a view of. The later argument, and the growth inside another
     * call. */
    const char *later = "cannot call `lgrow`, which adds to or removes from `ys`, while a view "
                        "of it is in use";
    expect_b3_always(LENT "func f() {\n    var ys = [1, 2, 3]\n    val v = ys.view()\n"
                          "    ltake(v[0], lgrow(ys))\n}\n", later);
    expect_b3_always(LENT "func f(var ys: [Int]) {\n    val v = ys.view()\n"
                          "    ltake(v[0], lnone() + lgrow(ys))\n}\n", later);
    /* The callee that is given the list. */
    expect_b3_always(LENT "func f() {\n    var ys = [1, 2, 3]\n    val v = ys.view()\n"
                          "    lgrows(v[0], ys)\n}\n",
                     "cannot call `lgrows`, which changes list `ys`, while a pointer to one of "
                     "its elements is in use");
    /* Near misses: nothing is changed, another list is, and the call that
     * held the pointer has returned when the list grows. */
    expect_verified(LENT "func f() {\n    var ys = [1, 2, 3]\n    val v = ys.view()\n"
                         "    ltake(v[0], lnone())\n}\n");
    expect_verified(LENT "func f() {\n    var ys = [1, 2, 3]\n    var zs = [1, 2, 3]\n"
                         "    val v = ys.view()\n    ltake(v[0], lgrow(zs))\n}\n");
    expect_verified(LENT "func f() {\n    var ys = [1, 2, 3]\n    val v = ys.view()\n"
                         "    ltake(v[0], 1)\n    lgrow(ys)\n}\n");
}

/* ── One place given for two names (#3001) ───────────────────────────────── */

#define TWICE                                                                \
    "object Tc {\n    var xs: [Int]\n    init() { self.xs = [1, 2] }\n"       \
    "    func more() { self.xs.push(3) }\n}\n"                               \
    "object Td {\n    var c: Tc\n    var d: Tc\n"                            \
    "    init() {\n        self.c = Tc()\n        self.d = Tc()\n    }\n}\n" \
    "func trun(var a: Tc, var b: Tc) -> Int {\n    val v = a.xs.view()\n"    \
    "    b.more()\n    return v[0]\n}\n"                                    \
    "func tmid(var a: Td, var b: Tc) -> Int { return trun(a.c, b) }\n"

void test_one_place_given_for_two_names(void) {
    const char *element = "cannot call `trun` here: it adds to or removes from `cs[..].xs` while "
                          "a view of it that it holds is in use";
    const char *field = "cannot call `trun` here: it adds to or removes from `w.c.xs` while a view "
                        "of it that it holds is in use";
    /* Written as one place: an error of every build. */
    expect_b3_always(TWICE "func f(var cs: [Tc]) -> Int { return trun(cs[0], cs[0]) }\n", element);
    expect_b3_always(TWICE "func f(var cs: [Tc], i: Int) -> Int { return trun(cs[i + 1], cs[i + 1]) }\n",
                     element);
    expect_b3_always(TWICE "func f(var w: Td) -> Int { return trun(w.c, w.c) }\n", field);
    expect_b3_always(TWICE "func f(var w: Td) -> Int { return tmid(w, w.c) }\n",
                     "cannot call `tmid` here: it adds to or removes from `w.c.xs` while a view of "
                     "it that it holds is in use");
    /* Two elements, which may be one: the checker alone. */
    expect_b3(TWICE "func f(var cs: [Tc]) -> Int { return trun(cs[0], cs[1]) }\n", element);
    expect_b3(TWICE "func f(var cs: [Tc], i: Int, j: Int) -> Int { return trun(cs[i], cs[j]) }\n",
              element);
    /* A `var` that a call between the two readings may assign. */
    expect_b3(TWICE "var tn: Int = 0\nfunc tnext(var n: Int) -> Int {\n    n += 1\n    return n\n}\n"
              "func f(var cs: [Tc]) -> Int {\n    var i = 0\n"
              "    return trun(cs[i], cs[tnext(i)])\n}\n", element);
    /* Two fields are two places. */
    expect_verified(TWICE "func f(var w: Td) -> Int { return trun(w.c, w.d) }\n");
}

/* ── A view is held until it is last read (#2228) ────────────────────────── */

/* The call that gives a method one place for two names is told of the view
 * its loop is over as well as of the loop (#2996). */
void test_loop_of_a_method_over_a_view_of_its_receiver(void) {
#define LOOPED(change, loop)                                                  \
    "object VStore {\n    var xs: [Int]\n    var ys: [Int]\n"                 \
    "    init() {\n        self.xs = [1, 2]\n        self.ys = [1, 2]\n    }\n" \
    "    func run() {\n" loop "    }\n}\n"                                    \
    "var vs = VStore()\n"                                                     \
    "func vmore() {\n    " change "\n}\n"                                     \
    "func f() {\n    vs.run()\n}\n"
#define OVER_VIEW                                                             \
    "        val v = self.xs.view()\n        for x in v {\n"                  \
    "            vmore()\n            println(\"{x}\")\n        }\n"
#define OVER_LIST                                                             \
    "        for x in self.xs {\n"                                            \
    "            vmore()\n            println(\"{x}\")\n        }\n"
    const char *msg = "cannot call `VStore.run` here: it changes list `vs.xs` while its own `for` "
                      "loop over it is running";
    expect_b3_always(LOOPED("vs.xs.push(4)", OVER_VIEW), msg);
    /* The pin of a loop over the list stops the program. */
    expect_b3(LOOPED("vs.xs.push(4)", OVER_LIST), msg);
    expect_verified(LOOPED("vs.ys.push(4)", OVER_VIEW));
#undef LOOPED
#undef OVER_VIEW
#undef OVER_LIST
}

void test_view_read_after_a_callee_changed_its_list(void) {
    const char *msg = "cannot call `vgrow`, which adds to or removes from `vg`, while a view "
                      "of it is in use";
    /* A view of a global: an error of every build (#2840). */
    expect_b3_always(VIEWS "func f() -> Int {\n    val v = vg.view()\n    vgrow()\n"
                           "    return v[0]\n}\n", msg);
    /* A `var` view that is assigned is read as each view it may be where
     * the loop is (#2427): the loop holds the list. */
    expect_b3_always(VIEWS "func f() {\n    var v = vother.view()\n    v = vg.view()\n"
                    "    for x in v {\n        vgrow()\n    }\n}\n",
              "cannot call `vgrow`, which changes list `vg`, while a `for` loop over it is "
              "running");
    /* Read before the call only; a view of another list. */
    expect_verified(VIEWS "func f() -> Int {\n    val v = vg.view()\n    val x = v[0]\n"
                          "    vgrow()\n    return x\n}\n");
    expect_verified(VIEWS "func f() -> Int {\n    val v = vg.view()\n    vgrow_other()\n"
                          "    return v[0]\n}\n");
    expect_verified(VIEWS "func f() -> Int {\n    var v = vg.view()\n    v = vother.view()\n"
                          "    vgrow()\n    return v[0]\n}\n");
}

/* ── A view behind a `shared` handle that has no name (#2646) ────────────── */

#define BEHIND \
    "object VBook {\n    var items: [Int]\n    var notes: [Int]\n" \
    "    init() {\n        self.items = [1, 2]\n        self.notes = [3]\n    }\n" \
    "    func hold(f: func() -> Void) -> Int {\n        val v = self.items.view()\n" \
    "        f()\n        return v[0]\n    }\n" \
    "    func more() {\n        self.items.push(3)\n    }\n" \
    "    func note() {\n        self.notes.push(4)\n    }\n}\n" \
    "object VLib {\n    var b: shared VBook\n" \
    "    init(b: shared VBook) {\n        self.b = b\n    }\n}\n" \
    "val vgb: shared VBook = shared VBook()\n" \
    "var vlib: VLib = VLib(vgb)\n" \
    "func vchg() {\n    vlib.b.more()\n}\n" \
    "func vnote() {\n    vlib.b.note()\n}\n" \
    "func vchg_named() {\n    vgb.more()\n}\n" \
    "func vtakes(b: shared VBook) {\n    b.more()\n}\n"

void test_view_behind_a_handle_read_out_of_a_field(void) {
    /* A view behind the handle a global names (`vgb.items`) is under the
     * global, and one behind a handle read out of a field
     * (`vlib.b.items`) is placed behind the handle: errors of every build
     * (#2840, #2963). */
    /* Both behind the handle in the field: one object of the type. */
    expect_b3_always(BEHIND "func f() -> Int {\n    return vlib.b.hold(vchg)\n}\n",
              "cannot call `vchg`, which may add to or remove from `vlib.b.items`, while a view "
              "of it is in use");
    /* The view behind the name, the change behind the field, and the
     * other way round. */
    expect_b3_always(BEHIND "func f() -> Int {\n    return vgb.hold(vchg)\n}\n",
              "cannot call `vchg`, which may add to or remove from `vgb.items` through another "
              "`shared` handle, while a view of it is in use");
    expect_b3_always(BEHIND "func f() -> Int {\n    return vlib.b.hold(vchg_named)\n}\n",
              "cannot call `vchg_named`, which may add to or remove from `vlib.b.items` through "
              "`vgb`, while a view of it is in use");
    /* A lambda that changes the list through a local that was bound to
     * the field. */
    expect_b3_always(BEHIND "func f() -> Int {\n    val h = vlib.b\n"
                     "    return vgb.hold(func() {\n        h.more()\n    })\n}\n",
              "cannot call `VBook.more`, which may add to or remove from `vgb.items` through "
              "`h`, while a view of it is in use");
}

void test_function_given_by_name_changes_behind_its_handle_parameter(void) {
    expect_b3_always(BEHIND "func vhold(g: func(shared VBook) -> Void) -> Int {\n"
                     "    return vgb.hold(func() {\n        g(vgb)\n    })\n}\n"
                     "func f() -> Int {\n    return vhold(vtakes)\n}\n",
              "cannot give `vtakes` here: `vhold` calls it so that it adds to or removes from "
              "`vgb.items` while `vhold` holds a view of it");
}

/* What the holder runs changes behind a handle without a name (#2909): some
 * object of the type, which the view may be of. */
void test_change_behind_a_handle_without_a_name_given_to_a_holder(void) {
#define GIVES                                                                 \
    BEHIND "object VDesk {\n    val b: shared VBook\n"                         \
           "    init(b: shared VBook) { self.b = b }\n}\n"                      \
           "func vholds(g: func() -> Void) { vgb.hold(g) }\n"                  \
           "func vtop(r: func(func() -> Void) -> Void, d: VDesk) {\n"          \
           "    r(func() { vtakes(d.b) })\n}\n"                               \
           "func vsame(r: func(func() -> Void) -> Void, o: shared VBook) {\n"  \
           "    r(func() { vtakes(o) })\n}\n"
    expect_b3_always(GIVES "func f() { vtop(vholds, VDesk(vgb)) }\n",
                     "cannot give `vholds` here: `vtop` gives it this closure, which may add to or remove "
                     "from `vgb.items` through another `shared` handle, while `vholds` holds a view of it");
    expect_b3_always(GIVES "func f() { vsame(vholds, vgb) }\n",
                     "cannot give `vholds` here: `vsame` gives it this closure, which adds to or "
                     "removes from `vgb.items`, while `vholds` holds a view of it");
#undef GIVES
}

void test_view_behind_a_handle_near_misses(void) {
    /* A handle the function made and never gave away; an object that is
     * not `shared`; another list of the object; two handles each bound to
     * an object made for it. */
    expect_verified(BEHIND "func f() -> Int {\n    val own: shared VBook = shared VBook()\n"
                           "    return own.hold(vchg)\n}\n");
    expect_verified(BEHIND "func f() -> Int {\n    var k = VBook()\n"
                           "    return k.hold(vchg)\n}\n");
    expect_verified(BEHIND "func f() -> Int {\n    return vlib.b.hold(vnote)\n}\n");
    expect_verified(BEHIND "func f() -> Int {\n    val x: shared VBook = shared VBook()\n"
                           "    val y: shared VBook = shared VBook()\n"
                           "    return x.hold(func() {\n        y.more()\n    })\n}\n");
}

void test_view_behind_a_handle_reached_by_a_loop_a_pattern_or_an_argument(void) {
    /* The function that changes reaches the object through the variable of
     * a loop over handles, and through the binding of a pattern. */
    expect_b3_always(BEHIND "val vbs: [shared VBook] = [vgb]\n"
                     "func vloop() {\n    for b in vbs {\n        b.more()\n    }\n}\n"
                     "func f() -> Int {\n    return vlib.b.hold(vloop)\n}\n",
              "cannot call `vloop`, which may add to or remove from `vlib.b.items`, while a view of it is in use");
    expect_b3_always(BEHIND "enum VSlot { Empty, Full(shared VBook) }\n"
                     "var vslot: VSlot = VSlot.Full(vgb)\n"
                     "func varm() {\n    match vslot {\n        VSlot.Full(e) -> { e.more() }\n"
                     "        VSlot.Empty -> {}\n    }\n}\n"
                     "func f() -> Int {\n    return vlib.b.hold(varm)\n}\n",
              "cannot call `varm`, which may add to or remove from `vlib.b.items`, while a view of it is in use");
    /* The view is written as an argument, of a list behind a handle read
     * out of a field. */
    expect_b3_always(BEHIND "func vshow(v: View[Int], g: func() -> Void) -> Int {\n    g()\n"
                     "    return v[0]\n}\n"
                     "func f() -> Int {\n    val x: shared VBook = shared VBook()\n"
                     "    val l = VLib(x)\n"
                     "    return vshow(l.b.items.view(), func() {\n        x.more()\n    })\n}\n",
              "cannot call `VBook.more`, which may add to or remove from `l.b.items` through `x`, "
              "while a view of it is in use");
    /* Another list of the object, changed by a method of another object
     * that keeps the handle: the element type alone decides nothing. */
    expect_verified(BEHIND "object VNoter {\n    var b: shared VBook\n"
                           "    init(b: shared VBook) {\n        self.b = b\n    }\n"
                           "    func run() {\n        self.b.notes.push(5)\n    }\n}\n"
                           "func f() -> Int {\n    var n = VNoter(vlib.b)\n"
                           "    return vlib.b.hold(func() {\n        n.run()\n    })\n}\n");
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_callback_the_callee_calls_and_keeps);
    RUN_TEST(test_callback_called_through_an_interface);
    RUN_TEST(test_zero_executions_do_not_call_a_callback);
    RUN_TEST(test_unused_callback_and_distinct_destructured_roots);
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
    RUN_TEST(test_lent_nocopy_element_and_a_lambda_that_clears_the_list);
    RUN_TEST(test_element_of_a_field_list);
    RUN_TEST(test_element_near_misses);
    RUN_TEST(test_pointer_into_a_nullable_set_to_null);
    RUN_TEST(test_nullable_near_misses);
    RUN_TEST(test_method_of_the_owner_changes_the_iterated_list);
    RUN_TEST(test_the_label_names_the_callee_and_its_line);
    RUN_TEST(test_helper_given_the_list_by_var);
    RUN_TEST(test_callee_reaches_the_list_through_a_pointer);
    RUN_TEST(test_callee_replaces_the_list);
    RUN_TEST(test_global_list_changed_by_functions_that_call_each_other);
    RUN_TEST(test_element_held_while_the_callee_grows_the_list);
    RUN_TEST(test_same_call_growing_the_list_is_left_to_e0330);
    RUN_TEST(test_call_near_misses);
    RUN_TEST(test_receiver_is_the_global_its_method_changes);
    RUN_TEST(test_clash_reaches_the_call_through_a_method_that_hands_the_receiver_on);
    RUN_TEST(test_clash_through_functions_that_call_each_other);
    RUN_TEST(test_receiver_given_again_as_a_var_argument);
    RUN_TEST(test_one_handle_given_for_two_parameters);
    RUN_TEST(test_clash_near_misses);
    RUN_TEST(test_val_bound_to_a_function_is_that_function);
    RUN_TEST(test_val_bound_to_a_lambda_runs_where_it_is_called);
    RUN_TEST(test_what_a_function_does_through_a_function_value);
    RUN_TEST(test_callee_runs_its_parameter_through_a_val);
    RUN_TEST(test_function_value_near_misses);
    RUN_TEST(test_outer_list_replaced_under_a_loop_over_an_inner_list);
    RUN_TEST(test_outer_list_shrunk_under_a_loop_over_an_inner_list);
    RUN_TEST(test_inner_list_changed_through_the_loop_variable_s_list);
    RUN_TEST(test_element_path_near_misses);
    RUN_TEST(test_local_copy_of_a_global_handle_names_its_object);
    RUN_TEST(test_local_copy_of_a_global_handle_given_to_a_function);
    RUN_TEST(test_global_val_that_copies_a_global_val);
    RUN_TEST(test_global_copy_near_misses);
    RUN_TEST(test_global_copy_up_to_the_assignment);
    RUN_TEST(test_global_copy_under_a_given_function);
    RUN_TEST(test_loop_over_a_view_holds_the_list);
    RUN_TEST(test_callee_loops_over_the_view_it_is_given);
    RUN_TEST(test_view_near_misses);
    RUN_TEST(test_change_under_a_pointer_through_a_view_of_a_local);
    RUN_TEST(test_loop_of_a_method_over_a_view_of_its_receiver);
    RUN_TEST(test_one_place_given_for_two_names);
    RUN_TEST(test_view_read_after_a_callee_changed_its_list);
    RUN_TEST(test_view_behind_a_handle_read_out_of_a_field);
    RUN_TEST(test_function_given_by_name_changes_behind_its_handle_parameter);
    RUN_TEST(test_change_behind_a_handle_without_a_name_given_to_a_holder);
    RUN_TEST(test_view_behind_a_handle_near_misses);
    RUN_TEST(test_view_behind_a_handle_reached_by_a_loop_a_pattern_or_an_argument);
    return UNITY_END();
}
