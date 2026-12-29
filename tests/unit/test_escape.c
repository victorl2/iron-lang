/* test_escape.c — Unity tests for the Iron escape analysis pass.
 *
 * Tests cover:
 *   - Non-escaping heap allocation => auto_free=true
 *   - Heap allocation returned without free => escapes=true, E0207
 *   - Heap allocation returned with free => no E0207
 *   - Heap allocation with leak => no error
 *   - rc value — no escape error even if escapes
 *   - free on non-heap value => E0212
 *   - leak on non-heap value => E0213
 *   - leak on rc value => E0214
 *   - Heap value escapes via assignment rhs => E0207
 *   - Heap value returned with leak => no E0207
 */

#include "unity.h"
#include "vendor/stb_ds.h"
#include "analyzer/resolve.h"
#include "analyzer/typecheck.h"
#include "analyzer/generics.h"
#include "analyzer/escape.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "parser/ast.h"
#include "parser/parser.h"
#include "lexer/lexer.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <string.h>
#include <stdbool.h>

/* ── Module-level fixtures ───────────────────────────────────────────────── */

static Iron_Arena    g_arena;
static Iron_DiagList g_diags;

void setUp(void) {
    g_arena = iron_arena_create(1024 * 512);
    g_diags = iron_diaglist_create();
    iron_types_init(&g_arena);
    /* Each test is an analysis of its own: the generic instance table
     * holds names and types from the previous test's arena, freed in
     * tearDown. iron_analyze resets it the same way. */
    iron_generics_reset();
}

void tearDown(void) {
    iron_arena_free(&g_arena);
    iron_diaglist_free(&g_diags);
}

/* ── Parse + resolve + typecheck + escape_analyze helper ──────────────────── */

static Iron_Program *run_escape(const char *src) {
    Iron_Lexer   l      = iron_lexer_create(src, "test.iron", &g_arena, &g_diags);
    Iron_Token  *tokens = iron_lex_all(&l);
    int          count  = 0;
    while (tokens[count].kind != IRON_TOK_EOF) count++;
    count++;
    Iron_Parser  p    = iron_parser_create(tokens, count, src, "test.iron", &g_arena, &g_diags);
    Iron_Node   *root = iron_parse(&p);
    arrfree(tokens);
    Iron_Program *prog = (Iron_Program *)root;
    Iron_Scope   *global = iron_resolve(prog, &g_arena, &g_diags, NULL);
    iron_typecheck(prog, global, &g_arena, &g_diags, NULL);
    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);
    return prog;
}

static bool has_error(int code) {
    for (int i = 0; i < g_diags.count; i++) {
        if (g_diags.items[i].code == code) return true;
    }
    return false;
}

/* Walk the first function body and find the first IRON_NODE_HEAP node. */
static Iron_HeapExpr *find_first_heap(Iron_Program *prog) {
    if (!prog || prog->decl_count == 0) return NULL;
    Iron_FuncDecl *fd = (Iron_FuncDecl *)prog->decls[0];
    if (!fd || fd->kind != IRON_NODE_FUNC_DECL) return NULL;
    Iron_Block *body = (Iron_Block *)fd->body;
    if (!body || body->stmt_count == 0) return NULL;
    Iron_ValDecl *vd = (Iron_ValDecl *)body->stmts[0];
    if (!vd || vd->kind != IRON_NODE_VAL_DECL) return NULL;
    if (!vd->init || vd->init->kind != IRON_NODE_HEAP) return NULL;
    return (Iron_HeapExpr *)vd->init;
}

/* ── Span helper ─────────────────────────────────────────────────────────── */
static Iron_Span ts(int l, int c) {
    return iron_span_make("test.iron", (uint32_t)l, (uint32_t)c,
                          (uint32_t)l, (uint32_t)(c + 1));
}

/* ── Run escape analysis on a manually built program ─────────────────────── */

/* Run resolve+typecheck quietly (suppressing their diagnostics), then run
 * escape analysis using g_diags.  Any escape errors land in g_diags starting
 * at index 0 (g_diags is freshly initialized per-test by setUp). */
