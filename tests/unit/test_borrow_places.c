/* test_borrow_places.c — the elements, fields and entries of a local
 * aggregate that does not escape (#1110): which places a function has,
 * which expression stores into, reads or ends each, and which uses give a
 * local up. */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow_config.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_places.h"
#include "util/arena.h"
#include "diagnostics/diagnostics.h"
#include "stb_ds.h"

#include <stdio.h>
#include <string.h>

static Iron_Arena    arena;
static Iron_DiagList diags;

void setUp(void) {
    iron_borrow_config_set_default(IRON_BORROW_OFF);   /* what a build without the checker says */
    arena = iron_arena_create(262144);
    diags = iron_diaglist_create();
}

void tearDown(void) {
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

#define TYPES                                   \
    "object Cell {\n val v: Int\n readonly func get() -> Int { return self.v }\n}\n" \
    "object Pair { val c: Cell }\n"             \
    "object CellView { val p: *Cell }\n"            \
    "object Hook { val f: func(Int) -> Int }\n" \
    "object Two { val a: *Cell\n val n: Int }\n" \
    "object Made {\n"                           \
    "    val p: *Cell\n"                        \
    "    init(p: *Cell) { self.p = p }\n"       \
    "}\n"                                       \
    "func keep(xs: [*Cell]) {}\n"               \
    "func id(p: *Cell) -> *Cell { return p }\n"   \
    "object Map[K, V] {}\n"                    \
    "func n_of(t: Two) -> Int { return t.n }\n" \
    "func reset(var p: *Cell, q: *Cell) { p = q }\n"

static Iron_Program *program;

static Iron_Node *func_named(const char *name) {
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (d->kind == IRON_NODE_FUNC_DECL && strcmp(((Iron_FuncDecl *)d)->name, name) == 0)
            return d;
    }
    TEST_FAIL_MESSAGE(name);
    return NULL;
}

typedef struct {
    const Iron_LocalPlaces *p;
    char out[1024];
} Trace;

static const char *use_name(Iron_PlaceUse u) {
    switch (u) {
        case IRON_PLACE_THROUGH: return "through";
        case IRON_PLACE_CALL:    return "call";
        case IRON_PLACE_COPY:    return "copy";
        case IRON_PLACE_PUT:     return "put";
        case IRON_PLACE_REMOVE:  return "remove";
        case IRON_PLACE_CLEAR:   return "clear";
        case IRON_PLACE_EVERY:   return "every";
        case IRON_PLACE_NO_USE:
        case IRON_PLACE_USE_COUNT: break;
    }
    return "?";
}

static void say(Trace *t, const char *what) {
    if (t->out[0]) strncat(t->out, " ", sizeof(t->out) - strlen(t->out) - 1);
    strncat(t->out, what, sizeof(t->out) - strlen(t->out) - 1);
}

static bool trace_visit(Iron_Visitor *v, Iron_Node *n) {
    Trace *t = v->ctx;
    char buf[160];
    int store = iron_place_store(t->p, n);
    if (store >= 0) {
        snprintf(buf, sizeof(buf), "%s=", iron_place_at(t->p, store)->name);
        say(t, buf);
    }
    Iron_PlaceEvent ev = iron_place_event(t->p, n);
    if (ev.use == IRON_PLACE_CLEAR || ev.use == IRON_PLACE_EVERY) {
        say(t, use_name(ev.use));
    } else if (ev.use != IRON_PLACE_NO_USE) {
        /* The part of the part that is read, when it is not the whole. */
        const char *sub = ev.top && ev.top != n && ev.top->kind == IRON_NODE_FIELD_ACCESS
                              ? ((const Iron_FieldAccess *)ev.top)->field : NULL;
        snprintf(buf, sizeof(buf), "%s:%s%s%s", iron_place_at(t->p, ev.slot)->name,
                 use_name(ev.use), sub ? "." : "", sub ? sub : "");
        say(t, buf);
    }
    return true;
}

/* The places of `f` in declaration order, then what each expression does,
 * in tree order: "places: xs[0] xs[1] | xs[0]= xs[1]= xs[1]:through". */
