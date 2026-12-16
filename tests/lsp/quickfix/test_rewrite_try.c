/* "Rewrite with 'try'" (#2037): the hand-written propagation of a Result's
 * Err becomes `x = try e` or `try e`, and only where that is certainly the
 * same program. Each case analyzes its source through the facade and asks
 * for the rewrites on the line of its `match`. */

#include "unity.h"

#include "lsp/facade/edit/codeaction/rewrite_try.h"
#include "lsp/facade/compile.h"
#include "lsp/store/document.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

void setUp(void)    {}
void tearDown(void) {}

/* The declarations every case starts with (9 lines). */
#define PRELUDE \
    "object Config {\n" \
    "    var n: Int\n" \
    "    init(n: Int) { self.n = n }\n" \
    "}\n" \
    "func load(n: Int) -> Result[Config, String] {\n" \
    "    if n < 0 { return Result.Err(\"negative\") }\n" \
    "    return Result.Ok(Config(n))\n" \
    "}\n" \
    "func step(n: Int) -> Result[Void, String] { return Result.Ok() }\n"
#define PRELUDE_LINES 9

/* 1-based line of the first line of `src` that starts (after its
 * indentation) with "match", at or after line `from`. */
static uint32_t match_line(const char *src, uint32_t from) {
    uint32_t line = 1;
    const char *p = src;
    while (*p) {
        const char *q = p;
        while (*q == ' ') q++;
        if (line >= from && strncmp(q, "match ", 6) == 0) return line;
        while (*p && *p != '\n') p++;
        if (*p) p++;
        line++;
    }
    return 0;
}

/* The rewrites on the first `match` of `body` (the source after PRELUDE).
 * *errors is the number of errors the analysis reports. */
static size_t rewrites(const char *src, IronLsp_TryRewrite *out, Iron_Arena *arena, int *errors) {
    IronLsp_Document *doc = ilsp_document_create("file:///rewrite_try.iron", src, strlen(src), 1);
    TEST_ASSERT_NOT_NULL(doc);
    Iron_Arena    walk = iron_arena_create(64 * 1024);
    Iron_DiagList diags = iron_diaglist_create();
    IronLsp_CompileRequest req = { .version = 1, .cancel_flag = NULL };
    Iron_Program *program = ilsp_facade_compile_for_nav(doc, &req, &walk, &diags);
    TEST_ASSERT_NOT_NULL(program);
    int e = 0;
    for (int i = 0; i < diags.count; i++) {
        if (diags.items[i].level == IRON_DIAG_ERROR) {
            e++;
            if (!errors) fprintf(stderr, "error E%04d line %u: %s\n", diags.items[i].code,
                                 diags.items[i].span.line, diags.items[i].message);
        }
    }
    if (errors) *errors = e;
    else TEST_ASSERT_EQUAL_INT_MESSAGE(0, e, "the case's source has errors");
    uint32_t line = match_line(src, PRELUDE_LINES + 1);
    TEST_ASSERT_TRUE_MESSAGE(line > 0, "no match in the case");
    size_t n = ilsp_try_rewrites(program, doc, &diags, line, line, arena, out, 4);
    iron_diaglist_free(&diags);
    iron_arena_free(&walk);
    ilsp_document_destroy(doc);
    return n;
}

/* One rewrite, of the whole match statement, to `expected`. */
static void expect_rewrite(const char *src, const char *expected,
                           uint32_t col, uint32_t end_line_offset, uint32_t end_col) {
    Iron_Arena arena = iron_arena_create(16 * 1024);
    IronLsp_TryRewrite out[4];
    size_t n = rewrites(src, out, &arena, NULL);
    TEST_ASSERT_EQUAL_size_t(1, n);
    TEST_ASSERT_EQUAL_STRING(expected, out[0].new_text);
    uint32_t line = match_line(src, PRELUDE_LINES + 1);
    TEST_ASSERT_EQUAL_UINT(line, out[0].span.line);
    TEST_ASSERT_EQUAL_UINT(col, out[0].span.col);
    TEST_ASSERT_EQUAL_UINT(line + end_line_offset, out[0].span.end_line);
    TEST_ASSERT_EQUAL_UINT(end_col, out[0].span.end_col);
    iron_arena_free(&arena);
}