static Iron_Scope *resolve_quiet(Iron_Program *prog, Iron_Arena *a) {
    Iron_DiagList quiet = iron_diaglist_create();
    Iron_Scope *global  = iron_resolve(prog, a, &quiet, NULL);
    iron_typecheck(prog, global, a, &quiet, NULL);
    iron_diaglist_free(&quiet);
    return global;
}

/* ── AST builder helpers ─────────────────────────────────────────────────── */

static Iron_Program *make_prog(Iron_Arena *a, const char *fn_name,
                                Iron_Node **stmts, int stmt_count) {
    Iron_Block *body = ARENA_ALLOC(a, Iron_Block);
    body->span       = ts(1, 14);
    body->kind       = IRON_NODE_BLOCK;
    body->stmts      = stmts;
    body->stmt_count = stmt_count;

    Iron_FuncDecl *fn = ARENA_ALLOC(a, Iron_FuncDecl);
    fn->span        = ts(1, 1);
    fn->kind        = IRON_NODE_FUNC_DECL;
    fn->name        = fn_name;
    fn->params      = NULL;
    fn->param_count = 0;
    fn->return_type = NULL;
    fn->body        = (Iron_Node *)body;
    fn->is_private  = false;
    fn->generic_params      = NULL;
    fn->generic_param_count = 0;
    fn->resolved_return_type = NULL;

    Iron_Node **decls = iron_arena_alloc(a, sizeof(Iron_Node *), _Alignof(Iron_Node *));
    decls[0] = (Iron_Node *)fn;

    Iron_Program *prog = ARENA_ALLOC(a, Iron_Program);
    prog->span       = ts(1, 1);
    prog->kind       = IRON_NODE_PROGRAM;
    prog->decls      = decls;
    prog->decl_count = 1;
    return prog;
}

static Iron_HeapExpr *make_heap_expr(Iron_Arena *a) {
    Iron_ArrayLit *arr = ARENA_ALLOC(a, Iron_ArrayLit);
    arr->span          = ts(2, 11);
    arr->kind          = IRON_NODE_ARRAY_LIT;
    arr->resolved_type = NULL;
    arr->type_ann      = NULL;
    arr->size          = NULL;
    arr->elements      = NULL;
    arr->element_count = 0;

    Iron_HeapExpr *he = ARENA_ALLOC(a, Iron_HeapExpr);
    he->span          = ts(2, 7);
    he->kind          = IRON_NODE_HEAP;
    he->resolved_type = NULL;
    he->inner         = (Iron_Node *)arr;
    he->auto_free     = false;
    he->escapes       = false;
    return he;
}

static Iron_ValDecl *make_val(Iron_Arena *a, const char *name, Iron_Node *init) {
    Iron_ValDecl *vd = ARENA_ALLOC(a, Iron_ValDecl);
    vd->span         = ts(2, 3);
    vd->kind         = IRON_NODE_VAL_DECL;
    vd->name         = name;
    vd->type_ann     = NULL;
    vd->init         = init;
    vd->declared_type = NULL;
    return vd;
}

static Iron_Ident *make_ident(Iron_Arena *a, const char *name) {
    Iron_Ident *id = ARENA_ALLOC(a, Iron_Ident);
    id->span          = ts(3, 10);
    id->kind          = IRON_NODE_IDENT;
    id->resolved_type = NULL;
    id->name          = name;
    id->resolved_sym  = NULL;
    return id;
}

static Iron_ReturnStmt *make_return(Iron_Arena *a, Iron_Node *value) {
    Iron_ReturnStmt *ret = ARENA_ALLOC(a, Iron_ReturnStmt);
    ret->span  = ts(3, 3);
    ret->kind  = IRON_NODE_RETURN;
    ret->value = value;
    return ret;
}

static Iron_FreeStmt *make_free(Iron_Arena *a, Iron_Node *expr) {
    Iron_FreeStmt *fs = ARENA_ALLOC(a, Iron_FreeStmt);
    fs->span = ts(3, 3);
    fs->kind = IRON_NODE_FREE;
    fs->expr = expr;
    return fs;
}

