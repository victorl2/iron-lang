#include "hir/hir.h"
#include "analyzer/intrinsics.h"
#include <stdlib.h>
#include <string.h>

/* FIX-03 / AUDIT-04 §5: SAFETY — HIR module lifetime contract.
 *
 * IronHIR_Module owns its own arena (allocated in iron_hir_module_create
 * below) AND a stb_ds `name_table` array of VarInfo records. Each
 * VarInfo.name is a `const char *` pointer that, for the vast majority of
 * callers (see grep `iron_hir_alloc_var` src/hir/hir_lower.c), points
 * INTO THE AST ARENA (e.g., `vd->name` is a string allocated by the parser
 * via iron_arena_strdup on the parser arena).
 *
 * Invariant: the HIR module MUST NOT outlive the AST arena. The call order
 * in src/cli/ironc.c is:
 *     1. parse -> AST in parser arena
 *     2. analyze -> annotations in parser arena
 *     3. iron_hir_lower -> IronHIR_Module with name_table[i].name pointing
 *        into parser arena
 *     4. iron_hir_to_lir -> LIR module; HIR module still alive
 *     5. iron_hir_module_destroy -> arrfree(name_table) + free HIR arena
 *     6. iron_arena_free(parser_arena) -> AST strings reclaimed
 *
 * Steps 5 and 6 are ordered: the HIR module is destroyed BEFORE the parser
 * arena is freed, so the dangling-pointer window is zero. The stb_ds
 * `name_table` backing buffer is freed at step 5 (iron_hir_module_destroy
 * line 39: `arrfree(mod->name_table);`), so there is no leak. Any future
 * code path that frees the parser arena before destroying the HIR module
 * would make `iron_hir_var_name` return dangling pointers — enforce this
 * ordering in any new compile pipeline. */

/* Initial arena size for a HIR module: 64 KB */
#define HIR_ARENA_INITIAL_SIZE (64 * 1024)

/* ── Module ──────────────────────────────────────────────────────────────── */

IronHIR_Module *iron_hir_module_create(const char *name) {
    /* Allocate arena on the heap and bootstrap it */
    Iron_Arena *arena = (Iron_Arena *)malloc(sizeof(Iron_Arena));
    if (!arena) iron_oom_abort("hir.c:iron_hir_module_create arena");
    *arena = iron_arena_create(HIR_ARENA_INITIAL_SIZE);

    IronHIR_Module *mod = ARENA_ALLOC(arena, IronHIR_Module);
    if (!mod) iron_oom_abort("hir.c:iron_hir_module_create");
    memset(mod, 0, sizeof(*mod));
    mod->name       = name;
    mod->arena      = arena;
    mod->next_var_id = 1; /* 0 is IRON_HIR_VAR_INVALID sentinel */
    mod->funcs      = NULL;
    mod->func_index = iron_name_index_new();
    mod->func_count = 0;
    mod->name_table = NULL;

    /* Push sentinel at index 0 so indexing by VarId works directly */
    IronHIR_VarInfo sentinel;
    memset(&sentinel, 0, sizeof(sentinel));
    sentinel.id   = IRON_HIR_VAR_INVALID;
    sentinel.name = "<invalid>";
    arrput(mod->name_table, sentinel);

    return mod;
}

void iron_hir_module_destroy(IronHIR_Module *mod) {
    if (!mod) return;
    arrfree(mod->funcs);
    iron_name_index_free(mod->func_index);
    arrfree(mod->name_table);
    Iron_Arena *arena = mod->arena;
    iron_arena_free(arena);
    free(arena);
}

/* ── Variable allocation ─────────────────────────────────────────────────── */

IronHIR_VarId iron_hir_alloc_var(IronHIR_Module *mod, const char *name,
                                   Iron_Type *type, bool is_mutable) {
    IronHIR_VarId id = mod->next_var_id++;
    IronHIR_VarInfo info = {0};
    info.id         = id;
    /* The name is copied into the module's arena: callers pass names from
     * the parser arena but also stack buffers (`__tuple_mv_N`,
     * `__ca_tmpN` in hir_lower.c), which were read after their frame was
     * gone when --debug named the C variables (a stack use after return,
     * and nondeterministic --debug C). */
    info.name       = name ? iron_arena_strdup(mod->arena, name, strlen(name)) : NULL;
    if (name && !info.name) iron_oom_abort("hir.c:iron_hir_alloc_var name");
    info.type       = type;
    info.is_mutable = is_mutable;
    info.is_boxed   = false;
    info.is_captured = false;
    info.is_loop_copy = false;
    arrput(mod->name_table, info);
    return id;
}

IronHIR_VarId iron_hir_alloc_capture(IronHIR_Module *mod, const Iron_CaptureEntry *cap, int index) {
    IronHIR_VarId id = iron_hir_alloc_var(mod, cap->name, cap->type, cap->is_mutable);
    mod->name_table[id].capture = index + 1;
    return id;
}

int iron_hir_var_capture(IronHIR_Module *mod, IronHIR_VarId id) {
    return id != IRON_HIR_VAR_INVALID && (ptrdiff_t)id < arrlen(mod->name_table)
               ? mod->name_table[id].capture : 0;
}

