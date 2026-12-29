/* test_borrow_cache.c — the borrow checker's per-function result cache
 * (#959): what is a hit, what is a miss, and that a replayed result is the
 * one a fresh analysis gives. */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_cache.h"
#include "hir/stdlib_origin.h"
#include "util/arena.h"
#include "util/os.h"
#include "diagnostics/diagnostics.h"
#include "stb_ds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif

static Iron_Arena    arena;
static Iron_DiagList diags;
static char          dir[512];
static char          table_path[600];

void setUp(void) {
    arena = iron_arena_create(131072);
    diags = iron_diaglist_create();
    iron_borrow_config_reset();
    iron_borrow_config_set_default(IRON_BORROW_OFF);   /* a test turns the checker on itself */
    iron_borrow_cache_config_reset();
    iron_borrow_cache_set_rules_version(0);
    iron_borrow_cache_memory_clear();
    iron_stdlib_origin_reset();
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = getenv("TEMP");
    snprintf(dir, sizeof(dir), "%s/iron-borrow-cache-test-%ld", tmp && tmp[0] ? tmp : "/tmp",
             (long)getpid());
    snprintf(table_path, sizeof(table_path), "%s/table-v1.bin", dir);
    remove(table_path);
    iron_borrow_cache_config_set_dir(dir);
    iron_borrow_cache_config_set_min_funcs(0);
}

void tearDown(void) {
    remove(table_path);
    rmdir(dir);
    iron_borrow_config_reset();
    iron_borrow_cache_config_reset();
    iron_borrow_cache_set_rules_version(0);
    iron_stdlib_origin_reset();
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

/* A new diagnostic list for the next analysis; the old diagnostics stay
 * valid (their text is in the arena). */
static void fresh_diags(void) {
    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();
}

static Iron_BorrowResult *run(const char *src) {
    fresh_diags();
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), "src/main.iron",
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

static bool str_eq(const char *a, const char *b) {
    return (!a && !b) || (a && b && strcmp(a, b) == 0);
}

/* One diagnostic as a line of text: everything a reader sees. */
static void describe(const Iron_Diagnostic *d, char *out, size_t n) {
    snprintf(out, n, "E%04d %u:%u-%u:%u [%s] label=[%s] rel=%u:%u-%u:%u [%s] help=[%s]",
             d->code, d->span.line, d->span.col, d->span.end_line, d->span.end_col,
             d->message ? d->message : "", d->label ? d->label : "",
             d->related_span.line, d->related_span.col, d->related_span.end_line,
             d->related_span.end_col, d->related_label ? d->related_label : "",
             d->suggestion ? d->suggestion : "");
}

/* The diagnostics and stamps of `src` analyzed with the cache as it is
 * must be those of an analysis that uses no cache. */
static Iron_BorrowResult *run_and_compare(const char *src) {
    Iron_BorrowResult *cached = run(src);
    int count = diags.count;
    char (*lines)[700] = malloc(sizeof(*lines) * (size_t)(count ? count : 1));
    TEST_ASSERT_NOT_NULL(lines);
    for (int i = 0; i < count; i++) describe(&diags.items[i], lines[i], sizeof(lines[i]));

    iron_borrow_cache_config_disable();
    Iron_BorrowResult *plain = run(src);
    iron_borrow_cache_config_reset();
    iron_borrow_cache_config_set_dir(dir);
    iron_borrow_cache_config_set_min_funcs(0);
    TEST_ASSERT_FALSE(plain->cached);
    TEST_ASSERT_EQUAL_INT(0, plain->loaded);

    TEST_ASSERT_EQUAL_INT(diags.count, count);
    for (int i = 0; i < count; i++) {
        char line[700];
        describe(&diags.items[i], line, sizeof(line));
        TEST_ASSERT_EQUAL_STRING(line, lines[i]);
    }
    free(lines);
    TEST_ASSERT_EQUAL_INT(plain->count, cached->count);
    for (int i = 0; i < plain->count; i++) {
        const Iron_BorrowFunc *a = &plain->funcs[i], *b = &cached->funcs[i];
        TEST_ASSERT_EQUAL_STRING(a->name, b->name);
        TEST_ASSERT_EQUAL_INT(a->stamp, b->stamp);
        TEST_ASSERT_EQUAL_INT(a->violations, b->violations);
        TEST_ASSERT_EQUAL_INT(a->reason_code, b->reason_code);
        TEST_ASSERT_EQUAL_UINT(a->reason_span.line, b->reason_span.line);
        TEST_ASSERT_EQUAL_UINT(a->reason_span.col, b->reason_span.col);
        TEST_ASSERT_TRUE(str_eq(a->reason_message, b->reason_message));
        TEST_ASSERT_TRUE(str_eq(a->summary, b->summary));
    }
    return cached;
}

/* Three functions: one clean, one that uses a freed value, one that calls
 * both. */
#define HEAD \
    "object Buffer {\n" \
    "    val id: Int\n" \
    "}\n"
#define PEEK \
    "func peek() -> Int {\n" \
    "    val buf = heap Buffer(1)\n" \
    "    free buf\n" \
    "    return buf.id\n" \
    "}\n"
#define FINE \
    "func fine() -> Int {\n" \
    "    val buf = heap Buffer(1)\n" \
    "    val id = buf.id\n" \
    "    free buf\n" \
    "    return id\n" \
    "}\n"
#define BOTH \
    "func both() -> Int {\n" \
    "    return peek() + fine()\n" \
    "}\n"

static const char *SRC = HEAD PEEK FINE BOTH;

void test_second_run_loads_everything(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    Iron_BorrowResult *cold = run(SRC);
    TEST_ASSERT_TRUE(cold->cached);
    TEST_ASSERT_EQUAL_INT(3, cold->analyzed);
    TEST_ASSERT_EQUAL_INT(0, cold->loaded);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);

    Iron_BorrowResult *warm = run_and_compare(SRC);
    TEST_ASSERT_EQUAL_INT(0, warm->analyzed);
    TEST_ASSERT_EQUAL_INT(3, warm->loaded);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(warm, "peek")->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(warm, "fine")->stamp);
}

