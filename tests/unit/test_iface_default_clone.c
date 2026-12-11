/* Interface default bodies are copied into each implementor as a clone of
 * the default's AST (#1385), not printed and reparsed: each copy is its own
 * tree, its receiver is the implementor, and diagnostics in a copy point at
 * the default as written. */
#include "unity.h"
#include "analyzer/analyzer.h"
#include "diagnostics/diagnostics.h"
#include "lexer/lexer.h"
#include "parser/parser.h"
#include "parser/printer.h"
#include "util/arena.h"
#include "stb_ds.h"

#include <string.h>

static Iron_Arena    arena;
static Iron_DiagList diags;

void setUp(void) {
    arena = iron_arena_create(131072);
    diags = iron_diaglist_create();
}

void tearDown(void) {
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

static Iron_Program *analyze(const char *src) {
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), "test.iron",
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags,
                                               NULL, 0);
    return r.program;
}

static Iron_Program *parse(const char *src) {
    Iron_Lexer l = iron_lexer_create(src, "test.iron", &arena, &diags);
    Iron_Token *tokens = iron_lex_all(&l);
    int count = (int)arrlen(tokens);
    Iron_Parser p = iron_parser_create(tokens, count, src, "test.iron", &arena, &diags);
    Iron_Node *root = iron_parse(&p);
    arrfree(tokens);
    TEST_ASSERT_NOT_NULL(root);
    TEST_ASSERT_EQUAL_INT(IRON_NODE_PROGRAM, root->kind);
    return (Iron_Program *)root;
}

static Iron_MethodDecl *method_of(Iron_Program *prog, const char *type, const char *name) {
    for (int i = 0; i < prog->decl_count; i++) {
        Iron_Node *d = prog->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *m = (Iron_MethodDecl *)d;
        if (m->type_name && m->method_name && strcmp(m->type_name, type) == 0 &&
            strcmp(m->method_name, name) == 0)
            return m;
    }
    return NULL;
}

static const char *SHAPES =
    "interface Shape {\n"
    "    readonly func area() -> Int\n"
    "    readonly func twice() -> Int {\n"
    "        val xs = [self.area(), self.area()]\n"
    "        var total = 0\n"
    "        for x in xs {\n"
    "            total += x\n"
    "        }\n"
    "        return total\n"
    "    }\n"
    "    func reset() {\n"
    "    }\n"
    "}\n"
    "object Sq impl Shape {\n"
    "    val s: Int\n"
    "    readonly func area() -> Int { return self.s * self.s }\n"
    "}\n"
    "object Dot impl Shape {\n"
    "    readonly func area() -> Int { return 0 }\n"
    "    func reset() {\n"
    "    }\n"
    "}\n"
    "func main() {\n"
    "    val s: Shape = Sq(3)\n"
    "    println(\"{s.twice()}\")\n"
    "}\n";

/* Each implementor gets its own copy, with itself as the receiver; one that
 * defines the method keeps its own. */
void test_each_implementor_gets_its_own_copy(void) {
    Iron_Program *prog = analyze(SHAPES);
    TEST_ASSERT_NOT_NULL(prog);
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    Iron_MethodDecl *sq = method_of(prog, "Sq", "twice");
    Iron_MethodDecl *dot = method_of(prog, "Dot", "twice");
    TEST_ASSERT_NOT_NULL(sq);
    TEST_ASSERT_NOT_NULL(dot);
    TEST_ASSERT_TRUE(sq->is_iface_default && dot->is_iface_default);
    TEST_ASSERT_TRUE(sq->is_patch_member && sq->is_receiver_form && sq->is_readonly);
    TEST_ASSERT_TRUE(sq->body != dot->body);
    TEST_ASSERT_TRUE(((Iron_Block *)sq->body)->stmts != ((Iron_Block *)dot->body)->stmts);
    TEST_ASSERT_TRUE(((Iron_Block *)sq->body)->stmts[0] != ((Iron_Block *)dot->body)->stmts[0]);
    TEST_ASSERT_EQUAL_INT(1, sq->param_count);
    Iron_Param *self = (Iron_Param *)sq->params[0];
    TEST_ASSERT_EQUAL_STRING("self", self->name);
    TEST_ASSERT_EQUAL_STRING("Sq", ((Iron_TypeAnnotation *)self->type_ann)->name);
    TEST_ASSERT_FALSE(self->is_mut_receiver);
    /* The default's tokens key the borrow cache. */
    TEST_ASSERT_TRUE(sq->token_hash != 0);
    TEST_ASSERT_TRUE(sq->token_hash == dot->token_hash);
    /* A mutating default: a mutable receiver; Dot's own reset stays. */
    Iron_MethodDecl *reset = method_of(prog, "Sq", "reset");
    TEST_ASSERT_NOT_NULL(reset);
    TEST_ASSERT_TRUE(((Iron_Param *)reset->params[0])->is_mut_receiver);
    TEST_ASSERT_FALSE(method_of(prog, "Dot", "reset")->is_iface_default);
}

