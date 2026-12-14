#include "unity.h"
#include "parser/parser.h"
#include "parser/ast.h"
#include "parser/printer.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "util/arena.h"
#include "diagnostics/diagnostics.h"
#include "stb_ds.h"

#include <string.h>
#include <stdlib.h>
#include "support/posix_test.h"

/* ── Module-level fixtures ───────────────────────────────────────────────── */

static Iron_Arena    arena;
static Iron_DiagList diags;

void setUp(void) {
    arena = iron_arena_create(262144);
    diags = iron_diaglist_create();
}

void tearDown(void) {
    iron_arena_free(&arena);
    iron_diaglist_free(&diags);
}

/* ── Parse helper ────────────────────────────────────────────────────────── */

static Iron_Node *parse(const char *src) {
    Iron_Lexer   l      = iron_lexer_create(src, "test.iron", &arena, &diags);
    Iron_Token  *tokens = iron_lex_all(&l);
    int          count  = 0;
    while (tokens[count].kind != IRON_TOK_EOF) count++;
    count++;  /* include EOF */
    Iron_Parser  p = iron_parser_create(tokens, count, src, "test.iron", &arena, &diags);
    return iron_parse(&p);
}

/* ── Pretty-printer tests ─────────────────────────────────────────────────── */

/* parse "val x = 10", print, verify output contains "val x = 10" */
void test_print_val_decl(void) {
    Iron_Node  *ast    = parse("val x = 10");
    char       *output = iron_print_ast(ast, NULL, &arena);
    TEST_ASSERT_NOT_NULL(output);
    TEST_ASSERT_NOT_NULL(strstr(output, "val x = 10"));
}

/* parse func, print, verify output contains "func add(" */
void test_print_func_decl(void) {
    const char *src =
        "func add(a: Int, b: Int) -> Int {\n"
        "  return a\n"
        "}\n";
    Iron_Node *ast    = parse(src);
    char      *output = iron_print_ast(ast, NULL, &arena);
    TEST_ASSERT_NOT_NULL(output);
    TEST_ASSERT_NOT_NULL(strstr(output, "func add("));
}

/* parse object, print, verify output contains "object Player" */
void test_print_object_decl(void) {
    const char *src =
        "object Player {\n"
        "  var hp: Int\n"
        "  val name: String\n"
        "}\n";
    Iron_Node *ast    = parse(src);
    char      *output = iron_print_ast(ast, NULL, &arena);
    TEST_ASSERT_NOT_NULL(output);
    TEST_ASSERT_NOT_NULL(strstr(output, "object Player"));
}

/* parse if/elif/else, print, verify all branches present */
void test_print_if_elif_else(void) {
    const char *src =
        "func check(x: Int) {\n"
        "  if x > 0 {\n"
        "    val a = 1\n"
        "  } elif x < 0 {\n"
        "    val b = 2\n"
        "  } else {\n"
        "    val c = 3\n"
        "  }\n"
        "}\n";
    Iron_Node *ast    = parse(src);
    char      *output = iron_print_ast(ast, NULL, &arena);
    TEST_ASSERT_NOT_NULL(output);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "if"), "Missing 'if' in output");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "elif"), "Missing 'elif' in output");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "else"), "Missing 'else' in output");
}

/* parse for..parallel, print, verify "parallel" in output */
void test_print_for_parallel(void) {
    const char *src =
        "func work(items: [Int]) {\n"
        "  for item in items parallel {\n"
        "    val x = 1\n"
        "  }\n"
        "}\n";
    Iron_Node *ast    = parse(src);
    char      *output = iron_print_ast(ast, NULL, &arena);
    TEST_ASSERT_NOT_NULL(output);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "parallel"), "Missing 'parallel' in output");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "for"), "Missing 'for' in output");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "in"), "Missing 'in' in output");
}

/* Round-trip hello: parse hello.iron, print, parse again, verify AST structure */
/* print(parse(src)) parses again and prints the same text: generic
 * instances and interface defaults are made by printing and parsing, so
 * static functions, interface signatures (tiers, static, default bodies)
 * and tuple literals must survive it (#455, #648). */