static Iron_LeakStmt *make_leak(Iron_Arena *a, Iron_Node *expr) {
    Iron_LeakStmt *ls = ARENA_ALLOC(a, Iron_LeakStmt);
    ls->span = ts(3, 3);
    ls->kind = IRON_NODE_LEAK;
    ls->expr = expr;
    return ls;
}

static Iron_Node **make_stmts(Iron_Arena *a, int n) {
    return iron_arena_alloc(a, (size_t)n * sizeof(Iron_Node *), _Alignof(Iron_Node *));
}

/* ── Test 1: non-escaping heap => auto_free=true ─────────────────────────── */

void test_non_escaping_auto_free(void) {
    const char *src =
        "func foo() {\n"
        "  val d = heap [UInt8; 100]\n"
        "}\n";
    Iron_Program *prog = run_escape(src);
    TEST_ASSERT_EQUAL_INT(0, g_diags.error_count);

    Iron_HeapExpr *he = find_first_heap(prog);
    TEST_ASSERT_NOT_NULL(he);
    TEST_ASSERT_TRUE(he->auto_free);
    TEST_ASSERT_FALSE(he->escapes);
}

/* ── Test 2: heap used locally, non-heap returned => auto_free=true ────────── */

void test_heap_local_no_escape(void) {
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    Iron_IntLit *zero = ARENA_ALLOC(&g_arena, Iron_IntLit);
    zero->span          = ts(3, 10);
    zero->kind          = IRON_NODE_INT_LIT;
    zero->resolved_type = NULL;
    zero->value         = "0";

    Iron_ReturnStmt *ret = make_return(&g_arena, (Iron_Node *)zero);

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)ret;

    Iron_Program *prog   = make_prog(&g_arena, "heap_local", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(he->auto_free);
    TEST_ASSERT_FALSE(has_error(IRON_ERR_ESCAPE_NO_FREE));
}

/* ── Test 3: heap returned via ident without free => escapes, E0207 ────────── */

void test_heap_returned_no_free_emits_e0207(void) {
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    Iron_Ident      *ret_id = make_ident(&g_arena, "d");
    Iron_ReturnStmt *ret    = make_return(&g_arena, (Iron_Node *)ret_id);

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)ret;

    Iron_Program *prog   = make_prog(&g_arena, "heap_ret_nofree", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(has_error(IRON_ERR_ESCAPE_NO_FREE));
    TEST_ASSERT_TRUE(he->escapes);
}

/* ── Test 4: heap with free present, returned => no E0207 ─────────────────── */

void test_heap_with_free_no_error(void) {
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    Iron_Ident    *free_id = make_ident(&g_arena, "d");
    Iron_FreeStmt *free_s  = make_free(&g_arena, (Iron_Node *)free_id);

    Iron_Ident      *ret_id = make_ident(&g_arena, "d");
    Iron_ReturnStmt *ret    = make_return(&g_arena, (Iron_Node *)ret_id);

    Iron_Node **stmts = make_stmts(&g_arena, 3);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)free_s;
    stmts[2] = (Iron_Node *)ret;

    Iron_Program *prog   = make_prog(&g_arena, "heap_free_ok", stmts, 3);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_FALSE(has_error(IRON_ERR_ESCAPE_NO_FREE));
}

/* ── Test 5: heap with leak => no E0207, no E0213 ────────────────────────── */

void test_heap_with_leak_no_error(void) {
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    Iron_Ident    *leak_id = make_ident(&g_arena, "d");
    Iron_LeakStmt *leak_s  = make_leak(&g_arena, (Iron_Node *)leak_id);

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)leak_s;

    Iron_Program *prog   = make_prog(&g_arena, "heap_leak_ok", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_FALSE(has_error(IRON_ERR_ESCAPE_NO_FREE));
    TEST_ASSERT_FALSE(has_error(IRON_ERR_LEAK_NON_HEAP));
}

