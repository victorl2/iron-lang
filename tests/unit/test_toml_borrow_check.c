/* test_toml_borrow_check.c — [package].borrow_check (#955),
 * [package].elide_checks (#1133), and names iron.toml does not have
 * (#3265). */

#include "unity.h"
#include "cli/toml.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "support/posix_test.h"

static char g_tmp_path[128];

static IronProject *parse_manifest(const char *contents) {
    snprintf(g_tmp_path, sizeof(g_tmp_path), IRON_TEST_TMP "/iron_test_toml_borrow_XXXXXX");
    int fd = mkstemp(g_tmp_path);
    TEST_ASSERT_NOT_EQUAL_MESSAGE(-1, fd, "mkstemp failed");
    ssize_t written = write(fd, contents, strlen(contents));
    (void)written;
    close(fd);
    return iron_toml_parse(g_tmp_path);
}

void setUp(void)    { g_tmp_path[0] = '\0'; }
void tearDown(void) { if (g_tmp_path[0]) unlink(g_tmp_path); }

void test_absent_is_null(void) {
    IronProject *p = parse_manifest("[package]\nname = \"x\"\nversion = \"0.1.0\"\n");
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_NULL(p->borrow_check);
    TEST_ASSERT_NULL(p->error);
    iron_toml_free(p);
}

static void expect_value(const char *value) {
    char src[256];
    snprintf(src, sizeof(src),
             "[package]\nname = \"x\"\nversion = \"0.1.0\"\nborrow_check = \"%s\"\n", value);
    IronProject *p = parse_manifest(src);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_NULL(p->error);
    TEST_ASSERT_EQUAL_STRING(value, p->borrow_check);
    iron_toml_free(p);
    unlink(g_tmp_path);
}

void test_the_four_values(void) {
    expect_value("off");
    expect_value("on");
    expect_value("strict");
    expect_value("changed");
}

static void expect_error(const char *line) {
    char src[256];
    snprintf(src, sizeof(src), "[package]\nname = \"x\"\nversion = \"0.1.0\"\n%s\n", line);
    IronProject *p = parse_manifest(src);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_NOT_NULL_MESSAGE(p->error, line);
    TEST_ASSERT_NOT_NULL(strstr(p->error, "line 4"));
    TEST_ASSERT_NOT_NULL(strstr(p->error, "borrow_check"));
    TEST_ASSERT_NOT_NULL(strstr(p->error, "E0373"));
    iron_toml_free(p);
    unlink(g_tmp_path);
}

void test_other_values_are_errors_with_the_line(void) {
    expect_error("borrow_check = \"yes\"");
    expect_error("borrow_check = \"\"");
    expect_error("borrow_check = \"Strict\"");
}

void test_key_outside_package_is_an_error(void) {
    IronProject *p = parse_manifest(
        "[package]\nname = \"x\"\nversion = \"0.1.0\"\n[web]\nborrow_check = \"bogus\"\n");
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_NULL(p->borrow_check);
    TEST_ASSERT_EQUAL_STRING("line 5: key 'borrow_check' belongs under [package], not [web]",
                             p->error);
    iron_toml_free(p);
}