void test_print_static_and_interface_fixed_point(void) {
    const char *src =
        "interface Make {\n"
        "    static func make(n: Int) -> Self?\n"
        "    static func label() -> String {\n"
        "        return \"m\"\n"
        "    }\n"
        "    readonly func same(o: Self) -> Bool\n"
        "    pure func pair() -> (Int, String) {\n"
        "        return (1, \"a\")\n"
        "    }\n"
        "}\n"
        "object P {\n"
        "    val x: Int\n"
        "    static func zero() -> Self {\n"
        "        return P(0)\n"
        "    }\n"
        "    readonly func get() -> Int {\n"
        "        return self.x\n"
        "    }\n"
        "}\n"
        "patch object P {\n"
        "    static func tag[T](t: T) -> (P, T) {\n"
        "        return (P.zero(), t)\n"
        "    }\n"
        "}\n";
    Iron_Node *ast1 = parse(src);
    char *out1 = iron_print_ast(ast1, NULL, &arena);
    TEST_ASSERT_NOT_NULL(out1);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(out1, "static func make(n: Int) -> Self?"), out1);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(out1, "static func zero() -> Self"), out1);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(out1, "static func tag[T](t: T) -> (P, T)"), out1);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(out1, "readonly func same(o: Self) -> Bool"), out1);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(out1, "return (P.zero(), t)"), out1);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(out1, "return (1, \"a\")"), out1);
    Iron_Node *ast2 = parse(out1);
    char *out2 = iron_print_ast(ast2, NULL, &arena);
    TEST_ASSERT_EQUAL_STRING(out1, out2);
}

void test_roundtrip_hello(void) {
    const char *src =
        "func main() {\n"
        "  println(\"Hello, Iron!\")\n"
        "}\n";
    Iron_Node *ast1   = parse(src);
    char      *output = iron_print_ast(ast1, NULL, &arena);
    TEST_ASSERT_NOT_NULL(output);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "func main"), "Round-trip missing 'func main'");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "println"), "Round-trip missing 'println'");

    /* Parse the printed output again */
    Iron_DiagList diags2 = iron_diaglist_create();
    Iron_Lexer    l2     = iron_lexer_create(output, "roundtrip.iron", &arena, &diags2);
    Iron_Token   *toks2  = iron_lex_all(&l2);
    int           count2 = 0;
    while (toks2[count2].kind != IRON_TOK_EOF) count2++;
    count2++;
    Iron_Parser   p2   = iron_parser_create(toks2, count2, output, "roundtrip.iron",
                                             &arena, &diags2);
    Iron_Node    *ast2 = iron_parse(&p2);

    TEST_ASSERT_NOT_NULL(ast2);
    TEST_ASSERT_EQUAL_INT(IRON_NODE_PROGRAM, ast2->kind);
    Iron_Program *pr2 = (Iron_Program *)ast2;
    TEST_ASSERT_EQUAL_INT(1, pr2->decl_count);
    TEST_ASSERT_EQUAL_INT(IRON_NODE_FUNC_DECL, pr2->decls[0]->kind);
    Iron_FuncDecl *f2 = (Iron_FuncDecl *)pr2->decls[0];
    TEST_ASSERT_EQUAL_STRING("main", f2->name);
    TEST_ASSERT_EQUAL_INT(0, diags2.error_count);
    iron_diaglist_free(&diags2);
}

/* parse string with interpolation, print, verify curly braces in output */
void test_print_interp_string(void) {
    const char *src =
        "func greet(name: String) {\n"
        "  val msg = \"Hello {name}!\"\n"
        "}\n";
    Iron_Node *ast    = parse(src);
    char      *output = iron_print_ast(ast, NULL, &arena);
    TEST_ASSERT_NOT_NULL(output);
    /* The printed output should contain { and } from the interpolation */
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "{"), "Missing '{' in interp string output");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "}"), "Missing '}' in interp string output");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(output, "name"), "Missing 'name' in interp string output");
}

/* ── Phase 94 LIB-02: pub-stub generator tests ───────────────────────────── */

/* Helper: parse a source string and capture iron_print_pub_stubs output via
 * open_memstream. Returns a malloc'd buffer the caller must free. open_memstream
 * is available on macOS 10.13+ and Linux glibc 1.0+ (the only platforms ironc
 * supports for native dev builds). */
static char *capture_stub(const char *src, const char *pkg, const char *ver,
                          int *out_count) {
    Iron_Node *ast = parse(src);
    char  *buf  = NULL;
    size_t len  = 0;
    FILE  *out  = open_memstream(&buf, &len);
    int n = iron_print_pub_stubs((Iron_Program *)ast, out, pkg, ver);
    fclose(out);
    if (out_count) *out_count = n;
    return buf;
}