/* ── Test 6: free on non-heap value => E0212 ─────────────────────────────── */

void test_free_non_heap_emits_e0212(void) {
    Iron_IntLit *lit = ARENA_ALLOC(&g_arena, Iron_IntLit);
    lit->span          = ts(2, 11);
    lit->kind          = IRON_NODE_INT_LIT;
    lit->resolved_type = NULL;
    lit->value         = "42";

    Iron_ValDecl  *val_x  = make_val(&g_arena, "x", (Iron_Node *)lit);
    Iron_Ident    *free_id = make_ident(&g_arena, "x");
    Iron_FreeStmt *free_s  = make_free(&g_arena, (Iron_Node *)free_id);

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)val_x;
    stmts[1] = (Iron_Node *)free_s;

    Iron_Program *prog   = make_prog(&g_arena, "free_nonheap", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(has_error(IRON_ERR_FREE_NON_HEAP));
}

/* ── Test 7: leak on non-heap value => E0213 ─────────────────────────────── */

void test_leak_non_heap_emits_e0213(void) {
    Iron_IntLit *lit = ARENA_ALLOC(&g_arena, Iron_IntLit);
    lit->span          = ts(2, 11);
    lit->kind          = IRON_NODE_INT_LIT;
    lit->resolved_type = NULL;
    lit->value         = "42";

    Iron_ValDecl  *val_x  = make_val(&g_arena, "x", (Iron_Node *)lit);
    Iron_Ident    *leak_id = make_ident(&g_arena, "x");
    Iron_LeakStmt *leak_s  = make_leak(&g_arena, (Iron_Node *)leak_id);

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)val_x;
    stmts[1] = (Iron_Node *)leak_s;

    Iron_Program *prog   = make_prog(&g_arena, "leak_nonheap", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(has_error(IRON_ERR_LEAK_NON_HEAP));
}

/* ── Test 8: leak on rc value => E0214 ───────────────────────────────────── */

void test_leak_rc_emits_e0214(void) {
    Iron_IntLit *lit = ARENA_ALLOC(&g_arena, Iron_IntLit);
    lit->span          = ts(2, 10);
    lit->kind          = IRON_NODE_INT_LIT;
    lit->resolved_type = iron_type_make_primitive(IRON_TYPE_INT);
    lit->value         = "42";

    Iron_RcExpr *rc_expr = ARENA_ALLOC(&g_arena, Iron_RcExpr);
    rc_expr->span          = ts(2, 7);
    rc_expr->kind          = IRON_NODE_RC;
    rc_expr->resolved_type = iron_type_make_rc(&g_arena, iron_type_make_primitive(IRON_TYPE_INT));
    rc_expr->inner         = (Iron_Node *)lit;

    Iron_ValDecl *val_r = make_val(&g_arena, "r", (Iron_Node *)rc_expr);
    val_r->declared_type = rc_expr->resolved_type;

    /* The leak target is an ident "r" with resolved_type = rc */
    Iron_Ident *leak_id = make_ident(&g_arena, "r");
    leak_id->resolved_type = rc_expr->resolved_type;

    Iron_LeakStmt *leak_s = make_leak(&g_arena, (Iron_Node *)leak_id);

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)val_r;
    stmts[1] = (Iron_Node *)leak_s;

    Iron_Program *prog   = make_prog(&g_arena, "leak_rc", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    /* Manually set the symbol type for 'r' to rc so escape can check it. */
    Iron_Symbol *r_sym = iron_scope_lookup(global, "r");
    if (r_sym) r_sym->type = rc_expr->resolved_type;
    leak_id->resolved_sym = r_sym;

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(has_error(IRON_ERR_LEAK_RC));
}

/* ── Test 9: rc value — no escape error (rc exempt) ─────────────────────── */