static const char *places_of(const char *body) {
    static char result[2048];
    char src[4096];
    snprintf(src, sizeof(src), "%s%s", TYPES, body);
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), "places.iron",
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.program);
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].level == IRON_DIAG_ERROR)
            printf("line %d: %s\n", (int)diags.items[i].span.line, diags.items[i].message);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags.error_count, body);
    program = r.program;
    Iron_Node *fn = func_named("f");
    Iron_FlowBindings *b = iron_flow_bindings(fn, &arena);
    Iron_LocalPlaces *p = iron_local_places(fn, b, program, NULL, NULL, NULL, &arena);
    snprintf(result, sizeof(result), "places:");
    for (int i = 0; i < iron_place_count(p); i++) {
        strncat(result, " ", sizeof(result) - strlen(result) - 1);
        strncat(result, iron_place_at(p, i)->name, sizeof(result) - strlen(result) - 1);
    }
    Trace t = { p, "" };
    Iron_Visitor v = { &t, trace_visit, NULL };
    iron_ast_walk(fn, &v);
    strncat(result, " | ", sizeof(result) - strlen(result) - 1);
    strncat(result, t.out, sizeof(result) - strlen(result) - 1);
    return result;
}

/* ── Lists ───────────────────────────────────────────────────────────────── */

void test_literal_and_appended_elements_each_have_a_place(void) {
    TEST_ASSERT_EQUAL_STRING(
        "places: xs[0] xs[1] xs[2] | xs[0]= xs[1]= xs[2]= xs[0]:copy xs[1]:through",
        places_of("func f() -> Int {\n"
                  "    val a = Cell(1)\n"
                  "    val b = Cell(2)\n"
                  "    var xs: [*Cell] = [a, b]\n"
                  "    {\n"
                  "        xs.push(id(a))\n"
                  "    }\n"
                  "    val n = xs.len()\n"
                  "    val one = 1\n"
                  "    val i = one\n"
                  "    val p = xs[0]\n"
                  "    return xs[i].v + n + p.v\n"
                  "}\n"));
}

void test_a_read_past_the_last_store_names_no_place(void) {
    TEST_ASSERT_EQUAL_STRING(
        "places: xs[0] | xs[0]=",
        places_of("func f() -> Int {\n"
                  "    val a = Cell(1)\n"
                  "    val xs = [CellView(a)]\n"
                  "    return xs[3].p.v\n"
                  "}\n"));
}

void test_a_part_held_by_value_is_read_through_its_pointer_field(void) {
    TEST_ASSERT_EQUAL_STRING(
        "places: xs[0] | xs[0]= xs[0]:through.a xs[0]:copy.n xs[0]:through.a",
        places_of("func f() -> Int {\n"
                  "    val a = Cell(1)\n"
                  "    val xs = [Two(a, 3)]\n"
                  "    return xs[0].a.v + xs[0].n + xs[0].a.get()\n"
                  "}\n"));
}

void test_a_called_element(void) {
    TEST_ASSERT_EQUAL_STRING(
        "places: fs[0] | fs[0]= fs[0]:call",
        places_of("func f() -> Int {\n"
                  "    val fs = [func(x: Int) -> Int { return x + 1 }]\n"
                  "    return fs[0](2)\n"
                  "}\n"));
}

/* Each of these may change, copy away or restructure the list, or reads
 * it at an index that names no one element: the list has no places. */
