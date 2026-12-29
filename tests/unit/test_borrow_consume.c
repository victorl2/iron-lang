/* test_borrow_consume.c — B2, a consumed binding is not used again (#960):
 * task handles after `await` and `take()`, what does not consume, and when
 * a task that reads a heap value has ended. The `free` cases that came
 * first are in test_borrow_stamps.c; Box needs the standard library and is
 * covered by the fixtures under tests/compile_fail/borrow. */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "hir/stdlib_origin.h"
#include "util/arena.h"
#include "diagnostics/diagnostics.h"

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

static int count_code(int code) {
    int n = 0;
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == code) n++;
    return n;
}

static void expect_verified(Iron_BorrowResult *res, const char *name) {
    Iron_BorrowFunc *fn = find(res, name);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(NULL, fn->reason_message, name);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_BORROW_STAMP_VERIFIED, fn->stamp, name);
}

static void expect_reason(Iron_BorrowResult *res, const char *name, unsigned line,
                          const char *message) {
    Iron_BorrowFunc *fn = find(res, name);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_BORROW_STAMP_UNVERIFIED, fn->stamp, name);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_ERR_BORROW_CONSUMED, fn->reason_code, name);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(message, fn->reason_message, name);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(line, fn->reason_span.line, name);
}

/* ── Task handles ────────────────────────────────────────────────────────── */

static const char *HANDLE_SRC =
    "func peek(task: *Task[Int]) -> Bool {\n"         /* 1 */
    "    return true\n"
    "}\n"
    "func after_await() -> Bool {\n"                  /* 4 */
    "    val h = spawn(\"h\") { return 7 }\n"
    "    val r = await h\n"
    "    return peek(h)\n"                            /* 7 */
    "}\n"
    "func after_take() -> Int {\n"                    /* 9 */
    "    val h = spawn(\"h\") { return 7 }\n"
    "    val moved = h.take()\n"
    "    val seen = peek(h)\n"                        /* 12 */
    "    return await moved\n"
    "}\n"
    "func on_one_path(early: Bool) -> Bool {\n"       /* 15 */
    "    val h = spawn(\"h\") { return 7 }\n"
    "    if early {\n"
    "        val r = await h\n"
    "    }\n"
    "    return peek(h)\n"                            /* 20 */
    "}\n"
    "func before_await() -> Int {\n"                  /* 22 */
    "    val h = spawn(\"h\") { return 7 }\n"
    "    val seen = peek(h)\n"
    "    return await h\n"
    "}\n"
    "func handle_replaced() -> Bool {\n"              /* 27 */
    "    var h = spawn(\"a\") { return 1 }\n"
    "    val other = spawn(\"b\") { return 2 }\n"
    "    val r = await h\n"
    "    h = other.take()\n"
    "    val seen = peek(h)\n"
    "    val s = await h\n"
    "    return seen\n"
    "}\n"
    "func each_iteration() -> Int {\n"                /* 36 */
    "    var total = 0\n"
    "    for i in range(3) {\n"
    "        val h = spawn(\"job\") { return 1 }\n"
    "        if peek(h) {\n"
    "            total += await h\n"
    "        }\n"
    "    }\n"
    "    return total\n"
    "}\n";

void test_handle_used_after_await(void) {
    Iron_BorrowResult *res = analyze(HANDLE_SRC);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    expect_reason(res, "after_await", 7, "`h` is used after it was awaited");
}

void test_handle_used_after_take(void) {
    Iron_BorrowResult *res = analyze(HANDLE_SRC);
    expect_reason(res, "after_take", 12, "`h` is used after it was moved");
}

void test_handle_awaited_on_one_path(void) {
    Iron_BorrowResult *res = analyze(HANDLE_SRC);
    expect_reason(res, "on_one_path", 20, "`h` is used after it may have been awaited");
}

void test_handle_uses_that_are_fine(void) {
    Iron_BorrowResult *res = analyze(HANDLE_SRC);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    expect_verified(res, "before_await");
    expect_verified(res, "handle_replaced");
    expect_verified(res, "each_iteration");
}

