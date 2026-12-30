/* test_borrow_many_programs.c: the answer about a program does not depend on
 * the programs the same process checked before it (#3707).
 *
 * `ironc` checks one program and ends. The language server checks one after
 * another, and what the thread rule keeps of a program (borrow_threads.c)
 * points into it. What is kept is kept for each thread, so the answer of a
 * thread that has just started is the right one: every program here is checked
 * on a thread of its own, and then all of them on one. After each comes PROBE,
 * whose race is found only through the functions the program has as values. */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "analyzer/stdlib_prepend.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

static const char PROBE[] =
    "object Cell {\n"
    "    var v: Int\n"
    "    init(v: Int) { self.v = v }\n"
    "}\n"
    "func rd(c: shared Cell) -> Int {\n"
    "    var a = 0\n"
    "    val own = Mutex(0)\n"
    "    for i in range(20000) {\n"
    "        own.lock().set(i)\n"
    "        a += c.v\n"
    "    }\n"
    "    println(\"r {a >= 0}\")\n"
    "    return a\n"
    "}\n"
    "object D {\n"
    "    val c: shared Cell\n"
    "    val n: Int\n"
    "}\n"
    "object Bx {\n"
    "    val m: Mutex[D]\n"
    "    init(v: D) { self.m = Mutex(v) }\n"
    "    readonly func put() { for i in range(10000) { self.m.lock().get().c.v += 1 } }\n"
    "    readonly func get() -> Int {\n"
    "        val g = self.m.lock()\n"
    "        return g.get().c.v\n"
    "    }\n"
    "}\n"
    "val gq = Channel[shared Bx](4)\n"
    "func go() { gq.recv().put() }\n"
    "object Hold { val f: threadsafe func() -> Void }\n"
    "func main() {\n"
    "    val c = shared Cell(0)\n"
    "    val b = shared Bx(D(c, 1))\n"
    "    gq.send(b)\n"
    "    val h = Hold(go)\n"
    "    val t = spawn(\"t\") { return rd(c) }\n"
    "    h.f()\n"
    "    println(\"{await t}\")\n"
    "}\n";

/* A task that calls a function value and writes a local: the rule for lent
 * values asks what the function values of the program do. */
static const char LENDS[] =
    "func both(f: threadsafe func(Int) -> Int) {\n"
    "    var total = 0\n"
    "    val t = spawn(\"t\") { total = f(1) }\n"
    "    await t\n"
    "    println(\"{total}\")\n"
    "}\n"
    "func main() { both(func(n: Int) -> Int { return n + 1 }) }\n";

typedef struct {
    const char *name;
    const char *src;
    char *answer;   /* malloc'd: a line for each diagnostic */
} Check;

static char *g_lib;

static void check(Check *k) {
    char *buf = strdup(k->src);
    int prepended = iron_stdlib_prepend(&buf, k->name, g_lib);
    Iron_Arena arena = iron_arena_create(131072);
    Iron_DiagList diags = iron_diaglist_create();
    (void)iron_analyze_buffer(buf, strlen(buf), k->name, IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL,
                              prepended + 1);
    size_t size = 1;
    for (int i = 0; i < diags.count; i++) size += strlen(diags.items[i].message) + 32;
    k->answer = calloc(1, size);
    for (int i = 0; i < diags.count; i++) {
        size_t at = strlen(k->answer);
        snprintf(k->answer + at, size - at, "%d:%u: %s\n", diags.items[i].code, diags.items[i].span.line,
                 diags.items[i].message);
    }
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
    iron_stdlib_prelude_release();
    free(buf);
}

static void *check_run(void *arg) {
    check(arg);
    return NULL;
}

static char *checked_alone(const char *name, const char *src) {
    Check k = { name, src, NULL };
    pthread_attr_t attr;
    pthread_t thread;
    TEST_ASSERT_EQUAL_INT(0, pthread_attr_init(&attr));
    TEST_ASSERT_EQUAL_INT(0, pthread_attr_setstacksize(&attr, (size_t)16 << 20));
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, &attr, check_run, &k));
    TEST_ASSERT_EQUAL_INT(0, pthread_join(thread, NULL));
    pthread_attr_destroy(&attr);
    return k.answer;
}

static char *checked_here(const char *name, const char *src) {
    Check k = { name, src, NULL };
    check(&k);
    return k.answer;
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(f, path);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *text = calloc(1, (size_t)n + 1);
    TEST_ASSERT_EQUAL_size_t((size_t)n, fread(text, 1, (size_t)n, f));
    fclose(f);
    return text;
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* Every STEP-th program about threads of the directory. */
static int sweep(const char *dir, int step, const char *probe_alone) {
    static char *names[4096];
    int count = 0, done = 0;
    DIR *d = opendir(dir);
    TEST_ASSERT_NOT_NULL_MESSAGE(d, dir);
    for (struct dirent *e; (e = readdir(d)) && count < 4096;) {
        size_t n = strlen(e->d_name);
        if (strncmp(e->d_name, "thread_", 7) == 0 && n > 5 && strcmp(e->d_name + n - 5, ".iron") == 0)
            names[count++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, (size_t)count, sizeof(names[0]), by_name);
    for (int i = 0; i < count; i++) {
        if (i % step == 0) {
            char path[1024];
            snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
            char *src = slurp(path);
            char *alone = checked_alone(path, src), *here = checked_here(path, src);
            TEST_ASSERT_EQUAL_STRING_MESSAGE(alone, here, path);
            char *probe = checked_here("probe.iron", PROBE);
            TEST_ASSERT_EQUAL_STRING_MESSAGE(probe_alone, probe, path);
            free(probe);
            free(here);
            free(alone);
            free(src);
            done++;
        }
        free(names[i]);
    }
    return done;
}

static void test_a_program_is_checked_as_if_it_were_the_first(void) {
    char *probe = checked_alone("probe.iron", PROBE);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(probe, "379:"), probe);
    int done = sweep("tests/compile_fail/borrow", 4, probe) + sweep("tests/integration/borrow_accept", 2, probe);
    TEST_ASSERT_GREATER_THAN_INT(40, done);
    free(probe);
}

static void test_what_the_rule_for_lent_values_reads_is_not_kept(void) {
    char *probe = checked_alone("probe.iron", PROBE), *lends = checked_alone("lends.iron", LENDS);
    TEST_ASSERT_EQUAL_STRING("", lends);
    for (int i = 0; i < 3; i++) {
        char *first = checked_here("lends.iron", LENDS), *second = checked_here("probe.iron", PROBE);
        TEST_ASSERT_EQUAL_STRING(lends, first);
        TEST_ASSERT_EQUAL_STRING(probe, second);
        free(second);
        free(first);
    }
    free(lends);
    free(probe);
}

int main(void) {
    UNITY_BEGIN();
    g_lib = iron_stdlib_lib_dir();
    TEST_ASSERT_NOT_NULL(g_lib);
    RUN_TEST(test_what_the_rule_for_lent_values_reads_is_not_kept);
    RUN_TEST(test_a_program_is_checked_as_if_it_were_the_first);
    free(g_lib);
    return UNITY_END();
}