void test_v94_pub_stubs_empty_program(void) {
    int n = -1;
    char *out = capture_stub("", "mylib", "0.1.0", &n);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_EQUAL_INT(0, n);
    TEST_ASSERT_NOT_NULL(strstr(out, "iron-stub: auto-generated"));
    TEST_ASSERT_NULL(strstr(out, "pub func"));
    TEST_ASSERT_NULL(strstr(out, "pub object"));
    free(out);
}

void test_v94_pub_stubs_alphabetic_funcs(void) {
    const char *src =
        "pub func zebra() {}\n"
        "pub func alpha() {}\n"
        "pub func mango() {}\n";
    char *out = capture_stub(src, "mylib", "0.1.0", NULL);
    TEST_ASSERT_NOT_NULL(out);
    char *pa = strstr(out, "pub func alpha(");
    char *pm = strstr(out, "pub func mango(");
    char *pz = strstr(out, "pub func zebra(");
    TEST_ASSERT_NOT_NULL_MESSAGE(pa, "alpha missing");
    TEST_ASSERT_NOT_NULL_MESSAGE(pm, "mango missing");
    TEST_ASSERT_NOT_NULL_MESSAGE(pz, "zebra missing");
    TEST_ASSERT_TRUE_MESSAGE(pa < pm, "alpha must appear before mango");
    TEST_ASSERT_TRUE_MESSAGE(pm < pz, "mango must appear before zebra");
    free(out);
}

void test_v94_pub_stubs_skips_private_decls(void) {
    const char *src =
        "pub func public_one() {}\n"
        "func helper() {}\n";
    char *out = capture_stub(src, "mylib", "0.1.0", NULL);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_NOT_NULL(strstr(out, "public_one"));
    TEST_ASSERT_NULL_MESSAGE(strstr(out, "helper"),
                             "private 'helper' must NOT appear in stub");
    free(out);
}

void test_v94_pub_stubs_skips_patch_object(void) {
    /* Use Vec3 (custom user type) since patching String would trip the
     * receiver-tier gate (E0236) at parse time. The stub generator's
     * is_patch / is_patch_member filters operate purely on AST shape and
     * are unaffected by the choice of patched type. */
    const char *src =
        "pub object Vec3 {\n"
        "    var x: Int\n"
        "    var y: Int\n"
        "    pub init(a: Int, b: Int) {\n"
        "        self.x = a\n"
        "        self.y = b\n"
        "    }\n"
        "}\n"
        "pub patch object Vec3 {\n"
        "    pub func magnitude() -> Int { return 0 }\n"
        "}\n";
    int n = -1;
    char *out = capture_stub(src, "mylib", "0.1.0", &n);
    TEST_ASSERT_NOT_NULL(out);
    /* Stub must not contain `magnitude` (patch method) or any patch-object header. */
    TEST_ASSERT_NULL_MESSAGE(strstr(out, "magnitude"),
                             "patch method 'magnitude' leaked into stub");
    TEST_ASSERT_NULL_MESSAGE(strstr(out, "pub patch object"),
                             "patch header leaked into stub");
    /* The non-patch `pub object Vec3` MUST still appear (only the patch surface is suppressed). */
    TEST_ASSERT_NOT_NULL(strstr(out, "pub object Vec3"));
    free(out);
}

void test_v94_pub_stubs_groups_methods_under_owner(void) {
    const char *src =
        "pub object Foo {\n"
        "    var x: Int\n"
        "    pub init(v: Int) { self.x = v }\n"
        "    pub func bar() -> Int { return self.x }\n"
        "}\n";
    char *out = capture_stub(src, "mylib", "0.1.0", NULL);
    TEST_ASSERT_NOT_NULL(out);
    char *obj_open = strstr(out, "pub object Foo {");
    char *bar      = strstr(out, "pub func bar(");
    TEST_ASSERT_NOT_NULL(obj_open);
    TEST_ASSERT_NOT_NULL(bar);
    TEST_ASSERT_TRUE_MESSAGE(obj_open < bar,
                             "object header must appear before method");
    /* Method must appear inside the object's brace block, i.e. before the
     * matching closing brace of that block. */
    char *obj_close = strchr(obj_open, '}');
    TEST_ASSERT_NOT_NULL(obj_close);
    TEST_ASSERT_TRUE_MESSAGE(bar < obj_close,
                             "method must be nested inside object braces");
    free(out);
}

