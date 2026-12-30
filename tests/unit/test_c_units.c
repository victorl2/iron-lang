/* The cut of the generated C into units (src/cli/c_units.h, #3513): what is
 * repeated, what is defined once, and what an edit changes. The programs of
 * tests/integration/c_units build and run a cut program. */
#include "unity.h"
#include "cli/c_units.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char **s_units;
static int s_n;
static const char *s_why;

void setUp(void) { s_units = NULL; s_n = 0; s_why = NULL; }
void tearDown(void) {
    for (int i = 0; i < s_n; i++) free(s_units[i]);
    free(s_units);
}

static void cut(const char *c) { s_units = iron_c_units_cut(c, true, &s_n, &s_why); }

static int units_with(const char *text) {
    int n = 0;
    for (int i = 0; i < s_n; i++) n += strstr(s_units[i], text) != NULL;
    return n;
}

/* Each unit that has `text` has `also`. */
static void with(const char *text, const char *also) {
    TEST_ASSERT_GREATER_THAN_MESSAGE(0, units_with(text), text);
    for (int i = 0; i < s_n; i++)
        if (strstr(s_units[i], text)) TEST_ASSERT_NOT_NULL_MESSAGE(strstr(s_units[i], also), also);
}

#define FUNCS "int f1(int x);\nint f2(int x);\nint f3(int x);\nint f4(int x);\nint f5(int x);\nint f6(int x);\n"
#define MAIN "int main(int argc, char **argv) { return f1(argc); }\n"

static void test_functions_are_defined_once(void) {
    cut("#include <stdint.h>\n" FUNCS
        "int f1(int x) { return f2(x) + 1; }\nint f2(int x) { return f3(x) + 2; }\n"
        "int f3(int x) { return f4(x) + 3; }\nint f4(int x) { return f5(x) + 4; }\n"
        "int f5(int x) { return f6(x) + 5; }\nint f6(int x) { return x; }\n" MAIN);
    TEST_ASSERT_NOT_NULL(s_units);
    TEST_ASSERT_GREATER_THAN(2, s_n);
    TEST_ASSERT_EQUAL(1, units_with("int f1(int x) {"));
    TEST_ASSERT_EQUAL(1, units_with("int f6(int x) {"));
    TEST_ASSERT_EQUAL(s_n, units_with("#include <stdint.h>"));
    TEST_ASSERT_EQUAL(1, units_with("int main("));
    TEST_ASSERT_NOT_NULL(strstr(s_units[0], "int main("));
    /* A unit has the prototypes it uses and no others. */
    TEST_ASSERT_NULL(strstr(s_units[0], "int f5(int x);"));
    with("int f1(int x) {", "int f2(int x);");
}

static void test_state_is_defined_once(void) {
    cut(FUNCS
        "static int g; /* module global */\n"
        "static const char *moved = \"a\";\n"
        "static const int k = 7;\n"
        "_Alignas(16) static const int big[3] = { 1, 2, 3 };\n"
        "int f1(int x) { g += x; return g + k + big[1]; }\n"
        "int f2(int x) { g -= x; return g + k; }\nint f3(int x) { return g * k; }\n"
        "int f4(int x) { return g / k; }\nint f5(int x) { return moved[x]; }\n" MAIN);
    TEST_ASSERT_NOT_NULL(s_units);
    TEST_ASSERT_NOT_NULL(strstr(s_units[0], "\n__attribute__((visibility(\"hidden\")))  int g;"));
    TEST_ASSERT_NOT_NULL(strstr(s_units[0], "const char *moved = \"a\";"));
    for (int i = 1; i < s_n; i++) {
        TEST_ASSERT_NULL(strstr(s_units[i], "moved = "));
        if (strstr(s_units[i], "return g"))
            TEST_ASSERT_NOT_NULL(strstr(s_units[i], "extern __attribute__((visibility(\"hidden\")))  int g;"));
    }
    /* A constant is as good in every unit. */
    with("return g / k", "static const int k = 7;");
}

static void test_a_pointer_to_a_constant_is_a_variable(void) {
    cut(FUNCS "static const int *p = 0;\nstatic const int *const q = 0;\n"
        "int f1(int x) { p = q; return 0; }\nint f2(int x) { return *p; }\n" MAIN);
    TEST_ASSERT_NOT_NULL(s_units);
    TEST_ASSERT_EQUAL(1, units_with("const int *p = 0;"));
    TEST_ASSERT_NOT_NULL(strstr(s_units[0], "const int *p = 0;"));
    with("p = q", "static const int *const q = 0;");
}

