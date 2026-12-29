/* test_borrow_stamps.c — the stamp every function gets, the reporting rule
 * for violations, and `--report-borrow` (#956). */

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

static const char *SRC =
    "extern func c_abs(x: Int) -> Int\n"
    "val LIMIT = 10\n"
    "//iron:noborrow\n"
    "func raw() -> Int {\n"
    "    return 1\n"
    "}\n"
    "//iron:borrow\n"
    "func checked() -> Int {\n"
    "    return 2\n"
    "}\n"
    "object Cell {\n"
    "    val x: Int\n"
    "    init(x: Int) {\n"
    "        self.x = x\n"
    "    }\n"
    "    func get() -> Int {\n"
    "        return self.x\n"
    "    }\n"
    "    drop {\n"
    "    }\n"
    "}\n"
    "func main() -> Int {\n"
    "    return raw() + checked() + LIMIT\n"
    "}\n"
    "test \"adds\" {\n"
    "    assert(raw() == 1)\n"
    "}\n";

static Iron_BorrowResult *analyze(const char *src, const char *filename) {
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), filename,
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

static bool has(Iron_BorrowResult *res, const char *name) {
    for (int i = 0; i < res->count; i++)
        if (strcmp(res->funcs[i].name, name) == 0) return true;
    return false;
}

void test_every_unit_gets_a_stamp(void) {
    Iron_BorrowResult *res = analyze(SRC, "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_FOREIGN, find(res, "c_abs")->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VOUCHED, find(res, "raw")->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "checked")->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "main")->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "Cell.get")->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "Cell.drop")->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "global LIMIT")->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "test \"adds\"")->stamp);
    /* An empty body in user code is an ordinary function, not a stub. */
    TEST_ASSERT_TRUE(has(res, "Cell.init"));
}

void test_enforcement_is_recorded_with_the_stamp(void) {
    iron_borrow_config_set_default(IRON_BORROW_STRICT);
    Iron_BorrowResult *res = analyze(SRC, "src/main.iron");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STRICT, find(res, "main")->enforcement.mode);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STRICT, find(res, "checked")->enforcement.mode);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_OFF, find(res, "raw")->enforcement.mode);
    TEST_ASSERT_TRUE(find(res, "raw")->enforcement.vouched);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_GROUP_PACKAGE, find(res, "main")->group);
    TEST_ASSERT_EQUAL_UINT(22, find(res, "main")->line);
    TEST_ASSERT_EQUAL_STRING("src/main.iron", find(res, "main")->file);
}

void test_groups(void) {
    Iron_BorrowResult *res = analyze("func f() -> Int { return 1 }\n", "vendor/lib/src/lib.iron");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_GROUP_VENDOR, find(res, "f")->group);

    iron_stdlib_origin_add("stdlib/math.iron");
    res = analyze("func sqrt_stub(x: Int) -> Int {}\n"
                  "func twice(x: Int) -> Int { return x + x }\n", "stdlib/math.iron");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_GROUP_STDLIB, find(res, "sqrt_stub")->group);
    /* The standard library: an empty body is a runtime stub. */
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_FOREIGN, find(res, "sqrt_stub")->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "twice")->stamp);
}

/* ── The reporting rule ──────────────────────────────────────────────────── */

static Iron_Span span_at(uint32_t line) {
    return iron_span_make("src/main.iron", line, 1, line, 2);
}

void test_violation_in_enforced_function_is_an_error(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    Iron_BorrowResult *res = analyze(SRC, "src/main.iron");
    Iron_BorrowFunc *fn = find(res, "main");
    int before = diags.error_count;
    iron_borrow_violation(fn, &arena, &diags, IRON_ERR_BORROW_CONSUMED, span_at(23),
                          "first", "hint");
    iron_borrow_violation(fn, &arena, &diags, IRON_ERR_BORROW_OUTLIVES, span_at(24),
                          "second", NULL);
    TEST_ASSERT_EQUAL_INT(before + 2, diags.error_count);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, fn->stamp);
    TEST_ASSERT_EQUAL_INT(2, fn->violations);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_CONSUMED, fn->reason_code);
    TEST_ASSERT_EQUAL_STRING("first", fn->reason_message);
    TEST_ASSERT_EQUAL_UINT(23, fn->reason_span.line);
}

