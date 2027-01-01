/* test_borrow_summary.c — declared function summaries: `//iron:summary`,
 * its validation (E0382), the lookup and the join (#964). */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_summary.h"
#include "hir/stdlib_origin.h"
#include "util/arena.h"
#include "util/strbuf.h"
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

/* `//iron:summary` is accepted only in the standard library and in library
 * stubs (#1132), so the tests of what it means are compiled as a prepended
 * stdlib file: the origin registry, not the name, makes it one. */
#define STDLIB_FILE "src/stdlib/fixture.iron"

static Iron_BorrowResult *analyze(const char *src, const char *filename) {
    if (strcmp(filename, STDLIB_FILE) == 0) iron_stdlib_origin_add(STDLIB_FILE);
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), filename,
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.borrow);
    TEST_ASSERT_NOT_NULL(r.borrow->summaries);
    return r.borrow;
}

static Iron_BorrowFunc *find(Iron_BorrowResult *res, const char *name) {
    for (int i = 0; i < res->count; i++)
        if (strcmp(res->funcs[i].name, name) == 0) return &res->funcs[i];
    TEST_FAIL_MESSAGE(name);
    return NULL;
}

static const Iron_BorrowSummary *summary(Iron_BorrowResult *res, const char *name) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(res->summaries, find(res, name)->decl);
    TEST_ASSERT_NOT_NULL(s);
    return s;
}

static int count_code(int code) {
    int n = 0;
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == code) n++;
    return n;
}

static bool has_message(const char *part) {
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == IRON_ERR_BORROW_SUMMARY && diags.items[i].message &&
            strstr(diags.items[i].message, part))
            return true;
    return false;
}

/* ── Facts a stub carries (format 2) ─────────────────────────────────────── */

void test_call_order_guarded_and_stale_are_read_and_printed(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary stale(a), calls(f: a b), calls(g), globals(guarded)\n"
        "extern func mix(a: *Int, b: *Int, f: threadsafe func() -> Void, g: threadsafe func() -> Void)\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "mix");
    TEST_ASSERT_TRUE(s->params[0].stale);
    TEST_ASSERT_FALSE(s->params[1].stale);
    TEST_ASSERT_TRUE(s->params[2].calls);
    TEST_ASSERT_EQUAL_UINT64(3u, s->params[2].then_uses);
    TEST_ASSERT_TRUE(s->params[3].calls);
    TEST_ASSERT_EQUAL_UINT64(0u, s->params[3].then_uses);
    TEST_ASSERT_TRUE(s->touches_guarded);
    TEST_ASSERT_FALSE(iron_borrow_summary_is_default(s));
    TEST_ASSERT_EQUAL_STRING("stale(a), calls(f: a b), calls(g), globals(guarded)",
                             iron_borrow_summary_text(s, &arena));
}

/* What a function does with handles (#3664): read from a stub's line, and
 * inferred from a body. The two are one text. */
void test_handle_items_are_read_and_printed(void) {
    Iron_BorrowResult *res = analyze(
        "object Cell { var v: Int\n init(v: Int) { self.v = v } }\n"
        "//iron:summary writes-shared(a), hands(a>result), hands(b.part>result), writes-within(b), hands-part(b>a)\n"
        "extern func mix(a: shared Cell, b: [shared Cell]) -> shared Cell\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "mix");
    TEST_ASSERT_EQUAL_UINT8(IRON_BORROW_SHARED_OWN, s->params[0].shared_writes);
    TEST_ASSERT_EQUAL_UINT8(IRON_BORROW_SHARED_WITHIN, s->params[1].shared_writes);
    TEST_ASSERT_EQUAL_UINT64(IRON_BORROW_HANDS_RESULT, s->params[0].hands);
    TEST_ASSERT_EQUAL_UINT64(IRON_BORROW_HANDS_OUT_OF | 1u, s->params[1].hands);
    TEST_ASSERT_EQUAL_STRING("writes-shared(a), hands(a>result), writes-within(b), hands(b.part>result), "
                             "hands-part(b>a)",
                             iron_borrow_summary_text(s, &arena));
}

/* What a function does with tensors behind its parameters and behind globals
 * (#4184, #4196): every word is read back as it is printed. */
void test_tensor_items_are_read_and_printed(void) {
    static const char LINE[] =
        "updates(a), locked(a), locked-writes(a), unlocked(a), unlocked-writes(a), open(a), open-writes(a), runs(a), "
        "adds-gradients(a), gradient(a), gains(a), apart(a), reads-given(a), runs-locked(a), adds-gradients-locked(a), "
        "gradient-locked(a), writes-now(a), uses-now(a), reads-given-each(a), hands-locked(a>result), hands-locked(a>b), "
        "hands-run(a>b), hands-run-locked(a>result), hands-caught(a>b), hands-caught-locked(a>b), beside(a>b), "
        "hands-graph(a>result), keeps-made(a), sends-twice(a), uses-sent(a), writes-sent(a), locks-apart(a), relocks(a), "
        "locks-tangled(a), sends-each(a), gives-run(a), uses-run(a), writes-run(a), put-apart(a), runs-field(a.v), "
        "hands-gives(a>result), hands-gives-graph(a>b), hands-adds(a>b), hands-takes(a>b), "
        "tensors(g: locked-writes runs adds-gradients-locked keeps-made hands-locked>result beside>0 hands-graph>result hands-takes>1 gets>1 "
        "gets-run>0 gets-caught>1), result-gains, result-tangled, result-locks-tangled, result-writes-given, "
        "tensors-move(g>h)";
    char src[4096];
    snprintf(src, sizeof(src),
             "object Cell { var v: Int\n init(v: Int) { self.v = v } }\n"
             "val g = shared Cell(1)\n"
             "val h = shared Cell(2)\n"
             "//iron:summary %s\n"
             "extern func mix(a: shared Cell, b: shared Cell) -> shared Cell\n"
             "func main() {}\n", LINE);
    Iron_BorrowResult *res = analyze(src, STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags.error_count, diags.count ? diags.items[0].message : "");
    const Iron_BorrowSummary *s = summary(res, "mix");
    const char *text = iron_borrow_summary_text(s, &arena);
    for (const char *at = LINE; *at;) {
        /* (the items are those of the line, in an order of their own) */
        int depth = 0;
        size_t n = 0;
        for (; at[n] && (depth || at[n] != ','); n++) depth += at[n] == '(' ? 1 : at[n] == ')' ? -1 : 0;
        TEST_ASSERT_TRUE(n < 200);
        char item[200];
        memcpy(item, at, n);
        item[n] = '\0';
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, item), item);
        at += n + (at[n] ? 2 : 0);
    }
    TEST_ASSERT_EQUAL_size_t(strlen(LINE), strlen(text));
}

/* A pointer into the value of an interface place, and the fields that keep
 * one (#2278): read from a stub's line and printed the same. */
#define SHAPES \
    "object Cell { val v: Int }\n" \
    "interface Shape { func cell() -> *Cell }\n" \
    "object Circle impl Shape { val c: Cell\n func cell() -> *Cell { return self.c } }\n" \
    "func mk(n: Int) -> Shape { return Circle(Cell(n)) }\n"

void test_payload_items_are_read_and_printed(void) {
    Iron_BorrowResult *res = analyze(
        "object Cell { val v: Int }\n"
        "object H { val n: Int }\n"
        "//iron:summary into(h.a>result), into(h.xs[2].b[].c>k.p), into(global g.a>result), reads(h), "
        "reads-late(k.p), passes(k.p), sets(k.q), leaves-stale(k.q), shares(k.q), takes(k.q), stores(k.q), returns(k.q), leaves-stale(k.r>k.s), outlives(k.s), revalues(k)\n"
        "extern func mix(var h: H, var k: H) -> *Cell\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "mix");
    TEST_ASSERT_EQUAL_INT(3, s->into_count);
    TEST_ASSERT_EQUAL_UINT64(3u, s->own_fields_known);
    TEST_ASSERT_FALSE(iron_borrow_summary_is_default(s));
    TEST_ASSERT_EQUAL_STRING("into(global g.a>result), into(h.a>result), into(h.xs[2].b[].c>k.p), reads(h), "
                             "reads-late(k.p), passes(k.p), sets(k.q), leaves-stale(k.q), shares(k.q), takes(k.q), stores(k.q), returns(k.q), leaves-stale(k.r>k.s), outlives(k.s), revalues(k)",
                             iron_borrow_summary_text(s, &arena));
}

void test_payload_items_are_inferred(void) {
    Iron_BorrowResult *res = analyze(
        SHAPES
        "object H { var a: Shape\n var p: ?*Cell\n init() { self.a = mk(1)\n self.p = null } }\n"
        "var g: Shape = mk(1)\n"
        "func get(var h: H) -> *Cell { return h.a.cell() }\n"
        "func through(var h: H) -> *Cell { return get(h) }\n"
        "func global() -> *Cell { return g.cell() }\n"
        "func mark(var h: H) { h.p = h.a.cell() }\n"
        "func read(var h: H) -> Int { val q = h.p\n if q != null { return q.v }\n return 0 }\n"
        "func late(var h: H) -> Int { h.a = mk(2)\n return read(h) }\n"
        "func copies(var h: H) -> Int { val q = h.p\n h.a = mk(2)\n if q != null { return q.v }\n return 0 }\n"
        "func turns(var h: H) { h.a = mk(2) }\n"
        "func fresh(var h: H) { h.a = mk(2)\n h.p = h.a.cell() }\n"
        "func again(var h: H, k: Int) { if k == 0 { return }\n fresh(h) }\n"
        "func puts(var h: H) { val q = h.p\n h.p = null\n h.p = q }\n"
        "func gives(var h: H, var o: H) { h.p = o.a.cell()\n o.a = mk(2) }\n"
        "func takes(var h: H, var o: H) { h.p = o.p }\n"
        "func hands(var h: H) -> ?*Cell { return h.p }\n"
        "func looks(var h: H) -> Bool { return h.p == null }\n"
        "func other(var h: H, k: Int) { if k > 0 { h.p = null } }\n"
        "func main() {}\n",
        "t.iron");
    static const struct { const char *name, *text; } want[] = {
        { "get", "into(h.a>result)" }, { "through", "into(h.a>result)" }, { "global", "into(global g>result)" },
        { "mark", "into(h.a>h.p)" },   { "mark", "sets(h.p)" },          { "read", "reads(h.p)" },
        { "copies", "reads-late(h.p)" }, { "turns", "leaves-stale(h.a>h.p), revalues(h)" },
        { "fresh", "into(h.a>h.p)" }, { "again", "revalues(h)" }, { "puts", "passes(h.p), sets(h.p)" },
        { "fresh", "stores(h.p), revalues(h)" }, { "gives", "outlives(h.p)" }, { "takes", "takes(h.p)" }, { "hands", "returns(h.p)" },
        { "late", "reads-late(h.p)" }, { "looks", "reads(h)" },          { "other", "reads(h)" },
    };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        const char *text = iron_borrow_summary_text(summary(res, want[i].name), &arena);
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, want[i].text), text);
    }
    TEST_ASSERT_NULL(strstr(iron_borrow_summary_text(summary(res, "other"), &arena), "sets"));
    TEST_ASSERT_NULL(strstr(iron_borrow_summary_text(summary(res, "again"), &arena), "leaves-stale"));
}

