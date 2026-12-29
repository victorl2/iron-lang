/* test_borrow_config.c — borrow-check enforcement switches (#955).
 *
 * The hints `//iron:borrow` / `//iron:noborrow`, the per-compile
 * configuration (package default and path rules), and the resolution order:
 * hint on the declaration, hint on its object, the file's mode. */

#include "unity.h"
#include "analyzer/borrow_config.h"
#include "analyzer/method_index.h"
#include "hir/stdlib_origin.h"
#include "parser/parser.h"
#include "parser/ast.h"
#include "lexer/lexer.h"
#include "util/arena.h"
#include "diagnostics/diagnostics.h"
#include "stb_ds.h"

#include <stdio.h>
#include <string.h>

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
    iron_arena_free(&arena);
    iron_diaglist_free(&diags);
}

static Iron_Program *parse_file(const char *src, const char *filename) {
    Iron_Lexer   l      = iron_lexer_create(src, filename, &arena, &diags);
    Iron_Token  *tokens = iron_lex_all(&l);
    int          count  = 0;
    while (tokens[count].kind != IRON_TOK_EOF) count++;
    count++;
    Iron_Parser  p = iron_parser_create(tokens, count, src, filename, &arena, &diags);
    p.v3_strict_mode = false;
    return (Iron_Program *)iron_parse(&p);
}

static Iron_Program *parse(const char *src) { return parse_file(src, "src/main.iron"); }

static int count_code(int code) {
    int n = 0;
    for (int i = 0; i < diags.count; i++)
        if (diags.items[i].code == code) n++;
    return n;
}

static const Iron_Node *find_func(const Iron_Program *pr, const char *name) {
    for (int i = 0; i < pr->decl_count; i++) {
        const Iron_Node *d = pr->decls[i];
        if (d->kind == IRON_NODE_FUNC_DECL &&
            strcmp(((const Iron_FuncDecl *)d)->name, name) == 0) return d;
    }
    TEST_FAIL_MESSAGE(name);
    return NULL;
}

static const Iron_Node *find_method(const Iron_Program *pr, const char *type, const char *name) {
    for (int i = 0; i < pr->decl_count; i++) {
        const Iron_Node *d = pr->decls[i];
        if (d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        if (strcmp(md->type_name, type) == 0 && strcmp(md->method_name, name) == 0) return d;
    }
    TEST_FAIL_MESSAGE(name);
    return NULL;
}

/* The enforcement of d, its object looked up among pr's declarations. */
static Iron_BorrowEnforcement enforcement(const Iron_Program *pr, const Iron_Node *d) {
    Iron_ObjectIndex *objects =
        iron_object_index_new(pr->decls, pr->decl_count + pr->prelude_decl_count);
    Iron_BorrowEnforcement e = iron_borrow_enforcement(objects, d);
    iron_object_index_free(objects);
    return e;
}

static void expect(const Iron_Program *pr, const Iron_Node *d, Iron_BorrowMode mode, bool vouched) {
    Iron_BorrowEnforcement e = enforcement(pr, d);
    TEST_ASSERT_EQUAL_INT(mode, e.mode);
    TEST_ASSERT_EQUAL_INT(vouched, e.vouched);
}

/* ── Mode names ──────────────────────────────────────────────────────────── */

void test_mode_parse(void) {
    Iron_BorrowMode m = IRON_BORROW_ON;
    TEST_ASSERT_TRUE(iron_borrow_mode_parse("off", &m));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_OFF, m);
    TEST_ASSERT_TRUE(iron_borrow_mode_parse("on", &m));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_ON, m);
    TEST_ASSERT_TRUE(iron_borrow_mode_parse("strict", &m));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STRICT, m);
    TEST_ASSERT_FALSE(iron_borrow_mode_parse("true", &m));
    TEST_ASSERT_FALSE(iron_borrow_mode_parse("", &m));
    TEST_ASSERT_FALSE(iron_borrow_mode_parse("On", &m));
    TEST_ASSERT_FALSE(iron_borrow_mode_parse(NULL, &m));
    TEST_ASSERT_EQUAL_STRING("strict", iron_borrow_mode_name(IRON_BORROW_STRICT));
    TEST_ASSERT_EQUAL_STRING("on", iron_borrow_mode_name(IRON_BORROW_ON));
    TEST_ASSERT_EQUAL_STRING("off", iron_borrow_mode_name(IRON_BORROW_OFF));
}

