/* test_borrow_summary.c — declared function summaries: `//iron:summary`,
 * its validation (E0382), the lookup and the join (#964). */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_summary.h"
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
    iron_stdlib_origin_reset();
}

void tearDown(void) {
    iron_borrow_config_reset();
    iron_stdlib_origin_reset();
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

static Iron_BorrowResult *analyze(const char *src, const char *filename) {
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), filename,
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.borrow);
    TEST_ASSERT_NOT_NULL(r.borrow->summaries);
    return r.borrow;
}

static Iron_BorrowFunc *find(Iron_BorrowResult *res, const char *name) {
    for (int i = 0; i < res->count; i++)
        if (strcmp(res->funcs[i].name, name) == 0) return &res->funcs[i];
    TEST_FAIL_MESSAGE(name);
    return NULL;
}

static const Iron_BorrowSummary *summary(Iron_BorrowResult *res, const char *name) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(res->summaries, find(res, name)->decl);
    TEST_ASSERT_NOT_NULL(s);
    return s;
}

static int count_code(int code) {
    int n = 0;
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == code) n++;
    return n;
}

static bool has_message(const char *part) {
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == IRON_ERR_BORROW_SUMMARY && diags.items[i].message &&
            strstr(diags.items[i].message, part))
            return true;
    return false;
}

/* ── Declared summaries ──────────────────────────────────────────────────── */

void test_every_item_is_read(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary a>result, a>b, escapes(b), restructures(a), resets(c)\n"
        "//iron:summary restructures-shared(Map[String, Int]), restructures-shared(Int)\n"
        "//iron:summary globals(rw), detaches\n"
        "extern func mix(a: Int, b: Int, c: Int) -> Int\n"
        "func main() {}\n",
        "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    const Iron_BorrowSummary *s = summary(res, "mix");
    TEST_ASSERT_TRUE(s->declared);
    TEST_ASSERT_EQUAL_UINT(1, s->hint_span.line);
    TEST_ASSERT_FALSE(s->has_self);
    TEST_ASSERT_TRUE(s->has_result);
    TEST_ASSERT_EQUAL_INT(3, s->param_count);
    TEST_ASSERT_EQUAL_INT(-1, iron_borrow_summary_self_slot(s));
    const Iron_BorrowParamSummary *a = iron_borrow_summary_param(s, 0);
    const Iron_BorrowParamSummary *b = iron_borrow_summary_param(s, 1);
    const Iron_BorrowParamSummary *c = iron_borrow_summary_param(s, 2);
    TEST_ASSERT_EQUAL_STRING("a", a->name);
    TEST_ASSERT_TRUE(a->to_result);
    TEST_ASSERT_TRUE(iron_borrow_summary_flows(s, 0, 1));
    TEST_ASSERT_FALSE(iron_borrow_summary_flows(s, 1, 0));
    TEST_ASSERT_TRUE(a->restructures);
    TEST_ASSERT_FALSE(a->escapes);
    TEST_ASSERT_TRUE(b->escapes);
    TEST_ASSERT_FALSE(b->to_result);
    TEST_ASSERT_TRUE(c->resets);
    TEST_ASSERT_EQUAL_UINT(1, a->cause[IRON_BORROW_FACT_TO_RESULT].line);
    TEST_ASSERT_EQUAL_UINT(1, c->cause[IRON_BORROW_FACT_RESETS].line);
    TEST_ASSERT_EQUAL_UINT(0, c->cause[IRON_BORROW_FACT_ESCAPES].line);
    TEST_ASSERT_EQUAL_INT(2, s->shared_type_count);
    TEST_ASSERT_EQUAL_STRING("Int", s->shared_types[0]);
    TEST_ASSERT_EQUAL_STRING("Map[String, Int]", s->shared_types[1]);
    TEST_ASSERT_TRUE(s->reads_globals);
    TEST_ASSERT_TRUE(s->writes_globals);
    TEST_ASSERT_TRUE(s->detaches);
    TEST_ASSERT_FALSE(iron_borrow_summary_is_default(s));
    TEST_ASSERT_EQUAL_STRING(
        "a>result, a>b, restructures(a), escapes(b), resets(c), restructures-shared(Int), "
        "restructures-shared(Map[String, Int]), globals(rw), detaches",
        iron_borrow_summary_text(s, &arena));
    TEST_ASSERT_EQUAL_STRING(iron_borrow_summary_text(s, &arena), find(res, "mix")->summary);
    TEST_ASSERT_TRUE(find(res, "mix")->summary_declared);
    /* Out of range reads as the default. */
    TEST_ASSERT_FALSE(iron_borrow_summary_param(s, 9)->escapes);
    TEST_ASSERT_FALSE(iron_borrow_summary_param(NULL, 0)->escapes);
    TEST_ASSERT_FALSE(iron_borrow_summary_flows(s, 0, 99));
}

