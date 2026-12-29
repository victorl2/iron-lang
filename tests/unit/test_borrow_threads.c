/* test_borrow_threads.c — B7, what may cross a thread boundary (#967).
 * Channels, locks and atomics need the standard library and are covered by
 * tests/compile_fail/borrow/thread_*.iron and the accepting fixture. */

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
    "object Config {\n"                                                      \
    "    val limit: Int\n"                                                   \
    "}\n"                                                                    \
    "object Wrapper {\n"                                                     \
    "    val config: shared Config\n"                                            \
    "}\n"                                                                    \
    "object Holder {\n"                                                      \
    "    val p: *P\n"                                                        \
    "}\n"                                                                    \
    "object Nested {\n"                                                      \
    "    val inner: P\n"                                                     \
    "}\n"                                                                    \
    "var level = 0\n"                                                        \
    "val fixed = 4\n"                                                        \
    "var seeded = 9\n"                                                       \
    "func set_level(n: Int) {\n"                                             \
    "    level = n\n"                                                        \
    "}\n"                                                                    \
    "func get_level() -> Int {\n"                                            \
    "    return level\n"                                                     \
    "}\n"                                                                    \
    "func level_twice() -> Int {\n"                                          \
    "    return get_level() * 2\n"                                           \
    "}\n"                                                                    \
    "func get_seeded() -> Int {\n"                                           \
    "    return seeded + fixed\n"                                            \
    "}\n"                                                                    \
    "func raise() {\n"                                                       \
    "    set_level(7)\n"                                                     \
    "}\n"

/* What only the standard library may declare (#1132) goes in a section
 * of the source registered as a prepended stdlib file. */
#define RUNTIME_FILE "stdlib/runtime.iron"
#define RUNTIME_SECTION "-- @file: " RUNTIME_FILE "\n"
#define MAIN_SECTION "-- @file: src/main.iron\n"

static Iron_BorrowResult *analyze(const char *src) {
    bool sections = strstr(src, RUNTIME_SECTION) != NULL;
    if (sections) {
        iron_stdlib_origin_add(RUNTIME_FILE);
        iron_file_markers_set_test_mode(true);
    }
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), "src/main.iron",
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL, 0);
    if (sections) iron_file_markers_set_test_mode(false);
    TEST_ASSERT_NOT_NULL(r.borrow);
    return r.borrow;
}

static Iron_BorrowFunc *find(Iron_BorrowResult *res, const char *name) {
    for (int i = 0; i < res->count; i++)
        if (strcmp(res->funcs[i].name, name) == 0) return &res->funcs[i];
    TEST_FAIL_MESSAGE(name);
    return NULL;
}

static int count_code(Iron_DiagLevel level, int code) {
    int n = 0;
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].level == level && diags.items[i].code == code) n++;
    return n;
}

/* The function `f` of `body` (after TYPES) breaks B7 with this message. */
static Iron_BorrowFunc *expect_b7(const char *body, int code, const char *message) {
    char src[4096];
    snprintf(src, sizeof(src), "%s%s", TYPES, body);
    Iron_BorrowResult *res = analyze(src);
    Iron_BorrowFunc *f = find(res, "f");
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_BORROW_STAMP_UNVERIFIED, f->stamp, body);
    TEST_ASSERT_EQUAL_INT(code, f->reason_code);
    TEST_ASSERT_EQUAL_STRING(message, f->reason_message);
    TEST_ASSERT_EQUAL_INT(1, f->violations);
    return f;
}

static void expect_verified(const char *body) {
    char src[4096];
    snprintf(src, sizeof(src), "%s%s", TYPES, body);
    Iron_BorrowResult *res = analyze(src);
    Iron_BorrowFunc *f = find(res, "f");
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].level == IRON_DIAG_ERROR) TEST_FAIL_MESSAGE(diags.items[i].message);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(NULL, f->reason_message, body);
    TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_BORROW_STAMP_VERIFIED, f->stamp, body);
}

/* ── Captures ────────────────────────────────────────────────────────────── */

void test_pointer_captured_by_a_task_that_is_not_awaited(void) {
    expect_b7("func f() {\n"
              "    val x = P(9)\n"
              "    val p: *P = x\n"
              "    spawn(\"t\") {\n"
              "        return p.hp\n"
              "    }\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` captures `p`, which cannot cross threads: it is a checked pointer "
              "(`*P`)");
}

void test_read_only_pointer_is_fine_when_the_task_is_awaited(void) {
    expect_verified("func f() -> Int {\n"
                    "    val x = P(9)\n"
                    "    val p: *P = x\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return p.hp\n"
                    "    }\n"
                    "    return await t\n"
                    "}\n");
}

/* The turns of a parallel `for` run beside each other: the loop is waited
 * for, and is still no task that is over before its starter goes on
 * (#2329). */
void test_pointer_captured_by_a_parallel_for(void) {
    expect_b7("func f() -> Int {\n"
              "    val x = P(9)\n"
              "    val p: *P = x\n"
              "    for i in range(4) parallel {\n"
              "        val seen = p.hp + i\n"
              "    }\n"
              "    return x.hp\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "the parallel `for` captures `p`, which cannot cross threads: it is a checked "
              "pointer (`*P`)");
}

void test_pointer_of_the_turn_is_the_turn_s_own(void) {
    expect_verified("func f() -> Int {\n"
                    "    val x = P(9)\n"
                    "    val p: *P = x\n"
                    "    val before = p.hp\n"
                    "    for i in range(4) parallel {\n"
                    "        val mine = P(i)\n"
                    "        val q: *P = mine\n"
                    "        val seen = q.hp + before\n"
                    "    }\n"
                    "    return p.hp\n"
                    "}\n");
}