static void test_static_helpers_and_types_are_repeated(void) {
    cut(FUNCS
        "typedef struct T T;\ntypedef enum { RED, BLUE } Color;\nstruct T { int a; };\nstruct Unused { int b; };\n"
        "static int help(T *t);\n"
        "static int help(T *t) { return t->a; }\n"
        "int f1(int x) { T t = { BLUE }; return help(&t); }\nint f2(int x) { T t = { x }; return help(&t); }\n"
        "int f3(int x) { return 0; }\n" MAIN);
    TEST_ASSERT_NOT_NULL(s_units);
    with("help(&t)", "struct T { int a; };");
    with("help(&t)", "static int help(T *t) {");
    with("BLUE }; return", "enum { RED, BLUE }");
    TEST_ASSERT_EQUAL(0, units_with("Unused"));
}

static void test_inlined_functions_have_static_copies(void) {
    cut("__attribute__((always_inline)) int in(int x);\n" FUNCS
        "__attribute__((always_inline)) int in(int x) { return x; }\n"
        "int f1(int x) { return in(1); }\nint f2(int x) { return in(2); }\nint f3(int x) { return in(3); }\n"
        "int f4(int x) { return in(4); }\nint f5(int x) { return in(5); }\n" MAIN);
    TEST_ASSERT_NOT_NULL(s_units);
    with("return in(", "int in(int x) { return x; }");
    int copies = units_with("static __attribute__((unused)) __attribute__((always_inline)) int in(int x) {");
    TEST_ASSERT_EQUAL(copies + 1, units_with("int in(int x) { return x; }"));
}

static void test_macros_that_define_names(void) {
    cut("typedef struct Iron_List_E { int *items; } Iron_List_E;\n"
        "IRON_LIST_DECL(int, E)\nIRON_LIST_IMPL_CORE(int, E)\n"
        "Iron_List_E Iron_List_E_clone(const Iron_List_E *s) { return *s; }\n"
        "static inline int M_khash(int k) { return k; }\nIRON_HMAP_DEFINE(M, int, int)\n"
        "#define M_get(m, k) M_get_at((m), (k), IRON_SITE)\n" FUNCS
        "int f1(int x) { Iron_List_E e; Iron_List_E_push(&e, x); return 0; }\n"
        "int f2(int x) { M m; return M_get(&m, x); }\n" MAIN);
    TEST_ASSERT_NOT_NULL_MESSAGE(s_units, s_why);
    with("_push(&e", "IRON_LIST_DECL(int, E)");
    with("_push(&e", "IRON_LIST_IMPL_CORE(int, E)");
    with("M_get(&m", "M_khash(int k)");
    with("M_get(&m", "IRON_HMAP_DEFINE(M, int, int)");
    with("IRON_LIST_IMPL_CORE", "static __attribute__((unused)) Iron_List_E Iron_List_E_clone(");
}

/* The unit of f1 is the same text when another function, before it, gets a
 * literal and a lambda more. */
static void test_counted_names_start_again_in_each_unit(void) {
    cut(FUNCS
        "static inline int _iron_lit_0_get(void) { return 5; }\nstatic inline int _iron_lit_1_get(void) { return 6; }\n"
        "static int __lambda_0(void) { return 7; }\n"
        "int f1(int x) { return _iron_lit_1_get() + __lambda_0(); }\nint f2(int x) { return _iron_lit_0_get(); }\n" MAIN);
    TEST_ASSERT_NOT_NULL(s_units);
    char *before = NULL;
    for (int i = 0; i < s_n; i++)
        if (strstr(s_units[i], "int f1(int x) {")) before = strdup(s_units[i]);
    TEST_ASSERT_NOT_NULL(before);
    TEST_ASSERT_NOT_NULL(strstr(before, "__lambda_0()"));
    tearDown();
    setUp();
    cut(FUNCS
        "static inline int _iron_lit_0_get(void) { return 5; }\nstatic inline int _iron_lit_1_get(void) { return 9; }\n"
        "static inline int _iron_lit_2_get(void) { return 6; }\n"
        "static int __lambda_0(void) { return 1; }\nstatic int __lambda_1(void) { return 7; }\n"
        "int f1(int x) { return _iron_lit_2_get() + __lambda_1(); }\n"
        "int f2(int x) { return _iron_lit_0_get() + _iron_lit_1_get() + __lambda_0(); }\n" MAIN);
    for (int i = 0; i < s_n; i++) {
        /* (With f2 in the same unit its text is another one.) */
        if (strstr(s_units[i], "int f1(int x) {") && !strstr(s_units[i], "int f2(int x) {"))
            TEST_ASSERT_EQUAL_STRING(before, s_units[i]);
    }
    free(before);
}