void test_handle_diagnostic_points_at_the_await(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    analyze(HANDLE_SRC);
    TEST_ASSERT_EQUAL_INT(3, count_code(IRON_ERR_BORROW_CONSUMED));
    const Iron_Diagnostic *d = NULL;
    for (int i = 0; i < diags.count && !d; i++)
        if (diags.items[i].code == IRON_ERR_BORROW_CONSUMED) d = &diags.items[i];
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQUAL_UINT(7, d->span.line);
    TEST_ASSERT_EQUAL_UINT(6, d->related_span.line);
    TEST_ASSERT_EQUAL_STRING("awaited here", d->related_label);
}

/* A second await, or an await after take(), is E0325 on every build: this
 * rule adds nothing to it. */
void test_second_await_stays_e0325(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    Iron_BorrowResult *res = analyze(
        "func twice() -> Int {\n"
        "    val h = spawn(\"h\") { return 7 }\n"
        "    val a = await h\n"
        "    val b = await h\n"
        "    return a + b\n"
        "}\n"
        "func moved() -> Int {\n"
        "    val h = spawn(\"h\") { return 7 }\n"
        "    val other = h.take()\n"
        "    val a = await h\n"
        "    return a + await other\n"
        "}\n");
    TEST_ASSERT_EQUAL_INT(2, count_code(IRON_ERR_AWAIT_TWICE));
    for (int i = 0; i < diags.count; i++) {
        Iron_Diagnostic *d = &diags.items[i];
        if (d->code != IRON_ERR_AWAIT_TWICE) continue;
        TEST_ASSERT_EQUAL_UINT(d->span.line - 1, d->related_span.line);
        TEST_ASSERT_EQUAL_STRING(d->span.line == 4 ? "awaited here" : "moved by take() here",
                                 d->related_label);
    }
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_ERR_BORROW_CONSUMED));
    TEST_ASSERT_EQUAL_INT(0, find(res, "twice")->violations);
    TEST_ASSERT_EQUAL_INT(0, find(res, "moved")->violations);
}

void test_user_len_between_awaits(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    analyze(
        "var queue: [Task[Int]] = []\n"
        "object Size { val n: Int\n"
        "    readonly func len() -> Int { queue.reverse()\n"
        "        return self.n }\n"
        "}\n"
        "func collect(jobs: [Task[Int]], s: Size) -> Int {\n"
        "    val a = await jobs[0]\n"
        "    val n = s.len()\n"
        "    return a + n + await jobs[1]\n"
        "}\n"
        "func collect_builtin(jobs: [Task[Int]]) -> Int {\n"
        "    val a = await jobs[0]\n"
        "    val n = jobs.len()\n"
        "    return a + n + await jobs[1]\n"
        "}\n");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_AWAIT_TWICE));
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
}

void test_await_index_outlives_a_shadow(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    analyze(
        "func collect(jobs: [Task[Int]], flag: Bool) -> Int {\n"
        "    var i = 0\n"
        "    val a = await jobs[i]\n"
        "    if flag { val i = 0 }\n"
        "    i += 1\n"
        "    return a + await jobs[i]\n"
        "}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
}

void test_deferred_await_reads_the_index_on_each_exit(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    analyze(
        "func early(jobs: [Task[Int]], stop: Bool) -> Int {\n"
        "    var i = 0\n"
        "    defer await jobs[i]\n"
        "    i += 1\n"
        "    if stop { return await jobs[i] }\n"
        "    return 0\n"
        "}\n"
        "func loop_exit(stop: Bool) {\n"
        "    while true {\n"
        "        val h = spawn(\"h\") { return 1 }\n"
        "        if stop {\n"
        "            defer await h\n"
        "            await h\n"
        "            break\n"
        "        }\n"
        "        defer await h\n"
        "        await h\n"
        "        continue\n"
        "    }\n"
        "}\n");
    unsigned lines[] = { 3, 12, 16 };
    TEST_ASSERT_EQUAL_INT(3, count_code(IRON_ERR_AWAIT_TWICE));
    int at = 0;
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == IRON_ERR_AWAIT_TWICE)
            TEST_ASSERT_EQUAL_UINT(lines[at++], diags.items[i].span.line);
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_ERR_BORROW_CONSUMED));
}

