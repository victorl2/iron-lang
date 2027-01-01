/* test_borrow_stub.c — stamps and summaries in library stubs: reading
 * `//iron:stamp`, its validation (E0382), the format version and what the
 * stub printer writes (#965). */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_stub.h"
#include "hir/stdlib_origin.h"
#include "parser/printer.h"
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
}

void tearDown(void) {
    iron_borrow_config_reset();
    iron_stdlib_origin_reset();
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

static Iron_AnalyzeResult analyze_all(const char *src, const char *filename) {
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), filename,
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.borrow);
    return r;
}

static Iron_BorrowResult *analyze(const char *src, const char *filename) {
    return analyze_all(src, filename).borrow;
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

static bool has_message(int code, const char *part) {
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == code && diags.items[i].message &&
            strstr(diags.items[i].message, part))
            return true;
    return false;
}

static char *report(const Iron_BorrowResult *res, bool json) {
    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    TEST_ASSERT_NOT_NULL(f);
    iron_borrow_report(res, f, json);
    fclose(f);
    return buf;
}

/* ── Reading ─────────────────────────────────────────────────────────────── */

static const char *STUB =
    "-- iron-stub: auto-generated from src/lib.iron of shapes v0.1.0. Do not edit.\n"
    "-- iron-stub-borrow: 1\n"
    "-- iron-stub-abi: 1\n"
    "pub object Slot {\n"
    "    val n: Int\n"
    "    //iron:stamp verified\n"
    "    //iron:summary value>self\n"
    "    pub func set(value: Int) {\n"
    "    }\n"
    "    //iron:stamp unverified\n"
    "    pub func risky() {\n"
    "    }\n"
    "}\n"
    "\n"
    "//iron:noborrow\n"
    "//iron:stamp vouched full\n"
    "pub func trusted(n: Int) -> Int {\n"
    "}\n"
    "\n"
    "//iron:stamp verified full\n"
    "pub func whole(n: Int) -> Int {\n"
    "}\n"
    "\n"
    "pub func bare(n: Int) -> Int {\n"
    "}\n";

void test_a_stub_function_takes_the_recorded_stamp(void) {
    Iron_BorrowResult *res = analyze(STUB, "lib/shapes.iron-stub");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(1, iron_stub_borrow_version("lib/shapes.iron-stub"));

    Iron_BorrowFunc *set = find(res, "Slot.set");
    TEST_ASSERT_TRUE(set->library);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, set->stamp);
    TEST_ASSERT_FALSE(set->full);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_GROUP_LIBRARY, set->group);
    TEST_ASSERT_EQUAL_STRING("value>self", set->summary);
    TEST_ASSERT_EQUAL_INT(0, set->violations);

    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(res, "Slot.risky")->stamp);
    Iron_BorrowFunc *trusted = find(res, "trusted");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VOUCHED, trusted->stamp);
    TEST_ASSERT_TRUE(trusted->full);
    TEST_ASSERT_TRUE(find(res, "whole")->full);
}

void test_a_stub_function_without_a_stamp_stays_foreign(void) {
    Iron_BorrowResult *res = analyze(STUB, "lib/shapes.iron-stub");
    Iron_BorrowFunc *bare = find(res, "bare");
    TEST_ASSERT_FALSE(bare->library);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_FOREIGN, bare->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_GROUP_LIBRARY, bare->group);
}

void test_a_stub_without_a_version_line_is_read_as_written(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:stamp verified\n"
        "//iron:summary a>result\n"
        "pub func pick(a: *Int) -> *Int {\n"
        "}\n",
        "lib/old.iron-stub");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(0, iron_stub_borrow_version("lib/old.iron-stub"));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "pick")->stamp);
    TEST_ASSERT_EQUAL_STRING("a>result", find(res, "pick")->summary);
}

