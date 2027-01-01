/* test_borrow_reach.c — the fully verified fact and strict mode (#966).
 *
 * The programs are several files in one buffer (`-- @file:` markers), so a
 * path rule can leave one of them unenforced, as `iron` does for a vendored
 * package that does not check itself. */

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
#include "support/posix_test.h"

static Iron_Arena    arena;
static Iron_DiagList diags;

void setUp(void) {
    arena = iron_arena_create(131072);
    diags = iron_diaglist_create();
    iron_borrow_config_reset();
    iron_borrow_config_set_default(IRON_BORROW_OFF);   /* a test turns the checker on itself */
    iron_stdlib_origin_reset();
    iron_file_markers_set_test_mode(true);
}

void tearDown(void) {
    iron_file_markers_set_test_mode(false);
    iron_borrow_config_reset();
    iron_stdlib_origin_reset();
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

/* A dependency that does not check itself: `bad_read` uses a value after
 * freeing it, `good` does nothing wrong, `via_bad` calls `bad_read`. */
#define DEP                                                                  \
    "-- @file: dep/lib.iron\n"                                               \
    "pub object Buffer {\n"                                                  \
    "    pub val id: Int\n"                                                  \
    "}\n"                                                                    \
    "pub func bad_read() -> Int {\n"                                         \
    "    val buf = heap Buffer(99)\n"                                        \
    "    free buf\n"                                                         \
    "    return buf.id\n"                                                    \
    "}\n"                                                                    \
    "pub func bad_step(n: Int) -> Int {\n"                                   \
    "    val buf = heap Buffer(n)\n"                                         \
    "    free buf\n"                                                         \
    "    return buf.id\n"                                                    \
    "}\n"                                                                    \
    "pub func good() -> Int {\n"                                             \
    "    return 1\n"                                                         \
    "}\n"                                                                    \
    "pub func via_bad() -> Int {\n"                                          \
    "    return bad_read() + 1\n"                                            \
    "}\n"                                                                    \
    "pub func deep() -> Int {\n"                                             \
    "    return via_bad() + 1\n"                                             \
    "}\n"                                                                    \
    "//iron:noborrow\n"                                                      \
    "pub func reviewed() -> Int {\n"                                         \
    "    val buf = heap Buffer(99)\n"                                        \
    "    free buf\n"                                                         \
    "    return buf.id\n"                                                    \
    "}\n"                                                                    \
    "-- @file: src/main.iron\n"

static Iron_BorrowResult *analyze_mode(const char *main_src, Iron_BorrowMode mode) {
    char src[8192];
    snprintf(src, sizeof(src), "%s%s", DEP, main_src);
    iron_borrow_config_set_default(mode);
    TEST_ASSERT_TRUE(iron_borrow_config_add_path("dep/", IRON_BORROW_OFF));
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

static int count_code(int code) {
    int n = 0;
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == code) n++;
    return n;
}

static const Iron_Diagnostic *first_code(int code) {
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == code) return &diags.items[i];
    TEST_FAIL_MESSAGE("no such diagnostic");
    return NULL;
}

static char *render(const Iron_BorrowResult *res, bool json) {
    char *buf = NULL;
    size_t len = 0;
    FILE *out = open_memstream(&buf, &len);
    TEST_ASSERT_NOT_NULL(out);
    iron_borrow_report(res, out, json);
    fclose(out);
    return buf;
}

/* ── Fully verified ──────────────────────────────────────────────────────── */

void test_direct_chain(void) {
    Iron_BorrowResult *res = analyze_mode(
        "func a() -> Int {\n    return good()\n}\n"
        "func b() -> Int {\n    return deep()\n}\n"
        "func c() -> Int {\n    return reviewed()\n}\n",
        IRON_BORROW_OFF);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(res, "bad_read")->stamp);
    TEST_ASSERT_FALSE(find(res, "bad_read")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "good")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "a")->fully_verified);
    TEST_ASSERT_NULL(find(res, "a")->unverified_path);
    /* Verified itself, but not what it reaches. */
    Iron_BorrowFunc *b = find(res, "b");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, b->stamp);
    TEST_ASSERT_FALSE(b->fully_verified);
    TEST_ASSERT_EQUAL_STRING("deep -> via_bad -> bad_read (E0375 at dep/lib.iron:8)",
                             b->unverified_path);
    TEST_ASSERT_FALSE(find(res, "via_bad")->fully_verified);
    /* Vouched code does not block the caller and is not itself "verified". */
    TEST_ASSERT_TRUE(find(res, "c")->fully_verified);
    TEST_ASSERT_FALSE(find(res, "reviewed")->fully_verified);
}