void test_v94_pub_stubs_preserve_api_modifiers(void) {
    const char *src =
        "pub object Parser {\n"
        "    val n: Int\n"
        "    pub static func empty() -> Parser { return Parser(0) }\n"
        "    pub readonly func get() -> Int { return self.n }\n"
        "    pub pure func positive() -> Bool { return self.n > 0 }\n"
        "}\n"
        "pub func keyed[T: Hashable](x: T) -> Int { return x.hash() }\n";
    char *out = capture_stub(src, "mylib", "0.1.0", NULL);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_NOT_NULL_MESSAGE(
        strstr(out, "pub static func empty() -> Parser"), out);
    TEST_ASSERT_NOT_NULL_MESSAGE(
        strstr(out, "pub readonly func get() -> Int"), out);
    TEST_ASSERT_NOT_NULL_MESSAGE(
        strstr(out, "pub pure func positive() -> Bool"), out);
    TEST_ASSERT_NOT_NULL_MESSAGE(
        strstr(out, "pub func keyed[T: Hashable](x: T) -> Int"), out);
    free(out);
}

void test_v94_pub_stubs_round_trip(void) {
    /* The plan's RESEARCH "Critical constraint" line 241: the consumer's
     * parser will re-parse the concatenated stubs through the SAME parse
     * pipeline as user code, so the emitted Iron source MUST be valid Iron.
     * This test checks parse-only validity (typecheck-time errors such as
     * E0247 init-leaves-field-unassigned are part of Plan 03's consumer
     * flow and not in scope for the stub generator's parse contract). */
    const char *src =
        "pub func hello() -> String { return \"hi\" }\n"
        "pub enum State { ON, OFF }\n";
    char *out = capture_stub(src, "mylib", "0.1.0", NULL);
    TEST_ASSERT_NOT_NULL(out);

    /* Re-parse through the same pipeline. Use a fresh diag list so any
     * earlier diags from `parse(src)` don't leak into the assertion. */
    Iron_DiagList diags2 = iron_diaglist_create();
    Iron_Lexer    l2     = iron_lexer_create(out, "stub.iron", &arena, &diags2);
    Iron_Token   *toks2  = iron_lex_all(&l2);
    int           count2 = 0;
    while (toks2[count2].kind != IRON_TOK_EOF) count2++;
    count2++;
    Iron_Parser   p2   = iron_parser_create(toks2, count2, out, "stub.iron",
                                            &arena, &diags2);
    Iron_Node    *ast2 = iron_parse(&p2);
    TEST_ASSERT_NOT_NULL(ast2);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags2.error_count,
                                   "stub output must parse without errors");
    iron_diaglist_free(&diags2);
    free(out);
}

/* ── Private types a stub names (#1430) ─────────────────────────────────── */

/* `line` is a whole line of `out`. */
static bool stub_has_line(const char *out, const char *line) {
    size_t n = strlen(line);
    for (const char *p = out; (p = strstr(p, line)) != NULL; p++) {
        bool starts = p == out || p[-1] == '\n';
        bool ends = p[n] == '\n' || p[n] == '\0';
        if (starts && ends) return true;
    }
    return false;
}

static int stub_count(const char *out, const char *needle) {
    int c = 0;
    for (const char *p = out; (p = strstr(p, needle)) != NULL; p += strlen(needle)) c++;
    return c;
}

/* Read as a program reads it, under the name of a stub: a stub declares
 * the accessors of the `pub` fields of an object that is not generic, and
 * the parser makes them itself under any other name (#1615). */
static void stub_parses(const char *out) {
    Iron_DiagList diags2 = iron_diaglist_create();
    Iron_Lexer    l2     = iron_lexer_create(out, "mylib.iron-stub", &arena, &diags2);
    Iron_Token   *toks2  = iron_lex_all(&l2);
    int           count2 = 0;
    while (toks2[count2].kind != IRON_TOK_EOF) count2++;
    count2++;
    Iron_Parser p2   = iron_parser_create(toks2, count2, out, "mylib.iron-stub", &arena, &diags2);
    Iron_Node  *ast2 = iron_parse(&p2);
    TEST_ASSERT_NOT_NULL(ast2);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, diags2.error_count, out);
    arrfree(toks2);
    iron_diaglist_free(&diags2);
}