void test_a_newer_format_is_not_read(void) {
    Iron_BorrowResult *res = analyze(
        "-- iron-stub: auto-generated from src/lib.iron of later v2.0.0. Do not edit.\n"
        "-- iron-stub-borrow: 18\n"
        "-- iron-stub-abi: 1\n"
        "//iron:stamp verified deeply\n"
        "//iron:summary a=>result\n"
        "pub func pick(a: *Int) -> *Int {\n"
        "}\n"
        "//iron:stamp verified\n"
        "pub func other() {\n"
        "}\n",
        "lib/later.iron-stub");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_TRUE(iron_borrow_stub_unreadable("lib/later.iron-stub"));
    /* One warning for the stub, whatever the number of declarations. */
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_WARN_UNKNOWN_IRON_HINT));
    TEST_ASSERT_TRUE(has_message(IRON_WARN_UNKNOWN_IRON_HINT, "lib/later.iron-stub"));
    TEST_ASSERT_TRUE(has_message(IRON_WARN_UNKNOWN_IRON_HINT, "borrow format 18"));
    Iron_BorrowFunc *pick = find(res, "pick");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_FOREIGN, pick->stamp);
    TEST_ASSERT_FALSE(pick->library);
    TEST_ASSERT_EQUAL_STRING("none", pick->summary);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_FOREIGN, find(res, "other")->stamp);
}

void test_the_version_line_counts_only_in_a_stub(void) {
    analyze("-- iron-stub-borrow: 17\nfunc main() {}\n", "app.iron");
    TEST_ASSERT_EQUAL_INT(0, iron_stub_borrow_version("app.iron"));
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_WARN_UNKNOWN_IRON_HINT));
}

/* ── E0382 ───────────────────────────────────────────────────────────────── */

void test_a_stamp_outside_a_stub_is_an_error(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:stamp verified\n"
        "func f() {}\n"
        "object T {\n"
        "    val n: Int\n"
        "    //iron:stamp vouched\n"
        "    func m() {}\n"
        "}\n",
        "app.iron");
    TEST_ASSERT_EQUAL_INT(2, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message(IRON_ERR_BORROW_SUMMARY, "outside a library stub"));
    /* The stamp is the one the body earns. */
    TEST_ASSERT_FALSE(find(res, "f")->library);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(res, "f")->stamp);
}

void test_a_stamp_on_an_extern_is_an_error(void) {
    analyze("//iron:stamp verified\nextern func getpid() -> Int32\n", "app.iron");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
}

void test_a_malformed_stamp_is_an_error(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:stamp checked\n"
        "pub func a() {\n}\n"
        "//iron:stamp\n"
        "pub func b() {\n}\n"
        "//iron:stamp unverified full\n"
        "pub func c() {\n}\n"
        "//iron:stamp verified fully\n"
        "pub func d() {\n}\n"
        "//iron:stamp verified full extra\n"
        "pub func e() {\n}\n",
        "lib/bad.iron-stub");
    TEST_ASSERT_EQUAL_INT(5, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message(IRON_ERR_BORROW_SUMMARY, "`//iron:stamp checked` is not a stamp"));
    for (const char *n = "abcde"; *n; n++) {
        char name[2] = { *n, 0 };
        TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_FOREIGN, find(res, name)->stamp);
        TEST_ASSERT_FALSE(find(res, name)->library);
    }
}

void test_a_stamp_stated_twice_is_an_error(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:stamp verified\n"
        "//iron:stamp unverified\n"
        "pub func a() {\n}\n",
        "lib/twice.iron-stub");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message(IRON_ERR_BORROW_SUMMARY, "stated twice"));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_FOREIGN, find(res, "a")->stamp);
}

void test_a_stamp_that_is_not_above_a_function_is_an_error(void) {
    analyze("//iron:stamp verified\nenum E {\n    A,\n}\n", "lib/enum.iron-stub");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message(IRON_ERR_BORROW_SUMMARY, "applies to a function, a method or an object"));
}

/* ── Blocks of a type (format 2) ─────────────────────────────────────────── */