void test_interface_counts_every_implementor(void) {
    Iron_BorrowResult *res = analyze_mode(
        "interface Source {\n    readonly func read() -> Int\n}\n"
        "object Fine impl Source {\n    val n: Int\n"
        "    readonly func read() -> Int {\n        return self.n\n    }\n}\n"
        "object Risky impl Source {\n    val n: Int\n"
        "    readonly func read() -> Int {\n        return bad_read()\n    }\n}\n"
        "func through(s: Source) -> Int {\n    return s.read()\n}\n"
        "func only_fine(f: Fine) -> Int {\n    return f.read()\n}\n",
        IRON_BORROW_OFF);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_FALSE(find(res, "through")->fully_verified);
    TEST_ASSERT_EQUAL_STRING("Risky.read -> bad_read (E0375 at dep/lib.iron:8)",
                             find(res, "through")->unverified_path);
    TEST_ASSERT_TRUE(find(res, "only_fine")->fully_verified);
}

void test_function_value_is_pessimistic(void) {
    Iron_BorrowResult *res = analyze_mode(
        "func apply(g: func() -> Int) -> Int {\n    return g()\n}\n"
        "func apply1(g: func(Int) -> Int) -> Int {\n    return g(1)\n}\n"
        "func user() -> Int {\n    return apply(bad_read)\n}\n"
        "func plain() -> Int {\n    return good()\n}\n",
        IRON_BORROW_OFF);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    /* `bad_read` is taken as a value somewhere, so a call through a value
     * of no parameters may be to it. */
    TEST_ASSERT_FALSE(find(res, "apply")->fully_verified);
    TEST_ASSERT_FALSE(find(res, "user")->fully_verified);
    /* Another number of parameters: not that function. */
    TEST_ASSERT_TRUE(find(res, "apply1")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "plain")->fully_verified);
}

/* A function of the runtime (a list method, say) has no body to follow: it
 * calls what it is given (#3355). The list methods are declared in the
 * prelude, which these tests do not load. */
#define RUNTIME                                                              \
    "-- @file: stdlib/run.iron\n"                                            \
    "func run1(f: func(Int) -> Int) -> Int {}\n"                             \
    "func run2(f: func(Int, Int) -> Int) -> Int {}\n"                        \
    "-- @file: src/main.iron\n"

void test_function_given_to_code_without_a_body(void) {
    iron_stdlib_origin_add("stdlib/run.iron");
    Iron_BorrowResult *res = analyze_mode(
        RUNTIME
        "func risky(n: Int) -> Int { return bad_read() + n }\n"
        "func fine(n: Int) -> Int { return n }\n"
        "func by_name() -> Int { return run1(risky) }\n"
        "func by_val() -> Int {\n    val f = risky\n    return run1(f)\n}\n"
        "func by_param(f: func(Int) -> Int) -> Int { return run1(f) }\n"
        "func other(f: func(Int, Int) -> Int) -> Int { return run2(f) }\n"
        "func plain() -> Int {\n    val f = fine\n    return run1(fine) + run1(f)\n}\n"
        "func keeps() -> Int {\n    var fs: [func(Int) -> Int] = []\n    fs.push(fine)\n"
        "    return fs.len()\n}\n"
        "func hands_out() -> func(Int) -> Int { return risky }\n"
        "func main() {}\n",
        IRON_BORROW_ON);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_STRING("risky -> bad_read (E0375 at dep/lib.iron:8)",
                             find(res, "by_name")->unverified_path);
    TEST_ASSERT_FALSE(find(res, "by_val")->fully_verified);
    TEST_ASSERT_FALSE(find(res, "by_param")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "other")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "plain")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "keeps")->fully_verified);
    /* It calls nothing; whoever it gives the value to may. */
    TEST_ASSERT_FALSE(find(res, "hands_out")->fully_verified);
}