void test_handle_items_are_inferred(void) {
    Iron_BorrowResult *res = analyze(
        "object Cell { var v: Int\n init(v: Int) { self.v = v } }\n"
        "object Two { var a: shared Cell\n var b: shared Cell\n"
        " init(x: shared Cell, y: shared Cell) { self.a = x\n self.b = y }\n"
        " readonly func first() -> shared Cell { return self.a } }\n"
        "val g = shared Cell(0)\n"
        "func poke(c: shared Cell) { val d = c\n d.v = 1 }\n"
        "func relay(c: shared Cell) { poke(c) }\n"
        "func poke_all(cs: [shared Cell]) { for c in cs { c.v = 1 } }\n"
        "func get() -> shared Cell { return g }\n"
        "func set() { val n = get()\n n.v = 1 }\n"
        "func other() { val n = shared Cell(g.v)\n n.v = 1 }\n"
        "func main() {}\n",
        "app.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_UINT8(IRON_BORROW_SHARED_OWN, summary(res, "poke")->params[0].shared_writes);
    TEST_ASSERT_EQUAL_UINT8(IRON_BORROW_SHARED_OWN, summary(res, "relay")->params[0].shared_writes);
    TEST_ASSERT_EQUAL_UINT8(IRON_BORROW_SHARED_WITHIN, summary(res, "poke_all")->params[0].shared_writes);
    const Iron_BorrowSummary *init = summary(res, "Two.init");
    TEST_ASSERT_EQUAL_STRING("a", init->params[1].hands_field);
    TEST_ASSERT_EQUAL_STRING("b", init->params[2].hands_field);
    TEST_ASSERT_TRUE(summary(res, "Two.first")->params[0].hands & IRON_BORROW_HANDS_OUT_OF);
    TEST_ASSERT_EQUAL_INT(1, summary(res, "get")->handed_global_count);
    const Iron_BorrowSummary *set = summary(res, "set");
    TEST_ASSERT_EQUAL_INT(1, set->changed_global_count);
    TEST_ASSERT_EQUAL_STRING("g", set->changed_globals[0].name);
    TEST_ASSERT_TRUE(set->changed_globals[0].renamed);
    TEST_ASSERT_EQUAL_INT(0, set->written_global_count);
    TEST_ASSERT_EQUAL_INT(0, summary(res, "other")->changed_global_count);
}

/* The item for `what` at the part `at`, or NULL. */
static const Iron_BorrowFixed *way(const Iron_BorrowFixedSet *set, Iron_BorrowFixedKind what, const char *at) {
    for (int i = 0; i < set->count; i++) {
        const Iron_BorrowFixed *f = &set->items[i];
        if (f->what == what && (at ? f->at && strcmp(f->at, at) == 0 : !f->at)) return f;
    }
    return NULL;
}

/* Which of these writes are of one place on every call (#3788): by fields
 * alone, with no index, no new value and nothing stored in between. */
void test_fixed_ways_are_inferred(void) {
    Iron_BorrowResult *res = analyze(
        "object Cell { var v: Int\n var xs: [Int]\n init() { self.v = 0\n self.xs = [0] }\n"
        " func add() { self.v += 1 }\n func put(i: Int) { self.xs[i] = 1 } }\n"
        "object Two { var a: shared Cell\n var b: shared Cell\n"
        " init(x: shared Cell, y: shared Cell) { self.a = x\n self.b = y }\n"
        " readonly func fill() { val h = self.a\n h.v = 1 }\n"
        " func renew() { self.a = shared Cell() } }\n"
        "val g = shared Cell()\n"
        "val t = Two(shared Cell(), shared Cell())\n"
        "val cs: [shared Cell] = [shared Cell()]\n"
        "func poke(c: shared Cell) { c.v = 1 }\n"
        "func part(c: shared Cell, i: Int) { c.xs[i] = 1 }\n"
        "func get() -> shared Cell { return g }\n"
        "func at(i: Int) -> shared Cell { return cs[i] }\n"
        "func f1() { val n = g\n n.v = 1 }\n"
        "func f2() { poke(t.a) }\n"
        "func f3() { get().v = 1 }\n"
        "func f4() { t.fill() }\n"
        "func f5() { val n = g\n n.add() }\n"
        "func f6() { val w = Two(g, shared Cell())\n w.fill() }\n"
        "func n1(i: Int) { val n = cs[i]\n n.v = 1 }\n"
        "func n2(i: Int) { at(i).v = 1 }\n"
        "func n3(i: Int) { part(g, i) }\n"
        "func n4(i: Int) { val n = g\n n.put(i) }\n"
        /* An element is one place unless a parameter chooses it (#3794). */
        "func poke_if(c: shared Cell, i: Int) { if i == 1 { c.v = 1 } }\n"
        "func f7() { for c in cs { c.v = 1 } }\n"
        "func f8() { val n = cs[0]\n n.v = 1 }\n"
        "func f9() { for c in cs { poke(c) } }\n"
        "func n5(i: Int) { for c in cs { if c.v == i { c.v = 1 } } }\n"
        "func poke_is(c: shared Cell, k: Int, i: Int) { if k == i { c.v = 1 } }\n"
        "func n7(i: Int) { for k in range(4) { poke_is(cs[k], k, i) } }\n"
        "func n8(i: Int) { var k = 0\n while k < i { k += 1 }\n val n = cs[k]\n n.v = 1 }\n"
        "func n9(i: Int) { val n = if_first(i)\n n.v = 1 }\n"
        "func if_first(i: Int) -> shared Cell { if i > 0 { return cs[i] }\n return cs[0] }\n"
        "func n6() { var w = t\n w.renew()\n w.a.v = 1 }\n"
        "func main() {}\n",
        "app.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowFixed *f = way(&summary(res, "Cell.add")->params[0].fixed, IRON_BORROW_FIXED_STORAGE, NULL);
    TEST_ASSERT_TRUE(f && !f->by && !f->when);
    /* `xs[i]`: one place for the callers that give one `i`. */
    f = way(&summary(res, "Cell.put")->params[0].fixed, IRON_BORROW_FIXED_STORAGE, NULL);
    TEST_ASSERT_TRUE(f && f->by == 2u);
    f = way(&summary(res, "part")->params[0].fixed, IRON_BORROW_FIXED_OWN, NULL);
    TEST_ASSERT_TRUE(f && f->by == 2u);
    f = way(&summary(res, "poke")->params[0].fixed, IRON_BORROW_FIXED_OWN, NULL);
    TEST_ASSERT_TRUE(f && !f->by && !f->when);
    f = way(&summary(res, "poke_if")->params[0].fixed, IRON_BORROW_FIXED_OWN, NULL);
    TEST_ASSERT_TRUE(f && !f->by && f->when == 2u);
    f = way(&summary(res, "Two.fill")->params[0].fixed, IRON_BORROW_FIXED_WITHIN, NULL);
    TEST_ASSERT_TRUE(f && !f->by);
    TEST_ASSERT_EQUAL_STRING("a", f->field);
    TEST_ASSERT_NOT_NULL(way(&summary(res, "Two.init")->params[1].fixed, IRON_BORROW_FIXED_SELF, "a"));
    f = way(&summary(res, "get")->handed_globals[0].fixed, IRON_BORROW_FIXED_RESULT, NULL);
    TEST_ASSERT_TRUE(f && !f->by);
    f = way(&summary(res, "at")->handed_globals[0].fixed, IRON_BORROW_FIXED_RESULT, NULL);
    TEST_ASSERT_TRUE(f && f->by == 1u);
    static const char *const one[] = { "f1", "f2", "f3", "f4", "f5", "f6", "f7", "f8", "f9" };
    static const char *const own[] = { "n1", "n2", "n3", "n4", "n5", "n6", "n7", "n8", "n9" };
    for (int i = 0; i < 9; i++) {
        const Iron_BorrowSummary *s = summary(res, one[i]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, s->changed_global_count, one[i]);
        TEST_ASSERT_TRUE_MESSAGE(iron_borrow_global_is_one_place(&s->changed_globals[0]), one[i]);
        s = summary(res, own[i]);
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, s->changed_global_count, own[i]);
        TEST_ASSERT_FALSE_MESSAGE(iron_borrow_global_is_one_place(&s->changed_globals[0]), own[i]);
    }
}

/* Which part of a result a handle is in, which parameters choose it, and
 * which functions do the same when they are given the same (#3806). */
void test_parts_and_choices_are_inferred(void) {
    Iron_BorrowResult *res = analyze(
        "object Cell { var v: Int\n init() { self.v = 0 } }\n"
        "object Two { var a: shared Cell\n var b: shared Cell\n"
        " init(x: shared Cell, y: shared Cell) { self.a = x\n self.b = y } }\n"
        "val cs: [shared Cell] = [shared Cell()]\n"
        "func both(c: shared Cell) -> (shared Cell, shared Cell) { return (c, shared Cell()) }\n"
        "func swap(c: shared Cell, d: shared Cell) -> (shared Cell, shared Cell) { return (d, c) }\n"
        "func wrap(c: shared Cell) -> Two { return Two(shared Cell(), c) }\n"
        "func pick(xs: [shared Cell], k: Int) -> shared Cell { return xs[k] }\n"
        "func far(xs: [shared Cell], q: Int, k: Int) -> shared Cell { return pick(xs, k + 1) }\n"
        "func poke_at(k: Int) { pick(cs, k).v = 1 }\n"
        "func poke_two(j: Int, k: Int) { poke_at(j)\n poke_at(k) }\n"
        "func again(k: Int, j: Int) { if k == 0 { pick(cs, j).v = 1 } else { again(k - 1, j + 1) } }\n"
        "func call(f: func(Int) -> Int) -> Int { return f(1) }\n"
        "func main() {}\n",
        "app.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "both");
    TEST_ASSERT_NOT_NULL(way(&s->params[0].fixed, IRON_BORROW_FIXED_IN_RESULT, "0"));
    TEST_ASSERT_NULL(way(&s->params[0].fixed, IRON_BORROW_FIXED_IN_RESULT, "1"));
    TEST_ASSERT_NULL(way(&s->params[0].fixed, IRON_BORROW_FIXED_IN_RESULT, NULL));
    s = summary(res, "swap");
    TEST_ASSERT_NOT_NULL(way(&s->params[0].fixed, IRON_BORROW_FIXED_IN_RESULT, "1"));
    TEST_ASSERT_NULL(way(&s->params[0].fixed, IRON_BORROW_FIXED_IN_RESULT, "0"));
    s = summary(res, "wrap");
    TEST_ASSERT_NOT_NULL(way(&s->params[0].fixed, IRON_BORROW_FIXED_IN_RESULT, "b"));
    TEST_ASSERT_NULL(way(&s->params[0].fixed, IRON_BORROW_FIXED_IN_RESULT, "a"));
    const Iron_BorrowFixed *f = way(&summary(res, "far")->params[0].fixed, IRON_BORROW_FIXED_OUT_OF, NULL);
    TEST_ASSERT_TRUE(f && f->by == 4u);
    f = way(&summary(res, "poke_at")->changed_globals[0].fixed, IRON_BORROW_FIXED_STORAGE, NULL);
    TEST_ASSERT_TRUE(f && f->by == 1u);
    TEST_ASSERT_EQUAL_INT(2, summary(res, "poke_two")->changed_globals[0].fixed.count);
    /* How often it calls itself says which element it is in the end. */
    f = way(&summary(res, "again")->changed_globals[0].fixed, IRON_BORROW_FIXED_STORAGE, NULL);
    TEST_ASSERT_TRUE(f && f->by == 3u);
    TEST_ASSERT_TRUE(summary(res, "poke_two")->steady);
    TEST_ASSERT_FALSE(summary(res, "again")->steady);
    TEST_ASSERT_FALSE(summary(res, "call")->steady);
}

/* `replaces(a>b)`: the store replaces all `b` held. Declared for a stub,
 * and read off a setter whose receiver has one field that can hold a
 * borrow and that assigns it last, on every path. */
void test_replaces_is_read_printed_and_inferred(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary a>b, replaces(a>b)\n"
        "extern func c_put(a: *Int, var b: Int)\n"
        "//iron:summary replaces(a)\n"
        "extern func c_bad(a: *Int, var b: Int)\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_TRUE(has_message("invalid item `replaces(a)`"));
    const Iron_BorrowSummary *s = summary(res, "c_put");
    TEST_ASSERT_EQUAL_UINT64(2u, s->params[0].replaces);
    TEST_ASSERT_FALSE(iron_borrow_summary_is_default(s));
    TEST_ASSERT_EQUAL_STRING("a>b, replaces(a>b)", iron_borrow_summary_text(s, &arena));

    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();
    res = analyze(
        "object One {\n"
        "    var p: *Int\n"
        "    var n: Int\n"
        "    init(p: *Int) {\n        self.p = p\n        self.n = 0\n    }\n"
        "    func set(p: *Int) {\n        self.n = self.n + 1\n        self.p = p\n    }\n"
        "    func swap(p: *Int) -> Int {\n        val was = self.n\n        self.p = p\n        return was\n    }\n"
        "    func maybe(on: Bool, p: *Int) {\n        if on {\n            self.p = p\n        }\n    }\n"
        "    func early(on: Bool, p: *Int) {\n        if on {\n            return\n        }\n        self.p = p\n    }\n"
        "    func then_more(p: *Int) {\n        self.p = p\n        self.n = 1\n    }\n"
        "}\n"
        "object Two {\n"
        "    var a: *Int\n"
        "    var b: *Int\n"
        "    init(a: *Int, b: *Int) {\n        self.a = a\n        self.b = b\n    }\n"
        "    func set_a(p: *Int) {\n        self.a = p\n    }\n"
        "}\n"
        "func main() {}\n",
        "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_STRING("writes(self), p>self, replaces(p>self)",
                             iron_borrow_summary_text(summary(res, "One.set"), &arena));
    TEST_ASSERT_EQUAL_STRING("writes(self), p>self, replaces(p>self)",
                             iron_borrow_summary_text(summary(res, "One.swap"), &arena));
    /* Not on every path, not last, not the only field: nothing is claimed. */
    TEST_ASSERT_EQUAL_STRING("writes(self), p>self",
                             iron_borrow_summary_text(summary(res, "One.maybe"), &arena));
    TEST_ASSERT_EQUAL_STRING("writes(self), p>self",
                             iron_borrow_summary_text(summary(res, "One.early"), &arena));
    TEST_ASSERT_EQUAL_STRING("writes(self), p>self",
                             iron_borrow_summary_text(summary(res, "One.then_more"), &arena));
    TEST_ASSERT_EQUAL_STRING("writes(self), p>self",
                             iron_borrow_summary_text(summary(res, "Two.set_a"), &arena));
    /* An `init` builds a new object: there is nothing to replace. */
    TEST_ASSERT_EQUAL_UINT64(0u, summary(res, "One.init")->params[1].replaces |
                                     summary(res, "One.init")->params[0].replaces);
}

void test_writes_and_lent_are_read_and_printed(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary a>result, result>a\n"
        "extern func c_lock(a: *Int) -> *Int\n"
        "//iron:summary writes(a)\n"
        "extern func c_poke(a: *Int, b: *Int)\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "c_lock");
    TEST_ASSERT_TRUE(s->params[0].lent);
    TEST_ASSERT_TRUE(s->params[0].to_result);
    TEST_ASSERT_EQUAL_STRING("a>result, result>a", iron_borrow_summary_text(s, &arena));
    s = summary(res, "c_poke");
    TEST_ASSERT_TRUE(s->params[0].writes);
    TEST_ASSERT_FALSE(s->params[1].writes);
    TEST_ASSERT_TRUE(iron_borrow_summary_writes_slot(s, 0));
    TEST_ASSERT_FALSE(iron_borrow_summary_writes_slot(s, 1));
    TEST_ASSERT_FALSE(iron_borrow_summary_is_default(s));
    TEST_ASSERT_EQUAL_STRING("writes(a)", iron_borrow_summary_text(s, &arena));
}

void test_result_into_a_function_without_a_result_is_rejected(void) {
    (void)analyze(
        "//iron:summary result>a\n"
        "extern func c_poke(a: *Int)\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_TRUE(has_message("names `result`, but `c_poke` returns nothing"));
}

void test_call_order_is_inferred_into_the_text(void) {
    Iron_BorrowResult *res = analyze(
        "func each(p: *Int, f: func() -> Void) -> *Int {\n"
        "    f()\n"
        "    return p\n"
        "}\n"
        "func only(f: func() -> Void) {\n"
        "    f()\n"
        "}\n"
        "func main() {}\n",
        "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_STRING("p>result, calls(f: p)", find(res, "each")->summary);
    TEST_ASSERT_EQUAL_STRING("calls(f)", find(res, "only")->summary);
}

/* `main-thread`: declared on a stub, and inferred for what calls it
 * outside a closure or a task of its own. */
void test_main_thread_is_read_printed_and_inferred(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary main-thread\n"
        "extern func paint(n: Int)\n"
        "func frame() {\n"
        "    paint(1)\n"
        "}\n"
        "func twice() {\n"
        "    frame()\n"
        "    frame()\n"
        "}\n"
        "func plan() -> func() -> Void {\n"
        "    return func() {\n"
        "        paint(2)\n"
        "    }\n"
        "}\n"
        "func background() {\n"
        "    val t = spawn(\"t\") {\n"
        "        paint(3)\n"
        "        return 0\n"
        "    }\n"
        "    await t\n"
        "}\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "paint");
    TEST_ASSERT_EQUAL_STRING("paint", s->main_thread);
    TEST_ASSERT_FALSE(iron_borrow_summary_is_default(s));
    TEST_ASSERT_EQUAL_STRING("main-thread", iron_borrow_summary_text(s, &arena));
    TEST_ASSERT_EQUAL_STRING("main-thread", find(res, "frame")->summary);
    TEST_ASSERT_EQUAL_STRING("paint", summary(res, "twice")->main_thread);
    TEST_ASSERT_NULL(summary(res, "plan")->main_thread);
    TEST_ASSERT_NULL(summary(res, "background")->main_thread);
}

/* `calls-unfollowed` (#1763): declared on a stub, and inferred for a
 * function that calls a function value nothing in it shows the function
 * of, or hands one to what calls it, and for what calls such a function.
 * A parameter, a named function, a lambda, a `val` bound to one and a
 * `threadsafe func` are not such values. */
void test_calls_unfollowed_is_read_printed_and_inferred(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary calls-unfollowed\n"
        "extern func fire(n: Int)\n"
        "object Hooks {\n"
        "    val plain: func() -> Void\n"
        "    val safe: threadsafe func() -> Void\n"
        "}\n"
        "func idle() {}\n"
        "func run(f: func() -> Void) {\n"
        "    f()\n"
        "}\n"
        "func through_val(f: func() -> Void) {\n"
        "    val g = f\n"
        "    g()\n"
        "    val h = idle\n"
        "    h()\n"
        "    val l = func() { idle() }\n"
        "    l()\n"
        "    run(idle)\n"
        "    run(l)\n"
        "}\n"
        "func by_field(h: Hooks) {\n"
        "    h.plain()\n"
        "}\n"
        "func by_field_value(h: Hooks) {\n"
        "    var g = idle\n"
        "    g = h.plain\n"
        "    g()\n"
        "}\n"
        "func by_element_then_field(h: Hooks, fs: [func() -> Void]) {\n"
        "    by_element(fs)\n"
        "    run(h.plain)\n"
        "}\n"
        "func by_safe_field(h: Hooks, fs: [threadsafe func() -> Void]) {\n"
        "    h.safe()\n"
        "    fs[0]()\n"
        "    run(h.safe)\n"
        "}\n"
        "func by_element(fs: [func() -> Void]) {\n"
        "    fs[0]()\n"
        "}\n"
        "func by_var(f: func() -> Void) {\n"
        "    var g = f\n"
        "    g()\n"
        "}\n"
        "func by_argument(fs: [func() -> Void]) {\n"
        "    run(fs[0])\n"
        "}\n"
        "func by_lambda_parameter() {\n"
        "    val r = func(f: func() -> Void) { f() }\n"
        "    r(idle)\n"
        "}\n"
        "func one_down(h: Hooks) {\n"
        "    by_field(h)\n"
        "}\n"
        "func declared() {\n"
        "    fire(1)\n"
        "}\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "fire");
    TEST_ASSERT_EQUAL_STRING("fire", s->unfollowed_call);
    TEST_ASSERT_FALSE(iron_borrow_summary_is_default(s));
    TEST_ASSERT_EQUAL_STRING("calls-unfollowed", iron_borrow_summary_text(s, &arena));
    TEST_ASSERT_NULL(summary(res, "run")->unfollowed_call);
    TEST_ASSERT_NULL(summary(res, "through_val")->unfollowed_call);
    TEST_ASSERT_NULL(summary(res, "by_safe_field")->unfollowed_call);
    TEST_ASSERT_EQUAL_STRING("by_field", summary(res, "by_field")->unfollowed_call);
    TEST_ASSERT_EQUAL_STRING("by_element", summary(res, "by_element")->unfollowed_call);
    TEST_ASSERT_EQUAL_STRING("by_var", summary(res, "by_var")->unfollowed_call);
    TEST_ASSERT_EQUAL_STRING("by_argument", summary(res, "by_argument")->unfollowed_call);
    TEST_ASSERT_EQUAL_STRING("by_lambda_parameter",
                             summary(res, "by_lambda_parameter")->unfollowed_call);
    TEST_ASSERT_EQUAL_STRING("by_field", summary(res, "one_down")->unfollowed_call);
    TEST_ASSERT_EQUAL_STRING("fire", summary(res, "declared")->unfollowed_call);
    /* `unfollowed_field` (#2437): the value is held in a field, which a
     * declared summary cannot say and is taken for. Not in the text. */
    TEST_ASSERT_EQUAL_STRING("by_field", summary(res, "by_field")->unfollowed_field);
    TEST_ASSERT_EQUAL_STRING("by_field", summary(res, "one_down")->unfollowed_field);
    TEST_ASSERT_EQUAL_STRING("by_field_value", summary(res, "by_field_value")->unfollowed_field);
    TEST_ASSERT_EQUAL_STRING("by_element",
                             summary(res, "by_element_then_field")->unfollowed_call);
    TEST_ASSERT_EQUAL_STRING("by_element_then_field",
                             summary(res, "by_element_then_field")->unfollowed_field);
    TEST_ASSERT_EQUAL_STRING("fire", summary(res, "declared")->unfollowed_field);
    TEST_ASSERT_NULL(summary(res, "by_safe_field")->unfollowed_field);
    TEST_ASSERT_NULL(summary(res, "by_element")->unfollowed_field);
    TEST_ASSERT_NULL(summary(res, "by_var")->unfollowed_field);
    TEST_ASSERT_NULL(summary(res, "by_lambda_parameter")->unfollowed_field);
    /* `runs_unknown`: the same calls whatever the type of the value, for
     * the rule of a lock global that holds a handle. Not in the text. */
    TEST_ASSERT_FALSE(summary(res, "run")->runs_unknown);
    TEST_ASSERT_FALSE(summary(res, "through_val")->runs_unknown);
    TEST_ASSERT_TRUE(summary(res, "by_safe_field")->runs_unknown);
    TEST_ASSERT_TRUE(summary(res, "by_field")->runs_unknown);
    TEST_ASSERT_TRUE(summary(res, "by_lambda_parameter")->runs_unknown);
    TEST_ASSERT_TRUE(summary(res, "one_down")->runs_unknown);
    TEST_ASSERT_EQUAL_STRING("none", find(res, "by_safe_field")->summary);
}

void test_calls_names_parameters(void) {
    analyze("//iron:summary calls(h)\n"
            "extern func a(f: threadsafe func() -> Void)\n"
            "//iron:summary calls(f: z)\n"
            "extern func b(f: threadsafe func() -> Void)\n"
            "//iron:summary calls()\n"
            "extern func c(f: threadsafe func() -> Void)\n"
            "func main() {}\n",
            STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(3, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("names `h`, which is not a parameter"));
    TEST_ASSERT_TRUE(has_message("names `z`, which is not a parameter"));
    TEST_ASSERT_TRUE(has_message("names no parameter"));
}

/* A function that is not checked leaves a pointer to an element in what
 * its parameter points to: its summary says so, and so does the summary
 * of a function that hands the parameter on. */
void test_a_stale_element_left_in_caller_storage_is_inferred(void) {
    Iron_BorrowResult *res = analyze(
        "object P {\n"
        "    var x: Int\n"
        "    init(x: Int) {\n"
        "        self.x = x\n"
        "    }\n"
        "    func handle() -> *Int {\n"
        "        return self.x\n"
        "    }\n"
        "}\n"
        "object Team {\n"
        "    var members: [P]\n"
        "    var best: ?*Int\n"
        "    init() {\n"
        "        self.members = [P(1), P(2)]\n"
        "        self.best = null\n"
        "    }\n"
        "    func choose() {\n"
        "        self.best = self.members[0].handle()\n"
        "    }\n"
        "    func size() -> Int {\n"
        "        return self.members.len()\n"
        "    }\n"
        "}\n"
        "func pick(var t: Team) {\n"
        "    t.best = t.members[0].handle()\n"
        "}\n"
        "func relay(var t: Team) {\n"
        "    pick(t)\n"
        "}\n"
        "func look(var t: Team) -> Int {\n"
        "    return t.members[0].x\n"
        "}\n"
        "func main() {}\n",
        "src/main.iron");
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].level == IRON_DIAG_ERROR) TEST_MESSAGE(diags.items[i].message);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_TRUE(summary(res, "pick")->params[0].stale);
    TEST_ASSERT_TRUE(summary(res, "relay")->params[0].stale);
    TEST_ASSERT_TRUE(summary(res, "Team.choose")->params[0].stale);
    TEST_ASSERT_FALSE(summary(res, "look")->params[0].stale);
    TEST_ASSERT_FALSE(summary(res, "Team.size")->params[0].stale);
    TEST_ASSERT_NOT_NULL(strstr(find(res, "pick")->summary, "stale(t)"));
}

/* A global list handed to a function that restructures it, and a named
 * function passed as a value: both reach the caller's summary (#1130). */
void test_shared_list_and_function_value_effects_reach_the_caller(void) {
    Iron_BorrowResult *res = analyze(
        "object Cell {\n"
        "    val v: Int\n"
        "}\n"
        "var gxs: [Cell] = [Cell(1)]\n"
        "func grow(var xs: [Cell]) {\n"
        "    xs.push(Cell(2))\n"
        "}\n"
        "func mutate() {\n"
        "    grow(gxs)\n"
        "}\n"
        "func apply(f: func() -> Void) {\n"
        "    f()\n"
        "}\n"
        "func scenario() {\n"
        "    apply(mutate)\n"
        "}\n"
        "func main() {\n"
        "    scenario()\n"
        "}\n",
        "src/main.iron");
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].level == IRON_DIAG_ERROR) TEST_MESSAGE(diags.items[i].message);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_STRING("restructures-shared(Cell), globals(r: gxs), globals(w: gxs)",
                             find(res, "mutate")->summary);
    TEST_ASSERT_EQUAL_STRING("restructures-shared(Cell), globals(r: gxs), globals(w: gxs)",
                             find(res, "scenario")->summary);
    TEST_ASSERT_EQUAL_STRING("calls(f)", find(res, "apply")->summary);
}

/* ── Declared summaries ──────────────────────────────────────────────────── */

void test_every_item_is_read(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary a>result, a>b, escapes(b), restructures(a), resets(c)\n"
        "//iron:summary restructures-shared(Map[String, Int]), restructures-shared(Int)\n"
        "//iron:summary globals(rw), detaches\n"
        "extern func mix(a: Int, b: Int, c: Int) -> Int\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "mix");
    TEST_ASSERT_TRUE(s->declared);
    TEST_ASSERT_EQUAL_UINT(1, s->hint_span.line);
    TEST_ASSERT_FALSE(s->has_self);
    TEST_ASSERT_TRUE(s->has_result);
    TEST_ASSERT_EQUAL_INT(3, s->param_count);
    TEST_ASSERT_EQUAL_INT(-1, iron_borrow_summary_self_slot(s));
    const Iron_BorrowParamSummary *a = iron_borrow_summary_param(s, 0);
    const Iron_BorrowParamSummary *b = iron_borrow_summary_param(s, 1);
    const Iron_BorrowParamSummary *c = iron_borrow_summary_param(s, 2);
    TEST_ASSERT_EQUAL_STRING("a", a->name);
    TEST_ASSERT_TRUE(a->to_result);
    TEST_ASSERT_TRUE(iron_borrow_summary_flows(s, 0, 1));
    TEST_ASSERT_FALSE(iron_borrow_summary_flows(s, 1, 0));
    TEST_ASSERT_TRUE(a->restructures);
    TEST_ASSERT_FALSE(a->escapes);
    TEST_ASSERT_TRUE(b->escapes);
    TEST_ASSERT_FALSE(b->to_result);
    TEST_ASSERT_TRUE(c->resets);
    TEST_ASSERT_EQUAL_UINT(1, a->cause[IRON_BORROW_FACT_TO_RESULT].line);
    TEST_ASSERT_EQUAL_UINT(1, c->cause[IRON_BORROW_FACT_RESETS].line);
    TEST_ASSERT_EQUAL_UINT(0, c->cause[IRON_BORROW_FACT_ESCAPES].line);
    TEST_ASSERT_EQUAL_INT(2, s->shared_type_count);
    TEST_ASSERT_EQUAL_STRING("Int", s->shared_types[0]);
    TEST_ASSERT_EQUAL_STRING("Map[String, Int]", s->shared_types[1]);
    TEST_ASSERT_TRUE(s->reads_globals);
    TEST_ASSERT_TRUE(s->writes_globals);
    TEST_ASSERT_TRUE(s->detaches);
    TEST_ASSERT_FALSE(iron_borrow_summary_is_default(s));
    TEST_ASSERT_EQUAL_STRING(
        "a>result, a>b, restructures(a), escapes(b), resets(c), restructures-shared(Int), "
        "restructures-shared(Map[String, Int]), globals(rw), detaches",
        iron_borrow_summary_text(s, &arena));
    TEST_ASSERT_EQUAL_STRING(iron_borrow_summary_text(s, &arena), find(res, "mix")->summary);
    TEST_ASSERT_TRUE(find(res, "mix")->summary_declared);
    /* Out of range reads as the default. */
    TEST_ASSERT_FALSE(iron_borrow_summary_param(s, 9)->escapes);
    TEST_ASSERT_FALSE(iron_borrow_summary_param(NULL, 0)->escapes);
    TEST_ASSERT_FALSE(iron_borrow_summary_flows(s, 0, 99));
}

void test_default_and_none(void) {
    Iron_BorrowResult *res = analyze(
        "extern func plain(a: Int) -> Int\n"
        "//iron:summary none\n"
        "extern func stated(a: Int) -> Int\n"
        "//iron:summary globals(r)\n"
        "extern func reads() -> Int\n"
        "func body(a: Int) -> Int { return a }\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_FALSE(summary(res, "plain")->declared);
    TEST_ASSERT_TRUE(iron_borrow_summary_is_default(summary(res, "plain")));
    TEST_ASSERT_EQUAL_STRING("none", find(res, "plain")->summary);
    TEST_ASSERT_FALSE(find(res, "plain")->summary_declared);
    TEST_ASSERT_TRUE(summary(res, "stated")->declared);
    TEST_ASSERT_TRUE(iron_borrow_summary_is_default(summary(res, "stated")));
    TEST_ASSERT_EQUAL_STRING("none", find(res, "stated")->summary);
    TEST_ASSERT_EQUAL_STRING("globals(r)", find(res, "reads")->summary);
    /* A function with a body has an entry too: the default until inference. */
    TEST_ASSERT_EQUAL_INT(1, summary(res, "body")->param_count);
    TEST_ASSERT_EQUAL_STRING("none", find(res, "body")->summary);
    /* Not a function of the program. */
    TEST_ASSERT_NULL(iron_borrow_summary_of(res->summaries, NULL));
    TEST_ASSERT_NULL(iron_borrow_summary_of(NULL, find(res, "body")->decl));
    TEST_ASSERT_TRUE(iron_borrow_summary_is_default(NULL));
}

static const char *STUB =
    "object Slot {\n"
    "    val n: Int\n"
    "    //iron:summary value>self, restructures(self), self>result\n"
    "    func set(value: Int, other: Int) -> Int {}\n"
    "    func plain(value: Int) {}\n"
    "    //iron:summary a>b\n"
    "    static func make(a: Int, b: Int) {}\n"
    "}\n";

void test_methods_of_a_stub(void) {
    Iron_BorrowResult *res = analyze(STUB, "lib/slot.iron-stub");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    Iron_BorrowFunc *set = find(res, "Slot.set");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_FOREIGN, set->stamp);
    const Iron_BorrowSummary *s = summary(res, "Slot.set");
    TEST_ASSERT_TRUE(s->has_self);
    TEST_ASSERT_EQUAL_INT(3, s->param_count);
    TEST_ASSERT_EQUAL_INT(0, iron_borrow_summary_self_slot(s));
    TEST_ASSERT_EQUAL_STRING("self", iron_borrow_summary_param(s, 0)->name);
    TEST_ASSERT_EQUAL_STRING("value", iron_borrow_summary_param(s, 1)->name);
    TEST_ASSERT_TRUE(iron_borrow_summary_flows(s, 1, 0));
    TEST_ASSERT_TRUE(iron_borrow_summary_param(s, 0)->restructures);
    TEST_ASSERT_TRUE(iron_borrow_summary_param(s, 0)->to_result);
    TEST_ASSERT_EQUAL_STRING("self>result, restructures(self), value>self", set->summary);
    /* params[] of the declaration to slots, whether or not it holds the receiver. */
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)set->decl;
    int recv = iron_method_recv_count(md);
    TEST_ASSERT_EQUAL_INT(1, iron_borrow_summary_slot(s, set->decl, recv));
    TEST_ASSERT_EQUAL_INT(2, iron_borrow_summary_slot(s, set->decl, recv + 1));
    TEST_ASSERT_EQUAL_INT(-1, iron_borrow_summary_slot(s, set->decl, recv + 2));
    if (recv) TEST_ASSERT_EQUAL_INT(0, iron_borrow_summary_slot(s, set->decl, 0));

    const Iron_BorrowSummary *make = summary(res, "Slot.make");
    TEST_ASSERT_FALSE(make->has_self);
    TEST_ASSERT_EQUAL_INT(2, make->param_count);
    TEST_ASSERT_TRUE(iron_borrow_summary_flows(make, 0, 1));

    TEST_ASSERT_FALSE(summary(res, "Slot.plain")->declared);
}