void test_stub_private_field_type_is_declared(void) {
    const char *src =
        "object PrivateLeaf { val n: Int }\n"
        "pub object Envelope {\n"
        "    val link: ?*PrivateLeaf\n"
        "    pub init() { self.link = null }\n"
        "}\n";
    int n = -1;
    char *out = capture_stub(src, "envl", "0.1.0", &n);
    TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, "object PrivateLeaf {"), out);
    TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, "    val n: Int"), out);
    TEST_ASSERT_NULL_MESSAGE(strstr(out, "pub object PrivateLeaf"), out);
    /* The count is of public declarations: the warning about a library
     * with no public surface reads it. */
    TEST_ASSERT_EQUAL_INT(1, n);
    stub_parses(out);
    free(out);
}

/* Every position the stub prints a type in. */
void test_stub_private_types_in_every_position(void) {
    const char *src =
        "object P1 { val n: Int }\n"
        "object P2 { val n: Int }\n"
        "object P3 { val n: Int }\n"
        "object P4 { val n: Int }\n"
        "object P5 { val n: Int }\n"
        "object P6 { val n: Int }\n"
        "object P7 { val n: Int }\n"
        "object P8 { val n: Int }\n"
        "object P9 { val n: Int }\n"
        "object P10 { val n: Int }\n"
        "object P11 { val n: Int }\n"
        "object P12 { val n: Int }\n"
        "interface I13 { func f() -> Int }\n"
        "interface I14 { func g() -> Int }\n"
        "object P15 { val n: Int }\n"
        "object P16 { val n: Int }\n"
        "object P17 { val n: Int }\n"
        "enum E18 { A, B }\n"
        "object P19 { val n: Int }\n"
        "pub object Cell[T] { pub val v: T }\n"
        "pub object Holder {\n"
        "    val a: ?*P1\n"
        "    val b: [P2]\n"
        "    val c: [[P3]]\n"
        "    val d: [*P4]\n"
        "    val e: (P5, Int)\n"
        "    val f: func(P6) -> P7\n"
        "    val g: Cell[P8]\n"
        "    val h: shared P15\n"
        "    val i: weak P16\n"
        "    val j: E18\n"
        "}\n"
        "pub enum Event { Got(P9), Idle }\n"
        "pub func make(x: P10) -> P11 { return P11(x.n) }\n"
        "pub interface Visitor { func see(x: P12) -> Int }\n"
        "pub object Im impl I13 {\n"
        "    pub val k: Int\n"
        "    pub func f() -> Int { return self.k }\n"
        "}\n"
        "pub func bounded[T: I14](x: T) -> Int { return x.g() }\n"
        "pub object Box {\n"
        "    val k: Int\n"
        "    pub func put(x: P17) -> P19 { return P19(x.n) }\n"
        "}\n";
    char *out = capture_stub(src, "mylib", "0.1.0", NULL);
    const char *decls[] = {
        "object P1 {", "object P2 {", "object P3 {", "object P4 {", "object P5 {",
        "object P6 {", "object P7 {", "object P8 {", "object P9 {", "object P10 {",
        "object P11 {", "object P12 {", "interface I13 {", "interface I14 {",
        "object P15 {", "object P16 {", "object P17 {", "enum E18 {", "object P19 {",
    };
    for (size_t i = 0; i < sizeof(decls) / sizeof(decls[0]); i++) {
        TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, decls[i]), out);
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, stub_count(out, decls[i]), decls[i]);
    }
    /* A field keeps the `pub` the library wrote, and one that is `pub` in
     * an object that is not generic has its accessor declared (#1615). */
    TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, "    pub val k: Int"), out);
    TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, "    val k: Int"), out);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, stub_count(out, "func k()"), out);
    TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, "    pub val v: T"), out);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, stub_count(out, "func v()"), out);
    stub_parses(out);
    free(out);
}