void test_function_value_without_unverified_candidates(void) {
    Iron_BorrowResult *res = analyze_mode(
        "func apply(g: func() -> Int) -> Int {\n    return g()\n}\n"
        "func user() -> Int {\n    val k = 2\n"
        "    return apply(good) + apply(func() -> Int {\n        return k\n    })\n}\n",
        IRON_BORROW_STRICT);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_TRUE(find(res, "apply")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "user")->fully_verified);
}

void test_recursion(void) {
    Iron_BorrowResult *res = analyze_mode(
        "func even(n: Int) -> Bool {\n    if n == 0 {\n        return true\n    }\n"
        "    return odd(n - 1)\n}\n"
        "func odd(n: Int) -> Bool {\n    if n == 0 {\n        return false\n    }\n"
        "    return even(n - 1)\n}\n"
        "func loop_bad(n: Int) -> Int {\n    if n == 0 {\n        return bad_read()\n    }\n"
        "    return loop_bad(n - 1)\n}\n",
        IRON_BORROW_OFF);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_TRUE(find(res, "even")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "odd")->fully_verified);
    TEST_ASSERT_FALSE(find(res, "loop_bad")->fully_verified);
}

/* ── Strict ──────────────────────────────────────────────────────────────── */

void test_strict_rejects_a_call_that_reaches_unverified_code(void) {
    Iron_BorrowResult *res = analyze_mode(
        "func b() -> Int {\n    return deep()\n}\n", IRON_BORROW_STRICT);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_STRICT_CALL));
    const Iron_Diagnostic *d = first_code(IRON_ERR_BORROW_STRICT_CALL);
    TEST_ASSERT_EQUAL_STRING("`deep` can reach `bad_read`, which is not verified", d->message);
    TEST_ASSERT_EQUAL_STRING("src/main.iron", d->span.filename);
    /* The caller's own body breaks no rule. */
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "b")->stamp);
    TEST_ASSERT_EQUAL_INT(0, find(res, "b")->violations);
    TEST_ASSERT_FALSE(find(res, "b")->fully_verified);
}

void test_strict_direct_call(void) {
    analyze_mode("func b() -> Int {\n    return bad_read()\n}\n", IRON_BORROW_STRICT);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_STRICT_CALL));
    TEST_ASSERT_EQUAL_STRING("`bad_read` is not verified, and this function is checked as strict",
                             first_code(IRON_ERR_BORROW_STRICT_CALL)->message);
}

void test_strict_once_per_call(void) {
    analyze_mode(
        "func b() -> Int {\n    val x = deep()\n    val y = via_bad()\n    return x + y + good()\n}\n",
        IRON_BORROW_STRICT);
    TEST_ASSERT_EQUAL_INT(2, count_code(IRON_ERR_BORROW_STRICT_CALL));
    TEST_ASSERT_EQUAL_INT(2, diags.error_count);
}

void test_on_accepts_the_same_program(void) {
    analyze_mode("func b() -> Int {\n    return deep()\n}\n", IRON_BORROW_ON);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
}

/* One error for each call that gives the function away, and none where its
 * value is only kept (#3355). */
void test_strict_function_given_to_code_without_a_body(void) {
    iron_stdlib_origin_add("stdlib/run.iron");
    analyze_mode(RUNTIME
                 "func main() {\n"
                 "    println(\"{run1(bad_step)} {run1(func(n: Int) -> Int { return n })}\")\n"
                 "}\n",
                 IRON_BORROW_STRICT);
    /* The lambda calls nothing: one error, for the function by name. */
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_STRING("`run1` may call `bad_step`, which is given to it here and is not verified",
                             first_code(IRON_ERR_BORROW_STRICT_CALL)->message);
}

void test_strict_accepts_verified_vouched_and_foreign(void) {
    analyze_mode(
        "extern func getpid() -> Int32\n"
        "//iron:noborrow\n"
        "func pid() -> Int32 {\n    return getpid()\n}\n"
        "func b() -> Int {\n    val p = pid()\n    return good() + reviewed()\n}\n",
        IRON_BORROW_STRICT);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
}