void test_uses_that_give_a_list_up(void) {
    static const char *cases[] = {
        /* an index that is not a constant */
        "func f(i: Int) -> Int {\n val a = Cell(1)\n val xs = [CellView(a)]\n return xs[i].p.v\n}\n",
        /* passed on */
        "func f() -> Int {\n val a = Cell(1)\n val xs = [id(a)]\n keep(xs)\n return xs[0].v\n}\n",
        /* copied */
        "func f() -> Int {\n val a = Cell(1)\n val xs = [id(a)]\n val ys = xs.copy()\n return xs[0].v + ys.len()\n}\n",
        /* appended under a condition */
        "func f(c: Bool) -> Int {\n val a = Cell(1)\n var xs: [*Cell] = []\n"
        " if c { xs.push(id(a)) }\n return xs[0].v\n}\n",
        /* appended in a loop */
        "func f() -> Int {\n val a = Cell(1)\n var xs: [*Cell] = []\n"
        " for i in range(2) { xs.push(id(a)) }\n return xs[0].v\n}\n",
        /* restructured */
        "func f() -> Int {\n val a = Cell(1)\n var xs = [id(a)]\n xs.pop()\n return 0\n}\n",
        /* an element assigned */
        "func f() -> Int {\n val a = Cell(1)\n var xs = [id(a)]\n xs[0] = id(a)\n return xs[0].v\n}\n",
        /* a method called on an element held by value */
        "func f() -> Int {\n val xs = [Pair(Cell(1))]\n return xs[0].c.get()\n}\n",
        /* the address of a part held by value */
        "func f() -> Int {\n val xs = [Pair(Cell(1))]\n return id(xs[0].c).v\n}\n",
        /* iterated */
        "func f() -> Int {\n val a = Cell(1)\n val xs = [id(a)]\n var n = 0\n"
        " for p in xs { n = n + p.v }\n return n\n}\n",
        /* read in a defer */
        "func f() -> Int {\n val a = Cell(1)\n val xs = [id(a)]\n"
        " defer println(\"{xs[0].v}\")\n return 0\n}\n",
        /* given to a `var` parameter, which may replace it */
        "func f() -> Int {\n val a = Cell(1)\n val b = Cell(2)\n var xs = [id(a)]\n"
        " reset(xs[0], b)\n return xs[0].v\n}\n",
        /* appended in a loop body */
        "func f() -> Int {\n val a = Cell(1)\n var xs: [*Cell] = []\n var i = 0\n"
        " while i < 2 { xs.push(id(a))\n i = i + 1 }\n return xs[0].v\n}\n",
        /* read in a task */
        "func f() -> Int {\n val a = Cell(1)\n val xs = [id(a)]\n"
        " val t = spawn(\"job\") { return xs[0].v }\n return await t\n}\n",
        /* reassigned */
        "func f() -> Int {\n val a = Cell(1)\n var xs = [id(a)]\n xs = [id(a)]\n return xs[0].v\n}\n",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        tearDown();
        setUp();
        TEST_ASSERT_EQUAL_STRING_MESSAGE("places: | ", places_of(cases[i]), cases[i]);
    }
}

/* ── Objects ─────────────────────────────────────────────────────────────── */

/* A local declared in a closure is the closure's: not followed when the
 * function around it is the root. */
void test_a_local_of_a_nested_closure(void) {
    TEST_ASSERT_EQUAL_STRING(
        "places: | ",
        places_of("func f() -> Int {\n"
                  "    val g = func() -> Int {\n"
                  "        val a = Cell(1)\n"
                  "        val xs = [id(a)]\n"
                  "        return xs[0].v\n"
                  "    }\n"
                  "    return g()\n"
                  "}\n"));
}

/* An access written before the element is appended names no place. */
void test_an_access_before_the_append(void) {
    TEST_ASSERT_EQUAL_STRING(
        "places: xs[0] | xs[0]=",
        places_of("func f() -> Int {\n"
                  "    val a = Cell(1)\n"
                  "    var xs: [*Cell] = []\n"
                  "    var n = 0\n"
                  "    if xs.len() > 0 { n = xs[0].v }\n"
                  "    xs.push(id(a))\n"
                  "    return n\n"
                  "}\n"));
}

void test_fields_of_a_positional_construction(void) {
    TEST_ASSERT_EQUAL_STRING(
        "places: t.a t.n | t.a= t.n= t.a:through t.n:copy",
        places_of("func f() -> Int {\n"
                  "    val c = Cell(1)\n"
                  "    val t = Two(c, 2)\n"
                  "    return t.a.v + t.n\n"
                  "}\n"));
}

/* A field of function type called through the object (#196). */
void test_a_called_field(void) {
    TEST_ASSERT_EQUAL_STRING(
        "places: h.f | h.f= h.f:call",
        places_of("func f() -> Int {\n"
                  "    val h = Hook(func(x: Int) -> Int { return x + 1 })\n"
                  "    return h.f(2)\n"
                  "}\n"));
}

