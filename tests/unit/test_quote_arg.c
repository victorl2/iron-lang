/* test_quote_arg.c: iron_toolchain_quote_arg (toolchain.h), the quoting
 * iron_toolchain_run applies on Windows before _spawnvp joins the
 * arguments with spaces. The expected strings follow the rules by which
 * the Microsoft C runtime splits a command line into argv: an argument
 * with a space reached lld-link as several (a library directory under
 * "C:\Program Files (x86)", a temporary directory with a space). */
#include "unity.h"
#include "cli/toolchain.h"

#include <stdlib.h>

void setUp(void) {}
void tearDown(void) {}

static void quoted(const char *arg, const char *expected) {
    char *q = iron_toolchain_quote_arg(arg);
    TEST_ASSERT_NOT_NULL(q);
    TEST_ASSERT_EQUAL_STRING(expected, q);
    free(q);
}

void test_plain_arguments_are_unchanged(void) {
    quoted("-nologo", "-nologo");
    quoted("C:\\tools\\lld-link.exe", "C:\\tools\\lld-link.exe");
    quoted("-out:a.exe", "-out:a.exe");
    quoted("dir\\", "dir\\");
}

void test_spaces_and_tabs_are_quoted(void) {
    quoted("-libpath:C:\\Program Files (x86)\\Windows Kits\\10\\lib",
           "\"-libpath:C:\\Program Files (x86)\\Windows Kits\\10\\lib\"");
    quoted("a\tb", "\"a\tb\"");
    quoted("", "\"\"");
}

void test_trailing_backslashes_are_doubled_inside_quotes(void) {
    quoted("C:\\my dir\\", "\"C:\\my dir\\\\\"");
    quoted("C:\\my dir\\\\", "\"C:\\my dir\\\\\\\\\"");
}

void test_quotes_are_escaped(void) {
    quoted("say \"hi\"", "\"say \\\"hi\\\"\"");
    quoted("a\\\"b", "\"a\\\\\\\"b\"");
    quoted("a\\b c", "\"a\\b c\"");
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_plain_arguments_are_unchanged);
    RUN_TEST(test_spaces_and_tabs_are_quoted);
    RUN_TEST(test_trailing_backslashes_are_doubled_inside_quotes);
    RUN_TEST(test_quotes_are_escaped);
    return UNITY_END();
}