void test_no_directory_means_no_cache(void) {
    iron_borrow_cache_config_set_dir(NULL);
    Iron_BorrowResult *a = run(SRC);
    Iron_BorrowResult *b = run(SRC);
    TEST_ASSERT_FALSE(a->cached);
    TEST_ASSERT_FALSE(b->cached);
    TEST_ASSERT_EQUAL_INT(3, b->analyzed);
    TEST_ASSERT_EQUAL_INT(0, b->loaded);
}

void test_disabled_reads_and_writes_nothing(void) {
    iron_borrow_cache_config_disable();
    Iron_BorrowResult *a = run(SRC);
    TEST_ASSERT_FALSE(a->cached);
    FILE *f = fopen(table_path, "rb");
    TEST_ASSERT_NULL(f);
}

void test_body_edit_analyzes_one_function(void) {
    run(SRC);
    /* `fine` changes and is still verified: `both` is not looked at. */
    const char *edited = HEAD PEEK
        "func fine() -> Int {\n"
        "    val buf = heap Buffer(2)\n"
        "    val id = buf.id + 1\n"
        "    free buf\n"
        "    return id\n"
        "}\n" BOTH;
    Iron_BorrowResult *r = run_and_compare(edited);
    TEST_ASSERT_EQUAL_INT(1, r->analyzed);
    TEST_ASSERT_EQUAL_INT(2, r->loaded);
}

void test_stamp_change_reaches_the_callers(void) {
    run(SRC);
    /* `fine` now uses a freed value: its stamp changes, so `both`, which
     * calls it, has another key. `peek` does not call it. */
    const char *edited = HEAD PEEK
        "func fine() -> Int {\n"
        "    val buf = heap Buffer(1)\n"
        "    free buf\n"
        "    return buf.id\n"
        "}\n" BOTH;
    Iron_BorrowResult *r = run_and_compare(edited);
    TEST_ASSERT_EQUAL_INT(2, r->analyzed);
    TEST_ASSERT_EQUAL_INT(1, r->loaded);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(r, "fine")->stamp);
}

void test_comments_and_layout_of_a_clean_function_are_not_an_edit(void) {
    run(SRC);
    const char *edited = HEAD PEEK
        "// what it does\n"
        "func fine() -> Int {\n"
        "\n"
        "    val buf   =   heap Buffer(1)   // made here\n"
        "    // read before it goes\n"
        "    val id = buf.id\n"
        "        free buf\n"
        "    return id\n"
        "}\n" BOTH;
    Iron_BorrowResult *r = run_and_compare(edited);
    TEST_ASSERT_EQUAL_INT(0, r->analyzed);
    TEST_ASSERT_EQUAL_INT(3, r->loaded);
}

void test_moved_function_replays_at_its_new_lines(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    run(SRC);
    TEST_ASSERT_EQUAL_UINT(7, diags.items[0].span.line);
    const char *moved =
        "// a comment\n"
        "\n"
        "func first() -> Int {\n"
        "    return 0\n"
        "}\n" HEAD PEEK FINE BOTH;
    Iron_BorrowResult *r = run_and_compare(moved);
    /* Only the new function is analyzed. */
    TEST_ASSERT_EQUAL_INT(1, r->analyzed);
    TEST_ASSERT_EQUAL_INT(3, r->loaded);
    iron_borrow_config_set_default(IRON_BORROW_ON);
    run(moved);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_UINT(12, diags.items[0].span.line);
    TEST_ASSERT_EQUAL_UINT(11, diags.items[0].related_span.line);
    TEST_ASSERT_EQUAL_STRING("freed here", diags.items[0].related_label);
}