void test_strict_does_not_repeat_an_enforced_failure(void) {
    /* `own_bad` is in the strict package: it has its own error, and its
     * caller gets no second one. */
    analyze_mode(
        "func own_bad() -> Int {\n    val buf = heap Buffer(1)\n    free buf\n    return buf.id\n}\n"
        "func b() -> Int {\n    return own_bad()\n}\n",
        IRON_BORROW_STRICT);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_CONSUMED));
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_ERR_BORROW_STRICT_CALL));
}

void test_strict_through_an_interface_and_a_value(void) {
    analyze_mode(
        "interface Source {\n    readonly func read() -> Int\n}\n"
        "object Risky impl Source {\n    val n: Int\n"
        "    readonly func read() -> Int {\n        return bad_read()\n    }\n}\n"
        "func through(s: Source) -> Int {\n    return s.read()\n}\n"
        "func apply(g: func() -> Int) -> Int {\n    return g()\n}\n"
        "func user() -> Int {\n    return apply(via_bad)\n}\n",
        IRON_BORROW_STRICT);
    /* Where strict code is left: Risky.read -> bad_read and the value call
     * in apply. Their callers, `through` and `user`, are not told again. */
    TEST_ASSERT_EQUAL_INT(2, count_code(IRON_ERR_BORROW_STRICT_CALL));
    bool value = false;
    for (int i = 0; i < diags.count; i++)
        if (strstr(diags.items[i].message, "the function value called here may be `via_bad`"))
            value = true;
    TEST_ASSERT_TRUE(value);
}

/* ── Calls the compiler inserts ──────────────────────────────────────────── */

/* A second file of the dependency: types whose blocks reach `bad_read`.
 * (`hash` and `equals` of a Map key need the standard library: they are in
 * tests/integration/borrow_strict.) */
#define BLOCKS                                                               \
    "-- @file: dep/blocks.iron\n"                                            \
    "pub object Res {\n    pub val id: Int\n"                                \
    "    drop {\n        println(\"{bad_read()}\")\n    }\n}\n"               \
    "pub object Tag {\n    pub val id: Int\n"                                \
    "    copy {\n        println(\"{bad_read()}\")\n    }\n}\n"               \
    "pub object Holder {\n    pub val res: Res\n    pub val n: Int\n}\n"      \
    "pub object Label {\n    pub val id: Int\n"                              \
    "    pub readonly func to_string() -> String {\n        return \"{bad_read()}\"\n    }\n}\n" \
    "pub object Calm {\n    pub val id: Int\n"                               \
    "    drop {\n        println(\"calm\")\n    }\n}\n"                        \
    "-- @file: src/main.iron\n"

void test_inserted_calls_count_for_fully_verified(void) {
    Iron_BorrowResult *res = analyze_mode(
        BLOCKS
        "func dropped() -> Int {\n    val r = Res(1)\n    return r.id\n}\n"
        "func copied() -> Int {\n    val a = Tag(1)\n    val b = a\n    return b.id\n}\n"
        "func in_field(h: Holder) -> Int {\n    return h.n\n}\n"
        "func in_list(hs: [Holder?]) -> Int {\n    return hs.len()\n}\n"
        "func shown(l: Label) -> String {\n    return \"{l}\"\n}\n"
        "func deferred() {\n    defer bad_read()\n}\n"
        "func calm() -> Int {\n    val c = Calm(1)\n    return c.id\n}\n",
        IRON_BORROW_OFF);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_STRING("Res.drop -> bad_read (E0375 at dep/lib.iron:8)",
                             find(res, "dropped")->unverified_path);
    TEST_ASSERT_EQUAL_STRING("Tag.copy -> bad_read (E0375 at dep/lib.iron:8)",
                             find(res, "copied")->unverified_path);
    TEST_ASSERT_EQUAL_STRING("Res.drop -> bad_read (E0375 at dep/lib.iron:8)",
                             find(res, "in_field")->unverified_path);
    TEST_ASSERT_FALSE(find(res, "in_list")->fully_verified);
    TEST_ASSERT_EQUAL_STRING("Label.to_string -> bad_read (E0375 at dep/lib.iron:8)",
                             find(res, "shown")->unverified_path);
    TEST_ASSERT_FALSE(find(res, "deferred")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "calm")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "Calm.drop")->fully_verified);
}

