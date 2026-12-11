/* Quick fixes for the borrow checker's errors (B1 to B4, B7): the fixes of
 * analyzer/borrow_fix.h, each checked on the edited document before it is
 * offered, as `iron check --format=json` lists them. */

#include "quickfix_fixture_runner.h"

void setUp(void)    {}
void tearDown(void) {}

static size_t run(const char *src, int code, uint32_t line, uint32_t col, IronLsp_CodeAction *out,
                  Iron_Arena *arena, IronLsp_Document **doc_out) {
    IronLsp_Document *doc = ilsp_document_create("file:///borrow_fix.iron", src, strlen(src), 1);
    TEST_ASSERT_NOT_NULL(doc);
    Iron_Diagnostic d = qf34_mk_diag(code, line, col, line, col + 3, "file:///borrow_fix.iron", "");
    size_t n = 0;
    ilsp_quickfix_borrow_verified(&d, doc, NULL, arena, out, ILSP_QUICKFIX_MAX_VARIANTS, &n);
    *doc_out = doc;
    return n;
}

/* B1: the arena is restored before a value allocated after the save point
 * is read. The restore moves after the read (preferred), or the
 * allocation after the restore, or the restore before the allocation. */
static void test_restore_moves_after_the_use(void) {
    const char *src =
        "object Pt {\n"
        "    val x: Int\n"
        "    val y: Int\n"
        "}\n"
        "\n"
        "//iron:borrow\n"
        "func main() {\n"
        "    val a = Arena(4096)\n"
        "    val kept = heap(in: a) Pt(1, 2)\n"
        "    val mark = a.save()\n"
        "    val late = heap(in: a) Pt(3, 4)\n"
        "    a.restore(mark)\n"
        "    println(\"{kept.x} {late.y}\")\n"
        "}\n";
    Iron_Arena arena = iron_arena_create(64 * 1024);
    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_Document *doc = NULL;
    size_t n = run(src, IRON_ERR_BORROW_OUTLIVES, 13, 24, out, &arena, &doc);
    /* The restore after the read first; then other orders of the
     * statements on the loan path (at most three fixes are listed). Each
     * keeps the program's behaviour, which the title says; only the first
     * is preferred. */
    TEST_ASSERT_EQUAL_size_t(3, n);
    TEST_ASSERT_EQUAL_STRING("Move `a.restore(mark)` after line 13 [keeps-behaviour]", out[0].title);
    TEST_ASSERT_EQUAL_STRING("Move `val late = heap(in: a) Pt(3, 4)` after line 12 [keeps-behaviour]", out[1].title);
    TEST_ASSERT_EQUAL_STRING("Move `a.restore(mark)` before line 11 [keeps-behaviour]", out[2].title);
    TEST_ASSERT_FALSE(out[1].is_preferred);
    TEST_ASSERT_FALSE(out[2].is_preferred);
    TEST_ASSERT_EQUAL_STRING("quickfix", out[0].kind);
    TEST_ASSERT_TRUE(out[0].is_preferred);
    TEST_ASSERT_EQUAL_size_t(2, out[0].edit_text_edits_n);
    /* Line 12 (0-based 11) goes, and comes back after line 13. */
    TEST_ASSERT_EQUAL_UINT(11, out[0].edit_text_edits[0].start_line);
    TEST_ASSERT_EQUAL_UINT(12, out[0].edit_text_edits[0].end_line);
    TEST_ASSERT_EQUAL_STRING("", out[0].edit_text_edits[0].new_text);
    TEST_ASSERT_EQUAL_UINT(13, out[0].edit_text_edits[1].start_line);
    TEST_ASSERT_EQUAL_UINT(0, out[0].edit_text_edits[1].start_char);
    TEST_ASSERT_EQUAL_STRING("    a.restore(mark)\n", out[0].edit_text_edits[1].new_text);
    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
}

