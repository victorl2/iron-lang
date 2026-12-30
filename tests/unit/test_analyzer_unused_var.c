/* Phase 17 Wave 0: TDD scaffold for VAL-05 (unused var binding) +
 * VAL-06 (unused var parameter).
 *
 * Authored RED first; flips GREEN once Plan 17-02 lands
 * IRON_WARN_UNUSED_VAR=613 + IRON_WARN_UNUSED_VAR_PARAM=614 and the new
 * src/analyzer/unused_var.c pass with dispatcher wiring in
 * src/analyzer/analyzer.c. */
#include "unity.h"
#include "analyzer/analyzer.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"
#include "stb_ds.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static Iron_Arena    arena;
static Iron_DiagList diags;

void setUp(void) {
    arena = iron_arena_create(131072);
    diags = iron_diaglist_create();
}

void tearDown(void) {
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

static void analyze_src(const char *src) {
    Iron_AnalyzeResult r = iron_analyze_buffer(
        src, strlen(src), "test.iron",
        IRON_ANALYSIS_MODE_CLI,
        &arena, &diags, NULL,
        0);
    (void)r;
}
static int count_with_code(int target) {
    int n = 0;
    for (int i = 0; i < arrlen(diags.items); i++) {
        if (diags.items[i].code == target) n++;
    }
    return n;
}
static const char *first_msg_with_code(int target) {
    for (int i = 0; i < arrlen(diags.items); i++) {
        if (diags.items[i].code == target) return diags.items[i].message;
    }
    return NULL;
}

/* ── VAL-05 (var binding) ─────────────────────────────────────────── */

void test_val_05_unused_var_warn(void) {
    analyze_src("func main() {\n    var x = 5\n    println(\"x\")\n}\n");
    TEST_ASSERT_GREATER_THAN_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}
void test_val_05_warn_message(void) {
    analyze_src("func main() {\n    var x = 5\n    println(\"x\")\n}\n");
    const char *m = first_msg_with_code(IRON_WARN_UNUSED_VAR);
    TEST_ASSERT_NOT_NULL(m);
    TEST_ASSERT_NOT_NULL(strstr(m, "never reassigned"));
}
void test_val_05_used_var_no_warn(void) {
    analyze_src("func main() {\n    var x = 5\n    x = 10\n    println(\"{x}\")\n}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}
void test_val_05_changed_by_lambda_in_arena_expression_no_warn(void) {
    /* `heap(in: EXPR) T()`: what a lambda in EXPR captures counts (#3131). */
    analyze_src("object Node {\n    var size: Int\n    init(size: Int) { self.size = size }\n}\n"
                "func pick(a: Arena, f: func() -> Void) -> Arena {\n    f()\n    return a\n}\n"
                "func main() {\n    val a = Arena(64)\n    var n = 5\n"
                "    val node = heap(in: pick(a, func() -> Void { n += 1 })) Node(3)\n"
                "    println(\"{node.size} {n}\")\n}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}
void test_val_05_conditional_write_no_warn(void) {
    /* Any-write-anywhere semantics per RESEARCH Pitfall 2.
     * Conditional reassignment counts as "used" — no warning. */
    analyze_src(
        "func main(cond: Bool) {\n"
        "    var x = 5\n"
        "    if cond { x = 10 }\n"
        "    println(\"{x}\")\n"
        "}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}
void test_val_05_compound_assign_counts(void) {
    analyze_src("func main() {\n    var x = 5\n    x += 1\n    println(\"{x}\")\n}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}
void test_val_05_field_write_keeps_var(void) {
    /* A field write needs a mutable binding: `val p` would fail E0234
     * ("cannot mutate field on immutable receiver"), so W0613 must not
     * suggest `val` here. */
    analyze_src(
        "object Point { var x: Int; var y: Int; init() { self.x = 0; self.y = 0 } }\n"
        "func main() {\n"
        "    var p = Point()\n"
        "    p.x = 3\n"
        "    println(\"{p.x}\")\n"
        "}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}
void test_val_05_mutating_method_call_keeps_var(void) {
    /* A mutating (default-tier) method call needs a mutable binding:
     * `val c` would fail E0235, so W0613 must not suggest `val`. */
    analyze_src(
        "object Counter {\n"
        "    var n: Int\n"
        "    init() {\n"
        "        self.n = 0\n"
        "    }\n"
        "    func bump() {\n"
        "        self.n = self.n + 1\n"
        "    }\n"
        "}\n"
        "func main() {\n"
        "    var c = Counter()\n"
        "    c.bump()\n"
        "    println(\"{c.n}\")\n"
        "}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}
void test_val_05_readonly_method_call_still_warns(void) {
    /* A readonly method call works on a `val`, so the warning stays. */
    analyze_src(
        "object Counter {\n"
        "    var n: Int\n"
        "    init() {\n"
        "        self.n = 0\n"
        "    }\n"
        "    readonly func get() -> Int {\n"
        "        return self.n\n"
        "    }\n"
        "}\n"
        "func main() {\n"
        "    var c = Counter()\n"
        "    println(\"{c.get()}\")\n"
        "}\n");
    TEST_ASSERT_GREATER_THAN_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}
void test_val_05_suggested_val_empty_list_compiles(void) {
    /* A list that is pushed must stay `var` (list mutators need a mutable
     * binding, #174), so W0613 must not suggest `val` for it; the annotated
     * empty literal typechecks. */
    analyze_src(
        "func main() {\n"
        "    var xs: [Int] = []\n"
        "    xs.push(1)\n"
        "    println(\"{len(xs)}\")\n"
        "}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_ERR_EMPTY_LITERAL_NO_TYPE));
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
}

/* The method still requires var when the list kind rules it out (#1677).
 * A read on the same kind of list must leave the warning alone. */
static void check_rejected_call(const char *type, const char *call, int error, int warns) {
    char src[512];
    snprintf(src, sizeof(src),
             "func f(var ys: [%s]) { ys.%s }\n"
             "func main() {\n"
             "    var xs: [%s] = [1, 2, 3]\n"
             "    xs.%s\n"
             "    println(\"{xs.len()}\")\n"
             "}\n", type, call, type, call);
    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();
    analyze_src(src);
    TEST_ASSERT_EQUAL_INT_MESSAGE(2, count_with_code(error), src);
    TEST_ASSERT_EQUAL_INT_MESSAGE(2, diags.error_count, src);
    TEST_ASSERT_EQUAL_INT_MESSAGE(warns, count_with_code(IRON_WARN_UNUSED_VAR), src);
    TEST_ASSERT_EQUAL_INT_MESSAGE(warns, count_with_code(IRON_WARN_UNUSED_VAR_PARAM), src);
}

void test_rejected_list_mutation_keeps_var(void) {
    const char *unordered[] = {
        "reverse()", "remove(0)", "insert(0, 9)", "pop()", "set(0, 8)", "set_unchecked(0, 8)"
    };
    for (size_t i = 0; i < sizeof(unordered) / sizeof(unordered[0]); i++)
        check_rejected_call("Int, unordered", unordered[i], IRON_ERR_UNORDERED_POSITION, 0);
    check_rejected_call("Int, unordered", "get(0)", IRON_ERR_UNORDERED_POSITION, 1);
}

void test_rejected_fixed_storage_mutation_keeps_var(void) {
    const char *fixed[] = {
        "push(9)", "remove(0)", "insert(0, 9)", "pop()", "clear()", "take()", "free()"
    };
    for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
        check_rejected_call("Int; 3", fixed[i], IRON_ERR_NO_SUCH_METHOD, 0);
    check_rejected_call("Int; <= 3", "take()", IRON_ERR_NO_SUCH_METHOD, 0);
    check_rejected_call("Int; <= 3", "free()", IRON_ERR_NO_SUCH_METHOD, 0);
}

/* ── VAL-06 (var parameter) ───────────────────────────────────────── */

void test_val_06_unused_var_param_warn(void) {
    analyze_src("func f(var p: Int) { println(\"{p}\") }\nfunc main() { f(5) }\n");
    TEST_ASSERT_GREATER_THAN_INT(0, count_with_code(IRON_WARN_UNUSED_VAR_PARAM));
}
void test_val_06_param_message(void) {
    analyze_src("func f(var p: Int) { println(\"{p}\") }\nfunc main() { f(5) }\n");
    const char *m = first_msg_with_code(IRON_WARN_UNUSED_VAR_PARAM);
    TEST_ASSERT_NOT_NULL(m);
    TEST_ASSERT_NOT_NULL(strstr(m, "never mutated"));
}
void test_val_06_used_var_param_no_warn(void) {
    analyze_src("func f(var p: Int) {\n    p = p + 1\n    println(\"{p}\")\n}\nfunc main() { f(5) }\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR_PARAM));
}
void test_val_06_param_shadowed_still_warns(void) {
    /* RESEARCH Pitfall 3: a var parameter that is only READ (never written
     * via an IDENT-LHS assign) still warns even when the body declares
     * additional bindings. Mutation = binding reassignment only — reads in
     * RHS expressions do not count. */
    analyze_src(
        "func f(var p: Int) {\n"
        "    val q = p + 1\n"
        "    println(\"{q}\")\n"
        "}\n"
        "func main() { f(5) }\n");
    TEST_ASSERT_GREATER_THAN_INT(0, count_with_code(IRON_WARN_UNUSED_VAR_PARAM));
}


/* A var written inside a lambda is captured by reference: `val` would be
 * rejected (E0203), so it must not be reported. */
void test_val_05_lambda_write_no_warn(void) {
    analyze_src("func main() {\n"
                "    var score = 0\n"
                "    val inc = func() { score += 1 }\n"
                "    inc()\n"
                "    println(\"{score}\")\n"
                "}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}

/* A var only read inside a lambda is still captured by reference; as a
 * val the closure would see a snapshot, so the advice would change
 * behavior. */
void test_val_05_lambda_read_no_warn(void) {
    analyze_src("func main() {\n"
                "    var xs = [1, 2]\n"
                "    val g = func() -> Int { return len(xs) }\n"
                "    xs.push(3)\n"
                "    println(\"{g()}\")\n"
                "}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}

/* A bounded vector is a value: push needs a mutable binding. */
void test_val_05_bounded_vector_push_no_warn(void) {
    analyze_src("func main() {\n"
                "    var bv: [Int; <=8]\n"
                "    bv.push(7)\n"
                "    println(\"{bv[0]}\")\n"
                "}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR));
}

/* Removing var in a method that implements this signature is E0353 (#3662). */
void test_val_06_interface_requires_static_var(void) {
    analyze_src("interface Load { static func load(var n: Int) -> Int }\n"
                "object Row impl Load {\n"
                "    static func load(var n: Int) -> Int { return n }\n"
                "}\n"
                "func main() {\n"
                "    var n = 3\n"
                "    println(\"{Row.load(n)}\")\n"
                "}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR_PARAM));
}

void test_val_06_interface_requires_instance_var(void) {
    analyze_src("interface Load { readonly func load(k: Int, var n: Int) -> Int }\n"
                "object Row { val id: Int }\n"
                "patch object Row impl Load {\n"
                "    readonly func load(k: Int, var x: Int) -> Int { return k + x }\n"
                "    readonly func other(var x: Int) -> Int { return x }\n"
                "}\n"
                "object Plain {\n"
                "    readonly func load(k: Int, var n: Int) -> Int { return k + n }\n"
                "}\n"
                "func main() {}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(2, count_with_code(IRON_WARN_UNUSED_VAR_PARAM));
}

void test_val_06_interface_default_keeps_var(void) {
    analyze_src("interface Load {\n"
                "    static func load(var n: Int) -> Int {\n"
                "        var local = n\n"
                "        return local\n"
                "    }\n"
                "}\n"
                "object Row impl Load {}\n"
                "func main() {}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR_PARAM));
    TEST_ASSERT_EQUAL_INT(1, count_with_code(IRON_WARN_UNUSED_VAR));
}

void test_val_06_interface_missing_var_is_error(void) {
    analyze_src("interface Load { static func load(var n: Int) -> Int }\n"
                "object Row impl Load {\n"
                "    static func load(n: Int) -> Int { return n }\n"
                "}\n"
                "func main() {}\n");
    TEST_ASSERT_EQUAL_INT(1, count_with_code(IRON_ERR_IFACE_SIGNATURE));
}

/* A var interface param mutated through a method is used for mutation. */
void test_val_06_interface_mutating_call_no_warn(void) {
    analyze_src("interface Tick {\n"
                "    func tick()\n"
                "}\n"
                "func bump(var t: Tick) {\n"
                "    t.tick()\n"
                "}\n"
                "func main() {\n"
                "    println(\"x\")\n"
                "}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR_PARAM));
}

/* Taking a task handle out of a var parameter (a field of it, or the
 * parameter itself) empties it: the parameter is mutated (#1379). */
void test_val_06_task_take_keeps_var_param(void) {
    analyze_src("object Holder {\n"
                "    val job: Task[Int]\n"
                "}\n"
                "func grab(var h: Holder) -> Task[Int] {\n"
                "    return h.job.take()\n"
                "}\n"
                "func grab_all(var hs: [Holder]) -> Task[Int] {\n"
                "    return hs[0].job.take()\n"
                "}\n"
                "func pass(var t: Task[Int]) -> Task[Int] {\n"
                "    return t.take()\n"
                "}\n"
                "func main() {\n"
                "    println(\"x\")\n"
                "}\n");
    TEST_ASSERT_EQUAL_INT(0, count_with_code(IRON_WARN_UNUSED_VAR_PARAM));
}

/* A local taken from may still be a `val`: W0613 stays. */
void test_val_05_task_take_local_still_warns(void) {
    analyze_src("func start(n: Int) -> Task[Int] {\n"
                "    var h = spawn(\"worker\") { return n }\n"
                "    return h.take()\n"
                "}\n"
                "func main() {\n"
                "    println(\"{await start(1)}\")\n"
                "}\n");
    TEST_ASSERT_EQUAL_INT(1, count_with_code(IRON_WARN_UNUSED_VAR));
}

/* The lint still fires for a var that is neither written nor captured. */
void test_val_05_plain_unused_var_still_warns(void) {
    analyze_src("func main() {\n"
                "    var x = 5\n"
                "    val f = func() -> Int { return 1 }\n"
                "    println(\"{x} {f()}\")\n"
                "}\n");
    TEST_ASSERT_EQUAL_INT(1, count_with_code(IRON_WARN_UNUSED_VAR));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_val_05_unused_var_warn);
    RUN_TEST(test_val_05_warn_message);
    RUN_TEST(test_val_05_used_var_no_warn);
    RUN_TEST(test_val_05_changed_by_lambda_in_arena_expression_no_warn);
    RUN_TEST(test_val_05_conditional_write_no_warn);
    RUN_TEST(test_val_05_compound_assign_counts);
    RUN_TEST(test_val_05_field_write_keeps_var);
    RUN_TEST(test_val_05_mutating_method_call_keeps_var);
    RUN_TEST(test_val_05_readonly_method_call_still_warns);
    RUN_TEST(test_val_05_suggested_val_empty_list_compiles);
    RUN_TEST(test_rejected_list_mutation_keeps_var);
    RUN_TEST(test_rejected_fixed_storage_mutation_keeps_var);
    RUN_TEST(test_val_06_unused_var_param_warn);
    RUN_TEST(test_val_06_param_message);
    RUN_TEST(test_val_06_used_var_param_no_warn);
    RUN_TEST(test_val_06_param_shadowed_still_warns);
    RUN_TEST(test_val_05_lambda_write_no_warn);
    RUN_TEST(test_val_05_lambda_read_no_warn);
    RUN_TEST(test_val_05_bounded_vector_push_no_warn);
    RUN_TEST(test_val_06_interface_requires_static_var);
    RUN_TEST(test_val_06_interface_requires_instance_var);
    RUN_TEST(test_val_06_interface_default_keeps_var);
    RUN_TEST(test_val_06_interface_missing_var_is_error);
    RUN_TEST(test_val_06_interface_mutating_call_no_warn);
    RUN_TEST(test_val_05_plain_unused_var_still_warns);
    RUN_TEST(test_val_06_task_take_keeps_var_param);
    RUN_TEST(test_val_05_task_take_local_still_warns);
    return UNITY_END();
}