void test_relaid_function_with_violations_is_analyzed_again(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    run(SRC);
    /* The same tokens, other columns and lines: the stored positions would
     * be wrong, so `peek` alone is analyzed again. */
    const char *relaid = HEAD
        "func peek() -> Int {\n"
        "    val buf = heap Buffer(1)\n"
        "\n"
        "        free buf\n"
        "    return     buf.id\n"
        "}\n" FINE BOTH;
    Iron_BorrowResult *r = run_and_compare(relaid);
    TEST_ASSERT_EQUAL_INT(1, r->analyzed);
    TEST_ASSERT_EQUAL_INT(2, r->loaded);
    /* And the new layout is what is stored now. */
    r = run_and_compare(relaid);
    TEST_ASSERT_EQUAL_INT(0, r->analyzed);
}

void test_enforcement_is_applied_on_replay(void) {
    /* Stored with the checker off: nothing was reported. */
    Iron_BorrowResult *off = run(SRC);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(off, "peek")->stamp);
    /* Replayed with it on: the same entry is now an error. */
    iron_borrow_config_set_default(IRON_BORROW_ON);
    Iron_BorrowResult *on = run(SRC);
    TEST_ASSERT_EQUAL_INT(0, on->analyzed);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_CONSUMED, diags.items[0].code);
    /* And vouched by a hint on the next run: the hint is a new token-free
     * directive, so the function is another key and is analyzed. */
    const char *vouched = HEAD "//iron:noborrow\n" PEEK FINE BOTH;
    Iron_BorrowResult *v = run_and_compare(vouched);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VOUCHED, find(v, "peek")->stamp);
}

void test_callee_signature_change_is_a_miss_for_the_caller(void) {
    const char *before =
        "func scale(x: Int) -> Int {\n"
        "    return x * 2\n"
        "}\n"
        "func other() -> Int {\n"
        "    return 3\n"
        "}\n"
        "func user() -> Int {\n"
        "    val n = scale(4)\n"
        "    return 1\n"
        "}\n";
    const char *after =
        "func scale(x: Int) -> Float {\n"
        "    return 2.0\n"
        "}\n"
        "func other() -> Int {\n"
        "    return 3\n"
        "}\n"
        "func user() -> Int {\n"
        "    val n = scale(4)\n"
        "    return 1\n"
        "}\n";
    run(before);
    Iron_BorrowResult *r = run_and_compare(after);
    /* `scale` was edited; `user` reads its signature; `other` does neither. */
    TEST_ASSERT_EQUAL_INT(2, r->analyzed);
    TEST_ASSERT_EQUAL_INT(1, r->loaded);
}

void test_type_fact_change_is_a_miss_for_its_users(void) {
    const char *before =
        "object Pair {\n"
        "    val a: Int\n"
        "    val b: Int\n"
        "}\n"
        "func sum(p: Pair) -> Int {\n"
        "    return p.a + p.b\n"
        "}\n"
        "func other() -> Int {\n"
        "    return 3\n"
        "}\n";
    const char *field_added =
        "object Pair {\n"
        "    val a: Int\n"
        "    val b: Int\n"
        "    val c: Int\n"
        "}\n"
        "func sum(p: Pair) -> Int {\n"
        "    return p.a + p.b\n"
        "}\n"
        "func other() -> Int {\n"
        "    return 3\n"
        "}\n";
    const char *field_retyped =
        "object Pair {\n"
        "    val a: Int\n"
        "    val b: Int\n"
        "    val c: Float\n"
        "}\n"
        "func sum(p: Pair) -> Int {\n"
        "    return p.a + p.b\n"
        "}\n"
        "func other() -> Int {\n"
        "    return 3\n"
        "}\n";
    run(before);
    Iron_BorrowResult *r = run_and_compare(field_added);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(r, "other")->stamp);
    /* `sum` reads Pair's fields. */
    TEST_ASSERT_EQUAL_INT(1, r->analyzed);
    TEST_ASSERT_EQUAL_INT(1, r->loaded);
    r = run_and_compare(field_retyped);
    TEST_ASSERT_EQUAL_INT(1, r->analyzed);
    TEST_ASSERT_EQUAL_INT(1, r->loaded);
}