void test_await_index_passed_by_value_or_writeback(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    analyze(
        "func observe(n: Int) -> Int { return n }\n"
        "func reset(var n: Int) { n = 0 }\n"
        "func collect() -> Int {\n"
        "    var jobs: [Task[Int]] = []\n"
        "    val first = spawn(\"one\") { return 1 }\n"
        "    val second = spawn(\"two\") { return 2 }\n"
        "    jobs.push(first.take())\n"
        "    jobs.push(second.take())\n"
        "    var i = 0\n"
        "    val a = await jobs[i]\n"
        "    i += 1\n"
        "    val n = observe(i)\n"
        "    val b = await jobs[i]\n"
        "    i += 1\n"
        "    reset(i)\n"
        "    return a + b + n + await jobs[i]\n"
        "}\n");
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_AWAIT_TWICE));
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == IRON_ERR_AWAIT_TWICE)
            TEST_ASSERT_EQUAL_UINT(16, diags.items[i].span.line);
}

void test_await_origin_across_loop_visits(void) {
    analyze("func f(early: Bool) {\n"
            "    val h = spawn(\"job\") { return 1 }\n"
            "    if early { val moved = h.take() }\n"
            "    for i in range(2) { val value = await h }\n}\n");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_AWAIT_TWICE));
    for (int i = 0; i < diags.count; i++) {
        const Iron_Diagnostic *d = &diags.items[i];
        if (d->code == IRON_ERR_AWAIT_TWICE) {
            TEST_ASSERT_EQUAL_UINT(3, d->related_span.line);
            TEST_ASSERT_EQUAL_STRING("moved by take() here or elsewhere", d->related_label);
        }
    }
}

/* ── What does not consume ───────────────────────────────────────────────── */