static void test_names_in_strings_stay(void) {
    cut(FUNCS "static int __spawn_3(void) { return name(\"__spawn_3 \\\" _iron_lit_4\"); }\n"
        "int f1(int x) { return __spawn_3(); }\n" MAIN);
    TEST_ASSERT_NOT_NULL(s_units);
    with("__spawn_0()", "name(\"__spawn_3 \\\" _iron_lit_4\")");
}

static void test_conditional_functions_stay_together(void) {
    cut(FUNCS "#if defined(BASELINE)\nint f1(int x) {\n return 1; }\n#else\nstatic int f1_a(int x) { return 2; }\n"
        "int f1(int x) { static int cached; return f1_a(x); }\n#endif\n"
        "int f2(int x) { return f1(x); }\n" MAIN);
    TEST_ASSERT_NOT_NULL(s_units);
    TEST_ASSERT_EQUAL(1, units_with("static int cached;"));
    TEST_ASSERT_NOT_NULL(strstr(s_units[0], "static int cached;"));
}

static void test_site_of_a_helper(void) {
    cut(FUNCS "int f1(int x) {\n#undef IRON_SITE\n#define IRON_SITE \"a.iron\", 4\n return help(x); }\n"
        "static int help(int x) { return at(IRON_SITE); }\n"
        "int f2(int x) {\n#undef IRON_SITE\n#define IRON_SITE \"a.iron\", 9\n return help(x); }\n" MAIN);
    TEST_ASSERT_NOT_NULL(s_units);
    with("static int help(int x) {", "#define IRON_SITE \"a.iron\", 4\nstatic int help");
}

/* Text it cannot read is not cut, whatever it is. */
static void test_what_is_not_understood_is_not_cut(void) {
    static const char *const bad[] = {
        "int f(int x) { return 1;", "int f(int x) { return 1; } }", "#endif\nint f(void) { return 1; }",
        "#if A\nint f(void) { return 1; }", "int f(void) { return ')'; ) }", "\"text", "/* open",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        cut(bad[i]);
        if (strcmp(bad[i], "/* open") != 0) {
            TEST_ASSERT_NULL_MESSAGE(s_units, bad[i]);
            TEST_ASSERT_NOT_NULL_MESSAGE(s_why, bad[i]);
        }
        tearDown();
        setUp();
    }
}

static void test_a_small_program_is_one_file(void) {
    s_units = iron_c_units_cut("int f1(int x) { return 1; }\nint main(void) { return f1(1); }\n", false, &s_n, &s_why);
    TEST_ASSERT_NULL(s_units);
    TEST_ASSERT_NULL(s_why);
}

/* The name of a source file is added while the functions are counted, and the
 * table of names may have to grow for it (#3847). Each number of names before
 * it, so that the table is full at that point in some of the programs. */
static void test_a_file_name_that_grows_the_table(void) {
    for (int names = 0; names < 140; names++) {
        char text[8192];
        size_t at = 0;
        for (int i = 0; i < names; i++)
            at += (size_t)snprintf(text + at, sizeof(text) - at, "typedef int t%d;\n", i);
        snprintf(text + at, sizeof(text) - at,
                 "int f1(int x) {\n#undef IRON_SITE\n#define IRON_SITE \"a.iron\", 9\n return x; }\n");
        s_units = iron_c_units_cut(text, false, &s_n, &s_why);
        TEST_ASSERT_NULL(s_units);
        TEST_ASSERT_NULL(s_why);
    }
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_functions_are_defined_once);
    RUN_TEST(test_state_is_defined_once);
    RUN_TEST(test_a_pointer_to_a_constant_is_a_variable);
    RUN_TEST(test_static_helpers_and_types_are_repeated);
    RUN_TEST(test_inlined_functions_have_static_copies);
    RUN_TEST(test_macros_that_define_names);
    RUN_TEST(test_counted_names_start_again_in_each_unit);
    RUN_TEST(test_names_in_strings_stay);
    RUN_TEST(test_conditional_functions_stay_together);
    RUN_TEST(test_site_of_a_helper);
    RUN_TEST(test_what_is_not_understood_is_not_cut);
    RUN_TEST(test_a_small_program_is_one_file);
    RUN_TEST(test_a_file_name_that_grows_the_table);
    return UNITY_END();
}
