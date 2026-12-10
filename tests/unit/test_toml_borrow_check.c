/* test_toml_borrow_check.c — [package].borrow_check (#955) and
 * [package].elide_checks (#1133). */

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

void test_the_three_values(void) {
    expect_value("off");
    expect_value("on");
    expect_value("strict");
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

void test_key_outside_package_is_ignored(void) {
    IronProject *p = parse_manifest(
        "[package]\nname = \"x\"\nversion = \"0.1.0\"\n[web]\nborrow_check = \"bogus\"\n");
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_NULL(p->borrow_check);
    TEST_ASSERT_NULL(p->error);
    iron_toml_free(p);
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

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_absent_is_null);
    RUN_TEST(test_the_three_values);
    RUN_TEST(test_other_values_are_errors_with_the_line);
    RUN_TEST(test_key_outside_package_is_ignored);
    RUN_TEST(test_elide_checks_values);
    return UNITY_END();
}