void test_rc_exempt_from_escape(void) {
    Iron_IntLit *lit = ARENA_ALLOC(&g_arena, Iron_IntLit);
    lit->span          = ts(2, 10);
    lit->kind          = IRON_NODE_INT_LIT;
    lit->resolved_type = iron_type_make_primitive(IRON_TYPE_INT);
    lit->value         = "42";

    Iron_RcExpr *rc_expr = ARENA_ALLOC(&g_arena, Iron_RcExpr);
    rc_expr->span          = ts(2, 7);
    rc_expr->kind          = IRON_NODE_RC;
    rc_expr->resolved_type = iron_type_make_rc(&g_arena, iron_type_make_primitive(IRON_TYPE_INT));
    rc_expr->inner         = (Iron_Node *)lit;

    Iron_ValDecl *val_s = make_val(&g_arena, "s", (Iron_Node *)rc_expr);
    val_s->declared_type = rc_expr->resolved_type;

    Iron_Ident      *ret_id = make_ident(&g_arena, "s");
    ret_id->resolved_type = rc_expr->resolved_type;
    Iron_ReturnStmt *ret   = make_return(&g_arena, (Iron_Node *)ret_id);

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)val_s;
    stmts[1] = (Iron_Node *)ret;

    Iron_Program *prog   = make_prog(&g_arena, "rc_exempt", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    Iron_Symbol *s_sym = iron_scope_lookup(global, "s");
    if (s_sym) s_sym->type = rc_expr->resolved_type;
    ret_id->resolved_sym = s_sym;

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_FALSE(has_error(IRON_ERR_ESCAPE_NO_FREE));
}

/* ── Test 10: heap assignment (escape via assign rhs) => E0207 ───────────── */

void test_heap_escaped_via_assign(void) {
    /* val d = heap [...]; outer = d — d escapes via assign RHS */
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    Iron_Ident *assign_tgt = make_ident(&g_arena, "outer");
    assign_tgt->span = ts(3, 3);

    Iron_Ident *assign_val = make_ident(&g_arena, "d");
    assign_val->span = ts(3, 12);

    Iron_AssignStmt *as = ARENA_ALLOC(&g_arena, Iron_AssignStmt);
    as->span   = ts(3, 3);
    as->kind   = IRON_NODE_ASSIGN;
    as->target = (Iron_Node *)assign_tgt;
    as->value  = (Iron_Node *)assign_val;
    as->op     = 0;

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)as;

    Iron_Program *prog   = make_prog(&g_arena, "heap_escape_assign", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(has_error(IRON_ERR_ESCAPE_NO_FREE));
    TEST_ASSERT_TRUE(he->escapes);
}

/* ── Test 11: heap returned with leak => no E0207 ────────────────────────── */

void test_heap_with_leak_return_no_error(void) {
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    Iron_Ident    *leak_id = make_ident(&g_arena, "d");
    Iron_LeakStmt *leak_s  = make_leak(&g_arena, (Iron_Node *)leak_id);

    Iron_Ident      *ret_id = make_ident(&g_arena, "d");
    Iron_ReturnStmt *ret    = make_return(&g_arena, (Iron_Node *)ret_id);

    Iron_Node **stmts = make_stmts(&g_arena, 3);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)leak_s;
    stmts[2] = (Iron_Node *)ret;

    Iron_Program *prog   = make_prog(&g_arena, "heap_leak_ret", stmts, 3);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_FALSE(has_error(IRON_ERR_ESCAPE_NO_FREE));
}

/* ── Test 12: heap escapes via field assign (obj.field = d) => E0207 ────── */

void test_heap_escapes_via_field_assign(void) {
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    /* Build: obj.field = d */
    Iron_FieldAccess *fa = ARENA_ALLOC(&g_arena, Iron_FieldAccess);
    fa->span          = ts(3, 3);
    fa->kind          = IRON_NODE_FIELD_ACCESS;
    fa->resolved_type = NULL;
    fa->object        = (Iron_Node *)make_ident(&g_arena, "obj");
    fa->field         = "field";

    Iron_AssignStmt *as = ARENA_ALLOC(&g_arena, Iron_AssignStmt);
    as->span   = ts(3, 3);
    as->kind   = IRON_NODE_ASSIGN;
    as->target = (Iron_Node *)fa;
    as->value  = (Iron_Node *)make_ident(&g_arena, "d");
    as->op     = 0;

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)as;

    Iron_Program *prog   = make_prog(&g_arena, "field_assign_escape", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(has_error(IRON_ERR_ESCAPE_NO_FREE));
    TEST_ASSERT_TRUE(he->escapes);
}