/* ── Hints ───────────────────────────────────────────────────────────────── */

void test_hints_are_recorded(void) {
    Iron_Program *pr = parse(
        "//iron:borrow\n"
        "func a() {}\n"
        "//iron:noborrow\n"
        "func b() {}\n"
        "func c() {}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(0, diags.warning_count);
    TEST_ASSERT_EQUAL_UINT(IRON_HINT_BORROW, ((const Iron_FuncDecl *)find_func(pr, "a"))->hints);
    TEST_ASSERT_EQUAL_UINT(IRON_HINT_NOBORROW, ((const Iron_FuncDecl *)find_func(pr, "b"))->hints);
    TEST_ASSERT_EQUAL_UINT(0, ((const Iron_FuncDecl *)find_func(pr, "c"))->hints);
}

void test_hints_combine_with_codegen_hints(void) {
    Iron_Program *pr = parse(
        "//iron:noinline\n"
        "//iron:borrow\n"
        "func a() {}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(0, diags.warning_count);
    TEST_ASSERT_EQUAL_UINT(IRON_HINT_BORROW | IRON_HINT_NOINLINE,
                           ((const Iron_FuncDecl *)find_func(pr, "a"))->hints);
}

void test_both_hints_is_e0373_once(void) {
    Iron_Program *pr = parse(
        "//iron:borrow\n"
        "//iron:noborrow\n"
        "//iron:borrow\n"
        "func a() {}\n");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_ERR_BORROW_CONFIG));
    /* One mistake, one report: the declaration is treated as vouched. */
    iron_borrow_config_set_default(IRON_BORROW_ON);
    expect(pr, find_func(pr, "a"), IRON_BORROW_OFF, true);
}

void test_misplaced_hint_is_w0617(void) {
    parse("//iron:borrow\n"
          "val x = 1\n"
          "func a() {}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_WARN_UNKNOWN_IRON_HINT));
}

void test_misspelled_hint_is_w0617(void) {
    Iron_Program *pr = parse("//iron:borow\n"
                             "func a() {}\n");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_WARN_UNKNOWN_IRON_HINT));
    TEST_ASSERT_EQUAL_UINT(0, ((const Iron_FuncDecl *)find_func(pr, "a"))->hints);
}

void test_hint_on_patch_object_is_w0617(void) {
    parse("object T {\n"
          "    val x: Int\n"
          "}\n"
          "//iron:noborrow\n"
          "patch object T {\n"
          "    func get() -> Int { return self.x }\n"
          "}\n");
    TEST_ASSERT_EQUAL_INT(1, count_code(IRON_WARN_UNKNOWN_IRON_HINT));
}

/* ── Resolution: hint, object hint, file mode ───────────────────────────── */

static const char *MATRIX_SRC =
    "func plain() {}\n"
    "//iron:borrow\n"
    "func on() {}\n"
    "//iron:noborrow\n"
    "func off() {}\n";

void test_default_off(void) {
    Iron_Program *pr = parse(MATRIX_SRC);
    expect(pr, find_func(pr, "plain"), IRON_BORROW_OFF, false);
    expect(pr, find_func(pr, "on"), IRON_BORROW_ON, false);
    expect(pr, find_func(pr, "off"), IRON_BORROW_OFF, true);
}

void test_default_on(void) {
    Iron_Program *pr = parse(MATRIX_SRC);
    iron_borrow_config_set_default(IRON_BORROW_ON);
    expect(pr, find_func(pr, "plain"), IRON_BORROW_ON, false);
    expect(pr, find_func(pr, "on"), IRON_BORROW_ON, false);
    expect(pr, find_func(pr, "off"), IRON_BORROW_OFF, true);
}

void test_default_strict_keeps_hinted_function_strict(void) {
    Iron_Program *pr = parse(MATRIX_SRC);
    iron_borrow_config_set_default(IRON_BORROW_STRICT);
    expect(pr, find_func(pr, "plain"), IRON_BORROW_STRICT, false);
    expect(pr, find_func(pr, "on"), IRON_BORROW_STRICT, false);
    expect(pr, find_func(pr, "off"), IRON_BORROW_OFF, true);
}

