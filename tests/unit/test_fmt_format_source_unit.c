/* Phase 5 Plan 05-01 (FMT-01, D-01, D-03): unit tests for the
 * iron_format_source library entry. Covers:
 *   - empty source (closes RESEARCH Open Q3 / Plan 05-01 Step 12)
 *   - clean single-decl input round-trips
 *   - parse error -> ok=false, error_count > 0 (refusal D-03)
 *   - lex error  -> ok=false, error_count > 0 (refusal D-03)
 *   - opts == NULL == explicit defaults */

#include "unity.h"
#include "fmt/format.h"
#include "fmt/options.h"
#include "util/arena.h"
#include "diagnostics/diagnostics.h"

#include <stdlib.h>
#include <string.h>

static Iron_Arena    arena;
static Iron_DiagList diags;

void setUp(void) {
    arena = iron_arena_create(64 * 1024);
    diags = iron_diaglist_create();
}

void tearDown(void) {
    iron_arena_free(&arena);
    iron_diaglist_free(&diags);
}

/* ── Closes RESEARCH Open Q3: empty source -> ok=true, formatted_len=0 ── */
void test_empty_source_returns_ok_with_zero_length(void) {
    IronFmtResult r = iron_format_source("", "<test>", NULL, &arena, &diags);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL_INT(0, r.error_count);
    TEST_ASSERT_EQUAL_size_t(0, r.formatted_len);
    TEST_ASSERT_NOT_NULL(r.formatted);                  /* Empty C string, NEVER NULL */
    TEST_ASSERT_EQUAL_STRING("", r.formatted);
}

void test_clean_single_decl_returns_ok(void) {
    const char *src = "func main() {}\n";
    IronFmtResult r = iron_format_source(src, "<test>", NULL, &arena, &diags);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL_INT(0, r.error_count);
    TEST_ASSERT_TRUE(r.formatted_len > 0);
    TEST_ASSERT_NOT_NULL(r.formatted);
    /* Sanity: formatted source mentions the func name. */
    TEST_ASSERT_NOT_NULL(strstr(r.formatted, "main"));
}

void test_parse_error_returns_not_ok(void) {
    /* "func main(" is unterminated; parser will error. */
    const char *src = "func main(";
    IronFmtResult r = iron_format_source(src, "<test>", NULL, &arena, &diags);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_TRUE(r.error_count > 0);
    /* Refusal contract: formatted is "" (empty C string, NEVER NULL). */
    TEST_ASSERT_NOT_NULL(r.formatted);
    TEST_ASSERT_EQUAL_size_t(0, r.formatted_len);
}

void test_lex_error_returns_not_ok(void) {
    /* Unterminated string literal triggers IRON_ERR_UNTERMINATED_STRING. */
    const char *src = "val x = \"unterminated";
    IronFmtResult r = iron_format_source(src, "<test>", NULL, &arena, &diags);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_TRUE(r.error_count > 0);
    TEST_ASSERT_NOT_NULL(r.formatted);
    TEST_ASSERT_EQUAL_size_t(0, r.formatted_len);
}

void test_null_opts_equivalent_to_defaults(void) {
    const char *src = "func f() { val x = 1 }\n";

    /* Explicit defaults */
    IronFmtOptions defaults = iron_fmt_options_default();
    IronFmtResult  r1 = iron_format_source(src, "<test>", &defaults, &arena, &diags);
    TEST_ASSERT_TRUE(r1.ok);

    /* Reset diags (the second pass needs a clean slate). */
    iron_diaglist_free(&diags);
    diags = iron_diaglist_create();

    /* NULL opts */
    IronFmtResult  r2 = iron_format_source(src, "<test>", NULL, &arena, &diags);
    TEST_ASSERT_TRUE(r2.ok);

    /* Byte-identical output. */
    TEST_ASSERT_EQUAL_size_t(r1.formatted_len, r2.formatted_len);
    TEST_ASSERT_EQUAL_STRING(r1.formatted, r2.formatted);
}