/* What a private type names is declared too; a cycle ends. */
void test_stub_private_types_transitive_and_cyclic(void) {
    const char *src =
        "enum C { X, Y }\n"
        "object B { val c: C }\n"
        "object A { val b: B }\n"
        "object Ping { val other: ?*Pong }\n"
        "object Pong { val other: ?*Ping }\n"
        "pub object Top {\n"
        "    val a: ?*A\n"
        "    val p: ?*Ping\n"
        "}\n";
    char *out = capture_stub(src, "mylib", "0.1.0", NULL);
    TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, "object A {"), out);
    TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, "object B {"), out);
    TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, "enum C {"), out);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, stub_count(out, "\nobject Ping {"), out);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, stub_count(out, "\nobject Pong {"), out);
    /* Enums, then objects, each by name, after the public declarations. */
    char *top = strstr(out, "pub object Top {");
    char *c = strstr(out, "\nenum C {");
    char *a = strstr(out, "\nobject A {");
    char *b = strstr(out, "\nobject B {");
    char *ping = strstr(out, "\nobject Ping {");
    TEST_ASSERT_TRUE_MESSAGE(top && c && a && b && ping, out);
    TEST_ASSERT_TRUE_MESSAGE(top < c && c < a && a < b && b < ping, out);
    stub_parses(out);
    free(out);
}

/* A private generic object named as a field type. (The bodies of public
 * generic templates are printed only once the analyzer has split them off
 * into prog->generic_templates: tests/integration/stub_private_types.sh.) */
void test_stub_private_types_in_generic_templates(void) {
    const char *src =
        "object Cell[T] { val v: T }\n"
        "pub object Box { val boxed: Cell[Int] }\n";
    char *out = capture_stub(src, "mylib", "0.1.0", NULL);
    TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, "object Cell[T] {"), out);
    TEST_ASSERT_TRUE_MESSAGE(stub_has_line(out, "    val v: T"), out);
    stub_parses(out);
    free(out);
}

/* A private type nothing printed names is not declared, a comment does not
 * name it, and a private function stays out. */
void test_stub_private_types_unnamed_stay_out(void) {
    const char *src =
        "object Unseen { val u: Int }\n"
        "object Ghost { val g: Int }\n"
        "func helper() -> Unseen { return Unseen(1) }\n"
        "// Not a Ghost.\n"
        "pub func public_one() -> Int { return 1 }\n";
    int n = -1;
    char *out = capture_stub(src, "mylib", "0.1.0", &n);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(out, "Not a Ghost."), out);
    TEST_ASSERT_NULL_MESSAGE(strstr(out, "object Unseen"), out);
    TEST_ASSERT_NULL_MESSAGE(strstr(out, "object Ghost"), out);
    TEST_ASSERT_NULL_MESSAGE(strstr(out, "helper"), out);
    TEST_ASSERT_EQUAL_INT(1, n);
    free(out);
}

void test_v94_pub_stubs_strips_method_body(void) {
    const char *src = "pub func add(a: Int, b: Int) -> Int { return a + b }\n";
    char *out = capture_stub(src, "mylib", "0.1.0", NULL);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_NOT_NULL(strstr(out, "pub func add(a: Int, b: Int) -> Int"));
    TEST_ASSERT_NULL_MESSAGE(strstr(out, "return a + b"),
                             "method body must be stripped");
    free(out);
}

void test_v94_pub_stubs_header_format(void) {
    char *out = capture_stub("", "mylib", "0.1.0", NULL);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_NOT_NULL(strstr(out,
        "-- iron-stub: auto-generated from src/lib.iron of mylib v0.1.0. Do not edit."));
    free(out);
}

/* #1733: the word a package's name becomes in the name of its library's
 * initialization. Two names never share one, and a name too long for the
 * buffer is cut between bytes, never inside an escape. */
void test_package_word_is_one_per_name(void) {
    char a[64], b[64];
    iron_origin_package_word("mylib2", a, sizeof(a));
    TEST_ASSERT_EQUAL_STRING("mylib2", a);
    iron_origin_package_word("a-b", a, sizeof(a));
    iron_origin_package_word("a_b", b, sizeof(b));
    TEST_ASSERT_EQUAL_STRING("a_2db", a);
    TEST_ASSERT_EQUAL_STRING("a__b", b);
    /* A name that spells another name's escape. */
    iron_origin_package_word("a_2db", b, sizeof(b));
    TEST_ASSERT_EQUAL_STRING("a__2db", b);
    iron_origin_package_word("a.b", a, sizeof(a));
    TEST_ASSERT_EQUAL_STRING("a_2eb", a);
    /* A byte above 127 is one escape, not a negative index. */
    iron_origin_package_word("\xc3\xa9", a, sizeof(a));
    TEST_ASSERT_EQUAL_STRING("_c3_a9", a);
    iron_origin_package_word(NULL, a, sizeof(a));
    TEST_ASSERT_EQUAL_STRING("", a);
    char small[6];
    memset(small, 'x', sizeof(small));
    iron_origin_package_word("ab-c-d", small, 5);
    TEST_ASSERT_EQUAL_STRING("ab", small);
    TEST_ASSERT_EQUAL_CHAR('x', small[5]);
    iron_origin_package_word("abcdefgh", small, 5);
    TEST_ASSERT_EQUAL_STRING("abcd", small);
    TEST_ASSERT_EQUAL_CHAR('x', small[5]);
    iron_origin_package_word("abc_", small, 5);
    TEST_ASSERT_EQUAL_STRING("abc", small);
}

