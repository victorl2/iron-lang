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
        "        p = inner\n"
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
        "        slot.p = inner\n"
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
        "        p = inner\n"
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
        "        last = cur\n"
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
        "        last = cur\n"
        "        break\n"
        "    }\n"
        "    if last != null {\n"
        "        return last.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "`last` is used after `cur`, which it borrows from, went out of scope");
}

void test_copy_of_a_pointer_carries_the_loan(void) {
    expect_b1(
        "func f() -> Int {\n"
        "    var kept: ?*P = null\n"
        "    {\n"
        "        val inner = P(5)\n"
        "        val p: *P = inner\n"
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
        "    var field: ?*Int = null\n"
        "    {\n"
        "        var inner = P(5)\n"
        "        val p: *P = inner\n"
        "        field = p.hp\n"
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
        "    val h = Holder(x)\n"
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
        "    return x\n"
        "}\n";
    analyze(src);
    TEST_ASSERT_NOT_NULL(first_error(IRON_ERR_PTR_ESCAPE_STACK_REF));
    TEST_ASSERT_NULL(first_error(IRON_ERR_BORROW_OUTLIVES));
}

void test_returning_a_pointer_from_a_parameter_is_fine(void) {
    expect_verified(
        "func f(p: *P, own: P) -> *P {\n"
        "    val same = p\n"
        "    val q: *Int = own.hp\n"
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
        "    val v = Holder(h)\n"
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
        "    val p: *P = h\n"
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
        "func f() -> *Int {\n"
        "    var h = heap P(7)\n"
        "    defer free h\n"
        "    val field: *Int = h.hp\n"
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
        "        p = h\n"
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
        "        slot.p = outer\n"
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
        "        cur = item\n"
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
        "        slot.p = inner\n"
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
        "    val v = Holder(h)\n"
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
        "        val p: *P = x\n"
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
        "        val p: *P = x\n"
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
        "    g.p = target\n"
        "}\n",
        "`g` still borrows from `target` when its `drop` block runs, and `target` is "
        "destroyed first");
}

void test_value_with_drop_declared_after_its_target(void) {
    expect_verified(GUARD
        "func f() {\n"
        "    val target = P(4)\n"
        "    var g = Guard()\n"
        "    g.p = target\n"
        "}\n");
}

void test_value_without_drop_may_dangle_unused(void) {
    expect_verified(
        "func f() {\n"
        "    var slot = Slot()\n"
        "    val target = P(4)\n"
        "    slot.p = target\n"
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

/* ── Calls: the callee's summary ─────────────────────────────────────────── */

#define CALLEES                                                              \
    "func same(x: *P) -> *P {\n"                                             \
    "    return x\n"                                                         \
    "}\n"                                                                    \
    "func hp_of(x: *P) -> Int {\n"                                           \
    "    return x.hp\n"                                                      \
    "}\n"                                                                    \
    "func put(var s: Slot, x: *P) {\n"                                      \
    "    s.p = x\n"                                                          \
    "}\n"                                                                    \
    "func held(s: *Slot) -> ?*P {\n"                                         \
    "    return s.p\n"                                                       \
    "}\n"

void test_result_of_a_call_borrows_what_the_callee_returns(void) {
    const char *src = TYPES CALLEES
        "//iron:borrow\n"
        "func f() -> Int {\n"
        "    var p: ?*P = null\n"
        "    {\n"
        "        val inner = P(5)\n"
        "        p = same(inner)\n"
        "    }\n"
        "    if p != null {\n"
        "        return p.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n";
    analyze(src);
    const Iron_Diagnostic *d = first_error(IRON_ERR_BORROW_OUTLIVES);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_STRING(
        "`p` is used after `inner`, which it borrows from, went out of scope", d->message);
    /* The note names the callee and the line that makes it so. */
    TEST_ASSERT_EQUAL_STRING(
        "`same` returns a value that borrows from `x`, main.iron:19", d->label);
}

void test_a_call_that_returns_no_borrow(void) {
    expect_verified(
        CALLEES
        "func f() -> Int {\n"
        "    var total = 0\n"
        "    {\n"
        "        val inner = P(5)\n"
        "        total = hp_of(inner)\n"
        "    }\n"
        "    return total\n"
        "}\n");
}

void test_callee_keeps_its_argument_in_another(void) {
    const char *src = TYPES CALLEES
        "//iron:borrow\n"
        "func f() -> Int {\n"
        "    var slot = Slot()\n"
        "    {\n"
        "        val inner = P(5)\n"
        "        put(slot, inner)\n"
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
    TEST_ASSERT_EQUAL_STRING(
        "`slot` is used after `inner`, which it borrows from, went out of scope", d->message);
    TEST_ASSERT_EQUAL_STRING("`put` keeps `x` in `s`, main.iron:25", d->label);
}

void test_what_a_value_holds_is_not_the_value(void) {
    /* `held` returns what the slot points to, not the slot: the slot may
     * go while the result is still good. */
    expect_verified(
        CALLEES
        "func f() -> Int {\n"
        "    val far = P(9)\n"
        "    var keep: ?*P = null\n"
        "    {\n"
        "        var near = Slot()\n"
        "        near.p = far\n"
        "        keep = held(near)\n"
        "    }\n"
        "    if keep != null {\n"
        "        return keep.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n");
}

void test_what_a_value_holds_ends_with_what_it_points_to(void) {
    expect_b1(
        CALLEES
        "func f() -> Int {\n"
        "    var slot = Slot()\n"
        "    var keep: ?*P = null\n"
        "    {\n"
        "        val inner = P(5)\n"
        "        slot.p = inner\n"
        "        keep = held(slot)\n"
        "    }\n"
        "    if keep != null {\n"
        "        return keep.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "`keep` is used after `inner`, which it borrows from, went out of scope");
}

void test_method_gives_out_its_receiver(void) {
    expect_b1(
        "object Counter {\n"
        "    var n: Int\n"
        "    init(n: Int) {\n"
        "        self.n = n\n"
        "    }\n"
        "    func handle() -> *Int {\n"
        "        return self.n\n"
        "    }\n"
        "}\n"
        "func f() {\n"
        "    var h: ?*Int = null\n"
        "    {\n"
        "        var c = Counter(1)\n"
        "        h = c.handle()\n"
        "    }\n"
        "    if h != null {\n"
        "        println(\"{h}\")\n"
        "    }\n"
        "}\n",
        "`h` is used after `c`, which it borrows from, went out of scope");
}

void test_init_keeps_its_argument_in_the_new_value(void) {
    expect_b1(
        "object Keeper {\n"
        "    val p: *P\n"
        "    val tag: Int\n"
        "    init(p: *P) {\n"
        "        self.p = p\n"
        "        self.tag = 1\n"
        "    }\n"
        "}\n"
        "func f() -> Keeper {\n"
        "    val local = P(5)\n"
        "    return Keeper(local)\n"
        "}\n",
        "the returned value borrows from `local`, which ends when the function returns");
}

/* ── B4: long-lived places (#963) ────────────────────────────────────────── */

#define LONG                                                                 \
    "var origin: P = P(0)\n"                                                 \
    "var saved: ?*P = null\n"                                                \
    "var all: [*P] = []\n"                                                   \
    "func keep(p: *P) {\n"                                                   \
    "    saved = p\n"                                                        \
    "}\n"                                                                    \
    "func keep_twice(p: *P) {\n"                                             \
    "    keep(p)\n"                                                          \
    "}\n"                                                                    \
    "func look(p: *P) -> Int {\n"                                            \
    "    return p.hp\n"                                                      \
    "}\n"                                                                    \
    "func run(p: *P, g: func(*P) -> Int) -> Int {\n"                         \
    "    return g(p)\n"                                                      \
    "}\n"                                                                    \
    "func put(var s: Slot, p: ?*P) {\n"                                     \
    "    s.p = p\n"                                                          \
    "}\n"

static Iron_BorrowFunc *expect_code(const char *body, int code, const char *message) {
    char src[4096];
    snprintf(src, sizeof(src), "%s%s%s", TYPES, LONG, body);
    Iron_BorrowResult *res = analyze(src);
    Iron_BorrowFunc *f = find(res, "f");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags.error_count, body);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_BORROW_STAMP_UNVERIFIED, f->stamp, body);
    TEST_ASSERT_EQUAL_INT(code, f->reason_code);
    TEST_ASSERT_EQUAL_STRING(message, f->reason_message);
    TEST_ASSERT_EQUAL_INT(1, f->violations);
    return f;
}

void test_pointer_to_a_local_stored_in_a_global(void) {
    Iron_BorrowFunc *f = expect_code(
        "func f() {\n"
        "    val x = P(1)\n"
        "    saved = x\n"
        "}\n",
        IRON_ERR_BORROW_LONG_LIVED,
        "cannot store a value that borrows from `x` in the global `saved`, which outlives it");
    TEST_ASSERT_EQUAL_INT(17 + 18 + 3, (int)f->reason_span.line);
}

void test_pointer_to_a_local_pushed_to_a_global_list(void) {
    expect_code(
        "func f() {\n"
        "    val x = P(1)\n"
        "    val p: *P = x\n"
        "    all.push(p)\n"
        "}\n",
        IRON_ERR_BORROW_LONG_LIVED,
        "cannot store a value that borrows from `x` in the global `all`, which outlives it");
}

void test_value_holding_a_pointer_stored_in_a_global_field(void) {
    expect_code(
        "var slot: Slot = Slot()\n"
        "func f() {\n"
        "    val x = P(1)\n"
        "    var mine = Slot()\n"
        "    mine.p = x\n"
        "    slot = mine\n"
        "}\n",
        IRON_ERR_BORROW_LONG_LIVED,
        "cannot store a value that borrows from `x` in the global `slot`, which outlives it");
}

void test_callee_keeps_its_argument_in_a_global(void) {
    const char *src = TYPES LONG
        "//iron:borrow\n"
        "func f() {\n"
        "    val x = P(1)\n"
        "    keep_twice(x)\n"
        "}\n";
    analyze(src);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    const Iron_Diagnostic *d = first_error(IRON_ERR_BORROW_LONG_LIVED);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQUAL_STRING(
        "cannot pass a value that borrows from `x` to `keep_twice`, which keeps it in a place "
        "that outlives the call", d->message);
    /* The line of keep_twice that passes it on. */
    TEST_ASSERT_EQUAL_STRING(
        "`keep_twice` keeps `p` in a place that outlives the call, main.iron:25", d->label);
}

void test_local_stored_in_what_a_parameter_points_to(void) {
    expect_code(
        "func f(var s: Slot) {\n"
        "    val x = P(1)\n"
        "    s.p = x\n"
        "}\n",
        IRON_ERR_BORROW_OUTLIVES,
        "a value that borrows from `x` is stored in what `s` points to, which outlives `x`");
}

void test_callee_stores_a_local_in_what_a_parameter_points_to(void) {
    expect_code(
        "func f(var s: Slot) {\n"
        "    val x = P(1)\n"
        "    put(s, x)\n"
        "}\n",
        IRON_ERR_BORROW_OUTLIVES,
        "a value that borrows from `x` is stored in what `s` points to, which outlives `x`");
}

void test_long_lived_near_misses(void) {
    char src[4096];
    snprintf(src, sizeof(src), "%s%s%s", TYPES, LONG,
        "func f(var s: Slot, given: *P) -> Int {\n"
        "    saved = origin\n"             /* a pointer to a global */
        "    all.push(origin)\n"
        "    keep(origin)\n"
        "    saved = given\n"               /* the caller answers for its own */
        "    s.p = given\n"
        "    put(s, origin)\n"
        "    val x = P(1)\n"
        "    var mine = Slot()\n"
        "    mine.p = x\n"                 /* a local holds a pointer to a local */
        "    put(mine, x)\n"
        "    val back = saved\n"            /* read back: free to use */
        "    var n = look(x)\n"            /* lent for the call */
        "    n += run(x, func(p: *P) -> Int { return p.hp })\n"
        "    if back != null {\n"
        "        n += back.hp\n"
        "    }\n"
        "    return n\n"
        "}\n");
    Iron_BorrowResult *res = analyze(src);
    Iron_BorrowFunc *f = find(res, "f");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, f->stamp);
}

/* ── Closures, cells, narrowed variables (#961, round five) ──────────────── */

#define CLOSURE_TYPES                                                        \
    "object FB {\n"                                                          \
    "    val g: func() -> Void\n"                                                    \
    "}\n"

void test_var_parameter_left_pointing_to_a_local(void) {
    expect_code(
        "func f(var out: ?*P) {\n"
        "    var x = P(1)\n"
        "    out = x\n"
        "}\n",
        IRON_ERR_BORROW_OUTLIVES,
        "the `var` parameter `out` still borrows from `x` when the function returns, and its "
        "final value is the caller's");
    expect_code(
        "func f(var out: ?*P, c: Bool) {\n"
        "    if c {\n"
        "        var x = P(1)\n"
        "        out = x\n"
        "    }\n"
        "}\n",
        IRON_ERR_BORROW_OUTLIVES,
        "the `var` parameter `out` may still borrow from `x` when the function returns, and its "
        "final value is the caller's");
    expect_verified(
        "func f(var out: ?*P, from: *P) -> Int {\n"
        "    var x = P(1)\n"
        "    out = x\n"
        "    val n = x.hp\n"
        "    out = from\n"
        "    return n\n"
        "}\n");
}

void test_cell_that_no_closure_keeps_ends_with_the_function(void) {
    expect_code(
        "func f(var s: Slot) {\n"
        "    var x = P(5)\n"
        "    val g = func() {\n"
        "        x.hp += 1\n"
        "    }\n"
        "    g()\n"
        "    s.p = x\n"
        "}\n",
        IRON_ERR_BORROW_OUTLIVES,
        "a value that borrows from `x` is stored in what `s` points to, which outlives `x`: no "
        "closure that captured `x` outlives the function");
    /* Stored from inside the closure, which is only ever called. */
    expect_code(
        "func invoke(g: func() -> Void) { g() }\n"
        "func f(var s: Slot) {\n"
        "    var x = P(5)\n"
        "    invoke(func() {\n"
        "        x.hp += 1\n"
        "        s.p = x\n"
        "    })\n"
        "}\n",
        IRON_ERR_BORROW_OUTLIVES,
        "a value that borrows from `x` is stored in what `s` points to, which outlives `x`: no "
        "closure that captured `x` outlives the function");
    /* The closure is returned: the cell lives on with it. */
    expect_verified(
        CLOSURE_TYPES
        "func f(var s: Slot) -> FB {\n"
        "    var x = P(5)\n"
        "    s.p = x\n"
        "    val g = func() {\n"
        "        x.hp += 1\n"
        "    }\n"
        "    return FB(g)\n"
        "}\n");
    /* A closure that calls it is returned. */
    expect_verified(
        CLOSURE_TYPES
        "func f(var s: Slot) -> FB {\n"
        "    var x = P(5)\n"
        "    s.p = x\n"
        "    val g = func() {\n"
        "        x.hp += 1\n"
        "    }\n"
        "    val outer = func() {\n"
        "        g()\n"
        "    }\n"
        "    return FB(outer)\n"
        "}\n");
}

void test_cell_that_no_closure_keeps_ends_with_its_block(void) {
    /* Every closure that holds the cell is a local of the block, or a
     * lambda that ends with its call: the cell ends with the block. */
    expect_b1(
        "func f() -> Int {\n"
        "    var q: ?*P = null\n"
        "    {\n"
        "        var x = P(5)\n"
        "        val g = func() {\n"
        "            x.hp += 1\n"
        "        }\n"
        "        g()\n"
        "        q = x\n"
        "    }\n"
        "    val r = q\n"
        "    return 0\n"
        "}\n",
        "`q` is used after `x`, which it borrows from, went out of scope");
    /* Used inside the block only. */
    expect_verified(
        "func f() -> Int {\n"
        "    var q: ?*P = null\n"
        "    var n = 0\n"
        "    {\n"
        "        var x = P(5)\n"
        "        val g = func() {\n"
        "            x.hp += 1\n"
        "        }\n"
        "        g()\n"
        "        q = x\n"
        "        val r = q\n"
        "        n = x.hp\n"
        "    }\n"
        "    return n\n"
        "}\n");
    /* The closure is kept outside the block: the cell lives on with it. */
    expect_verified(
        CLOSURE_TYPES
        "func f() -> Int {\n"
        "    var q: ?*P = null\n"
        "    var keep = FB(func() {})\n"
        "    {\n"
        "        var x = P(5)\n"
        "        val g = func() {\n"
        "            x.hp += 1\n"
        "        }\n"
        "        keep = FB(g)\n"
        "        q = x\n"
        "    }\n"
        "    val r = q\n"
        "    keep.g()\n"
        "    return 0\n"
        "}\n");
}

void test_address_of_a_copy_a_closure_captured(void) {
    expect_code(
        "func invoke(g: func() -> Void) { g() }\n"
        "func f(var s: Slot) {\n"
        "    val x = P(5)\n"
        "    invoke(func() { s.p = x })\n"
        "}\n",
        IRON_ERR_BORROW_OUTLIVES,
        "a pointer to `x` taken in a closure that captured it by value points to the closure's "
        "own copy, which ends when the closure returns, and is stored in what `s` points to, "
        "which outlives it");
    /* A `val` a closure copied is still a local of its block. */
    expect_b1(
        "func f(var s: Slot) -> Int {\n"
        "    var r: ?*P = null\n"
        "    if s.uses > 0 {\n"
        "        val x = P(5)\n"
        "        val g = func() -> Int {\n"
        "            return x.hp\n"
        "        }\n"
        "        r = x\n"
        "        s.uses = g()\n"
        "    }\n"
        "    val q = r\n"
        "    return s.uses\n"
        "}\n",
        "`r` may be used after `x`, which it borrows from, went out of scope");
    expect_verified(
        "func f() -> Int {\n"
        "    val x = P(5)\n"
        "    var total = 0\n"
        "    val g = func() {\n"
        "        val p: *P = x\n"
        "        total += p.hp\n"
        "    }\n"
        "    g()\n"
        "    return total\n"
        "}\n");
}

#define GUARD_TYPES                                                          \
    "object Guard {\n"                                                       \
    "    var c: ?*P\n"                                                       \
    "    init() {\n"                                                         \
    "        self.c = null\n"                                                \
    "    }\n"                                                                \
    "    drop {\n"                                                           \
    "        val q = self.c\n"                                               \
    "    }\n"                                                                \
    "}\n"

void test_list_of_values_with_drop_declared_before_their_target(void) {
    expect_b1(
        GUARD_TYPES
        "func f() {\n"
        "    var gs: [Guard] = []\n"
        "    gs.push(Guard())\n"
        "    var c = P(4)\n"
        "    gs[0].c = c\n"
        "}\n",
        "`gs` still borrows from `c` when its `drop` block runs, and `c` is destroyed first");
    expect_verified(
        GUARD_TYPES
        "func f() {\n"
        "    var c = P(4)\n"
        "    var gs: [Guard] = []\n"
        "    gs.push(Guard())\n"
        "    gs[0].c = c\n"
        "}\n");
}

#define NARROW_TYPES                                                         \
    "object HB {\n"                                                          \
    "    var p: ?*P\n"                                                       \
    "    init() {\n"                                                         \
    "        self.p = null\n"                                                \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func hold(var h: HB, p: *P) {\n"                                       \
    "    h.p = p\n"                                                          \
    "}\n"                                                                    \
    "func view(var h: HB, p: *P) -> Int {\n"                                \
    "    return p.hp\n"                                                      \
    "}\n"

void test_callback_reads_lent_nocopy_storage(void) {
    expect_b1(
        "nocopy object Token { val n: Int }\n"
        "object Arena { val size: Int\n    readonly func reset() {}\n}\n"
        "func sample(t: Token, cb: func() -> Void) -> Int { cb()\n    return t.n\n}\n"
        "func f(a: Arena) -> Int {\n"
        "    val t = heap(in: a) Token(6)\n    return sample(t, func() { a.reset() })\n}\n",
        "`sample` uses `t` after it ran the closure it is given, which resets the arena `a`, which holds its storage");
}

void test_callback_reads_an_already_evaluated_scalar(void) {
    expect_verified(
        "object Arena { val size: Int\n    readonly func reset() {}\n}\n"
        "func call(cb: func() -> Void, value: Int) -> Int { cb()\n    return value\n}\n"
        "func f(a: Arena) -> Int {\n"
        "    val p = heap(in: a) P(6)\n    return call(func() { a.reset() }, p.hp)\n}\n");
}

void test_negated_literal_skips_arena_callback(void) {
    expect_verified(
        "object Arena { val size: Int\n    readonly func reset() {}\n}\n"
        "func read(p: *P, cb: func() -> Bool) -> Int {\n"
        "    val done = (not false) or cb()\n    return p.hp\n}\n"
        "func f(a: Arena) -> Int {\n"
        "    val p = heap(in: a) P(6)\n"
        "    return read(p, func() -> Bool { a.reset()\n        return true })\n}\n");
}

void test_narrowed_variable_kept_by_a_callee(void) {
    expect_b1(
        NARROW_TYPES
        "func f() -> Int {\n"
        "    var h = HB()\n    var o: P? = P(3)\n    var n = 0\n"
        "    if o != null {\n        hold(h, o)\n        val q = h.p\n"
        "        if q != null { n = q.hp }\n    }\n    o = null\n    return n\n}\n",
        "this pointer into a narrowed variable expired when the storing call returned");
    expect_code(
        NARROW_TYPES
        "func f() -> Int {\n"
        "    var hub = HB()\n"
        "    var o: P? = P(3)\n"
        "    if o != null {\n"
        "        hold(hub, o)\n"
        "    }\n"
        "    o = null\n"
        "    val q = hub.p\n"
        "    return 0\n"
        "}\n",
        IRON_ERR_BORROW_STRUCTURAL,
        "`hub` is used after `o`, which it points into, was set to a value that may be null");
    expect_verified(
        NARROW_TYPES
        "func f() -> Int {\n"
        "    var hub = HB()\n"
        "    var o: P? = P(3)\n"
        "    var n = 0\n"
        "    if o != null {\n"
        "        n = view(hub, o)\n"
        "        hold(hub, o)\n"
        "        val q = hub.p\n"
        "    }\n"
        "    o = null\n"
        "    return n\n"
        "}\n");
}

#define SHAPE_TYPES                                                          \
    "interface Shape {\n"                                                    \
    "    func area() -> Int\n"                                               \
    "    func act(g: func() -> Void)\n"                                              \
    "}\n"                                                                    \
    "object Sq impl Shape {\n"                                               \
    "    var s: Int\n"                                                       \
    "    init(s: Int) {\n"                                                   \
    "        self.s = s\n"                                                   \
    "    }\n"                                                                \
    "    func area() -> Int {\n"                                             \
    "        return self.s\n"                                                \
    "    }\n"                                                                \
    "    func act(g: func() -> Void) {\n"                                            \
    "        g()\n"                                                          \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "object Ci impl Shape {\n"                                               \
    "    var r: Int\n"                                                       \
    "    init() {\n"                                                         \
    "        self.r = 1\n"                                                   \
    "    }\n"                                                                \
    "    func area() -> Int {\n"                                             \
    "        return 3\n"                                                     \
    "    }\n"                                                                \
    "    func act(g: func() -> Void) {\n"                                            \
    "        self.r += 1\n"                                                  \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "object HQ {\n"                                                          \
    "    var p: ?*Sq\n"                                                      \
    "    init() {\n"                                                         \
    "        self.p = null\n"                                                \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func keep_sq(var h: HQ, p: *Sq) {\n"                                   \
    "    h.p = p\n"                                                          \
    "}\n"

void test_interface_variable_replaced_under_a_pointer_or_a_method(void) {
    expect_code(
        SHAPE_TYPES
        "func f() -> Int {\n"
        "    var hub = HQ()\n"
        "    var sh: Shape = Sq(4)\n"
        "    if sh is Sq {\n"
        "        keep_sq(hub, sh)\n"
        "    }\n"
        "    sh = Ci()\n"
        "    val q = hub.p\n"
        "    return 0\n"
        "}\n",
        IRON_ERR_BORROW_STRUCTURAL,
        "`hub` is used after `sh`, which it points into, was assigned another value");
    /* Some implementor runs the closure, which assigns the receiver. */
    expect_code(
        SHAPE_TYPES
        "func pick() -> Shape {\n"
        "    return Sq(1)\n"
        "}\n"
        "func f() {\n"
        "    var x: Shape = pick()\n"
        "    x.act(func() {\n"
        "        x = Ci()\n"
        "    })\n"
        "}\n",
        IRON_ERR_BORROW_STRUCTURAL,
        "`x` is assigned by a closure that `act` runs, while that method is still running on "
        "the value `x` held");
    /* Another variable is assigned. */
    expect_verified(
        SHAPE_TYPES
        "func pick() -> Shape {\n"
        "    return Sq(1)\n"
        "}\n"
        "func f() {\n"
        "    var x: Shape = pick()\n"
        "    var y: Shape = pick()\n"
        "    x.act(func() {\n"
        "        y = Ci()\n"
        "    })\n"
        "}\n");
}

void test_lambda_stores_its_parameter_in_a_global(void) {
    expect_code(
        "var kept: ?*P = null\n"
        "func f() -> Int {\n"
        "    val keep = func(p: *P) {\n"
        "        kept = p\n"
        "    }\n"
        "    var x = P(1)\n"
        "    keep(x)\n"
        "    return x.hp\n"
        "}\n",
        IRON_ERR_BORROW_LONG_LIVED,
        "cannot store a value that borrows from `x` in the global `kept`, which outlives it");
    expect_verified(
        "var kept: ?*P = null\n"
        "var home = P(9)\n"
        "func f() -> Int {\n"
        "    val keep = func(p: *P) {\n"
        "        kept = p\n"
        "    }\n"
        "    val look = func(p: *P) -> Int {\n"
        "        return p.hp\n"
        "    }\n"
        "    var x = P(1)\n"
        "    keep(home)\n"
        "    return look(x)\n"
        "}\n");
}

/* ── List elements, `rc` objects, values in use by a call ────────────────── */

#define ELEM_TYPES                                                           \
    "object Hub {\n"                                                         \
    "    var q: ?*P\n"                                                       \
    "    init() {\n"                                                         \
    "        self.q = null\n"                                                \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func keep(var h: Hub, q: *P) {\n"                                      \
    "    h.q = q\n"                                                          \
    "}\n"                                                                    \
    "func read(q: *P) -> Int {\n"                                            \
    "    return q.hp\n"                                                      \
    "}\n"                                                                    \
    "func pass(q: *P) -> *P {\n"                                             \
    "    return q\n"                                                         \
    "}\n"

void test_element_pointer_kept_by_the_callee(void) {
    expect_b1(
        ELEM_TYPES
        "func f() -> Int {\n"
        "    var ps: [P] = [P(7), P(8)]\n"
        "    var hub = Hub()\n"
        "    keep(hub, ps[0])\n"
        "    val q = hub.q\n"
        "    if q != null {\n"
        "        return q.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "`hub` is used after the call that lent it a pointer to an element of `ps` returned");
}

void test_element_passed_automatically_and_kept(void) {
    expect_b1(
        ELEM_TYPES
        "func f() -> Int {\n"
        "    var ps: [P] = [P(7), P(8)]\n"
        "    var hub = Hub()\n"
        "    keep(hub, ps[1])\n"
        "    val q = hub.q\n"
        "    if q != null {\n"
        "        return q.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "`hub` is used after the call that lent it a pointer to an element of `ps` returned");
}

void test_element_pointer_returned_by_the_call_it_was_lent_to(void) {
    expect_b1(
        ELEM_TYPES
        "func f() -> Int {\n"
        "    var ps: [P] = [P(7), P(8)]\n"
        "    val q = pass(ps[0])\n"
        "    return q.hp\n"
        "}\n",
        "`q` is used after the call that lent it a pointer to an element of `ps` returned");
}

void test_element_pointer_passed_on_to_another_call(void) {
    expect_b1(
        ELEM_TYPES
        "func f() -> Int {\n"
        "    var ps: [P] = [P(7), P(8)]\n"
        "    return read(pass(ps[0]))\n"
        "}\n",
        "the pointer this call returns points to an element of `ps`, which was lent to that "
        "call only");
}

void test_element_lent_for_the_call_only(void) {
    expect_verified(
        ELEM_TYPES
        "func f() -> Int {\n"
        "    var ps: [P] = [P(7), P(8)]\n"
        "    var hub = Hub()\n"
        "    val own = P(1)\n"
        "    keep(hub, ps[0])\n"
        "    hub.q = own\n"
        "    val q = hub.q\n"
        "    var n = read(ps[1]) + read(ps[0])\n"
        "    if q != null {\n"
        "        n += q.hp\n"
        "    }\n"
        "    return n\n"
        "}\n");
}

#define RC_TYPES                                                             \
    "object Wrap {\n"                                                        \
    "    var inner: P\n"                                                     \
    "    init(inner: P) {\n"                                                 \
    "        self.inner = inner\n"                                           \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "object Rh {\n"                                                          \
    "    var r: shared Wrap\n"                                                      \
    "    init(r: shared Wrap) {\n"                                                  \
    "        self.r = r\n"                                                   \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "object Two {\n"                                                         \
    "    var a: shared Wrap\n"                                                      \
    "    var b: shared Wrap\n"                                                      \
    "    init(a: shared Wrap, b: shared Wrap) {\n"                                  \
    "        self.a = a\n"                                                   \
    "        self.b = b\n"                                                   \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "var registry: [shared Wrap] = []\n"                                            \
    "object Leaky {\n"                                                       \
    "    var r: shared Wrap\n"                                                      \
    "    init(r: shared Wrap) {\n"                                                  \
    "        self.r = r\n"                                                   \
    "        registry.push(r)\n"                                             \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func swap(var h: Rh) {\n"                                              \
    "    h.r = shared Wrap(P(9))\n"                                                    \
    "}\n"                                                                    \
    "func look(var h: Rh) -> Int {\n"                                       \
    "    return h.r.inner.hp\n"                                                    \
    "}\n"                                                                    \
    "func stash(var h: Rh) -> shared Wrap {\n"                                     \
    "    return h.r\n"                                                       \
    "}\n"

void test_pointer_into_rc_object_after_its_only_handle_is_replaced(void) {
    expect_b1(
        RC_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    val v = Holder(h.r.inner)\n"
        "    h.r = shared Wrap(P(9))\n"
        "    return v.p.hp\n"
        "}\n",
        "`v` is used after the `shared` object it points into was released: `h.r` held the only "
        "handle to it");
}

void test_pointer_into_rc_object_after_a_callee_replaces_the_handle(void) {
    expect_b1(
        RC_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    val v = Holder(h.r.inner)\n"
        "    swap(h)\n"
        "    return v.p.hp\n"
        "}\n",
        "`v` is used after the `shared` object it points into was released: `h.r` held the only "
        "handle to it");
}

void test_local_that_is_the_only_handle_to_an_rc_object(void) {
    expect_b1(
        RC_TYPES
        "func f() -> Int {\n"
        "    var a = shared Wrap(P(3))\n"
        "    val v = Holder(a.inner)\n"
        "    a = shared Wrap(P(9))\n"
        "    return v.p.hp\n"
        "}\n",
        "`v` is used after the `shared` object it points into was released: `a` held the only "
        "handle to it");
    expect_b1(
        RC_TYPES
        "func f() -> Holder {\n"
        "    val a = shared Wrap(P(3))\n"
        "    return Holder(a.inner)\n"
        "}\n",
        "the returned value borrows from `a`, which ends when the function returns");
    /* A copy of the handle keeps the object alive. */
    expect_verified(
        RC_TYPES
        "func f() -> Int {\n"
        "    var a = shared Wrap(P(3))\n"
        "    val other = a\n"
        "    val v = Holder(a.inner)\n"
        "    a = shared Wrap(P(9))\n"
        "    return v.p.hp + other.inner.hp\n"
        "}\n");
    /* So may a handle given to a function, or kept in a global. */
    expect_verified(
        RC_TYPES
        "func f() -> Int {\n"
        "    var a = shared Wrap(P(3))\n"
        "    registry.push(a)\n"
        "    val v = Holder(a.inner)\n"
        "    a = shared Wrap(P(9))\n"
        "    return v.p.hp\n"
        "}\n");
    /* The pointer is taken again after the assignment. */
    expect_verified(
        RC_TYPES
        "func f() -> Int {\n"
        "    var a = shared Wrap(P(3))\n"
        "    var v = Holder(a.inner)\n"
        "    a = shared Wrap(P(9))\n"
        "    v = Holder(a.inner)\n"
        "    return v.p.hp\n"
        "}\n");
}

void test_last_rc_local_ends_the_borrow(void) {
    expect_b1(
        RC_TYPES
        "func read(h: shared Wrap, k: shared Wrap) -> Int { return h.inner.hp + k.inner.hp }\n"
        "func f() -> Int {\n"
        "    var a = shared Wrap(P(3))\n"
        "    var b = a\n"
        "    val v = Holder(b.inner)\n"
        "    val n = read(a, b)\n"
        "    a = shared Wrap(P(9))\n"
        "    b = a\n"
        "    return v.p.hp + n\n"
        "}\n",
        "`v` is used after the `shared` object it points into was released: `b` held the only "
        "handle to it");
    expect_b1(
        RC_TYPES
        "func f() -> Int {\n"
        "    var a = shared Wrap(P(3))\n"
        "    val v = Holder(a.inner)\n"
        "    {\n"
        "        val last = a\n"
        "        a = shared Wrap(P(9))\n"
        "    }\n"
        "    return v.p.hp\n"
        "}\n",
        "`v` is used after `last`, which it borrows from, went out of scope");
    expect_b1(
        RC_TYPES
        "func f() -> Int {\n"
        "    var a = shared Wrap(P(3))\n"
        "    var last: shared Wrap? = a\n"
        "    val v = Holder(a.inner)\n"
        "    a = shared Wrap(P(9))\n"
        "    if last != null {\n"
        "        last = null\n"
        "        return v.p.hp\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "`v` is used after the `shared` object it points into was released: `last` held the only "
        "handle to it");
}

void test_external_handle_prevents_a_last_local_release(void) {
    expect_verified(
        RC_TYPES
        "func keep(h: shared Wrap) { registry.push(h) }\n"
        "func f() -> Int {\n"
        "    var a = shared Wrap(P(3))\n"
        "    var b = a\n"
        "    val v = Holder(a.inner)\n"
        "    keep(b)\n"
        "    a = shared Wrap(P(4))\n"
        "    b = a\n"
        "    return v.p.hp\n"
        "}\n");
    expect_verified(
        RC_TYPES
        "func f(incoming: shared Wrap) -> Holder {\n"
        "    var a = incoming\n"
        "    val b = a\n"
        "    val v = Holder(b.inner)\n"
        "    a = shared Wrap(P(9))\n"
        "    return v\n"
        "}\n");
    expect_verified(
        RC_TYPES
        "func f() -> Int {\n"
        "    var a = shared Wrap(P(3))\n"
        "    val b = a\n"
        "    val keep = func() -> Int { return b.inner.hp }\n"
        "    val v = Holder(a.inner)\n"
        "    a = shared Wrap(P(4))\n"
        "    return v.p.hp + keep()\n"
        "}\n");
}

void test_drop_value_in_a_field_destroyed_after_what_it_points_to(void) {
    expect_b1(
        "object Q {\n    val hp: Int\n}\n"
        "object W {\n    val p: *Q\n    drop {\n        println(\"{self.p.hp}\")\n    }\n}\n"
        "object Outer {\n    val w: W\n}\n"
        "func f() {\n"
        "    val first = Q(1)\n"
        "    var o = Outer(W(first))\n"
        "    val later = Q(2)\n"
        "    o = Outer(W(later))\n"
        "}\n",
        "`o` still borrows from `later` when its `drop` block runs, and `later` is destroyed "
        "first");
    expect_verified(
        "object Q {\n    val hp: Int\n}\n"
        "object W {\n    val p: *Q\n    drop {\n        println(\"{self.p.hp}\")\n    }\n}\n"
        "object Outer {\n    val w: W\n}\n"
        "func f() {\n"
        "    val first = Q(1)\n"
        "    val later = Q(2)\n"
        "    var o = Outer(W(first))\n"
        "    o = Outer(W(later))\n"
        "}\n");
}

void test_rc_object_that_may_have_another_handle_is_not_followed(void) {
    /* A second handle in a local. */
    expect_verified(
        RC_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    val other = h.r\n"
        "    val v = Holder(h.r.inner)\n"
        "    h.r = shared Wrap(P(9))\n"
        "    return v.p.hp + other.inner.hp\n"
        "}\n");
    /* The callee does not replace the handle. */
    expect_verified(
        RC_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    val v = Holder(h.r.inner)\n"
        "    val n = look(h)\n"
        "    return v.p.hp + n\n"
        "}\n");
    /* The callee may hand a second handle back. */
    expect_verified(
        RC_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    val v = Holder(h.r.inner)\n"
        "    val other = stash(h)\n"
        "    h.r = shared Wrap(P(9))\n"
        "    return v.p.hp + other.inner.hp\n"
        "}\n");
    /* The `init` keeps a second handle in a global. */
    expect_verified(
        RC_TYPES
        "func f() -> Int {\n"
        "    var h = Leaky(shared Wrap(P(3)))\n"
        "    val v = Holder(h.r.inner)\n"
        "    h.r = shared Wrap(P(9))\n"
        "    return v.p.hp\n"
        "}\n");
    /* Two fields may hold the same handle. */
    expect_verified(
        RC_TYPES
        "func f() -> Int {\n"
        "    val first = shared Wrap(P(3))\n"
        "    var h = Two(first, first)\n"
        "    val v = Holder(h.a.inner)\n"
        "    h.a = shared Wrap(P(9))\n"
        "    return v.p.hp\n"
        "}\n");
    /* Read before the handle is replaced. */
    expect_verified(
        RC_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    val v = Holder(h.r.inner)\n"
        "    val n = v.p.hp\n"
        "    h.r = shared Wrap(P(9))\n"
        "    return n + h.r.inner.hp\n"
        "}\n");
}

/* ── A callee that keeps the handle while it replaces the field ──────────── */

#define KEEP_TYPES                                                           \
    RC_TYPES                                                                 \
    "func keep_first(var q: P, var h: Rh) -> Int {\n"                      \
    "    val keep = h.r\n"                                                   \
    "    h.r = shared Wrap(P(9))\n"                                              \
    "    q.hp += 1\n"                                                        \
    "    return q.hp + keep.inner.hp\n"                                      \
    "}\n"                                                                    \
    "func keep_late(var q: P, var h: Rh) -> Int {\n"                       \
    "    h.r = shared Wrap(P(9))\n"                                              \
    "    val keep = h.r\n"                                                   \
    "    q.hp += 1\n"                                                        \
    "    return q.hp + keep.inner.hp\n"                                      \
    "}\n"                                                                    \
    "func keep_inner(var h: Rh) -> Int {\n"                                 \
    "    val keep = h.r\n"                                                   \
    "    return keep.inner.hp\n"                                             \
    "}\n"                                                                    \
    "func keep_nested(var q: P, var h: Rh) -> Int {\n"                     \
    "    val n = keep_inner(h)\n"                                            \
    "    h.r = shared Wrap(P(9))\n"                                              \
    "    q.hp += 1\n"                                                        \
    "    return q.hp + n\n"                                                  \
    "}\n"                                                                    \
    "func keep_in_block(var q: P, var h: Rh) -> Int {\n"                   \
    "    if q.hp > 0 {\n"                                                    \
    "        val keep = h.r\n"                                               \
    "    }\n"                                                                \
    "    h.r = shared Wrap(P(9))\n"                                              \
    "    q.hp += 1\n"                                                        \
    "    return q.hp\n"                                                      \
    "}\n"

#define IN_USE_MSG                                                           \
    "this argument points into the `shared` object that only `h.r` holds, and the call may "  \
    "assign `h.r` while it uses the argument: the object is freed under it"

void test_callee_that_keeps_the_rc_handle_in_a_val_is_accepted(void) {
    expect_verified(
        KEEP_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    return keep_first(h.r.inner, h)\n"
        "}\n");
}

void test_callee_that_takes_the_rc_handle_after_replacing_it_is_reported(void) {
    /* The `val` is declared after the assignment: it holds the new object. */
    expect_b1(
        KEEP_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    return keep_late(h.r.inner, h)\n"
        "}\n",
        IN_USE_MSG);
}

void test_rc_handle_kept_by_a_nested_call_or_an_inner_block_is_reported(void) {
    /* The function the callee calls kept it, and has returned. */
    expect_b1(
        KEEP_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    return keep_nested(h.r.inner, h)\n"
        "}\n",
        IN_USE_MSG);
    /* A `val` of an inner block has ended by the assignment. */
    expect_b1(
        KEEP_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    return keep_in_block(h.r.inner, h)\n"
        "}\n",
        IN_USE_MSG);
}

void test_pointer_into_rc_object_is_stale_after_a_callee_that_kept_the_handle(void) {
    expect_b1(
        KEEP_TYPES
        "func f() -> Int {\n"
        "    var h = Rh(shared Wrap(P(3)))\n"
        "    val v = Holder(h.r.inner)\n"
        "    val n = keep_first(h.r.inner, h)\n"
        "    return v.p.hp + n\n"
        "}\n",
        "`v` is used after the `shared` object it points into was released: `h.r` held the only "
        "handle to it");
}

void test_interface_value_replaced_by_the_lambda_its_method_runs(void) {
    const char *src = TYPES
        "interface Act {\n"
        "    func act(f: func() -> Void)\n"
        "}\n"
        "object Small impl Act {\n"
        "    var n: Int\n"
        "    init(n: Int) {\n"
        "        self.n = n\n"
        "    }\n"
        "    func act(f: func() -> Void) {\n"
        "        f()\n"
        "        self.n += 1\n"
        "    }\n"
        "}\n"
        "//iron:borrow\n"
        "func f() {\n"
        "    var x: Act = Small(7)\n"
        "    var y: Act = Small(8)\n"
        "    x.act(func() {\n"
        "        y = Small(2)\n"
        "    })\n"
        "    x.act(func() {\n"
        "        x = Small(1)\n"
        "    })\n"
        "}\n";
    analyze(src);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    const Iron_Diagnostic *d = first_error(IRON_ERR_BORROW_STRUCTURAL);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQUAL_STRING(
        "`x` is assigned by a closure that `act` runs, while that method is still running on "
        "the value `x` held",
        d->message);
    /* Reported at the call that runs the closure. */
    TEST_ASSERT_EQUAL_INT(17 + 21, (int)d->span.line);
}

/* ── An analysis that does not finish proves nothing ─────────────────────── */

/* `steps` pointers, each assigned from the one before it in an order that
 * moves a loan one binding per pass of the loop. */
static char *chain_source(int steps) {
    size_t cap = 1024 + (size_t)steps * 96;
    char *src = (char *)malloc(cap);
    size_t n = (size_t)snprintf(src, cap, TYPES "func f() -> Int {\n    var safe = P(1)\n    var k = 0\n"
                                          "    var p0: *P = safe\n");
    for (int i = 1; i <= steps; i++)
        n += (size_t)snprintf(src + n, cap - n, "    var p%d: *P = safe\n", i);
    n += (size_t)snprintf(src + n, cap - n, "    {\n        var t = P(5)\n        p0 = t\n");
    n += (size_t)snprintf(src + n, cap - n, "        while k < 3 {\n");
    for (int i = steps; i >= 1; i--)
        n += (size_t)snprintf(src + n, cap - n, "            p%d = p%d\n", i, i - 1);
    n += (size_t)snprintf(src + n, cap - n, "            k += 1\n        }\n    }\n");
    n += (size_t)snprintf(src + n, cap - n, "    return p%d.hp\n}\n", steps);
    return src;
}

void test_loop_within_the_pass_limit_is_analyzed_to_the_end(void) {
    char *src = chain_source(40);
    Iron_BorrowFunc *f = find(analyze(src), "f");
    TEST_ASSERT_FALSE(f->incomplete);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, f->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_OUTLIVES, f->reason_code);
    free(src);
}

/* The flow engine gives up after a fixed number of passes over a loop. The
 * function then has no result: it is unverified, not verified with nothing
 * found, and it is not an error. */
void test_loop_past_the_pass_limit_leaves_the_function_unverified(void) {
    char *src = chain_source(300);
    Iron_BorrowFunc *f = find(analyze(src), "f");
    TEST_ASSERT_TRUE(f->incomplete);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, f->stamp);
    TEST_ASSERT_EQUAL_INT(0, f->violations);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    free(src);
}

/* The same limit while a summary is inferred: the summary may lack what
 * the loop would have carried, so its function and whoever calls it are
 * unverified too. */
void test_summary_that_did_not_finish_taints_its_callers(void) {
    const char *callee = TYPES
        "func carry(a: *P, b: *P) -> *P {\n"
        "    var k = 0\n"
        "    var p0: *P = b\n";
    size_t cap = 2048 + 300 * 96;
    char *src = (char *)malloc(cap);
    size_t n = (size_t)snprintf(src, cap, "%s", callee);
    for (int i = 1; i <= 300; i++)
        n += (size_t)snprintf(src + n, cap - n, "    var p%d: *P = b\n", i);
    n += (size_t)snprintf(src + n, cap - n, "    p0 = a\n    while k < 3 {\n");
    for (int i = 300; i >= 1; i--)
        n += (size_t)snprintf(src + n, cap - n, "        p%d = p%d\n", i, i - 1);
    n += (size_t)snprintf(src + n, cap - n, "        k += 1\n    }\n    return p300\n}\n");
    n += (size_t)snprintf(src + n, cap - n,
        "func f() -> Int {\n"
        "    var safe = P(1)\n"
        "    var q: *P = safe\n"
        "    {\n"
        "        var t = P(5)\n"
        "        q = carry(t, safe)\n"
        "    }\n"
        "    return q.hp\n"
        "}\n"
        "func outer() -> Int {\n"
        "    return f()\n"
        "}\n"
        "func apart() -> Int {\n"
        "    return 1\n"
        "}\n");
    Iron_BorrowResult *res = analyze(src);
    TEST_ASSERT_TRUE(find(res, "carry")->incomplete);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(res, "carry")->stamp);
    TEST_ASSERT_TRUE(find(res, "f")->incomplete);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(res, "f")->stamp);
    TEST_ASSERT_TRUE(find(res, "outer")->incomplete);
    TEST_ASSERT_FALSE(find(res, "apart")->incomplete);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "apart")->stamp);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    free(src);
}