/* The formatter only changes whitespace: comments, escapes, tuples and
 * every other token stay as written (the AST printer it replaced dropped
 * comments and lost escapes, tuples and patch members). */
static const char *fmt_ok(const char *src) {
    IronFmtResult r = iron_format_source(src, "<test>", NULL, &arena, &diags);
    TEST_ASSERT_TRUE_MESSAGE(r.ok, src);
    return r.formatted;
}

void test_comments_are_kept(void) {
    TEST_ASSERT_EQUAL_STRING(
        "-- header\n"
        "func main() {\n"
        "    -- inside\n"
        "    val x = 1   -- trailing\n"
        "    println(\"{x}\")\n"
        "}\n",
        fmt_ok("-- header\nfunc main() {\n  -- inside\n  val x = 1   -- trailing\n"
               "  println(\"{x}\")\n}\n"));
}

void test_exponents_are_kept(void) {
    const char *formatted = fmt_ok("func main() {\n  val x = 1e-9 + 2.5E+10 - 3e0\n}\n");
    TEST_ASSERT_EQUAL_STRING("func main() {\n    val x = 1e-9 + 2.5E+10 - 3e0\n}\n", formatted);
    TEST_ASSERT_EQUAL_STRING(formatted, fmt_ok(formatted));
}

void test_tokens_are_kept(void) {
    const char *src =
        "func divmod(a: Int, b: Int) -> (Int, Int) {\n"
        "    return (a / b, a % b)\n"
        "}\n"
        "\n"
        "func main() {\n"
        "    val (q, _) = divmod(7, 2)\n"
        "    val s = \"a \\\"q\\\" \\t \\{x\\} {q}\"\n"
        "    if not (s is String) or q == 3 {\n"
        "        println(s)\n"
        "    }\n"
        "}\n";
    TEST_ASSERT_EQUAL_STRING(src, fmt_ok(src));
}

void test_reindents_and_collapses_blank_lines(void) {
    TEST_ASSERT_EQUAL_STRING(
        "func f(a: Int,\n"
        "    b: Int) -> Int {\n"
        "    return a +\n"
        "    b\n"
        "}\n"
        "\n"
        "func main() {\n"
        "    val xs = [\n"
        "        1,\n"
        "    ]\n"
        "    if xs.len() > 0 {\n"
        "        println(\"{f(1, 2)}\")\n"
        "    } else {\n"
        "        println(\"none\")\n"
        "    }\n"
        "}\n",
        fmt_ok("\n\nfunc f(a: Int,\n           b: Int) -> Int {\n  return a +\n b\n}\n\n\n\n"
               "func main() {\n  val xs = [\n1,\n  ]\n  if xs.len() > 0 {   \n"
               "println(\"{f(1, 2)}\")\n  } else {\nprintln(\"none\")\n}\n}\n\n\n"));
}

void test_multiline_string_is_verbatim(void) {
    const char *src =
        "func main() {\n"
        "    val s = \"\"\"keep   \n"
        "  this    \n"
        "   exactly\"\"\"\n"
        "    println(s)\n"
        "}\n";
    TEST_ASSERT_EQUAL_STRING(src, fmt_ok(src));
}

/* A lane literal wider than 16 lanes is broken 16 to a row (#1729: the
 * type is written out; there is no `U8x32`). A 16-lane literal, a call
 * with another argument count and a name that is not Simd stay as written. */