void test_await_in_a_branch_is_not_a_sure_await(void) {
    expect_b7("func f(wait: Bool) -> Int {\n"
              "    val x = P(9)\n"
              "    val p: *P = x\n"
              "    val t = spawn(\"t\") {\n"
              "        return p.hp\n"
              "    }\n"
              "    if wait {\n"
              "        return await t\n"
              "    }\n"
              "    return 0\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` captures `p`, which cannot cross threads: it is a checked pointer "
              "(`*P`)");
}

/* ── A value lent under one name and written under another (#3494) ────────── */

void test_owner_writes_what_a_task_reads_through_a_pointer(void) {
    expect_b7("func f() {\n"
              "    var x = P(9)\n"
              "    val p: *P = x\n"
              "    val t = spawn(\"t\") {\n"
              "        return p.hp\n"
              "    }\n"
              "    x.hp = 4\n"
              "    await t\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "`x` is written while task `t`, which reads it as `p`, may be running");
}

void test_owner_writes_after_the_await_or_another_object(void) {
    expect_verified("func f() {\n"
                    "    var x = P(9)\n"
                    "    var y = P(1)\n"
                    "    val p: *P = x\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return p.hp\n"
                    "    }\n"
                    "    y.hp = 4\n"
                    "    await t\n"
                    "    x.hp = 4\n"
                    "}\n");
}

/* Nothing in `work` is wrong for other arguments: the call is. */
void test_a_call_that_makes_two_names_one_value(void) {
    expect_b7("var shown = P(3)\n"
              "func work(var q: P) {\n"
              "    val t = spawn(\"t\") {\n"
              "        return q.hp\n"
              "    }\n"
              "    shown.hp = 4\n"
              "    await t\n"
              "}\n"
              "func f() {\n"
              "    work(shown)\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "`q` and `shown` are one value in this call (`shown`): task `t` of `work` reads the one "
              "while the code beside it writes the other");
}

void test_a_call_that_gives_two_values(void) {
    expect_verified("var shown = P(3)\n"
                    "func work(var q: P) {\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return q.hp\n"
                    "    }\n"
                    "    shown.hp = 4\n"
                    "    await t\n"
                    "}\n"
                    "func f() {\n"
                    "    var x = P(9)\n"
                    "    work(x)\n"
                    "}\n");
}

void test_pointer_inside_a_captured_object(void) {
    expect_b7("func f() {\n"
              "    val x = P(9)\n"
              "    val h = Holder(x)\n"
              "    spawn(\"t\") {\n"
              "        return h.p.hp\n"
              "    }\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` captures `h`, which cannot cross threads: its field `p` is a checked "
              "pointer (`*P`)");
}

void test_plain_object_is_copied_into_the_task(void) {
    expect_verified("func f() -> Int {\n"
                    "    val x = P(9)\n"
                    "    val n = Nested(x)\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return x.hp + n.inner.hp\n"
                    "    }\n"
                    "    return await t\n"
                    "}\n");
}

/* ── rc handles ──────────────────────────────────────────────────────────── */

void test_rc_object_used_by_both_threads(void) {
    Iron_BorrowFunc *f = expect_b7(
        "func f() -> Int {\n"
        "    val c = shared P(1)\n"
        "    val t = spawn(\"t\") {\n"
        "        return c.hp\n"
        "    }\n"
        "    c.hp = 5\n"
        "    return await t\n"
        "}\n",
        IRON_ERR_BORROW_NOT_SENDABLE,
        "task `t` captures `c`, which cannot cross threads: it is a `shared` handle to a value "
        "both can write (`shared P`)");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_DIAG_ERROR, IRON_ERR_BORROW_NOT_SENDABLE) +
                                 (f->enforcement.mode == IRON_BORROW_OFF ? 1 : 0));
}

void test_rc_object_left_to_the_task_until_the_await(void) {
    expect_verified("func f() -> Int {\n"
                    "    val c = shared P(1)\n"
                    "    val t = spawn(\"t\") {\n"
                    "        c.hp = 5\n"
                    "        return 0\n"
                    "    }\n"
                    "    await t\n"
                    "    return c.hp\n"
                    "}\n");
}

void test_rc_object_used_after_a_task_that_is_not_awaited(void) {
    expect_b7("func f() -> Int {\n"
              "    val c = shared P(1)\n"
              "    spawn(\"t\") {\n"
              "        c.hp = 5\n"
              "        return 0\n"
              "    }\n"
              "    return c.hp\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` captures `c`, which cannot cross threads: it is a `shared` handle to a "
              "value both can write (`shared P`)");
}

void test_rc_object_nobody_can_write_is_shared(void) {
    expect_verified("func f() -> Int {\n"
                    "    val c = shared Config(3)\n"
                    "    val w = Wrapper(c)\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return c.limit + w.config.limit\n"
                    "    }\n"
                    "    return c.limit + w.config.limit + await t\n"
                    "}\n");
}

/* ── Captured `var`s ─────────────────────────────────────────────────────── */

void test_var_written_by_the_task_and_read_before_the_await(void) {
    expect_b7("func f() -> Int {\n"
              "    var n = 0\n"
              "    val t = spawn(\"t\") {\n"
              "        n = 7\n"
              "        return 1\n"
              "    }\n"
              "    val seen = n\n"
              "    await t\n"
              "    return seen\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` writes the `var` `n` while the code that started it may use it");
}

void test_var_written_by_the_task_and_read_after_the_await(void) {
    expect_verified("func f() -> Int {\n"
                    "    var n = 0\n"
                    "    val t = spawn(\"t\") {\n"
                    "        n = 7\n"
                    "        return 1\n"
                    "    }\n"
                    "    await t\n"
                    "    return n\n"
                    "}\n");
}