void test_default_and_none(void) {
    Iron_BorrowResult *res = analyze(
        "extern func plain(a: Int) -> Int\n"
        "//iron:summary none\n"
        "extern func stated(a: Int) -> Int\n"
        "//iron:summary globals(r)\n"
        "extern func reads() -> Int\n"
        "func body(a: Int) -> Int { return a }\n"
        "func main() {}\n",
        "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_FALSE(summary(res, "plain")->declared);
    TEST_ASSERT_TRUE(iron_borrow_summary_is_default(summary(res, "plain")));
    TEST_ASSERT_EQUAL_STRING("none", find(res, "plain")->summary);
    TEST_ASSERT_FALSE(find(res, "plain")->summary_declared);
    TEST_ASSERT_TRUE(summary(res, "stated")->declared);
    TEST_ASSERT_TRUE(iron_borrow_summary_is_default(summary(res, "stated")));
    TEST_ASSERT_EQUAL_STRING("none", find(res, "stated")->summary);
    TEST_ASSERT_EQUAL_STRING("globals(r)", find(res, "reads")->summary);
    /* A function with a body has an entry too: the default until inference. */
    TEST_ASSERT_EQUAL_INT(1, summary(res, "body")->param_count);
    TEST_ASSERT_EQUAL_STRING("none", find(res, "body")->summary);
    /* Not a function of the program. */
    TEST_ASSERT_NULL(iron_borrow_summary_of(res->summaries, NULL));
    TEST_ASSERT_NULL(iron_borrow_summary_of(NULL, find(res, "body")->decl));
    TEST_ASSERT_TRUE(iron_borrow_summary_is_default(NULL));
}

static const char *STUB =
    "object Slot {\n"
    "    val n: Int\n"
    "    //iron:summary value>self, restructures(self), self>result\n"
    "    func set(value: Int, other: Int) -> Int {}\n"
    "    func plain(value: Int) {}\n"
    "    //iron:summary a>b\n"
    "    static func make(a: Int, b: Int) {}\n"
    "}\n";

void test_methods_of_a_stub(void) {
    Iron_BorrowResult *res = analyze(STUB, "lib/slot.iron-stub");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    Iron_BorrowFunc *set = find(res, "Slot.set");
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STAMP_FOREIGN, set->stamp);
    const Iron_BorrowSummary *s = summary(res, "Slot.set");
    TEST_ASSERT_TRUE(s->has_self);
    TEST_ASSERT_EQUAL_INT(3, s->param_count);
    TEST_ASSERT_EQUAL_INT(0, iron_borrow_summary_self_slot(s));
    TEST_ASSERT_EQUAL_STRING("self", iron_borrow_summary_param(s, 0)->name);
    TEST_ASSERT_EQUAL_STRING("value", iron_borrow_summary_param(s, 1)->name);
    TEST_ASSERT_TRUE(iron_borrow_summary_flows(s, 1, 0));
    TEST_ASSERT_TRUE(iron_borrow_summary_param(s, 0)->restructures);
    TEST_ASSERT_TRUE(iron_borrow_summary_param(s, 0)->to_result);
    TEST_ASSERT_EQUAL_STRING("self>result, restructures(self), value>self", set->summary);
    /* params[] of the declaration to slots, whether or not it holds the receiver. */
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)set->decl;
    int recv = iron_method_recv_count(md);
    TEST_ASSERT_EQUAL_INT(1, iron_borrow_summary_slot(s, set->decl, recv));
    TEST_ASSERT_EQUAL_INT(2, iron_borrow_summary_slot(s, set->decl, recv + 1));
    TEST_ASSERT_EQUAL_INT(-1, iron_borrow_summary_slot(s, set->decl, recv + 2));
    if (recv) TEST_ASSERT_EQUAL_INT(0, iron_borrow_summary_slot(s, set->decl, 0));

    const Iron_BorrowSummary *make = summary(res, "Slot.make");
    TEST_ASSERT_FALSE(make->has_self);
    TEST_ASSERT_EQUAL_INT(2, make->param_count);
    TEST_ASSERT_TRUE(iron_borrow_summary_flows(make, 0, 1));

    TEST_ASSERT_FALSE(summary(res, "Slot.plain")->declared);
}

/* ── E0382 ───────────────────────────────────────────────────────────────── */