void test_an_object_states_the_stamps_of_its_blocks(void) {
    Iron_AnalyzeResult r = analyze_all(
        "-- iron-stub: auto-generated from src/lib.iron of shapes v0.1.0. Do not edit.\n"
        "-- iron-stub-borrow: 2\n"
        "-- iron-stub-abi: 1\n"
        "//iron:stamp drop verified full\n"
        "//iron:stamp hash unverified\n"
        "pub object T {\n    val n: Int\n}\n"
        "pub object Plain {\n    val n: Int\n}\n",
        "lib/shapes.iron-stub");
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_ERR_BORROW_SUMMARY));
    Iron_BorrowStubBlock blocks[IRON_BORROW_STUB_BLOCKS];
    int seen = 0;
    for (int i = 0; i < r.program->decl_count; i++) {
        const Iron_Node *d = r.program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const char *name = ((const Iron_ObjectDecl *)d)->name;
        int n = iron_borrow_stub_blocks(d, blocks);
        if (strcmp(name, "T") == 0) {
            TEST_ASSERT_EQUAL_INT(2, n);
            TEST_ASSERT_EQUAL_STRING("drop", blocks[0].block);
            TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, blocks[0].stamp);
            TEST_ASSERT_TRUE(blocks[0].full);
            TEST_ASSERT_EQUAL_STRING("hash", blocks[1].block);
            TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, blocks[1].stamp);
            TEST_ASSERT_FALSE(blocks[1].full);
            seen++;
        } else if (strcmp(name, "Plain") == 0) {
            TEST_ASSERT_EQUAL_INT(0, n);
            seen++;
        }
    }
    TEST_ASSERT_EQUAL_INT(2, seen);
}

void test_a_stub_of_format_one_does_not_state_the_blocks(void) {
    Iron_AnalyzeResult r = analyze_all(
        "-- iron-stub: auto-generated from src/lib.iron of shapes v0.1.0. Do not edit.\n"
        "-- iron-stub-borrow: 1\n"
        "-- iron-stub-abi: 1\n"
        "pub object T {\n    val n: Int\n}\n",
        "lib/shapes.iron-stub");
    Iron_BorrowStubBlock blocks[IRON_BORROW_STUB_BLOCKS];
    for (int i = 0; i < r.program->decl_count; i++) {
        const Iron_Node *d = r.program->decls[i];
        if (d && d->kind == IRON_NODE_OBJECT_DECL)
            TEST_ASSERT_EQUAL_INT(-1, iron_borrow_stub_blocks(d, blocks));
    }
}

void test_a_block_stamp_is_checked(void) {
    analyze("-- iron-stub: auto-generated from src/lib.iron of shapes v0.1.0. Do not edit.\n"
            "-- iron-stub-borrow: 2\n"
            "-- iron-stub-abi: 1\n"
            "//iron:stamp verified\n"
            "pub object A {\n    val n: Int\n}\n"
            "//iron:stamp drop verified\n"
            "//iron:stamp drop unverified\n"
            "pub object B {\n    val n: Int\n}\n"
            "//iron:stamp close verified\n"
            "pub object C {\n    val n: Int\n}\n",
            "lib/shapes.iron-stub");
    TEST_ASSERT_EQUAL_INT(3, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message(IRON_ERR_BORROW_SUMMARY, "is not the stamp of a block"));
    TEST_ASSERT_TRUE(has_message(IRON_ERR_BORROW_SUMMARY, "stated twice for one block"));
}

/* ── Report ──────────────────────────────────────────────────────────────── */

void test_report_shows_library_functions(void) {
    Iron_BorrowResult *res = analyze(STUB, "lib/shapes.iron-stub");
    char *json = report(res, true);
    TEST_ASSERT_NOT_NULL(strstr(json, "\"group\": \"library\", \"file\": \"lib/shapes.iron-stub\""));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"name\": \"Slot.set\", \"stamp\": \"verified\", "
                                      "\"library\": true, \"full\": false"));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"name\": \"trusted\", \"stamp\": \"vouched\", "
                                      "\"library\": true, \"full\": true"));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"name\": \"bare\", \"stamp\": \"foreign\", \"enforcement\""));
    TEST_ASSERT_NOT_NULL(strstr(json, "\"library\": {\"verified\": 2, \"vouched\": 1, "
                                      "\"unverified\": 1, \"foreign\": 1}"));
    free(json);

    char *text = report(res, false);
    /* Only what the library did not verify is listed; the rest is a total. */
    TEST_ASSERT_NOT_NULL(strstr(text, "Slot.risky"));
    TEST_ASSERT_NOT_NULL(strstr(text, "[library]"));
    TEST_ASSERT_NULL(strstr(text, "Slot.set"));
    TEST_ASSERT_NOT_NULL(strstr(text, "libraries: 2 verified, 1 vouched, 1 unverified, 1 foreign"));
    free(text);
}

void test_report_has_no_library_totals_without_a_library(void) {
    Iron_BorrowResult *res = analyze("func main() {}\n", "app.iron");
    char *json = report(res, true);
    TEST_ASSERT_NULL(strstr(json, "\"library\""));
    free(json);
    char *text = report(res, false);
    TEST_ASSERT_NULL(strstr(text, "libraries:"));
    free(text);
}