void test_field_replacement_and_projection(void) {
    expect_verified(
        "object Pair { val a: *P\n val b: *P }\n"
        "val global = P(7)\nvar saved: ?*P = null\n"
        "func f() {\n var s = Slot()\n { val local = P(1)\n"
        " s.p = local\n s.p = null\n"
        " val pair = Pair(local, global)\n saved = pair.b\n }\n"
        " println(\"{s.p == null}\")\n}\n");
}

void test_list_member_result_keeps_its_loan(void) {
    Iron_BorrowResult *res = analyze(
        "var saved: ?*Int = null\nfunc f() { val x = 1\n"
        " var xs: [*Int] = [x]\n saved = xs.pop()\n}\n");
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_LONG_LIVED, find(res, "f")->reason_code);
}

void test_setter_replaces_a_local_loan_with_a_global(void) {
    expect_verified(
        "val stable = P(7)\n"
        "func assign(var s: Slot, q: *P) { s.p = q }\n"
        "func f() { var s = Slot()\n { val x = P(3)\n"
        " assign(s, x)\n }\n assign(s, stable)\n"
        " println(\"{s.p != null}\")\n}\n");
}

/* ── Conditions of a path (#3339) ────────────────────────────────────────── */

/* A borrow made under `cond`, ended, and read under `test`. */
static void path_program(char *out, size_t size, const char *params, const char *before,
                         const char *cond, const char *between, const char *test) {
    snprintf(out, size,
             "enum Way { Up, Down }\n"
             "func turn() -> Bool { return true }\n"
             "func flip(var x: Bool) { x = not x }\n"
             "func see(x: Bool) { }\n"
             "func f(%s) {\n %s\n val b = P(2)\n var v = Holder(b)\n"
             " { val a = P(1)\n if %s { v = Holder(a) }\n }\n"
             " %s\n if %s { println(\"{v.p.hp}\") }\n}\n",
             params, before, cond, between, test);
}