void iron_hir_var_set_boxed(IronHIR_Module *mod, IronHIR_VarId id) {
    if (id != IRON_HIR_VAR_INVALID && (ptrdiff_t)id < arrlen(mod->name_table))
        mod->name_table[id].is_boxed = true;
}

bool iron_hir_var_is_boxed(IronHIR_Module *mod, IronHIR_VarId id) {
    return id != IRON_HIR_VAR_INVALID && (ptrdiff_t)id < arrlen(mod->name_table) &&
           mod->name_table[id].is_boxed;
}

const char *iron_hir_var_name(IronHIR_Module *mod, IronHIR_VarId id) {
    if (id == IRON_HIR_VAR_INVALID) return "<invalid>";
    if ((ptrdiff_t)id >= arrlen(mod->name_table)) return "<unknown>";
    return mod->name_table[id].name;
}

/* ── Function ────────────────────────────────────────────────────────────── */

IronHIR_Func *iron_hir_func_create(IronHIR_Module *mod, const char *name,
                                    IronHIR_Param *params, int param_count,
                                    Iron_Type *return_type) {
    IronHIR_Func *fn = ARENA_ALLOC(mod->arena, IronHIR_Func);
    if (!fn) iron_oom_abort("hir.c:iron_hir_func_create");
    memset(fn, 0, sizeof(*fn));
    fn->name        = name;
    fn->return_type = return_type;
    fn->params      = params;
    fn->param_count = param_count;
    fn->body        = NULL;
    return fn;
}

void iron_hir_module_add_func(IronHIR_Module *mod, IronHIR_Func *func) {
    arrput(mod->funcs, func);
    mod->func_count = (int)arrlen(mod->funcs);
}

/* The functions of a module by name. The index follows the list as it
 * grows; nothing removes a function from it. */
static int iron_hir_synced_first(const IronHIR_Module *mod, const char *name) {
    if (!mod || !mod->func_index || !name) return -1;
    for (int i = iron_name_index_count(mod->func_index); i < mod->func_count; i++)
        iron_name_index_add(mod->func_index, mod->funcs[i] ? mod->funcs[i]->name : NULL);
    return iron_name_index_first(mod->func_index, name);
}

IronHIR_Func *iron_hir_module_find_func(const IronHIR_Module *mod, const char *name) {
    int i = iron_hir_synced_first(mod, name);
    return i >= 0 ? mod->funcs[i] : NULL;
}

int iron_hir_module_first_func(const IronHIR_Module *mod, const char *name) {
    return iron_hir_synced_first(mod, name);
}

int iron_hir_module_next_func(const IronHIR_Module *mod, int i) {
    return mod && mod->func_index ? iron_name_index_next(mod->func_index, i) : -1;
}

/* ── Block ───────────────────────────────────────────────────────────────── */

IronHIR_Block *iron_hir_block_create(IronHIR_Module *mod) {
    IronHIR_Block *block = ARENA_ALLOC(mod->arena, IronHIR_Block);
    if (!block) iron_oom_abort("hir.c:iron_hir_block_create");
    memset(block, 0, sizeof(*block));
    block->stmts      = NULL;
    block->stmt_count = 0;
    /* The statement list grows with arrput while lowering; the module's
     * arena frees it with the module. */
    iron_arena_own_arr(mod->arena, (void **)&block->stmts);
    return block;
}

void iron_hir_block_add_stmt(IronHIR_Block *block, IronHIR_Stmt *stmt) {
    arrput(block->stmts, stmt);
    block->stmt_count = (int)arrlen(block->stmts);
}

/* ── Statement constructors ──────────────────────────────────────────────── */