void test_drop_block_is_a_type_fact(void) {
    const char *before =
        "object Res {\n"
        "    val id: Int\n"
        "    init(id: Int) {\n"
        "        self.id = id\n"
        "    }\n"
        "}\n"
        "func use() -> Int {\n"
        "    val r = Res(1)\n"
        "    return r.id\n"
        "}\n";
    const char *after =
        "object Res {\n"
        "    val id: Int\n"
        "    init(id: Int) {\n"
        "        self.id = id\n"
        "    }\n"
        "    drop {\n"
        "    }\n"
        "}\n"
        "func use() -> Int {\n"
        "    val r = Res(1)\n"
        "    return r.id\n"
        "}\n";
    run(before);
    Iron_BorrowResult *r = run_and_compare(after);
    /* `use` holds a Res, which now has a destructor; `Res.init` builds one;
     * `Res.drop` is new. */
    TEST_ASSERT_EQUAL_INT(0, r->loaded);
    TEST_ASSERT_EQUAL_INT(3, r->analyzed);
}

void test_mutually_recursive_functions_are_one_group(void) {
    const char *before =
        "func even(n: Int) -> Bool {\n"
        "    if n == 0 { return true }\n"
        "    return odd(n - 1)\n"
        "}\n"
        "func odd(n: Int) -> Bool {\n"
        "    if n == 0 { return false }\n"
        "    return even(n - 1)\n"
        "}\n"
        "func alone() -> Int {\n"
        "    return 1\n"
        "}\n";
    const char *after =
        "func even(n: Int) -> Bool {\n"
        "    if n == 0 { return true }\n"
        "    return odd(n - 1)\n"
        "}\n"
        "func odd(n: Int) -> Bool {\n"
        "    if n <= 0 { return false }\n"
        "    return even(n - 1)\n"
        "}\n"
        "func alone() -> Int {\n"
        "    return 1\n"
        "}\n";
    Iron_BorrowResult *cold = run(before);
    TEST_ASSERT_EQUAL_INT(3, cold->analyzed);
    Iron_BorrowResult *warm = run_and_compare(before);
    TEST_ASSERT_EQUAL_INT(3, warm->loaded);
    Iron_BorrowResult *r = run_and_compare(after);
    /* An edit to one member is an edit to the group. */
    TEST_ASSERT_EQUAL_INT(2, r->analyzed);
    TEST_ASSERT_EQUAL_INT(1, r->loaded);
}

void test_global_initializers_are_always_analyzed(void) {
    const char *src =
        "val LIMIT = 10\n"
        "func get() -> Int {\n"
        "    return LIMIT\n"
        "}\n";
    run(src);
    Iron_BorrowResult *r = run_and_compare(src);
    TEST_ASSERT_EQUAL_INT(1, r->analyzed);
    TEST_ASSERT_EQUAL_INT(1, r->loaded);
}

/* ── What the rules read from other functions ─────────────────────────────── */

#define SLOT(SET_BODY) \
    "object P {\n" \
    "    val hp: Int\n" \
    "}\n" \
    "object Slot {\n" \
    "    var p: ?*P\n" \
    "    init() {\n" \
    "        self.p = null\n" \
    "    }\n" \
    "    func set(x: *P) {\n" \
    SET_BODY \
    "    }\n" \
    "}\n" \
    "func other() -> Int {\n" \
    "    return 3\n" \
    "}\n" \
    "func user() -> Int {\n" \
    "    var slot = Slot()\n" \
    "    {\n" \
    "        val inner = P(8)\n" \
    "        slot.set(inner)\n" \
    "    }\n" \
    "    val q = slot.p\n" \
    "    if q != null {\n" \
    "        return q.hp\n" \
    "    }\n" \
    "    return 0\n" \
    "}\n"

void test_inferred_summary_change_reaches_the_caller(void) {
    Iron_BorrowResult *first = run_and_compare(SLOT("        val n = x.hp\n"));
    TEST_ASSERT_EQUAL_INT(0, find(first, "user")->violations);
    /* `set` now keeps its argument in `self`: `user` leaves a pointer to a
     * dead local in `slot`, and only an analysis of `user` can say so. */
    Iron_BorrowResult *r = run_and_compare(SLOT("        self.p = x\n"));
    TEST_ASSERT_EQUAL_INT(1, find(r, "user")->violations);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_OUTLIVES, find(r, "user")->reason_code);
    TEST_ASSERT_EQUAL_INT(2, r->analyzed);
    TEST_ASSERT_TRUE(r->loaded >= 2);
    /* And back. */
    Iron_BorrowResult *back = run_and_compare(SLOT("        val n = x.hp\n"));
    TEST_ASSERT_EQUAL_INT(0, find(back, "user")->violations);
}