void test_read_under_the_complement_of_the_condition_of_a_borrow(void) {
    static const struct { const char *params, *before, *cond, *between, *test; bool ok; } cases[] = {
        { "c: Bool", "", "c", "", "not c", true },
        { "c: Bool", "", "c", "", "c", false },
        { "c: Bool", "", "not c", "", "c", true },
        { "c: Bool", "", "not c", "", "not c", false },
        { "c: Bool", "", "c", "", "not not c", false },
        { "n: Int, m: Int", "", "n < m", "", "not (n < m)", true },
        { "n: Int, m: Int", "", "n < m", "", "not (m < n)", false },
        { "n: Int", "val c = n > 2", "c", "", "not c", true },
        /* another condition, also under an equal name */
        { "c: Bool, d: Bool", "", "c", "", "not d", false },
        { "c: Bool, d: Bool", "", "c and d", "", "not c", true },
        { "c: Bool, d: Bool", "", "c or d", "", "not c", false },
        { "c: Bool, d: Bool", "", "c", "", "not (c and d)", false },
        { "c: Bool, d: Bool", "", "c", "", "not (c or d)", true },
        /* the same question in another form (#3387) */
        { "n: Int, m: Int", "", "n == m", "", "n != m", true },
        { "n: Int, m: Int", "", "n == m", "", "m != n", true },
        { "n: Int, m: Int", "", "n < m", "", "n >= m", true },
        { "n: Int, m: Int", "", "n < m", "", "m <= n", true },
        { "n: Int, m: Int", "", "n > m", "", "n <= m", true },
        { "n: Int, m: Int", "", "n < m", "", "n <= m", false },
        { "n: Int, m: Int", "", "n < m", "", "n > m", false },
        { "n: Int, m: Int", "", "n < m", "", "m > n", false },
        { "n: Int, m: Int", "", "n - 1 < m", "", "n - 1 >= m", true },
        { "n: Int, m: Int", "", "n - 1 < m", "", "1 - n >= m", false },
        { "x: Float, y: Float", "", "x == y", "", "x != y", true },
        { "x: Float, y: Float", "", "x < y", "", "x >= y", false },
        { "x: Float, y: Float", "", "x < y", "", "not (y > x)", true },
        { "x: Float, y: Float", "", "x <= y", "", "not (y >= x)", true },
        { "x: Float, y: Float", "", "not (x <= y)", "", "x > y", false },
        { "c: Bool, d: Bool", "", "c and d", "", "not c or not d", true },
        { "c: Bool, d: Bool", "", "c or d", "", "not d and not c", false },
        { "c: Bool, d: Bool", "", "c or d", "", "not c and not d", true },
        { "c: Bool, d: Bool", "", "c and d", "", "not c and not d", true },
        { "c: Bool, d: Bool", "", "c or d", "", "not c or not d", false },
        { "e: Way", "", "e == Way.Up", "", "e != Way.Up", true },
        { "e: Way", "", "e == Way.Up", "", "e != Way.Down", false },
        { "q: Int?", "", "q == null", "", "q != null", true },
        { "q: Int?", "", "q == null", "", "null == q", false },
        { "", "var q: Int? = 1", "q == null", "q = null", "q != null", false },
        { "var q: Int?", "", "q == null", "", "q != null", false },
        { "s: [Int?]", "", "s[0] == null", "", "s[0] != null", false },
        { "s: String?", "val q = s", "q == null", "", "q != null", true },
        /* what can change between the tests */
        { "", "var c = turn()", "c", "c = not c", "not c", false },
        { "", "var c = turn()", "c", "flip(c)", "not c", false },
        { "var c: Bool", "", "c", "c = not c", "not c", false },
        { "", "var c = turn()", "c", "c = turn()", "not c", false },
        { "", "var c = turn()", "c", "if turn() { c = false }", "not c", false },
        { "", "var c = turn()", "c", "for i in range(2) { c = not c }", "not c", false },
        { "", "var c = turn()\n val g = func() { c = false }", "c", "g()", "not c", false },
        { "", "var c = turn()\n val g = func() { println(\"{c}\") }", "c", "g()", "not c", false },
        { "", "var c = turn()", "c", "see(c)", "not c", false },
        { "", "var n = 1", "n < 3", "n += 4", "n >= 3", false },
        { "", "var n = 1\n val p: *Int = n", "n < 3", "", "n >= 3", false },
        { "m: Int", "var n = 1", "n < m", "n = m", "n >= m", false },
        /* a `var` that nothing changes between them (#3387) */
        { "", "var c = turn()", "c", "", "not c", true },
        { "", "var c = turn()", "c", "", "c", false },
        { "", "var c = turn()\n c = turn()", "c", "println(\"{c}\")", "not c", true },
        { "", "var c = turn()\n var d = turn()", "c", "d = c and turn()", "not c", true },
        { "", "var n = 1\n while n < 9 { n += 2 }", "n < 3", "", "n >= 3", true },
        { "", "var q: Int? = 1", "q == null", "", "q != null", true },
        { "", "", "turn()", "", "not turn()", false },
        { "xs: [Bool]", "", "xs[0]", "", "not xs[0]", false },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char body[2048], src[4096];
        path_program(body, sizeof(body), cases[i].params, cases[i].before, cases[i].cond,
                     cases[i].between, cases[i].test);
        snprintf(src, sizeof(src), "%s%s", TYPES, body);
        Iron_BorrowFunc *f = find(analyze(src), "f");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags.error_count, body);
        TEST_ASSERT_EQUAL_INT_MESSAGE(cases[i].ok ? IRON_BORROW_STAMP_VERIFIED
                                                  : IRON_BORROW_STAMP_UNVERIFIED, f->stamp, body);
        tearDown();
        setUp();
    }
}