IronHIR_Stmt *iron_hir_stmt_let(IronHIR_Module *mod, IronHIR_VarId var_id,
                                  Iron_Type *type, IronHIR_Expr *init,
                                  bool is_mutable, Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_let");
    memset(s, 0, sizeof(*s));
    s->kind            = IRON_HIR_STMT_LET;
    s->span            = span;
    s->let.var_id      = var_id;
    s->let.type        = type;
    s->let.init        = init;
    s->let.is_mutable  = is_mutable;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_assign(IronHIR_Module *mod, IronHIR_Expr *target,
                                     IronHIR_Expr *value, Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_assign");
    memset(s, 0, sizeof(*s));
    s->kind          = IRON_HIR_STMT_ASSIGN;
    s->span          = span;
    s->assign.target = target;
    s->assign.value  = value;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_if(IronHIR_Module *mod, IronHIR_Expr *condition,
                                 IronHIR_Block *then_body, IronHIR_Block *else_body,
                                 Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_if");
    memset(s, 0, sizeof(*s));
    s->kind               = IRON_HIR_STMT_IF;
    s->span               = span;
    s->if_else.condition  = condition;
    s->if_else.then_body  = then_body;
    s->if_else.else_body  = else_body;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_while(IronHIR_Module *mod, IronHIR_Expr *condition,
                                    IronHIR_Block *body, Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_while");
    memset(s, 0, sizeof(*s));
    s->kind                = IRON_HIR_STMT_WHILE;
    s->span                = span;
    s->while_loop.condition = condition;
    s->while_loop.body      = body;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_for(IronHIR_Module *mod, IronHIR_VarId var_id,
                                  IronHIR_Expr *iterable, IronHIR_Block *body,
                                  Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_for");
    memset(s, 0, sizeof(*s));
    s->kind            = IRON_HIR_STMT_FOR;
    s->span            = span;
    s->for_loop.var_id   = var_id;
    s->for_loop.iterable = iterable;
    s->for_loop.body     = body;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_match(IronHIR_Module *mod, IronHIR_Expr *scrutinee,
                                    IronHIR_MatchArm *arms, int arm_count,
                                    Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_match");
    memset(s, 0, sizeof(*s));
    s->kind                 = IRON_HIR_STMT_MATCH;
    s->span                 = span;
    s->match_stmt.scrutinee = scrutinee;
    s->match_stmt.arms      = arms;
    s->match_stmt.arm_count = arm_count;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_return(IronHIR_Module *mod, IronHIR_Expr *value,
                                     Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_return");
    memset(s, 0, sizeof(*s));
    s->kind               = IRON_HIR_STMT_RETURN;
    s->span               = span;
    s->return_stmt.value  = value;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_loop_jump(IronHIR_Module *mod, IronHIR_StmtKind kind,
                                       Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_loop_jump");
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    s->span = span;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_defer(IronHIR_Module *mod, IronHIR_Block *body,
                                    Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_defer");
    memset(s, 0, sizeof(*s));
    s->kind       = IRON_HIR_STMT_DEFER;
    s->span       = span;
    s->defer.body = body;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_block(IronHIR_Module *mod, IronHIR_Block *block,
                                    Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_block");
    memset(s, 0, sizeof(*s));
    s->kind        = IRON_HIR_STMT_BLOCK;
    s->span        = span;
    s->block.block = block;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_expr(IronHIR_Module *mod, IronHIR_Expr *expr,
                                   Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_expr");
    memset(s, 0, sizeof(*s));
    s->kind           = IRON_HIR_STMT_EXPR;
    s->span           = span;
    s->expr_stmt.expr = expr;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_free(IronHIR_Module *mod, IronHIR_Expr *value,
                                   Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_free");
    memset(s, 0, sizeof(*s));
    s->kind            = IRON_HIR_STMT_FREE;
    s->span            = span;
    s->free_stmt.value = value;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_spawn(IronHIR_Module *mod, const char *handle_name,
                                    IronHIR_Block *body, const char *lifted_name,
                                    Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_spawn");
    memset(s, 0, sizeof(*s));
    s->kind               = IRON_HIR_STMT_SPAWN;
    s->span               = span;
    s->spawn.handle_name  = handle_name;
    s->spawn.body         = body;
    s->spawn.lifted_name  = lifted_name;
    return s;
}

IronHIR_Stmt *iron_hir_stmt_leak(IronHIR_Module *mod, IronHIR_Expr *value,
                                   Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_leak");
    memset(s, 0, sizeof(*s));
    s->kind        = IRON_HIR_STMT_LEAK;
    s->span        = span;
    s->leak.value  = value;
    return s;
}

/* Phase 28 ARENA-04 (Plan 28-04): `in <arena> { ... }` default-arena block. */
IronHIR_Stmt *iron_hir_stmt_in_arena(IronHIR_Module *mod, IronHIR_Expr *arena,
                                      IronHIR_Block *body, Iron_Span span) {
    IronHIR_Stmt *s = ARENA_ALLOC(mod->arena, IronHIR_Stmt);
    if (!s) iron_oom_abort("hir.c:iron_hir_stmt_in_arena");
    memset(s, 0, sizeof(*s));
    s->kind           = IRON_HIR_STMT_IN_ARENA;
    s->span           = span;
    s->in_arena.arena = arena;
    s->in_arena.body  = body;
    return s;
}

/* ── Expression constructors ─────────────────────────────────────────────── */

IronHIR_Expr *iron_hir_expr_int_lit(IronHIR_Module *mod, int64_t value,
                                      Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_int_lit");
    memset(e, 0, sizeof(*e));
    e->kind          = IRON_HIR_EXPR_INT_LIT;
    e->span          = span;
    e->type          = type;
    e->int_lit.value = value;
    return e;
}

IronHIR_Expr *iron_hir_expr_float_lit(IronHIR_Module *mod, double value,
                                        Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_float_lit");
    memset(e, 0, sizeof(*e));
    e->kind            = IRON_HIR_EXPR_FLOAT_LIT;
    e->span            = span;
    e->type            = type;
    e->float_lit.value = value;
    return e;
}

IronHIR_Expr *iron_hir_expr_string_lit(IronHIR_Module *mod, const char *value,
                                         Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_string_lit");
    memset(e, 0, sizeof(*e));
    e->kind             = IRON_HIR_EXPR_STRING_LIT;
    e->span             = span;
    e->type             = type;
    e->string_lit.value = value;
    return e;
}

IronHIR_Expr *iron_hir_expr_interp_string(IronHIR_Module *mod,
                                            IronHIR_Expr **parts, int part_count,
                                            Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_interp_string");
    memset(e, 0, sizeof(*e));
    e->kind                    = IRON_HIR_EXPR_INTERP_STRING;
    e->span                    = span;
    e->type                    = type;
    e->interp_string.parts      = parts;
    e->interp_string.part_count = part_count;
    return e;
}

IronHIR_Expr *iron_hir_expr_bool_lit(IronHIR_Module *mod, bool value,
                                       Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_bool_lit");
    memset(e, 0, sizeof(*e));
    e->kind           = IRON_HIR_EXPR_BOOL_LIT;
    e->span           = span;
    e->type           = type;
    e->bool_lit.value = value;
    return e;
}

IronHIR_Expr *iron_hir_expr_null_lit(IronHIR_Module *mod, Iron_Type *type,
                                       Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_null_lit");
    memset(e, 0, sizeof(*e));
    e->kind = IRON_HIR_EXPR_NULL_LIT;
    e->span = span;
    e->type = type;
    return e;
}

IronHIR_Expr *iron_hir_expr_ident(IronHIR_Module *mod, IronHIR_VarId var_id,
                                    const char *name, Iron_Type *type,
                                    Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_ident");
    memset(e, 0, sizeof(*e));
    e->kind           = IRON_HIR_EXPR_IDENT;
    e->span           = span;
    e->type           = type;
    e->ident.var_id   = var_id;
    e->ident.name     = name;
    return e;
}

IronHIR_Expr *iron_hir_expr_binop(IronHIR_Module *mod, IronHIR_BinOp op,
                                    IronHIR_Expr *left, IronHIR_Expr *right,
                                    Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_binop");
    memset(e, 0, sizeof(*e));
    e->kind        = IRON_HIR_EXPR_BINOP;
    e->span        = span;
    e->type        = type;
    e->binop.op    = op;
    e->binop.left  = left;
    e->binop.right = right;
    return e;
}

IronHIR_Expr *iron_hir_expr_unop(IronHIR_Module *mod, IronHIR_UnOp op,
                                   IronHIR_Expr *operand,
                                   Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_unop");
    memset(e, 0, sizeof(*e));
    e->kind          = IRON_HIR_EXPR_UNOP;
    e->span          = span;
    e->type          = type;
    e->unop.op       = op;
    e->unop.operand  = operand;
    return e;
}

IronHIR_Expr *iron_hir_expr_call(IronHIR_Module *mod, IronHIR_Expr *callee,
                                   IronHIR_Expr **args, int arg_count,
                                   Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_call");
    memset(e, 0, sizeof(*e));
    e->kind           = IRON_HIR_EXPR_CALL;
    e->span           = span;
    e->type           = type;
    e->call.callee    = callee;
    e->call.args      = args;
    e->call.arg_count = arg_count;
    return e;
}

IronHIR_Expr *iron_hir_expr_method_call(IronHIR_Module *mod, IronHIR_Expr *object,
                                          const char *method,
                                          IronHIR_Expr **args, int arg_count,
                                          Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_method_call");
    memset(e, 0, sizeof(*e));
    e->kind                   = IRON_HIR_EXPR_METHOD_CALL;
    e->span                   = span;
    e->type                   = type;
    e->method_call.object     = object;
    e->method_call.method     = method;
    e->method_call.args       = args;
    e->method_call.arg_count  = arg_count;
    return e;
}

IronHIR_Expr *iron_hir_expr_field_access(IronHIR_Module *mod, IronHIR_Expr *object,
                                           const char *field,
                                           Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_field_access");
    memset(e, 0, sizeof(*e));
    e->kind                = IRON_HIR_EXPR_FIELD_ACCESS;
    e->span                = span;
    e->type                = type;
    e->field_access.object = object;
    e->field_access.field  = field;
    return e;
}

IronHIR_Expr *iron_hir_expr_index(IronHIR_Module *mod, IronHIR_Expr *array,
                                    IronHIR_Expr *index,
                                    Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_index");
    memset(e, 0, sizeof(*e));
    e->kind        = IRON_HIR_EXPR_INDEX;
    e->span        = span;
    e->type        = type;
    e->index.array = array;
    e->index.index = index;
    return e;
}

IronHIR_Expr *iron_hir_expr_slice(IronHIR_Module *mod, IronHIR_Expr *array,
                                    IronHIR_Expr *start, IronHIR_Expr *end,
                                    Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_slice");
    memset(e, 0, sizeof(*e));
    e->kind        = IRON_HIR_EXPR_SLICE;
    e->span        = span;
    e->type        = type;
    e->slice.array = array;
    e->slice.start = start;
    e->slice.end   = end;
    return e;
}

IronHIR_Expr *iron_hir_expr_closure(IronHIR_Module *mod,
                                      IronHIR_Param *params, int param_count,
                                      Iron_Type *return_type, IronHIR_Block *body,
                                      Iron_Type *type, const char *lifted_name,
                                      Iron_CaptureEntry *captures, int capture_count,
                                      Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_closure");
    memset(e, 0, sizeof(*e));
    e->kind                        = IRON_HIR_EXPR_CLOSURE;
    e->span                        = span;
    e->type                        = type;
    e->closure.params              = params;
    e->closure.param_count         = param_count;
    e->closure.return_type         = return_type;
    e->closure.body                = body;
    e->closure.lifted_name         = lifted_name;
    e->closure.captures            = captures;
    e->closure.capture_count       = capture_count;
    e->closure.capture_var_ids     = NULL;
    e->closure.capture_reads       = NULL;
    return e;
}

IronHIR_Expr *iron_hir_expr_heap(IronHIR_Module *mod, IronHIR_Expr *inner,
                                   bool auto_free, bool escapes,
                                   Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_heap");
    memset(e, 0, sizeof(*e));
    e->kind           = IRON_HIR_EXPR_HEAP;
    e->span           = span;
    e->type           = type;
    e->heap.inner     = inner;
    e->heap.auto_free = auto_free;
    e->heap.escapes   = escapes;
    return e;
}

IronHIR_Expr *iron_hir_expr_rc(IronHIR_Module *mod, IronHIR_Expr *inner,
                                 Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_rc");
    memset(e, 0, sizeof(*e));
    e->kind     = IRON_HIR_EXPR_RC;
    e->span     = span;
    e->type     = type;
    e->rc.inner = inner;
    return e;
}

/* Phase 28 ARENA-03/05 (Plan 28-04): arena allocation constructor. */
IronHIR_Expr *iron_hir_expr_arena_alloc(IronHIR_Module *mod, IronHIR_Expr *inner,
                                         IronHIR_Expr *arena, bool allow_drop_skip,
                                         Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_arena_alloc");
    memset(e, 0, sizeof(*e));
    e->kind                      = IRON_HIR_EXPR_ARENA_ALLOC;
    e->span                      = span;
    e->type                      = type;
    e->arena_alloc.inner         = inner;
    e->arena_alloc.arena         = arena;
    e->arena_alloc.allow_drop_skip = allow_drop_skip;
    return e;
}

/* Phase 27 POL-08 (Plan 27-02): weak rc null constructor. No operands —
 * lowers to a literal NULL pointer at emit_c. */
IronHIR_Expr *iron_hir_expr_weak_rc_null(IronHIR_Module *mod,
                                          Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_weak_rc_null");
    memset(e, 0, sizeof(*e));
    e->kind = IRON_HIR_EXPR_WEAK_RC_NULL;
    e->span = span;
    e->type = type;
    return e;
}

/* Phase 27 POL-08 (Plan 27-02): rc_val.downgrade() → weak rc T. Receiver
 * is a strong rc; result is the same payload pointer with weak_count
 * bumped by the Plan 27-01 runtime. */
IronHIR_Expr *iron_hir_expr_weak_rc_downgrade(IronHIR_Module *mod,
                                               IronHIR_Expr *strong_rc_val,
                                               Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_weak_rc_downgrade");
    memset(e, 0, sizeof(*e));
    e->kind = IRON_HIR_EXPR_WEAK_RC_DOWNGRADE;
    e->span = span;
    e->type = type;
    e->weak_rc_downgrade.strong_rc_val = strong_rc_val;
    return e;
}

/* Phase 27 POL-09 (Plan 27-02): weak_val.upgrade() → T? (nullable strong).
 * Lowers to the Rust Arc canonical CAS loop in iron_rc_upgrade (Plan 27-01).
 * Returns NULL when strong_count has dropped to 0. */
IronHIR_Expr *iron_hir_expr_weak_rc_upgrade(IronHIR_Module *mod,
                                             IronHIR_Expr *weak_rc_val,
                                             Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_weak_rc_upgrade");
    memset(e, 0, sizeof(*e));
    e->kind = IRON_HIR_EXPR_WEAK_RC_UPGRADE;
    e->span = span;
    e->type = type;
    e->weak_rc_upgrade.weak_rc_val = weak_rc_val;
    return e;
}

IronHIR_Expr *iron_hir_expr_construct(IronHIR_Module *mod, Iron_Type *type,
                                        const char **field_names,
                                        IronHIR_Expr **field_values, int field_count,
                                        Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_construct");
    memset(e, 0, sizeof(*e));
    e->kind                   = IRON_HIR_EXPR_CONSTRUCT;
    e->span                   = span;
    e->type                   = type;
    e->construct.type         = type;
    e->construct.field_names  = field_names;
    e->construct.field_values = field_values;
    e->construct.field_count  = field_count;
    return e;
}

IronHIR_Expr *iron_hir_expr_array_lit(IronHIR_Module *mod, Iron_Type *elem_type,
                                        IronHIR_Expr **elements, int element_count,
                                        Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_array_lit");
    memset(e, 0, sizeof(*e));
    e->kind                     = IRON_HIR_EXPR_ARRAY_LIT;
    e->span                     = span;
    e->type                     = type;
    e->array_lit.elem_type      = elem_type;
    e->array_lit.elements       = elements;
    e->array_lit.element_count  = element_count;
    return e;
}

IronHIR_Expr *iron_hir_expr_await(IronHIR_Module *mod, IronHIR_Expr *handle,
                                    Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_await");
    memset(e, 0, sizeof(*e));
    e->kind             = IRON_HIR_EXPR_AWAIT;
    e->span             = span;
    e->type             = type;
    e->await_expr.handle = handle;
    return e;
}

IronHIR_Expr *iron_hir_expr_try(IronHIR_Module *mod, IronHIR_Expr *operand,
                                Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_try");
    memset(e, 0, sizeof(*e));
    e->kind             = IRON_HIR_EXPR_TRY;
    e->span             = span;
    e->type             = type;
    e->try_expr.operand = operand;
    mod->try_count++;
    return e;
}

IronHIR_Expr *iron_hir_expr_cast(IronHIR_Module *mod, IronHIR_Expr *value,
                                   Iron_Type *target_type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_cast");
    memset(e, 0, sizeof(*e));
    e->kind              = IRON_HIR_EXPR_CAST;
    e->span              = span;
    e->type              = target_type;
    e->cast.value        = value;
    e->cast.target_type  = target_type;
    return e;
}

bool iron_hir_type_is_never_null(const Iron_Type *t) {
    if (!t) return false;
    if (t->kind == IRON_TYPE_PTR) return !t->ptr.is_unchecked;
    return t->kind != IRON_TYPE_NULLABLE && t->kind != IRON_TYPE_ERROR &&
           t->kind != IRON_TYPE_NULL && t->kind != IRON_TYPE_RC &&
           t->kind != IRON_TYPE_WEAK_RC;
}

IronHIR_Expr *iron_hir_expr_is_null(IronHIR_Module *mod, IronHIR_Expr *value,
                                      Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_is_null");
    memset(e, 0, sizeof(*e));
    e->kind             = IRON_HIR_EXPR_IS_NULL;
    e->span             = span;
    e->type             = NULL;
    e->null_check.value = value;
    return e;
}

IronHIR_Expr *iron_hir_expr_is_not_null(IronHIR_Module *mod, IronHIR_Expr *value,
                                          Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_is_not_null");
    memset(e, 0, sizeof(*e));
    e->kind             = IRON_HIR_EXPR_IS_NOT_NULL;
    e->span             = span;
    e->type             = NULL;
    e->null_check.value = value;
    return e;
}

IronHIR_Expr *iron_hir_expr_func_ref(IronHIR_Module *mod, const char *func_name,
                                       Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_func_ref");
    memset(e, 0, sizeof(*e));
    e->kind                = IRON_HIR_EXPR_FUNC_REF;
    e->span                = span;
    e->type                = type;
    e->func_ref.func_name  = func_name;
    return e;
}

IronHIR_Expr *iron_hir_expr_parallel_for(IronHIR_Module *mod,
                                           IronHIR_VarId var_id,
                                           IronHIR_Expr *range,
                                           IronHIR_Block *body,
                                           Iron_Type *type, const char *lifted_name,
                                           Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_parallel_for");
    memset(e, 0, sizeof(*e));
    e->kind                          = IRON_HIR_EXPR_PARALLEL_FOR;
    e->span                          = span;
    e->type                          = type;
    e->parallel_for.var_id           = var_id;
    e->parallel_for.range            = range;
    e->parallel_for.body             = body;
    e->parallel_for.lifted_name      = lifted_name;
    return e;
}

IronHIR_Expr *iron_hir_expr_comptime(IronHIR_Module *mod, IronHIR_Expr *inner,
                                       Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_comptime");
    memset(e, 0, sizeof(*e));
    e->kind          = IRON_HIR_EXPR_COMPTIME;
    e->span          = span;
    e->type          = type;
    e->comptime.inner = inner;
    return e;
}

IronHIR_Expr *iron_hir_expr_is(IronHIR_Module *mod, IronHIR_Expr *value,
                                 Iron_Type *check_type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_is");
    memset(e, 0, sizeof(*e));
    e->kind                = IRON_HIR_EXPR_IS;
    e->span                = span;
    e->type                = NULL;
    e->is_check.value      = value;
    e->is_check.check_type = check_type;
    return e;
}

IronHIR_Expr *iron_hir_expr_enum_construct(IronHIR_Module *mod, Iron_Type *type,
                                             const char *enum_name,
                                             const char *variant_name,
                                             int variant_index,
                                             IronHIR_Expr **args, int arg_count,
                                             Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_enum_construct");
    memset(e, 0, sizeof(*e));
    e->kind                          = IRON_HIR_EXPR_ENUM_CONSTRUCT;
    e->span                          = span;
    e->type                          = type;
    e->enum_construct.type           = type;
    e->enum_construct.enum_name      = enum_name;
    e->enum_construct.variant_name   = variant_name;
    e->enum_construct.variant_index  = variant_index;
    e->enum_construct.args           = args;
    e->enum_construct.arg_count      = arg_count;
    return e;
}

IronHIR_Expr *iron_hir_expr_pattern(IronHIR_Module *mod,
                                      const char *enum_name,
                                      const char *variant_name,
                                      int variant_index,
                                      const char **binding_names,
                                      IronHIR_Expr **nested_patterns,
                                      int binding_count,
                                      Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_pattern");
    memset(e, 0, sizeof(*e));
    e->kind                          = IRON_HIR_EXPR_PATTERN;
    e->span                          = span;
    e->type                          = NULL; /* patterns have no value type */
    e->pattern.enum_name             = enum_name;
    e->pattern.variant_name          = variant_name;
    e->pattern.variant_index         = variant_index;
    e->pattern.binding_names         = binding_names;
    e->pattern.nested_patterns       = nested_patterns;
    e->pattern.binding_count         = binding_count;
    return e;
}

/* Phase 20 PTR-04/08/09 — &lvalue lowering + auto-address materialization.
 * Mirrors iron_hir_expr_unop shape (single sub-expr + operator-style tag).
 * gen_source is derived in hir_lower.c by walking to the outermost root
 * binding (OQ-C: field-pointer parent gen = outermost-allocation gen). */
IronHIR_Expr *iron_hir_expr_addr_of(IronHIR_Module *mod, IronHIR_Expr *target,
                                     IronHIR_GenSource gen_source,
                                     Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_addr_of");
    memset(e, 0, sizeof(*e));
    e->kind             = IRON_HIR_EXPR_ADDR_OF;
    e->span             = span;
    e->type             = type;
    e->addr_of.target     = target;
    e->addr_of.gen_source = gen_source;
    for (const IronHIR_Expr *at = target; at;) {
        if (at->kind == IRON_HIR_EXPR_IDENT) {
            if ((ptrdiff_t)at->ident.var_id < arrlen(mod->name_table))
                mod->name_table[at->ident.var_id].is_addressed = true;
            break;
        }
        at = at->kind == IRON_HIR_EXPR_FIELD_ACCESS ? at->field_access.object
           : at->kind == IRON_HIR_EXPR_INDEX        ? at->index.array
           : at->kind == IRON_HIR_EXPR_CAST         ? at->cast.value : NULL;
    }
    return e;
}

/* Phase 20 PTR-06 — auto-deref expansion at FIELD_ACCESS / METHOD_CALL on
 * *T receivers (read half) AND OQ-A write half (assignment-LHS field-access
 * on *unchecked T, lowered to DEREF + field-store). LIR side picks PTR_LOAD vs
 * PTR_STORE based on usage context. */
IronHIR_Expr *iron_hir_expr_deref(IronHIR_Module *mod, IronHIR_Expr *target,
                                   IronHIR_GenSource gen_source,
                                   Iron_Type *type, Iron_Span span) {
    IronHIR_Expr *e = ARENA_ALLOC(mod->arena, IronHIR_Expr);
    if (!e) iron_oom_abort("hir.c:iron_hir_expr_deref");
    memset(e, 0, sizeof(*e));
    e->kind             = IRON_HIR_EXPR_DEREF;
    e->span             = span;
    e->type             = type;
    e->deref.target     = target;
    e->deref.gen_source = gen_source;
    return e;
}

/* ── Ownership of expression results ─────────────────────────────────────── */

bool iron_hir_tuple_temp_name_moves(const char *name) {
    return name && strncmp(name, "__tuple_mv_", 11) == 0;
}

bool iron_hir_tuple_temp_moves(const IronHIR_Expr *base) {
    return base && base->kind == IRON_HIR_EXPR_IDENT &&
           iron_hir_tuple_temp_name_moves(base->ident.name);
}

bool iron_hir_map_get_lends(const IronHIR_Expr *e) {
    if (!e || e->kind != IRON_HIR_EXPR_METHOD_CALL || !e->method_call.method ||
        strcmp(e->method_call.method, "get") != 0 || !e->method_call.object)
        return false;
    const Iron_Type *t = e->method_call.object->type;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, "Map") == 0 && t->object.elem2 &&
           iron_type_map_value_lends(t->object.elem2);
}

/* A match subject, or the receiver of an expect() that moves, whose value
 * nothing else owns: a call, an await or an
 * enum construction, or a field or element read off one (`wrap().res`,
 * `make_list()[0]`), which lowering moves or copies out of the temporary.
 * A binding and a path rooted at one are owned by the binding;
 * `items.get(i)` on a list (and `m.get(k)` of a value holding a nocopy
 * part) lends the element, a field reached through a
 * pointer belongs to the pointee and an element of a view to its list. */
bool iron_hir_expr_is_owned_temporary(const IronHIR_Expr *e) {
    while (e && (e->kind == IRON_HIR_EXPR_FIELD_ACCESS || e->kind == IRON_HIR_EXPR_INDEX ||
                 e->kind == IRON_HIR_EXPR_CAST)) {
        const IronHIR_Expr *base = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? e->field_access.object
                                 : e->kind == IRON_HIR_EXPR_INDEX        ? e->index.array
                                                                         : e->cast.value;
        if (base && base->type &&
            ((e->kind == IRON_HIR_EXPR_FIELD_ACCESS && base->type->kind == IRON_TYPE_PTR) ||
             (e->kind == IRON_HIR_EXPR_INDEX && base->type->kind == IRON_TYPE_VIEW)))
            return false;
        e = base;
    }
    if (!e) return false;
    /* A value built where it is written is the statement's own as much as
     * a call's result is: a list literal (`[a, b][1]`), an object
     * construction (`Pair().b`) and a new `shared` handle
     * (`(shared Pair()).b`). Lowering reads a part of one out as a copy
     * and releases the rest, as it does for a call (#2913). */
    if (e->kind == IRON_HIR_EXPR_CALL || e->kind == IRON_HIR_EXPR_AWAIT ||
        e->kind == IRON_HIR_EXPR_ENUM_CONSTRUCT || e->kind == IRON_HIR_EXPR_TRY ||
        e->kind == IRON_HIR_EXPR_ARRAY_LIT || e->kind == IRON_HIR_EXPR_CONSTRUCT ||
        e->kind == IRON_HIR_EXPR_RC)
        return true;
    if (e->kind != IRON_HIR_EXPR_METHOD_CALL || !e->method_call.method) return false;
    if (iron_hir_map_get_lends(e)) return false;   /* the table's own value (#1313) */
    const IronHIR_Expr *recv = e->method_call.object;
    if (recv && recv->type && recv->type->kind == IRON_TYPE_ARRAY &&
        (strcmp(e->method_call.method, "get") == 0 ||
         strcmp(e->method_call.method, "get_unchecked") == 0))
        return false;
    return true;
}

bool iron_hir_expr_is_borrowed_elem(const IronHIR_Expr *e) {
    if (!e || e->kind != IRON_HIR_EXPR_METHOD_CALL || !e->method_call.method) return false;
    /* `m.get(k)` on a Map hands out an owned copy (#193), not a view,
     * unless the value holds an interface or nocopy part: then it lends in
     * place, like a list element (#1313). */
    if (iron_hir_map_get_lends(e)) return true;
    if (e->method_call.object && e->method_call.object->type &&
        e->method_call.object->type->kind != IRON_TYPE_ARRAY) return false;
    return strcmp(e->method_call.method, "get") == 0 ||
           strcmp(e->method_call.method, "get_unchecked") == 0;
}

/* `xs.view()`, `xs.view_mut()` and `s.bytes()`, written or made for a view
 * parameter. */
static bool iron_hir_makes_view(const IronHIR_Expr *e) {
    return e && e->kind == IRON_HIR_EXPR_METHOD_CALL && e->method_call.object &&
           (e->method_call.intrinsic == IRON_INTR_LIST_VIEW ||
            e->method_call.intrinsic == IRON_INTR_LIST_VIEW_MUT ||
            e->method_call.intrinsic == IRON_INTR_STRING_BYTES);
}

/* Whether `e` takes a view of a list or a String an expression made. */
bool iron_hir_view_of_temporary(const IronHIR_Expr *e) {
    return iron_hir_makes_view(e) && !iron_hir_expr_is_place(e->method_call.object);
}

/* A `for` loop or a `match` reads what a map's `get` lends for as long as
 * its body runs, not for the statement that evaluates it (#1523): each
 * lending `get` on the way to the value (`m.get(k)`, `m.get(k).items`,
 * `m.get(k).get(j)`) keeps its table pinned until the scope the caller
 * opened ends. A list or a String an expression made whose view is on the
 * way (`rows().view()[0]`) is kept as long (#2705). Returns whether there is
 * one of either. */
bool iron_hir_scope_map_loans(IronHIR_Expr *e) {
    bool any = false;
    while (e) {
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) e = e->field_access.object;
        else if (e->kind == IRON_HIR_EXPR_INDEX) e = e->index.array;
        else if (e->kind == IRON_HIR_EXPR_METHOD_CALL && iron_hir_expr_is_borrowed_elem(e)) {
            if (iron_hir_map_get_lends(e)) {
                e->method_call.scoped_loan = true;
                any = true;
            }
            e = e->method_call.object;
        } else if (e->kind == IRON_HIR_EXPR_METHOD_CALL &&
                   (e->method_call.intrinsic == IRON_INTR_VIEW_SLICE ||
                    e->method_call.intrinsic == IRON_INTR_VIEW_AS_READ)) {
            e = e->method_call.object;
        } else if (iron_hir_view_of_temporary(e)) {
            e->method_call.scoped_loan = true;
            any = true;
            break;
        } else if (iron_hir_makes_view(e)) {
            e = e->method_call.object;
        } else break;
    }
    return any;
}

bool iron_hir_expr_is_place(const IronHIR_Expr *e) {
    /* An element of a moving tuple temporary is owned by whoever reads it:
     * the tuple is only taken apart (`val (a, b) = f()`, every position
     * bound, see hir_lower.c), and the temporary is never dropped. An
     * element of a tuple binding is a place like any field. */
    if (e && e->kind == IRON_HIR_EXPR_FIELD_ACCESS && e->field_access.object &&
        e->field_access.object->type &&
        e->field_access.object->type->kind == IRON_TYPE_TUPLE &&
        iron_hir_tuple_temp_moves(e->field_access.object))
        return false;
    /* A cast (an interface view, an unwrap) of a place still names it. */
    while (e && (e->kind == IRON_HIR_EXPR_FIELD_ACCESS || e->kind == IRON_HIR_EXPR_INDEX ||
                 e->kind == IRON_HIR_EXPR_CAST)) {
        /* A field reached through a pointer belongs to the pointee, even
         * when a call produced the pointer. */
        if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS && e->field_access.object &&
            e->field_access.object->type && e->field_access.object->type->kind == IRON_TYPE_PTR)
            return true;
        /* A view borrows its elements even when the descriptor is temporary. */
        if (e->kind == IRON_HIR_EXPR_INDEX && e->index.array &&
            e->index.array->type && e->index.array->type->kind == IRON_TYPE_VIEW)
            return true;
        e = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? e->field_access.object
          : e->kind == IRON_HIR_EXPR_INDEX        ? e->index.array
                                                   : e->cast.value;
    }
    /* A value read through a pointer is the pointee's: the pointer owns
     * nothing, and neither does whoever reads through it (#2395). */
    return e && (e->kind == IRON_HIR_EXPR_IDENT || e->kind == IRON_HIR_EXPR_DEREF ||
                 iron_hir_expr_is_borrowed_elem(e));
}