/* #1612: a stub declares the pub globals that state their type, without
 * the initializer (the value of an integer constant stays), no private
 * global, and the library's initialization under the package's name. */
void test_stub_declares_pub_globals(void) {
    const char *src =
        "pub val limit: Int = 4 * 2\n"
        "pub var counter: Int = start()\n"
        "pub var names: [String] = []\n"
        "var hidden: Int = 40\n"
        "pub var bare: Int\n"
        "func start() -> Int { return 5 }\n";
    int n = -1;
    char *out = capture_stub(src, "my-lib", "0.1.0", &n);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_EQUAL_INT(4, n);
    TEST_ASSERT_NOT_NULL(strstr(out, "pub val limit: Int = 8\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "pub var counter: Int\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "pub var names: [String]\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "pub var bare: Int\n"));
    TEST_ASSERT_NULL_MESSAGE(strstr(out, "hidden"), "a private global is not declared");
    TEST_ASSERT_NULL_MESSAGE(strstr(out, "start"), "no initializer is written");
    TEST_ASSERT_NOT_NULL(strstr(out, "func __iron_library_init_my_2dlib() {\n}\n"));
    /* Sorted by name. */
    TEST_ASSERT_TRUE(strstr(out, "pub var bare") < strstr(out, "pub var counter"));
    TEST_ASSERT_TRUE(strstr(out, "pub var counter") < strstr(out, "pub val limit"));
    free(out);
}

/* A global with no type written and none known (the program was not
 * type-checked) cannot be declared. */
void test_stub_skips_global_of_unknown_type(void) {
    int n = -1;
    char *out = capture_stub("pub val guess = make()\n", "mylib", "0.1.0", &n);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_EQUAL_INT(0, n);
    TEST_ASSERT_NULL(strstr(out, "guess"));
    free(out);
}

/* ── Main ────────────────────────────────────────────────────────────────── */

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_print_val_decl);
    RUN_TEST(test_print_func_decl);
    RUN_TEST(test_print_object_decl);
    RUN_TEST(test_print_if_elif_else);
    RUN_TEST(test_print_for_parallel);
    RUN_TEST(test_roundtrip_hello);
    RUN_TEST(test_print_static_and_interface_fixed_point);
    RUN_TEST(test_print_interp_string);
    /* Phase 94 LIB-02: pub-stub generator coverage. */
    RUN_TEST(test_v94_pub_stubs_empty_program);
    RUN_TEST(test_v94_pub_stubs_alphabetic_funcs);
    RUN_TEST(test_v94_pub_stubs_skips_private_decls);
    RUN_TEST(test_v94_pub_stubs_skips_patch_object);
    RUN_TEST(test_v94_pub_stubs_groups_methods_under_owner);
    RUN_TEST(test_v94_pub_stubs_preserve_api_modifiers);
    RUN_TEST(test_v94_pub_stubs_round_trip);
    RUN_TEST(test_v94_pub_stubs_strips_method_body);
    RUN_TEST(test_v94_pub_stubs_header_format);
    RUN_TEST(test_stub_declares_pub_globals);
    RUN_TEST(test_stub_skips_global_of_unknown_type);
    RUN_TEST(test_stub_private_field_type_is_declared);
    RUN_TEST(test_stub_private_types_in_every_position);
    RUN_TEST(test_stub_private_types_transitive_and_cyclic);
    RUN_TEST(test_stub_private_types_in_generic_templates);
    RUN_TEST(test_stub_private_types_unnamed_stay_out);
    RUN_TEST(test_package_word_is_one_per_name);
    return UNITY_END();
}