void test_edit_that_keeps_the_summary_stops_at_the_function(void) {
    run(SLOT("        val n = x.hp\n"));
    Iron_BorrowResult *r = run_and_compare(SLOT("        val n = x.hp + 1\n"));
    /* `set` was edited and its summary is what it was: `user` is not read. */
    TEST_ASSERT_EQUAL_INT(1, r->analyzed);
}

#define LEVEL(OTHER_BODY) \
    "var level = 0\n" \
    "func other() -> Int {\n" \
    OTHER_BODY \
    "    return 3\n" \
    "}\n" \
    "func plain() -> Int {\n" \
    "    return 4\n" \
    "}\n" \
    "func user() -> Int {\n" \
    "    val t = spawn(\"reader\") {\n" \
    "        return level\n" \
    "    }\n" \
    "    return await t\n" \
    "}\n"

void test_global_written_elsewhere_reaches_the_task_that_reads_it(void) {
    Iron_BorrowResult *first = run_and_compare(LEVEL(""));
    TEST_ASSERT_EQUAL_INT(0, find(first, "user")->violations);
    Iron_BorrowResult *r = run_and_compare(LEVEL("    level = 4\n"));
    TEST_ASSERT_EQUAL_INT(1, find(r, "user")->violations);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_GLOBAL_RACE, find(r, "user")->reason_code);
    /* `plain` starts no task and is not concerned. */
    TEST_ASSERT_TRUE(r->loaded >= 1);
    Iron_BorrowResult *again = run_and_compare(LEVEL("    level = 4\n"));
    TEST_ASSERT_EQUAL_INT(1, find(again, "user")->violations);
}

/* What runs without its name being written (#3673, #3684): `user` is not
 * edited, the function a global holds, the block of a type or a function
 * used as a value is. */
#define UNNAMED(CODE, MAIN) \
    "object Cell {\n    var v: Int\n    init(v: Int) { self.v = v }\n}\n" \
    "val g = shared Cell(0)\n" \
    CODE \
    "func user() -> Int {\n" \
    "    val a = g\n" \
    "    val t = spawn(\"t\") { return a.v }\n" \
    MAIN \
    "    return await t\n" \
    "}\n"

static void unnamed(const char *quiet, const char *racing) {
    TEST_ASSERT_EQUAL_INT(0, find(run_and_compare(quiet), "user")->violations);
    Iron_BorrowResult *r = run_and_compare(racing);
    TEST_ASSERT_TRUE(find(r, "user")->violations >= 1);
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_NOT_SENDABLE, find(r, "user")->reason_code);
    TEST_ASSERT_TRUE(find(run_and_compare(racing), "user")->violations >= 1);
    TEST_ASSERT_EQUAL_INT(0, find(run_and_compare(quiet), "user")->violations);
}

#define HELD(BODY) UNNAMED("val F: func() -> Void = func() { " BODY " }\n", "    F()\n")
#define BLOCK(BODY) \
    UNNAMED("object D {\n    val n: Int\n    drop { " BODY " }\n}\n", \
            "    if true {\n        val x = D(1)\n        println(\"{x.n}\")\n    }\n")
#define VALUE(BODY) \
    UNNAMED("object Hook { val f: func() -> Void }\n" \
            "func load() { g.v = 2 }\n" \
            "func hit() { " BODY " }\n" \
            "func make() -> Hook { return Hook(hit) }\n", \
            "    val h = make()\n    val f = h.f\n    f()\n")

void test_the_function_a_global_holds_is_in_the_callers_key(void) {
    unnamed(HELD("println(\"on\")"), HELD("g.v = 1"));
}

void test_the_block_of_a_type_is_in_the_key_of_who_runs_it(void) {
    unnamed(BLOCK("println(\"on\")"), BLOCK("g.v = 1"));
}

void test_a_function_used_as_a_value_is_in_the_key_of_who_calls_one(void) {
    unnamed(VALUE("println(\"on\")"), VALUE("g.v = 1"));
}

/* The blocks of one value run in the order its fields end, and a function
 * value runs those of what one lambda of the program captured. */