/* A pointer runs no block of what it points to (#1445): holding, passing
 * and storing one, and reading a plain field through it, reach nothing.
 * A field read out through it is a value of the field's type. */
void test_a_pointer_runs_no_block_of_its_pointee(void) {
    Iron_BorrowResult *res = analyze_mode(
        BLOCKS
        "object Keep {\n    val link: ?*Res\n    val tag: ?*Tag\n    val n: Int\n}\n"
        "func through(p: *Res) -> Int {\n    return p.id\n}\n"
        "func plain_field(p: *Holder) -> Int {\n    return p.n\n}\n"
        "func kept() -> Int {\n    val k = Keep(null, null, 1)\n    return k.n\n}\n"
        "func stored(p: *Res) -> Int {\n    var xs: [*Res] = []\n    xs.push(p)\n"
        "    return xs.len()\n}\n"
        "func handle(k: shared Keep) -> Int {\n    return k.n\n}\n"
        "func read_out(p: *Holder) -> Int {\n    val r = p.res\n    return r.id\n}\n"
        "func by_value(h: Holder) -> Int {\n    return h.n\n}\n",
        IRON_BORROW_OFF);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_TRUE(find(res, "through")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "plain_field")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "kept")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "stored")->fully_verified);
    TEST_ASSERT_TRUE(find(res, "handle")->fully_verified);
    TEST_ASSERT_EQUAL_STRING("Res.drop -> bad_read (E0375 at dep/lib.iron:8)",
                             find(res, "read_out")->unverified_path);
    TEST_ASSERT_EQUAL_STRING("Res.drop -> bad_read (E0375 at dep/lib.iron:8)",
                             find(res, "by_value")->unverified_path);
}

void test_strict_reports_an_inserted_call_once(void) {
    analyze_mode(
        BLOCKS
        "func dropped() -> Int {\n    val r = Res(1)\n    val s = Res(2)\n"
        "    return r.id + s.id\n}\n",
        IRON_BORROW_STRICT);
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    const Iron_Diagnostic *d = first_code(IRON_ERR_BORROW_STRICT_CALL);
    TEST_ASSERT_EQUAL_STRING("the compiler runs `Res.drop` for a value used here, and it can reach "
                             "`bad_read`, which is not verified", d->message);
    TEST_ASSERT_EQUAL_STRING("src/main.iron", d->span.filename);
}

void test_vouched_caller_is_not_checked(void) {
    analyze_mode("//iron:noborrow\nfunc b() -> Int {\n    return deep()\n}\n", IRON_BORROW_STRICT);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
}

/* ── Report ──────────────────────────────────────────────────────────────── */

void test_report(void) {
    Iron_BorrowResult *res = analyze_mode(
        "extern func getpid() -> Int32\n"
        "//iron:noborrow\n"
        "func pid() -> Int32 {\n    return getpid()\n}\n"
        "func a() -> Int {\n    val p = pid()\n    return good()\n}\n"
        "func b() -> Int {\n    return deep()\n}\n",
        IRON_BORROW_OFF);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    char *text = render(res, false);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text,
        "            not fully verified: reaches deep -> via_bad -> bad_read "
        "(E0375 at dep/lib.iron:8)\n"), text);
    /* Buffer.id, a, b, good, via_bad and deep are verified; Buffer.id, a and
     * good fully. */
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text,
        "package: 3 of 6 verified functions are fully verified\n"), text);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text,
        "foreign boundary: the package reaches 0 runtime functions and 1 extern functions\n"), text);
    free(text);
    char *json = render(res, true);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json,
        "\"name\": \"a\", \"stamp\": \"verified\", \"enforcement\": \"off\", \"summary\": \"none\", "
        "\"violations\": 0, \"reason\": null, \"fully_verified\": true, "
        "\"origin\": \"inferred\"}"), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json,
        "\"fully_verified\": false, \"unverified_path\": "
        "\"deep -> via_bad -> bad_read (E0375 at dep/lib.iron:8)\", "
        "\"origin\": \"inferred\"}"), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json,
        "\"fully_verified\": {\"package\": 3, \"vendor\": 0, \"stdlib\": 0}"), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json,
        "\"foreign_boundary\": {\"runtime\": 0, \"extern\": 1, \"assumed\": 0, "
        "\"functions\": [{\"name\": \"getpid\", \"kind\": \"extern\"}]}"), json);
    /* What a function calls there itself. */
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "\"foreign\": [\"getpid\"]"), json);
    TEST_ASSERT_EQUAL_INT(1, find(res, "pid")->foreign_call_count);
    TEST_ASSERT_EQUAL_INT(0, find(res, "a")->foreign_call_count);
    TEST_ASSERT_EQUAL_INT(1, res->foreign_count);
    TEST_ASSERT_TRUE(res->foreign[0].is_extern);
    free(json);
}