/* ── Writing ─────────────────────────────────────────────────────────────── */

static const char *LIB =
    "pub object P {\n"
    "    pub val hp: Int\n"
    "}\n"
    "pub func stronger(a: *P, b: *P) -> *P {\n"
    "    if a.hp > b.hp {\n"
    "        return a\n"
    "    }\n"
    "    return b\n"
    "}\n"
    "pub func total(a: *P, b: *P) -> Int {\n"
    "    return a.hp + b.hp\n"
    "}\n"
    "//iron:noborrow\n"
    "pub func trusted(n: Int) -> Int {\n"
    "    return n + 1\n"
    "}\n"
    "extern func getpid() -> Int32\n"
    "pub func direct() -> Int32 {\n"
    "    return getpid()\n"
    "}\n"
    "func hidden() {}\n";

static char *print_stub(Iron_AnalyzeResult *r, Iron_Program *prog, bool with_borrow) {
    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    TEST_ASSERT_NOT_NULL(f);
    Iron_StubBorrow w = iron_borrow_stub_writer(with_borrow ? r->borrow : NULL, prog);
    iron_print_pub_stubs_borrow(prog, f, "shapes", "0.1.0", with_borrow ? &w : NULL);
    fclose(f);
    return buf;
}

void test_the_stub_carries_stamps_and_summaries(void) {
    Iron_AnalyzeResult r = analyze_all(LIB, "src/lib.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_NOT_NULL(r.program);
    char *stub = print_stub(&r, r.program, true);
    static const char head[] =
        "-- iron-stub: auto-generated from src/lib.iron of shapes v0.1.0. Do not edit.\n"
        "-- iron-stub-borrow: 17\n"
        "-- iron-stub-abi: 1\n\n";
    TEST_ASSERT_EQUAL_INT(0, strncmp(stub, head, sizeof(head) - 1));
    TEST_ASSERT_NOT_NULL(strstr(stub, "//iron:stamp verified full\n"
                                      "//iron:summary a>result, b>result\n"
                                      "//iron:changes none\n"
                                      "pub func stronger(a: *P, b: *P) -> *P {\n"));
    /* The default summary is not written. */
    TEST_ASSERT_NOT_NULL(strstr(stub, "//iron:stamp verified full\n//iron:changes none\npub func total("));
    /* The capabilities come first, then the borrow lines. */
    TEST_ASSERT_NOT_NULL(strstr(stub, "//iron:noborrow\n//iron:caps none\n//iron:stamp vouched full\n//iron:changes none\npub func trusted("));
    /* It breaks B5 and nothing enforces the checker: unverified. */
    TEST_ASSERT_NOT_NULL(strstr(stub, "//iron:stamp unverified\n//iron:changes none\npub func direct("));
    TEST_ASSERT_NULL(strstr(stub, "hidden"));
    /* `full` is never said of a function that is not verified. */
    TEST_ASSERT_NULL(strstr(stub, "unverified full"));

    /* Deterministic: the same program prints the same stub. */
    char *again = print_stub(&r, r.program, true);
    TEST_ASSERT_EQUAL_STRING(stub, again);
    free(again);

    /* Without the result the stub is the one older compilers wrote. */
    char *plain = print_stub(&r, r.program, false);
    TEST_ASSERT_NULL(strstr(plain, "iron-stub-borrow"));
    TEST_ASSERT_NULL(strstr(plain, "//iron:stamp"));
    char *old = NULL;
    size_t old_len = 0;
    FILE *f = open_memstream(&old, &old_len);
    iron_print_pub_stubs(r.program, f, "shapes", "0.1.0");
    fclose(f);
    TEST_ASSERT_EQUAL_STRING(old, plain);
    free(old);
    free(plain);

    /* What was written is read back with the same stamps and summaries. */
    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();
    iron_stdlib_origin_reset();
    Iron_BorrowResult *back = analyze(stub, "lib/shapes.iron-stub");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VERIFIED, find(back, "stronger")->stamp);
    TEST_ASSERT_EQUAL_STRING("a>result, b>result", find(back, "stronger")->summary);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_VOUCHED, find(back, "trusted")->stamp);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_UNVERIFIED, find(back, "direct")->stamp);
    free(stub);
}