static void expect_rejected(const char *hint, const char *message_part) {
    char src[1024];
    snprintf(src, sizeof(src),
             "//iron:summary %s\n"
             "extern func f(a: Int, b: Int) -> Int\n"
             "func main() {}\n",
             hint);
    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();
    Iron_BorrowResult *res = analyze(src, "src/main.iron");
    if (count_code(IRON_ERR_BORROW_SUMMARY) < 1 || !has_message(message_part)) {
        for (int i = 0; i < diags.count; i++) printf("  %s\n", diags.items[i].message);
        TEST_FAIL_MESSAGE(hint);
    }
    TEST_ASSERT_EQUAL_INT(count_code(IRON_ERR_BORROW_SUMMARY), diags.error_count);
    /* A rejected hint leaves the default. */
    TEST_ASSERT_FALSE(summary(res, "f")->declared);
    TEST_ASSERT_TRUE(iron_borrow_summary_is_default(summary(res, "f")));
    TEST_ASSERT_EQUAL_STRING("none", find(res, "f")->summary);
}

void test_malformed_items(void) {
    expect_rejected("", "states nothing");
    expect_rejected("a>result,", "empty item");
    expect_rejected("a>result,, b>result", "empty item");
    expect_rejected("keeps(a)", "unknown item `keeps(a)`");
    expect_rejected("a", "unknown item `a`");
    expect_rejected("a>", "invalid item `a>`");
    expect_rejected(">result", "invalid item `>result`");
    expect_rejected("a>b>result", "not a parameter name");
    expect_rejected("escapes(a", "unknown item");
    expect_rejected("escapes()", "not a parameter name");
    expect_rejected("globals(x)", "invalid item `globals(x)`");
    expect_rejected("globals()", "invalid item");
    expect_rejected("restructures-shared()", "names no type");
    expect_rejected("none, a>result", "combined with other items");
    expect_rejected("a>a", "into itself");
    expect_rejected("a>result, zed>result", "`zed`, which is not a parameter of `f`");
    expect_rejected("escapes(zed)", "`zed`, which is not a parameter of `f`");
    expect_rejected("a>zed", "`zed`, which is not a parameter of `f`");
    expect_rejected("a>self", "`self`, but `f` has no receiver");
    expect_rejected("restructures(self)", "`self`, but `f` has no receiver");
}

void test_result_needs_a_result(void) {
    analyze("//iron:summary a>result\n"
            "extern func f(a: Int)\n"
            "func main() {}\n",
            "src/main.iron");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("`result`, but `f` returns nothing"));
}

void test_only_on_a_function_without_a_body(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary a>result\n"
        "func body(a: Int) -> Int { return a }\n"
        "func main() {}\n",
        "src/main.iron");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("on `body`, which has an Iron body"));
    TEST_ASSERT_EQUAL_UINT(1, diags.items[0].span.line);
    TEST_ASSERT_FALSE(summary(res, "body")->declared);
}

void test_an_empty_body_in_user_code_is_a_body(void) {
    analyze("object Slot {\n"
            "    val n: Int\n"
            "    //iron:summary value>self\n"
            "    func set(value: Int) {}\n"
            "}\n"
            "func main() {}\n",
            "src/main.iron");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("on `Slot.set`, which has an Iron body"));
}

void test_not_on_an_interface_method(void) {
    analyze("interface Shape {\n"
            "    //iron:summary self>result\n"
            "    func area() -> Int\n"
            "}\n"
            "func main() {}\n",
            "src/main.iron");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("on the interface method `area`"));
}

void test_not_on_another_declaration(void) {
    analyze("//iron:summary none\n"
            "object Cell {\n"
            "    val x: Int\n"
            "}\n"
            "//iron:summary none\n"
            "val LIMIT = 3\n"
            "func main() {}\n",
            "src/main.iron");
    TEST_ASSERT_EQUAL_INT(2, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_TRUE(has_message("applies to a function or method with no Iron body"));
}

void test_an_error_whatever_the_mode(void) {
    static const char *src =
        "//iron:noborrow\n"
        "//iron:summary bogus\n"
        "extern func f(a: Int) -> Int\n"
        "func main() {}\n";
    iron_borrow_config_set_default(IRON_BORROW_OFF);
    analyze(src, "src/main.iron");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_SUMMARY));
    TEST_ASSERT_EQUAL_INT(1, diags.error_count);
    TEST_ASSERT_EQUAL_UINT(2, diags.items[0].span.line);
}