void test_report_marks_the_bodiless_functions_taken_on_trust(void) {
    /* Only the standard library declares a summary (#1132). */
    iron_stdlib_origin_add("stdlib/peek.iron");
    Iron_BorrowResult *res = analyze_mode(
        "-- @file: stdlib/peek.iron\n"
        "//iron:summary none\n"
        "pub extern func c_peek(p: *Int) -> Int\n"
        "-- @file: src/main.iron\n"
        "extern func getpid() -> Int32\n"
        "extern func c_fill(p: *Int)\n"
        "//iron:noborrow\n"
        "func a() -> Int {\n"
        "    val x = 1\n"
        "    c_fill(x)\n"
        "    val p = getpid()\n"
        "    return c_peek(x)\n"
        "}\n",
        IRON_BORROW_OFF);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(1, res->foreign_assumed);
    char *text = render(res, false);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(text,
        "foreign boundary: 1 of them take or return a pointer, a view or a function and "
        "declare no summary: the checker assumes they keep nothing\n"), text);
    free(text);
    char *json = render(res, true);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json,
        "{\"name\": \"c_fill\", \"kind\": \"extern\", \"summary\": \"assumed\"}"), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json,
        "{\"name\": \"c_peek\", \"kind\": \"extern\"}"), json);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(json, "\"extern\": 3, \"assumed\": 1, "), json);
    free(json);
}

void test_strict_follows_a_primitive_instance_method(void) {
    Iron_BorrowResult *res = analyze_mode(
        "-- @file: dep/patch.iron\n"
        "patch object Int {\n"
        "    pub readonly func read_buffer() -> Int { return bad_read() + self }\n"
        "}\n"
        "-- @file: src/main.iron\n"
        "func main() { val n = 1\n println(\"{n.read_buffer()}\") }\n",
        IRON_BORROW_STRICT);
    TEST_ASSERT_FALSE(find(res, "main")->fully_verified);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_STRICT_CALL));
}

static const Iron_BorrowHeld *held(const Iron_BorrowResult *res, const char *name) {
    for (int i = 0; i < res->held_count; i++) {
        const Iron_Node *d = res->held[i].decl;
        const char *own = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->name
                                                        : ((const Iron_VarDecl *)d)->name;
        if (own && strcmp(own, name) == 0) return &res->held[i];
    }
    return NULL;
}

/* What the stub of a library states of its globals (#3420). */
void test_what_a_global_holds(void) {
    Iron_BorrowResult *res = analyze_mode(
        "func fine(n: Int) -> Int { return n }\n"
        "func pair(a: Int, b: Int) -> Int { return a + b }\n"
        "val bad: func(Int) -> Int = bad_step\n"
        "val ok: func(Int) -> Int = fine\n"
        "val list: [func(Int) -> Int] = [fine, bad_step]\n"
        "var changed: func(Int) -> Int = fine\n"
        "var kept: func(Int, Int) -> Int = pair\n"
        "val number: Int = 1\n"
        "func turn() { changed = bad_step }\n"
        "func gives() -> func(Int) -> Int { return bad }\n"
        "func gives_ok() -> func(Int) -> Int { return ok }\n",
        IRON_BORROW_OFF);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_FALSE(held(res, "bad")->full);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, held(res, "bad")->stamp);
    TEST_ASSERT_TRUE(held(res, "ok")->full);
    TEST_ASSERT_FALSE(held(res, "list")->full);
    TEST_ASSERT_FALSE(held(res, "changed")->full);
    TEST_ASSERT_TRUE(held(res, "kept")->full);
    TEST_ASSERT_NULL(held(res, "number"));
    TEST_ASSERT_FALSE(find(res, "gives")->full);
    TEST_ASSERT_TRUE(find(res, "gives_ok")->full);
}

