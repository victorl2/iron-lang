#include "unity.h"
#include "lexer/lexer.h"
#include "parser/parser.h"
#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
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

static Iron_Program *parse_src(const char *src) {
    Iron_Lexer lx = iron_lexer_create(src, "test.iron", &arena, &diags);
    Iron_Token *toks = iron_lex_all(&lx);
    int n = (int)arrlen(toks);
    Iron_Parser p = iron_parser_create(toks, n, src, "test.iron",
                                       &arena, &diags);
    Iron_Node *prog = iron_parse(&p);
    return (Iron_Program *)prog;
}

static void test_unary_amp_is_a_syntax_error(void) {
    parse_src("func main() { val x = 1\n    val p = &x\n}\n");
    TEST_ASSERT_TRUE(arrlen(diags.items) > 0);
}

/* `val z = a & b` parses as a binary expression — disambiguation regression. */
void test_amp_binary_still_works(void) {
    Iron_Program *prog = parse_src(
        "func main() {\n"
        "    val a: Int = 1\n"
        "    val b: Int = 2\n"
        "    val z = a & b\n"
        "}\n");
    TEST_ASSERT_NOT_NULL(prog);
    Iron_Node *bin_init = NULL;
    for (int i = 0; i < prog->decl_count && !bin_init; i++) {
        Iron_Node *d = prog->decls[i];
        if (!d || d->kind != IRON_NODE_FUNC_DECL) continue;
        Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
        if (!fd->body || fd->body->kind != IRON_NODE_BLOCK) continue;
        Iron_Block *blk = (Iron_Block *)fd->body;
        for (int j = 0; j < blk->stmt_count; j++) {
            Iron_Node *s = blk->stmts[j];
            if (s && s->kind == IRON_NODE_VAL_DECL) {
                Iron_ValDecl *vd = (Iron_ValDecl *)s;
                if (vd->name && strcmp(vd->name, "z") == 0) {
                    bin_init = vd->init;
                    break;
                }
            }
        }
    }
    TEST_ASSERT_NOT_NULL(bin_init);
    TEST_ASSERT_EQUAL_INT(IRON_NODE_BINARY, bin_init->kind);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_unary_amp_is_a_syntax_error);
    RUN_TEST(test_amp_binary_still_works);
    return UNITY_END();
}