void test_wide_lane_literal_is_wrapped(void) {
    const char *src =
        "func main() {\n"
        "    val a = Simd[UInt8, 32](1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32)\n"
        "    val b = Simd[UInt8, 16](1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16)\n"
        "    val c = Simd[Int8, 32](-1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, -17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32).reduce_add()\n"
        "    val d = Simd[UInt8, 32](1, 2, 3)\n"
        "    val e = Grid[UInt8, 32](1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32)\n"
        "}\n";
    const char *want =
        "func main() {\n"
        "    val a = Simd[UInt8, 32](\n"
        "        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,\n"
        "        17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32\n"
        "    )\n"
        "    val b = Simd[UInt8, 16](1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16)\n"
        "    val c = Simd[Int8, 32](\n"
        "        -1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,\n"
        "        -17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32\n"
        "    ).reduce_add()\n"
        "    val d = Simd[UInt8, 32](1, 2, 3)\n"
        "    val e = Grid[UInt8, 32](1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32)\n"
        "}\n";
    const char *once = fmt_ok(src);
    TEST_ASSERT_EQUAL_STRING(want, once);
    char *copy = strdup(once);
    TEST_ASSERT_EQUAL_STRING(copy, fmt_ok(copy));
    free(copy);
}

void test_formatting_is_idempotent(void) {
    const char *once = fmt_ok("object P {\n  val x: Int\n}\npatch object P {\n"
                              "  readonly func get() -> Int {\n return self.x\n  }\n}\n");
    char *copy = strdup(once);
    TEST_ASSERT_EQUAL_STRING(copy, fmt_ok(copy));
    free(copy);
}

void test_static_interface_formatting_is_idempotent(void) {
    const char *once = fmt_ok(
        "interface Factory {\n"
        "  static func make(n: Int) -> Self\n"
        "  static func twice(n: Int) -> (Self, Self) {\n"
        "    return (Self.make(n), Self.make(n))\n"
        "  }\n"
        "}\n"
        "object Item {\n"
        "  val n: Int\n"
        "  static func zero() -> Item { return Item(0) }\n"
        "}\n"
        "patch object Item {\n"
        "  static func one() -> Item { return Item(1) }\n"
        "}\n");
    char *copy = strdup(once);
    TEST_ASSERT_NOT_NULL(strstr(copy, "static func make(n: Int) -> Self"));
    TEST_ASSERT_NOT_NULL(strstr(copy, "static func zero() -> Item"));
    TEST_ASSERT_NOT_NULL(strstr(copy, "static func one() -> Item"));
    TEST_ASSERT_EQUAL_STRING(copy, fmt_ok(copy));
    free(copy);
}

void test_reflection_syntax_formatting_is_idempotent(void) {
    const char *once = fmt_ok(
        "func inspect[T](v: T) {\n"
        "  comptime for f in fields(T) {\n"
        "    comptime if f.is_var { v.(f) = v.(f) } else { println(f.name) }\n"
        "    comptime match f.type {\n"
        "      Int -> println(\"int\")\n"
        "      E? -> println(\"nullable\")\n"
        "      else -> comptime error(\"unsupported\")\n"
        "    }\n"
        "  }\n"
        "}\n");
    char *copy = strdup(once);
    TEST_ASSERT_NOT_NULL(strstr(copy, "comptime for f in fields(T)"));
    TEST_ASSERT_NOT_NULL(strstr(copy, "v.(f)"));
    TEST_ASSERT_NOT_NULL(strstr(copy, "comptime match f.type"));
    TEST_ASSERT_EQUAL_STRING(copy, fmt_ok(copy));
    free(copy);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_empty_source_returns_ok_with_zero_length);
    RUN_TEST(test_clean_single_decl_returns_ok);
    RUN_TEST(test_parse_error_returns_not_ok);
    RUN_TEST(test_lex_error_returns_not_ok);
    RUN_TEST(test_null_opts_equivalent_to_defaults);
    RUN_TEST(test_comments_are_kept);
    RUN_TEST(test_tokens_are_kept);
    RUN_TEST(test_exponents_are_kept);
    RUN_TEST(test_reindents_and_collapses_blank_lines);
    RUN_TEST(test_multiline_string_is_verbatim);
    RUN_TEST(test_wide_lane_literal_is_wrapped);
    RUN_TEST(test_formatting_is_idempotent);
    RUN_TEST(test_static_interface_formatting_is_idempotent);
    RUN_TEST(test_reflection_syntax_formatting_is_idempotent);
    return UNITY_END();
}