/* An error in a default body is reported where the default is written,
 * past the blank line and the comment above it. */
void test_diagnostic_points_at_the_default(void) {
    analyze("interface Named {\n"
            "    readonly func name() -> String {\n"
            "\n"
            "        // a comment\n"
            "        val n: Int = \"x\"\n"
            "        return \"{n}\"\n"
            "    }\n"
            "}\n"
            "object A impl Named {\n"
            "}\n"
            "object B impl Named {\n"
            "}\n"
            "func main() {\n"
            "    val a: Named = A()\n"
            "    println(a.name())\n"
            "}\n");
    int seen = 0;
    for (int i = 0; i < diags.count; i++) {
        const Iron_Diagnostic *d = &diags.items[i];
        if (d->level != IRON_DIAG_ERROR) continue;
        seen++;
        TEST_ASSERT_EQUAL_STRING("test.iron", d->span.filename);
        TEST_ASSERT_EQUAL_UINT32(5, d->span.line);
        TEST_ASSERT_TRUE(d->span.col >= 9);
    }
    TEST_ASSERT_TRUE(seen > 0);
}

/* iron_ast_clone: a new tree that prints the same. */
void test_clone_prints_the_same(void) {
    Iron_Program *prog = parse(
        "object P {\n"
        "    var x: Int\n"
        "}\n"
        "func f(xs: [Int], g: func(Int) -> Int, p: P?) -> (Int, String) {\n"
        "    var acc = 0\n"
        "    for x in xs {\n"
        "        if x > 2 { acc += g(x) } elif x < 0 { acc -= 1 } else { continue }\n"
        "    }\n"
        "    val h = func(y: Int) -> Int { return y * acc }\n"
        "    match acc {\n"
        "        1 -> { acc = h(2) }\n"
        "        else -> { acc = xs[0] }\n"
        "    }\n"
        "    val ys = xs[1:2]\n"
        "    if p != null { acc += p.x }\n"
        "    return (acc, \"{acc} {ys.len()}\")\n"
        "}\n");
    Iron_Node *fn = NULL;
    for (int i = 0; i < prog->decl_count; i++)
        if (prog->decls[i] && prog->decls[i]->kind == IRON_NODE_FUNC_DECL) fn = prog->decls[i];
    TEST_ASSERT_NOT_NULL(fn);
    Iron_Node *copy = iron_ast_clone(&arena, fn, false);
    TEST_ASSERT_TRUE(copy != fn);
    TEST_ASSERT_TRUE(((Iron_FuncDecl *)copy)->body != ((Iron_FuncDecl *)fn)->body);
    TEST_ASSERT_TRUE(((Iron_FuncDecl *)copy)->params != ((Iron_FuncDecl *)fn)->params);
    char *a = iron_print_ast(fn, NULL, &arena);
    char *b = iron_print_ast(copy, NULL, &arena);
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_EQUAL_STRING(a, b);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_each_implementor_gets_its_own_copy);
    RUN_TEST(test_diagnostic_points_at_the_default);
    RUN_TEST(test_clone_prints_the_same);
    return UNITY_END();
}