static void expect_none(const char *src) {
    Iron_Arena arena = iron_arena_create(16 * 1024);
    IronLsp_TryRewrite out[4];
    TEST_ASSERT_EQUAL_size_t(0, rewrites(src, out, &arena, NULL));
    iron_arena_free(&arena);
}

/* ── Offered ──────────────────────────────────────────────────────── */

static void test_assignment_to_a_declared_binding(void) {
    expect_rewrite(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var cfg: Config\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n",
        "cfg = try load(n)", 5, 3, 5);
}

static void test_arms_in_either_order_and_without_braces(void) {
    expect_rewrite(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var cfg = Config(0)\n"
        "    match load(n + 1) {\n"
        "        Result.Err(e) -> return Result.Err(e)\n"
        "        Result.Ok(v) -> cfg = v\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n",
        "cfg = try load(n + 1)", 5, 3, 5);
}

static void test_void_result_becomes_a_statement(void) {
    expect_rewrite(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    match step(n) {\n"
        "        Result.Ok(_) -> {}\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(n)\n"
        "}\n",
        "try step(n)", 5, 3, 5);
}

static void test_field_of_self_in_a_method(void) {
    expect_rewrite(PRELUDE
        "object Holder {\n"
        "    var cfg: Config\n"
        "    init(cfg: Config) { self.cfg = cfg }\n"
        "    func reload(n: Int) -> Result[Int, String] {\n"
        "        match load(n) {\n"
        "            Result.Ok(v) -> { self.cfg = v }\n"
        "            Result.Err(e) -> { return Result.Err(e) }\n"
        "        }\n"
        "        return Result.Ok(self.cfg.n)\n"
        "    }\n"
        "}\n",
        "self.cfg = try load(n)", 9, 3, 9);
}

static void test_in_a_lambda_that_returns_the_result(void) {
    expect_rewrite(PRELUDE
        "func use(n: Int) -> Int {\n"
        "    val f = func(k: Int) -> Result[Int, String] {\n"
        "        var cfg = Config(0)\n"
        "        match load(k) {\n"
        "            Result.Ok(v) -> { cfg = v }\n"
        "            Result.Err(e) -> { return Result.Err(e) }\n"
        "        }\n"
        "        return Result.Ok(cfg.n)\n"
        "    }\n"
        "    return f(n).value_or(0)\n"
        "}\n",
        "cfg = try load(k)", 9, 3, 9);
}

/* The subject is taken as it is written: parentheses, elements, awaits. */
static void test_subject_text_is_kept(void) {
    expect_rewrite(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var cfg = Config(0)\n"
        "    match (load(n)) {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n",
        "cfg = try (load(n))", 5, 3, 5);
    expect_rewrite(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    val all = [load(n), load(n + 1)]\n"
        "    var cfg = Config(0)\n"
        "    match all[1] {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n",
        "cfg = try all[1]", 5, 3, 5);
    expect_rewrite(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    val h = spawn(\"t\") { return load(n) }\n"
        "    var cfg = Config(0)\n"
        "    match await h {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n",
        "cfg = try await h", 5, 3, 5);
}

/* ── Not offered ──────────────────────────────────────────────────── */

/* `return Result.Ok(v)` in the Ok arm is `return <subject>`, not a try. */
static void test_ok_arm_that_returns_is_skipped(void) {
    expect_none(PRELUDE
        "func use(n: Int) -> Result[Config, String] {\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> { return Result.Ok(v) }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "}\n");
}

static void test_different_error_types(void) {
    expect_none(PRELUDE
        "func use(n: Int) -> Result[Int, Int] {\n"
        "    var cfg = Config(0)\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> { return Result.Err(e.len()) }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n");
    /* The exact shape with the wrong error type does not check (E0215),
     * and a `try` there would not either (E0343). */
    Iron_Arena arena = iron_arena_create(16 * 1024);
    IronLsp_TryRewrite out[4];
    int errors = 0;
    TEST_ASSERT_EQUAL_size_t(0, rewrites(PRELUDE
        "func use(n: Int) -> Result[Int, Int] {\n"
        "    var cfg = Config(0)\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n", out, &arena, &errors));
    TEST_ASSERT_TRUE(errors > 0);
    iron_arena_free(&arena);
}

/* The error types agree, and the Err arm returns another error. */
static void test_err_arm_returns_something_else(void) {
    expect_none(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var cfg = Config(0)\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> { return Result.Err(\"load: \" + e) }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n");
}

static void test_err_arm_doing_more(void) {
    expect_none(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var cfg = Config(0)\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> {\n"
        "            println(\"failed\")\n"
        "            return Result.Err(e)\n"
        "        }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n");
}

static void test_ok_arm_doing_more(void) {
    expect_none(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var cfg = Config(0)\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> {\n"
        "            cfg = v\n"
        "            println(\"loaded\")\n"
        "        }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n");
}

/* The Ok arm assigns something made from the binding, not the binding. */
static void test_ok_arm_assigning_another_value(void) {
    expect_none(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var k = 0\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> { k = v.n }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(k)\n"
        "}\n");
}

static void test_compound_assignment(void) {
    expect_none(PRELUDE
        "func count(n: Int) -> Result[Int, String] { return Result.Ok(n) }\n"
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var k = 0\n"
        "    match count(n) {\n"
        "        Result.Ok(v) -> { k += v }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(k)\n"
        "}\n");
}

/* An element's index runs code: with `try` it would run before the call. */
static void test_place_that_runs_code(void) {
    expect_none(PRELUDE
        "func slot() -> Int { return 0 }\n"
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var all = [Config(0)]\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> { all[slot()] = v }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(all[0].n)\n"
        "}\n");
}

/* main has no caller: its `return` ends the program, a `try` is E0342. */
static void test_inside_main(void) {
    expect_none(PRELUDE
        "func main() {\n"
        "    var cfg = Config(0)\n"
        "    match load(1) {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> { return }\n"
        "    }\n"
        "    println(\"{cfg.n}\")\n"
        "}\n");
    /* Written as a propagation, main does not check; still no action. */
    Iron_Arena arena = iron_arena_create(16 * 1024);
    IronLsp_TryRewrite out[4];
    int errors = 0;
    TEST_ASSERT_EQUAL_size_t(0, rewrites(PRELUDE
        "func main() {\n"
        "    var cfg = Config(0)\n"
        "    match load(1) {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    println(\"{cfg.n}\")\n"
        "}\n", out, &arena, &errors));
    iron_arena_free(&arena);
}

/* The function returns no Result: the Err arm is another early return. */
static void test_function_without_a_result(void) {
    expect_none(PRELUDE
        "func use(n: Int) -> Int {\n"
        "    var cfg = Config(0)\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> { cfg = v }\n"
        "        Result.Err(e) -> { return 0 }\n"
        "    }\n"
        "    return cfg.n\n"
        "}\n");
}

/* A defer body cannot return an error (E0344). */
static void test_inside_a_defer(void) {
    Iron_Arena arena = iron_arena_create(16 * 1024);
    IronLsp_TryRewrite out[4];
    int errors = 0;
    TEST_ASSERT_EQUAL_size_t(0, rewrites(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    defer {\n"
        "        match step(n) {\n"
        "            Result.Ok(_) -> {}\n"
        "            Result.Err(e) -> { return Result.Err(e) }\n"
        "        }\n"
        "    }\n"
        "    return Result.Ok(n)\n"
        "}\n", out, &arena, &errors));
    iron_arena_free(&arena);
}

/* A `return` in a spawn body ends the task: the Err is the task's value. */
static void test_inside_a_spawn(void) {
    Iron_Arena arena = iron_arena_create(16 * 1024);
    IronLsp_TryRewrite out[4];
    int errors = 0;
    TEST_ASSERT_EQUAL_size_t(0, rewrites(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    val h = spawn(\"t\") {\n"
        "        match step(n) {\n"
        "            Result.Ok(_) -> {}\n"
        "            Result.Err(e) -> { return Result.Err(e) }\n"
        "        }\n"
        "        return step(n)\n"
        "    }\n"
        "    try await h\n"
        "    return Result.Ok(n)\n"
        "}\n", out, &arena, &errors));
    iron_arena_free(&arena);
}

/* A comment in the match would be deleted with it. */
static void test_comment_in_the_match(void) {
    expect_none(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var cfg = Config(0)\n"
        "    match load(n) {\n"
        "        Result.Ok(v) -> { cfg = v }  -- the port is checked by the caller\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n");
}

/* A third arm, or an else, is not the propagation. */
static void test_match_with_else(void) {
    expect_none(PRELUDE
        "func use(n: Int) -> Result[Int, String] {\n"
        "    var cfg = Config(0)\n"
        "    match load(n) {\n"
        "        Result.Err(e) -> { return Result.Err(e) }\n"
        "        else -> { cfg = Config(1) }\n"
        "    }\n"
        "    return Result.Ok(cfg.n)\n"
        "}\n");
}

/* ── The kind under a context.only filter ─────────────────────────── */

static void test_kind_under_only_filter(void) {
    const char *refactor[] = { "refactor" };
    const char *rewrite[] = { "refactor.rewrite" };
    const char *quickfix[] = { "quickfix" };
    const char *both[] = { "quickfix", "refactor" };
    const char *source[] = { "source.organizeImports" };
    const char *extract[] = { "refactor.extract" };
    TEST_ASSERT_EQUAL_STRING("refactor.rewrite", ilsp_try_rewrite_kind(NULL, 0));
    TEST_ASSERT_EQUAL_STRING("refactor.rewrite", ilsp_try_rewrite_kind(refactor, 1));
    TEST_ASSERT_EQUAL_STRING("refactor.rewrite", ilsp_try_rewrite_kind(rewrite, 1));
    TEST_ASSERT_EQUAL_STRING("quickfix", ilsp_try_rewrite_kind(quickfix, 1));
    TEST_ASSERT_EQUAL_STRING("refactor.rewrite", ilsp_try_rewrite_kind(both, 2));
    TEST_ASSERT_NULL(ilsp_try_rewrite_kind(source, 1));
    TEST_ASSERT_NULL(ilsp_try_rewrite_kind(extract, 1));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_assignment_to_a_declared_binding);
    RUN_TEST(test_arms_in_either_order_and_without_braces);
    RUN_TEST(test_void_result_becomes_a_statement);
    RUN_TEST(test_field_of_self_in_a_method);
    RUN_TEST(test_in_a_lambda_that_returns_the_result);
    RUN_TEST(test_subject_text_is_kept);
    RUN_TEST(test_ok_arm_that_returns_is_skipped);
    RUN_TEST(test_different_error_types);
    RUN_TEST(test_err_arm_returns_something_else);
    RUN_TEST(test_err_arm_doing_more);
    RUN_TEST(test_ok_arm_doing_more);
    RUN_TEST(test_ok_arm_assigning_another_value);
    RUN_TEST(test_compound_assignment);
    RUN_TEST(test_place_that_runs_code);
    RUN_TEST(test_inside_main);
    RUN_TEST(test_function_without_a_result);
    RUN_TEST(test_inside_a_defer);
    RUN_TEST(test_inside_a_spawn);
    RUN_TEST(test_comment_in_the_match);
    RUN_TEST(test_match_with_else);
    RUN_TEST(test_kind_under_only_filter);
    return UNITY_END();
}