void test_list_take_and_leak_do_not_consume(void) {
    Iron_BorrowResult *res = analyze(
        "object Buffer {\n"
        "    val id: Int\n"
        "}\n"
        "func list_take() -> Int {\n"
        "    var xs = [1, 2, 3]\n"
        "    val moved = xs.take()\n"
        "    xs.push(4)\n"
        "    return xs.len() + moved.len()\n"
        "}\n"
        "func leaked() -> Int {\n"
        "    val buf = heap Buffer(1)\n"
        "    leak buf\n"
        "    return buf.id\n"
        "}\n"
        "func leaked_then_freed() -> Int {\n"
        "    val other = heap Buffer(2)\n"
        "    val buf = heap Buffer(1)\n"
        "    leak buf\n"
        "    free other\n"
        "    return buf.id\n"
        "}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    expect_verified(res, "list_take");
    expect_verified(res, "leaked");
    expect_verified(res, "leaked_then_freed");
}

/* ── A task that reads a heap value ──────────────────────────────────────── */

static const char *TASK_SRC =
    "object Buffer {\n"                               /* 1 */
    "    val id: Int\n"
    "}\n"
    "func awaited_first() -> Int {\n"                 /* 4 */
    "    val buf = heap Buffer(1)\n"
    "    val task = spawn(\"reader\") { return buf.id }\n"
    "    val id = await task\n"
    "    free buf\n"
    "    return id\n"
    "}\n"
    "func freed_first() -> Int {\n"                   /* 11 */
    "    val buf = heap Buffer(1)\n"
    "    val task = spawn(\"reader\") { return buf.id }\n"
    "    free buf\n"                                  /* 14 */
    "    return await task\n"
    "}\n"
    "func awaited_on_one_path(wait: Bool) -> Int {\n" /* 17 */
    "    val buf = heap Buffer(1)\n"
    "    val task = spawn(\"reader\") { return buf.id }\n"
    "    var id = 0\n"
    "    if wait {\n"
    "        id = await task\n"
    "    }\n"
    "    free buf\n"                                  /* 24 */
    "    return id\n"
    "}\n"
    "func handle_moved_away() -> Int {\n"             /* 27 */
    "    val buf = heap Buffer(1)\n"
    "    val task = spawn(\"reader\") { return buf.id }\n"
    "    val other = task.take()\n"
    "    free buf\n"                                  /* 31 */
    "    return await other\n"
    "}\n";

void test_free_after_the_task_was_awaited(void) {
    Iron_BorrowResult *res = analyze(TASK_SRC);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    expect_verified(res, "awaited_first");
}

void test_free_while_the_task_may_run(void) {
    Iron_BorrowResult *res = analyze(TASK_SRC);
    const char *msg = "`buf` is freed while a closure that uses it may still run";
    expect_reason(res, "freed_first", 14, msg);
    expect_reason(res, "awaited_on_one_path", 24, msg);
    expect_reason(res, "handle_moved_away", 31, msg);
}

/* ── Handles in places, lambdas a callee keeps ───────────────────────────── */

static const char *PLACE_SRC =
    "object Pending {\n"                              /* 1 */
    "    val handle: Task[Int]\n"
    "    val tag: Int\n"
    "}\n"
    "func start() -> Task[Int] {\n"                   /* 5 */
    "    val h = spawn(\"job\") { return 1 }\n"
    "    return h.take()\n"
    "}\n"
    "func peek(task: *Task[Int]) -> Bool {\n"         /* 9 */
    "    return true\n"
    "}\n"
    "func field_after_await() -> Bool {\n"            /* 12 */
    "    val last = Pending(start(), 4)\n"
    "    val a = await last.handle\n"
    "    return peek(last.handle)\n"                  /* 15 */
    "}\n"
    "func element_after_await() -> Bool {\n"          /* 17 */
    "    val jobs = [start(), start()]\n"
    "    val a = await jobs[0]\n"
    "    return peek(jobs[0])\n"                      /* 20 */
    "}\n"
    "func other_parts() -> Int {\n"                   /* 22 */
    "    val last = Pending(start(), 4)\n"
    "    val a = await last.handle\n"
    "    val jobs = [start(), start()]\n"
    "    val b = await jobs[0]\n"
    "    val seen = peek(jobs[1])\n"
    "    return a + b + last.tag + jobs.len()\n"
    "}\n"
    "func index_moves_on(n: Int) -> Bool {\n"         /* 30 */
    "    val jobs = [start(), start()]\n"
    "    var i = 0\n"
    "    val a = await jobs[i]\n"
    "    i += 1\n"
    "    return peek(jobs[i])\n"
    "}\n"
    "func list_changed() -> Bool {\n"                 /* 37 */
    "    var jobs = [start(), start()]\n"
    "    val a = await jobs[0]\n"
    "    jobs[0] = start()\n"
    "    return peek(jobs[0])\n"
    "}\n";

void test_handle_in_a_field_or_an_element(void) {
    Iron_BorrowResult *res = analyze(PLACE_SRC);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    expect_reason(res, "field_after_await", 15, "`last.handle` is used after it was awaited");
    expect_reason(res, "element_after_await", 20, "`jobs[0]` is used after it was awaited");
    expect_verified(res, "other_parts");
    expect_verified(res, "index_moves_on");
    expect_verified(res, "list_changed");
}

/* ── Computed indices ────────────────────────────────────────────────────── */

static const char *INDEX_SRC =
    "object Cfg {\n"                                  /* 1 */
    "    val at: Int\n"
    "}\n"
    "func start() -> Task[Int] {\n"                   /* 4 */
    "    val h = spawn(\"job\") { return 1 }\n"
    "    return h.take()\n"
    "}\n"
    "func peek(task: *Task[Int]) -> Bool {\n"         /* 8 */
    "    return true\n"
    "}\n"
    "func one() -> Int {\n"                           /* 11 */
    "    return 1\n"
    "}\n"
    "func same_sum() -> Bool {\n"                     /* 14 */
    "    val jobs = [start(), start()]\n"
    "    val i = 0\n"
    "    val a = await jobs[i + 1]\n"
    "    return peek(jobs[i + 1])\n"                  /* 18 */
    "}\n"
    "func same_product() -> Bool {\n"                 /* 20 */
    "    val jobs = [start(), start(), start()]\n"
    "    val i = 1\n"
    "    val n = 2\n"
    "    val a = await jobs[i * n - 1]\n"
    "    return peek(jobs[i * n - 1])\n"              /* 25 */
    "}\n"
    "func other_sum() -> Bool {\n"                    /* 27 */
    "    val jobs = [start(), start(), start()]\n"
    "    val i = 0\n"
    "    val a = await jobs[i + 1]\n"
    "    return peek(jobs[i + 2])\n"
    "}\n"
    "func binding_assigned_between() -> Bool {\n"     /* 33 */
    "    val jobs = [start(), start(), start()]\n"
    "    var i = 0\n"
    "    val a = await jobs[i + 1]\n"
    "    i = i + 1\n"
    "    return peek(jobs[i + 1])\n"
    "}\n"
    "func division() -> Bool {\n"                     /* 40 */
    "    val jobs = [start(), start()]\n"
    "    val i = 2\n"
    "    val a = await jobs[i / 2]\n"
    "    return peek(jobs[i / 2])\n"
    "}\n"
    "func call_index() -> Bool {\n"                   /* 46 */
    "    val jobs = [start(), start()]\n"
    "    val a = await jobs[one()]\n"
    "    return peek(jobs[one()])\n"
    "}\n"
    "func field_index() -> Bool {\n"                  /* 51 */
    "    val jobs = [start(), start()]\n"
    "    val cfg = Cfg(1)\n"
    "    val a = await jobs[cfg.at]\n"
    "    return peek(jobs[cfg.at])\n"                 /* 55 */
    "}\n"
    "object Pos {\n"                                  /* 57 */
    "    var at: Int\n"
    "    var other: Int\n"
    "    init(at: Int) {\n"
    "        self.at = at\n"
    "        self.other = 0\n"
    "    }\n"
    "    func bump() {\n"
    "        self.at += 1\n"
    "    }\n"
    "}\n"
    "func field_written_between() -> Bool {\n"       /* 68 */
    "    val jobs = [start(), start()]\n"
    "    var pos = Pos(0)\n"
    "    val a = await jobs[pos.at]\n"
    "    pos.at = 1\n"
    "    return peek(jobs[pos.at])\n"
    "}\n"
    "func field_method_between() -> Bool {\n"        /* 75 */
    "    val jobs = [start(), start()]\n"
    "    var pos = Pos(0)\n"
    "    val a = await jobs[pos.at]\n"
    "    pos.bump()\n"
    "    return peek(jobs[pos.at])\n"
    "}\n"
    "func other_field() -> Bool {\n"                 /* 82 */
    "    val jobs = [start(), start()]\n"
    "    val pos = Pos(0)\n"
    "    val a = await jobs[pos.at]\n"
    "    return peek(jobs[pos.other])\n"
    "}\n"
    "func field_address_taken() -> Bool {\n"         /* 88 */
    "    val jobs = [start(), start()]\n"
    "    var pos = Pos(0)\n"
    "    val p: *Pos = pos\n"
    "    val a = await jobs[pos.at]\n"
    "    pos.at = p.at + 1\n"
    "    return peek(jobs[pos.at])\n"
    "}\n"
    "func field_plus_literal() -> Bool {\n"          /* 96 */
    "    val jobs = [start(), start()]\n"
    "    val pos = Pos(0)\n"
    "    val a = await jobs[pos.at + 1]\n"
    "    return peek(jobs[pos.at + 1])\n"            /* 100 */
    "}\n";

void test_handle_in_an_element_with_a_computed_index(void) {
    Iron_BorrowResult *res = analyze(INDEX_SRC);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    expect_reason(res, "same_sum", 18, "`jobs[i + 1]` is used after it was awaited");
    expect_reason(res, "same_product", 25, "`jobs[i * n - 1]` is used after it was awaited");
    /* A different index, or one whose binding was assigned in between. */
    expect_verified(res, "other_sum");
    expect_verified(res, "binding_assigned_between");
    /* A field of a local not written in between is followed. */
    expect_reason(res, "field_index", 55, "`jobs[cfg.at]` is used after it was awaited");
    expect_reason(res, "field_plus_literal", 100,
                  "`jobs[pos.at + 1]` is used after it was awaited");
    /* The field written, the local named by a call, another field, or a
     * local whose address is taken. */
    expect_verified(res, "field_written_between");
    expect_verified(res, "field_method_between");
    expect_verified(res, "other_field");
    expect_verified(res, "field_address_taken");
    expect_reason(res, "division", 44, "`jobs[i / 2]` is used after it was awaited");
    expect_reason(res, "call_index", 49, "`jobs[one()]` is used after it was awaited");
}

static const char *KEPT_SRC =
    "object Buffer {\n"                               /* 1 */
    "    val id: Int\n"
    "}\n"
    "object Hub {\n"                                  /* 4 */
    "    var cb: func() -> Int\n"
    "    init() {\n"
    "        self.cb = func() -> Int { return 0 }\n"
    "    }\n"
    "    func on(f: func() -> Int) {\n"               /* 9 */
    "        self.cb = f\n"
    "    }\n"
    "    func run(f: func() -> Int) -> Int {\n"       /* 12 */
    "        return f()\n"
    "    }\n"
    "}\n"
    "var saved: [func() -> Int] = []\n"               /* 16 */
    "func register(f: func() -> Int) {\n"
    "    saved.push(f)\n"
    "}\n"
    "func kept_in_a_global() {\n"                     /* 20 */
    "    val buf = heap Buffer(5)\n"
    "    register(func() -> Int { return buf.id })\n"
    "    free buf\n"                                  /* 23 */
    "}\n"
    "func kept_in_the_receiver() -> Int {\n"          /* 25 */
    "    val buf = heap Buffer(5)\n"
    "    var hub = Hub()\n"
    "    hub.on(func() -> Int { return buf.id })\n"
    "    free buf\n"                                  /* 29 */
    "    return hub.cb()\n"
    "}\n"
    "func keeper_no_longer_used() -> Int {\n"         /* 32 */
    "    val buf = heap Buffer(5)\n"
    "    var hub = Hub()\n"
    "    hub.on(func() -> Int { return buf.id })\n"
    "    val n = hub.cb()\n"
    "    free buf\n"
    "    return n\n"
    "}\n"
    "func only_run() -> Int {\n"                      /* 40 */
    "    val buf = heap Buffer(5)\n"
    "    var hub = Hub()\n"
    "    val n = hub.run(func() -> Int { return buf.id })\n"
    "    free buf\n"
    "    return n + hub.cb()\n"
    "}\n";

void test_lambda_a_callee_keeps(void) {
    Iron_BorrowResult *res = analyze(KEPT_SRC);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const char *msg = "`buf` is freed while a closure that uses it may still run";
    expect_reason(res, "kept_in_a_global", 23, msg);
    expect_reason(res, "kept_in_the_receiver", 29, msg);
    expect_verified(res, "keeper_no_longer_used");
    expect_verified(res, "only_run");
}

void test_read_of_list_after_await_in_worker(void) {
    Iron_BorrowResult *res = analyze(
        "func peek(t: *Task[Int]) -> Bool { return true }\n"
        "func start() -> Task[Int] { val t = spawn(\"job\") { return 1 }\n return t.take() }\n"
        "func f() { val t = spawn(\"worker\") {\n"
        "    val jobs = [start()]\n    val n = await jobs[0]\n"
        "    val count = jobs.len()\n    return peek(jobs[0])\n"
        "}\n await t\n}\n");
    expect_reason(res, "f", 8, "`jobs[0]` is used after it was awaited");
}

void test_negated_literal_skips_use_of_awaited_handle(void) {
    Iron_BorrowResult *res = analyze(
        "func observe(t: *Task[Int]) -> Bool { return true }\n"
        "func f() -> Int {\n"
        "    val t = spawn(\"worker\") { return 4 }\n"
        "    val n = await t\n"
        "    while not true { observe(t) }\n"
        "    return n\n}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    expect_verified(res, "f");
}

void test_definitely_empty_list_warning(void) {
    iron_borrow_config_set_default(IRON_BORROW_STRICT);
    Iron_BorrowResult *res = analyze(
        "func f(b: Bool) -> Int {\n"
        "    var xs = [1]\n"
        "    if b { xs.clear() } else { val moved = xs.take() }\n"
        "    return xs[xs.len() - 1]\n}\n"
        "func last() -> Int {\n"
        "    var xs = [2]\n"
        "    xs.clear()\n"
        "    return xs.pop()\n}\n"
        "func first() -> Int {\n"
        "    var xs = [1]\n"
        "    val moved = xs.take()\n"
        "    println(\"{xs.len()}\")\n"
        "    return xs.get(len(xs) - 1)\n}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(3, count_code(IRON_WARN_BORROW_EMPTY_LIST));
    expect_verified(res, "f");
    expect_verified(res, "last");
    for (int i = 0; i < diags.count; i++) {
        const Iron_Diagnostic *d = &diags.items[i];
        if (d->code != IRON_WARN_BORROW_EMPTY_LIST) continue;
        TEST_ASSERT_EQUAL_INT(IRON_DIAG_WARNING, d->level);
        TEST_ASSERT_EQUAL_UINT(d->span.line == 15 ? 13 : d->span.line - 1, d->related_span.line);
    }
}

void test_possibly_refilled_lists_do_not_warn(void) {
    iron_borrow_config_set_default(IRON_BORROW_STRICT);
    analyze(
        "func refill(var xs: [Int]) { xs = [1] }\n"
        "func branch(b: Bool) -> Int { var xs = [1]\n"
        "    xs.clear()\n    if b { xs.push(3) }\n    return xs[0]\n}\n"
        "func loop(n: Int) -> Int { var xs = [1]\n"
        "    xs.clear()\n    for i in range(n) { xs.push(i) }\n    return xs.get(0)\n}\n"
        "func call() -> Int { var xs = [1]\n"
        "    val moved = xs.take()\n    refill(xs)\n    return xs[0]\n}\n"
        "func guarded() -> Int { var xs = [1]\n"
        "    xs.clear()\n    if xs.len() > 0 { return xs[0] }\n    return 0\n}\n"
        "func deferred(b: Bool) { var xs = [1]\n"
        "    defer println(\"{xs[0]}\")\n    if b { return }\n    xs.clear()\n}\n");
    for (int i = 0; i < diags.count; i++)
        TEST_ASSERT_NOT_EQUAL_MESSAGE(IRON_DIAG_ERROR, diags.items[i].level, diags.items[i].message);
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_WARN_BORROW_EMPTY_LIST));
}

void test_empty_list_warning_off(void) {
    iron_borrow_config_set_default(IRON_BORROW_OFF);
    Iron_BorrowResult *res = analyze(
        "func f() -> Int { var xs = [1]\n    xs.clear()\n    return xs.get(0)\n}\n");
    expect_verified(res, "f");
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_WARN_BORROW_EMPTY_LIST));
}