static const char *OBJECT_SRC =
    "//iron:noborrow\n"
    "object Raw {\n"
    "    val x: Int\n"
    "    func get() -> Int { return self.x }\n"
    "    //iron:borrow\n"
    "    func checked() -> Int { return self.x }\n"
    "}\n"
    "//iron:borrow\n"
    "object Safe {\n"
    "    val x: Int\n"
    "    func get() -> Int { return self.x }\n"
    "    //iron:noborrow\n"
    "    func raw() -> Int { return self.x }\n"
    "}\n"
    "object Plain {\n"
    "    val x: Int\n"
    "    func get() -> Int { return self.x }\n"
    "}\n"
    "patch object Raw {\n"
    "    func patched() -> Int { return self.x }\n"
    "}\n";

void test_object_hint_is_the_default_for_its_methods(void) {
    Iron_Program *pr = parse(OBJECT_SRC);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    TEST_ASSERT_EQUAL_INT(0, count_code(IRON_WARN_UNKNOWN_IRON_HINT));
    expect(pr, find_method(pr, "Raw", "get"), IRON_BORROW_OFF, true);
    expect(pr, find_method(pr, "Raw", "checked"), IRON_BORROW_ON, false);
    expect(pr, find_method(pr, "Safe", "get"), IRON_BORROW_ON, false);
    expect(pr, find_method(pr, "Safe", "raw"), IRON_BORROW_OFF, true);
    expect(pr, find_method(pr, "Plain", "get"), IRON_BORROW_OFF, false);
}

void test_patch_method_does_not_take_the_object_hint(void) {
    Iron_Program *pr = parse(OBJECT_SRC);
    iron_borrow_config_set_default(IRON_BORROW_ON);
    /* `Raw` is vouched, but a patch may come from another package. */
    expect(pr, find_method(pr, "Raw", "patched"), IRON_BORROW_ON, false);
    expect(pr, find_method(pr, "Raw", "get"), IRON_BORROW_OFF, true);
    expect(pr, find_method(pr, "Plain", "get"), IRON_BORROW_ON, false);
}

/* ── Path rules ──────────────────────────────────────────────────────────── */

void test_path_rules_longest_prefix_wins(void) {
    iron_borrow_config_set_default(IRON_BORROW_STRICT);
    TEST_ASSERT_TRUE(iron_borrow_config_add_path("vendor/", IRON_BORROW_OFF));
    TEST_ASSERT_TRUE(iron_borrow_config_add_path("vendor/safe/", IRON_BORROW_ON));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STRICT, iron_borrow_mode_for_file("src/main.iron"));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_OFF, iron_borrow_mode_for_file("vendor/other/a.iron"));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_ON, iron_borrow_mode_for_file("vendor/safe/src/a.iron"));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_OFF, iron_borrow_mode_for_file("vendor/safer/a.iron"));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STRICT, iron_borrow_mode_for_file(NULL));
}

void test_path_rule_argument(void) {
    TEST_ASSERT_TRUE(iron_borrow_config_add_path_arg("vendor/a/=strict"));
    TEST_ASSERT_TRUE(iron_borrow_config_add_path_arg("vendor/k=v/=on"));
    TEST_ASSERT_FALSE(iron_borrow_config_add_path_arg("vendor/a/"));
    TEST_ASSERT_FALSE(iron_borrow_config_add_path_arg("vendor/a/=maybe"));
    TEST_ASSERT_FALSE(iron_borrow_config_add_path_arg("=on"));
    TEST_ASSERT_FALSE(iron_borrow_config_add_path_arg(NULL));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_STRICT, iron_borrow_mode_for_file("vendor/a/x.iron"));
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_ON, iron_borrow_mode_for_file("vendor/k=v/x.iron"));
}

void test_vendored_declaration_follows_its_path_rule_and_its_hint(void) {
    Iron_Program *pr = parse_file(MATRIX_SRC, "vendor/lib/src/lib.iron");
    iron_borrow_config_set_default(IRON_BORROW_ON);
    iron_borrow_config_add_path("vendor/", IRON_BORROW_OFF);
    expect(pr, find_func(pr, "plain"), IRON_BORROW_OFF, false);
    expect(pr, find_func(pr, "on"), IRON_BORROW_ON, false);
    expect(pr, find_func(pr, "off"), IRON_BORROW_OFF, true);
}

void test_standard_library_is_never_enforced(void) {
    iron_stdlib_origin_add("stdlib/list.iron");
    Iron_Program *pr = parse_file("func plain() {}\n", "stdlib/list.iron");
    iron_borrow_config_set_default(IRON_BORROW_STRICT);
    expect(pr, find_func(pr, "plain"), IRON_BORROW_OFF, false);
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_OFF, iron_borrow_mode_for_file("stdlib/list.iron"));
}