/* ── Test 13: heap escapes via index assign (arr[0] = d) => E0207 ────────── */

void test_heap_escapes_via_index_assign(void) {
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    /* Build index expression: arr[0] */
    Iron_IntLit *idx = ARENA_ALLOC(&g_arena, Iron_IntLit);
    idx->span          = ts(3, 7);
    idx->kind          = IRON_NODE_INT_LIT;
    idx->resolved_type = NULL;
    idx->value         = "0";

    Iron_IndexExpr *ie = ARENA_ALLOC(&g_arena, Iron_IndexExpr);
    ie->span          = ts(3, 3);
    ie->kind          = IRON_NODE_INDEX;
    ie->resolved_type = NULL;
    ie->object        = (Iron_Node *)make_ident(&g_arena, "arr");
    ie->index         = (Iron_Node *)idx;

    Iron_AssignStmt *as = ARENA_ALLOC(&g_arena, Iron_AssignStmt);
    as->span   = ts(3, 3);
    as->kind   = IRON_NODE_ASSIGN;
    as->target = (Iron_Node *)ie;
    as->value  = (Iron_Node *)make_ident(&g_arena, "d");
    as->op     = 0;

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)as;

    Iron_Program *prog   = make_prog(&g_arena, "index_assign_escape", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(has_error(IRON_ERR_ESCAPE_NO_FREE));
    TEST_ASSERT_TRUE(he->escapes);
}

/* ── Test 14: heap escapes via chained field (a.b.c = d) => E0207 ────────── */

void test_heap_escapes_via_chained_field(void) {
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    /* Build: a.b.c = d (nested FieldAccess) */
    Iron_FieldAccess *inner = ARENA_ALLOC(&g_arena, Iron_FieldAccess);
    inner->span          = ts(3, 3);
    inner->kind          = IRON_NODE_FIELD_ACCESS;
    inner->resolved_type = NULL;
    inner->object        = (Iron_Node *)make_ident(&g_arena, "a");
    inner->field         = "b";

    Iron_FieldAccess *outer = ARENA_ALLOC(&g_arena, Iron_FieldAccess);
    outer->span          = ts(3, 3);
    outer->kind          = IRON_NODE_FIELD_ACCESS;
    outer->resolved_type = NULL;
    outer->object        = (Iron_Node *)inner;
    outer->field         = "c";

    Iron_AssignStmt *as = ARENA_ALLOC(&g_arena, Iron_AssignStmt);
    as->span   = ts(3, 3);
    as->kind   = IRON_NODE_ASSIGN;
    as->target = (Iron_Node *)outer;
    as->value  = (Iron_Node *)make_ident(&g_arena, "d");
    as->op     = 0;

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)as;

    Iron_Program *prog   = make_prog(&g_arena, "chained_field_escape", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(has_error(IRON_ERR_ESCAPE_NO_FREE));
    TEST_ASSERT_TRUE(he->escapes);
}

/* ── Test 15: non-heap field assign => no false positive ─────────────────── */

