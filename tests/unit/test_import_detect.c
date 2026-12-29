/* test_import_detect.c: which `import` statements iron_detect_import sees.
 * It looks at the bytes first and lexes only a source that has the words, so
 * every way to write an import the lexer accepts must pass that first look. */
#include "unity.h"

#include "cli/iron_import_detect.h"
#include "util/arena.h"

void setUp(void) {}
void tearDown(void) {}

static bool detects(const char *source, const char *module) {
    Iron_Arena arena = iron_arena_create(4096);
    bool found = iron_detect_import(source, "t.iron", module, &arena);
    iron_arena_free(&arena);
    return found;
}

static void test_imports(void) {
    TEST_ASSERT_TRUE(detects("import io\n", "io"));
    TEST_ASSERT_TRUE(detects("import io", "io"));
    TEST_ASSERT_TRUE(detects("func main() {\n}\nimport \t io // files\n", "io"));
    TEST_ASSERT_TRUE(detects("import math\r\nimport io\r\n", "io"));
    TEST_ASSERT_TRUE(detects("\xEF\xBB\xBFimport io\n", "io"));
    TEST_ASSERT_TRUE(detects("import \xEF\xBB\xBF io\n", "io"));
    TEST_ASSERT_TRUE(detects("import io.files\n", "io"));
    TEST_ASSERT_TRUE(detects("// import math\nval s = \"import math\"\nimport math\n", "math"));
}

static void test_no_import(void) {
    TEST_ASSERT_FALSE(detects("", "io"));
    TEST_ASSERT_FALSE(detects("import", "io"));
    TEST_ASSERT_FALSE(detects("import math\n", "io"));
    TEST_ASSERT_FALSE(detects("import iota\nimport io_x\nimport io2\n", "io"));
    TEST_ASSERT_FALSE(detects("import\nio\n", "io"));
    TEST_ASSERT_FALSE(detects("// import io\n", "io"));
    TEST_ASSERT_FALSE(detects("val s = \"import io\"\n", "io"));
    TEST_ASSERT_FALSE(detects("val reimport io\n", "io"));
    TEST_ASSERT_FALSE(detects("importio\n", "io"));
    TEST_ASSERT_FALSE(detects(NULL, "io"));
    TEST_ASSERT_FALSE(detects("import io\n", NULL));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_imports);
    RUN_TEST(test_no_import);
    return UNITY_END();
}