/* ── The whole matrix ────────────────────────────────────────────────────── */

/* Every combination of project default (the manifest key or the flag),
 * path rule, object hint and function hint, against the rule stated in the
 * manual: the function's hint, else its object's, decides; `noborrow`
 * vouches and switches enforcement off; `borrow` raises the mode of the
 * file to at least `on`; with no hint the file's mode stands, which is the
 * longest path rule that matches, else the default. */
void test_matrix_of_default_path_object_and_function_hints(void) {
    static const char *const HINT[] = { "", "//iron:borrow\n", "//iron:noborrow\n" };
    static const Iron_BorrowMode MODE[] = { IRON_BORROW_OFF, IRON_BORROW_ON, IRON_BORROW_STRICT };
    int checked = 0;
    for (int def = 0; def < 3; def++)
    for (int path = 0; path < 4; path++)        /* 0: no rule for the file */
    for (int oh = 0; oh < 3; oh++)
    for (int fh = 0; fh < 3; fh++) {
        char src[512];
        snprintf(src, sizeof(src),
                 "%sobject T {\n    val x: Int\n    %sfunc m() -> Int { return self.x }\n}\n"
                 "%sfunc f() {}\n", HINT[oh], HINT[fh], HINT[fh]);
        iron_borrow_config_reset();
        Iron_Program *pr = parse_file(src, "vendor/lib/a.iron");
        TEST_ASSERT_EQUAL_INT(0, diags.error_count);
        iron_borrow_config_set_default(MODE[def]);
        if (path > 0) TEST_ASSERT_TRUE(iron_borrow_config_add_path("vendor/", MODE[path - 1]));
        Iron_BorrowMode base = path > 0 ? MODE[path - 1] : MODE[def];
        for (int method = 0; method < 2; method++) {
            int hint = (method && fh == 0) ? oh : fh;
            Iron_BorrowMode want = hint == 2 ? IRON_BORROW_OFF
                                 : (hint == 1 && base == IRON_BORROW_OFF) ? IRON_BORROW_ON : base;
            Iron_BorrowEnforcement e = enforcement(
                pr, method ? find_method(pr, "T", "m") : find_func(pr, "f"));
            char what[96];
            snprintf(what, sizeof(what), "default %d path %d object %d function %d %s", def, path,
                     oh, fh, method ? "method" : "function");
            TEST_ASSERT_EQUAL_INT_MESSAGE(want, e.mode, what);
            TEST_ASSERT_EQUAL_INT_MESSAGE(hint == 2, e.vouched, what);
            checked++;
        }
    }
    TEST_ASSERT_EQUAL_INT(216, checked);
}

void test_reset_restores_the_default(void) {
    iron_borrow_config_set_default(IRON_BORROW_STRICT);
    iron_borrow_config_add_path("vendor/", IRON_BORROW_ON);
    iron_borrow_config_reset();
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_ON, iron_borrow_config_default());
    TEST_ASSERT_EQUAL_INT(IRON_BORROW_ON, iron_borrow_mode_for_file("vendor/a.iron"));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_mode_parse);
    RUN_TEST(test_hints_are_recorded);
    RUN_TEST(test_hints_combine_with_codegen_hints);
    RUN_TEST(test_both_hints_is_e0373_once);
    RUN_TEST(test_misplaced_hint_is_w0617);
    RUN_TEST(test_misspelled_hint_is_w0617);
    RUN_TEST(test_hint_on_patch_object_is_w0617);
    RUN_TEST(test_default_off);
    RUN_TEST(test_default_on);
    RUN_TEST(test_default_strict_keeps_hinted_function_strict);
    RUN_TEST(test_object_hint_is_the_default_for_its_methods);
    RUN_TEST(test_patch_method_does_not_take_the_object_hint);
    RUN_TEST(test_path_rules_longest_prefix_wins);
    RUN_TEST(test_path_rule_argument);
    RUN_TEST(test_vendored_declaration_follows_its_path_rule_and_its_hint);
    RUN_TEST(test_standard_library_is_never_enforced);
    RUN_TEST(test_matrix_of_default_path_object_and_function_hints);
    RUN_TEST(test_reset_restores_the_default);
    return UNITY_END();
}