void test_violation_in_unenforced_function_is_only_recorded(void) {
    Iron_BorrowResult *res = analyze(SRC, "src/main.iron");
    Iron_BorrowFunc *fn = find(res, "main");
    int errors = diags.error_count, warnings = diags.warning_count, all = diags.count;
    iron_borrow_violation(fn, &arena, &diags, IRON_ERR_BORROW_CONSUMED, span_at(23),
                          "used after free", NULL);
    TEST_ASSERT_EQUAL_INT(errors, diags.error_count);
    TEST_ASSERT_EQUAL_INT(warnings, diags.warning_count);
    TEST_ASSERT_EQUAL_INT(all, diags.count);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, fn->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_CONSUMED, fn->reason_code);
}

void test_violation_in_vouched_function_keeps_it_vouched(void) {
    iron_borrow_config_set_default(IRON_BORROW_STRICT);
    Iron_BorrowResult *res = analyze(SRC, "src/main.iron");
    Iron_BorrowFunc *fn = find(res, "raw");
    int all = diags.count;
    iron_borrow_violation(fn, &arena, &diags, IRON_ERR_BORROW_RAW_MEMORY, span_at(5),
                          "raw memory", NULL);
    TEST_ASSERT_EQUAL_INT(all, diags.count);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VOUCHED, fn->stamp);
    /* Counted, so a `//iron:noborrow` that hides nothing can be told. */
    TEST_ASSERT_EQUAL_INT(1, fn->violations);
}

void test_violation_in_foreign_function_is_ignored(void) {
    Iron_BorrowResult *res = analyze(SRC, "src/main.iron");
    Iron_BorrowFunc *fn = find(res, "c_abs");
    iron_borrow_violation(fn, &arena, &diags, IRON_ERR_BORROW_CONSUMED, span_at(1), "x", NULL);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_FOREIGN, fn->stamp);
    TEST_ASSERT_EQUAL_INT(0, fn->violations);
}

/* ── B5: raw memory ──────────────────────────────────────────────────────── */

static const char *RAW_SRC =
    "extern func getpid() -> Int32\n"
    "func peek() -> Int {\n"
    "    return Int(getpid())\n"
    "}\n"
    "//iron:noborrow\n"
    "func pid() -> Int {\n"
    "    return Int(getpid())\n"
    "}\n"
    "func main() -> Int {\n"
    "    return peek() + pid()\n"
    "}\n";

void test_raw_memory_unenforced_is_stamped_not_reported(void) {
    Iron_BorrowResult *res = analyze(RAW_SRC, "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    Iron_BorrowFunc *peek = find(res, "peek");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, peek->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_RAW_MEMORY, peek->reason_code);
    TEST_ASSERT_EQUAL_UINT(3, peek->reason_span.line);
    /* Calling a vouched or an unverified function is not raw memory. */
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "main")->stamp);
    Iron_BorrowFunc *pid = find(res, "pid");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VOUCHED, pid->stamp);
    TEST_ASSERT_EQUAL_INT(1, pid->violations);
}

void test_raw_memory_enforced_is_an_error(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    Iron_BorrowResult *res = analyze(RAW_SRC, "src/main.iron");
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    bool found = false;
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == IRON_ERR_BORROW_RAW_MEMORY) found = true;
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(res, "peek")->stamp);
}

/* ── B2: consumed bindings ───────────────────────────────────────────────── */

static const char *FREE_SRC =
    "object Buffer {\n"
    "    val id: Int\n"
    "}\n"
    "func peek() -> Int {\n"
    "    val buf = heap Buffer(1)\n"
    "    free buf\n"
    "    return buf.id\n"
    "}\n"
    "func fine() -> Int {\n"
    "    val buf = heap Buffer(1)\n"
    "    val id = buf.id\n"
    "    free buf\n"
    "    return id\n"
    "}\n";