/* B3: a loop over a global list whose body calls a function that appends
 * to it. Loop over a copy. */
static void test_loop_over_a_copy(void) {
    const char *src =
        "var items: [Int] = [4, 5]\n"
        "func append(x: Int) { items.push(x) }\n"
        "func invoke(f: func() -> Void) { f() }\n"
        "//iron:borrow\n"
        "func main() {\n"
        "    var visited = 0\n"
        "    for x in items {\n"
        "        visited += 1\n"
        "        if x == 4 { invoke(func() { append(6) }) }\n"
        "    }\n"
        "    println(\"{visited} {items.len()}\")\n"
        "}\n";
    Iron_Arena arena = iron_arena_create(64 * 1024);
    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_Document *doc = NULL;
    size_t n = run(src, IRON_ERR_BORROW_STRUCTURAL, 9, 37, out, &arena, &doc);
    TEST_ASSERT_EQUAL_size_t(1, n);
    TEST_ASSERT_EQUAL_STRING("Loop over `items.copy()` [keeps-behaviour]", out[0].title);
    TEST_ASSERT_EQUAL_size_t(1, out[0].edit_text_edits_n);
    TEST_ASSERT_EQUAL_UINT(6, out[0].edit_text_edits[0].start_line);
    TEST_ASSERT_EQUAL_UINT(18, out[0].edit_text_edits[0].start_char);
    TEST_ASSERT_EQUAL_UINT(18, out[0].edit_text_edits[0].end_char);
    TEST_ASSERT_EQUAL_STRING(".copy()", out[0].edit_text_edits[0].new_text);
    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
}

/* B2: a handle used after it was awaited. The fix computes the use before
 * the `await`, which changes the order of the program's effects: the
 * editor offers it, says so in the title, and does not prefer it. */
static void test_order_change_not_preferred(void) {
    const char *src =
        "func peek(task: *Task[Int]) -> Bool {\n"
        "    return true\n"
        "}\n"
        "\n"
        "//iron:borrow\n"
        "func main() {\n"
        "    val h = spawn(\"h\") {\n"
        "        return 7\n"
        "    }\n"
        "    val result = await h\n"
        "    println(\"{result} {peek(h)}\")\n"
        "}\n";
    Iron_Arena arena = iron_arena_create(64 * 1024);
    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_Document *doc = NULL;
    size_t n = run(src, IRON_ERR_BORROW_CONSUMED, 11, 29, out, &arena, &doc);
    TEST_ASSERT_EQUAL_size_t(1, n);
    TEST_ASSERT_EQUAL_STRING("Compute `peek(h)` before line 10 [changes-effect-order: `peek(h)` "
                             "(nothing observable) now runs before code that awaits `h`]",
                             out[0].title);
    TEST_ASSERT_FALSE(out[0].is_preferred);
    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
}

/* Nothing that passes the checker: no action. A pointer to a local
 * returned from its function has no edit of this kind. */
static void test_no_unverified_action(void) {
    const char *src =
        "object P { val hp: Int }\n"
        "//iron:borrow\n"
        "func make() -> *P {\n"
        "    val x = P(1)\n"
        "    return x\n"
        "}\n"
        "func main() { println(\"{make().hp}\") }\n";
    Iron_Arena arena = iron_arena_create(64 * 1024);
    IronLsp_CodeAction out[ILSP_QUICKFIX_MAX_VARIANTS];
    IronLsp_Document *doc = NULL;
    size_t n = run(src, IRON_ERR_BORROW_OUTLIVES, 5, 12, out, &arena, &doc);
    TEST_ASSERT_EQUAL_size_t(0, n);
    iron_arena_free(&arena);
    ilsp_document_destroy(doc);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_restore_moves_after_the_use);
    RUN_TEST(test_loop_over_a_copy);
    RUN_TEST(test_order_change_not_preferred);
    RUN_TEST(test_no_unverified_action);
    return UNITY_END();
}