/* A table or a key nobody reads (#3265): the first one, with its line. */
void test_unknown_names_are_errors(void) {
    static const char *const cases[][2] = {
        { "[package]\nname = \"x\"\ncpas = \"none\"\n",
          "line 3: unknown [package] key 'cpas'; did you mean 'caps'?" },
        { "[project]\nborow_check = \"on\"\n",
          "line 2: unknown [package] key 'borow_check'; did you mean 'borrow_check'?" },
        { "[package]\nwarnings_as_error = \"on\"\n",
          "line 2: unknown [package] key 'warnings_as_error'; did you mean 'warnings_as_errors'?" },
        { "[package]\nlicense = \"MIT\"\nother = 1\n",
          "line 2: unknown [package] key 'license'" },
        { "[package]\nname = \"x\"\n\n[capz]\nx = \"y\"\n", "line 4: unknown table 'capz'" },
        { "[pakcage]\ncaps = \"none\"\n", "line 1: unknown table 'pakcage'; did you mean 'package'?" },
        { "[package\ncaps = \"none\"\n", "line 1: a table name without its ']': '[package'" },
        { "caps = \"none\"\n[package]\n",
          "line 1: key 'caps' stands before any table: it belongs under [package]" },
        { "x = 1\n[package]\n", "line 1: key 'x' stands before any table" },
        { "[package]\ncaps \"none\"\n", "line 2: expected 'key = value', found 'caps \"none\"'" },
        { "[build]\ntarget_cp = \"x\"\n",
          "line 2: unknown [build] key 'target_cp'; did you mean 'target_cpu'?" },
        { "[package]\n[fmt]\ncaps = \"none\"\n",
          "line 3: key 'caps' belongs under [package], not [fmt]" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        IronProject *p = parse_manifest(cases[i][0]);
        TEST_ASSERT_NOT_NULL(p);
        TEST_ASSERT_EQUAL_STRING(cases[i][1], p->error);
        iron_toml_free(p);
        unlink(g_tmp_path);
    }
}

/* Every table and key iron reads, in one manifest. */
void test_known_names_are_accepted(void) {
    IronProject *p = parse_manifest(
        "# a comment\n[package]\nname = \"x\"\nversion = \"0.1.0\"\nentry = \"src/main.iron\"\n"
        "type = \"bin\"\ndescription = \"a = b [c]\"\niron = \">= 1.0.0\"\ncaps = \"io\"\n"
        "borrow_check = \"on\"\nelide_checks = \"off\"\nwarnings_as_errors = \"on\"\n"
        "[build]\ntarget_cpu = \"native\"\nsimd = \"off\"\n[borrow]\ncontracts = \"files\"\n"
        "[ml]\nbackend = \"cpu\"\n[fmt]\nline_width = 90\nnewer = 1\n"
        "[web]\ntitle = \"t\"\nassets = [\"a.png\"]\n");
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_NULL(p->error);
    TEST_ASSERT_EQUAL_STRING("io", p->caps);
    TEST_ASSERT_EQUAL_INT(90, p->fmt.line_width);
    iron_toml_free(p);
}

/* warnings_as_errors (#2078): "off" or "on", nothing else; absent is off. */
void test_warnings_as_errors_values(void) {
    IronProject *p = parse_manifest("[package]\nname = \"x\"\nversion = \"0.1.0\"\n");
    TEST_ASSERT_NULL(p->warnings_as_errors);
    iron_toml_free(p);
    unlink(g_tmp_path);
    static const char *const ok[] = { "off", "on" };
    for (int i = 0; i < 2; i++) {
        char src[256];
        snprintf(src, sizeof(src),
                 "[package]\nname = \"x\"\nversion = \"0.1.0\"\nwarnings_as_errors = \"%s\"\n", ok[i]);
        p = parse_manifest(src);
        TEST_ASSERT_NULL(p->error);
        TEST_ASSERT_EQUAL_STRING(ok[i], p->warnings_as_errors);
        iron_toml_free(p);
        unlink(g_tmp_path);
    }
    static const char *const bad[] = { "\"yes\"", "\"\"", "\"On\"", "true", "1" };
    for (int i = 0; i < 5; i++) {
        char src[256];
        snprintf(src, sizeof(src),
                 "[package]\nname = \"x\"\nversion = \"0.1.0\"\nwarnings_as_errors = %s\n", bad[i]);
        p = parse_manifest(src);
        TEST_ASSERT_NOT_NULL_MESSAGE(p->error, bad[i]);
        TEST_ASSERT_NOT_NULL(strstr(p->error, "line 4"));
        TEST_ASSERT_NOT_NULL(strstr(p->error, "warnings_as_errors must be \"off\" or \"on\""));
        iron_toml_free(p);
        unlink(g_tmp_path);
    }
}

/* [build] check_overflow (#3613): "off" or "on", nothing else; absent
 * leaves it to the kind of build. */
void test_check_overflow_values(void) {
    IronProject *p = parse_manifest("[package]\nname = \"x\"\nversion = \"0.1.0\"\n[build]\n");
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_NULL(p->error);
    TEST_ASSERT_NULL(p->check_overflow);
    iron_toml_free(p);
    unlink(g_tmp_path);
    const char *ok[] = { "off", "on" };
    for (int i = 0; i < 2; i++) {
        char text[256];
        snprintf(text, sizeof(text),
                 "[package]\nname = \"x\"\nversion = \"0.1.0\"\n[build]\ncheck_overflow = \"%s\"\n", ok[i]);
        p = parse_manifest(text);
        TEST_ASSERT_NOT_NULL(p);
        TEST_ASSERT_NULL(p->error);
        TEST_ASSERT_EQUAL_STRING(ok[i], p->check_overflow);
        iron_toml_free(p);
        unlink(g_tmp_path);
    }
    const char *bad[] = { "yes", "true", "ON", "" };
    for (int i = 0; i < 4; i++) {
        char text[256];
        snprintf(text, sizeof(text),
                 "[package]\nname = \"x\"\nversion = \"0.1.0\"\n[build]\ncheck_overflow = \"%s\"\n", bad[i]);
        p = parse_manifest(text);
        TEST_ASSERT_NOT_NULL(p);
        TEST_ASSERT_NOT_NULL(p->error);
        TEST_ASSERT_NOT_NULL(strstr(p->error, "check_overflow must be \"off\" or \"on\""));
        iron_toml_free(p);
        unlink(g_tmp_path);
    }
}

/* elide_checks: "off" or "on", nothing else; absent is off. */
void test_elide_checks_values(void) {
    IronProject *p = parse_manifest("[package]\nname = \"x\"\nversion = \"0.1.0\"\n");
    TEST_ASSERT_NULL(p->elide_checks);
    iron_toml_free(p);
    unlink(g_tmp_path);
    static const char *const ok[] = { "off", "on" };
    for (int i = 0; i < 2; i++) {
        char src[256];
        snprintf(src, sizeof(src),
                 "[package]\nname = \"x\"\nversion = \"0.1.0\"\nelide_checks = \"%s\"\n", ok[i]);
        p = parse_manifest(src);
        TEST_ASSERT_NULL(p->error);
        TEST_ASSERT_EQUAL_STRING(ok[i], p->elide_checks);
        iron_toml_free(p);
        unlink(g_tmp_path);
    }
    static const char *const bad[] = { "yes", "", "On", "strict" };
    for (int i = 0; i < 4; i++) {
        char src[256];
        snprintf(src, sizeof(src),
                 "[package]\nname = \"x\"\nversion = \"0.1.0\"\nelide_checks = \"%s\"\n", bad[i]);
        p = parse_manifest(src);
        TEST_ASSERT_NOT_NULL_MESSAGE(p->error, bad[i]);
        TEST_ASSERT_NOT_NULL(strstr(p->error, "line 4"));
        TEST_ASSERT_NOT_NULL(strstr(p->error, "elide_checks must be \"off\" or \"on\""));
        iron_toml_free(p);
        unlink(g_tmp_path);
    }
}

/* [borrow]: reasons on vouches and the ratchet (#1128). */
void test_the_borrow_table(void) {
    IronProject *p = parse_manifest("[package]\nname = \"x\"\nversion = \"0.1.0\"\n");
    TEST_ASSERT_NULL(p->borrow_vouch_reasons);
    TEST_ASSERT_EQUAL_INT(-1, (int)p->borrow_min_verified);
    TEST_ASSERT_EQUAL_INT(-1, (int)p->borrow_min_fully_verified);
    iron_toml_free(p);
    unlink(g_tmp_path);
    p = parse_manifest("[package]\nname = \"x\"\nversion = \"0.1.0\"\n[borrow]\n"
                       "vouch_reasons = true\nmin_verified = 12\nmin_fully_verified = 0\n");
    TEST_ASSERT_NULL(p->error);
    TEST_ASSERT_EQUAL_STRING("required", p->borrow_vouch_reasons);
    TEST_ASSERT_EQUAL_INT(12, (int)p->borrow_min_verified);
    TEST_ASSERT_EQUAL_INT(0, (int)p->borrow_min_fully_verified);
    iron_toml_free(p);
    unlink(g_tmp_path);
    p = parse_manifest("[package]\nname = \"x\"\nversion = \"0.1.0\"\n[borrow]\n"
                       "vouch_reasons = \"issue\"\n");
    TEST_ASSERT_EQUAL_STRING("issue", p->borrow_vouch_reasons);
    iron_toml_free(p);
    unlink(g_tmp_path);
    p = parse_manifest("[package]\nname = \"x\"\nversion = \"0.1.0\"\n[borrow]\n"
                       "vouch_reasons = false\n");
    TEST_ASSERT_NULL(p->error);
    TEST_ASSERT_NULL(p->borrow_vouch_reasons);
    iron_toml_free(p);
    unlink(g_tmp_path);
    static const char *const bad[] = { "vouch_reasons = 1", "min_verified = -1",
                                       "min_verified = 3x", "min_fully_verified = \"\"" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char src[256];
        snprintf(src, sizeof(src), "[package]\nname = \"x\"\nversion = \"0.1.0\"\n[borrow]\n%s\n",
                 bad[i]);
        p = parse_manifest(src);
        TEST_ASSERT_NOT_NULL_MESSAGE(p->error, bad[i]);
        TEST_ASSERT_NOT_NULL(strstr(p->error, "line 5"));
        iron_toml_free(p);
        unlink(g_tmp_path);
    }
}

/* [vendor.NAME]: the program's limit on a vendored library (#3275). */
void test_the_vendor_tables(void) {
    IronProject *p = parse_manifest("[package]\nname = \"x\"\nversion = \"0.1.0\"\n");
    TEST_ASSERT_EQUAL_INT(0, p->vendor_count);
    iron_toml_free(p);
    unlink(g_tmp_path);
    p = parse_manifest("[package]\nname = \"x\"\nversion = \"0.1.0\"\n[vendor.csv]\n"
                       "caps = \"none\"\n[vendor.\"my.lib\"]\ncaps = \"io net\"\n");
    TEST_ASSERT_NULL(p->error);
    TEST_ASSERT_EQUAL_INT(2, p->vendor_count);
    TEST_ASSERT_EQUAL_STRING("csv", p->vendor[0].name);
    TEST_ASSERT_EQUAL_STRING("none", p->vendor[0].caps);
    TEST_ASSERT_EQUAL_INT(4, p->vendor[0].line);
    TEST_ASSERT_EQUAL_STRING("my.lib", p->vendor[1].name);
    TEST_ASSERT_EQUAL_STRING("io net", p->vendor[1].caps);
    TEST_ASSERT_NULL(p->caps); /* not the package's */
    iron_toml_free(p);
    unlink(g_tmp_path);
    static const char *const bad[] = {
        "[vendor]\ncaps = \"none\"", "[vendor.]\ncaps = \"none\"",
        "[vendor.a/b]\ncaps = \"none\"", "[vendor.\"..\"]\ncaps = \"none\"",
        "[vendor.\"a]\ncaps = \"none\"", "[vendor.a.b]\ncaps = \"none\"",
        "[vendor.a]", "[vendor.a]\ncaps = \"disk\"", "[vendor.a]\ncaps = \"\"",
        "[vendor.a]\ncaps = \"io\"\ncaps = \"all\"", "[vendor.a]\nversion = \"1\"",
        "[vendor.a]\ncaps = \"io\"\n[vendor.a]\ncaps = \"all\"",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char src[256];
        snprintf(src, sizeof(src), "[package]\nname = \"x\"\nversion = \"0.1.0\"\n%s\n", bad[i]);
        p = parse_manifest(src);
        TEST_ASSERT_NOT_NULL_MESSAGE(p->error, bad[i]);
        iron_toml_free(p);
        unlink(g_tmp_path);
    }
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_absent_is_null);
    RUN_TEST(test_the_four_values);
    RUN_TEST(test_the_borrow_table);
    RUN_TEST(test_other_values_are_errors_with_the_line);
    RUN_TEST(test_key_outside_package_is_an_error);
    RUN_TEST(test_unknown_names_are_errors);
    RUN_TEST(test_known_names_are_accepted);
    RUN_TEST(test_check_overflow_values);
    RUN_TEST(test_the_vendor_tables);
    RUN_TEST(test_elide_checks_values);
    RUN_TEST(test_warnings_as_errors_values);
    return UNITY_END();
}