/* What the state may hold of the conditions is bounded; past the bound the
 * answer is the one of a plain join. */
void test_path_conditions_past_their_bound_are_not_followed(void) {
    for (int vars = 4; vars <= 1200; vars += 1196) {
        char *src = malloc(160 * 1024);
        TEST_ASSERT_NOT_NULL(src);
        int at = snprintf(src, 4096, "%sfunc f(c: Bool) {\n val b = P(2)\n var v = Holder(b)\n",
                          TYPES);
        for (int i = 0; i < vars; i++)
            at += snprintf(src + at, 128, " var v%d = Holder(b)\n", i);
        snprintf(src + at, 512,
                 " { val a = P(1)\n if c { v = Holder(a) }\n }\n"
                 " if not c { println(\"{v.p.hp}\") }\n}\n");
        Iron_BorrowFunc *f = find(analyze(src), "f");
        TEST_ASSERT_EQUAL_INT(vars == 4 ? IRON_BORROW_STAMP_VERIFIED
                                        : IRON_BORROW_STAMP_UNVERIFIED, f->stamp);
        free(src);
        tearDown();
        setUp();
    }
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_read_under_the_complement_of_the_condition_of_a_borrow);
    RUN_TEST(test_path_conditions_past_their_bound_are_not_followed);
    RUN_TEST(test_setter_replaces_a_local_loan_with_a_global);
    RUN_TEST(test_list_member_result_keeps_its_loan);
    RUN_TEST(test_field_replacement_and_projection);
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
    RUN_TEST(test_result_of_a_call_borrows_what_the_callee_returns);
    RUN_TEST(test_a_call_that_returns_no_borrow);
    RUN_TEST(test_callee_keeps_its_argument_in_another);
    RUN_TEST(test_what_a_value_holds_is_not_the_value);
    RUN_TEST(test_what_a_value_holds_ends_with_what_it_points_to);
    RUN_TEST(test_method_gives_out_its_receiver);
    RUN_TEST(test_init_keeps_its_argument_in_the_new_value);
    RUN_TEST(test_pointer_to_a_local_stored_in_a_global);
    RUN_TEST(test_pointer_to_a_local_pushed_to_a_global_list);
    RUN_TEST(test_value_holding_a_pointer_stored_in_a_global_field);
    RUN_TEST(test_callee_keeps_its_argument_in_a_global);
    RUN_TEST(test_local_stored_in_what_a_parameter_points_to);
    RUN_TEST(test_callee_stores_a_local_in_what_a_parameter_points_to);
    RUN_TEST(test_long_lived_near_misses);
    RUN_TEST(test_var_parameter_left_pointing_to_a_local);
    RUN_TEST(test_cell_that_no_closure_keeps_ends_with_the_function);
    RUN_TEST(test_cell_that_no_closure_keeps_ends_with_its_block);
    RUN_TEST(test_address_of_a_copy_a_closure_captured);
    RUN_TEST(test_list_of_values_with_drop_declared_before_their_target);
    RUN_TEST(test_callback_reads_an_already_evaluated_scalar);
    RUN_TEST(test_callback_reads_lent_nocopy_storage);
    RUN_TEST(test_negated_literal_skips_arena_callback);
    RUN_TEST(test_narrowed_variable_kept_by_a_callee);
    RUN_TEST(test_interface_variable_replaced_under_a_pointer_or_a_method);
    RUN_TEST(test_lambda_stores_its_parameter_in_a_global);
    RUN_TEST(test_element_pointer_kept_by_the_callee);
    RUN_TEST(test_element_passed_automatically_and_kept);
    RUN_TEST(test_element_pointer_returned_by_the_call_it_was_lent_to);
    RUN_TEST(test_element_pointer_passed_on_to_another_call);
    RUN_TEST(test_element_lent_for_the_call_only);
    RUN_TEST(test_pointer_into_rc_object_after_its_only_handle_is_replaced);
    RUN_TEST(test_pointer_into_rc_object_after_a_callee_replaces_the_handle);
    RUN_TEST(test_local_that_is_the_only_handle_to_an_rc_object);
    RUN_TEST(test_last_rc_local_ends_the_borrow);
    RUN_TEST(test_external_handle_prevents_a_last_local_release);
    RUN_TEST(test_drop_value_in_a_field_destroyed_after_what_it_points_to);
    RUN_TEST(test_rc_object_that_may_have_another_handle_is_not_followed);
    RUN_TEST(test_callee_that_keeps_the_rc_handle_in_a_val_is_accepted);
    RUN_TEST(test_callee_that_takes_the_rc_handle_after_replacing_it_is_reported);
    RUN_TEST(test_rc_handle_kept_by_a_nested_call_or_an_inner_block_is_reported);
    RUN_TEST(test_pointer_into_rc_object_is_stale_after_a_callee_that_kept_the_handle);
    RUN_TEST(test_interface_value_replaced_by_the_lambda_its_method_runs);
    RUN_TEST(test_loop_within_the_pass_limit_is_analyzed_to_the_end);
    RUN_TEST(test_loop_past_the_pass_limit_leaves_the_function_unverified);
    RUN_TEST(test_summary_that_did_not_finish_taints_its_callers);
    return UNITY_END();
}