void test_another_hint_is_not_a_summary(void) {
    /* `//iron:summaryx` is an unknown hint (a warning), not a summary. */
    Iron_BorrowResult *res = analyze("//iron:summaryx a>result\n"
                                     "extern func f(a: Int) -> Int\n"
                                     "func main() {}\n",
                                     "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(1, diags.warning_count);
    TEST_ASSERT_FALSE(summary(res, "f")->declared);
}

/* ── Join ────────────────────────────────────────────────────────────────── */

void test_join_is_the_union(void) {
    Iron_BorrowResult *res = analyze(
        "//iron:summary a>result, restructures-shared(Int), globals(r)\n"
        "extern func one(a: Int, b: Int) -> Int\n"
        "//iron:summary b>a, escapes(a), restructures-shared(Bool), globals(w), detaches\n"
        "extern func two(a: Int, b: Int) -> Int\n"
        "extern func three(a: Int, b: Int) -> Int\n"
        "func main() {}\n",
        "src/main.iron");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    Iron_BorrowSummary *joined = iron_borrow_summary_default(find(res, "three")->decl, &arena);
    TEST_ASSERT_NOT_NULL(joined);
    TEST_ASSERT_FALSE(iron_borrow_summary_join(joined, summary(res, "three"), &arena));
    TEST_ASSERT_TRUE(iron_borrow_summary_join(joined, summary(res, "one"), &arena));
    TEST_ASSERT_FALSE(iron_borrow_summary_join(joined, summary(res, "one"), &arena));
    TEST_ASSERT_TRUE(iron_borrow_summary_join(joined, summary(res, "two"), &arena));
    TEST_ASSERT_FALSE(iron_borrow_summary_join(joined, summary(res, "two"), &arena));
    TEST_ASSERT_EQUAL_STRING(
        "a>result, escapes(a), b>a, restructures-shared(Bool), restructures-shared(Int), "
        "globals(rw), detaches",
        iron_borrow_summary_text(joined, &arena));
    /* The cause of a joined fact is the line that stated it. */
    TEST_ASSERT_EQUAL_UINT(1, joined->params[0].cause[IRON_BORROW_FACT_TO_RESULT].line);
    TEST_ASSERT_EQUAL_UINT(3, joined->params[0].cause[IRON_BORROW_FACT_ESCAPES].line);
    TEST_ASSERT_EQUAL_UINT(3, joined->params[1].cause[IRON_BORROW_FACT_TO_PARAM].line);
    /* The table's own entry is writable, for inference. */
    Iron_BorrowSummary *mine = iron_borrow_summary_mut(res->summaries, find(res, "three")->decl);
    TEST_ASSERT_TRUE(iron_borrow_summary_join(mine, joined, &arena));
    TEST_ASSERT_TRUE(iron_borrow_summary_param(summary(res, "three"), 0)->escapes);
    TEST_ASSERT_NULL(iron_borrow_summary_default(NULL, &arena));
}

void test_interface_signatures_have_an_entry(void) {
    Iron_AnalyzeResult r;
    static const char *src =
        "interface Shape {\n"
        "    func scale(by: Int) -> Int\n"
        "}\n"
        "func main() {}\n";
    r = iron_analyze_buffer(src, strlen(src), "src/main.iron", IRON_ANALYSIS_MODE_CLI, &arena,
                            &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.program);
    const Iron_Node *sig = NULL;
    for (int i = 0; i < r.program->decl_count; i++)
        if (r.program->decls[i]->kind == IRON_NODE_INTERFACE_DECL)
            sig = ((const Iron_InterfaceDecl *)r.program->decls[i])->method_sigs[0];
    TEST_ASSERT_NOT_NULL(sig);
    const Iron_BorrowSummary *s = iron_borrow_summary_of(r.borrow->summaries, sig);
    TEST_ASSERT_NOT_NULL(s);
    /* Slots line up with an implementor's: the receiver, then `by`. */
    TEST_ASSERT_TRUE(s->has_self);
    TEST_ASSERT_EQUAL_INT(2, s->param_count);
    TEST_ASSERT_EQUAL_INT(1, iron_borrow_summary_slot(s, sig, 0));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_every_item_is_read);
    RUN_TEST(test_default_and_none);
    RUN_TEST(test_methods_of_a_stub);
    RUN_TEST(test_malformed_items);
    RUN_TEST(test_result_needs_a_result);
    RUN_TEST(test_only_on_a_function_without_a_body);
    RUN_TEST(test_an_empty_body_in_user_code_is_a_body);
    RUN_TEST(test_not_on_an_interface_method);
    RUN_TEST(test_not_on_another_declaration);
    RUN_TEST(test_an_error_whatever_the_mode);
    RUN_TEST(test_another_hint_is_not_a_summary);
    RUN_TEST(test_join_is_the_union);
    RUN_TEST(test_interface_signatures_have_an_entry);
    return UNITY_END();
}
