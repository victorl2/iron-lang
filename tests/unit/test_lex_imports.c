/* iron_lex_imports finds the imports that the tokens of iron_lex_all have, and
 * honors the same file markers (#3675).
 *
 *     test_lex_imports [FILE...]    also compares the two over each file */
#include "unity.h"
#include "diagnostics/diagnostics.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "stb_ds.h"
#include "util/arena.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

/* The names, each with a line break after it, then the file markers honored:
 * from the tokens, or without them. */
static void found(const char *src, uint32_t user_line, bool tokens, char **out) {
    Iron_Arena arena = iron_arena_create(8192);
    Iron_DiagList diags = iron_diaglist_create();
    iron_stdlib_origin_reset();
    Iron_Lexer l = iron_lexer_create(src, "all.iron", &arena, &diags);
    if (user_line > 0) iron_lexer_set_user_start_line(&l, user_line);
    const char **names = NULL;
    if (tokens) {
        Iron_Token *t = iron_lex_all(&l);
        for (ptrdiff_t i = 0; i + 1 < arrlen(t); i++)
            if (t[i].kind == IRON_TOK_IMPORT && t[i + 1].kind == IRON_TOK_IDENTIFIER)
                arrput(names, t[i + 1].value);
        arrfree(t);
    } else {
        names = iron_lex_imports(&l);
    }
    for (ptrdiff_t i = 0; i < arrlen(names); i++) {
        size_t n = strlen(names[i]);
        memcpy(arraddnptr(*out, n), names[i], n);
        arrput(*out, '\n');
    }
    for (int i = 0; iron_source_marker_get(i); i++) {
        const char *m = iron_source_marker_get(i);
        arrput(*out, '@');
        memcpy(arraddnptr(*out, strlen(m)), m, strlen(m));
    }
    arrput(*out, '\0');
    arrfree(names);
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

static size_t compare(const char *src, uint32_t user_line) {
    char *want = NULL, *got = NULL;
    found(src, user_line, true, &want);
    found(src, user_line, false, &got);
    if (strcmp(want, got) != 0) {
        fprintf(stderr, "--- source\n%s\n--- tokens\n%s\n--- without\n%s\n", src, want, got);
        TEST_FAIL_MESSAGE("the imports differ");
    }
    size_t n = strlen(want);
    arrfree(want);
    arrfree(got);
    return n;
}

static void expect(const char *src, const char *names) {
    char *got = NULL;
    found(src, 0, false, &got);
    TEST_ASSERT_EQUAL_STRING(names, got);
    arrfree(got);
    (void)compare(src, 0);
}

static void test_imports(void) {
    expect("import io\nimport math\nfunc main() {}\n", "io\nmath\n");
    expect("  import\tio -- import net\n", "io\n");
    expect("\xEF\xBB\xBFimport io\r\n", "io\n");
    expect("import import io\n", "io\n");
    expect("import\nio\n", "");
    expect("import _\nimport val\nimport 3\nimport", "");
    expect("important io\nreimport io\n_import io\nimport2 io\n", "");
}

static void test_not_imports(void) {
    expect("-- import io\n// import io\n/// import io\n", "");
    expect("val s = \"import io\"\nval t = \"\"\"\nimport io\n\"\"\"\nimport net\n", "net\n");
    expect("val s = \"a \\\" import io\"\nval t = \"{f(\"import io\")} import io\"\nimport net\n", "net\n");
    expect("val s = \"open\nimport io\n", "io\n");
    expect("val a = 1-import io\n", "io\n");
}

/* Any text at all: pieces with a meaning to the lexer, in any order. */
static void test_random(void) {
    static const char *const pieces[] = {
        "import", "import ", "import io", " ", " ", "\n", "\n", "\t", "\r\n", "io", "net", "x", "_", "val ",
        "\"", "\"", "\"\"\"", "\"\"", "{", "}", "{x", "\\", "\\\"", "\\{", "\\n", "\\u{41}", "r\"", "-", "--",
        "->", "/", "//", "///", "//json:", "0", "1", "12", "0x", "0b1", "1.", ".5", "1e", "1e-", "1_0", "..",
        ".", "<", "<<=", ">", "=", "&", "&&", "|", "!", "?", "@", "#", "'", "`", "$", "(", ")", ";", "\xEF\xBB\xBF",
        "\xC3\xA9", "\xFF", "\x80", "\x01", "\n// @file: \"src/a.iron\" @line: 1 @lines: 1\n",
        "\n-- @file: \"src/b.iron\" @line: 1 @lines: 2\n", "\n-- @file: \"src/c.iron\" @line: 1 @packed\n",
        "\n-- @file: \"src/d.iron\" @line: 1\n", "// @file: e.iron\n", "\nimport io\n", "\nimport net -- x\n",
    };
    uint64_t r = 0x9E3779B97F4A7C15u;
    size_t some = 0;
    char *src = NULL;
    for (int round = 0; round < 60000; round++) {
        arrsetlen(src, 0);
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        for (int n = 1 + (int)(r % 24); n > 0; n--) {
            r ^= r << 13; r ^= r >> 7; r ^= r << 17;
            const char *p = pieces[(r >> 20) % (sizeof(pieces) / sizeof(pieces[0]))];
            memcpy(arraddnptr(src, strlen(p)), p, strlen(p));
        }
        arrput(src, '\0');
        iron_file_markers_set_test_mode((r >> 50) % 4 == 0);
        some += compare(src, (uint32_t)(r >> 40) % 12) > 0;
    }
    iron_file_markers_set_test_mode(false);
    arrfree(src);
    TEST_ASSERT_GREATER_THAN(10000, some);
}

static int    g_file_count;
static char **g_files;

static void test_files(void) {
    for (int i = 0; i < g_file_count; i++) {
        FILE *f = (fopen)(g_files[i], "rb");
        TEST_ASSERT_NOT_NULL_MESSAGE(f, g_files[i]);
        char *text = NULL;
        for (int c; (c = fgetc(f)) != EOF && c != 0;) arrput(text, (char)c);
        arrput(text, '\0');
        fclose(f);
        (void)compare(text, 0);
        arrfree(text);
    }
    printf("%d files\n", g_file_count);
}

int main(int argc, char **argv) {
    g_file_count = argc - 1;
    g_files = argv + 1;
    UNITY_BEGIN();
    RUN_TEST(test_imports);
    RUN_TEST(test_not_imports);
    RUN_TEST(test_random);
    RUN_TEST(test_files);
    return UNITY_END();
}
