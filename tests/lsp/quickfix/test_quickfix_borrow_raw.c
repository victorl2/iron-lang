/* Quick fix for E0374 (borrow checker, B5): `//iron:noborrow` above the
 * enclosing function or method. */

#include "quickfix_fixture_runner.h"

void setUp(void)    {}
void tearDown(void) {}

static size_t run(const char *src, uint32_t line, IronLsp_CodeAction *out, Iron_Arena *arena,
                  IronLsp_Document **doc_out) {
    IronLsp_Document *doc = ilsp_document_create("file:///borrow_raw.iron", src, strlen(src), 1);
    TEST_ASSERT_NOT_NULL(doc);
    Iron_Diagnostic d = qf34_mk_diag(IRON_ERR_BORROW_RAW_MEMORY, line, 5, line, 12,
                                     "file:///borrow_raw.iron",
                                     "direct call to the extern function `getpid`");
    size_t n = 0;
    ilsp_quickfix_borrow_raw(&d, doc, NULL, arena, out, ILSP_QUICKFIX_MAX_VARIANTS, &n);
    *doc_out = doc;
    return n;
}

static void test_function_gets_the_hint(void) {
    const char *src =
        "extern func getpid() -> Int32\n"
        "\n"
        "func first() {}\n"
        "\n"
        "func main() {\n"
        "    println(\"{getpid()}\")\n"
        "}\n";
    Iron_Arena arena = iron_arena_create(64 * 1024);
    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_Document *doc = NULL;
    size_t n = run(src, 6, out, &arena, &doc);
    TEST_ASSERT_EQUAL_size_t(1, n);
    TEST_ASSERT_EQUAL_STRING("Mark the function `//iron:noborrow`", out[0].title);
    TEST_ASSERT_EQUAL_STRING("quickfix", out[0].kind);
    TEST_ASSERT_FALSE(out[0].is_preferred);
    TEST_ASSERT_EQUAL_UINT(4, out[0].edit_start_line);
    TEST_ASSERT_EQUAL_UINT(0, out[0].edit_start_char);
    TEST_ASSERT_EQUAL_UINT(4, out[0].edit_end_line);
    TEST_ASSERT_EQUAL_UINT(0, out[0].edit_end_char);
    TEST_ASSERT_EQUAL_STRING("//iron:noborrow\n", out[0].edit_new_text);
    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
}

static void test_method_gets_the_hint_at_its_indentation(void) {
    const char *src =
        "extern func getpid() -> Int32\n"
        "\n"
        "object Proc {\n"
        "    val tag: Int\n"
        "    func id() -> Int {\n"
        "        return Int(getpid())\n"
        "    }\n"
        "}\n"
        "\n"
        "func main() {}\n";
    Iron_Arena arena = iron_arena_create(64 * 1024);
    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_Document *doc = NULL;
    size_t n = run(src, 6, out, &arena, &doc);
    TEST_ASSERT_EQUAL_size_t(1, n);
    TEST_ASSERT_EQUAL_UINT(4, out[0].edit_start_line);
    TEST_ASSERT_EQUAL_STRING("    //iron:noborrow\n", out[0].edit_new_text);
    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
}

/* The author asked for the check here: both hints would be E0373. */
static void test_no_action_under_iron_borrow(void) {
    const char *src =
        "extern func getpid() -> Int32\n"
        "\n"
        "//iron:borrow\n"
        "func main() {\n"
        "    println(\"{getpid()}\")\n"
        "}\n";
    Iron_Arena arena = iron_arena_create(64 * 1024);
    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_Document *doc = NULL;
    size_t n = run(src, 5, out, &arena, &doc);
    TEST_ASSERT_EQUAL_size_t(0, n);
    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
}

static void test_no_action_outside_a_function(void) {
    const char *src =
        "extern func getpid() -> Int32\n"
        "\n"
        "func main() {}\n";
    Iron_Arena arena = iron_arena_create(64 * 1024);
    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_Document *doc = NULL;
    size_t n = run(src, 1, out, &arena, &doc);
    TEST_ASSERT_EQUAL_size_t(0, n);
    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_function_gets_the_hint);
    RUN_TEST(test_method_gets_the_hint_at_its_indentation);
    RUN_TEST(test_no_action_under_iron_borrow);
    RUN_TEST(test_no_action_outside_a_function);
    return UNITY_END();
}
