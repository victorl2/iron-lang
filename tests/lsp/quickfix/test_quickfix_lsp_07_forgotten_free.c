/* Phase 34 Plan 34-04 (LSP-07) — the fix of W0606. */

#include "quickfix_fixture_runner.h"

void setUp(void)    {}
void tearDown(void) {}

static void test_lsp_07_forgotten_free(void) {
    char src_path[1024];
    qf34_fixture_path(src_path, sizeof(src_path), "quickfix_forgotten_free.iron");
    char *src = qf34_slurp(src_path);
    TEST_ASSERT_NOT_NULL(src);

    char exp_path[1024];
    qf34_fixture_path(exp_path, sizeof(exp_path),
                      "quickfix_forgotten_free.expected_edit");
    char *exp = qf34_slurp(exp_path);
    TEST_ASSERT_NOT_NULL(exp);

    char exp_title[256];
    uint32_t sl=0, sc=0, el=0, ec=0;
    char exp_new[1024];
    TEST_ASSERT_TRUE(qf34_parse_single(exp, exp_title, sizeof(exp_title),
                                       &sl, &sc, &el, &ec,
                                       exp_new, sizeof(exp_new)));

    IronLsp_Document *doc = ilsp_document_create("file:///lsp_07.iron",
                                                   src, strlen(src), 1);
    TEST_ASSERT_NOT_NULL(doc);

    Iron_Arena arena = iron_arena_create(64 * 1024);
    /* Where the compiler reports it: `heap Buffer(1024)`, line 6. */
    Iron_Diagnostic d = qf34_mk_diag(IRON_WARN_FORGOTTEN_FREE,
                                       6, 15, 6, 31,
                                       "lsp_07.iron",
                                       "heap binding never freed");

    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    size_t n = 0;
    n = ilsp_quickfix_actions(&d, doc, NULL, ILSP_ENC_UTF8, &arena, out, ILSP_QUICKFIX_MAX_VARIANTS);

    TEST_ASSERT_EQUAL_size_t_MESSAGE(1, n, "LSP-07 must emit 1 action");
    TEST_ASSERT_NOT_NULL(out[0].title);
    TEST_ASSERT_EQUAL_STRING(exp_title, out[0].title);
    TEST_ASSERT_EQUAL_STRING("quickfix", out[0].kind);
    TEST_ASSERT_TRUE(out[0].is_preferred);
    TEST_ASSERT_EQUAL_UINT(sl, out[0].edit_start_line);
    TEST_ASSERT_EQUAL_UINT(sc, out[0].edit_start_char);
    TEST_ASSERT_EQUAL_UINT(el, out[0].edit_end_line);
    TEST_ASSERT_EQUAL_UINT(ec, out[0].edit_end_char);
    TEST_ASSERT_NOT_NULL(out[0].edit_new_text);
    TEST_ASSERT_EQUAL_STRING(exp_new, out[0].edit_new_text);

    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
    free(src);
    free(exp);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_lsp_07_forgotten_free);
    return UNITY_END();
}