#define PARTS(FIELDS, KEEPER) \
    "object Cell {\n    var v: Int\n    init(v: Int) { self.v = v }\n}\n" \
    "object Tail {\n    val c: shared Cell\n    drop {\n        val e = self.c\n" \
    "        spawn(\"t\") { println(\"{e.v}\") }\n    }\n}\n" \
    "object Mark {\n    val c: shared Cell\n    drop { self.c.v += 1 }\n}\n" \
    "object Both {\n" FIELDS "    init(c: shared Cell) {\n        self.a = Tail(c)\n        self.b = Mark(c)\n    }\n}\n" \
    KEEPER \
    "object Two { val x: Both }\nobject Three { val x: Two }\nobject Four { val x: Three }\n" \
    "interface Any4 { readonly func id() -> Int }\n" \
    "object Five impl Any4 {\n    val x: Four\n    init(c: shared Cell) { self.x = Four(Three(Two(Both(c)))) }\n" \
    "    readonly func id() -> Int { return 5 }\n}\n" \
    "func make(c: shared Cell) -> Any4 { return Five(c) }\n" \
    "func user(c: shared Cell) {\n    val x = make(c)\n    println(\"on\")\n}\n" \
    "func holder(h: Hook) {\n    val g = h.f\n    println(\"on\")\n}\n" \
    "object Hook { val f: func() -> Void }\n"
#define SOONER "    val a: Tail\n    val b: Mark\n"
#define LATER  "    val b: Mark\n    val a: Tail\n"

void test_the_order_the_fields_of_a_value_end_in_is_in_the_key(void) {
    unnamed(PARTS(SOONER, ""), PARTS(LATER, ""));
}

#define KEEPS(CAPTURED) \
    PARTS(SOONER, "func keep(c: shared Cell) -> func() -> Void {\n    val a = Tail(c)\n    val b = Mark(c)\n" \
                  "    println(\"{a.c.v + b.c.v}\")\n    return func() { println(\"" CAPTURED "\") }\n}\n")

void test_what_a_lambda_captured_is_in_the_key_of_who_ends_a_function(void) {
    TEST_ASSERT_EQUAL_INT(0, find(run_and_compare(KEEPS("on")), "holder")->violations);
    Iron_BorrowResult *r = run_and_compare(KEEPS("{a.c.v + b.c.v}"));
    TEST_ASSERT_TRUE(find(r, "holder")->violations >= 1);
    TEST_ASSERT_EQUAL_INT(0, find(run_and_compare(KEEPS("{a.c.v}")), "holder")->violations);
}

#define STORED_WRITE(FIELD) \
    "object Pair {\n    var n: Int\n    var m: Int\n}\n" \
    "var cell = Pair(0, 0)\n" \
    "//iron:noborrow\nfunc update() {\n" \
    "    val p = Ptr.cast[Pair](Ptr.of(cell))\n" \
    "    p." FIELD " = 1\n}\n" \
    "func user() -> Int {\n" \
    "    val t = spawn(\"read\") { return cell.n }\n" \
    "    update()\n    return await t\n}\n"

void test_stored_global_field_is_in_the_callers_key(void) {
    TEST_ASSERT_EQUAL_INT(0, find(run_and_compare(STORED_WRITE("m")), "user")->violations);
    Iron_BorrowResult *changed = run_and_compare(STORED_WRITE("n"));
    TEST_ASSERT_EQUAL_INT(IRON_ERR_BORROW_GLOBAL_RACE, find(changed, "user")->reason_code);
    TEST_ASSERT_EQUAL_INT(0, find(run_and_compare(STORED_WRITE("m")), "user")->violations);
}

#define TOUCH(BODY) \
    "var names = [\"a name long enough to be kept on the heap\", \"b\"]\n" \
    "func wipe() -> Int {\n    names = []\n    return 1\n}\n" \
    "func width(k: String, n: Int) -> Int {\n    return k.len() + n\n}\n" \
    "func touch(f: func() -> Int) -> Int {\n" \
    BODY \
    "}\n" \
    "func user() -> Int {\n" \
    "    val h = wipe\n" \
    "    return width(names[0], touch(h))\n" \
    "}\n"

void test_what_a_callee_does_with_a_function_it_is_given_is_in_the_key(void) {
    /* B3 counts the function value as run, and `names[0]` as changed while
     * it is in use, only when `touch` runs its parameter. (A lambda written
     * at the call is compared whatever the callee does with it, #1522, so
     * it no longer shows the difference.) */
    Iron_BorrowResult *first = run_and_compare(TOUCH("    return f()\n"));
    TEST_ASSERT_EQUAL_INT(1, find(first, "user")->violations);
    Iron_BorrowResult *r = run_and_compare(TOUCH("    return 1\n"));
    TEST_ASSERT_EQUAL_INT(0, find(r, "user")->violations);
    Iron_BorrowResult *back = run_and_compare(TOUCH("    return f()\n"));
    TEST_ASSERT_EQUAL_INT(1, find(back, "user")->violations);
}