void test_consuming_summary(void) {
    iron_stdlib_origin_add("src/main.iron");
    Iron_BorrowResult *res = analyze(
        "nocopy object Token { val id: Int }\n"
        "//iron:summary consumes(a), consumes(b)\n"
        "func finish(a: Token, b: Token) {}\n"
        "func maybe(flag: Bool) -> Int {\n"
        "    val a = Token(1)\n    val b = Token(2)\n"
        "    if flag { finish(a, b) }\n    return b.id\n}\n"
        "func replace() -> Int {\n"
        "    var a = Token(1)\n    val b = Token(2)\n"
        "    finish(a, b)\n    a = Token(3)\n    return a.id\n}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    expect_reason(res, "maybe", 8, "`b` is used after its resource may have been consumed");
    expect_verified(res, "replace");
}

/* ── Conditions of a path (#3386) ────────────────────────────────────────── */

/* An object released under one test, then used and released under another. */
void test_release_and_use_under_the_conditions_of_a_path(void) {
    static const struct { const char *params, *before, *cond, *between, *test; bool ok; } cases[] = {
        { "c: Bool", "", "c", "", "not c", true },
        { "c: Bool", "", "c", "", "c", false },
        { "c: Bool", "", "not c", "", "c", true },
        { "c: Bool", "", "c", "", "not not c", false },
        { "n: Int, m: Int", "", "n < m", "", "not (n < m)", true },
        { "n: Int, m: Int", "", "n < m", "", "not (m < n)", false },
        { "n: Int", "val c = n > 2", "c", "", "not c", true },
        { "c: Bool, d: Bool", "", "c", "", "not d", false },
        { "c: Bool, d: Bool", "", "c and d", "", "not (c and d)", true },
        { "c: Bool, d: Bool", "", "c and d", "", "not c", true },
        { "c: Bool, d: Bool", "", "c or d", "", "not c", false },
        { "c: Bool, d: Bool", "", "c", "", "not (c or d)", true },
        /* released on both sides, or once more on the way */
        { "c: Bool", "", "c", "if not c { free a }", "not c", false },
        { "c: Bool, d: Bool", "", "c", "if d { free a }", "not c", false },
        { "c: Bool, d: Bool", "", "c", "if c and d { println(\"on\") }", "not c", true },
        /* a new object on the path that released */
        { "c: Bool", "", "c", "if c { a = heap P(3) }", "not c", true },
        { "c: Bool", "", "c", "if c { a = heap P(3) }", "c", true },
        { "c: Bool, d: Bool", "", "c", "if d { a = heap P(3) }", "c", false },
        /* what can change between the tests */
        { "", "var c = turn()", "c", "c = not c", "not c", false },
        { "", "var c = turn()", "c", "flip(c)", "not c", false },
        { "", "var c = turn()", "c", "val g = func() { c = not c }\n g()", "not c", false },
        { "var c: Bool", "", "c", "c = not c", "not c", false },
        { "", "", "turn()", "", "not turn()", false },
        { "xs: [Bool]", "", "xs[0]", "", "not xs[0]", false },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char src[4096];
        snprintf(src, sizeof(src),
                 "object P { val hp: Int }\n"
                 "func turn() -> Bool { return true }\n"
                 "func flip(var x: Bool) { x = not x }\n"
                 "func f(%s) {\n %s\n var a = heap P(1)\n if %s { free a }\n %s\n"
                 " if %s { println(\"{a.hp}\")\n free a }\n}\n",
                 cases[i].params, cases[i].before, cases[i].cond, cases[i].between, cases[i].test);
        Iron_BorrowFunc *f = find(analyze(src), "f");
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags.error_count, src);
        TEST_ASSERT_EQUAL_INT_MESSAGE(cases[i].ok ? IRON_BORROW_STAMP_VERIFIED
                                                  : IRON_BORROW_STAMP_UNVERIFIED, f->stamp, src);
        tearDown();
        setUp();
    }
}

