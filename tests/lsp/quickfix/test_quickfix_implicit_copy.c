/* Quick fix for E0328 (an interface value or a list given a second owner
 * from a place, #1376): `.copy()` after the expression the message names. */

#include "quickfix_fixture_runner.h"

void setUp(void)    {}
void tearDown(void) {}

static const char *SRC =
    "func main() {\n"
    "    val a: Show = One(1)\n"
    "    val b = a\n"
    "    val h = Holder(One(1))\n"
    "    val c = h.s\n"
    "    val xs = [1]\n"
    "    val ys = xs\n"
    "    val f = func() -> Int { return a.show() }\n"
    "}\n";

static size_t run(uint32_t line, uint32_t col, uint32_t end_line, uint32_t end_col,
                  const char *message, IronLsp_CodeAction *out, Iron_Arena *arena,
                  IronLsp_Document **doc_out) {
    IronLsp_Document *doc = ilsp_document_create("file:///copy.iron", SRC, strlen(SRC), 1);
    TEST_ASSERT_NOT_NULL(doc);
    Iron_Diagnostic d = qf34_mk_diag(IRON_ERR_LIST_IMPLICIT_COPY, line, col, end_line, end_col,
                                     "file:///copy.iron", message);
    size_t n = 0;
    n = ilsp_quickfix_actions(&d, doc, NULL, ILSP_ENC_UTF8, arena, out, ILSP_QUICKFIX_MAX_VARIANTS);
    *doc_out = doc;
    return n;
}

static void expect_insert(uint32_t line, uint32_t col, uint32_t end_line, uint32_t end_col,
                          const char *message, uint32_t at_line, uint32_t at_char) {
    Iron_Arena arena = iron_arena_create(64 * 1024);
    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_Document *doc = NULL;
    size_t n = run(line, col, end_line, end_col, message, out, &arena, &doc);
    TEST_ASSERT_EQUAL_size_t(1, n);
    TEST_ASSERT_EQUAL_STRING("Copy with .copy()", out[0].title);
    TEST_ASSERT_EQUAL_STRING("quickfix", out[0].kind);
    TEST_ASSERT_FALSE(out[0].is_preferred);
    TEST_ASSERT_EQUAL_UINT(at_line, out[0].edit_start_line);
    TEST_ASSERT_EQUAL_UINT(at_char, out[0].edit_start_char);
    TEST_ASSERT_EQUAL_UINT(at_line, out[0].edit_end_line);
    TEST_ASSERT_EQUAL_UINT(at_char, out[0].edit_end_char);
    TEST_ASSERT_EQUAL_STRING(".copy()", out[0].edit_new_text);
    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
}

static void expect_none(uint32_t line, uint32_t col, const char *message) {
    Iron_Arena arena = iron_arena_create(64 * 1024);
    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_Document *doc = NULL;
    TEST_ASSERT_EQUAL_size_t(0, run(line, col, line, col + 1, message, out, &arena, &doc));
    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
}

static void test_interface_binding(void) {
    expect_insert(3, 13, 3, 14, "'a' is a value of interface type Show and cannot be copied implicitly", 2, 13);
}

/* A field access's span runs on to the next token: the expression in the
 * message decides where the copy goes. */
static void test_field_place_with_a_long_span(void) {
    expect_insert(5, 13, 6, 5, "'h.s' is a value of interface type Show and cannot be copied implicitly", 4, 15);
}

static void test_list_binding(void) {
    expect_insert(7, 14, 7, 16, "list 'xs' cannot be duplicated implicitly", 6, 15);
}

static void test_no_action_for_a_capture(void) {
    expect_none(8, 36, "closure captures 'a', a value of interface type Show, which it may only borrow");
}

static void test_no_action_for_an_optional_list(void) {
    expect_none(7, 14, "nullable collection 'xs' cannot be duplicated implicitly");
}

static void test_no_action_when_the_text_differs(void) {
    expect_none(3, 13, "'other' is a value of interface type Show and cannot be copied implicitly");
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_interface_binding);
    RUN_TEST(test_field_place_with_a_long_span);
    RUN_TEST(test_list_binding);
    RUN_TEST(test_no_action_for_a_capture);
    RUN_TEST(test_no_action_for_an_optional_list);
    RUN_TEST(test_no_action_when_the_text_differs);
    return UNITY_END();
}
