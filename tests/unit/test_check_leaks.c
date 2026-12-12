/* What one check leaves behind on its thread (#1466): the method index and
 * effect table of the structural rule, the registered prelude files and
 * the file markers the lexer recorded. Each is released by its owner, so a
 * process that checks many programs (the language server) does not keep
 * the last one of each thread, and `ironc check` exits with nothing held.
 * Leak detection is on for this test in Linux sanitizer builds. The state
 * is per thread, and LeakSanitizer counts what a live thread's variables
 * point at as held, so each check runs on a thread of its own that has
 * ended when the test exits, as `ironc` runs its command: a table that
 * thread still held is then reported. */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "analyzer/stdlib_prepend.h"
#include "hir/stdlib_origin.h"
#include "util/arena.h"
#include "diagnostics/diagnostics.h"
#include "util/pthread_compat.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) {
    iron_borrow_config_reset();
}

void tearDown(void) {
    iron_borrow_config_reset();
}

/* A method call on an object in a checked function: the structural rule
 * looks the method up in its index of the program's methods. */
static const char *METHOD_CALL =
    "object Bag {\n"
    "    var xs: [Int]\n"
    "    init() {\n"
    "        self.xs = [1, 2, 3]\n"
    "    }\n"
    "    func grow() {\n"
    "        self.xs.push(4)\n"
    "    }\n"
    "}\n"
    "//iron:borrow\n"
    "func f() {\n"
    "    var b = Bag()\n"
    "    b.grow()\n"
    "    for x in b.xs {\n"
    "        b.grow()\n"
    "    }\n"
    "}\n";

/* Run `body` on a thread and wait for it to end. */
static void on_a_thread(void *(*body)(void *)) {
    pthread_t th;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&th, NULL, body, NULL));
    TEST_ASSERT_EQUAL_INT(0, pthread_join(th, NULL));
}

/* Unity's assertions jump out of the test: a worker thread reports what it
 * found and the test's own thread asserts on it. */
static int g_errors, g_origin_before, g_origin_after, g_prepended;
static bool g_borrow, g_lib_dir, g_marker_before, g_marker_after;

static void *structural_check(void *arg) {
    (void)arg;
    Iron_Arena    arena = iron_arena_create(131072);
    Iron_DiagList diags = iron_diaglist_create();
    Iron_AnalyzeResult r = iron_analyze_buffer(METHOD_CALL, strlen(METHOD_CALL), "src/main.iron",
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL, 0);
    g_borrow = r.borrow != NULL;
    g_errors = diags.error_count;
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    return NULL;
}

/* The index and the effect table go when the rules of the check are done,
 * not at the next check of the thread: the last check holds nothing. */
void test_structural_rule_holds_nothing_after_a_check(void) {
    g_borrow = false;
    g_errors = -1;
    on_a_thread(structural_check);
    TEST_ASSERT_TRUE(g_borrow);
    /* `b.grow()` adds to `b.xs` inside the loop over it. */
    TEST_ASSERT_EQUAL_INT(1, g_errors);
}

static void *prelude_check(void *arg) {
    (void)arg;
    char *lib_dir = iron_stdlib_lib_dir();
    g_lib_dir = lib_dir != NULL;
    if (!lib_dir) return NULL;
    const char *user = "import math\nfunc main() {\n    println(\"{Math.sqrt(4.0)}\")\n}\n";
    char *source = (char *)malloc(strlen(user) + 1);
    if (!source) { free(lib_dir); return NULL; }
    memcpy(source, user, strlen(user) + 1);
    g_prepended = iron_stdlib_prepend(&source, "main.iron", lib_dir);

    Iron_Arena    arena = iron_arena_create(131072);
    Iron_DiagList diags = iron_diaglist_create();
    (void)iron_analyze_buffer(source, strlen(source), "main.iron", IRON_ANALYSIS_MODE_CLI,
                              &arena, &diags, NULL, g_prepended + 1);
    g_errors = diags.error_count;
    g_origin_before = iron_stdlib_origin_classify("main.iron");
    g_marker_before = iron_source_marker_get(0) != NULL;
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    free(source);
    free(lib_dir);

    iron_stdlib_prelude_release();
    g_origin_after = iron_stdlib_origin_classify("main.iron");
    g_marker_after = iron_source_marker_get(0) != NULL;
    return NULL;
}

/* The prelude registers each stdlib file it adds and the lexer records the
 * file markers; iron_stdlib_prelude_release forgets both. */
void test_prelude_release_forgets_the_prelude(void) {
    g_lib_dir = false;
    g_errors = g_prepended = -1;
    on_a_thread(prelude_check);
    TEST_ASSERT_TRUE(g_lib_dir);
    TEST_ASSERT_TRUE(g_prepended > 0);
    TEST_ASSERT_EQUAL_INT(0, g_errors);
    /* Registered and recorded while the analysis is read. */
    TEST_ASSERT_EQUAL_INT(0, g_origin_before);
    TEST_ASSERT_TRUE(g_marker_before);
    TEST_ASSERT_EQUAL_INT(-1, g_origin_after);
    TEST_ASSERT_FALSE(g_marker_after);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_structural_rule_holds_nothing_after_a_check);
    RUN_TEST(test_prelude_release_forgets_the_prelude);
    return UNITY_END();
}