void test_use_after_free_unenforced_is_stamped_not_reported(void) {
    Iron_BorrowResult *res = analyze(FREE_SRC, "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    Iron_BorrowFunc *peek = find(res, "peek");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, peek->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_CONSUMED, peek->reason_code);
    TEST_ASSERT_EQUAL_UINT(7, peek->reason_span.line);
    TEST_ASSERT_EQUAL_STRING("`buf` is used after it was freed", peek->reason_message);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "fine")->stamp);
}

void test_use_after_free_enforced_points_at_the_free(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    analyze(FREE_SRC, "src/main.iron");
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    const Iron_Diagnostic *d = NULL;
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == IRON_ERR_BORROW_CONSUMED) d = &diags.items[i];
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQUAL_UINT(7, d->span.line);
    TEST_ASSERT_EQUAL_UINT(6, d->related_span.line);
    TEST_ASSERT_EQUAL_STRING("freed here", d->related_label);
}

/* ── Report ──────────────────────────────────────────────────────────────── */

static char *render(const Iron_BorrowResult *res, bool json) {
    FILE *f = tmpfile();
    TEST_ASSERT_NOT_NULL(f);
    iron_borrow_report(res, f, json);
    long len = ftell(f);
    rewind(f);
    char *text = (char *)malloc((size_t)len + 1);
    size_t got = fread(text, 1, (size_t)len, f);
    text[got] = '\0';
    fclose(f);
    return text;
}

void test_text_report(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    Iron_BorrowResult *res = analyze(SRC, "src/main.iron");
    iron_borrow_violation(find(res, "Cell.get"), &arena, &diags, IRON_ERR_BORROW_OUTLIVES,
                          span_at(17), "outlives its origin", NULL);
    char *text = render(res, false);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "foreign     c_abs"), text);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "vouched     raw"), text);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "src/main.iron:22  [on]"), text);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "unverified  Cell.get"), text);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "E0376 at line 17: outlives its origin"), text);
    TEST_ASSERT_NOT_NULL_MESSAGE(
        strstr(text, "package: 6 verified, 1 vouched, 1 unverified, 1 foreign"), text);
    TEST_ASSERT_NULL_MESSAGE(strstr(text, "standard library:"), text);
    /* By file, then line. */
    TEST_ASSERT_TRUE(strstr(text, "c_abs") < strstr(text, "global LIMIT"));
    TEST_ASSERT_TRUE(strstr(text, "global LIMIT") < strstr(text, "main  "));
    free(text);
}

void test_json_report_is_stable(void) {
    Iron_BorrowResult *res = analyze(SRC, "src/main.iron");
    iron_borrow_violation(find(res, "main"), &arena, &diags, IRON_ERR_BORROW_CONSUMED,
                          span_at(23), "a \"quoted\" reason", NULL);
    char *a = render(res, true);
    char *b = render(res, true);
    TEST_ASSERT_EQUAL_STRING(a, b);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a, "\"version\": 2"), a);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a,
        "{\"group\": \"package\", \"file\": \"src/main.iron\", \"line\": 1, \"name\": \"c_abs\", "
        "\"stamp\": \"foreign\", \"enforcement\": \"off\", \"summary\": \"none\", "
        "\"violations\": 0, \"reason\": null, \"fully_verified\": false, "
        "\"origin\": \"trusted_declaration\"}"), a);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a,
        "\"reason\": {\"code\": \"E0375\", \"line\": 23, \"message\": \"a \\\"quoted\\\" reason\"}"), a);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a, "\"name\": \"test \\\"adds\\\"\""), a);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a,
        "\"package\": {\"verified\": 6, \"vouched\": 1, \"unverified\": 1, \"foreign\": 1}"), a);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(a,
        "\"stdlib\": {\"verified\": 0, \"vouched\": 0, \"unverified\": 0, \"foreign\": 0}"), a);
    free(a);
    free(b);
}