/* What the state may hold of the conditions is bounded; past the bound the
 * answer is the one of a plain join. So is the number of conditions. */
void test_release_conditions_past_their_bound_are_not_followed(void) {
    static const struct { int vars, conds; bool ok; } cases[] = {
        { 4, 8, true }, { 4, 9, false }, { 3000, 8, true }, { 5000, 8, false },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char *src = malloc(1024 * 1024);
        TEST_ASSERT_NOT_NULL(src);
        int at = snprintf(src, 4096, "object P { val hp: Int }\nfunc f(n: Int) {\n val a = heap P(1)\n");
        for (int v = 0; v < cases[i].vars; v++) at += snprintf(src + at, 64, " val v%d = 1\n", v);
        for (int k = 1; k < cases[i].conds; k++)
            at += snprintf(src + at, 128, " if n > %d { println(\"a\") }\n if n > %d { println(\"b\") }\n", k, k);
        snprintf(src + at, 512, " if n < 0 { free a }\n if not (n < 0) { free a }\n}\n");
        Iron_BorrowFunc *f = find(analyze(src), "f");
        TEST_ASSERT_EQUAL_INT_MESSAGE(cases[i].ok ? IRON_BORROW_STAMP_VERIFIED
                                                  : IRON_BORROW_STAMP_UNVERIFIED, f->stamp,
                                      cases[i].vars > 4 ? "many bindings" : src);
        free(src);
        tearDown();
        setUp();
    }
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_release_and_use_under_the_conditions_of_a_path);
    RUN_TEST(test_release_conditions_past_their_bound_are_not_followed);
    RUN_TEST(test_consuming_summary);
    RUN_TEST(test_definitely_empty_list_warning);
    RUN_TEST(test_possibly_refilled_lists_do_not_warn);
    RUN_TEST(test_empty_list_warning_off);
    RUN_TEST(test_negated_literal_skips_use_of_awaited_handle);
    RUN_TEST(test_read_of_list_after_await_in_worker);
    RUN_TEST(test_handle_used_after_await);
    RUN_TEST(test_handle_used_after_take);
    RUN_TEST(test_handle_awaited_on_one_path);
    RUN_TEST(test_handle_uses_that_are_fine);
    RUN_TEST(test_handle_diagnostic_points_at_the_await);
    RUN_TEST(test_second_await_stays_e0325);
    RUN_TEST(test_user_len_between_awaits);
    RUN_TEST(test_await_index_outlives_a_shadow);
    RUN_TEST(test_deferred_await_reads_the_index_on_each_exit);
    RUN_TEST(test_await_index_passed_by_value_or_writeback);
    RUN_TEST(test_await_origin_across_loop_visits);
    RUN_TEST(test_list_take_and_leak_do_not_consume);
    RUN_TEST(test_free_after_the_task_was_awaited);
    RUN_TEST(test_free_while_the_task_may_run);
    RUN_TEST(test_handle_in_a_field_or_an_element);
    RUN_TEST(test_handle_in_an_element_with_a_computed_index);
    RUN_TEST(test_lambda_a_callee_keeps);
    return UNITY_END();
}