static long file_size(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

void test_damaged_table_is_ignored_and_rewritten(void) {
    iron_borrow_config_set_default(IRON_BORROW_ON);
    run(SRC);
    long size = file_size(table_path);
    TEST_ASSERT_TRUE(size > 28);

    /* One byte changed in the middle. */
    FILE *f = fopen(table_path, "r+b");
    TEST_ASSERT_NOT_NULL(f);
    fseek(f, size / 2, SEEK_SET);
    int c = fgetc(f);
    fseek(f, size / 2, SEEK_SET);
    fputc(c ^ 0x5a, f);
    fclose(f);
    Iron_BorrowResult *r = run_and_compare(SRC);
    TEST_ASSERT_EQUAL_INT(3, r->analyzed);
    TEST_ASSERT_EQUAL_INT(0, r->loaded);
    r = run_and_compare(SRC);
    TEST_ASSERT_EQUAL_INT(3, r->loaded);

    /* Cut short. */
    f = fopen(table_path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs("IRBC", f);
    fclose(f);
    r = run_and_compare(SRC);
    TEST_ASSERT_EQUAL_INT(3, r->analyzed);
    r = run_and_compare(SRC);
    TEST_ASSERT_EQUAL_INT(3, r->loaded);

    /* Not a table at all. */
    f = fopen(table_path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    for (int i = 0; i < 4096; i++) fputc(i & 0xff, f);
    fclose(f);
    r = run_and_compare(SRC);
    TEST_ASSERT_EQUAL_INT(3, r->analyzed);
}

void test_another_rules_version_misses(void) {
    run(SRC);
    iron_borrow_cache_set_rules_version(IRON_BORROW_RULES_VERSION + 1);
    Iron_BorrowResult *r = run_and_compare(SRC);
    TEST_ASSERT_EQUAL_INT(3, r->analyzed);
    TEST_ASSERT_EQUAL_INT(0, r->loaded);
    /* The table now belongs to the new version. */
    r = run_and_compare(SRC);
    TEST_ASSERT_EQUAL_INT(3, r->loaded);
    iron_borrow_cache_set_rules_version(0);
    r = run_and_compare(SRC);
    TEST_ASSERT_EQUAL_INT(3, r->analyzed);
}

static Iron_BorrowResult *run_lsp(const char *src) {
    fresh_diags();
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), "src/main.iron",
                                               IRON_ANALYSIS_MODE_LSP, &arena, &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.borrow);
    return r.borrow;
}

void test_language_server_keeps_results_in_memory(void) {
    Iron_BorrowResult *first = run_lsp(SRC);
    TEST_ASSERT_TRUE(first->cached);
    TEST_ASSERT_EQUAL_INT(3, first->analyzed);
    Iron_BorrowResult *second = run_lsp(SRC);
    TEST_ASSERT_EQUAL_INT(0, second->analyzed);
    TEST_ASSERT_EQUAL_INT(3, second->loaded);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(second, "peek")->stamp);
    /* The directory is set, and the server did not touch it. */
    TEST_ASSERT_EQUAL_INT(-1, (int)file_size(table_path));

    /* An edit in one function, as while typing. */
    const char *edited = HEAD PEEK
        "func fine() -> Int {\n"
        "    val buf = heap Buffer(1)\n"
        "    val id = buf.id + 2\n"
        "    free buf\n"
        "    return id\n"
        "}\n" BOTH;
    Iron_BorrowResult *third = run_lsp(edited);
    TEST_ASSERT_EQUAL_INT(1, third->analyzed);
    TEST_ASSERT_EQUAL_INT(2, third->loaded);

    iron_borrow_cache_memory_clear();
    Iron_BorrowResult *cleared = run_lsp(SRC);
    TEST_ASSERT_EQUAL_INT(3, cleared->analyzed);
}

static char *report_json(const Iron_BorrowResult *res) {
    FILE *f = tmpfile();
    TEST_ASSERT_NOT_NULL(f);
    iron_borrow_report(res, f, true);
    long n = ftell(f);
    rewind(f);
    char *buf = malloc((size_t)n + 1);
    TEST_ASSERT_NOT_NULL(buf);
    TEST_ASSERT_EQUAL_size_t((size_t)n, fread(buf, 1, (size_t)n, f));
    buf[n] = '\0';
    fclose(f);
    return buf;
}

/* A table on disk costs a fixed read and write and a key per function:
 * a small program keeps none, and its results are the same. */