/* ── E0382 ───────────────────────────────────────────────────────────────── */

static void expect_rejected(const char *hint, const char *message_part) {
    char src[1024];
    snprintf(src, sizeof(src),
             "//iron:summary %s\n"
             "extern func f(a: Int, b: Int) -> Int\n"
             "func main() {}\n",
             hint);
    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();
    Iron_BorrowResult *res = analyze(src, STDLIB_FILE);
    if (count_code(IRON_ERR_BORROW_SUMMARY) < 1 || !has_message(message_part)) {
        for (int i = 0; i < diags.count; i++) printf("  %s\n", diags.items[i].message);
        TEST_FAIL_MESSAGE(hint);
    }
    TEST_ASSERT_EQUAL_INT(count_code(IRON_ERR_BORROW_SUMMARY), diags.error_count);
    /* A rejected hint leaves the default. */
    TEST_ASSERT_FALSE(summary(res, "f")->declared);
    TEST_ASSERT_TRUE(iron_borrow_summary_is_default(summary(res, "f")));
    TEST_ASSERT_EQUAL_STRING("none", find(res, "f")->summary);
}

void test_malformed_items(void) {
    expect_rejected("", "states nothing");
    expect_rejected("into(a)", "invalid item `into(a)`");
    expect_rejected("into(a.>result)", "invalid item `into(a.>result)`");
    expect_rejected("into(a[x]>result)", "invalid item `into(a[x]>result)`");
    expect_rejected("into(a>result.f)", "invalid item `into(a>result.f)`");
    expect_rejected("sets(a)", "invalid item `sets(a)`");
    expect_rejected("reads(a.)", "invalid item `reads(a.)`");
    expect_rejected("passes(a)", "invalid item `passes(a)`");
    expect_rejected("revalues(a.f)", "invalid item `revalues(a.f)`");
    expect_rejected("a>result,", "empty item");
    expect_rejected("a>result,, b>result", "empty item");
    expect_rejected("keeps(a)", "unknown item `keeps(a)`");
    expect_rejected("a", "unknown item `a`");
    expect_rejected("a>", "invalid item `a>`");
    expect_rejected(">result", "invalid item `>result`");
    expect_rejected("a>b>result", "not a parameter name");
    expect_rejected("escapes(a", "unknown item");
    expect_rejected("escapes()", "not a parameter name");
    expect_rejected("globals(x)", "invalid item `globals(x)`");
    expect_rejected("globals()", "invalid item");
    expect_rejected("restructures-shared()", "names no type");
    expect_rejected("none, a>result", "combined with other items");
    expect_rejected("a>a", "into itself");
    expect_rejected("a>result, zed>result", "`zed`, which is not a parameter of `f`");
    expect_rejected("escapes(zed)", "`zed`, which is not a parameter of `f`");
    expect_rejected("a>zed", "`zed`, which is not a parameter of `f`");
    expect_rejected("a>self", "`self`, but `f` has no receiver");
    expect_rejected("restructures(self)", "`self`, but `f` has no receiver");
}