void test_the_clashes_line_belongs_to_a_stub(void) {
    analyze("//iron:clashes exact\nfunc main() {}\n", "app.iron");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message(IRON_ERR_BORROW_SUMMARY, "//iron:clashes"));
}

void test_a_clashes_line_that_cannot_be_read_is_an_error(void) {
    static const char *const lines[] = {
        "exact",                                    /* no end */
        "does ;", "does global();", "does param(3);", "does nowhere(xs);",
        "does param(0):q;", "does param(0).;", "does param(0)[;", "does param(0)@;",
        "does shared{[Nothing]};", "does param(99999999999999999999);",
        "for(owns,)param(0);", "for(owns)param(0) while=;", "view(listed)param(0) while=param(0);",
        "view(list)param(0) while=- runs(0) calls[;", "view(list)param(0) while=- calls[at()];",
        "loop(1)param(0", "fresh();", "more;", "",
        "does extern(xs)in();", "does extern(xs)in(bad-name);", "does extern(xs)in(lib;",
        /* Whole items that say something the function cannot have. */
        "fresh(xs); exact;", "does self.a; exact;", "loop(1)param(0); exact;",
        "view(list)param(0) while=- runs(1);", "view(list)param(0) while=- runs(-1);",
        "view(list)param(0) while=- runs(0) given(param:1) from(3);",
        /* Stated twice, and parts that are not all there. */
        "exact;\n//iron:clashes exact;", "1/2 exact;", "1/2 exact;\n//iron:clashes 1/2 exact;",
        "2/2 exact;", "1/3 exact;\n//iron:clashes 2/3 exact;", "exact;\n//iron:clashes 2/2 exact;",
        "1/2 exact;\n//iron:clashes exact;", "1/1 exact;",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        char text[512];
        snprintf(text, sizeof(text),
                 "-- iron-stub-borrow: 17\n\n//iron:clashes %s\n//iron:changes none\n"
                 "pub func grow(var xs: [Int]) {\n}\n",
                 lines[i]);
        diags = iron_diaglist_create();
        analyze(text, "lib/l.iron-stub");
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, count_code(IRON_ERR_BORROW_SUMMARY), lines[i]);
    }
    /* In two parts it is one line. */
    diags = iron_diaglist_create();
    analyze("-- iron-stub-borrow: 17\n\n//iron:clashes 1/2 does param(0);\n"
            "//iron:clashes 2/2 exact;\n//iron:changes param(0){[Int]}\n"
            "pub func grow(var xs: [Int]) {\n}\n", "lib/l.iron-stub");
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_ERR_BORROW_SUMMARY));
    /* A stub of the format before is read without it. */
    diags = iron_diaglist_create();
    analyze("-- iron-stub-borrow: 10\n\n//iron:clashes more;\n//iron:changes none\n"
            "pub func grow(var xs: [Int]) {\n}\n", "lib/l.iron-stub");
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_ERR_BORROW_SUMMARY));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_the_clashes_line_belongs_to_a_stub);
    RUN_TEST(test_a_clashes_line_that_cannot_be_read_is_an_error);
    RUN_TEST(test_a_stub_function_takes_the_recorded_stamp);
    RUN_TEST(test_a_stub_function_without_a_stamp_stays_foreign);
    RUN_TEST(test_a_stub_without_a_version_line_is_read_as_written);
    RUN_TEST(test_a_newer_format_is_not_read);
    RUN_TEST(test_the_version_line_counts_only_in_a_stub);
    RUN_TEST(test_a_stamp_outside_a_stub_is_an_error);
    RUN_TEST(test_a_stamp_on_an_extern_is_an_error);
    RUN_TEST(test_a_malformed_stamp_is_an_error);
    RUN_TEST(test_a_stamp_stated_twice_is_an_error);
    RUN_TEST(test_a_stamp_that_is_not_above_a_function_is_an_error);
    RUN_TEST(test_an_object_states_the_stamps_of_its_blocks);
    RUN_TEST(test_a_stub_of_format_one_does_not_state_the_blocks);
    RUN_TEST(test_a_block_stamp_is_checked);
    RUN_TEST(test_report_shows_library_functions);
    RUN_TEST(test_report_has_no_library_totals_without_a_library);
    RUN_TEST(test_the_stub_carries_stamps_and_summaries);
    return UNITY_END();
}