void test_no_false_positive_field_assign_nonheap(void) {
    /* val x = 42; obj.field = x — x is not heap, so no E0207 */
    Iron_IntLit *lit = ARENA_ALLOC(&g_arena, Iron_IntLit);
    lit->span          = ts(2, 11);
    lit->kind          = IRON_NODE_INT_LIT;
    lit->resolved_type = NULL;
    lit->value         = "42";

    Iron_ValDecl *val_x = make_val(&g_arena, "x", (Iron_Node *)lit);

    Iron_FieldAccess *fa = ARENA_ALLOC(&g_arena, Iron_FieldAccess);
    fa->span          = ts(3, 3);
    fa->kind          = IRON_NODE_FIELD_ACCESS;
    fa->resolved_type = NULL;
    fa->object        = (Iron_Node *)make_ident(&g_arena, "obj");
    fa->field         = "field";

    Iron_AssignStmt *as = ARENA_ALLOC(&g_arena, Iron_AssignStmt);
    as->span   = ts(3, 3);
    as->kind   = IRON_NODE_ASSIGN;
    as->target = (Iron_Node *)fa;
    as->value  = (Iron_Node *)make_ident(&g_arena, "x");
    as->op     = 0;

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)val_x;
    stmts[1] = (Iron_Node *)as;

    Iron_Program *prog   = make_prog(&g_arena, "field_nonheap", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_FALSE(has_error(IRON_ERR_ESCAPE_NO_FREE));
}

/* ── Test 16: heap escapes via call argument => E0207 ────────────────────── */

void test_heap_escapes_via_call_arg(void) {
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    /* Build: someFunc(d) */
    Iron_CallExpr *call = ARENA_ALLOC(&g_arena, Iron_CallExpr);
    call->span             = ts(3, 3);
    call->kind             = IRON_NODE_CALL;
    call->resolved_type    = NULL;
    call->callee           = (Iron_Node *)make_ident(&g_arena, "someFunc");
    call->args             = iron_arena_alloc(&g_arena, sizeof(Iron_Node *), _Alignof(Iron_Node *));
    call->args[0]          = (Iron_Node *)make_ident(&g_arena, "d");
    call->arg_count        = 1;
    call->is_primitive_cast = false;

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)call;

    Iron_Program *prog   = make_prog(&g_arena, "call_arg_escape", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(has_error(IRON_ERR_ESCAPE_NO_FREE));
    TEST_ASSERT_TRUE(he->escapes);
}

/* ── Test 17: heap escapes via method call argument => E0207 ─────────────── */

void test_heap_escapes_via_method_call_arg(void) {
    Iron_HeapExpr *he = make_heap_expr(&g_arena);
    Iron_ValDecl  *vd = make_val(&g_arena, "d", (Iron_Node *)he);

    /* Build: obj.doStuff(d) */
    Iron_MethodCallExpr *mc = ARENA_ALLOC(&g_arena, Iron_MethodCallExpr);
    mc->span          = ts(3, 3);
    mc->kind          = IRON_NODE_METHOD_CALL;
    mc->resolved_type = NULL;
    mc->object        = (Iron_Node *)make_ident(&g_arena, "obj");
    mc->method        = "doStuff";
    mc->args          = iron_arena_alloc(&g_arena, sizeof(Iron_Node *), _Alignof(Iron_Node *));
    mc->args[0]       = (Iron_Node *)make_ident(&g_arena, "d");
    mc->arg_count     = 1;

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)vd;
    stmts[1] = (Iron_Node *)mc;

    Iron_Program *prog   = make_prog(&g_arena, "method_call_escape", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_TRUE(has_error(IRON_ERR_ESCAPE_NO_FREE));
    TEST_ASSERT_TRUE(he->escapes);
}

/* ── Test 18: non-heap call argument => no false positive ────────────────── */

void test_no_false_positive_call_arg_nonheap(void) {
    /* val x = 42; someFunc(x) — x is not heap, no E0207 */
    Iron_IntLit *lit = ARENA_ALLOC(&g_arena, Iron_IntLit);
    lit->span          = ts(2, 11);
    lit->kind          = IRON_NODE_INT_LIT;
    lit->resolved_type = NULL;
    lit->value         = "42";

    Iron_ValDecl *val_x = make_val(&g_arena, "x", (Iron_Node *)lit);

    Iron_CallExpr *call = ARENA_ALLOC(&g_arena, Iron_CallExpr);
    call->span             = ts(3, 3);
    call->kind             = IRON_NODE_CALL;
    call->resolved_type    = NULL;
    call->callee           = (Iron_Node *)make_ident(&g_arena, "someFunc");
    call->args             = iron_arena_alloc(&g_arena, sizeof(Iron_Node *), _Alignof(Iron_Node *));
    call->args[0]          = (Iron_Node *)make_ident(&g_arena, "x");
    call->arg_count        = 1;
    call->is_primitive_cast = false;

    Iron_Node **stmts = make_stmts(&g_arena, 2);
    stmts[0] = (Iron_Node *)val_x;
    stmts[1] = (Iron_Node *)call;

    Iron_Program *prog   = make_prog(&g_arena, "call_nonheap", stmts, 2);
    Iron_Scope   *global = resolve_quiet(prog, &g_arena);

    iron_escape_analyze(prog, global, &g_arena, &g_diags, NULL);

    TEST_ASSERT_FALSE(has_error(IRON_ERR_ESCAPE_NO_FREE));
}