void test_uses_that_give_an_object_up(void) {
    static const char *cases[] = {
        /* built by an init */
        "func f() -> Int {\n val c = Cell(1)\n val m = Made(c)\n return m.p.v\n}\n",
        /* passed on */
        "func f() -> Int {\n val c = Cell(1)\n val t = Two(c, 2)\n return n_of(t)\n}\n",
        /* read in a closure */
        "func f() -> Int {\n val c = Cell(1)\n val t = Two(c, 2)\n val g = func() -> Int { return t.n }\n return g()\n}\n",
        /* copied */
        "func f() -> Int {\n val c = Cell(1)\n val t = Two(c, 2)\n val u = t\n return u.n\n}\n",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        tearDown();
        setUp();
        TEST_ASSERT_EQUAL_STRING_MESSAGE("places: | ", places_of(cases[i]), cases[i]);
    }
}

/* ── Maps ────────────────────────────────────────────────────────────────── */

void test_entries_by_literal_key(void) {
    TEST_ASSERT_EQUAL_STRING(
        "places: m[4] m[7] | m[4]:put m[4]= m[7]:put m[7]= m[7]:remove clear",
        places_of("func f() {\n"
                  "    val c = Cell(1)\n"
                  "    var m = Map[Int, CellView]()\n"
                  "    m.put(4, CellView(c))\n"
                  "    {\n"
                  "        m.put(7, CellView(c))\n"
                  "        val k = 7\n"
                  "        m.remove(k)\n"
                  "    }\n"
                  "    m.clear()\n"
                  "}\n"));
}

void test_entries_under_one_key_binding(void) {
    TEST_ASSERT_EQUAL_STRING(
        "places: m[k] | m[k]:put m[k]= m[k]:remove",
        places_of("func f(k: Int) {\n"
                  "    val c = Cell(1)\n"
                  "    var m = Map[Int, CellView]()\n"
                  "    m.put(k, CellView(c))\n"
                  "    m.remove(k)\n"
                  "}\n"));
}

void test_uses_that_give_a_map_up(void) {
    static const char *cases[] = {
        /* a literal and a bound key may be the same entry */
        "func f(k: Int) {\n val c = Cell(1)\n var m = Map[Int, CellView]()\n"
        " m.put(k, CellView(c))\n m.remove(4)\n}\n",
        /* two bindings may be the same key */
        "func f(j: Int, k: Int) {\n val c = Cell(1)\n var m = Map[Int, CellView]()\n"
        " m.put(k, CellView(c))\n m.remove(j)\n}\n",
        /* changed under a condition */
        "func f(b: Bool) {\n val c = Cell(1)\n var m = Map[Int, CellView]()\n"
        " if b { m.put(1, CellView(c)) }\n}\n",
        /* read */
        "func f() {\n val c = Cell(1)\n var m = Map[Int, CellView]()\n"
        " m.put(1, CellView(c))\n val n = m.len()\n}\n",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        tearDown();
        setUp();
        TEST_ASSERT_EQUAL_STRING_MESSAGE("places: | ", places_of(cases[i]), cases[i]);
    }
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_literal_and_appended_elements_each_have_a_place);
    RUN_TEST(test_a_read_past_the_last_store_names_no_place);
    RUN_TEST(test_a_part_held_by_value_is_read_through_its_pointer_field);
    RUN_TEST(test_a_called_element);
    RUN_TEST(test_uses_that_give_a_list_up);
    RUN_TEST(test_a_local_of_a_nested_closure);
    RUN_TEST(test_an_access_before_the_append);
    RUN_TEST(test_fields_of_a_positional_construction);
    RUN_TEST(test_a_called_field);
    RUN_TEST(test_uses_that_give_an_object_up);
    RUN_TEST(test_entries_by_literal_key);
    RUN_TEST(test_entries_under_one_key_binding);
    RUN_TEST(test_uses_that_give_a_map_up);
    return UNITY_END();
}
