/* test_borrow_elide.c — dropping run-time checks in fully verified code
 * (#1133): the eligibility table and the function conditions.
 *
 * No rule is eligible, so no build drops a check. The function conditions
 * (Iron_BorrowFunc.elidable) are computed on every build all the same:
 * they say which functions would lose their checks once rules are, and the
 * measurement switch (IRON_ELIDE_FORCE, ironc_elide_measure) relies on
 * them. */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_elide.h"
#include "hir/stdlib_origin.h"
#include "util/arena.h"
#include "diagnostics/diagnostics.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "support/posix_test.h"

static Iron_Arena    arena;
static Iron_DiagList diags;

void setUp(void) {
    arena = iron_arena_create(131072);
    diags = iron_diaglist_create();
    iron_borrow_config_reset();
    iron_borrow_config_set_default(IRON_BORROW_OFF);   /* a test turns the checker on itself */
    iron_stdlib_origin_reset();
    iron_elide_set_force(IRON_ELIDE_FORCE_NONE);
}

void tearDown(void) {
    iron_elide_set_force(IRON_ELIDE_FORCE_NONE);
    iron_borrow_config_reset();
    iron_stdlib_origin_reset();
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

static Iron_BorrowResult *analyze(const char *src) {
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), "main.iron",
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.borrow);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    return r.borrow;
}

static const Iron_BorrowFunc *find(const Iron_BorrowResult *res, const char *name) {
    for (int i = 0; i < res->count; i++)
        if (strcmp(res->funcs[i].name, name) == 0) return &res->funcs[i];
    TEST_FAIL_MESSAGE(name);
    return NULL;
}

static void assert_blocked(const Iron_BorrowFunc *f, const char *part) {
    TEST_ASSERT_FALSE_MESSAGE(f->elidable, f->name);
    TEST_ASSERT_NOT_NULL_MESSAGE(f->elide_blocker, f->name);
    if (!strstr(f->elide_blocker, part)) {
        char msg[512];
        snprintf(msg, sizeof(msg), "%s: blocker '%s' lacks '%s'", f->name, f->elide_blocker, part);
        TEST_FAIL_MESSAGE(msg);
    }
}

/* ── The eligibility table ───────────────────────────────────────────────── */

/* The first version makes no rule eligible: each needs its gaps closed, the
 * reference model (#1130) and the run-time oracle (#1124) first. A change
 * here is a decision, recorded with its evidence (borrow_elide.c). */
void test_no_rule_is_eligible(void) {
    for (int r = 0; r < IRON_BORROW_RULE_COUNT; r++) {
        const Iron_BorrowRuleEligibility *e = iron_borrow_rule_eligibility((Iron_BorrowRule)r);
        TEST_ASSERT_NOT_NULL(e);
        TEST_ASSERT_FALSE_MESSAGE(e->eligible, e->id);
        TEST_ASSERT_NOT_NULL_MESSAGE(e->blocked, e->id);
    }
    for (int c = 0; c < IRON_ELIDE_CHECK_COUNT; c++)
        TEST_ASSERT_FALSE(iron_elide_check_eligible((Iron_ElideCheck)c));
    TEST_ASSERT_FALSE(iron_elide_any_check_eligible());
    TEST_ASSERT_NULL(iron_borrow_rule_eligibility(IRON_BORROW_RULE_COUNT));
}

/* Each check names the rules behind it; a pointer stands for B1, B2 and B4,
 * a superset of what a heap or arena handle needs. */
void test_checks_name_their_rules(void) {
    TEST_ASSERT_EQUAL_STRING("B1 B2 B4", iron_elide_check_rules_text(IRON_ELIDE_CHECK_POINTER));
    TEST_ASSERT_EQUAL_STRING("B1 B2", iron_elide_check_rules_text(IRON_ELIDE_CHECK_HEAP));
    TEST_ASSERT_EQUAL_STRING("B1", iron_elide_check_rules_text(IRON_ELIDE_CHECK_ARENA));
    TEST_ASSERT_EQUAL_STRING("B3", iron_elide_check_rules_text(IRON_ELIDE_CHECK_LOOP_PIN));
    TEST_ASSERT_EQUAL_STRING("B3", iron_elide_check_rules_text(IRON_ELIDE_CHECK_IFACE_PIN));
    unsigned ptr = iron_elide_check_rules(IRON_ELIDE_CHECK_POINTER);
    TEST_ASSERT_EQUAL_UINT(iron_elide_check_rules(IRON_ELIDE_CHECK_HEAP),
                           ptr & iron_elide_check_rules(IRON_ELIDE_CHECK_HEAP));
    TEST_ASSERT_EQUAL_UINT(iron_elide_check_rules(IRON_ELIDE_CHECK_ARENA),
                           ptr & iron_elide_check_rules(IRON_ELIDE_CHECK_ARENA));
    for (int c = 0; c < IRON_ELIDE_CHECK_COUNT; c++)
        TEST_ASSERT_NOT_EQUAL(0, iron_elide_check_rules((Iron_ElideCheck)c));
}

/* The measurement switch takes every rule as eligible, and nothing else. */
void test_force_is_measurement_only(void) {
    iron_elide_set_force(IRON_ELIDE_FORCE_RULES);
    TEST_ASSERT_TRUE(iron_elide_any_check_eligible());
    for (int c = 0; c < IRON_ELIDE_CHECK_COUNT; c++)
        TEST_ASSERT_TRUE(iron_elide_check_eligible((Iron_ElideCheck)c));
    /* The table itself does not change. */
    TEST_ASSERT_FALSE(iron_borrow_rule_eligibility(IRON_BORROW_RULE_B1)->eligible);
    iron_elide_set_force(IRON_ELIDE_FORCE_NONE);
    TEST_ASSERT_FALSE(iron_elide_any_check_eligible());
}