/* A method that may change a captured `var` object writes it (#1829). */
#define CELL                                                                 \
    "object Cell {\n"                                                        \
    "    var v: Int\n"                                                       \
    "    init() {\n"                                                         \
    "        self.v = 0\n"                                                   \
    "    }\n"                                                                \
    "    func bump() {\n"                                                    \
    "        self.v += 1\n"                                                  \
    "    }\n"                                                                \
    "    readonly func peek() -> Int {\n"                                    \
    "        return self.v\n"                                                \
    "    }\n"                                                                \
    "}\n"

void test_var_object_written_through_a_method_by_the_task(void) {
    expect_b7(CELL
              "func f() -> Int {\n"
              "    var c = Cell()\n"
              "    val t = spawn(\"t\") {\n"
              "        c.bump()\n"
              "        return 1\n"
              "    }\n"
              "    val seen = c.peek()\n"
              "    await t\n"
              "    return seen\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` writes the `var` `c` while the code that started it may use it");
}

void test_var_object_written_through_a_method_named_by_its_type(void) {
    expect_b7(CELL
              "func f() -> Int {\n"
              "    var c = Cell()\n"
              "    val t = spawn(\"t\") {\n"
              "        return c.peek()\n"
              "    }\n"
              "    Cell.bump(c)\n"
              "    return await t\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "`c` is written while task `t`, which reads it, may be running");
}

void test_var_object_read_through_readonly_methods_on_both_sides(void) {
    expect_verified(CELL
                    "func f() -> Int {\n"
                    "    var c = Cell()\n"
                    "    c.bump()\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return c.peek() + Cell.peek(c)\n"
                    "    }\n"
                    "    val seen = c.peek()\n"
                    "    val n = await t\n"
                    "    c.bump()\n"
                    "    return seen + n\n"
                    "}\n");
}

/* A place in an object reached through a handle is written however deep
 * it is and however it is written (#2168). */
#define PLACES                                                               \
    "object Part {\n"                                                        \
    "    var k: Int\n"                                                       \
    "    init() {\n"                                                         \
    "        self.k = 0\n"                                                   \
    "    }\n"                                                                \
    "    func bump() {\n"                                                    \
    "        self.k += 1\n"                                                  \
    "    }\n"                                                                \
    "    readonly func peek() -> Int {\n"                                    \
    "        return self.k\n"                                                \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "object Slot {\n"                                                        \
    "    var v: Int\n"                                                       \
    "    var part: Part\n"                                                   \
    "    var items: [Int]\n"                                                 \
    "    init() {\n"                                                         \
    "        self.v = 0\n"                                                   \
    "        self.part = Part()\n"                                           \
    "        self.items = [1, 2]\n"                                          \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "object Keeper {\n"                                                      \
    "    val s: shared Slot\n"                                               \
    "    init(s: shared Slot) {\n"                                           \
    "        self.s = s\n"                                                   \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func set7(var n: Int) {\n"                                              \
    "    n = 7\n"                                                            \
    "}\n"                                                                    \
    "func reset(s: shared Slot) {\n"                                         \
    "    set7(s.v)\n"                                                        \
    "}\n"                                                                    \
    "func total(s: shared Slot) -> Int {\n"                                  \
    "    return s.v + s.part.k + s.items[0] + s.part.peek()\n"               \
    "}\n"

#define FIELD_READER(write)                                                  \
    PLACES                                                                   \
    "func f() -> Int {\n"                                                    \
    "    val slot = shared Slot()\n"                                         \
    "    val keeper = shared Keeper(slot)\n"                                 \
    "    var mine = Keeper(slot)\n"                                          \
    "    val t = spawn(\"t\") {\n"                                           \
    "        return keeper.s.v + keeper.s.part.k + keeper.s.items[0]\n"      \
    "    }\n"                                                                \
    "    " write "\n"                                                        \
    "    return await t\n"                                                   \
    "}\n"

#define FIELD_WRITER(write)                                                  \
    PLACES                                                                   \
    "func f() -> Int {\n"                                                    \
    "    val slot = shared Slot()\n"                                         \
    "    val keeper = shared Keeper(slot)\n"                                 \
    "    var mine = Keeper(slot)\n"                                          \
    "    val t = spawn(\"t\") {\n"                                           \
    "        " write "\n"                                                    \
    "        return 0\n"                                                     \
    "    }\n"                                                                \
    "    val seen = mine.s.v + mine.s.part.k + mine.s.items[0]\n"            \
    "    return seen + await t\n"                                            \
    "}\n"

#define THROUGH_A_FIELD                                                      \
    "task `t` reaches a `shared Slot` through a field, so the checker cannot tell it from the " \
    "`Slot` used here while the task may run"

void test_place_in_an_object_written_beside_a_task_that_reads_it(void) {
    static const char *const writes[] = {
        FIELD_READER("set7(mine.s.v)"),          FIELD_READER("set7(mine.s.part.k)"),
        FIELD_READER("set7(mine.s.items[0])"),   FIELD_READER("mine.s.part.k = 7"),
        FIELD_READER("mine.s.items[0] = 7"),     FIELD_READER("mine.s.part.k += 1"),
        FIELD_READER("mine.s.part.bump()"),      FIELD_READER("Part.bump(mine.s.part)"),
        FIELD_READER("mine.s.items.push(3)"),    FIELD_READER("reset(mine.s)"),
    };
    for (size_t i = 0; i < sizeof(writes) / sizeof(writes[0]); i++) {
        tearDown();
        setUp();
        expect_b7(writes[i], IRON_ERR_BORROW_NOT_SENDABLE, THROUGH_A_FIELD);
    }
}

void test_place_in_an_object_written_by_a_task_beside_a_read(void) {
    static const char *const writes[] = {
        FIELD_WRITER("set7(keeper.s.v)"),        FIELD_WRITER("set7(keeper.s.part.k)"),
        FIELD_WRITER("set7(keeper.s.items[0])"), FIELD_WRITER("keeper.s.part.k = 7"),
        FIELD_WRITER("keeper.s.items[0] = 7"),   FIELD_WRITER("keeper.s.part.bump()"),
        FIELD_WRITER("Part.bump(keeper.s.part)"), FIELD_WRITER("keeper.s.items.push(3)"),
        FIELD_WRITER("reset(keeper.s)"),
    };
    for (size_t i = 0; i < sizeof(writes) / sizeof(writes[0]); i++) {
        tearDown();
        setUp();
        expect_b7(writes[i], IRON_ERR_BORROW_NOT_SENDABLE, THROUGH_A_FIELD);
    }
}

void test_place_in_an_object_only_read_on_both_sides(void) {
    expect_verified(FIELD_READER("val seen = mine.s.part.k + mine.s.items[0] + mine.s.part.peek() + "
                                 "total(mine.s) + mine.s.items.len()"));
}

void test_part_method_through_a_second_binding_of_a_captured_handle(void) {
    expect_b7(PLACES
              "func f() -> Int {\n"
              "    val slot = shared Slot()\n"
              "    val alias = slot\n"
              "    val t = spawn(\"t\") {\n"
              "        return slot.v\n"
              "    }\n"
              "    alias.part.bump()\n"
              "    return await t\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` captures `slot`, which cannot cross threads: it is a `shared` handle to a "
              "value both can write (`shared Slot`)");
    tearDown();
    setUp();
    expect_b7(PLACES
              "func f() {\n"
              "    val slot = shared Slot()\n"
              "    for i in range(2) {\n"
              "        spawn(\"t\") {\n"
              "            Part.bump(slot.part)\n"
              "            return 0\n"
              "        }\n"
              "    }\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` captures `slot`, which cannot cross threads: it is a `shared` handle to a "
              "value both can write (`shared Slot`)");
}

#define METER(tier)                                                          \
    "interface Meter {\n"                                                    \
    "    func level() -> Int\n"                                              \
    "}\n"                                                                    \
    "object Tally impl Meter {\n"                                            \
    "    var n: Int\n"                                                       \
    "    init() {\n"                                                         \
    "        self.n = 0\n"                                                   \
    "    }\n"                                                                \
    "    " tier "func level() -> Int {\n"                                    \
    "        return self.n\n"                                                \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "func f() -> Int {\n"                                                    \
    "    var m: Meter = Tally()\n"                                           \
    "    val t = spawn(\"t\") {\n"                                           \
    "        return m.level()\n"                                             \
    "    }\n"                                                                \
    "    val seen = m.level()\n"                                             \
    "    return seen + await t\n"                                            \
    "}\n"

/* An interface method with no tier changes its receiver when some
 * implementation is neither `readonly` nor `pure`, as for E0235. */
void test_interface_method_with_no_tier_follows_its_implementations(void) {
    expect_verified(METER("readonly "));
    expect_b7(METER(""), IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` writes the `var` `m` while the code that started it may use it");
}

void test_var_written_by_the_parent_while_the_task_reads_it(void) {
    expect_b7("func f() -> Int {\n"
              "    var n = 0\n"
              "    val t = spawn(\"t\") {\n"
              "        return n + 1\n"
              "    }\n"
              "    n = 5\n"
              "    return await t\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "`n` is written while task `t`, which reads it, may be running");
}

void test_var_written_on_every_turn_of_a_loop_that_spawns(void) {
    expect_b7("func f() {\n"
              "    var w = 0\n"
              "    while w < 3 {\n"
              "        w += 1\n"
              "        spawn(\"bg\") {\n"
              "            return w\n"
              "        }\n"
              "    }\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "`w` is written while task `bg`, which reads it, may be running");
}

void test_var_declared_in_the_loop_is_one_per_turn(void) {
    expect_verified("func f() {\n"
                    "    for i in range(3) {\n"
                    "        var w = i\n"
                    "        w += 1\n"
                    "        spawn(\"bg\") {\n"
                    "            return w\n"
                    "        }\n"
                    "    }\n"
                    "}\n");
}

/* W0604 is the same finding as a warning: an enforced function gets the
 * error in its place, any other keeps the warning. */
void test_enforced_function_gets_the_error_in_place_of_the_warning(void) {
    const char *body = "func f() -> Int {\n"
                       "    var n = 0\n"
                       "    val t = spawn(\"t\") {\n"
                       "        n = 7\n"
                       "        return 1\n"
                       "    }\n"
                       "    val seen = n\n"
                       "    await t\n"
                       "    return seen\n"
                       "}\n";
    char src[4096];
    snprintf(src, sizeof(src), "%s%s", TYPES, body);
    analyze(src);
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_DIAG_ERROR, IRON_ERR_BORROW_NOT_SENDABLE));
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_DIAG_WARNING, IRON_WARN_SPAWN_DATA_RACE));

    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();
    snprintf(src, sizeof(src), "%s//iron:borrow\n%s", TYPES, body);
    analyze(src);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_DIAG_ERROR, IRON_ERR_BORROW_NOT_SENDABLE));
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_DIAG_WARNING, IRON_WARN_SPAWN_DATA_RACE));
}

/* ── Globals ─────────────────────────────────────────────────────────────── */

void test_task_writes_a_global(void) {
    expect_b7("func f() {\n"
              "    val t = spawn(\"t\") {\n"
              "        seeded = seeded + 1\n"
              "        return 0\n"
              "    }\n"
              "    await t\n"
              "}\n",
              IRON_ERR_BORROW_GLOBAL_RACE, "task `t` writes the global `seeded` without a lock");
}

void test_task_reads_a_global_another_function_writes(void) {
    Iron_BorrowFunc *f = expect_b7(
        "func f() -> Int {\n"
        "    val t = spawn(\"t\") {\n"
        "        return level\n"
        "    }\n"
        "    return await t\n"
        "}\n",
        IRON_ERR_BORROW_GLOBAL_RACE,
        "task `t` reads the global `level`, which is written without a lock");
    TEST_ASSERT_TRUE(f->reason_span.line > 0);
}

void test_task_reads_globals_nobody_writes_after_initialization(void) {
    expect_verified("func f() -> Int {\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return fixed + seeded\n"
                    "    }\n"
                    "    return await t\n"
                    "}\n");
}

void test_global_used_outside_a_task_is_not_this_rule(void) {
    expect_verified("func f() -> Int {\n"
                    "    level = level + 1\n"
                    "    return level\n"
                    "}\n");
}

void test_parallel_for_reads_a_written_global(void) {
    expect_b7("func f() {\n"
              "    for i in range(4) parallel {\n"
              "        val seen = level + i\n"
              "    }\n"
              "}\n",
              IRON_ERR_BORROW_GLOBAL_RACE,
              "the parallel `for` reads the global `level`, which is written without a lock");
}

/* ── Globals through calls ───────────────────────────────────────────────── */

void test_task_calls_a_function_that_writes_a_global(void) {
    Iron_BorrowFunc *f = expect_b7(
        "func f() {\n"
        "    val t = spawn(\"t\") {\n"
        "        raise()\n"
        "        return 0\n"
        "    }\n"
        "    await t\n"
        "}\n",
        IRON_ERR_BORROW_GLOBAL_RACE,
        "task `t` calls `raise`, which writes the global `level` (in `set_level`) without a "
        "lock");
    TEST_ASSERT_TRUE(f->reason_span.line > 0);
}

void test_task_calls_a_function_whose_callee_assigns_a_field_of_a_global(void) {
    expect_b7(
        "object Tally {\n    var n: Int\n    init(n: Int) {\n        self.n = n\n    }\n    func bump() {\n        self.n = self.n + 1\n    }\n}\n"
        "var tally = Tally(0)\n"
        "func tick() {\n    tally.bump()\n}\n"
        "func f() {\n"
        "    val t = spawn(\"w\") {\n        tick()\n        return 0\n    }\n"
        "    tick()\n"
        "    await t\n"
        "}\n",
        IRON_ERR_BORROW_GLOBAL_RACE,
        "task `w` calls `tick`, which writes the global `tally` without a lock");
    /* A counter of its own is nobody else's. */
    expect_verified(
        "object Tally {\n    var n: Int\n    init(n: Int) {\n        self.n = n\n    }\n    func bump() {\n        self.n = self.n + 1\n    }\n}\n"
        "func tick() -> Int {\n    var mine = Tally(0)\n    mine.bump()\n    return mine.n\n}\n"
        "func f() {\n"
        "    val t = spawn(\"w\") {\n        return tick()\n    }\n"
        "    val n = tick()\n"
        "    await t\n"
        "}\n");
}

void test_task_calls_a_function_that_reads_a_written_global(void) {
    expect_b7("func f() -> Int {\n"
              "    val t = spawn(\"t\") {\n"
              "        return level_twice()\n"
              "    }\n"
              "    return await t\n"
              "}\n",
              IRON_ERR_BORROW_GLOBAL_RACE,
              "task `t` calls `level_twice`, which reads the global `level` (in `get_level`), "
              "which is written without a lock");
}

void test_task_calls_the_function_that_reads_it_itself(void) {
    expect_b7("func f() -> Int {\n"
              "    val t = spawn(\"t\") {\n"
              "        return get_level()\n"
              "    }\n"
              "    return await t\n"
              "}\n",
              IRON_ERR_BORROW_GLOBAL_RACE,
              "task `t` calls `get_level`, which reads the global `level`, which is written "
              "without a lock");
}

void test_task_calls_a_reader_of_globals_nobody_writes(void) {
    expect_verified("func f() -> Int {\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return get_seeded()\n"
                    "    }\n"
                    "    return await t\n"
                    "}\n");
}

void test_one_report_for_a_global_read_twice_through_calls(void) {
    Iron_BorrowFunc *f = expect_b7(
        "func f() -> Int {\n"
        "    val t = spawn(\"t\") {\n"
        "        return get_level() + level_twice() + level\n"
        "    }\n"
        "    return await t\n"
        "}\n",
        IRON_ERR_BORROW_GLOBAL_RACE,
        "task `t` calls `get_level`, which reads the global `level`, which is written "
        "without a lock");
    TEST_ASSERT_EQUAL_INT(1, f->violations);
}

void test_calls_outside_a_task_are_not_this_rule(void) {
    expect_verified("func f() -> Int {\n"
                    "    raise()\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return fixed\n"
                    "    }\n"
                    "    return level_twice() + await t\n"
                    "}\n");
}

/* ── A function that must run on the main thread ─────────────────────────── */

#define PAINT RUNTIME_SECTION \
              "//iron:summary main-thread\n" \
              "pub extern func paint(n: Int)\n" \
              MAIN_SECTION \
              "//iron:noborrow\n" \
              "func dab(n: Int) {\n" \
              "    paint(n)\n" \
              "}\n" \
              "func frame() {\n" \
              "    dab(1)\n" \
              "}\n"

void test_task_calls_a_main_thread_function(void) {
    expect_b7(PAINT
              "func f() -> Int {\n"
              "    val t = spawn(\"t\") {\n"
              "        dab(1)\n"
              "        dab(2)\n"
              "        return 0\n"
              "    }\n"
              "    return await t\n"
              "}\n",
              IRON_ERR_BORROW_GLOBAL_RACE,
              "task `t` calls `dab`, which must run on the main thread (it calls `paint`)");
}

void test_task_calls_what_calls_a_main_thread_function(void) {
    expect_b7(PAINT
              "func f() {\n"
              "    for i in range(4) parallel {\n"
              "        frame()\n"
              "    }\n"
              "}\n",
              IRON_ERR_BORROW_GLOBAL_RACE,
              "the parallel `for` calls `frame`, which must run on the main thread (it calls "
              "`paint`)");
}

void test_main_thread_calls_beside_a_task_are_fine(void) {
    expect_verified(PAINT
                    "func f() -> Int {\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return 7\n"
                    "    }\n"
                    "    frame()\n"
                    "    dab(await t)\n"
                    "    return 0\n"
                    "}\n");
}

void test_a_lambda_the_task_builds_is_not_a_call_by_the_task(void) {
    expect_verified(PAINT
                    "func f() {\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return func() {\n"
                    "            dab(1)\n"
                    "        }\n"
                    "    }\n"
                    "    val draw = await t\n"
                    "    draw()\n"
                    "}\n");
}

/* A summary that writes globals it does not name: only a declaration can
 * say so, and the task may not call it. */
void test_task_calls_a_function_that_writes_unnamed_globals(void) {
    expect_b7(RUNTIME_SECTION
              "//iron:summary globals(w)\n"
              "pub func reseed(n: Int) {}\n"
              MAIN_SECTION
              "func f() -> Int {\n"
              "    val t = spawn(\"seeder\") {\n"
              "        reseed(7)\n"
              "        return 0\n"
              "    }\n"
              "    return await t\n"
              "}\n",
              IRON_ERR_BORROW_GLOBAL_RACE,
              "task `seeder` calls `reseed`, which writes mutable globals without a lock");
}

/* ── A function value the task can see (#1763) ───────────────────────────── */

#define TALLY                                                                \
    "var tally: Int = 0\n"                                                   \
    "var still: Int = 0\n"                                                   \
    "func bump() {\n"                                                        \
    "    tally = tally + 1\n"                                                \
    "}\n"                                                                    \
    "func idle() -> Int {\n"                                                 \
    "    return still\n"                                                     \
    "}\n"                                                                    \
    "func run(g: func() -> Void) {\n"                                        \
    "    g()\n"                                                              \
    "}\n"

#define BUMPED "task `t` calls `bump`, which writes the global `tally` without a lock"

void test_task_runs_a_function_through_a_value(void) {
    static const char *const bodies[] = {
        /* bound in the task and called */
        "func f() -> Int {\n    val t = spawn(\"t\") {\n        val g = bump\n        g()\n        return 0\n    }\n    return await t\n}\n",
        /* given by name */
        "func f() -> Int {\n    val t = spawn(\"t\") {\n        run(bump)\n        return 0\n    }\n    return await t\n}\n",
        /* bound before the task */
        "func f() -> Int {\n    val g = bump\n    val t = spawn(\"t\") {\n        g()\n        return 0\n    }\n    return await t\n}\n",
        /* a lambda bound before the task: its body is the task's */
        "func f() -> Int {\n    val g = func() {\n        bump()\n    }\n    val t = spawn(\"t\") {\n        g()\n        return 0\n    }\n    return await t\n}\n",
        /* that lambda given to a callee, and reached through another one */
        "func f() -> Int {\n    val g = func() {\n        bump()\n    }\n    val h = func() {\n        g()\n    }\n    val t = spawn(\"t\") {\n        run(h)\n        return 0\n    }\n    return await t\n}\n",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        char body[4096];
        snprintf(body, sizeof(body), "%s%s", TALLY, bodies[i]);
        expect_b7(body, IRON_ERR_BORROW_GLOBAL_RACE, BUMPED);
    }
}

void test_task_function_value_near_misses(void) {
    static const char *const bodies[] = {
        /* the function touches a global nobody writes */
        "func f() -> Int {\n    val g = idle\n    val l = func() -> Int {\n        return idle()\n    }\n    val t = spawn(\"t\") {\n        val h = idle\n        return g() + h() + l()\n    }\n    return await t\n}\n",
        /* the first thread may call what the task does not name */
        "func f() -> Int {\n    val g = bump\n    val t = spawn(\"t\") {\n        return idle()\n    }\n    g()\n    return await t\n}\n",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        char body[4096];
        snprintf(body, sizeof(body), "%s%s", TALLY, bodies[i]);
        expect_verified(body);
    }
}

/* A main-thread function a task calls through a `val` is called by the
 * task; one it only names may be handed to the main thread, as a lambda
 * the task only builds may. */
void test_main_thread_function_through_a_value(void) {
    expect_b7(PAINT
              "func f() -> Int {\n"
              "    val t = spawn(\"t\") {\n"
              "        val d = dab\n"
              "        d(1)\n"
              "        return 0\n"
              "    }\n"
              "    return await t\n"
              "}\n",
              IRON_ERR_BORROW_GLOBAL_RACE,
              "task `t` calls `dab`, which must run on the main thread (it calls `paint`)");
    expect_verified(PAINT
                    "func f() {\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return dab\n"
                    "    }\n"
                    "    val draw = await t\n"
                    "    draw(1)\n"
                    "}\n");
}

/* ── Another binding of the same handle ──────────────────────────────────── */

void test_rc_object_used_through_another_binding(void) {
    Iron_BorrowFunc *f = expect_b7(
        "func f() -> Int {\n"
        "    val c = shared P(1)\n"
        "    val d = c\n"
        "    val t = spawn(\"t\") {\n"
        "        return c.hp\n"
        "    }\n"
        "    d.hp = 5\n"
        "    return await t\n"
        "}\n",
        IRON_ERR_BORROW_NOT_SENDABLE,
        "task `t` captures `c`, which cannot cross threads: it is a `shared` handle to a value "
        "both can write (`shared P`)");
    TEST_ASSERT_EQUAL_INT(1, f->violations);
}

void test_rc_object_captured_through_the_second_binding(void) {
    expect_b7("func f() -> Int {\n"
              "    val c = shared P(1)\n"
              "    val d = c\n"
              "    val e = d\n"
              "    val t = spawn(\"t\") {\n"
              "        e.hp = 2\n"
              "        return 0\n"
              "    }\n"
              "    val seen = c.hp\n"
              "    await t\n"
              "    return seen\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` captures `e`, which cannot cross threads: it is a `shared` handle to a "
              "value both can write (`shared P`)");
}

void test_a_binding_given_another_handle_is_not_the_same_one(void) {
    expect_verified("func f() -> Int {\n"
                    "    val c = shared P(1)\n"
                    "    var d = c\n"
                    "    d = shared P(2)\n"
                    "    val t = spawn(\"t\") {\n"
                    "        return c.hp\n"
                    "    }\n"
                    "    d.hp = 5\n"
                    "    return await t\n"
                    "}\n");
}

void test_rc_parameter_and_reassigned_task_alias(void) {
    expect_b7("func f(c: shared P) -> Int {\n"
              "    var d = shared P(2)\n"
              "    d = c\n"
              "    val t = spawn(\"t\") { c.hp = 3\n return 0 }\n"
              "    val n = d.hp\n"
              "    return n + await t\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` captures `c`, which cannot cross threads: it is a `shared` handle to a "
              "value both can write (`shared P`)");
    expect_b7("func make(n: Int) -> shared P { return shared P(n) }\n"
              "func f() -> Int {\n"
              "    val c = make(2)\n"
              "    var d = c\n"
              "    val t = spawn(\"t\") { c.hp = 3\n return 0 }\n"
              "    val n = d.hp\n"
              "    await t\n"
              "    d = make(5)\n"
              "    return n + d.hp\n"
              "}\n",
              IRON_ERR_BORROW_NOT_SENDABLE,
              "task `t` captures `c`, which cannot cross threads: it is a `shared` handle to a "
              "value both can write (`shared P`)");
}

void test_the_other_binding_used_after_the_await(void) {
    expect_verified("func f() -> Int {\n"
                    "    val c = shared P(1)\n"
                    "    val d = c\n"
                    "    val t = spawn(\"t\") {\n"
                    "        c.hp = 3\n"
                    "        return 0\n"
                    "    }\n"
                    "    await t\n"
                    "    return d.hp\n"
                    "}\n");
}

void test_deferred_read_and_join_in_interpolation(void) {
    expect_verified(
        "func f() { var n = 0\n"
        " val t = spawn(\"writer\") { n = 7\n return 1 }\n"
        " defer println(\"{n}\")\n println(\"{await t} {n}\")\n}\n");
}

void test_read_in_interpolation_before_join(void) {
    expect_b7(
        "func f() { var n = 0\n"
        " val t = spawn(\"writer\") { n = 7\n return 1 }\n"
        " println(\"{n} {await t}\")\n}\n", IRON_ERR_BORROW_NOT_SENDABLE,
        "task `writer` writes the `var` `n` while the code that started it may use it");
}

void test_global_var_argument_in_task(void) {
    expect_b7(
        "var count = 0\nfunc set_one(var x: Int) { x = 1 }\n"
        "func f() { val t = spawn(\"writer\") { set_one(count)\n return 1 }\n await t\n}\n",
        IRON_ERR_BORROW_GLOBAL_RACE, "task `writer` writes the global `count` without a lock");
}

void test_worker_owns_its_local_channel(void) {
    expect_verified(
        "nocopy object Channel[T] {}\n"
        "func f() -> Int {\n    val t = spawn(\"worker\") {\n"
        "        val c = Channel[*P](1)\n        val x = P(4)\n"
        "        c.send(x)\n        return x.hp\n    }\n    return await t\n}\n");
}

void test_defer_in_inner_block_reads_before_join(void) {
    expect_b7(
        "func f() { var n = 0\n"
        " val t = spawn(\"worker\") { n = 1\n return 1 }\n"
        " { defer println(\"{n}\") }\n await t\n}\n",
        IRON_ERR_BORROW_NOT_SENDABLE,
        "task `worker` writes the `var` `n` while the code that started it may use it");
}

void test_helper_writes_global_through_var_argument(void) {
    Iron_BorrowResult *res = analyze(
        "var counter = 0\nfunc set_one(var value: Int) { value = 1 }\n"
        "func bump() { set_one(counter) }\n"
        "func f() { val t = spawn(\"worker\") { bump()\n return 1 }\n await t\n}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    Iron_BorrowFunc *f = find(res, "f");
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_GLOBAL_RACE, f->reason_code);
    TEST_ASSERT_NOT_NULL(strstr(f->reason_message, "writes the global `counter`"));
}

void test_initializer_writes_global_through_var_argument(void) {
    expect_b7(
        "var counter = 0\nobject Bump { val n: Int\n"
        " init(var value: Int) { value = 1\n self.n = value }\n}\n"
        "func f() { val t = spawn(\"worker\") { val b = Bump(counter)\n return b.n }\n"
        " await t\n}\n",
        IRON_ERR_BORROW_GLOBAL_RACE, "task `worker` writes the global `counter` without a lock");
}

void test_invoked_callback_access_is_after_its_arguments(void) {
    expect_verified(
        "func invoke(cb: func() -> Void, result: Int) { cb() }\n"
        "func f() { var n = 0\n val t = spawn(\"w\") { n = 4\n return 0 }\n"
        " invoke(func() { println(\"{n}\") }, await t)\n}\n");
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_invoked_callback_access_is_after_its_arguments);
    RUN_TEST(test_initializer_writes_global_through_var_argument);
    RUN_TEST(test_helper_writes_global_through_var_argument);
    RUN_TEST(test_defer_in_inner_block_reads_before_join);
    RUN_TEST(test_worker_owns_its_local_channel);
    RUN_TEST(test_global_var_argument_in_task);
    RUN_TEST(test_read_in_interpolation_before_join);
    RUN_TEST(test_deferred_read_and_join_in_interpolation);
    RUN_TEST(test_pointer_captured_by_a_task_that_is_not_awaited);
    RUN_TEST(test_read_only_pointer_is_fine_when_the_task_is_awaited);
    RUN_TEST(test_pointer_captured_by_a_parallel_for);
    RUN_TEST(test_pointer_of_the_turn_is_the_turn_s_own);
    RUN_TEST(test_await_in_a_branch_is_not_a_sure_await);
    RUN_TEST(test_pointer_inside_a_captured_object);
    RUN_TEST(test_plain_object_is_copied_into_the_task);
    RUN_TEST(test_rc_object_used_by_both_threads);
    RUN_TEST(test_rc_object_left_to_the_task_until_the_await);
    RUN_TEST(test_rc_object_used_after_a_task_that_is_not_awaited);
    RUN_TEST(test_rc_object_nobody_can_write_is_shared);
    RUN_TEST(test_var_written_by_the_task_and_read_before_the_await);
    RUN_TEST(test_var_written_by_the_task_and_read_after_the_await);
    RUN_TEST(test_var_written_by_the_parent_while_the_task_reads_it);
    RUN_TEST(test_var_written_on_every_turn_of_a_loop_that_spawns);
    RUN_TEST(test_var_declared_in_the_loop_is_one_per_turn);
    RUN_TEST(test_var_object_written_through_a_method_by_the_task);
    RUN_TEST(test_var_object_written_through_a_method_named_by_its_type);
    RUN_TEST(test_var_object_read_through_readonly_methods_on_both_sides);
    RUN_TEST(test_interface_method_with_no_tier_follows_its_implementations);
    RUN_TEST(test_place_in_an_object_written_beside_a_task_that_reads_it);
    RUN_TEST(test_place_in_an_object_written_by_a_task_beside_a_read);
    RUN_TEST(test_place_in_an_object_only_read_on_both_sides);
    RUN_TEST(test_part_method_through_a_second_binding_of_a_captured_handle);
    RUN_TEST(test_enforced_function_gets_the_error_in_place_of_the_warning);
    RUN_TEST(test_task_writes_a_global);
    RUN_TEST(test_task_reads_a_global_another_function_writes);
    RUN_TEST(test_task_reads_globals_nobody_writes_after_initialization);
    RUN_TEST(test_global_used_outside_a_task_is_not_this_rule);
    RUN_TEST(test_parallel_for_reads_a_written_global);
    RUN_TEST(test_task_calls_a_function_that_writes_a_global);
    RUN_TEST(test_task_calls_a_function_whose_callee_assigns_a_field_of_a_global);
    RUN_TEST(test_task_calls_a_function_that_reads_a_written_global);
    RUN_TEST(test_task_calls_the_function_that_reads_it_itself);
    RUN_TEST(test_task_calls_a_reader_of_globals_nobody_writes);
    RUN_TEST(test_one_report_for_a_global_read_twice_through_calls);
    RUN_TEST(test_calls_outside_a_task_are_not_this_rule);
    RUN_TEST(test_rc_object_used_through_another_binding);
    RUN_TEST(test_task_calls_a_main_thread_function);
    RUN_TEST(test_task_calls_what_calls_a_main_thread_function);
    RUN_TEST(test_main_thread_calls_beside_a_task_are_fine);
    RUN_TEST(test_a_lambda_the_task_builds_is_not_a_call_by_the_task);
    RUN_TEST(test_task_calls_a_function_that_writes_unnamed_globals);
    RUN_TEST(test_task_runs_a_function_through_a_value);
    RUN_TEST(test_task_function_value_near_misses);
    RUN_TEST(test_main_thread_function_through_a_value);
    RUN_TEST(test_rc_object_captured_through_the_second_binding);
    RUN_TEST(test_a_binding_given_another_handle_is_not_the_same_one);
    RUN_TEST(test_rc_parameter_and_reassigned_task_alias);
    RUN_TEST(test_the_other_binding_used_after_the_await);
    RUN_TEST(test_owner_writes_what_a_task_reads_through_a_pointer);
    RUN_TEST(test_owner_writes_after_the_await_or_another_object);
    RUN_TEST(test_a_call_that_makes_two_names_one_value);
    RUN_TEST(test_a_call_that_gives_two_values);
    return UNITY_END();
}