void test_small_program_keeps_no_table_on_disk(void) {
    iron_borrow_cache_config_set_min_funcs(IRON_BORROW_CACHE_MIN_FUNCS);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_CACHE_MIN_FUNCS, iron_borrow_cache_min_funcs());

    static char src[IRON_BORROW_CACHE_MIN_FUNCS * 48 + 64];
    size_t at = 0;
    for (int i = 0; i < IRON_BORROW_CACHE_MIN_FUNCS - 1; i++)
        at += (size_t)snprintf(src + at, sizeof(src) - at, "func f%d() -> Int {\n    return %d\n}\n",
                               i, i);
    Iron_BorrowResult *res = run(src);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_FALSE(res->cached);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_CACHE_MIN_FUNCS - 1, res->analyzed);
    TEST_ASSERT_EQUAL_INT(-1, (int)file_size(table_path));

    /* One more function and the table is used. */
    snprintf(src + at, sizeof(src) - at, "func last() -> Int {\n    return 0\n}\n");
    res = run(src);
    TEST_ASSERT_TRUE(res->cached);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_CACHE_MIN_FUNCS, res->analyzed);
    res = run(src);
    TEST_ASSERT_TRUE(res->cached);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_CACHE_MIN_FUNCS, res->loaded);
    TEST_ASSERT_EQUAL_INT(0, res->analyzed);

    /* The language server's table has no file to read or write. */
    TEST_ASSERT_TRUE(run_lsp("func one() -> Int {\n    return 1\n}\n")->cached);
}

void test_report_shows_the_counts_only_with_a_cache(void) {
    run(SRC);
    char *warm = report_json(run(SRC));
    TEST_ASSERT_NOT_NULL(strstr(warm, "\"cache\": {\"analyzed\": 0, \"loaded\": 3}"));
    free(warm);

    iron_borrow_cache_config_disable();
    char *plain = report_json(run(SRC));
    TEST_ASSERT_NULL(strstr(plain, "\"cache\""));
    free(plain);
}

void test_publication_owns_only_its_temporary_file(void) {
    run("func before() {}\n");
    /* An overlapping writer in this process may already own the old name. */
    char other[700];
    snprintf(other, sizeof(other), "%s.%ld.tmp", table_path, (long)getpid());
    FILE *f = fopen(other, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs("pending", f);
    fclose(f);
    run("func after() {}\n");
    long pending_size = file_size(other);
    remove(other);
    TEST_ASSERT_EQUAL_INT(7, pending_size);

    /* Renaming a regular file over a directory fails. A failed publish
     * must leave the destination alone, even when remove() would succeed. */
    TEST_ASSERT_EQUAL_INT(0, remove(table_path));
    TEST_ASSERT_EQUAL_INT(0, mkdir(table_path, 0700));
    run("func another() {}\n");
    TEST_ASSERT_EQUAL_INT(0, rmdir(table_path));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_publication_owns_only_its_temporary_file);
    RUN_TEST(test_second_run_loads_everything);
    RUN_TEST(test_no_directory_means_no_cache);
    RUN_TEST(test_disabled_reads_and_writes_nothing);
    RUN_TEST(test_body_edit_analyzes_one_function);
    RUN_TEST(test_stamp_change_reaches_the_callers);
    RUN_TEST(test_comments_and_layout_of_a_clean_function_are_not_an_edit);
    RUN_TEST(test_moved_function_replays_at_its_new_lines);
    RUN_TEST(test_relaid_function_with_violations_is_analyzed_again);
    RUN_TEST(test_enforcement_is_applied_on_replay);
    RUN_TEST(test_callee_signature_change_is_a_miss_for_the_caller);
    RUN_TEST(test_type_fact_change_is_a_miss_for_its_users);
    RUN_TEST(test_drop_block_is_a_type_fact);
    RUN_TEST(test_inferred_summary_change_reaches_the_caller);
    RUN_TEST(test_edit_that_keeps_the_summary_stops_at_the_function);
    RUN_TEST(test_global_written_elsewhere_reaches_the_task_that_reads_it);
    RUN_TEST(test_the_function_a_global_holds_is_in_the_callers_key);
    RUN_TEST(test_the_block_of_a_type_is_in_the_key_of_who_runs_it);
    RUN_TEST(test_the_order_the_fields_of_a_value_end_in_is_in_the_key);
    RUN_TEST(test_what_a_lambda_captured_is_in_the_key_of_who_ends_a_function);
    RUN_TEST(test_a_function_used_as_a_value_is_in_the_key_of_who_calls_one);
    RUN_TEST(test_stored_global_field_is_in_the_callers_key);
    RUN_TEST(test_what_a_callee_does_with_a_function_it_is_given_is_in_the_key);
    RUN_TEST(test_mutually_recursive_functions_are_one_group);
    RUN_TEST(test_global_initializers_are_always_analyzed);
    RUN_TEST(test_damaged_table_is_ignored_and_rewritten);
    RUN_TEST(test_another_rules_version_misses);
    RUN_TEST(test_language_server_keeps_results_in_memory);
    RUN_TEST(test_small_program_keeps_no_table_on_disk);
    RUN_TEST(test_report_shows_the_counts_only_with_a_cache);
    return UNITY_END();
}