void test_result_needs_a_result(void) {
    analyze("//iron:summary a>result\n"
            "extern func f(a: Int)\n"
            "func main() {}\n",
            STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("`result`, but `f` returns nothing"));
}

void test_only_on_a_function_without_a_body(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary a>result\n"
        "func body(a: Int) -> Int { return a }\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("on `body`, which has an Iron body"));
    TEST_ASSERT_EQUAL_UINT(1, diags.items[0].span.line);
    TEST_ASSERT_FALSE(summary(res, "body")->declared);
}

void test_an_empty_body_in_stdlib_code_is_a_runtime_function(void) {
    Iron_BorrowResult *res = analyze("object Slot {\n"
                                     "    val n: Int\n"
                                     "    //iron:summary value>self\n"
                                     "    func set(value: Int) {}\n"
                                     "}\n"
                                     "func main() {}\n",
                                     STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(summary(res, "Slot.set")->declared);
}

/* ── Only the standard library and library stubs declare one (#1132) ───── */

static void expect_user_rejected(const char *src, const char *filename, int count,
                                 const char *message_part) {
    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();
    (void)analyze(src, filename);
    if (count_code(IRON_ERR_BORROW_SUMMARY) != count || !has_message(message_part)) {
        for (int i = 0; i < diags.count; i++) printf("  %s\n", diags.items[i].message);
        TEST_FAIL_MESSAGE(src);
    }
    TEST_ASSERT_TRUE(has_message("summaries are inferred for Iron code and declared only by "
                                 "the standard library"));
}

void test_user_code_declares_no_summary(void) {
    /* Well formed, above a user's `extern func`. */
    expect_user_rejected("//iron:summary name>result, globals(r)\n"
                         "extern func getenv(name: String) -> String\n"
                         "func main() {}\n",
                         "src/main.iron", 1, "`//iron:summary` on `getenv`");
    /* Malformed: the origin is reported, not the syntax. */
    expect_user_rejected("//iron:summary keeps(a)\n"
                         "extern func f(a: Int) -> Int\n"
                         "func main() {}\n",
                         "src/main.iron", 1, "`//iron:summary` on `f`");
    /* Several lines above one declaration: one error. */
    expect_user_rejected("//iron:summary a>result\n"
                         "//iron:summary globals(r)\n"
                         "extern func f(a: Int) -> Int\n"
                         "func main() {}\n",
                         "src/main.iron", 1, "`//iron:summary` on `f`");
    expect_user_rejected("//iron:summary a>result\n"
                         "func body(a: Int) -> Int { return a }\n"
                         "func main() {}\n",
                         "src/main.iron", 1, "`//iron:summary` on `body`");
    expect_user_rejected("object Slot {\n"
                         "    val n: Int\n"
                         "    //iron:summary value>self\n"
                         "    func set(value: Int) {}\n"
                         "}\n"
                         "func main() {}\n",
                         "src/main.iron", 1, "`//iron:summary` on `Slot.set`");
    expect_user_rejected("interface Shape {\n"
                         "    //iron:summary self>result\n"
                         "    func area() -> Int\n"
                         "}\n"
                         "func main() {}\n",
                         "src/main.iron", 1, "`//iron:summary` on `area`");
    expect_user_rejected("//iron:summary none\n"
                         "object Cell {\n"
                         "    val x: Int\n"
                         "}\n"
                         "func main() {}\n",
                         "src/main.iron", 1, "`//iron:summary` outside the standard library");
    /* A generic function: reported on the template, not on each instance. */
    expect_user_rejected("//iron:summary a>result\n"
                         "func keep[T](a: T) -> T { return a }\n"
                         "func main() {\n"
                         "    val a = keep(1)\n"
                         "    val b = keep(2.5)\n"
                         "    println(\"{a} {b}\")\n"
                         "}\n",
                         "src/main.iron", 1, "`//iron:summary` on `keep`");
}

void test_a_stdlib_name_does_not_make_a_stdlib_file(void) {
    /* Nothing registered this file as prepended standard library. */
    expect_user_rejected("//iron:summary a>result\n"
                         "extern func f(a: Int) -> Int\n"
                         "func main() {}\n",
                         "src/stdlib/mutex.iron", 1, "`//iron:summary` on `f`");
}

void test_a_user_summary_is_not_used(void) {
    Iron_BorrowResult *res = analyze("//iron:summary a>result\n"
                                     "extern func f(a: *Int) -> *Int\n"
                                     "func main() {}\n",
                                     "src/main.iron");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_FALSE(summary(res, "f")->declared);
    TEST_ASSERT_TRUE(iron_borrow_summary_is_default(summary(res, "f")));
    TEST_ASSERT_EQUAL_STRING("none", find(res, "f")->summary);
}

void test_not_on_an_interface_method(void) {
    analyze("interface Shape {\n"
            "    //iron:summary self>result\n"
            "    func area() -> Int\n"
            "}\n"
            "func main() {}\n",
            STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("on the interface method `area`"));
}

void test_not_on_another_declaration(void) {
    analyze("//iron:summary none\n"
            "object Cell {\n"
            "    val x: Int\n"
            "}\n"
            "//iron:summary none\n"
            "val LIMIT = 3\n"
            "func main() {}\n",
            STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(2, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("applies to a function or method with no Iron body"));
}

void test_an_error_whatever_the_mode(void) {
    static const char *src =
        "//iron:noborrow\n"
        "//iron:summary bogus\n"
        "extern func f(a: Int) -> Int\n"
        "func main() {}\n";
    iron_borrow_config_set_default(IRON_BORROW_OFF);
    analyze(src, STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_UINT(2, diags.items[0].span.line);
}

void test_another_hint_is_not_a_summary(void) {
    /* `//iron:summaryx` is an unknown hint (a warning), not a summary. */
    Iron_BorrowResult *res = analyze("//iron:summaryx a>result\n"
                                     "extern func f(a: Int) -> Int\n"
                                     "func main() {}\n",
                                     "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(1, diags.warning_count);
    TEST_ASSERT_FALSE(summary(res, "f")->declared);
}

/* ── Join ────────────────────────────────────────────────────────────────── */

/* `a>result`: what `a` carries. `&a>result`: `a`'s own storage. */
void test_own_storage_is_spelled_with_an_ampersand(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary &a>result, b>result, & a > b, escapes(&b)\n"
        "extern func own(a: Int, b: Int) -> Int\n"
        "//iron:summary a>result, a>b, escapes(b)\n"
        "extern func carried(a: Int, b: Int) -> Int\n"
        "extern func neither(a: Int, b: Int) -> Int\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *own = summary(res, "own"), *carried = summary(res, "carried");
    TEST_ASSERT_TRUE(iron_borrow_summary_direct(own, 0, IRON_BORROW_FACT_TO_RESULT));
    TEST_ASSERT_TRUE(iron_borrow_summary_direct(own, 0, IRON_BORROW_FACT_TO_PARAM));
    TEST_ASSERT_FALSE(iron_borrow_summary_direct(own, 1, IRON_BORROW_FACT_TO_RESULT));
    TEST_ASSERT_TRUE(iron_borrow_summary_direct(own, 1, IRON_BORROW_FACT_ESCAPES));
    TEST_ASSERT_TRUE(iron_borrow_summary_param(own, 1)->to_result);
    /* A declared fact is the carried form unless it says otherwise. */
    TEST_ASSERT_TRUE(iron_borrow_summary_param(carried, 0)->to_result);
    TEST_ASSERT_FALSE(iron_borrow_summary_direct(carried, 0, IRON_BORROW_FACT_TO_RESULT));
    TEST_ASSERT_FALSE(iron_borrow_summary_direct(carried, 0, IRON_BORROW_FACT_TO_PARAM));
    TEST_ASSERT_FALSE(iron_borrow_summary_direct(carried, 1, IRON_BORROW_FACT_ESCAPES));
    /* The text says it the same way, and a join keeps it. */
    TEST_ASSERT_EQUAL_STRING("&a>result, &a>b, b>result, escapes(&b)", find(res, "own")->summary);
    TEST_ASSERT_EQUAL_STRING("a>result, a>b, escapes(b)", find(res, "carried")->summary);
    Iron_BorrowSummary *joined = iron_borrow_summary_default(find(res, "neither")->decl, &arena);
    TEST_ASSERT_TRUE(iron_borrow_summary_join(joined, carried, &arena));
    TEST_ASSERT_EQUAL_STRING("a>result, a>b, escapes(b)", iron_borrow_summary_text(joined, &arena));
    TEST_ASSERT_TRUE(iron_borrow_summary_join(joined, own, &arena));
    TEST_ASSERT_FALSE(iron_borrow_summary_join(joined, own, &arena));
    TEST_ASSERT_EQUAL_STRING("&a>result, &a>b, b>result, escapes(&b)",
                             iron_borrow_summary_text(joined, &arena));
}

void test_an_ampersand_needs_a_name(void) {
    analyze("//iron:summary &>result\n"
            "extern func bare(a: Int) -> Int\n"
            "//iron:summary &nobody>result\n"
            "extern func unknown(a: Int) -> Int\n"
            "//iron:summary restructures(&a)\n"
            "extern func misplaced(a: Int) -> Int\n"
            "func main() {}\n",
            STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(3, count_code(IRON_ERR_BORROW_SUMMARY));
}

void test_join_is_the_union(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary a>result, restructures-shared(Int), globals(r)\n"
        "extern func one(a: Int, b: Int) -> Int\n"
        "//iron:summary b>a, escapes(a), restructures-shared(Bool), globals(w), detaches\n"
        "extern func two(a: Int, b: Int) -> Int\n"
        "extern func three(a: Int, b: Int) -> Int\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    Iron_BorrowSummary *joined = iron_borrow_summary_default(find(res, "three")->decl, &arena);
    TEST_ASSERT_NOT_NULL(joined);
    TEST_ASSERT_FALSE(iron_borrow_summary_join(joined, summary(res, "three"), &arena));
    TEST_ASSERT_TRUE(iron_borrow_summary_join(joined, summary(res, "one"), &arena));
    TEST_ASSERT_FALSE(iron_borrow_summary_join(joined, summary(res, "one"), &arena));
    TEST_ASSERT_TRUE(iron_borrow_summary_join(joined, summary(res, "two"), &arena));
    TEST_ASSERT_FALSE(iron_borrow_summary_join(joined, summary(res, "two"), &arena));
    TEST_ASSERT_EQUAL_STRING(
        "a>result, escapes(a), b>a, restructures-shared(Bool), restructures-shared(Int), "
        "globals(rw), detaches",
        iron_borrow_summary_text(joined, &arena));
    /* The cause of a joined fact is the line that stated it. */
    TEST_ASSERT_EQUAL_UINT(1, joined->params[0].cause[IRON_BORROW_FACT_TO_RESULT].line);
    TEST_ASSERT_EQUAL_UINT(3, joined->params[0].cause[IRON_BORROW_FACT_ESCAPES].line);
    TEST_ASSERT_EQUAL_UINT(3, joined->params[1].cause[IRON_BORROW_FACT_TO_PARAM].line);
    /* The table's own entry is writable, for inference. */
    Iron_BorrowSummary *mine = iron_borrow_summary_mut(res->summaries, find(res, "three")->decl);
    TEST_ASSERT_TRUE(iron_borrow_summary_join(mine, joined, &arena));
    TEST_ASSERT_TRUE(iron_borrow_summary_param(summary(res, "three"), 0)->escapes);
    TEST_ASSERT_NULL(iron_borrow_summary_default(NULL, &arena));
}

void test_interface_signatures_have_an_entry(void) {
    Iron_AnalyzeResult r;
    static const char *src =
        "interface Shape {\n"
        "    func scale(by: Int) -> Int\n"
        "}\n"
        "func main() {}\n";
    r = iron_analyze_buffer(src, strlen(src), "src/main.iron", IRON_ANALYSIS_MODE_CLI, &arena,
                            &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.program);
    const Iron_Node *sig = NULL;
    for (int i = 0; i < r.program->decl_count; i++)
        if (r.program->decls[i]->kind == IRON_NODE_INTERFACE_DECL)
            sig = ((const Iron_InterfaceDecl *)r.program->decls[i])->method_sigs[0];
    TEST_ASSERT_NOT_NULL(sig);
    const Iron_BorrowSummary *s = iron_borrow_summary_of(r.borrow->summaries, sig);
    TEST_ASSERT_NOT_NULL(s);
    /* Slots line up with an implementor's: the receiver, then `by`. */
    TEST_ASSERT_TRUE(s->has_self);
    TEST_ASSERT_EQUAL_INT(2, s->param_count);
    TEST_ASSERT_EQUAL_INT(1, iron_borrow_summary_slot(s, sig, 0));
}

/* ── Inferred summaries ──────────────────────────────────────────────────── */

#define INFER_TYPES                                                          \
    "object Counter {\n"                                                     \
    "    var n: Int\n"                                                       \
    "    var uses: Int\n"                                                    \
    "    init(n: Int) {\n"                                                   \
    "        self.n = n\n"                                                   \
    "        self.uses = 0\n"                                                \
    "    }\n"                                                                \
    "    func handle() -> *Int {\n"                                      \
    "        return self.n\n"                                               \
    "    }\n"                                                                \
    "    func count() -> Int {\n"                                            \
    "        return self.uses\n"                                             \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "object Slot {\n"                                                        \
    "    var p: ?*Int\n"                                                     \
    "    var items: [Int]\n"                                                 \
    "    init() {\n"                                                         \
    "        self.p = null\n"                                                \
    "        self.items = []\n"                                              \
    "    }\n"                                                                \
    "    func set(x: *Int) {\n"                                              \
    "        self.p = x\n"                                                   \
    "    }\n"                                                                \
    "    func get() -> ?*Int {\n"                                            \
    "        return self.p\n"                                                \
    "    }\n"                                                                \
    "    func add(v: Int) {\n"                                               \
    "        self.items.push(v)\n"                                           \
    "    }\n"                                                                \
    "}\n"                                                                    \
    "object Holder {\n"                                                      \
    "    val p: *Int\n"                                                      \
    "    init(p: *Int) {\n"                                                  \
    "        self.p = p\n"                                                   \
    "    }\n"                                                                \
    "}\n"

static Iron_BorrowResult *infer(const char *body) {
    static char src[8192];
    snprintf(src, sizeof(src), "%s%s", INFER_TYPES, body);
    Iron_BorrowResult *res = analyze(src, "src/main.iron");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags.error_count, body);
    return res;
}

static void expect_summary(Iron_BorrowResult *res, const char *name, const char *text) {
    TEST_ASSERT_EQUAL_STRING_MESSAGE(text, find(res, name)->summary, name);
}

void test_what_is_returned_and_what_is_not(void) {
    Iron_BorrowResult *res = infer(
        "func wrap(x: *Int) -> *Int {\n"
        "    return x\n"
        "}\n"
        "func pick(a: *Int, b: *Int, first: Bool) -> *Int {\n"
        "    if first {\n"
        "        return a\n"
        "    }\n"
        "    return b\n"
        "}\n"
        "func read(x: *Int) -> Int {\n"
        "    println(\"{x}\")\n"
        "    return 1\n"
        "}\n"
        "func replaced(x: *Int, y: *Int) -> *Int {\n"
        "    var r = x\n"
        "    r = y\n"
        "    return r\n"
        "}\n"
        "func main() {}\n");
    expect_summary(res, "wrap", "x>result");
    expect_summary(res, "pick", "a>result, b>result");
    expect_summary(res, "read", "none");
    /* Flow, not mention: `x` was overwritten before the return. */
    expect_summary(res, "replaced", "y>result");
    TEST_ASSERT_FALSE(find(res, "wrap")->summary_declared);
    /* The line of the callee that makes it so. */
    const Iron_BorrowSummary *s = summary(res, "wrap");
    TEST_ASSERT_EQUAL_INT(37 + 2, (int)s->params[0].cause[IRON_BORROW_FACT_TO_RESULT].line);
}

void test_the_receiver_and_what_it_keeps(void) {
    Iron_BorrowResult *res = infer("func main() {}\n");
    expect_summary(res, "Counter.handle", "&self>result");
    expect_summary(res, "Counter.count", "none");
    expect_summary(res, "Slot.set", "writes(self), x>self, replaces(x>self)");
    expect_summary(res, "Slot.get", "self>result");
    expect_summary(res, "Slot.add", "restructures(self)");
    expect_summary(res, "Holder.init", "p>self");
    /* A new object has no list anyone could be holding an element of. */
    expect_summary(res, "Slot.init", "none");
    /* `handle` gives out the receiver's own storage; `get` only what the
     * receiver holds, which may well outlive it. */
    const Iron_BorrowFunc *handle = find(res, "Counter.handle"), *get = find(res, "Slot.get");
    TEST_ASSERT_TRUE(iron_borrow_summary_direct(
        iron_borrow_summary_of(res->summaries, handle->decl), 0, IRON_BORROW_FACT_TO_RESULT));
    TEST_ASSERT_FALSE(iron_borrow_summary_direct(
        iron_borrow_summary_of(res->summaries, get->decl), 0, IRON_BORROW_FACT_TO_RESULT));
}

void test_stores_through_parameters(void) {
    Iron_BorrowResult *res = infer(
        "func put(var s: Slot, x: *Int) {\n"
        "    s.p = x\n"
        "}\n"
        "func swap_in(var dst: ?*Int, src: *Int) {\n"
        "    dst = src\n"
        "}\n"
        "func grow(var xs: [Int]) {\n"
        "    xs.push(1)\n"
        "}\n"
        "func look(xs: [Int]) -> Int {\n"
        "    return xs.len()\n"
        "}\n"
        "func main() {}\n");
    expect_summary(res, "put", "writes(s), x>s");
    expect_summary(res, "swap_in", "writes(dst), src>dst");
    expect_summary(res, "grow", "restructures(xs)");
    expect_summary(res, "look", "none");
}

/* A contract (borrow_contract.h) is a summary written as text and read
 * back: the items are the text's, and reading the text gives it again. */
void test_items_and_text_round_trip(void) {
    Iron_BorrowResult *res = infer(
        "func pick(a: *Int, b: *Int, first: Bool) -> *Int {\n"
        "    if first {\n"
        "        return a\n"
        "    }\n"
        "    return b\n"
        "}\n"
        "func put(var s: Slot, x: *Int) {\n"
        "    s.p = x\n"
        "}\n"
        "func main() {}\n");
    int checked = 0;
    for (int i = 0; i < res->count; i++) {
        const Iron_BorrowFunc *fn = &res->funcs[i];
        if (fn->group != IRON_BORROW_GROUP_PACKAGE || !fn->summary || !strcmp(fn->summary, "none"))
            continue;
        const char **items;
        Iron_Span *spans;
        int n = iron_borrow_summary_items(iron_borrow_summary_of(res->summaries, fn->decl), &arena,
                                          &items, &spans);
        char joined[1024] = "";
        for (int k = 0; k < n; k++) {
            if (k) strcat(joined, ", ");
            strcat(joined, items[k]);
        }
        TEST_ASSERT_EQUAL_STRING_MESSAGE(fn->summary, joined, fn->name);
        const char *why = NULL;
        Iron_BorrowSummary *back = iron_borrow_summary_parse(fn->decl, fn->summary, NULL, &arena, &why);
        TEST_ASSERT_NOT_NULL_MESSAGE(back, why ? why : fn->name);
        TEST_ASSERT_EQUAL_STRING_MESSAGE(fn->summary, iron_borrow_summary_text(back, &arena), fn->name);
        checked++;
    }
    TEST_ASSERT_TRUE(checked >= 4);
    /* Where each fact comes from: `pick` returns `a` on line 3 of the body. */
    const char **items;
    Iron_Span *spans;
    int n = iron_borrow_summary_items(summary(res, "pick"), &arena, &items, &spans);
    TEST_ASSERT_EQUAL_INT(2, n);
    TEST_ASSERT_EQUAL_STRING("a>result", items[0]);
    TEST_ASSERT_TRUE(spans[0].line > 0);
    /* Text the compiler does not write is refused, with the reason. */
    const char *why = NULL;
    TEST_ASSERT_NULL(iron_borrow_summary_parse(find(res, "pick")->decl, "c>result", NULL, &arena, &why));
    TEST_ASSERT_NOT_NULL(why);
    TEST_ASSERT_NOT_NULL(strstr(why, "`c`"));
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
}

void test_summaries_follow_calls(void) {
    Iron_BorrowResult *res = infer(
        "func wrap(x: *Int) -> *Int {\n"
        "    return x\n"
        "}\n"
        "func twice(x: *Int) -> *Int {\n"
        "    return wrap(x)\n"
        "}\n"
        "func chase(x: *Int, depth: Int) -> *Int {\n"
        "    if depth == 0 {\n"
        "        return x\n"
        "    }\n"
        "    return chase(x, depth - 1)\n"
        "}\n"
        "func even(x: *Int, n: Int) -> *Int {\n"
        "    if n == 0 {\n"
        "        return x\n"
        "    }\n"
        "    return odd(x, n - 1)\n"
        "}\n"
        "func odd(x: *Int, n: Int) -> *Int {\n"
        "    return even(x, n - 1)\n"
        "}\n"
        "func store(var s: Slot, x: *Int) {\n"
        "    s.set(x)\n"
        "}\n"
        "func grow(var xs: [Int]) {\n"
        "    xs.push(1)\n"
        "}\n"
        "func grow_more(var xs: [Int]) {\n"
        "    grow(xs)\n"
        "}\n"
        "func boxed(x: *Int) -> Holder {\n"
        "    return Holder(x)\n"
        "}\n"
        "func main() {}\n");
    expect_summary(res, "twice", "x>result");
    expect_summary(res, "chase", "x>result");
    /* Mutual recursion settles. */
    expect_summary(res, "even", "x>result");
    expect_summary(res, "odd", "x>result");
    expect_summary(res, "store", "writes(s), x>s");
    expect_summary(res, "grow_more", "restructures(xs)");
    /* What an `init` keeps in `self` is in the constructed value. */
    expect_summary(res, "boxed", "x>result");
}

void test_globals_and_long_lived_places(void) {
    Iron_BorrowResult *res = infer(
        "var total = 0\n"
        "var kept: ?*Int = null\n"
        "var log: [Int] = []\n"
        "func bump() {\n"
        "    total += 1\n"
        "}\n"
        "func peek() -> Int {\n"
        "    return total\n"
        "}\n"
        "func bump_twice() {\n"
        "    bump()\n"
        "    bump()\n"
        "}\n"
        "func stash(x: *Int) {\n"
        "    kept = x\n"
        "}\n"
        "func stash_too(x: *Int) {\n"
        "    stash(x)\n"
        "}\n"
        "func record(v: Int) {\n"
        "    log.push(v)\n"
        "}\n"
        "func both() -> Int {\n"
        "    record(1)\n"
        "    return peek()\n"
        "}\n"
        "func main() {}\n");
    /* The globals by name, sorted, and handed up to every caller. */
    expect_summary(res, "bump", "globals(r: total), globals(w: total)");
    expect_summary(res, "peek", "globals(r: total)");
    expect_summary(res, "bump_twice", "globals(r: total), globals(w: total)");
    expect_summary(res, "stash", "escapes(x), globals(w: kept)");
    expect_summary(res, "stash_too", "escapes(x), globals(w: kept)");
    expect_summary(res, "record", "restructures-shared(Int), globals(r: log), globals(w: log)");
    expect_summary(res, "both",
                   "restructures-shared(Int), globals(r: log total), globals(w: log)");
    /* Who touches it: the function whose body does, however far up. */
    const Iron_BorrowSummary *s = iron_borrow_summary_of(res->summaries, find(res, "both")->decl);
    TEST_ASSERT_EQUAL_INT(2, s->read_global_count);
    TEST_ASSERT_EQUAL_STRING("log", s->read_globals[0].name);
    TEST_ASSERT_EQUAL_STRING("record", s->read_globals[0].in);
    TEST_ASSERT_EQUAL_STRING("total", s->read_globals[1].name);
    TEST_ASSERT_EQUAL_STRING("peek", s->read_globals[1].in);
    TEST_ASSERT_NOT_NULL(s->read_globals[1].decl);
    TEST_ASSERT_FALSE(s->reads_globals);
    TEST_ASSERT_FALSE(s->writes_globals);
}

void test_a_method_that_changes_its_receiver_writes_the_global_it_is_called_on(void) {
    Iron_BorrowResult *res = infer(
        "var bag = Slot()\n"
        "var spare = 0\n"
        "func stock(v: Int) {\n"
        "    bag.add(v)\n"
        "}\n"
        "func look() -> ?*Int {\n"
        "    return bag.get()\n"
        "}\n"
        "func main() {}\n");
    expect_summary(res, "stock", "globals(r: bag), globals(w: bag)");
    /* `get` neither changes nor stores into its receiver. */
    TEST_ASSERT_EQUAL_INT(
        0, iron_borrow_summary_of(res->summaries, find(res, "look")->decl)->written_global_count);
}

void test_a_method_that_assigns_a_field_writes_the_global_it_is_called_on(void) {
    Iron_BorrowResult *res = infer(
        "var total = Counter(0)\n"
        "func used() {\n"
        "    total.uses = total.uses + 1\n"
        "}\n"
        "object Tally {\n"
        "    var n: Int\n"
        "    init(n: Int) {\n"
        "        self.n = n\n"
        "    }\n"
        "    func bump() {\n"
        "        self.n = self.n + 1\n"
        "    }\n"
        "    func twice() {\n"
        "        self.bump()\n"
        "        self.bump()\n"
        "    }\n"
        "    func read() -> Int {\n"
        "        return self.n\n"
        "    }\n"
        "}\n"
        "var tally = Tally(0)\n"
        "func poke(var t: Tally) {\n"
        "    t.n = 0\n"
        "}\n"
        "func through_method() {\n"
        "    tally.twice()\n"
        "}\n"
        "func through_pointer() {\n"
        "    poke(tally)\n"
        "}\n"
        "func reader() -> Int {\n"
        "    return tally.read()\n"
        "}\n"
        "func local_only() -> Int {\n"
        "    var t = Tally(0)\n"
        "    t.twice()\n"
        "    return t.read()\n"
        "}\n"
        "func main() {}\n");
    expect_summary(res, "Tally.bump", "writes(self)");
    expect_summary(res, "Tally.twice", "writes(self)");
    expect_summary(res, "Tally.read", "none");
    expect_summary(res, "poke", "writes(t)");
    expect_summary(res, "through_method", "globals(r: tally), globals(w: tally)");
    expect_summary(res, "through_pointer", "globals(r: tally), globals(w: tally)");
    expect_summary(res, "reader", "globals(r: tally)");
    expect_summary(res, "local_only", "none");
    /* The object an `init` builds is new. */
    expect_summary(res, "Counter.init", "none");
}

void test_what_a_block_of_a_library_touches(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary touches(r)\n"
        "extern func reads(n: Int)\n"
        "//iron:summary detaches, touches(w)\n"
        "extern func writes(n: Int)\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_BLOCK_READS, summary(res, "reads")->block_touches);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_BLOCK_WRITES, summary(res, "writes")->block_touches);
    TEST_ASSERT_EQUAL_STRING("detaches, touches(w)", find(res, "writes")->summary);
}

void test_declared_globals_by_name(void) {
    Iron_BorrowResult *res = analyze(
        "var seed = 1\n"
        "//iron:summary globals(w: seed hidden), globals(r: seed)\n"
        "extern func reseed(n: Int)\n"
        "//iron:summary globals(w)\n"
        "extern func unknown(n: Int)\n"
        "func through() {\n"
        "    reseed(1)\n"
        "    unknown(2)\n"
        "}\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "reseed");
    TEST_ASSERT_TRUE(s->declared);
    TEST_ASSERT_EQUAL_INT(2, s->written_global_count);
    /* A name the program does not declare is kept: a library's own global. */
    TEST_ASSERT_EQUAL_STRING("hidden", s->written_globals[0].name);
    TEST_ASSERT_NULL(s->written_globals[0].decl);
    TEST_ASSERT_NOT_NULL(s->written_globals[1].decl);
    TEST_ASSERT_FALSE(s->writes_globals);
    TEST_ASSERT_EQUAL_STRING("globals(r: seed), globals(w: hidden seed)",
                             find(res, "reseed")->summary);
    /* What cannot be named is handed up as it is. */
    TEST_ASSERT_EQUAL_STRING("globals(w), globals(r: seed), globals(w: hidden seed)",
                             find(res, "through")->summary);

    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();
    analyze("//iron:summary globals(x: seed)\n"
            "extern func bad(n: Int)\n"
            "//iron:summary globals(r: )\n"
            "extern func empty(n: Int)\n"
            "//iron:summary globals(w: 9lives)\n"
            "extern func digit(n: Int)\n"
            "func main() {}\n",
            STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(3, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("invalid item `globals(x: seed)`"));
    TEST_ASSERT_TRUE(has_message("names no global"));
    TEST_ASSERT_TRUE(has_message("`9lives` in `//iron:summary` is not the name of a global"));
}

/* #4122: what a lambda returns of what it captured, and not what it reads. */
void test_the_result_of_a_lambda_is_what_it_returns(void) {
    Iron_BorrowResult *res = infer(
        "func via(x: *Int, y: *Int) -> *Int {\n"
        "    val f = func() -> *Int {\n"
        "        println(\"{y}\")\n"
        "        return x\n"
        "    }\n"
        "    return f()\n"
        "}\n"
        "func kept(x: *Int, y: *Int) -> *Int {\n"
        "    var z = y\n"
        "    val f = func() { z = x }\n"
        "    f()\n"
        "    return z\n"
        "}\n"
        "func main() {}\n");
    expect_summary(res, "via", "x>result");
    expect_summary(res, "kept", "x>result");
}

void test_function_values_are_pessimistic(void) {
    Iron_BorrowResult *res = infer(
        "func apply(f: func(*Int) -> *Int, x: *Int) -> *Int {\n"
        "    return f(x)\n"
        "}\n"
        "func reader(x: *Int) -> func() -> Int {\n"
        "    return func() -> Int {\n"
        "        println(\"{x}\")\n"
        "        return 1\n"
        "    }\n"
        "}\n"
        "object Hook {\n"
        "    val f: func(*Int) -> *Int\n"
        "}\n"
        "func fire(h: Hook, x: *Int) -> *Int {\n"
        "    val g = h.f\n"
        "    return g(x)\n"
        "}\n"
        "func main() {}\n");
    /* Nothing is known of what `f` returns. What it keeps is the caller's
     * to answer for: the caller chose the function (B4). */
    expect_summary(res, "apply", "f>result, calls(f), x>result");
    /* A function value found anywhere else may keep what it is given, and
     * the call is one nothing here shows the function of (#1763). */
    expect_summary(res, "fire", "h>result, x>result, escapes(x), calls-unfollowed");
    /* The closure holds what it mentions. */
    expect_summary(res, "reader", "x>result");
}

void test_interface_call_joins_the_implementors(void) {
    Iron_BorrowResult *res = infer(
        "interface Source {\n"
        "    func give(x: *Int) -> *Int\n"
        "}\n"
        "object Same impl Source {\n"
        "    val k: Int\n"
        "    func give(x: *Int) -> *Int {\n"
        "        return x\n"
        "    }\n"
        "}\n"
        "object Own impl Source {\n"
        "    val cell: Int\n"
        "    func give(x: *Int) -> *Int {\n"
        "        return self.cell\n"
        "    }\n"
        "}\n"
        "func through(var s: Source, x: *Int) -> *Int {\n"
        "    return s.give(x)\n"
        "}\n"
        "func main() {}\n");
    expect_summary(res, "Same.give", "x>result");
    expect_summary(res, "Own.give", "&self>result");
    expect_summary(res, "through", "&s>result, x>result");
}

void test_a_declared_summary_is_not_inferred_over(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary p>result\n"
        "extern func strchr(p: Int, c: Int) -> Int\n"
        "//iron:noborrow\n"
        "func find_in(p: Int, c: Int) -> Int {\n"
        "    return strchr(p, c)\n"
        "}\n"
        "func main() {}\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_TRUE(find(res, "strchr")->summary_declared);
    TEST_ASSERT_EQUAL_STRING("p>result", find(res, "strchr")->summary);
    /* An Int carries nothing, so nothing flows to the caller's result. */
    TEST_ASSERT_EQUAL_STRING("none", find(res, "find_in")->summary);
}

/* Each visit to rotate exposes one more possible origin. Its callers must
 * keep their turns even when a module needs over 64 visits per function. */
void test_recursive_rotation_reaches_every_result_parameter(void) {
    enum { slots = 224, callers = 32 };
    Iron_StrBuf source = iron_strbuf_create(32768);
    iron_strbuf_appendf(&source, "func rotate(");
    for (int i = 0; i < slots; i++) iron_strbuf_appendf(&source, "p%d: *Int, ", i);
    iron_strbuf_appendf(&source, "n: Int) -> *Int {\n    if n == 0 {\n        return p0\n    }\n    return rotate(");
    for (int i = 0; i < slots; i++) iron_strbuf_appendf(&source, "p%d, ", (i + 1) % slots);
    iron_strbuf_appendf(&source, "n - 1)\n}\n");
    for (int f = 0; f < callers; f++) {
        iron_strbuf_appendf(&source, "func caller%d(p: *Int, n: Int) -> *Int {\n    return rotate(", f);
        for (int i = 0; i < slots; i++) iron_strbuf_append(&source, "p, ", 3);
        iron_strbuf_appendf(&source, "n)\n}\n");
    }
    iron_strbuf_appendf(&source, "func main() {}\n");
    Iron_BorrowResult *res = analyze(iron_strbuf_get(&source), "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "rotate");
    TEST_ASSERT_FALSE(s->incomplete);
    for (int i = 0; i < slots; i++) TEST_ASSERT_TRUE(s->params[i].to_result);
    iron_strbuf_free(&source);
}

void test_alias_of_implicit_receiver_carries_its_loans(void) {
    const char *src =
        "object Holder {\n    val p: *Int\n}\n"
        "patch object Holder {\n"
        "    func again() -> Holder {\n        val other = self\n        return other\n    }\n"
        "}\n"
        "func main() {}\n";
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), "prelude.iron",
                                              IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL, 8);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_NOT_NULL(r.borrow);
    const Iron_BorrowSummary *s = summary(r.borrow, "Holder.again");
    TEST_ASSERT_TRUE(s->params[0].to_result);
    TEST_ASSERT_FALSE(s->incomplete);
}

void test_literal_short_circuit_callback(void) {
    Iron_BorrowResult *res = analyze(
        "func sample(a: func() -> Bool, b: func() -> Bool) {\n"
        "    val first = false and a()\n    val second = true or a()\n"
        "    val third = true and b()\n}\n", "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_STRING("calls(b)", find(res, "sample")->summary);
}

void test_high_callback_preserves_uses_of_slot_zero(void) {
    Iron_StrBuf params = iron_strbuf_create(1024);
    for (int i = 0; i < 64; i++) iron_strbuf_appendf(&params, "p%d: Int, ", i);
    iron_strbuf_appendf(&params, "f: threadsafe func() -> Void");
    Iron_StrBuf src = iron_strbuf_create(3072);
    iron_strbuf_appendf(&src,
                        "func rd(%s) -> Int {\n    f()\n    return p0\n}\n"
                        "//iron:summary calls(f: p0)\nextern func rd_stub(%s) -> Int\n",
                        iron_strbuf_get(&params), iron_strbuf_get(&params));
    iron_strbuf_free(&params);
    Iron_BorrowResult *res = analyze(iron_strbuf_get(&src), STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_STRING("calls(f: p0)", find(res, "rd")->summary);
    TEST_ASSERT_EQUAL_STRING(find(res, "rd")->summary, find(res, "rd_stub")->summary);
    iron_strbuf_free(&src);
}

void test_restore_summary_names_its_point(void) {
    Iron_BorrowResult *res = analyze(
        "object ArenaSave { val n: Int }\n"
        "object Arena { val n: Int\n"
        " readonly func save() -> ArenaSave { return ArenaSave(0) }\n"
        " readonly func restore(point: ArenaSave) {}\n}\n"
        "//iron:summary resets(point)\n"
        "extern func restore_to(var a: Arena, point: ArenaSave)\n"
        "func checkpoint(var a: Arena) { val m = a.save()\n a.restore(m) }\n"
        "func rewind(var a: Arena, point: ArenaSave) { restore_to(a, point) }\n",
        STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_FALSE(summary(res, "checkpoint")->params[0].resets);
    TEST_ASSERT_FALSE(summary(res, "rewind")->params[0].resets);
    TEST_ASSERT_TRUE(summary(res, "rewind")->params[1].resets);
}

void test_callback_order_includes_scope_exit(void) {
    Iron_BorrowResult *res = analyze(
        "func read(n: Int) {}\n"
        "func early(p: Int, f: func() -> Void) {\n"
        "    defer f()\n    val n = p\n}\n"
        "func late(p: Int, f: func() -> Void) {\n"
        "    defer read(p)\n    defer f()\n}\n"
        "func main() {}\n", "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_STRING("calls(f)", find(res, "early")->summary);
    TEST_ASSERT_EQUAL_STRING("calls(f: p)", find(res, "late")->summary);
}

/* The objects a task left running reaches (#2555, #2557): declared on a
 * stub, and inferred for a function by how the task has them. */
void test_task_objects_are_read_and_printed(void) {
    static const char text[] = "task-reads(A), task-writes(B), task-locked(C), result-reads(D), "
                               "result-writes(E), result-locked(F)";
    char source[400];
    snprintf(source, sizeof(source),
             "//iron:summary %s\n"
             "extern func go(a: Int)\n"
             "//iron:summary task-reads()\n"
             "extern func bad(a: Int)\n"
             "func main() {}\n", text);
    Iron_BorrowResult *res = analyze(source, STDLIB_FILE);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_TRUE(has_message("invalid task fact `task-reads()`"));
    TEST_ASSERT_EQUAL_STRING(text, iron_borrow_summary_text(summary(res, "go"), &arena));
}

void test_task_objects_are_inferred(void) {
    Iron_BorrowResult *res = infer(
        "object Cell {\n    var v: Int\n    init() {\n        self.v = 0\n    }\n}\n"
        "object H {\n    val c: shared Cell\n}\n"
        "func reads(h: H) {\n"
        "    val c = h.c\n"
        "    spawn(\"a\") {\n        return c.v\n    }\n"
        "}\n"
        "func writes(h: H) {\n"
        "    val c = h.c\n"
        "    spawn(\"b\") {\n        c.v = 1\n        return 0\n    }\n"
        "}\n"
        "func relays(h: H) {\n    writes(h)\n}\n"
        "func hands(h: H) -> Task[Int] {\n"
        "    val c = h.c\n"
        "    val t = spawn(\"c\") {\n        return c.v\n    }\n"
        "    return t.take()\n"
        "}\n"
        "func waits(h: H) {\n"
        "    val c = h.c\n"
        "    val t = spawn(\"d\") {\n        return c.v\n    }\n"
        "    val v = await t\n"
        "}\n"
        "func hands_and_waits(h: H) {\n"
        "    val t = hands(h)\n"
        "    val v = await t\n"
        "}\n"
        "func hands_and_leaves(h: H) {\n"
        "    val t = hands(h)\n"
        "}\n"
        "func own() {\n"
        "    val c = shared Cell()\n"
        "    spawn(\"e\") {\n        c.v = 1\n        return 0\n    }\n"
        "}\n"
        "func relays_own() {\n    writes(H(shared Cell()))\n}\n"
        "func main() {}\n");
    static const struct { const char *name; Iron_TaskFactKind kind; bool has; } want[] = {
        { "reads", IRON_TASK_READS, true },          { "reads", IRON_TASK_WRITES, false },
        { "writes", IRON_TASK_WRITES, true },        { "relays", IRON_TASK_WRITES, true },
        { "hands", IRON_TASK_RESULT_READS, true },   { "hands", IRON_TASK_READS, false },
        { "waits", IRON_TASK_READS, false },         { "waits", IRON_TASK_RESULT_READS, false },
        { "hands_and_waits", IRON_TASK_READS, false },
        { "hands_and_leaves", IRON_TASK_READS, true },
        { "own", IRON_TASK_WRITES, false },          { "relays_own", IRON_TASK_WRITES, false },
    };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        const Iron_BorrowSummary *s = summary(res, want[i].name);
        bool has = false;
        for (int k = 0; k < s->task_fact_count; k++)
            has |= s->task_facts[k].kind == want[i].kind && strcmp(s->task_facts[k].name, "Cell") == 0;
        TEST_ASSERT_EQUAL_MESSAGE(want[i].has, has, want[i].name);
    }
}

/* A task whose every access is made with the lock of the object held says so
 * (#3702), beside the plain fact of a task under no lock. The text, which a
 * stub states, has the plain fact alone, once: read back, it refuses more.
 * (What a function tells is in inner_lock_matrix.py: this program has no
 * standard library, and so no lock.) */
void test_task_objects_under_their_own_lock(void) {
    Iron_Span at = { 0 };
    Iron_BorrowSummary held = { 0 }, both = { 0 };
    TEST_ASSERT_TRUE(iron_borrow_add_task_fact(&held, IRON_TASK_WRITES, "Cell", true, at, &arena));
    TEST_ASSERT_FALSE(iron_borrow_add_task_fact(&held, IRON_TASK_WRITES, "Cell", true, at, &arena));
    TEST_ASSERT_EQUAL_STRING("task-writes(Cell)", iron_borrow_summary_text(&held, &arena));
    TEST_ASSERT_TRUE(iron_borrow_add_task_fact(&both, IRON_TASK_WRITES, "Cell", false, at, &arena));
    TEST_ASSERT_TRUE(iron_borrow_add_task_fact(&both, IRON_TASK_WRITES, "Cell", true, at, &arena));
    TEST_ASSERT_TRUE(iron_borrow_add_task_fact(&both, IRON_TASK_WRITES, "Bell", true, at, &arena));
    TEST_ASSERT_FALSE(iron_borrow_add_task_fact(&both, IRON_TASK_WRITES, "Cell", false, at, &arena));
    TEST_ASSERT_EQUAL_INT(3, both.task_fact_count);
    TEST_ASSERT_TRUE(both.task_facts[0].alone);
    TEST_ASSERT_FALSE(both.task_facts[1].alone);
    TEST_ASSERT_TRUE(both.task_facts[2].alone);
    TEST_ASSERT_EQUAL_STRING("task-writes(Bell), task-writes(Cell)", iron_borrow_summary_text(&both, &arena));
}

/* `detaches` (6.9.9): a task the function does not await on every way out
 * (#1140). The await must run in the body the spawn is written in. */
void test_detaches_needs_a_task_not_awaited_on_some_way_out(void) {
    Iron_BorrowResult *res = analyze(
        "func awaited() {\n"
        "    val t = spawn(\"a\") {\n        return 1\n    }\n"
        "    val v = await t\n"
        "}\n"
        "func both(c: Bool) -> Int {\n"
        "    val t = spawn(\"b\") {\n        return 1\n    }\n"
        "    if c {\n        return await t\n    }\n"
        "    return await t\n"
        "}\n"
        "func early(c: Bool) -> Int {\n"
        "    val t = spawn(\"c\") {\n        return 1\n    }\n"
        "    if c {\n        return 0\n    }\n"
        "    return await t\n"
        "}\n"
        "func each() {\n"
        "    for i in range(3) {\n"
        "        val t = spawn(\"d\") {\n            return i\n        }\n"
        "        val v = await t\n"
        "    }\n"
        "}\n"
        "func skipped() {\n"
        "    var i = 0\n"
        "    while true {\n"
        "        val t = spawn(\"e\") {\n            return 1\n        }\n"
        "        i += 1\n"
        "        if i == 1 {\n            continue\n        }\n"
        "        val v = await t\n"
        "        break\n"
        "    }\n"
        "}\n"
        "func handed() -> Task[Int] {\n"
        "    val t = spawn(\"f\") {\n        return 1\n    }\n"
        "    return t.take()\n"
        "}\n"
        "func run(f: func() -> Int) -> Int {\n    return f()\n}\n"
        "func later() -> Int {\n"
        "    val t = spawn(\"g\") {\n        return 1\n    }\n"
        "    return run(func() -> Int {\n        return await t\n    })\n"
        "}\n"
        "func inner() {\n"
        "    val t = spawn(\"h\") {\n"
        "        val u = spawn(\"i\") {\n            return 2\n        }\n"
        "        return await u\n"
        "    }\n"
        "    val v = await t\n"
        "}\n"
        "func unbound() {\n"
        "    spawn(\"j\") {\n        return 1\n    }\n"
        "}\n"
        "func calls_awaited() {\n    awaited()\n}\n"
        "func calls_early() {\n    val n = early(true)\n}\n"
        "func main() {}\n", "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_FALSE(summary(res, "awaited")->detaches);
    TEST_ASSERT_FALSE(summary(res, "both")->detaches);
    TEST_ASSERT_TRUE(summary(res, "early")->detaches);
    TEST_ASSERT_FALSE(summary(res, "each")->detaches);
    /* The task of the first turn lost its handle at `continue`. */
    TEST_ASSERT_TRUE(summary(res, "skipped")->detaches);
    TEST_ASSERT_TRUE(summary(res, "handed")->detaches);
    TEST_ASSERT_TRUE(summary(res, "later")->detaches);
    TEST_ASSERT_FALSE(summary(res, "inner")->detaches);
    TEST_ASSERT_TRUE(summary(res, "unbound")->detaches);
    TEST_ASSERT_FALSE(summary(res, "calls_awaited")->detaches);
    TEST_ASSERT_TRUE(summary(res, "calls_early")->detaches);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_task_objects_are_read_and_printed);
    RUN_TEST(test_task_objects_are_inferred);
    RUN_TEST(test_task_objects_under_their_own_lock);
    RUN_TEST(test_detaches_needs_a_task_not_awaited_on_some_way_out);
    RUN_TEST(test_literal_short_circuit_callback);
    RUN_TEST(test_high_callback_preserves_uses_of_slot_zero);
    RUN_TEST(test_alias_of_implicit_receiver_carries_its_loans);
    RUN_TEST(test_recursive_rotation_reaches_every_result_parameter);
    RUN_TEST(test_callback_order_includes_scope_exit);
    RUN_TEST(test_restore_summary_names_its_point);
    RUN_TEST(test_call_order_guarded_and_stale_are_read_and_printed);
    RUN_TEST(test_call_order_is_inferred_into_the_text);
    RUN_TEST(test_main_thread_is_read_printed_and_inferred);
    RUN_TEST(test_calls_names_parameters);
    RUN_TEST(test_a_stale_element_left_in_caller_storage_is_inferred);
    RUN_TEST(test_shared_list_and_function_value_effects_reach_the_caller);
    RUN_TEST(test_every_item_is_read);
    RUN_TEST(test_default_and_none);
    RUN_TEST(test_methods_of_a_stub);
    RUN_TEST(test_malformed_items);
    RUN_TEST(test_result_needs_a_result);
    RUN_TEST(test_only_on_a_function_without_a_body);
    RUN_TEST(test_an_empty_body_in_stdlib_code_is_a_runtime_function);
    RUN_TEST(test_user_code_declares_no_summary);
    RUN_TEST(test_a_stdlib_name_does_not_make_a_stdlib_file);
    RUN_TEST(test_a_user_summary_is_not_used);
    RUN_TEST(test_not_on_an_interface_method);
    RUN_TEST(test_not_on_another_declaration);
    RUN_TEST(test_an_error_whatever_the_mode);
    RUN_TEST(test_another_hint_is_not_a_summary);
    RUN_TEST(test_own_storage_is_spelled_with_an_ampersand);
    RUN_TEST(test_an_ampersand_needs_a_name);
    RUN_TEST(test_join_is_the_union);
    RUN_TEST(test_interface_signatures_have_an_entry);
    RUN_TEST(test_what_is_returned_and_what_is_not);
    RUN_TEST(test_the_receiver_and_what_it_keeps);
    RUN_TEST(test_stores_through_parameters);
    RUN_TEST(test_summaries_follow_calls);
    RUN_TEST(test_items_and_text_round_trip);
    RUN_TEST(test_globals_and_long_lived_places);
    RUN_TEST(test_a_method_that_changes_its_receiver_writes_the_global_it_is_called_on);
    RUN_TEST(test_a_method_that_assigns_a_field_writes_the_global_it_is_called_on);
    RUN_TEST(test_writes_and_lent_are_read_and_printed);
    RUN_TEST(test_handle_items_are_read_and_printed);
    RUN_TEST(test_tensor_items_are_read_and_printed);
    RUN_TEST(test_payload_items_are_read_and_printed);
    RUN_TEST(test_payload_items_are_inferred);
    RUN_TEST(test_handle_items_are_inferred);
    RUN_TEST(test_fixed_ways_are_inferred);
    RUN_TEST(test_parts_and_choices_are_inferred);
    RUN_TEST(test_replaces_is_read_printed_and_inferred);
    RUN_TEST(test_result_into_a_function_without_a_result_is_rejected);
    RUN_TEST(test_what_a_block_of_a_library_touches);
    RUN_TEST(test_declared_globals_by_name);
    RUN_TEST(test_calls_unfollowed_is_read_printed_and_inferred);
    RUN_TEST(test_the_result_of_a_lambda_is_what_it_returns);
    RUN_TEST(test_function_values_are_pessimistic);
    RUN_TEST(test_interface_call_joins_the_implementors);
    RUN_TEST(test_a_declared_summary_is_not_inferred_over);
    return UNITY_END();
}