/* ── W0607: a second free ────────────────────────────────────────────────── */

/* The warning is for a `free` that a path reaches with the object already
 * freed, not for the second one in the text (#3386). */
void test_second_free_warns_where_a_path_leads_to_it(void) {
    static const struct { const char *body; int warnings; } cases[] = {
        { "free a\n free a", 1 },
        { "defer free a\n free a", 1 },
        { "if c { free a }\n if c { free a }", 1 },
        { "if c { free a }\n if not c { free a }", 0 },
        { "if c { free a }\n free a", 1 },
        { "if c { free a } else { free a }", 0 },
        { "if c { free a } elif d { free a } else { free a }", 0 },
        { "if c { free a\n return }\n free a", 0 },
        { "if c { free a }\n if d { free a }", 1 },
        { "if c { free a }\n if not c { free a\n free a }", 1 },
        { "free a\n a = heap P(2)\n free a", 0 },
        { "if c { free a\n a = heap P(2) }\n free a", 0 },
        { "var e = c\n if e { free a }\n e = d\n if not e { free a }", 1 },
        { "for i in range(3) { if i == 1 { free a } }\n if c { free a }", 1 },
        { "if c { defer free a }\n if not c { free a }", 0 },
        { "spawn(\"t\") { free a }\n if c { free a }", 1 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char src[1024];
        snprintf(src, sizeof(src),
                 "object P { val hp: Int }\nfunc f(c: Bool, d: Bool) {\n var a = heap P(1)\n %s\n}\n",
                 cases[i].body);
        run_escape(src);
        int warnings = 0;
        for (int k = 0; k < g_diags.count; k++)
            if (g_diags.items[k].code == IRON_WARN_UNREACHABLE_FREE) warnings++;
        TEST_ASSERT_EQUAL_INT_MESSAGE(cases[i].warnings, warnings, src);
        tearDown();
        setUp();
    }
}

/* ── main ─────────────────────────────────────────────────────────────────── */

int main(void) {
    UNITY_BEGIN();

    RUN_TEST(test_second_free_warns_where_a_path_leads_to_it);
    RUN_TEST(test_non_escaping_auto_free);
    RUN_TEST(test_heap_local_no_escape);
    RUN_TEST(test_heap_returned_no_free_emits_e0207);
    RUN_TEST(test_heap_with_free_no_error);
    RUN_TEST(test_heap_with_leak_no_error);
    RUN_TEST(test_free_non_heap_emits_e0212);
    RUN_TEST(test_leak_non_heap_emits_e0213);
    RUN_TEST(test_leak_rc_emits_e0214);
    RUN_TEST(test_rc_exempt_from_escape);
    RUN_TEST(test_heap_escaped_via_assign);
    RUN_TEST(test_heap_with_leak_return_no_error);
    RUN_TEST(test_heap_escapes_via_field_assign);
    RUN_TEST(test_heap_escapes_via_index_assign);
    RUN_TEST(test_heap_escapes_via_chained_field);
    RUN_TEST(test_no_false_positive_field_assign_nonheap);
    RUN_TEST(test_heap_escapes_via_call_arg);
    RUN_TEST(test_heap_escapes_via_method_call_arg);
    RUN_TEST(test_no_false_positive_call_arg_nonheap);

    return UNITY_END();
}
