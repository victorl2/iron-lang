/* What one check leaves behind on its thread (#1466): the method index and
 * effect table of the structural rule, the registered prelude files and
 * the file markers the lexer recorded; the generic instances and the
 * interface answers of the analysis (#1526). Each is released by its owner, so a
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
    iron_borrow_config_set_default(IRON_BORROW_OFF);   /* a test turns the checker on itself */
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

/* A user generic used at a type argument: the analysis records the
 * instance in its table of the thread. */
static const char *GENERIC_USE =
    "object Bag[T] {\n"
    "    var xs: [T]\n"
    "    init() {\n"
    "        self.xs = []\n"
    "    }\n"
    "    func add(x: T) {\n"
    "        self.xs.push(x)\n"
    "    }\n"
    "}\n"
    "\n"
    "func main() {\n"
    "    var b = Bag[Int]()\n"
    "    b.add(3)\n"
    "    println(\"{b.xs.len()}\")\n"
    "}\n";

/* An interface value copied, with an implementor whose field is a `nocopy`
 * object or not: whether the interface is nocopy is answered from the
 * thread's cache. The two differ only in the field's type, so the two
 * programs have the same layout and the same number of declarations. */
static const char *IFACE_COPY_PLAIN =
    "object Tokena {\n"
    "    var n: Int\n"
    "    init(n: Int) {\n"
    "        self.n = n\n"
    "    }\n"
    "}\n"
    "\n"
    "nocopy object Tokenb {\n"
    "    var n: Int\n"
    "    init(n: Int) {\n"
    "        self.n = n\n"
    "    }\n"
    "}\n"
    "\n"
    "interface Work {\n"
    "    func run() -> Int\n"
    "}\n"
    "\n"
    "object Job impl Work {\n"
    "    var t: Tokena\n"
    "    init(n: Int) {\n"
    "        self.t = Tokena(n)\n"
    "    }\n"
    "    func run() -> Int {\n"
    "        return self.t.n\n"
    "    }\n"
    "}\n"
    "\n"
    "func main() {\n"
    "    var a: Work = Job(1)\n"
    "    var b = a.copy()\n"
    "    println(\"{a.run()} {b.run()}\")\n"
    "}\n";

static char *iface_copy_nocopy(void) {
    /* IFACE_COPY_PLAIN with `Tokenb`, the nocopy object, as the field. */
    size_t n = strlen(IFACE_COPY_PLAIN);
    char *s = (char *)malloc(n + 1);
    if (!s) return NULL;
    memcpy(s, IFACE_COPY_PLAIN, n + 1);
    const char *marks[] = { "var t: Tokena", "self.t = Tokena(n)" };
    for (int i = 0; i < 2; i++) {
        char *at = strstr(s, marks[i]);
        if (!at) { free(s); return NULL; }
        at[strlen(marks[i]) - (i == 0 ? 1 : 4)] = 'b';
    }
    return s;
}

/* One analysis of `src`, its arena freed: the number of errors, and of
 * E0286 among them. */
static int analyze_once(const char *src, int *copies) {
    Iron_Arena    arena = iron_arena_create(131072);
    Iron_DiagList diags = iron_diaglist_create();
    (void)iron_analyze_buffer(src, strlen(src), "src/main.iron", IRON_ANALYSIS_MODE_CLI, &arena,
                              &diags, NULL, 0);
    int errors = diags.error_count;
    if (copies) {
        *copies = 0;
        for (int i = 0; i < diags.count; i++)
            if (diags.items[i].level == IRON_DIAG_ERROR &&
                diags.items[i].code == IRON_ERR_COPY_OF_NOCOPY_TYPE)
                (*copies)++;
    }
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    return errors;
}

static void *generic_check(void *arg) {
    (void)arg;
    g_errors = analyze_once(GENERIC_USE, NULL);
    /* The instance's clone is lexed with file markers, whose owner is the
     * prelude release, as at the end of `ironc check`. */
    iron_stdlib_prelude_release();
    return NULL;
}

/* The instance table goes with the arena of its analysis (LeakSanitizer
 * reports it otherwise: the thread has ended). */
void test_generic_instances_go_with_the_analysis(void) {
    g_errors = -1;
    on_a_thread(generic_check);
    TEST_ASSERT_EQUAL_INT(0, g_errors);
}

static void *iface_check(void *arg) {
    (void)arg;
    g_errors = analyze_once(IFACE_COPY_PLAIN, NULL);
    return NULL;
}

/* The same for the interface cache. */
void test_interface_answers_go_with_the_analysis(void) {
    g_errors = -1;
    on_a_thread(iface_check);
    TEST_ASSERT_EQUAL_INT(0, g_errors);
}

/* Three analyses on one thread, each freed before the next: plain, nocopy,
 * plain, or the other way round. The cache was kept while the program had
 * the same address and the same number of declarations, so a program
 * allocated where the one before it was freed was answered from that
 * one's entries: E0286 missed or invented. Whether the address repeats
 * depends on the allocator (it does in the unsanitized build;
 * AddressSanitizer's quarantine keeps it from repeating), so this fails
 * without the fix only where memory is reused at once. */
static int g_runs[3], g_copies[3];
static bool g_nocopy_first;

static void *alternating_checks(void *arg) {
    (void)arg;
    char *nocopy = iface_copy_nocopy();
    if (!nocopy) return NULL;
    for (int i = 0; i < 3; i++) {
        bool is_nocopy = (i % 2 == 0) == g_nocopy_first;
        g_runs[i] = analyze_once(is_nocopy ? nocopy : IFACE_COPY_PLAIN, &g_copies[i]);
    }
    free(nocopy);
    return NULL;
}

static void expect_alternating(bool nocopy_first) {
    g_nocopy_first = nocopy_first;
    for (int i = 0; i < 3; i++) g_runs[i] = g_copies[i] = -1;
    on_a_thread(alternating_checks);
    for (int i = 0; i < 3; i++) {
        bool is_nocopy = (i % 2 == 0) == nocopy_first;
        TEST_ASSERT_EQUAL_INT_MESSAGE(is_nocopy ? 1 : 0, g_copies[i], is_nocopy ? "nocopy" : "plain");
        TEST_ASSERT_EQUAL_INT_MESSAGE(is_nocopy ? 1 : 0, g_runs[i], is_nocopy ? "nocopy" : "plain");
    }
}

void test_interface_answers_of_one_program_are_not_another_s_plain_first(void) {
    expect_alternating(false);
}

void test_interface_answers_of_one_program_are_not_another_s_nocopy_first(void) {
    expect_alternating(true);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_structural_rule_holds_nothing_after_a_check);
    RUN_TEST(test_prelude_release_forgets_the_prelude);
    RUN_TEST(test_generic_instances_go_with_the_analysis);
    RUN_TEST(test_interface_answers_go_with_the_analysis);
    RUN_TEST(test_interface_answers_of_one_program_are_not_another_s_plain_first);
    RUN_TEST(test_interface_answers_of_one_program_are_not_another_s_nocopy_first);
    return UNITY_END();
}