void test_report_prints_the_table(void) {
    char *buf = NULL;
    size_t len = 0;
    FILE *out = open_memstream(&buf, &len);
    TEST_ASSERT_NOT_NULL(out);
    iron_borrow_elide_report_rules(out, false);
    fclose(out);
    TEST_ASSERT_NOT_NULL(strstr(buf, "elision: 0 of 7 rules eligible"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "  B1 not eligible  "));
    TEST_ASSERT_NOT_NULL(strstr(buf, "  B7 not eligible  "));
    free(buf);
    buf = NULL;
    out = open_memstream(&buf, &len);
    iron_borrow_elide_report_rules(out, true);
    fclose(out);
    TEST_ASSERT_NOT_NULL(strstr(buf, "{\"rule\": \"B3\", \"title\": "));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"eligible\": false"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "{\"check\": \"loop-pin\", \"rules\": \"B3\", \"eligible\": false}"));
    TEST_ASSERT_NULL(strstr(buf, "\"eligible\": true"));
    free(buf);
}

/* ── The function conditions ─────────────────────────────────────────────── */

#define BUFFER                                                               \
    "object Buffer {\n"                                                      \
    "    val id: Int\n"                                                      \
    "}\n"

void test_verified_program_is_elidable(void) {
    const Iron_BorrowResult *res = analyze(
        BUFFER
        "func twice(n: Int) -> Int {\n    return n * 2\n}\n"
        "func read(b: *Buffer) -> Int {\n    return b.id\n}\n"
        "func main() {\n"
        "    val b = heap Buffer(3)\n"
        "    println(\"{twice(read(b))}\")\n"
        "    free b\n"
        "}\n");
    TEST_ASSERT_TRUE(find(res, "twice")->elidable);
    TEST_ASSERT_TRUE(find(res, "read")->elidable);
    TEST_ASSERT_TRUE(find(res, "main")->elidable);
    TEST_ASSERT_NULL(find(res, "main")->elide_blocker);
}

/* A vouched callee is outside the claim: what it returns or keeps is not
 * checked, so every function that can reach it keeps its checks, even
 * though it counts as fully verified. */
void test_vouched_callee_blocks(void) {
    const Iron_BorrowResult *res = analyze(
        BUFFER
        "//iron:noborrow\n"
        "func reviewed() -> Int {\n    return 1\n}\n"
        "func caller() -> Int {\n    return reviewed()\n}\n"
        "func main() {\n    println(\"{caller()}\")\n}\n");
    TEST_ASSERT_TRUE(find(res, "caller")->fully_verified);
    assert_blocked(find(res, "caller"), "reaches reviewed (vouched)");
    assert_blocked(find(res, "main"), "reaches reviewed (vouched)");
    assert_blocked(find(res, "reviewed"), "vouched");
}

/* An unverified function keeps its checks, and so does every function it
 * hands a pointer to; a function given only plain values does not. */
void test_values_from_unverified_callers(void) {
    const Iron_BorrowResult *res = analyze(
        BUFFER
        "func read(b: *Buffer) -> Int {\n    return b.id\n}\n"
        "func twice(n: Int) -> Int {\n    return n * 2\n}\n"
        "func bad() -> Int {\n"
        "    val b = heap Buffer(3)\n"
        "    free b\n"
        "    return read(b) + twice(1)\n"
        "}\n"
        "func main() {\n    println(\"{bad()}\")\n}\n");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(res, "bad")->stamp);
    assert_blocked(find(res, "bad"), "not verified");
    assert_blocked(find(res, "read"), "is handed values by bad");
    TEST_ASSERT_TRUE(find(res, "twice")->elidable);
    assert_blocked(find(res, "main"), "reaches bad");
}

/* B7 has open gaps: code that can reach a task keeps every check. */
void test_task_blocks(void) {
    const Iron_BorrowResult *res = analyze(
        "func start(n: Int) -> Int {\n"
        "    val h = spawn(\"job\") { return n }\n"
        "    return await h\n"
        "}\n"
        "func pure_part(n: Int) -> Int {\n    return n + 1\n}\n"
        "func main() {\n    println(\"{start(pure_part(1))}\")\n}\n");
    assert_blocked(find(res, "start"), "starts a task");
    assert_blocked(find(res, "main"), "reaches start (starts a task)");
    TEST_ASSERT_TRUE(find(res, "pure_part")->elidable);
}

/* A test block and a global initializer are not functions a build drops
 * checks in. */
void test_only_functions_and_methods(void) {
    const Iron_BorrowResult *res = analyze(
        "val base = 4\n"
        "func get() -> Int {\n    return base\n}\n"
        "func main() {\n    println(\"{get()}\")\n}\n");
    TEST_ASSERT_TRUE(find(res, "get")->elidable);
    for (int i = 0; i < res->count; i++) {
        const Iron_BorrowFunc *f = &res->funcs[i];
        if (f->decl && f->decl->kind == IRON_NODE_VAL_DECL) {
            TEST_ASSERT_FALSE(f->elidable);
            TEST_ASSERT_EQUAL_STRING("not a function or a method", f->elide_blocker);
        }
    }
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_no_rule_is_eligible);
    RUN_TEST(test_checks_name_their_rules);
    RUN_TEST(test_force_is_measurement_only);
    RUN_TEST(test_report_prints_the_table);
    RUN_TEST(test_verified_program_is_elidable);
    RUN_TEST(test_vouched_callee_blocks);
    RUN_TEST(test_values_from_unverified_callers);
    RUN_TEST(test_task_blocks);
    RUN_TEST(test_only_functions_and_methods);
    return UNITY_END();
}