void test_report_shows_summaries(void) {
    /* A declared summary comes from the standard library (#1132); an
     * inferred one from the body. */
    iron_stdlib_origin_add("stdlib/keep.iron");
    iron_file_markers_set_test_mode(true);
    Iron_BorrowResult *res = analyze(
        "-- @file: stdlib/keep.iron\n"
        "//iron:summary a>result, globals(r)\n"
        "pub extern func c_keep(a: Int) -> Int\n"
        "-- @file: src/main.iron\n"
        "extern func c_plain(a: Int) -> Int\n"
        "func keep(p: *Int) -> *Int {\n"
        "    return p\n"
        "}\n"
        "func main() {}\n",
        "src/main.iron");
    iron_file_markers_set_test_mode(false);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    char *json = render(res, true);
    const char *keep = strstr(json, "\"name\": \"c_keep\", \"stamp\": \"foreign\"");
    TEST_ASSERT_NOT_NULL_MESSAGE(keep, json);
    const char *end = strchr(keep, '}');
    const char *stated = strstr(keep, "\"summary\": \"a>result, globals(r)\"");
    TEST_ASSERT_TRUE_MESSAGE(stated && stated < end, json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json,
        "\"name\": \"c_plain\", \"stamp\": \"foreign\", \"enforcement\": \"off\", "
        "\"summary\": \"none\""), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "\"name\": \"keep\""), json);
    free(json);
    /* The text form shows a summary only where it is not the default, and
     * lists no function of the standard library. */
    char *text = render(res, false);
    TEST_ASSERT_NULL_MESSAGE(strstr(text, "c_keep"), text);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "            summary: p>result\n"), text);
    const char *first = strstr(text, "summary:");
    TEST_ASSERT_NULL_MESSAGE(strstr(first + 1, "summary:"), text);
    TEST_ASSERT_TRUE(strstr(text, "c_plain") < strstr(text, "keep ") &&
                     strstr(text, "keep ") < first);
    free(text);
}

void test_empty_program(void) {
    Iron_BorrowResult *res = analyze("", "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, res->count);
    char *text = render(res, true);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text, "\"functions\": []"), text);
    free(text);
}

void test_cancelled_analysis_has_no_result(void) {
    _Atomic bool cancel = true;
    Iron_AnalyzeResult r = iron_analyze_buffer(SRC, strlen(SRC), "src/main.iron",
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags, &cancel, 0);
    TEST_ASSERT_NULL(r.borrow);
}

void test_lsp_mode_stamps_and_reports_nothing(void) {
    iron_borrow_config_set_default(IRON_BORROW_STRICT);
    Iron_AnalyzeResult r = iron_analyze_buffer(SRC, strlen(SRC), "src/main.iron",
                                               IRON_ANALYSIS_MODE_LSP, &arena, &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.borrow);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
}

void test_raw_pointer_in_nested_object_parameter(void) {
    Iron_BorrowResult *res = analyze(
        "object Packet { val data: *unchecked Int }\n"
        "object Wrapper { val packet: Packet }\n"
        "func inspect(w: Wrapper) {}\n", "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_RAW_MEMORY, find(res, "inspect")->reason_code);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_raw_pointer_in_nested_object_parameter);
    RUN_TEST(test_every_unit_gets_a_stamp);
    RUN_TEST(test_enforcement_is_recorded_with_the_stamp);
    RUN_TEST(test_groups);
    RUN_TEST(test_violation_in_enforced_function_is_an_error);
    RUN_TEST(test_violation_in_unenforced_function_is_only_recorded);
    RUN_TEST(test_violation_in_vouched_function_keeps_it_vouched);
    RUN_TEST(test_violation_in_foreign_function_is_ignored);
    RUN_TEST(test_raw_memory_unenforced_is_stamped_not_reported);
    RUN_TEST(test_raw_memory_enforced_is_an_error);
    RUN_TEST(test_use_after_free_unenforced_is_stamped_not_reported);
    RUN_TEST(test_use_after_free_enforced_points_at_the_free);
    RUN_TEST(test_text_report);
    RUN_TEST(test_json_report_is_stable);
    RUN_TEST(test_report_shows_summaries);
    RUN_TEST(test_empty_program);
    RUN_TEST(test_cancelled_analysis_has_no_result);
    RUN_TEST(test_lsp_mode_stamps_and_reports_nothing);
    return UNITY_END();
}