static void library_global(const char *version, const char *stamp, bool strict_error,
                           const char *message) {
    char src[1024];
    snprintf(src, sizeof(src),
             "-- @file: lib/held.iron-stub\n"
             "-- iron-stub: auto-generated from src/lib.iron of held v0.1.0. Do not edit.\n"
             "-- iron-stub-abi: 1\n"
             "%s%spub val g: func(Int) -> Int\n"
             "-- @file: src/main.iron\n"
             "func main() { println(\"{g(1)}\") }\n", version, stamp);
    Iron_BorrowResult *res = analyze_mode(src, IRON_BORROW_STRICT);
    TEST_ASSERT_EQUAL_INT(strict_error ? 1 : 0, count_code(IRON_ERR_BORROW_STRICT_CALL));
    TEST_ASSERT_EQUAL_INT(strict_error ? 1 : 0, diags.error_count);
    TEST_ASSERT_EQUAL(!strict_error, find(res, "main")->fully_verified);
    if (message) TEST_ASSERT_EQUAL_STRING(message, first_code(IRON_ERR_BORROW_STRICT_CALL)->message);
}

void test_a_global_of_a_stub_that_holds_verified_functions(void) {
    library_global("-- iron-stub-borrow: 15\n", "//iron:stamp verified full\n", false, NULL);
}

void test_a_global_of_a_stub_that_may_hold_another(void) {
    library_global("-- iron-stub-borrow: 15\n", "//iron:stamp verified\n", true,
                   "the function value called here may be one the library's global `g` holds, which "
                   "can reach code that is not verified");
}

void test_a_global_of_a_stub_that_does_not_say(void) {
    library_global("-- iron-stub-borrow: 14\n", "", true,
                   "the function value called here may be one the library's global `g` holds, whose "
                   "stub does not say whether it is verified");
}

void test_a_global_of_a_stub_without_stamps(void) {
    library_global("", "", false, NULL);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_what_a_global_holds);
    RUN_TEST(test_a_global_of_a_stub_that_holds_verified_functions);
    RUN_TEST(test_a_global_of_a_stub_that_may_hold_another);
    RUN_TEST(test_a_global_of_a_stub_that_does_not_say);
    RUN_TEST(test_a_global_of_a_stub_without_stamps);
    RUN_TEST(test_strict_follows_a_primitive_instance_method);
    RUN_TEST(test_direct_chain);
    RUN_TEST(test_interface_counts_every_implementor);
    RUN_TEST(test_function_value_is_pessimistic);
    RUN_TEST(test_function_given_to_code_without_a_body);
    RUN_TEST(test_function_value_without_unverified_candidates);
    RUN_TEST(test_recursion);
    RUN_TEST(test_strict_rejects_a_call_that_reaches_unverified_code);
    RUN_TEST(test_strict_direct_call);
    RUN_TEST(test_strict_once_per_call);
    RUN_TEST(test_on_accepts_the_same_program);
    RUN_TEST(test_strict_function_given_to_code_without_a_body);
    RUN_TEST(test_strict_accepts_verified_vouched_and_foreign);
    RUN_TEST(test_strict_does_not_repeat_an_enforced_failure);
    RUN_TEST(test_strict_through_an_interface_and_a_value);
    RUN_TEST(test_inserted_calls_count_for_fully_verified);
    RUN_TEST(test_a_pointer_runs_no_block_of_its_pointee);
    RUN_TEST(test_strict_reports_an_inserted_call_once);
    RUN_TEST(test_vouched_caller_is_not_checked);
    RUN_TEST(test_report);
    RUN_TEST(test_report_marks_the_bodiless_functions_taken_on_trust);
    return UNITY_END();
}
