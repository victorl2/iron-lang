/* hir_lower.c — AST-to-HIR lowering pass.
 *
 * Converts a fully-analyzed Iron AST (Iron_Program) into an IronHIR_Module.
 * This is a three-pass implementation:
 *
 *   Pass 1 (lower_module_decls_hir): register func/method signatures in the
 *           HIR module; record top-level val/var decls (global_decls_map).
 *   Pass 2 (lower_func_bodies_hir):  lower each function/method body.
 *   Pass 2.5 (synthesize_module_init_hir): build __iron_module_init for the
 *           referenced module globals + publish module->globals.
 *   Pass 3 (lower_lift_pending_hir): lift lambda/spawn/pfor to top-level HIR
 *           functions.
 *
 * HIR preserves high-level structure (structured control flow, named variables,
 * closures, string interpolation) with only four desugarings:
 *   1. Elif chains → nested if-in-else
 *   2. For-range integer loops → while
 *   3. Compound assignments (+=, -=, *=, /=) → binop + assign
 *   4. String interpolation kept as IRON_HIR_EXPR_INTERP_STRING (no lowering)
 */

#include "hir/hir_lower.h"
#include "analyzer/list_ownership.h"
#include "analyzer/global_order.h"
#include "analyzer/typecheck.h"
#include "analyzer/view_check.h"
#include "analyzer/intrinsics.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

/* The array of a HIR node, built here with arrput: moved into the module's
 * arena, which frees it with the node (#1642). Nothing adds to it later. */
#define HIR_ARR(mod, arr) iron_arena_arr_adopt((mod)->arena, (void *)(arr), sizeof *(arr))

/* ── Lift descriptor ─────────────────────────────────────────────────────── */

typedef enum {
    LIFT_LAMBDA,
    LIFT_SPAWN,
    LIFT_PARALLEL_FOR
} LiftKind;

typedef struct {
    LiftKind           kind;
    Iron_Node         *ast_node;        /* the lambda/spawn/pfor AST node */
    const char        *lifted_name;     /* assigned name (__lambda_N, etc.) */
    const char        *enclosing_func;  /* name of the function containing this */
    /* Capture info for spawn/pfor: populated in Pass 2 while outer scope is live */
    IronHIR_VarId     *capture_var_ids; /* stb_ds array: outer-scope VarIds */
    IronHIR_CaptureReads capture_reads; /* captures that are a read of the variable, or NULL */
    Iron_CaptureEntry *captures;        /* capture metadata (name, type, is_mutable) */
    int                capture_count;
    /* Phase 22 OQ-04 / READ-08: carries the enclosing readonly context bit
     * forward from queue site to lift Pass 3. Plan 22-03 will define
     * IronHIR_Func.is_readonly and consume this bit at lift time
     * (lower_lift_pending_hir ~line 2027). */
    bool               is_readonly_context;
} LiftPending;

/* ── Per-scope frame type ────────────────────────────────────────────────── */
/* Each frame is a stb_ds hash map: name -> VarId */
typedef struct { char *key; IronHIR_VarId value; } ScopeFrame;

/* ── Lowering context ────────────────────────────────────────────────────── */

typedef struct {
    /* Inputs */
    Iron_Program    *program;
    Iron_Scope      *global_scope;
    Iron_DiagList   *diags;

    /* Output being built */
    IronHIR_Module  *module;

    /* Current function being lowered */
    IronHIR_Func    *current_func;

    /* Current block being populated */
    IronHIR_Block   *current_block;

    /* Lexical scope stack: stb_ds array of ScopeFrame* (hash maps) */
    ScopeFrame     **scope_stack;   /* stb_ds array */
    int              scope_depth;

    /* Defer stack: stb_ds array of IronHIR_Block* arrays */
    IronHIR_Block ***defer_stacks;
    int              defer_depth;
    /* The deferred statements of each defer scope as they were written,
     * parallel to defer_stacks: what a `return x` asks about (#2743). */
    Iron_Node     ***defer_nodes;
    int              function_scope_depth;

    /* Pending lifts (lambdas, spawns, parallel-for) */
    LiftPending     *pending_lifts;  /* stb_ds array */
    int              lift_counter;   /* for generating unique names */

    /* Current enclosing function name (for lifted function naming) */
    const char      *current_func_name;

    /* Phase 22 OQ-04: readonly flag of the current enclosing function/method;
     * set by lower_func_body_hir / lower_method_body_hir; consumed by the
     * lambda-queue site to populate LiftPending.is_readonly_context for
     * Plan 22-03's IronHIR_Func.is_readonly assignment. */
    bool             current_func_is_readonly;
    /* True while lowering the direct target of an assignment: a narrowed
     * T? identifier there is the slot itself, not its unwrapped payload. */
    bool             lowering_assign_target;
    /* True while lowering the body of the setter the parser makes for a
     * `pub var` field (`self.f = _v`). */
    bool             in_synth_setter;
    bool             in_synth_getter;

    /* Type match bindings (#179): a binding var that is a read-only view
     * of the subject's payload. Each use lowers to CAST(subject, T). */
    struct { IronHIR_VarId key; struct { IronHIR_VarId subj; const char *subj_name;
             Iron_Type *subj_type; Iron_Type *target;
             /* The arm's view statement when the subject is a local
              * binding (#2019): it collects the reads. */
             IronHIR_Stmt *view; } value; } *type_views;
    /* The one payload binding of a match arm -> the binding that holds the
     * subject for the match alone (`__match_subj`), which it can move out
     * of (#2245). */
    struct { IronHIR_VarId key; IronHIR_VarId value; } *payload_owners;
    /* The bindings of value matches that live in a counted cell (a `var`
     * a closure writes), declared and not yet given their value: see
     * finish_boxed_match_result. */
    struct { Iron_VarDecl *decl; IronHIR_VarId hidden; int depth; IronHIR_Func *func; } *boxed_results;

    /* The variable of a collection loop over a list or a view: its HIR type
     * is the iterable's, this is the element's (#2227). */
    struct { IronHIR_VarId key; Iron_Type *value; } *loop_elems;

    /* The expressions of the place of the compound assignment being lowered
     * that were evaluated ahead of it, and the temporary each is in
     * (ca_evaluate): stb_ds array, empty everywhere else. */
    struct { Iron_Node *node; IronHIR_Expr *once; } *ca_operands;

    /* ── Module-level globals (2026-07 remediation: true module storage) ──
     * Replaces the old per-function materialization scheme (immutable
     * pure-init globals re-LET per referencing function; everything else
     * E0951). Pass 1 records EVERY top-level val/var here; references are
     * lowered as marker idents (var_id == IRON_HIR_VAR_INVALID + name, see
     * IronHIR_Global in hir.h) and the set of ACTUALLY REFERENCED globals is
     * accumulated in global_active_set. synthesize_module_init_hir() then
     * builds `__iron_module_init` (declaration-order initializer assignments)
     * and publishes module->globals for hir_to_lir/emit_c.
     *   global_decls_map:  name -> AST decl node (Iron_ValDecl and
     *                      Iron_VarDecl share the {span,kind,name,type_ann,
     *                      init,declared_type} prefix; mutability = node kind).
     *   global_decl_order: declaration-order list of the same names.
     *   global_active_set: name -> 1 once referenced (directly, via a
     *                      filtered lambda/spawn capture, or transitively
     *                      from another active global's initializer). */
    struct { char *key; Iron_Node *value; } *global_decls_map;
    const char                             **global_decl_order; /* stb_ds array */
    /* The package words of the library stubs' `__iron_library_init_`
     * declarations, in order (stb_ds array). */
    const char                             **library_inits;
    struct { char *key; int value; }        *global_active_set;

    /* Phase 28 ARENA-05 (Plan 28-04): lexical `in arena {}` nesting depth.
     * Incremented on entry to an Iron_InArenaBlock body, decremented on exit.
     * A bare `heap T(...)` lowered while depth > 0 becomes an arena allocation
     * against the TLS-current arena (arena_expr NULL); outside any block it
     * stays a plain IRON_HIR_EXPR_HEAP. */
    int              in_arena_depth;

    /* A named function used as a value (`apply(twice, 4)`, `val f = twice`)
     * becomes a closure over a thunk `__fnref_<name>` with no captures;
     * one thunk per function. The callee of a call is not a value use. */
    struct { char *key; int value; } *fnref_thunks;
    bool             lowering_callee;

    /* User functions whose own name would collide with a name the compiler
     * generates (#481): a method (`sq_area` for Sq.area), a global, a
     * lifted or runtime name, a type-derived helper. Their HIR (and so C)
     * name is a fresh one; see plan_user_func_names. Keyed by the
     * declaration and by the source name. */
    struct { Iron_Node *key; const char *value; } *func_renames;
    struct { char *key; const char *value; } *func_renames_by_name;
} IronHIR_LowerCtx;

/* ── Forward declarations ────────────────────────────────────────────────── */

static IronHIR_Stmt *lower_stmt_hir(IronHIR_LowerCtx *ctx, Iron_Node *node);
static IronHIR_Expr *lower_expr_hir(IronHIR_LowerCtx *ctx, Iron_Node *node);
static void lower_block_hir(IronHIR_LowerCtx *ctx, Iron_Block *block,
                             IronHIR_Block *out);

/* Iron_ExprNode lives in src/parser/ast.h now (Phase 66 PROT-01). expr_type()
 * below uses the shared typedef — the layout is compile-time-enforced there. */

static Iron_Type *expr_type(Iron_Node *node) {
    if (!node) return NULL;
    return ((Iron_ExprNode *)node)->resolved_type;
}

/* ── Scope management ────────────────────────────────────────────────────── */

static void push_scope(IronHIR_LowerCtx *ctx) {
    ScopeFrame *frame = NULL;  /* empty stb_ds hash map */
    arrput(ctx->scope_stack, frame);
    ctx->scope_depth++;
}

static void pop_scope(IronHIR_LowerCtx *ctx) {
    if (ctx->scope_depth <= 0) return;
    ctx->scope_depth--;
    ScopeFrame *frame = ctx->scope_stack[ctx->scope_depth];
    shfree(frame);
    ctx->scope_stack[ctx->scope_depth] = NULL;
    arrsetlen(ctx->scope_stack, ctx->scope_depth);
}

static void declare_var(IronHIR_LowerCtx *ctx, const char *name,
                        IronHIR_VarId id) {
    if (ctx->scope_depth <= 0) return;
    shput(ctx->scope_stack[ctx->scope_depth - 1], name, id);
}

/* The HIR name of a binding declared in the body being lowered. Inside a
 * lifted lambda, a local that shadows one of the lambda's captures
 * (`val v = v + 1`) gets a name of its own, so that dumps and the names
 * --debug gives the C variables tell the two apart. What makes a variable
 * a capture is IronHIR_VarInfo.capture, not its name. Lookups still use
 * the source name (declare_var). */
static const char *hir_local_name(IronHIR_LowerCtx *ctx, const char *name) {
    IronHIR_Func *fn = ctx->current_func;
    if (!name || !fn || fn->capture_count <= 0 || !fn->captures) return name;
    bool clash = false;
    for (int i = 0; i < fn->capture_count; i++)
        if (fn->captures[i].name && strcmp(fn->captures[i].name, name) == 0) clash = true;
    if (!clash) return name;
    char buf[160];
    snprintf(buf, sizeof(buf), "%s__in%d", name, (int)arrlen(ctx->module->name_table));
    char *out = iron_arena_strdup(ctx->module->arena, buf, strlen(buf));
    return out ? out : name;
}

/* The declared type of a HIR variable (its binding's type). */
static Iron_Type *hir_var_type(IronHIR_Module *mod, IronHIR_VarId id) {
    for (ptrdiff_t i = arrlen(mod->name_table) - 1; i >= 0; i--)
        if (mod->name_table[i].id == id) return mod->name_table[i].type;
    return NULL;
}

static IronHIR_VarId lookup_var(IronHIR_LowerCtx *ctx, const char *name) {
    for (int d = ctx->scope_depth - 1; d >= 0; d--) {
        ptrdiff_t idx = shgeti(ctx->scope_stack[d], name);
        if (idx >= 0) return ctx->scope_stack[d][idx].value;
    }
    return IRON_HIR_VAR_INVALID;
}

/* A binding declared `decl` and narrowed by the checker to `narrowed` is
 * read through a view of its payload: an interface binding (or optional
 * interface) narrowed by `x is T` (#179). Shared by locals and globals. */
static bool narrowed_is_iface_view(Iron_Type *decl, Iron_Type *narrowed) {
    Iron_Type *base = decl && decl->kind == IRON_TYPE_NULLABLE ? decl->nullable.inner : decl;
    return base && base->kind == IRON_TYPE_INTERFACE && narrowed && narrowed != decl &&
           (narrowed->kind == IRON_TYPE_OBJECT ||
            (narrowed->kind == IRON_TYPE_INTERFACE &&
             narrowed->interface.decl != base->interface.decl));
}

/* A captured binding is stored in the environment as it is stored outside:
 * a `T?` narrowed at its first use in the body is still a `T?`, whatever
 * binds it (loop variable, destructure, match payload; #2332). */
static void capture_keeps_optional(IronHIR_LowerCtx *ctx, Iron_CaptureEntry *cap,
                                   IronHIR_VarId vid) {
    if (!cap || vid == IRON_HIR_VAR_INVALID) return;
    Iron_Type *st = hmgeti(ctx->loop_elems, vid) >= 0
        ? hmget(ctx->loop_elems, vid) : hir_var_type(ctx->module, vid);
    if (st && st->kind == IRON_TYPE_NULLABLE) cap->type = st;
}

/* A read of the binding `var_id` of a type match arm: the subject, seen as
 * the type the arm names. */
static IronHIR_Expr *type_view_read(IronHIR_LowerCtx *ctx, IronHIR_VarId var_id, Iron_Span span) {
    IronHIR_Module *mod = ctx->module;
    __typeof__(ctx->type_views[0].value) tv = hmget(ctx->type_views, var_id);
    IronHIR_Expr *subj = iron_hir_expr_ident(mod, tv.subj, tv.subj_name, tv.subj_type, span);
    if (tv.view) {
        IronHIR_ViewUse *use = iron_arena_alloc(mod->arena, sizeof(*use), _Alignof(IronHIR_ViewUse));
        if (!use) iron_oom_abort("hir_lower.c: type view use");
        use->expr = subj;
        use->next = tv.view->let.view_uses;
        tv.view->let.view_uses = use;
    }
    return iron_hir_expr_cast(mod, subj, tv.target, span);
}

/* What a variable narrowed by `x is T` is captured by (#2503). The variable
 * holds the interface value and the environment what the capture sees, a
 * `T`: that is read through a view of the payload, as the binding of a type
 * match arm is. NULL for any other variable (a `var` that is captured is not
 * narrowed, E0348). */
static IronHIR_Expr *narrowed_iface_read(IronHIR_LowerCtx *ctx, Iron_CaptureEntry *cap,
                                         IronHIR_VarId vid, Iron_Span span) {
    if (vid == IRON_HIR_VAR_INVALID || cap->is_mutable) return NULL;
    Iron_Type *st = hmgeti(ctx->loop_elems, vid) >= 0
        ? hmget(ctx->loop_elems, vid) : hir_var_type(ctx->module, vid);
    if (!narrowed_is_iface_view(st, cap->type)) return NULL;
    return iron_hir_expr_cast(ctx->module, iron_hir_expr_ident(ctx->module, vid, cap->name, st, span),
                              cap->type, span);
}

/* The variable `id` is captured: what reads it by its address in another
 * function is not seen where it is declared (hir_to_lir.c, loop_track_captured). */
static void note_captured_var(IronHIR_LowerCtx *ctx, IronHIR_VarId id) {
    if (id != IRON_HIR_VAR_INVALID && (ptrdiff_t)id < arrlen(ctx->module->name_table))
        ctx->module->name_table[id].is_captured = true;
}

/* The bindings of the enclosing scope that a lambda, a task or a parallel
 * loop captures. The binding of a type match arm has no storage: it is
 * captured as a read of the subject (`*reads`), and the subject is the
 * variable the capture names (#1930: the capture named the binding, which
 * no code had given a value). */
static IronHIR_VarId *resolve_captures(IronHIR_LowerCtx *ctx, Iron_CaptureEntry *captures,
                                       int count, Iron_Span span, IronHIR_CaptureReads *reads) {
    IronHIR_VarId *ids = NULL;
    *reads = NULL;
    for (int c = 0; captures && c < count; c++) {
        IronHIR_VarId vid = lookup_var(ctx, captures[c].name);
        capture_keeps_optional(ctx, &captures[c], vid);
        bool arm = vid != IRON_HIR_VAR_INVALID && ctx->type_views && hmgeti(ctx->type_views, vid) >= 0;
        IronHIR_Expr *read = arm ? type_view_read(ctx, vid, span)
                                 : narrowed_iface_read(ctx, &captures[c], vid, span);
        if (read) {
            if (!*reads) {
                *reads = (IronHIR_Expr **)iron_arena_alloc(
                    ctx->module->arena, (size_t)count * sizeof(IronHIR_Expr *), _Alignof(IronHIR_Expr *));
                if (!*reads) iron_oom_abort("hir_lower.c:resolve_captures");
                memset(*reads, 0, (size_t)count * sizeof(IronHIR_Expr *));
            }
            (*reads)[c] = read;
            if (arm) vid = hmget(ctx->type_views, vid).subj;
        }
        arrput(ids, vid);
        note_captured_var(ctx, vid);
    }
    return HIR_ARR(ctx->module, ids);
}

/* ── Defer management ────────────────────────────────────────────────────── */

static void push_defer_scope_hir(IronHIR_LowerCtx *ctx) {
    ctx->defer_depth++;
    while ((int)arrlen(ctx->defer_stacks) < ctx->defer_depth) {
        IronHIR_Block **empty = NULL;
        arrput(ctx->defer_stacks, empty);
    }
    ctx->defer_stacks[ctx->defer_depth - 1] = NULL;
    while ((int)arrlen(ctx->defer_nodes) < ctx->defer_depth) {
        Iron_Node **none = NULL;
        arrput(ctx->defer_nodes, none);
    }
    ctx->defer_nodes[ctx->defer_depth - 1] = NULL;
}

/* Is `value` a binding that a deferred statement of an enclosing block,
 * registered before this point, names? Those statements run after a
 * `return` has read its value. */
static bool deferred_names_value(IronHIR_LowerCtx *ctx, Iron_Node *value) {
    if (!value || value->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)value;
    for (int d = 0; d < ctx->defer_depth && d < (int)arrlen(ctx->defer_nodes); d++)
        for (int i = 0; i < (int)arrlen(ctx->defer_nodes[d]); i++)
            if (iron_ast_names_binding(ctx->defer_nodes[d][i], id->resolved_sym, id->name))
                return true;
    return false;
}

static void pop_defer_scope_hir(IronHIR_LowerCtx *ctx) {
    if (ctx->defer_depth <= 0) return;
    ctx->defer_depth--;
    arrfree(ctx->defer_stacks[ctx->defer_depth]);
    ctx->defer_stacks[ctx->defer_depth] = NULL;
    if (ctx->defer_depth < (int)arrlen(ctx->defer_nodes)) {
        arrfree(ctx->defer_nodes[ctx->defer_depth]);
        ctx->defer_nodes[ctx->defer_depth] = NULL;
    }
}

/* ── Module-level global helpers (2026-07 remediation) ───────────────────── */

/* Insert a stmt at a fixed position in a block (used by the module-init
 * synthesis to keep initializer assignments in declaration order even when a
 * dependency is discovered late). */
static void hir_block_insert_stmt_at(IronHIR_Block *block, int pos,
                                     IronHIR_Stmt *stmt) {
    if (!block || !stmt) return;
    int n = (int)arrlen(block->stmts);
    if (pos < 0) pos = 0;
    if (pos > n) pos = n;
    /* Append + shift instead of stb_ds arrins (its expansion trips
     * -Werror=sign-compare under gcc; same avoidance as lir_optimize.c). */
    arrput(block->stmts, stmt);
    for (int i = (int)arrlen(block->stmts) - 1; i > pos; i--)
        block->stmts[i] = block->stmts[i - 1];
    block->stmts[pos] = stmt;
    block->stmt_count = (int)arrlen(block->stmts);
}

/* Where a declaration's `//iron:fusible` hint is written: the directive's
 * line, or the declaration itself for the older `@fusible`. */
static Iron_Span fusible_hint_span(Iron_Span decl, const Iron_Directive *dirs, int count) {
    for (int i = 0; i < count; i++) {
        if (dirs[i].key && dirs[i].value && strcmp(dirs[i].key, "iron") == 0 &&
            strncmp(dirs[i].value, "fusible", 7) == 0 && !dirs[i].trailing) {
            Iron_Span sp = iron_span_make(decl.filename, dirs[i].line, 1, dirs[i].line, 1);
            return sp;
        }
    }
    return decl;
}

/* Mark a module-level binding as referenced. Only active globals get a
 * file-scope static + an initializer assignment in __iron_module_init —
 * unreferenced stdlib constants (e.g. the raylib color table) stay out of
 * the generated C exactly as under the old lazy scheme. */
static void activate_global(IronHIR_LowerCtx *ctx, const char *name) {
    if (!name) return;
    if (shgeti(ctx->global_active_set, name) < 0) {
        shput(ctx->global_active_set, (char *)name, 1);
    }
}

/* Build the marker ident that represents a module-global reference in HIR:
 * var_id == IRON_HIR_VAR_INVALID + the global's name (see IronHIR_Global in
 * hir.h). hir_verify admits invalid-id idents, and hir_to_lir resolves the
 * name against module->globals. */
static IronHIR_Expr *make_global_ident(IronHIR_LowerCtx *ctx, const char *name,
                                       Iron_Type *type, Iron_Span span) {
    activate_global(ctx, name);
    return iron_hir_expr_ident(ctx->module, IRON_HIR_VAR_INVALID, name,
                               type, span);
}

/* Resolved-type fallback for a global reference: prefer the reference site's
 * typecheck annotation, else the declaration's resolved type. A name bound
 * by a destructuring `val (a, b) = e` has its component of the tuple. */
static Iron_Type *global_decl_type(Iron_Node *decl, const char *name) {
    if (!decl) return NULL;
    /* Iron_ValDecl and Iron_VarDecl share the {span, kind, name, type_ann,
     * init, declared_type} prefix — cast through Iron_ValDecl. */
    Iron_ValDecl *vd = (Iron_ValDecl *)decl;
    if (decl->kind == IRON_NODE_VAL_DECL && vd->binding_count > 0) {
        Iron_Type *t = vd->declared_type;
        for (int i = 0; name && i < vd->binding_count; i++)
            if (vd->binding_names[i] && strcmp(vd->binding_names[i], name) == 0)
                return t && t->kind == IRON_TYPE_TUPLE && i < t->tuple.elem_count
                           ? t->tuple.elem_types[i] : NULL;
        return NULL;
    }
    return vd->declared_type;
}

/* A `T?` binding narrowed to `T` by a null check reads its payload. */
static bool narrowed_is_unwrap(Iron_Type *decl, Iron_Type *narrowed) {
    return decl && decl->kind == IRON_TYPE_NULLABLE && narrowed &&
           narrowed->kind != IRON_TYPE_NULLABLE && narrowed->kind != IRON_TYPE_NULL &&
           narrowed->kind != IRON_TYPE_ERROR;
}

/* The binding itself, where a null check or a type test narrowed it: what is
 * freed is its allocation (#2800). */
static IronHIR_Expr *narrowed_binding(IronHIR_Expr *e) {
    while (e && e->kind == IRON_HIR_EXPR_CAST && e->cast.value &&
           (e->cast.value->kind == IRON_HIR_EXPR_CAST || e->cast.value->kind == IRON_HIR_EXPR_IDENT))
        e = e->cast.value;
    return e;
}

static bool global_is_destructure(Iron_Node *decl) {
    return decl && decl->kind == IRON_NODE_VAL_DECL &&
           ((Iron_ValDecl *)decl)->binding_count > 0;
}

/* Whether a global is declared in a library's stub: it is defined, and
 * initialized, in the library's archive (#1612). */
static bool global_decl_is_library(const Iron_Node *decl) {
    return decl && iron_origin_is_library_stub(decl->span.filename);
}

/* The initializer the module runs for a global. A global of a library's
 * stub has none here: where the stub writes one it is the value the
 * library's constant has, for a use as a size. */
static Iron_Node *global_decl_init(Iron_Node *decl) {
    if (!decl || global_decl_is_library(decl)) return NULL;
    return ((Iron_ValDecl *)decl)->init;
}

static bool g_lower_archive = false;
static char g_archive_word[256];

/* The private globals a generic body in the stub needs. Keep these
 * per binding: a destructuring can export just one of its names. */
static struct { char *key; int value; } *g_stub_globals;

void iron_hir_lower_set_archive(const char *package, const char **private_globals) {
    shfree(g_stub_globals);
    for (ptrdiff_t i = 0; i < arrlen(private_globals); i++)
        shput(g_stub_globals, (char *)private_globals[i], 1);
    g_lower_archive = package != NULL;
    iron_origin_package_word(package, g_archive_word, sizeof(g_archive_word));
}

/* Whether a global of the program is defined even when nothing reads it:
 * one with an initializer (manual 5.7; the standard library's stay lazy),
 * and in a library archive every `pub` one, which the programs that use
 * the stub link by name. */
static bool global_decl_always_active(Iron_Node *decl) {
    if (!decl) return false;
    /* A library archive whose package imports nothing has no standard
     * library file to tell its own from: every file but a stub is its own. */
    int origin = iron_stdlib_origin_classify(decl->span.filename);
    if (origin < 0 && g_lower_archive && !global_decl_is_library(decl)) origin = 0;
    if (origin != 0) return false;
    if (global_decl_init(decl)) return true;
    bool is_pub = decl->kind == IRON_NODE_VAR_DECL ? ((Iron_VarDecl *)decl)->is_pub
                                                   : ((Iron_ValDecl *)decl)->is_pub;
    /* A bare var has no initializer and the library may never use it. */
    return g_lower_archive && (is_pub || (g_stub_globals && decl->kind == IRON_NODE_VAR_DECL &&
        shgeti(g_stub_globals, ((Iron_VarDecl *)decl)->name) >= 0));
}

/* Remove module-global names from a capture list (compacts in place; returns
 * the new count). The AST capture analyzer (capture.c) records ANY resolved
 * outer IRON_SYM_VARIABLE — including top-level bindings. With true module
 * storage a global is reachable from every function (including lifted
 * lambda/spawn/parallel-for bodies) through its file-scope static, so
 * capturing it would (a) snapshot a stale value for `val`-captures and
 * (b) dangle for mutable captures (there is no enclosing stack slot to point
 * at). A name is treated as a global capture only when it does NOT resolve in
 * the enclosing lexical scope (a shadowing local of the same name remains a
 * genuine capture). Compaction mutates the AST-owned array, which is exactly
 * what every downstream consumer (HIR closure expr, LiftPending, LIR
 * MAKE_CLOSURE metadata, emit_c env synthesis) aliases — so all stay
 * consistent. Idempotent: re-lowering the same node re-runs the filter on
 * the already-compacted list. */
static int filter_global_captures(IronHIR_LowerCtx *ctx,
                                  Iron_CaptureEntry *caps, int count) {
    if (!caps || count <= 0) return count;
    int w = 0;
    for (int c = 0; c < count; c++) {
        const char *nm = caps[c].name;
        bool is_global_ref = nm &&
            lookup_var(ctx, nm) == IRON_HIR_VAR_INVALID &&
            shgeti(ctx->global_decls_map, nm) >= 0;
        if (is_global_ref) {
            activate_global(ctx, nm);
            continue;
        }
        if (w != c) caps[w] = caps[c];
        w++;
    }
    return w;
}

/* ── Resolve type annotation to Iron_Type* ───────────────────────────────── */

static Iron_Type *resolve_type_ann(IronHIR_LowerCtx *ctx, Iron_Node *ann_node) {
    if (!ann_node) return iron_type_make_primitive(IRON_TYPE_VOID);
    if (ann_node->kind != IRON_NODE_TYPE_ANNOTATION) return NULL;
    Iron_TypeAnnotation *ta = (Iron_TypeAnnotation *)ann_node;
    if (ta->simd_type) return ta->simd_type;
    if (ta->is_pointer) {
        Iron_Type *elem = resolve_type_ann(ctx, ta->pointer_pointee);
        if (!elem) return NULL;
        Iron_Type *ptr = iron_type_make_ptr(ctx->module->arena, elem, ta->is_unchecked);
        return ptr && ta->is_nullable ? iron_type_make_nullable(ctx->module->arena, ptr) : ptr;
    }

    Iron_Type *base = NULL;

    /* Phase 59 01d: tuple type annotation — (T0, T1, ...) */
    if (ta->is_tuple) {
        int n = ta->tuple_elem_count;
        Iron_Type **elem_types = (Iron_Type **)iron_arena_alloc(
            ctx->module->arena, sizeof(Iron_Type *) * (size_t)n,
            _Alignof(Iron_Type *));
        if (!elem_types) iron_oom_abort("hir_lower.c:resolve_type_ann tuple_elems");
        for (int i = 0; i < n; i++) {
            elem_types[i] = ta->tuple_elems
                ? resolve_type_ann(ctx, ta->tuple_elems[i])
                : iron_type_make_primitive(IRON_TYPE_ERROR);
            if (!elem_types[i]) {
                elem_types[i] = iron_type_make_primitive(IRON_TYPE_ERROR);
            }
        }
        Iron_Type *tt = iron_type_make_tuple(ctx->module->arena, elem_types, n);
        /* `(A, B)?` (#1479); keep in step with typecheck's resolve_type_annotation. */
        return tt && ta->is_nullable ? iron_type_make_nullable(ctx->module->arena, tt) : tt;
    }

    /* Phase 33: func-type annotation — func(T1, T2) -> R */
    if (ta->is_func) {
        Iron_Type **param_types = NULL;
        int param_count = ta->func_param_count;
        if (param_count > 0) {
            param_types = (Iron_Type **)iron_arena_alloc(
                ctx->module->arena,
                (size_t)param_count * sizeof(Iron_Type *),
                _Alignof(Iron_Type *));
            if (!param_types) iron_oom_abort("hir_lower.c:resolve_type_ann func_params");
            for (int i = 0; i < param_count; i++) {
                param_types[i] = resolve_type_ann(ctx, ta->func_params[i]);
            }
        }
        Iron_Type *ret = ta->func_return
            ? resolve_type_ann(ctx, ta->func_return)
            : iron_type_make_primitive(IRON_TYPE_VOID);
        base = iron_type_make_func(ctx->module->arena, param_types, param_count, ret);
        if (ta->is_nullable && base) {
            base = iron_type_make_nullable(ctx->module->arena, base);
        }
        if (ta->is_array && base) {
            base = iron_type_make_array(ctx->module->arena, base, -1, false);
        }
        return base;
    }

    /* Phase 27 POL-08: `weak T`. The parser zeroes the wrapper annotation and
     * sets only is_weak_rc + weak_rc_inner, leaving `name` NULL, so this arm has
     * to come before the name dispatch below — otherwise a method parameter of
     * type `weak T` reaches strcmp(NULL) and segfaults the compiler.
     * Function parameters happened to escape it: build_hir_params_named reuses
     * the types the typechecker already resolved, and only method params
     * (lower_module_decls_hir) re-resolve the raw annotation. Mirrors
     * resolve_type_annotation in typecheck.c. */
    if (ta->is_weak_rc) {
        Iron_Type *inner_t = ta->weak_rc_inner
            ? resolve_type_ann(ctx, ta->weak_rc_inner)
            : iron_type_make_primitive(IRON_TYPE_ERROR);
        if (!inner_t) inner_t = iron_type_make_primitive(IRON_TYPE_ERROR);
        Iron_Type *wt = iron_type_make_weak_rc(ctx->module->arena, inner_t);
        return wt ? wt : iron_type_make_primitive(IRON_TYPE_ERROR);
    }

    if (ta->is_array && ta->array_elem_ann) {
        Iron_Type *elem = resolve_type_ann(ctx, ta->array_elem_ann);
        if (!elem) return NULL;
        Iron_Type *arr = iron_type_make_array(ctx->module->arena, elem, -1, ta->bounded);
        if (arr && ta->is_nullable)
            arr = iron_type_make_nullable(ctx->module->arena, arr);
        return arr;
    }

    if (ta->is_rc) {
        Iron_Type *inner_t = ta->rc_inner
            ? resolve_type_ann(ctx, ta->rc_inner)
            : iron_type_make_primitive(IRON_TYPE_ERROR);
        if (!inner_t) inner_t = iron_type_make_primitive(IRON_TYPE_ERROR);
        /* `shared T?` is the optional handle, as the checker resolves it
         * (#1306): no handle to an optional is built from an annotation. */
        if (inner_t->kind == IRON_TYPE_NULLABLE && inner_t->nullable.inner) {
            Iron_Type *rt = iron_type_make_rc(ctx->module->arena, inner_t->nullable.inner);
            Iron_Type *nt = rt ? iron_type_make_nullable(ctx->module->arena, rt) : NULL;
            return nt ? nt : iron_type_make_primitive(IRON_TYPE_ERROR);
        }
        Iron_Type *rt = iron_type_make_rc(ctx->module->arena, inner_t);
        return rt ? rt : iron_type_make_primitive(IRON_TYPE_ERROR);
    }

    /* Any shape that reaches the name dispatch without a name is a gap in the
     * arms above; report it as unresolved instead of dereferencing NULL. */
    if (!ta->name) return NULL;

    if (strcmp(ta->name, "Int") == 0)         base = iron_type_make_primitive(IRON_TYPE_INT);
    else if (strcmp(ta->name, "Float") == 0)  base = iron_type_make_primitive(IRON_TYPE_FLOAT);
    else if (strcmp(ta->name, "Bool") == 0)   base = iron_type_make_primitive(IRON_TYPE_BOOL);
    else if (strcmp(ta->name, "String") == 0) base = iron_type_make_primitive(IRON_TYPE_STRING);
    else if (strcmp(ta->name, "Void") == 0)   base = iron_type_make_primitive(IRON_TYPE_VOID);
    else if (strcmp(ta->name, "Int8") == 0)   base = iron_type_make_primitive(IRON_TYPE_INT8);
    else if (strcmp(ta->name, "Int16") == 0)  base = iron_type_make_primitive(IRON_TYPE_INT16);
    else if (strcmp(ta->name, "Int32") == 0)  base = iron_type_make_primitive(IRON_TYPE_INT32);
    else if (strcmp(ta->name, "Int64") == 0)  base = iron_type_make_primitive(IRON_TYPE_INT64);
    else if (strcmp(ta->name, "UInt") == 0)   base = iron_type_make_primitive(IRON_TYPE_UINT);
    else if (strcmp(ta->name, "UInt8") == 0)  base = iron_type_make_primitive(IRON_TYPE_UINT8);
    else if (strcmp(ta->name, "UInt16") == 0) base = iron_type_make_primitive(IRON_TYPE_UINT16);
    else if (strcmp(ta->name, "UInt32") == 0) base = iron_type_make_primitive(IRON_TYPE_UINT32);
    else if (strcmp(ta->name, "UInt64") == 0) base = iron_type_make_primitive(IRON_TYPE_UINT64);
    else if (strcmp(ta->name, "Float32") == 0) base = iron_type_make_primitive(IRON_TYPE_FLOAT32);
    else if (strcmp(ta->name, "Float64") == 0) base = iron_type_make_primitive(IRON_TYPE_FLOAT64);
    else {
        /* Named type: search program declarations */
        if (ctx->program) {
            for (int i = 0; i < ctx->program->decl_count; i++) {
                Iron_Node *decl = ctx->program->decls[i];
                if (decl->kind == IRON_NODE_OBJECT_DECL) {
                    Iron_ObjectDecl *od = (Iron_ObjectDecl *)decl;
                    if (strcmp(od->name, ta->name) == 0) {
                        base = iron_type_make_object(ctx->module->arena, od);
                        break;
                    }
                } else if (decl->kind == IRON_NODE_ENUM_DECL) {
                    Iron_EnumDecl *ed = (Iron_EnumDecl *)decl;
                    if (strcmp(ed->name, ta->name) == 0) {
                        base = iron_type_make_enum(ctx->module->arena, ed);
                        break;
                    }
                } else if (decl->kind == IRON_NODE_INTERFACE_DECL) {
                    Iron_InterfaceDecl *id = (Iron_InterfaceDecl *)decl;
                    if (strcmp(id->name, ta->name) == 0) {
                        base = iron_type_make_interface(ctx->module->arena, id);
                        break;
                    }
                }
            }
        }
    }

    /* On a list annotation (`[Int]?`) the `?` is the list's (the parser
     * routes `[Int?]` through array_elem_ann). */
    if (ta->is_nullable && !ta->is_array && base) {
        base = iron_type_make_nullable(ctx->module->arena, base);
    }
    if (ta->is_array && base) {
        int size = -1;
        /* size node not used here for simplicity */
        base = iron_type_make_array(ctx->module->arena, base, size, false);
        if (ta->is_nullable && base)
            base = iron_type_make_nullable(ctx->module->arena, base);
    }
    return base;
}

/* A signature parameter's type: the checker's resolution when it has one.
 * Method params used to be re-resolved by resolve_type_ann, which does not
 * know pointer types, so `other: *T` on a method lowered to void*. */
static Iron_Type *param_type_hir(IronHIR_LowerCtx *ctx, Iron_Param *ap) {
    if (ap->resolved_type && ap->resolved_type->kind != IRON_TYPE_ERROR)
        return ap->resolved_type;
    return resolve_type_ann(ctx, ap->type_ann);
}

/* ── Build HIR param array from AST params ───────────────────────────────── */

static IronHIR_Param *build_hir_params_named(IronHIR_LowerCtx *ctx,
                                               Iron_Node **params,
                                               int param_count,
                                               const char *func_name) {
    if (param_count == 0) return NULL;

    /* Try to get pre-resolved param types from the global-scope function symbol.
     * The type checker runs before HIR lowering and resolves generic type annotations
     * (e.g. Option[Int]) into monomorphized Iron_Type objects.  We use these
     * resolved types instead of re-resolving from the raw type annotation, which
     * would lose the generic instantiation information. */
    Iron_Type **resolved_types = NULL;
    if (func_name && ctx->global_scope) {
        Iron_Symbol *fsym = iron_scope_lookup_any(ctx->global_scope, func_name);
        if (fsym && fsym->type && fsym->type->kind == IRON_TYPE_FUNC &&
            fsym->type->func.param_count == param_count) {
            resolved_types = fsym->type->func.param_types;
        }
    }

    IronHIR_Param *arr = (IronHIR_Param *)iron_arena_alloc(
        ctx->module->arena,
        (size_t)param_count * sizeof(IronHIR_Param),
        _Alignof(IronHIR_Param));
    if (!arr) iron_oom_abort("hir_lower.c:build_hir_params_named");
    for (int p = 0; p < param_count; p++) {
        Iron_Param *ap = (Iron_Param *)params[p];
        Iron_Type  *pt;
        if (resolved_types && resolved_types[p]) {
            pt = resolved_types[p];  /* use type-checker resolved type */
        } else {
            pt = param_type_hir(ctx, ap);
        }
        arr[p].name   = ap->name;
        arr[p].type   = pt;
        /* var_id assigned later when we push func scope */
        arr[p].var_id = IRON_HIR_VAR_INVALID;
    }
    return arr;
}

/* Backwards-compat wrapper — no function name, no global-scope lookup */
static IronHIR_Param *build_hir_params(IronHIR_LowerCtx *ctx,
                                        Iron_Node **params, int param_count) {
    return build_hir_params_named(ctx, params, param_count, NULL);
}

/* Generation source for `&operand`. Heap-allocated bindings carry
 * IRON_HIR_GEN_HEAP so the deref-side runtime check calls
 * iron_check_pointer_gen (header-based) rather than
 * iron_check_stack_pointer_gen (TLS-based), which is what use-after-free
 * detection needs (SAFE-01). */
static IronHIR_GenSource addr_gen_source(Iron_Node *operand);

/* Generation source for a read through a pointer valued expression: the
 * `&operand` it is, or the one its binding was initialized with. */
static IronHIR_GenSource ptr_gen_source(Iron_Node *e) {
    if (!e) return IRON_HIR_GEN_STACK;
    if (e->kind == IRON_NODE_UNARY && (int)((Iron_UnaryExpr *)e)->op == IRON_OP_IMPLICIT_ADDRESS)
        return addr_gen_source(((Iron_UnaryExpr *)e)->operand);
    if (e->kind == IRON_NODE_IDENT) {
        Iron_Ident *id = (Iron_Ident *)e;
        Iron_Node *decl = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
        Iron_Node *init = NULL;
        if (decl && decl->kind == IRON_NODE_VAL_DECL) init = ((Iron_ValDecl *)decl)->init;
        else if (decl && decl->kind == IRON_NODE_VAR_DECL) init = ((Iron_VarDecl *)decl)->init;
        if (init && init->kind == IRON_NODE_UNARY &&
            (int)((Iron_UnaryExpr *)init)->op == IRON_OP_IMPLICIT_ADDRESS)
            return addr_gen_source(((Iron_UnaryExpr *)init)->operand);
    }
    return IRON_HIR_GEN_STACK;
}

/* Pointees an interpolation can print directly. */
static bool type_is_scalar_pointee(const Iron_Type *t) {
    switch ((int)t->kind) {
        case IRON_TYPE_INT: case IRON_TYPE_INT8: case IRON_TYPE_INT16:
        case IRON_TYPE_INT32: case IRON_TYPE_INT64:
        case IRON_TYPE_UINT: case IRON_TYPE_UINT8: case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32: case IRON_TYPE_UINT64:
        case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT32: case IRON_TYPE_FLOAT64:
        case IRON_TYPE_BOOL: case IRON_TYPE_STRING:
            return true;
        default:
            return false;
    }
}

static IronHIR_GenSource addr_gen_source(Iron_Node *operand) {
    if (operand && operand->kind == IRON_NODE_IDENT) {
        Iron_Ident *id = (Iron_Ident *)operand;
        if (id->resolved_sym && id->resolved_sym->decl_node) {
            Iron_Node *decl = id->resolved_sym->decl_node;
            Iron_Node *init_node = NULL;
            if (decl->kind == IRON_NODE_VAL_DECL) {
                init_node = ((Iron_ValDecl *)decl)->init;
            } else if (decl->kind == IRON_NODE_VAR_DECL) {
                init_node = ((Iron_VarDecl *)decl)->init;
            }
            if (init_node && init_node->kind == IRON_NODE_HEAP) {
                return IRON_HIR_GEN_HEAP;
            }
        }
    }
    return IRON_HIR_GEN_STACK;
}

/* `assert(cond)` calling the builtin (not a user function named assert). */
static bool is_builtin_assert_without_msg(Iron_CallExpr *ce) {
    if (!ce || ce->arg_count != 1 || !ce->callee ||
        ce->callee->kind != IRON_NODE_IDENT) return false;
    Iron_Ident *id = (Iron_Ident *)ce->callee;
    return id->name && strcmp(id->name, "assert") == 0 &&
           (!id->resolved_sym || !id->resolved_sym->decl_node);
}

/* ── Find HIR func by name ───────────────────────────────────────────────── */

static IronHIR_Func *find_hir_func(IronHIR_Module *mod, const char *name) {
    return iron_hir_module_find_func(mod, name);
}

/* ── User function names (#481) ──────────────────────────────────────────
 * A user function is emitted as Iron_<name>, the namespace the compiler
 * also fills with methods (Iron_<type>_<method>, the type lowercased up to
 * its first underscore), globals (Iron_g_<name>), type-derived helpers
 * (Iron_Optional_T, Iron_<Iface>_from_<T>, ...), and names it keeps
 * verbatim (lifted __lambda_N, iron_* runtime calls). A function whose name
 * could be one of those gets a fresh name instead, so a user name never
 * takes a generated one: `func sq_area` next to `Sq.area` was one HIR
 * function with one of the two bodies lost. */

/* The HIR name of method `type_name.method_name`. */
static void method_hir_name(char *out, size_t cap, const char *type_name,
                            const char *method_name) {
    snprintf(out, cap, "%s_%s", type_name, method_name);
    for (int ci = 0; out[ci] && out[ci] != '_'; ci++)
        if (out[ci] >= 'A' && out[ci] <= 'Z') out[ci] = (char)(out[ci] + ('a' - 'A'));
}

/* The HIR name of the function of `md`, a method or a block. */
static void method_decl_hir_name(char *out, size_t cap, const Iron_MethodDecl *md) {
    /* (The suffix begins with the `_` that method_hir_name writes.) */
    method_hir_name(out, cap, md->type_name,
                    md->is_copy ? &IRON_COPY_BLOCK_SUFFIX[1] : md->method_name);
}

typedef struct { char *key; int value; } NameSet;

static bool user_func_name_reserved(const char *n, NameSet *methods, NameSet *users) {
    static const char *const prefixes[] = {
        "__", "lambda_", "spawn_", "parallel_", "iron_", "Iron_", "g_",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++)
        if (strncmp(n, prefixes[i], strlen(prefixes[i])) == 0) return true;
    /* Types and the helpers derived from them start upper case. */
    if (n[0] >= 'A' && n[0] <= 'Z') return true;
    if (shgeti(methods, n) >= 0) return true;
    return users && shgeti(users, n) >= 0;
}

/* A free function in an archive needs the same name when lowered from
 * the stub, regardless of the methods in either build (#1624). Public
 * names share the program's namespace. Private ones belong to a package
 * (#1719), including those a generic body in its stub calls. The length
 * separates the package word from the function even at an underscore.
 * No source identifier or method name starts with @. */
static const char *archive_func_name(IronHIR_LowerCtx *ctx, Iron_FuncDecl *fd,
                                     const char *word) {
    size_t len = strlen(word);
    size_t cap = strlen(fd->name) + len + 32;
    char *name = iron_arena_alloc(ctx->module->arena, cap, 1);
    if (!name) iron_oom_abort("hir_lower.c:archive_func_name");
    if (fd->is_pub) snprintf(name, cap, "@lib_%s", fd->name);
    else snprintf(name, cap, "@lib%zu_%s_%s", len, word, fd->name);
    return name;
}

static void plan_user_func_names(IronHIR_LowerCtx *ctx) {
    NameSet *methods = NULL, *users = NULL;
    struct { char *key; const char *value; } *packages = NULL;
    sh_new_strdup(methods);   /* keys are copied: method names are built in a buffer */
    sh_new_strdup(users);
    sh_new_strdup(ctx->func_renames_by_name);
    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *d = ctx->program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_METHOD_DECL) {
            Iron_MethodDecl *md = (Iron_MethodDecl *)d;
            if (!md->type_name || !md->method_name) continue;
            char mn[512];
            method_hir_name(mn, sizeof(mn), md->type_name, md->method_name);
            shput(methods, mn, 1);
        } else if (d->kind == IRON_NODE_FUNC_DECL && ((Iron_FuncDecl *)d)->name) {
            const char *name = ((Iron_FuncDecl *)d)->name;
            shput(users, name, 1);
            /* A packed stub may have been renamed. Its initialization
             * carries the archive's package word, independent of its path. */
            if (iron_origin_is_stub_library_init(d->span.filename, name))
                shput(packages, (char *)d->span.filename, name + sizeof(IRON_STUB_LIBRARY_INIT) - 1);
        }
    }
    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *d = ctx->program->decls[i];
        if (!d || d->kind != IRON_NODE_FUNC_DECL) continue;
        Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
        if (!fd->name || fd->is_extern || fd->is_test || strcmp(fd->name, "main") == 0)
            continue;
        const char *word = NULL;
        if (packages && iron_origin_is_library_stub(fd->span.filename)) {
            /* A generic body instantiated here belongs to this build,
             * even when it has no statements. */
            if (!fd->is_generic_instance && fd->body && fd->body->kind == IRON_NODE_BLOCK &&
                ((Iron_Block *)fd->body)->stmt_count == 0)
                word = shget(packages, fd->span.filename);
        } else if (g_lower_archive && iron_stdlib_origin_classify(fd->span.filename) != 1) {
            word = g_archive_word;
        }
        if (word) {
            const char *name = archive_func_name(ctx, fd, word);
            hmput(ctx->func_renames, d, name);
            shput(ctx->func_renames_by_name, fd->name, name);
            continue;
        }
        /* Empty stubs of the runtime keep their C names. */
        if (fd->body && fd->body->kind == IRON_NODE_BLOCK &&
            ((Iron_Block *)fd->body)->stmt_count == 0 &&
            iron_stdlib_origin_is_stub_file(fd->span.filename))
            continue;
        if (!user_func_name_reserved(fd->name, methods, NULL))
            continue;
        /* `u` prefixes until the name is free: lower case, so it is no
         * type's, and checked against every method and function name. */
        size_t n = strlen(fd->name);
        char *fresh = NULL;
        for (int k = 1; k < 64; k++) {
            char *cand = (char *)iron_arena_alloc(ctx->module->arena, n + (size_t)k + 1, 1);
            if (!cand) iron_oom_abort("hir_lower.c:plan_user_func_names");
            memset(cand, 'u', (size_t)k);
            memcpy(cand + k, fd->name, n + 1);
            if (!user_func_name_reserved(cand, methods, users)) { fresh = cand; break; }
        }
        if (!fresh) continue;
        shput(users, fresh, 1);
        hmput(ctx->func_renames, d, fresh);
        shput(ctx->func_renames_by_name, fd->name, fresh);
    }
    shfree(methods);
    shfree(users);
    shfree(packages);
}

/* The HIR name of user function `fd`. */
static const char *user_func_hir_name(IronHIR_LowerCtx *ctx, Iron_FuncDecl *fd) {
    ptrdiff_t i = hmgeti(ctx->func_renames, (Iron_Node *)fd);
    return i >= 0 ? ctx->func_renames[i].value : fd->name;
}

/* The HIR name a reference to the function `id` names. */
static const char *func_ref_hir_name(IronHIR_LowerCtx *ctx, Iron_Ident *id) {
    if (!ctx->func_renames) return id->name;
    Iron_Node *decl = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    if (decl) {
        ptrdiff_t i = hmgeti(ctx->func_renames, decl);
        if (i >= 0) return ctx->func_renames[i].value;
        if (decl->kind == IRON_NODE_FUNC_DECL) return id->name;
    }
    ptrdiff_t j = shgeti(ctx->func_renames_by_name, id->name);
    return j >= 0 ? ctx->func_renames_by_name[j].value : id->name;
}

/* ─────────────────────────────────────────────────────────────────────────── */
/* ── Statement lowering ──────────────────────────────────────────────────── */
/* ─────────────────────────────────────────────────────────────────────────── */

/* Map AST binary operator token to HIR binary op */
static IronHIR_BinOp ast_op_to_hir_binop(Iron_OpKind op) {
    switch ((int)op) {
        case IRON_TOK_PLUS:       return IRON_HIR_BINOP_ADD;
        case IRON_TOK_MINUS:      return IRON_HIR_BINOP_SUB;
        case IRON_TOK_STAR:       return IRON_HIR_BINOP_MUL;
        case IRON_TOK_SLASH:      return IRON_HIR_BINOP_DIV;
        case IRON_TOK_PERCENT:    return IRON_HIR_BINOP_MOD;
        case IRON_TOK_EQUALS:     return IRON_HIR_BINOP_EQ;
        case IRON_TOK_NOT_EQUALS: return IRON_HIR_BINOP_NEQ;
        case IRON_TOK_LESS:       return IRON_HIR_BINOP_LT;
        case IRON_TOK_LESS_EQ:    return IRON_HIR_BINOP_LTE;
        case IRON_TOK_GREATER:    return IRON_HIR_BINOP_GT;
        case IRON_TOK_GREATER_EQ: return IRON_HIR_BINOP_GTE;
        case IRON_TOK_AND:        return IRON_HIR_BINOP_AND;
        case IRON_TOK_OR:         return IRON_HIR_BINOP_OR;
        case IRON_TOK_SHL:        return IRON_HIR_BINOP_SHL;
        case IRON_TOK_SHR:        return IRON_HIR_BINOP_SHR;
        case IRON_TOK_AMP:        return IRON_HIR_BINOP_BAND;
        case IRON_TOK_PIPE:       return IRON_HIR_BINOP_BOR;
        case IRON_TOK_CARET:      return IRON_HIR_BINOP_BXOR;
        /* AUDIT-02 #2 fix: previously defaulted silently to ADD, masking
         * upstream parser-recovery bugs. Non-binary tokens reach this arm
         * only when parser error recovery produced a malformed BinaryExpr;
         * the fallback lets HIR lowering proceed so later passes emit a
         * coherent diagnostic instead of crashing. */
        /* -Wswitch-enum opt-out: Iron_TokenKind has ~80 values; only
         * infix-operator tokens are legal as Iron_OpKind here. */
        default:                  return IRON_HIR_BINOP_ADD; /* fallback */
    }
}

/* Map compound-assign token to base binop token */
static Iron_OpKind compound_assign_base_op(Iron_OpKind op) {
    switch ((int)op) {
        case IRON_TOK_PLUS_ASSIGN:   return IRON_TOK_PLUS;
        case IRON_TOK_MINUS_ASSIGN:  return IRON_TOK_MINUS;
        case IRON_TOK_STAR_ASSIGN:   return IRON_TOK_STAR;
        case IRON_TOK_SLASH_ASSIGN:  return IRON_TOK_SLASH;
        case IRON_TOK_SHL_ASSIGN:    return IRON_TOK_SHL;
        case IRON_TOK_SHR_ASSIGN:    return IRON_TOK_SHR;
        case IRON_TOK_AMP_ASSIGN:    return IRON_TOK_AMP;
        case IRON_TOK_PIPE_ASSIGN:   return IRON_TOK_PIPE;
        case IRON_TOK_CARET_ASSIGN:  return IRON_TOK_CARET;
        /* AUDIT-02 #3 fix: non-compound-assign tokens silently mapped to
         * PLUS. They are not legal callers of this helper, so the fallback
         * is defensive — a wrong mapping here shows up as a type error
         * downstream. */
        /* -Wswitch-enum opt-out: Iron_TokenKind has ~80 values; only the
         * compound-assign tokens are legal inputs. */
        default:                     return IRON_TOK_PLUS;
    }
}

static bool is_compound_assign(Iron_OpKind op) {
    return op == IRON_TOK_PLUS_ASSIGN  ||
           op == IRON_TOK_MINUS_ASSIGN ||
           op == IRON_TOK_STAR_ASSIGN  ||
           op == IRON_TOK_SLASH_ASSIGN ||
           op == IRON_TOK_SHL_ASSIGN   ||
           op == IRON_TOK_SHR_ASSIGN   ||
           op == IRON_TOK_AMP_ASSIGN   ||
           op == IRON_TOK_PIPE_ASSIGN  ||
           op == IRON_TOK_CARET_ASSIGN;
}

/* The expression `e` reads a part of, for a path that starts elsewhere: a
 * field, an element (also one `get` of a list lends), a cast, what a
 * pointer refers to. NULL when the path starts at `e`. */
static IronHIR_Expr **subject_path_step(IronHIR_Expr *e) {
    IronHIR_Expr **next = NULL;
    if (!e) return NULL;
    if (e->kind == IRON_HIR_EXPR_FIELD_ACCESS) next = &e->field_access.object;
    else if (e->kind == IRON_HIR_EXPR_INDEX) next = &e->index.array;
    else if (e->kind == IRON_HIR_EXPR_CAST) next = &e->cast.value;
    else if (e->kind == IRON_HIR_EXPR_DEREF) next = &e->deref.target;
    else if (iron_hir_expr_is_borrowed_elem(e)) next = &e->method_call.object;
    return next && *next ? next : NULL;
}

static bool type_is_view_or_pointer(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW);
}

/* `heap P(..)`, also in an arena: it has the type of its value and is a
 * handle to it. */
static bool expr_makes_heap_object(const IronHIR_Expr *e) {
    return e && (e->kind == IRON_HIR_EXPR_HEAP || e->kind == IRON_HIR_EXPR_ARENA_ALLOC);
}

/* Whether reading `e` again runs nothing: a constant, a binding, or a path
 * from a binding whose indexes are such. */
static bool subject_path_reads_only(IronHIR_Expr *e) {
    for (int guard = 0; e && guard < 256; guard++) {
        if (e->kind == IRON_HIR_EXPR_IDENT || e->kind == IRON_HIR_EXPR_INT_LIT ||
            e->kind == IRON_HIR_EXPR_FLOAT_LIT || e->kind == IRON_HIR_EXPR_BOOL_LIT ||
            e->kind == IRON_HIR_EXPR_STRING_LIT || e->kind == IRON_HIR_EXPR_NULL_LIT ||
            e->kind == IRON_HIR_EXPR_FUNC_REF)
            return true;
        const IronHIR_Expr *ix = e->kind == IRON_HIR_EXPR_INDEX ? e->index.index
                               : e->kind == IRON_HIR_EXPR_METHOD_CALL && e->method_call.arg_count == 1
                                     ? e->method_call.args[0] : NULL;
        if (ix && ix->kind != IRON_HIR_EXPR_INT_LIT && ix->kind != IRON_HIR_EXPR_IDENT) return false;
        IronHIR_Expr **next = subject_path_step(e);
        if (!next) return false;
        e = *next;
    }
    return false;
}

/* `x == null` or `x != null` where x is never null: the answer is known, and
 * x is still evaluated when that may do something. A call that changes
 * something or stops the program (`xs.pop() != null`, `m.get(k) != null`)
 * was left out with the comparison. */
static IronHIR_Expr *lower_never_null_test(IronHIR_Module *mod, IronHIR_Expr *x, bool eq,
                                           Iron_Span span) {
    const IronHIR_Expr *root = x;
    for (int guard = 0; root && guard < 256; guard++) {
        if (root->kind == IRON_HIR_EXPR_FIELD_ACCESS) root = root->field_access.object;
        else if (root->kind == IRON_HIR_EXPR_CAST) root = root->cast.value;
        else break;
    }
    bool reads_only = root && (root->kind == IRON_HIR_EXPR_IDENT ||
        root->kind == IRON_HIR_EXPR_INT_LIT || root->kind == IRON_HIR_EXPR_FLOAT_LIT ||
        root->kind == IRON_HIR_EXPR_BOOL_LIT || root->kind == IRON_HIR_EXPR_STRING_LIT ||
        root->kind == IRON_HIR_EXPR_FUNC_REF);
    if (reads_only)
        return iron_hir_expr_bool_lit(mod, !eq, iron_type_make_primitive(IRON_TYPE_BOOL), span);
    return eq ? iron_hir_expr_is_null(mod, x, span) : iron_hir_expr_is_not_null(mod, x, span);
}

/* `val name = *at` in the block of the match; `*at` then names it. */
static void subject_bind(IronHIR_LowerCtx *ctx, IronHIR_Expr **at, const char *name,
                         IronHIR_Block **blk, Iron_Span span) {
    IronHIR_Module *mod = ctx->module;
    Iron_Type *t = (*at)->type;
    if (!*blk) *blk = iron_hir_block_create(mod);
    IronHIR_VarId v = iron_hir_alloc_var(mod, name, t, false);
    iron_hir_block_add_stmt(*blk, iron_hir_stmt_let(mod, v, t, *at, false, span));
    *at = iron_hir_expr_ident(mod, v, name, t, span);
}

/* A lock guard of the standard library: its lock is held for as long as it
 * lives, and what it points into belongs to the lock. By the exact names: a
 * program's own `DeskGuard` may own what a pointer refers to. */
static bool type_is_lock_guard(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
    const char *n = t->object.decl->name;
    return strcmp(n, "MutexGuard") == 0 || strcmp(n, "RWReadGuard") == 0 ||
           strcmp(n, "RWWriteGuard") == 0;
}

/* Binds in `*blk` the temporaries that what the path `*at` starts at is a
 * view of, or a pointer into. Through a call that returns a view or a
 * pointer the walk goes on in its receiver, and in its arguments: the view
 * it was given (a list or a String that is a temporary is refused there,
 * E0370), or an object that owns what a pointer can refer to (a `Box`).
 * What is written before a bound operand is evaluated before it. */
static void subject_bind_sources(IronHIR_LowerCtx *ctx, IronHIR_Expr **at, IronHIR_Block **blk,
                                 Iron_Span span, int depth) {
    if (depth > 64) return;
    for (IronHIR_Expr **next; (next = subject_path_step(*at)) != NULL;) at = next;
    IronHIR_Expr *e = *at;
    if (expr_makes_heap_object(e)) {
        subject_bind(ctx, at, "__match_owner", blk, span);
        return;
    }
    if (!type_is_view_or_pointer(e->type)) {
        if (iron_hir_expr_is_owned_temporary(e)) subject_bind(ctx, at, "__match_owner", blk, span);
        return;
    }
    IronHIR_Expr **ops[33];
    int n = 0;
    if (e->kind == IRON_HIR_EXPR_METHOD_CALL) {
        ops[n++] = &e->method_call.object;
        for (int i = 0; i < e->method_call.arg_count && n < 33; i++) ops[n++] = &e->method_call.args[i];
    } else if (e->kind == IRON_HIR_EXPR_CALL) {
        for (int i = 0; i < e->call.arg_count && n < 33; i++) ops[n++] = &e->call.args[i];
    }
    int done = 0;       /* the operands before this one are evaluated */
    for (int i = 0; i < n; i++) {
        IronHIR_Expr *op = *ops[i];
        if (!op || !op->type) continue;
        bool receiver = i == 0 && e->kind == IRON_HIR_EXPR_METHOD_CALL;
        bool source = receiver || type_is_view_or_pointer(op->type) ||
                      (e->type->kind == IRON_TYPE_PTR && !type_is_lock_guard(op->type) &&
                       iron_type_kept_nocopy_part(op->type));
        if (!source || subject_path_reads_only(op)) continue;
        IronHIR_Block *own = NULL;
        subject_bind_sources(ctx, ops[i], &own, span, depth + 1);
        if (!own) continue;
        if (!*blk) *blk = iron_hir_block_create(ctx->module);
        for (; done < i; done++) {
            IronHIR_Expr *before = *ops[done];
            if (before && before->type && !subject_path_reads_only(before) &&
                !iron_hir_expr_is_place(before))
                subject_bind(ctx, ops[done], "__match_operand", blk, span);
        }
        for (int k = 0; k < own->stmt_count; k++) iron_hir_block_add_stmt(*blk, own->stmts[k]);
        done = i + 1;
    }
}

/* The subject of a `match` that is read through a pointer or a view no
 * binding holds, or that is a part of a `heap` object made in the subject
 * (`match make().es.view()[0] { ... }`, `match b.unwrap().shape { ... }`,
 * `match (heap P(1)).shape { ... }`). The path says that somebody else
 * keeps the value, and nobody did: the temporary a view was of ended
 * before an arm ran, the pointer was read again for the hold of the place,
 * which had none, and the object was made once for the test and once for
 * each binding of an arm (#3142, #3143, #2977). The match binds, in a
 * block of its own, what it starts at: the temporary, the `heap` object
 * and the pointer, each evaluated once, as `val` bindings before the
 * match would. A view needs no binding: the subject is read through it
 * once, and what it is of is kept. A `heap` object is not freed, as a
 * binding of one is not (manual, 6.2).
 *
 * Whatever the type of the value: an arm views a payload that can be
 * copied as well. Returns false, with nothing done, for any other
 * subject. */
static bool match_binds_start(IronHIR_LowerCtx *ctx, IronHIR_Expr **subject,
                              IronHIR_Block **blk, Iron_Span span) {
    IronHIR_Expr **pointer = NULL;
    bool through = false, view = false;
    IronHIR_Expr **at = subject;
    for (IronHIR_Expr **next; *at && (next = subject_path_step(*at)) != NULL; at = next) {
        const Iron_Type *t = (*next)->type;
        if (expr_makes_heap_object(*next)) through = true;
        if (!type_is_view_or_pointer(t)) continue;
        through = true;
        if (t->kind == IRON_TYPE_VIEW) view = true;
        else if (!view && !pointer) pointer = next;
    }
    if (!through) return false;
    IronHIR_Block *own = NULL;
    subject_bind_sources(ctx, at, &own, span, 0);
    if (pointer && !subject_path_reads_only(*pointer))
        subject_bind(ctx, pointer, "__match_pointer", &own, span);
    if (!own) return false;
    *blk = own;
    return true;
}

/* The name of a binding a `for` loop over a map makes for itself. */
static const char *for_temp_name(IronHIR_Module *mod, const char *prefix, int n) {
    char nb[48];
    snprintf(nb, sizeof(nb), "%s%d", prefix, n);
    char *nm = (char *)iron_arena_alloc(mod->arena, strlen(nb) + 1, 1);
    if (!nm) iron_oom_abort("hir_lower.c:for map temp");
    memcpy(nm, nb, strlen(nb) + 1);
    return nm;
}

/* Whether copying a value of type `t`, or ending the copy, runs a `copy`
 * or a `drop` block of the program: the type has one, or a part of it by
 * value or in a list, a map or a set it owns does. An interface value
 * counts when one of its implementors does. Behind a `shared` handle the
 * object is not copied. `drops`: a `drop` block counts. */
static bool type_copy_runs_block_in(const Iron_Program *p, const Iron_Type *t,
                                    bool drops, Iron_TypeSeen *seen) {
    if (!t || !p) return false;
    IRON_TYPE_WALK_START(bool, seen, type_copy_runs_block_in(p, t, drops, &start));
    if (!iron_type_enter(seen, t)) return false;
    int n = p->decl_count;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE:
            return type_copy_runs_block_in(p, t->nullable.inner, drops, seen);
        case IRON_TYPE_ARRAY:
            return type_copy_runs_block_in(p, t->array.elem, drops, seen);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (type_copy_runs_block_in(p, t->tuple.elem_types[i], drops, seen)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (type_copy_runs_block_in(p, t->enu.variant_payload_types[v][k], drops, seen))
                        return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return false;
            for (int i = 0; od->name && i < n; i++) {
                const Iron_Node *d = p->decls[i];
                if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
                const Iron_MethodDecl *m = (const Iron_MethodDecl *)d;
                if (((drops && m->is_drop) || m->is_copy) && m->type_name && strcmp(m->type_name, od->name) == 0)
                    return true;
            }
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
                if (type_copy_runs_block_in(p, ft, drops, seen)) return true;
            }
            return type_copy_runs_block_in(p, t->object.elem, drops, seen) ||
                   type_copy_runs_block_in(p, t->object.elem2, drops, seen);
        }
        case IRON_TYPE_INTERFACE: {
            const char *in = t->interface.decl ? t->interface.decl->name : NULL;
            for (int i = 0; in && i < n; i++) {
                const Iron_Node *d = p->decls[i];
                if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
                const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
                bool named = false;
                for (int j = 0; j < od->implements_count && !named; j++)
                    named = od->implements_names[j] && strcmp(od->implements_names[j], in) == 0;
                if (!named) continue;
                const char *target = od->is_patch && od->target_type_name ? od->target_type_name : od->name;
                for (int k = 0; od->is_patch && target && k < n; k++) {
                    const Iron_Node *o = p->decls[k];
                    if (o && o->kind == IRON_NODE_OBJECT_DECL && !((const Iron_ObjectDecl *)o)->is_patch &&
                        ((const Iron_ObjectDecl *)o)->name &&
                        strcmp(((const Iron_ObjectDecl *)o)->name, target) == 0) {
                        od = (const Iron_ObjectDecl *)o;
                        break;
                    }
                }
                Iron_Type impl;
                memset(&impl, 0, sizeof(impl));
                impl.kind = IRON_TYPE_OBJECT;
                impl.object.decl = (Iron_ObjectDecl *)od;
                if (type_copy_runs_block_in(p, &impl, drops, seen)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

static bool type_copy_runs_block(const IronHIR_LowerCtx *ctx, const Iron_Type *t) {
    return type_copy_runs_block_in(ctx->program, t, true, NULL);
}

/* The same of a `copy` block alone: a copy may then differ from what it was
 * made of. */
static bool type_copy_runs_copy_block(const IronHIR_LowerCtx *ctx, const Iron_Type *t) {
    return type_copy_runs_block_in(ctx->program, t, false, NULL);
}

/* The expression a place starts at: where `*place` holds it. */
static IronHIR_Expr **place_start(IronHIR_Expr **place) {
    IronHIR_Expr **at = place;
    for (;;) {
        IronHIR_Expr *e = *at;
        IronHIR_Expr **next = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? &e->field_access.object
                            : e->kind == IRON_HIR_EXPR_INDEX        ? &e->index.array
                            : e->kind == IRON_HIR_EXPR_CAST         ? &e->cast.value : NULL;
        if (!next || !*next) return at;
        at = next;
    }
}

/* Where `*place` holds the `shared` handle it is a part of the object
 * behind, when that handle belongs to no binding: `get()` in `get().xs`,
 * `handles()[0]` in `handles()[0].shape`. NULL for any other place. The
 * object owns the part, and lives as long as whoever reads the part keeps
 * the handle (#2579). The last handle on the way is the one that keeps
 * the object of the part (`get().child` in `get().child.xs`). */
static IronHIR_Expr **made_handle_of(IronHIR_Expr **place) {
    if (!*place || iron_hir_expr_is_place(*place)) return NULL;
    for (IronHIR_Expr **at = place;;) {
        IronHIR_Expr *e = *at;
        IronHIR_Expr **next = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? &e->field_access.object
                            : e->kind == IRON_HIR_EXPR_INDEX        ? &e->index.array
                            : e->kind == IRON_HIR_EXPR_CAST         ? &e->cast.value : NULL;
        if (!next || !*next) return NULL;
        if (e->kind != IRON_HIR_EXPR_CAST && (*next)->type && (*next)->type->kind == IRON_TYPE_RC)
            return next;
        at = next;
    }
}

/* The same path of fields from the same binding, as an expression of its
 * own; NULL when `e` is anything else. */
static IronHIR_Expr *field_path_again(IronHIR_Module *mod, const IronHIR_Expr *e) {
    if (e && e->kind == IRON_HIR_EXPR_IDENT)
        return iron_hir_expr_ident(mod, e->ident.var_id, e->ident.name, e->type, e->span);
    if (!e || e->kind != IRON_HIR_EXPR_FIELD_ACCESS) return NULL;
    IronHIR_Expr *object = field_path_again(mod, e->field_access.object);
    return object ? iron_hir_expr_field_access(mod, object, e->field_access.field, e->type, e->span)
                  : NULL;
}

/* `val name = <what the place starts at>` in `blk`; the place then starts
 * at that binding. */
static void bind_place_start(IronHIR_LowerCtx *ctx, IronHIR_Expr **at, const char *prefix,
                             IronHIR_Block *blk, Iron_Span span) {
    IronHIR_Module *mod = ctx->module;
    const char *name = for_temp_name(mod, prefix, ctx->lift_counter++);
    Iron_Type *t = (*at)->type;
    IronHIR_VarId v = iron_hir_alloc_var(mod, name, t, false);
    iron_hir_block_add_stmt(blk, iron_hir_stmt_let(mod, v, t, *at, false, span));
    *at = iron_hir_expr_ident(mod, v, name, t, span);
}

/* The subject of a `match` that is a part of a temporary and cannot be
 * copied, because it is or holds a `nocopy` object, a lock or a `Box`
 * (`match make().shape { ... }`, `match pair()[1] { ... }`,
 * `match make().shapes.get(0) { ... }`): the match keeps the temporary in
 * a binding of `blk`, a block of its own, and its subject is the part of
 * that binding, as in `val t = make(); match t.shape { ... }`. Read out of
 * the temporary, the subject was a second owner of the object: the
 * temporary was dropped before an arm ran, and the object again when the
 * match was left (#2819).
 *
 * Returns false, with nothing done, for a subject that starts at a
 * binding, one that is the temporary itself (the match owns that), one
 * behind a pointer or a view, and one a table lends, which its loan keeps.
 * A part of the object behind a handle a call made is bound by the caller
 * (made_handle_of), unless it is what `get` lends. */
static bool match_keeps_temporary(IronHIR_LowerCtx *ctx, IronHIR_Expr **subject,
                                  IronHIR_Block **blk, Iron_Span span) {
    IronHIR_Expr **at = subject;
    IronHIR_Expr ***indexes = NULL;
    bool part = false;
    if (match_binds_start(ctx, subject, blk, span)) return true;
    if (!*at || !(iron_type_kept_nocopy_part((*at)->type) || iron_type_lent_part((*at)->type)))
        return false;
    for (;;) {
        IronHIR_Expr *e = *at;
        IronHIR_Expr **next = e->kind == IRON_HIR_EXPR_FIELD_ACCESS ? &e->field_access.object
                            : e->kind == IRON_HIR_EXPR_INDEX        ? &e->index.array
                            : e->kind == IRON_HIR_EXPR_CAST         ? &e->cast.value : NULL;
        if (e->kind == IRON_HIR_EXPR_INDEX) arrput(indexes, &e->index.index);
        if (!next && iron_hir_expr_is_borrowed_elem(e) && !iron_hir_map_get_lends(e)) {
            next = &e->method_call.object;
            if (e->method_call.arg_count == 1) arrput(indexes, &e->method_call.args[0]);
        }
        if (!next) {
            part = at != subject && iron_hir_expr_is_owned_temporary(e) &&
                   !(e->type->kind == IRON_TYPE_TUPLE && iron_hir_tuple_temp_moves(e));
            break;
        }
        const Iron_Type *t = *next ? (*next)->type : NULL;
        if (!t || t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW || t->kind == IRON_TYPE_WEAK_RC)
            break;
        if (t->kind == IRON_TYPE_RC) {
            /* An element `get` lends of a list behind a handle a call made:
             * the handle is what is kept. */
            part = iron_hir_expr_is_owned_temporary(*next);
            if (part) at = next;
            break;
        }
        at = next;
    }
    if (!part) {
        arrfree(indexes);
        return false;
    }
    IronHIR_Module *mod = ctx->module;
    Iron_Type *t = (*at)->type;
    /* (`__match_subj`: a value nothing but the match can reach, which is not
     * so for an object behind a handle.) */
    const char *name = t->kind == IRON_TYPE_RC ? "__match_owner" : "__match_subj";
    IronHIR_VarId v = iron_hir_alloc_var(mod, name, t, false);
    *blk = iron_hir_block_create(mod);
    iron_hir_block_add_stmt(*blk, iron_hir_stmt_let(mod, v, t, *at, false, span));
    *at = iron_hir_expr_ident(mod, v, name, t, span);
    /* A match names its subject more than once: an index that is computed
     * (`match pair()[try pick()] { ... }`) is evaluated once, after the
     * temporary and in the order it is written in. */
    for (ptrdiff_t i = arrlen(indexes); i-- > 0;) {
        IronHIR_Expr *ix = *indexes[i];
        if (!ix || !ix->type || ix->kind == IRON_HIR_EXPR_INT_LIT) continue;
        IronHIR_VarId iv = iron_hir_alloc_var(mod, "__match_index", ix->type, false);
        iron_hir_block_add_stmt(*blk, iron_hir_stmt_let(mod, iv, ix->type, ix, false, span));
        *indexes[i] = iron_hir_expr_ident(mod, iv, "__match_index", ix->type, span);
    }
    arrfree(indexes);
    return true;
}

/* ── Compound-assign target single-evaluation ─────────────────────────────── */

/* Conservative purity check on AST expressions: true only when re-evaluating
 * the expression provably has no side effects (literals, variable reads, and
 * operator/field/index compositions thereof). Calls, method calls, pub-field
 * getter accesses, allocations, awaits, lambdas, etc. all report impure. */
static bool ast_expr_is_pure(Iron_Node *n) {
    if (!n) return true;
    switch ((int)n->kind) {
    case IRON_NODE_INT_LIT:
    case IRON_NODE_FLOAT_LIT:
    case IRON_NODE_STRING_LIT:
    case IRON_NODE_BOOL_LIT:
    case IRON_NODE_NULL_LIT:
    case IRON_NODE_IDENT:
        return true;
    case IRON_NODE_UNARY:
        /* `try x` may return from the function: it is evaluated once. */
        if ((int)((Iron_UnaryExpr *)n)->op == IRON_TOK_TRY) return false;
        return ast_expr_is_pure(((Iron_UnaryExpr *)n)->operand);
    case IRON_NODE_BINARY: {
        Iron_BinaryExpr *b = (Iron_BinaryExpr *)n;
        return ast_expr_is_pure(b->left) && ast_expr_is_pure(b->right);
    }
    case IRON_NODE_FIELD_ACCESS: {
        /* A pub field is read and written in place like any other
         * (#547, #2880). */
        Iron_FieldAccess *fa = (Iron_FieldAccess *)n;
        return ast_expr_is_pure(fa->object);
    }
    case IRON_NODE_INDEX: {
        Iron_IndexExpr *ix = (Iron_IndexExpr *)n;
        return ast_expr_is_pure(ix->object) && ast_expr_is_pure(ix->index);
    }
    default:
        return false;
    }
}

/* Is `mc` a `get` or a `get_unchecked` of a list, a bounded vector or an
 * array of fixed size whose elements are counted handles (`shared T`,
 * `shared T?`, `weak T`)? It is lowered as the subscript. As a call it
 * handed over the handle the list holds, and lowering takes what a call
 * gives for a count of its own: whoever used the handle released the
 * list's, and the object was freed while the list still referred to it
 * (#2549). The subscript is a place, so who keeps the handle counts it, who
 * reads through it does not, and a list that is a temporary is held or its
 * element counted before it is released. */
static bool list_get_reads_handle(const Iron_MethodCallExpr *mc, const IronHIR_Expr *list,
                                  int arg_count) {
    if (!mc->method || mc->intrinsic || arg_count != 1 || !list ||
        (strcmp(mc->method, "get") != 0 && strcmp(mc->method, "get_unchecked") != 0))
        return false;
    const Iron_Type *lt = list->type;
    if (lt && lt->kind == IRON_TYPE_RC) lt = lt->rc.inner;
    if (!lt || lt->kind != IRON_TYPE_ARRAY) return false;
    const Iron_Type *t = lt->array.elem;
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
}

/* Is `mc` a `get_unchecked` of an array of fixed size or a bounded vector
 * that is a temporary (`fx().get_unchecked(1)`), or a part of one? It is
 * lowered as the subscript as well, which keeps the temporary until its
 * statement ends and reads the element where it lies: as a call it handed
 * out a copy of the element that nothing owned, a method that changed it
 * changed the copy, and neither the array nor what the copy had grown was
 * released (#2914). */
static bool unchecked_get_of_temporary(const Iron_MethodCallExpr *mc, const IronHIR_Expr *list,
                                       int arg_count) {
    return mc->method && !mc->intrinsic && arg_count == 1 && list &&
           strcmp(mc->method, "get_unchecked") == 0 && list->type &&
           list->type->kind == IRON_TYPE_ARRAY &&
           (list->type->array.size >= 0 || list->type->array.is_bounded) &&
           !iron_hir_expr_is_place(list);
}

/* Lower `node` once, bind the result to a synthetic immutable temp (LET is
 * emitted into ctx->current_block), and return an IDENT reference to it.
 * A second, independent IDENT reference is written to *second_out so the
 * caller can use the evaluated value in two separate HIR trees. */
static IronHIR_Expr *hoist_expr_to_temp_hir(IronHIR_LowerCtx *ctx,
                                            Iron_Node *node,
                                            IronHIR_Expr **second_out,
                                            Iron_Span span) {
    IronHIR_Module *mod = ctx->module;
    IronHIR_Expr *val = lower_expr_hir(ctx, node);
    Iron_Type *ty = (val && val->type) ? val->type : expr_type(node);

    char buf[32];
    snprintf(buf, sizeof(buf), "__ca_tmp%d", ctx->lift_counter++);
    char *name = (char *)iron_arena_alloc(mod->arena, strlen(buf) + 1,
                                          _Alignof(char));
    if (!name) iron_oom_abort("hir_lower.c:hoist_expr_to_temp_hir name");
    memcpy(name, buf, strlen(buf) + 1);

    IronHIR_VarId vid = iron_hir_alloc_var(mod, name, ty, false);
    IronHIR_Stmt *let_s = iron_hir_stmt_let(mod, vid, ty, val, false, span);
    iron_hir_block_add_stmt(ctx->current_block, let_s);

    if (second_out) *second_out = iron_hir_expr_ident(mod, vid, name, ty, span);
    return iron_hir_expr_ident(mod, vid, name, ty, span);
}

/* Whether evaluating the pure expression `n` again, after code of the
 * program ran, may give something else: it reads a `var`, a field or an
 * element. (A `val` holds one value for as long as it is there.) */
static bool ca_may_change(const Iron_Node *n) {
    if (!n) return false;
    switch ((int)n->kind) {
    case IRON_NODE_INT_LIT:
    case IRON_NODE_FLOAT_LIT:
    case IRON_NODE_STRING_LIT:
    case IRON_NODE_BOOL_LIT:
    case IRON_NODE_NULL_LIT:
        return false;
    case IRON_NODE_IDENT: {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        return !sym || sym->is_mutable;
    }
    case IRON_NODE_UNARY:
        return ca_may_change(((const Iron_UnaryExpr *)n)->operand);
    case IRON_NODE_BINARY:
        return ca_may_change(((const Iron_BinaryExpr *)n)->left) ||
               ca_may_change(((const Iron_BinaryExpr *)n)->right);
    default:
        return true;
    }
}

/* Whether evaluating `n` may run code of the program, which may change what
 * the place of a compound assignment was found by. A conversion between
 * numbers and the length of a list or a String read in place run none. */
static bool ca_runs_code(Iron_Node *n) {
    if (!n || ast_expr_is_pure(n)) return false;
    switch ((int)n->kind) {
    case IRON_NODE_UNARY:
        if ((int)((Iron_UnaryExpr *)n)->op == IRON_TOK_TRY) return true;
        return ca_runs_code(((Iron_UnaryExpr *)n)->operand);
    case IRON_NODE_BINARY:
        return ca_runs_code(((Iron_BinaryExpr *)n)->left) ||
               ca_runs_code(((Iron_BinaryExpr *)n)->right);
    case IRON_NODE_FIELD_ACCESS:
        return ca_runs_code(((Iron_FieldAccess *)n)->object);
    case IRON_NODE_INDEX:
        return ca_runs_code(((Iron_IndexExpr *)n)->object) ||
               ca_runs_code(((Iron_IndexExpr *)n)->index);
    case IRON_NODE_CALL: {
        Iron_CallExpr *ce = (Iron_CallExpr *)n;
        return !ce->is_primitive_cast || ce->arg_count != 1 || ca_runs_code(ce->args[0]);
    }
    case IRON_NODE_METHOD_CALL: {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
        const Iron_Type *ot = expr_type(mc->object);
        return mc->arg_count != 0 || !mc->method || strcmp(mc->method, "len") != 0 || !ot ||
               (ot->kind != IRON_TYPE_ARRAY && ot->kind != IRON_TYPE_STRING) ||
               ca_runs_code(mc->object);
    }
    default:
        return true;
    }
}

/* Whether a value of type `t` says where a place is: a place reached
 * through it is the one it refers to now, whatever the variable, the field
 * or the element that holds it is given later. */
static bool ca_refers(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC ||
                 t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW);
}

/* Evaluate `node` here, once: every lowering of it until the end of the
 * compound assignment gives the value it has now. */
static void ca_evaluate(IronHIR_LowerCtx *ctx, Iron_Node *node) {
    IronHIR_Expr *once = hoist_expr_to_temp_hir(ctx, node, NULL, node->span);
    __typeof__(ctx->ca_operands[0]) entry = { node, once };
    arrput(ctx->ca_operands, entry);
}

/* The expressions of the place `node` that a compound assignment evaluates
 * first, once, in the order they are written (manual, section 7.5.1): what
 * runs code, and what the code that runs after it (`later`: an index
 * further on, the value) may change. Those are the indexes, and the
 * handles, pointers and views the place is reached through: read again
 * for the store, they named another element or another object than the one
 * that was read (#4035). The rest of the place, a variable and the fields
 * and elements in it, is where it is and is not copied. */
static void ca_evaluate_place(IronHIR_LowerCtx *ctx, Iron_Node *node, bool later);

static void ca_evaluate_index(IronHIR_LowerCtx *ctx, Iron_Node *node, bool later) {
    if (!node) return;
    if (!ast_expr_is_pure(node) || (later && ca_may_change(node))) ca_evaluate(ctx, node);
}

static void ca_evaluate_object(IronHIR_LowerCtx *ctx, Iron_Node *node, bool later) {
    if (!node) return;
    const Iron_Type *t = expr_type(node);
    /* (a `*unchecked` pointer also where nothing assigns it: the memory it
     * leads to is held from here on, #4363) */
    bool held = t && t->kind == IRON_TYPE_PTR && t->ptr.is_unchecked;
    if (later && ca_refers(t) && ast_expr_is_pure(node) && (held || ca_may_change(node))) {
        ca_evaluate(ctx, node);
        return;
    }
    ca_evaluate_place(ctx, node, later);
}

static void ca_evaluate_place(IronHIR_LowerCtx *ctx, Iron_Node *node, bool later) {
    if (node->kind == IRON_NODE_FIELD_ACCESS) {
        ca_evaluate_object(ctx, ((Iron_FieldAccess *)node)->object, later);
    } else if (node->kind == IRON_NODE_INDEX) {
        Iron_IndexExpr *ix = (Iron_IndexExpr *)node;
        ca_evaluate_object(ctx, ix->object, later || ca_runs_code(ix->index));
        ca_evaluate_index(ctx, ix->index, later);
    } else if (!ast_expr_is_pure(node)) {
        ca_evaluate(ctx, node);
    }
}

/* The statements lowering a compound assignment put ahead of it (the
 * operands hoisted above, statements of its value) belong to its full
 * expression: their temporaries are dropped after the assignment. An
 * unnamed guard in the target (`store.lock().get().n += 1`) was unlocked
 * when the hoisted read was done, before the write. */
static void hold_temps_to_next(IronHIR_Block *blk, int from) {
    for (int i = from; i < blk->stmt_count; i++)
        if (blk->stmts[i]) blk->stmts[i]->temps_to_next = true;
}

/* The place an assignment writes. A field path narrowed by a null check or
 * a type test (#200) lowers, as a read, to CAST(field at its declared type):
 * the payload of the `T?`, or a view of the interface value. The target of
 * an assignment is the field itself, at its declared type. Left as the
 * cast it was no place at all, and the assignment was dropped without a
 * diagnostic (#1782). */
static IronHIR_Expr *assign_target_place(IronHIR_Expr *target) {
    if (target && target->kind == IRON_HIR_EXPR_CAST && target->cast.value &&
        target->cast.value->kind == IRON_HIR_EXPR_FIELD_ACCESS)
        return target->cast.value;
    return target;
}

/* Build the write-target and read (RHS) HIR trees for a compound assignment
 * `target op= value`. The expressions of a field or an element that are
 * evaluated once (ca_evaluate_place) are the same temporaries in both. */
static IronHIR_Expr *lower_ca_target_dual(IronHIR_LowerCtx *ctx,
                                          Iron_Node *node, Iron_Node *value,
                                          IronHIR_Expr **read_out) {
    if (node && (node->kind == IRON_NODE_INDEX || node->kind == IRON_NODE_FIELD_ACCESS)) {
        ptrdiff_t mark = arrlen(ctx->ca_operands);
        ca_evaluate_place(ctx, node, ca_runs_code(value));
        *read_out = lower_expr_hir(ctx, node);
        IronHIR_Expr *place = assign_target_place(lower_expr_hir(ctx, node));
        while (arrlen(ctx->ca_operands) > mark) (void)arrpop(ctx->ca_operands);
        return place;
    }
    /* IDENT and anything else: two fresh trees (previous behavior — an
     * identifier read has no side effects to deduplicate). */
    if (read_out) *read_out = lower_expr_hir(ctx, node);
    /* The write target is the binding's slot, not the unwrapped payload a
     * null-checked `n` reads as (`n += 1` stored into a temporary). */
    bool saved_at = ctx->lowering_assign_target;
    ctx->lowering_assign_target = node && node->kind == IRON_NODE_IDENT;
    IronHIR_Expr *target = lower_expr_hir(ctx, node);
    ctx->lowering_assign_target = saved_at;
    return target;
}

/* ── ADT pattern binding injection ────────────────────────────────────────── */

/* Recursively inject IRON_HIR_STMT_LET nodes for pattern bindings into `out`.
 * scrut_expr: the HIR expression for the match scrutinee (or a sub-value for nested).
 * enum_type:  the Iron_Type of the value being matched (may be NULL for top-level,
 *             resolved from pat->enum_name via global_scope).
 * pat:        the Iron_Pattern AST node.
 * field_prefix: dotted field path built up so far (empty string for top-level).
 * out:        the HIR block into which LET stmts are prepended. */
static void inject_pattern_let_stmts(IronHIR_LowerCtx *ctx,
                                      IronHIR_Block     *out,
                                      IronHIR_Expr      *scrut_expr,
                                      Iron_Type         *enum_type,
                                      Iron_Pattern      *pat,
                                      const char        *field_prefix,
                                      Iron_Span          span) {
    IronHIR_Module *mod = ctx->module;

    /* Resolve enum type from pattern name if not provided */
    if (!enum_type && pat->enum_name) {
        Iron_Symbol *esym = iron_scope_lookup_any(ctx->global_scope, pat->enum_name);
        if (esym && esym->type && esym->type->kind == IRON_TYPE_ENUM) {
            enum_type = esym->type;
        }
    }
    if (!enum_type || enum_type->kind != IRON_TYPE_ENUM) return;

    Iron_EnumDecl *ed = enum_type->enu.decl;
    if (!ed || !enum_type->enu.variant_payload_types) return;

    /* Find variant index */
    int vi = -1;
    for (int i = 0; i < ed->variant_count; i++) {
        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[i];
        if (strcmp(ev->name, pat->variant_name) == 0) { vi = i; break; }
    }
    if (vi < 0) return;

    Iron_Type **ptypes = enum_type->enu.variant_payload_types[vi];
    Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[vi];

    for (int b = 0; b < pat->binding_count && b < ev->payload_count; b++) {
        const char *bname  = pat->binding_names ? pat->binding_names[b] : NULL;
        Iron_Node  *nested = (pat->nested_patterns && pat->nested_patterns[b])
                             ? pat->nested_patterns[b] : NULL;
        Iron_Type  *ptype  = (ptypes && ptypes[b]) ? ptypes[b] : NULL;

        /* Build the field path for this slot */
        char slot_field[256];
        if (field_prefix && field_prefix[0]) {
            snprintf(slot_field, sizeof(slot_field), "%s.data.%s._%d",
                     field_prefix, pat->variant_name, b);
        } else {
            snprintf(slot_field, sizeof(slot_field), "data.%s._%d",
                     pat->variant_name, b);
        }

        if (bname) {
            /* Simple binding: val bname = scrut.data.VariantName._b */
            char *slot_field_copy = iron_arena_strdup(mod->arena, slot_field,
                                                      strlen(slot_field));
            if (!slot_field_copy) iron_oom_abort("hir_lower.c:inject_pattern_let_stmts slot_field");
            IronHIR_Expr *field_expr = iron_hir_expr_field_access(mod, scrut_expr,
                                         slot_field_copy,
                                         ptype, span);
            IronHIR_VarId vid = iron_hir_alloc_var(mod, hir_local_name(ctx, bname), ptype, false);
            declare_var(ctx, bname, vid);
            IronHIR_Stmt *let_s = iron_hir_stmt_let(mod, vid, ptype, field_expr,
                                                      false, span);
            let_s->let.borrows = true;
            iron_hir_block_add_stmt(out, let_s);
        } else if (nested && nested->kind == IRON_NODE_PATTERN) {
            /* Nested pattern: recurse with the sub-enum type */
            Iron_Pattern *npat = (Iron_Pattern *)nested;
            /* The payload's own type is the nested enum: the checker only
             * accepts a nested pattern that names the payload's enum
             * (#1544), and for an instance of a generic enum (Wrap[Int])
             * only the payload type has the substituted payloads; the
             * global symbol is the declaration, whose payloads are the bare
             * type parameters, and a binding typed `T` never reached the C
             * (#1551). The name is looked up only when the payload type is
             * not an enum. */
            Iron_Type *nested_enum_type = ptype;
            if (npat->enum_name && !(ptype && ptype->kind == IRON_TYPE_ENUM)) {
                Iron_Symbol *esym2 = iron_scope_lookup_any(ctx->global_scope, npat->enum_name);
                if (esym2 && esym2->type && esym2->type->kind == IRON_TYPE_ENUM) {
                    nested_enum_type = esym2->type;
                }
            }
            inject_pattern_let_stmts(ctx, out, scrut_expr, nested_enum_type,
                                      npat, slot_field, span);
        }
        /* else: wildcard _ — skip */
    }
}

/* Start the task of `val h = spawn(...)`, for a binding named `binding`: the
 * statements go to ctx->current_block, and the handle of type `type` is
 * returned for the binding to take. */
static IronHIR_Expr *lower_spawn_handle(IronHIR_LowerCtx *ctx, Iron_SpawnStmt *ss,
                                        const char *binding, Iron_Type *type, Iron_Span span) {
    IronHIR_Module *mod = ctx->module;
    IronHIR_Block *blk = ctx->current_block;
    Iron_Type *raw_type = iron_type_make_primitive(IRON_TYPE_NULL);
    IronHIR_VarId raw_id = iron_hir_alloc_var(mod, "__spawn_result", raw_type, false);
    const char     *hname = ss->handle_name ? ss->handle_name : binding;

    char lifted_name[64];
    snprintf(lifted_name, sizeof(lifted_name), "__spawn_%d",
             ctx->lift_counter++);
    char *name_copy = (char *)iron_arena_alloc(
        ctx->module->arena,
        strlen(lifted_name) + 1,
        _Alignof(char));
    if (!name_copy) iron_oom_abort("hir_lower.c:lower_stmt_hir val_decl spawn lifted_name");
    memcpy(name_copy, lifted_name, strlen(lifted_name) + 1);

    /* The body is lowered once, when the spawn is lifted
     * (LIFT_SPAWN), as for lambdas: lowering it here as well lifted
     * every spawn, parallel for and lambda nested in it twice, and
     * the copy made here had no env type (C compile error). */
    IronHIR_Block *spawn_body = iron_hir_block_create(mod);

    IronHIR_Stmt *spawn_s = iron_hir_stmt_spawn(mod, hname, spawn_body, name_copy, span);
    if (ss->pool_expr) spawn_s->spawn.pool = lower_expr_hir(ctx, ss->pool_expr);
    spawn_s->spawn.handle_var = raw_id;
    spawn_s->spawn.surely_awaited = ss->surely_awaited;

    /* Module globals are NOT captures — the spawned body reads the
     * file-scope static directly (compact the AST list in place). */
    ss->capture_count = filter_global_captures(ctx, ss->captures,
                                               ss->capture_count);

    /* Resolve capture VarIds from current (outer) scope while it is live */
    if (ss->capture_count > 0 && ss->captures) {
        spawn_s->spawn.capture_var_ids = resolve_captures(
            ctx, ss->captures, ss->capture_count, span, &spawn_s->spawn.capture_reads);
        spawn_s->spawn.captures        = ss->captures;
        spawn_s->spawn.capture_count   = ss->capture_count;
    }

    iron_hir_block_add_stmt(blk, spawn_s);

    /* Queue for lifting — store capture info while outer scope is still live */
    LiftPending lp;
    memset(&lp, 0, sizeof(lp));
    lp.kind             = LIFT_SPAWN;
    lp.ast_node         = (Iron_Node *)ss;
    lp.lifted_name      = name_copy;
    lp.enclosing_func   = ctx->current_func_name;
    lp.captures         = ss->captures;
    lp.capture_count    = ss->capture_count;
    lp.capture_var_ids  = spawn_s->spawn.capture_var_ids;
    lp.capture_reads    = spawn_s->spawn.capture_reads;
    arrput(ctx->pending_lifts, lp);

    iron_hir_block_add_stmt(blk, iron_hir_stmt_let(mod, raw_id, raw_type, NULL, false, span));
    IronHIR_Expr **args = NULL;
    arrput(args, iron_hir_expr_ident(mod, raw_id, "__spawn_result", raw_type, span));
    /* `val _ = spawn(...)` keeps no handle, so nothing waits for the task
     * at the end of the block (#3296). */
    bool unnamed = binding && strcmp(binding, "_") == 0;
    IronHIR_Expr *wrap = iron_hir_expr_func_ref(
        mod, unnamed ? "iron_task_wrap_detached" : "iron_task_wrap", NULL, span);
    return iron_hir_expr_call(mod, wrap, HIR_ARR(mod, args), 1, type, span);
}

/* `val h = spawn(...)`, `var h = spawn(...)` in a function. */
static void lower_spawn_binding(IronHIR_LowerCtx *ctx, Iron_SpawnStmt *ss,
                                const char *binding, Iron_Type *type, bool mutable,
                                bool boxed, Iron_Span span) {
    IronHIR_Module *mod = ctx->module;
    IronHIR_Block *blk = ctx->current_block;
    IronHIR_Expr *init = lower_spawn_handle(ctx, ss, binding, type, span);
    IronHIR_VarId id = iron_hir_alloc_var(mod, hir_local_name(ctx, binding), type, mutable);
    if (boxed) iron_hir_var_set_boxed(mod, id);
    declare_var(ctx, binding, id);
    iron_hir_block_add_stmt(blk, iron_hir_stmt_let(mod, id, type, init, mutable, span));
}

/* A tuple destructure `val (a, b, ...) = init`, desugared into
 *   let __tuple_mv_N = init
 *   let <name_i>     = __tuple_mv_N.v<i>  (per position)
 * appended to the current block. For a destructure at the top level
 * (`global`, lowered inside __iron_module_init) each name is a module
 * global, assigned instead of declared. */
static void lower_destructure_hir(IronHIR_LowerCtx *ctx, Iron_ValDecl *vd,
                                  bool global, Iron_Span span) {
    IronHIR_Module *mod = ctx->module;
    IronHIR_Block  *blk = ctx->current_block;
    IronHIR_Expr *init_expr = vd->init
        ? lower_expr_hir(ctx, vd->init)
        : NULL;
    /* Resolved tuple type: prefer the declared_type set by the
     * typechecker (authoritative); fall back to the lowered
     * expression's type. */
    Iron_Type *tuple_ty = vd->declared_type
        ? vd->declared_type
        : (init_expr ? init_expr->type : NULL);
    if (!tuple_ty || tuple_ty->kind != IRON_TYPE_TUPLE) {
        /* Typechecker should have caught this; emit a stub let so
         * downstream passes have something to chew on and return. */
        iron_hir_block_add_stmt(blk,
            iron_hir_stmt_let(mod, iron_hir_alloc_var(mod, "__bad_tuple",
                                                        iron_type_make_primitive(IRON_TYPE_ERROR),
                                                        false),
                              iron_type_make_primitive(IRON_TYPE_ERROR),
                              init_expr, false, span));
        return;
    }

    /* The temporary owns the tuple and is only taken apart: every
     * element moves out of it into a binding (`__tuple_mv_`, see
     * hir_to_lir.c), and it is never dropped. A tuple that is not a
     * place (a tuple literal, a call's or an await's result, a field
     * of a temporary) belongs to nothing else and is moved into the
     * temporary. A tuple binding (`val (a, b) = t`), field or element
     * keeps its elements, or destructuring `t` twice freed them twice:
     * the let below copies it, once, as any `val u = t` does. The
     * copy used to be a temporary that was dropped as well, and each
     * binding a second copy out of it, so one element was copied
     * twice and dropped three times (#1623). */
    char tmp_name[64];
    snprintf(tmp_name, sizeof(tmp_name), "__tuple_mv_%d", ctx->lift_counter++);
    /* The identifiers below keep a pointer to the name, so it must
     * outlive this frame (it pointed into tmp_name). */
    const char *tmp_name_kept = iron_arena_strdup(ctx->module->arena, tmp_name,
                                                  strlen(tmp_name));
    if (!tmp_name_kept) iron_oom_abort("hir_lower.c:tuple temporary name");
    IronHIR_VarId tmp_id = iron_hir_alloc_var(mod, tmp_name,
                                               tuple_ty, false);
    iron_hir_block_add_stmt(blk,
        iron_hir_stmt_let(mod, tmp_id, tuple_ty, init_expr,
                          false, span));

    /* One let (or global assignment) per position. A wildcard gets a
     * hidden binding: each element is moved out of the temporary, and
     * the binding's scope exit drops what the program does not keep. */
    for (int i = 0; i < vd->binding_count; i++) {
        const char *binding = vd->binding_names[i];
        bool hidden_binding = !binding;
        char hidden[32];
        if (!binding) {
            snprintf(hidden, sizeof(hidden), "__tuple_skip_%d_%d", ctx->lift_counter++, i);
            binding = iron_arena_strdup(ctx->module->arena, hidden, strlen(hidden));
            if (!binding) iron_oom_abort("hir_lower.c:tuple wildcard");
        }
        Iron_Type *elem_ty = (i < tuple_ty->tuple.elem_count)
            ? tuple_ty->tuple.elem_types[i]
            : iron_type_make_primitive(IRON_TYPE_ERROR);

        char field_name[12];
        snprintf(field_name, sizeof(field_name), "v%d", i);
        const char *fname_arena = (const char *)iron_arena_alloc(
            ctx->module->arena, strlen(field_name) + 1, 1);
        if (!fname_arena) iron_oom_abort("hir_lower.c:lower_destructure_hir fname");
        memcpy((char *)fname_arena, field_name, strlen(field_name) + 1);

        IronHIR_Expr *tmp_ref = iron_hir_expr_ident(mod, tmp_id,
                                                     tmp_name_kept,
                                                     tuple_ty, span);
        IronHIR_Expr *elem_expr = iron_hir_expr_field_access(mod,
                                                              tmp_ref,
                                                              fname_arena,
                                                              elem_ty,
                                                              span);
        if (global && !hidden_binding) {
            IronHIR_Expr *target = make_global_ident(ctx, binding, elem_ty, span);
            iron_hir_block_add_stmt(blk, iron_hir_stmt_assign(mod, target, elem_expr, span));
            continue;
        }
        IronHIR_VarId bind_id = iron_hir_alloc_var(mod, hir_local_name(ctx, binding),
                                                    elem_ty, false);
        declare_var(ctx, binding, bind_id);
        iron_hir_block_add_stmt(blk,
            iron_hir_stmt_let(mod, bind_id, elem_ty, elem_expr,
                              false, span));
    }
}

static IronHIR_Stmt *lower_stmt_hir(IronHIR_LowerCtx *ctx, Iron_Node *node) {
    if (!node) return NULL;
    IronHIR_Module *mod  = ctx->module;
    IronHIR_Block  *blk  = ctx->current_block;
    Iron_Span       span = node->span;

    switch ((int)(node->kind)) {

    /* ── Val declaration ───────────────────────────────────────────────────── */
    case IRON_NODE_VAL_DECL: {
        Iron_ValDecl *vd = (Iron_ValDecl *)node;
        Iron_Type    *ty = vd->declared_type;
        if (!ty) ty = resolve_type_ann(ctx, vd->type_ann);

        if (vd->binding_count > 0) {
            lower_destructure_hir(ctx, vd, false, span);
            return NULL;
        }

        if (vd->init && vd->init->kind == IRON_NODE_SPAWN) {
            lower_spawn_binding(ctx, (Iron_SpawnStmt *)vd->init, vd->name, ty, false, false, span);
            return NULL;
        }

        IronHIR_Expr *init = vd->init ? lower_expr_hir(ctx, vd->init) : NULL;
        IronHIR_VarId id   = iron_hir_alloc_var(mod, hir_local_name(ctx, vd->name), ty, false);
        declare_var(ctx, vd->name, id);
        IronHIR_Stmt *s = iron_hir_stmt_let(mod, id, ty, init, false, span);
        s->let.align = vd->align;
        iron_hir_block_add_stmt(blk, s);
        return NULL;
    }

    /* ── Var declaration ───────────────────────────────────────────────────── */
    case IRON_NODE_VAR_DECL: {
        Iron_VarDecl *vd = (Iron_VarDecl *)node;
        Iron_Type    *ty = vd->declared_type;
        if (!ty) ty = resolve_type_ann(ctx, vd->type_ann);
        if (vd->init && vd->init->kind == IRON_NODE_SPAWN) {
            lower_spawn_binding(ctx, (Iron_SpawnStmt *)vd->init, vd->name, ty, true, vd->is_boxed, span);
            return NULL;
        }
        IronHIR_Expr *init = vd->init ? lower_expr_hir(ctx, vd->init) : NULL;
        if (vd->match_result && !init && vd->is_boxed) {
            /* The binding of a value match that a closure writes lives in
             * a counted cell, which the closures share and whose value
             * they drop without asking the frame. The arms therefore store
             * into a binding of the frame's own, which holds nothing until
             * one has (below), and the cell is made from it once the match
             * has run (finish_boxed_match_result), so that the cell never
             * holds an unset value. */
            IronHIR_VarId hidden = iron_hir_alloc_var(mod, "__match_value", ty, true);
            mod->name_table[hidden].starts_unset = true;
            mod->name_table[hidden].no_initializer = true;
            declare_var(ctx, vd->name, hidden);
            iron_hir_block_add_stmt(blk, iron_hir_stmt_let(mod, hidden, ty, NULL, true, span));
            __typeof__(ctx->boxed_results[0]) pending = { vd, hidden, ctx->scope_depth,
                                                          ctx->current_func };
            arrput(ctx->boxed_results, pending);
            return NULL;
        }
        IronHIR_VarId id   = iron_hir_alloc_var(mod, hir_local_name(ctx, vd->name), ty, true);
        if (vd->is_boxed) iron_hir_var_set_boxed(mod, id);
        declare_var(ctx, vd->name, id);
        /* The binding of a value match holds nothing until an arm stores
         * its value: where its destruction can run a drop block, it tests
         * the flag of a binding moved by take(), which starts as moved
         * (#2245). An arm that leaves first, and the store itself, then
         * drop nothing. */
        if (vd->match_result && !init) mod->name_table[id].starts_unset = true;
        mod->name_table[id].no_initializer = !init;
        IronHIR_Stmt *s = iron_hir_stmt_let(mod, id, ty, init, true, span);
        s->let.align = vd->align;
        iron_hir_block_add_stmt(blk, s);
        return NULL;
    }

    /* ── Assignment (including compound assignment desugaring) ────────────── */
    case IRON_NODE_ASSIGN: {
        Iron_AssignStmt *as = (Iron_AssignStmt *)node;

        /* A write of a `pub var` field is a store in place, as for a
         * field without `pub` (#2880); the synthesized setter is called
         * only where the program writes the call. */
        if (is_compound_assign(as->op)) {
            /* Desugar: target op= value  →  target = target binop value.
             * The write-target and the RHS read share their side-effectful
             * subexpressions (receiver/index), each evaluated exactly ONCE
             * via lower_ca_target_dual — previously both trees were lowered
             * fresh, so `arr[next()] += 1` called next() twice and
             * `get_obj().count += 1` evaluated get_obj() twice. */
            Iron_OpKind   base = compound_assign_base_op(as->op);
            IronHIR_BinOp hop  = ast_op_to_hir_binop(base);
            /* In a block of its own where it owns something: a handle
             * evaluated for the place is given back when the assignment is
             * done, not at the end of the block around it. */
            IronHIR_Block *ca_blk = iron_hir_block_create(mod);
            ctx->current_block = ca_blk;
            IronHIR_Expr *target_read = NULL;
            IronHIR_Expr *target = lower_ca_target_dual(ctx, as->target, as->value,
                                                        &target_read);
            IronHIR_Expr *value  = lower_expr_hir(ctx, as->value);
            Iron_Type    *ty     = expr_type(as->target);
            IronHIR_Expr *binop;
            if (base == IRON_TOK_PLUS && ty && ty->kind == IRON_TYPE_STRING) {
                /* `s += t` is `s = s + t`: a concat call, as for `+`. */
                IronHIR_Expr **cargs = NULL;
                arrput(cargs, target_read);
                arrput(cargs, value);
                /* (the appending form grows the buffer geometrically:
                 * repeated += is linear, not quadratic, #597) */
                binop = iron_hir_expr_call(
                    mod, iron_hir_expr_func_ref(mod, "iron_string_concat_append", ty, span),
                    HIR_ARR(mod, cargs), 2, ty, span);
            } else {
                binop = iron_hir_expr_binop(mod, hop, target_read, value, ty, span);
            }
            ctx->current_block = blk;
            IronHIR_Stmt *s = iron_hir_stmt_assign(mod, target, binop, span);
            bool owns = false;
            for (int i = 0; i < ca_blk->stmt_count; i++) {
                IronHIR_Stmt *l = ca_blk->stmts[i];
                if (l->kind == IRON_HIR_STMT_LET && l->let.type && l->let.type->kind == IRON_TYPE_PTR &&
                    l->let.type->ptr.is_unchecked) {
                    l->let.holds_target = true;
                    s->assign.held_pointers++;
                }
                if (l->kind != IRON_HIR_STMT_LET || !l->let.type ||
                    !(iron_type_is_numeric(l->let.type) || l->let.type->kind == IRON_TYPE_BOOL))
                    owns = true;
            }
            hold_temps_to_next(ca_blk, 0);
            iron_hir_block_add_stmt(ca_blk, s);
            if (owns) {
                iron_hir_block_add_stmt(blk, iron_hir_stmt_block(mod, ca_blk, span));
            } else {
                for (int i = 0; i < ca_blk->stmt_count; i++)
                    iron_hir_block_add_stmt(blk, ca_blk->stmts[i]);
            }
        } else {
            bool saved_at = ctx->lowering_assign_target;
            ctx->lowering_assign_target = as->target &&
                                          as->target->kind == IRON_NODE_IDENT;
            IronHIR_Expr *target = assign_target_place(lower_expr_hir(ctx, as->target));
            ctx->lowering_assign_target = saved_at;
            IronHIR_Expr *value  = lower_expr_hir(ctx, as->value);
            /* The setter of a `pub var` field keeps a copy of its argument,
             * which the caller still owns and ends after the call. Every
             * other owning type gets that copy where a place is stored
             * into a field; a list never does, because user code cannot
             * store a list it was lent without `copy()` or `take()`
             * (E0328), a rule the generated body is exempt from. Without
             * the copy the field and the caller's list shared one buffer
             * and both freed it (#1827). */
            if (ctx->in_synth_setter && value && value->type &&
                value->type->kind == IRON_TYPE_ARRAY && value->type->array.size < 0 &&
                !value->type->array.is_bounded) {
                IronHIR_Expr **no_args = NULL;
                value = iron_hir_expr_method_call(mod, value, "copy", no_args, 0,
                                                  value->type, span);
            }
            IronHIR_Stmt *s = iron_hir_stmt_assign(mod, target, value, span);
            iron_hir_block_add_stmt(blk, s);
        }
        return NULL;
    }

    /* ── If / elif / else (desugar elif chain to nested if-in-else) ────────── */
    case IRON_NODE_IF: {
        Iron_IfStmt *is = (Iron_IfStmt *)node;

        /* Helper: lower body (Iron_Block*) into a new HIR block */
        IronHIR_Block *then_blk = iron_hir_block_create(mod);
        lower_block_hir(ctx, (Iron_Block *)is->body, then_blk);

        IronHIR_Block *else_blk = NULL;

        if (is->elif_count > 0) {
            /* Build elif chain from the inside out */
            /* Start with the final else (if any) */
            IronHIR_Block *inner_else = NULL;
            if (is->else_body) {
                inner_else = iron_hir_block_create(mod);
                lower_block_hir(ctx, (Iron_Block *)is->else_body, inner_else);
            }

            /* Walk elifs from last to first, wrapping inner_else each time */
            for (int ei = is->elif_count - 1; ei >= 0; ei--) {
                IronHIR_Expr  *elif_cond = lower_expr_hir(ctx, is->elif_conds[ei]);
                IronHIR_Block *elif_then = iron_hir_block_create(mod);
                lower_block_hir(ctx, (Iron_Block *)is->elif_bodies[ei], elif_then);

                /* Create wrapping if stmt */
                IronHIR_Stmt *elif_if = iron_hir_stmt_if(mod, elif_cond,
                                                          elif_then, inner_else,
                                                          is->elif_conds[ei]->span);
                /* The "else" of the outer if is a block containing this elif if */
                IronHIR_Block *wrapper = iron_hir_block_create(mod);
                iron_hir_block_add_stmt(wrapper, elif_if);
                inner_else = wrapper;
            }
            else_blk = inner_else;
        } else if (is->else_body) {
            else_blk = iron_hir_block_create(mod);
            lower_block_hir(ctx, (Iron_Block *)is->else_body, else_blk);
        }

        IronHIR_Expr *cond = lower_expr_hir(ctx, is->condition);
        IronHIR_Stmt *s = iron_hir_stmt_if(mod, cond, then_blk, else_blk, span);
        iron_hir_block_add_stmt(blk, s);
        return NULL;
    }

    case IRON_NODE_BREAK:
    case IRON_NODE_CONTINUE: {
        iron_hir_block_add_stmt(blk, iron_hir_stmt_loop_jump(
            mod, node->kind == IRON_NODE_BREAK ? IRON_HIR_STMT_BREAK : IRON_HIR_STMT_CONTINUE,
            span));
        return NULL;
    }

    /* ── While loop ────────────────────────────────────────────────────────── */
    case IRON_NODE_WHILE: {
        Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
        IronHIR_Expr  *cond     = lower_expr_hir(ctx, ws->condition);
        IronHIR_Block *body_blk = iron_hir_block_create(mod);
        lower_block_hir(ctx, (Iron_Block *)ws->body, body_blk);
        IronHIR_Stmt *s = iron_hir_stmt_while(mod, cond, body_blk, span);
        iron_hir_block_add_stmt(blk, s);
        return NULL;
    }

    /* ── For loop ──────────────────────────────────────────────────────────── */
    case IRON_NODE_FOR: {
        Iron_ForStmt *fs = (Iron_ForStmt *)node;

        /* Parallel for */
        if (fs->is_parallel) {
            /* Allocate a VarId for the loop variable */
            IronHIR_VarId loop_var = iron_hir_alloc_var(mod, fs->var_name,
                                                         iron_type_make_primitive(IRON_TYPE_INT),
                                                         true);
            IronHIR_Expr *range_expr = lower_expr_hir(ctx, fs->iterable);

            /* The body is lowered once, when the chunk function is lifted
             * (LIFT_PARALLEL_FOR): lowering it here as well lifted every
             * spawn, parallel for and lambda nested in it twice (C compile
             * error on the copy's missing env type). */
            IronHIR_Block *pfor_body = iron_hir_block_create(mod);

            /* Assign lifted name first so the HIR expr can store it */
            char lifted_name[64];
            snprintf(lifted_name, sizeof(lifted_name), "__pfor_%d",
                     ctx->lift_counter++);
            char *name_copy = (char *)iron_arena_alloc(
                ctx->module->arena,
                strlen(lifted_name) + 1,
                _Alignof(char));
            if (!name_copy) iron_oom_abort("hir_lower.c:lower_stmt_hir parallel_for lifted_name");
            memcpy(name_copy, lifted_name, strlen(lifted_name) + 1);

            Iron_Type *void_ty = iron_type_make_primitive(IRON_TYPE_VOID);
            IronHIR_Expr *pfor_expr = iron_hir_expr_parallel_for(mod, loop_var,
                                                                   range_expr,
                                                                   pfor_body,
                                                                   void_ty, name_copy, span);
            if (fs->pool_expr) pfor_expr->parallel_for.pool = lower_expr_hir(ctx, fs->pool_expr);

            /* Module globals are NOT captures — the chunk body reads the
             * file-scope static directly (compact the AST list in place). */
            fs->pfor_capture_count = filter_global_captures(
                ctx, fs->pfor_captures, fs->pfor_capture_count);

            /* Resolve pfor capture VarIds from current (outer) scope while it is live */
            if (fs->pfor_capture_count > 0 && fs->pfor_captures) {
                pfor_expr->parallel_for.capture_var_ids = resolve_captures(
                    ctx, fs->pfor_captures, fs->pfor_capture_count, span, &pfor_expr->parallel_for.capture_reads);
                pfor_expr->parallel_for.captures        = fs->pfor_captures;
                pfor_expr->parallel_for.capture_count   = fs->pfor_capture_count;
            }

            IronHIR_Stmt *s = iron_hir_stmt_expr(mod, pfor_expr, span);
            iron_hir_block_add_stmt(blk, s);

            /* Queue for lifting — store capture info while outer scope is still live */
            LiftPending lp;
            memset(&lp, 0, sizeof(lp));
            lp.kind             = LIFT_PARALLEL_FOR;
            lp.ast_node         = node;
            lp.lifted_name      = name_copy;
            lp.enclosing_func   = ctx->current_func_name;
            lp.captures         = fs->pfor_captures;
            lp.capture_count    = fs->pfor_capture_count;
            lp.capture_var_ids  = pfor_expr->parallel_for.capture_var_ids;
            lp.capture_reads    = pfor_expr->parallel_for.capture_reads;
            arrput(ctx->pending_lifts, lp);
            return NULL;
        }

        /* Determine if this is a range for (iterable is a binary .. expr or
         * a range-typed expression) vs an array/collection for. */
        bool is_range = false;
        if (fs->iterable && fs->iterable->kind == IRON_NODE_BINARY) {
            Iron_BinaryExpr *bin = (Iron_BinaryExpr *)fs->iterable;
            if (bin->op == IRON_TOK_DOTDOT) {
                is_range = true;
            }
        }
        /* Also treat integer-typed iterables as range */
        if (!is_range && fs->iterable) {
            Iron_Type *it_ty = expr_type(fs->iterable);
            if (it_ty && iron_type_is_integer(it_ty)) {
                is_range = true;
            }
        }

        if (is_range) {
            /* Desugar: for i in start..end → while loop with counter */
            IronHIR_VarId loop_var = iron_hir_alloc_var(mod, hir_local_name(ctx, fs->var_name),
                                                         iron_type_make_primitive(IRON_TYPE_INT),
                                                         true);
            Iron_Type *int_ty = iron_type_make_primitive(IRON_TYPE_INT);
            Iron_Span  s0 = span;

            /* Extract start and end from the .. expression */
            IronHIR_Expr *start_expr = NULL;
            IronHIR_Expr *end_expr   = NULL;
            if (fs->iterable->kind == IRON_NODE_BINARY) {
                Iron_BinaryExpr *rng = (Iron_BinaryExpr *)fs->iterable;
                start_expr = lower_expr_hir(ctx, rng->left);
                end_expr   = lower_expr_hir(ctx, rng->right);
            } else {
                /* Single integer bound: iterate 0..n */
                start_expr = iron_hir_expr_int_lit(mod, 0, int_ty, s0);
                end_expr   = lower_expr_hir(ctx, fs->iterable);
            }

            /* The bound is evaluated once, before the first iteration
             * (manual 4.6: the integers 0 to n - 1): re-reading it in the
             * condition made `for i in range(n)` stop early when the body
             * changed n. */
            if (end_expr && end_expr->kind != IRON_HIR_EXPR_INT_LIT) {
                IronHIR_VarId end_var = iron_hir_alloc_var(mod, "__range_end", int_ty, false);
                iron_hir_block_add_stmt(blk, iron_hir_stmt_let(mod, end_var, int_ty,
                                                               end_expr, false, s0));
                end_expr = iron_hir_expr_ident(mod, end_var, "__range_end", int_ty, s0);
            }

            /* STMT_LET i = start, mutable */
            IronHIR_Stmt *init_stmt = iron_hir_stmt_let(mod, loop_var, int_ty,
                                                          start_expr, true, s0);
            iron_hir_block_add_stmt(blk, init_stmt);

            /* Condition: i < end */
            IronHIR_Expr *i_ref    = iron_hir_expr_ident(mod, loop_var,
                                                           fs->var_name, int_ty, s0);
            Iron_Type     *bool_ty  = iron_type_make_primitive(IRON_TYPE_BOOL);
            IronHIR_Expr  *cond     = iron_hir_expr_binop(mod, IRON_HIR_BINOP_LT,
                                                           i_ref, end_expr,
                                                           bool_ty, s0);

            /* Declare loop var in scope for body lowering */
            push_scope(ctx);
            declare_var(ctx, fs->var_name, loop_var);
            /* Lower user body into an inner block so defer fires before increment */
            IronHIR_Block *inner_blk = iron_hir_block_create(mod);
            lower_block_hir(ctx, (Iron_Block *)fs->body, inner_blk);
            pop_scope(ctx);

            /* Wrap user body in BLOCK stmt — gives it its own defer scope so any
             * deferred stmts inside the loop body fire at the end of the iteration
             * scope, before the loop increment below. */
            IronHIR_Stmt *block_stmt = iron_hir_stmt_block(mod, inner_blk, s0);

            /* The body is the user's block; the increment is the loop's
             * step, which `continue` also runs. */
            IronHIR_Block *body_blk = iron_hir_block_create(mod);
            iron_hir_block_add_stmt(body_blk, block_stmt);
            IronHIR_Block *step_blk = iron_hir_block_create(mod);

            /* Append increment: i = i + 1 (runs after defer scope exits) */
            IronHIR_Expr *i_ref2  = iron_hir_expr_ident(mod, loop_var,
                                                          fs->var_name, int_ty, s0);
            IronHIR_Expr *one     = iron_hir_expr_int_lit(mod, 1, int_ty, s0);
            IronHIR_Expr *inc     = iron_hir_expr_binop(mod, IRON_HIR_BINOP_ADD,
                                                         i_ref2, one, int_ty, s0);
            inc->binop.counter = true;
            IronHIR_Expr *i_tgt   = iron_hir_expr_ident(mod, loop_var,
                                                          fs->var_name, int_ty, s0);
            IronHIR_Stmt *inc_stmt = iron_hir_stmt_assign(mod, i_tgt, inc, s0);
            iron_hir_block_add_stmt(step_blk, inc_stmt);

            IronHIR_Stmt *ws = iron_hir_stmt_while(mod, cond, body_blk, s0);
            ws->while_loop.step = step_blk;
            iron_hir_block_add_stmt(blk, ws);
        } else {
            /* Array/collection for: STMT_FOR */
            IronHIR_VarId loop_var = iron_hir_alloc_var(mod, hir_local_name(ctx, fs->var_name),
                                                         expr_type(fs->iterable),
                                                         false);
            mod->name_table[loop_var].is_loop_copy = true;
            {   /* the element its slot holds (#2227) */
                Iron_Type *itt = expr_type(fs->iterable);
                Iron_Type *el = !itt ? NULL
                    : itt->kind == IRON_TYPE_ARRAY ? itt->array.elem
                    : itt->kind == IRON_TYPE_VIEW ? itt->view.elem : NULL;
                if (el) hmput(ctx->loop_elems, loop_var, el);
            }
            IronHIR_Expr *iterable = lower_expr_hir(ctx, fs->iterable);

            /* Map / Set iteration (#193) is a loop over a snapshot of the
             * keys: `for (k, v) in m` runs `for k in m.keys() { val v =
             * m.get(k) ... }` and `for x in s` runs over `s.values()`. The
             * snapshot list is released when the loop exits (iter temps) and
             * each value copy at the end of its iteration (LET drop), so the
             * body may not grow or shrink the map it iterates: a removed key
             * would make the lookup panic. */
            Iron_Type *it_t = iterable ? iterable->type : NULL;
            if (it_t && it_t->kind == IRON_TYPE_RC && it_t->rc.inner &&
                it_t->rc.inner->kind == IRON_TYPE_OBJECT && it_t->rc.inner->object.decl &&
                it_t->rc.inner->object.decl->name &&
                (strcmp(it_t->rc.inner->object.decl->name, "Map") == 0 ||
                 strcmp(it_t->rc.inner->object.decl->name, "Set") == 0))
                it_t = it_t->rc.inner;   /* the rc handle's methods are the table's */
            bool it_map = it_t && it_t->kind == IRON_TYPE_OBJECT && it_t->object.decl &&
                          it_t->object.decl->name && it_t->object.elem &&
                          strcmp(it_t->object.decl->name, "Map") == 0;
            bool it_set = it_t && it_t->kind == IRON_TYPE_OBJECT && it_t->object.decl &&
                          it_t->object.decl->name && it_t->object.elem &&
                          strcmp(it_t->object.decl->name, "Set") == 0;
            IronHIR_Expr *map_again = NULL;   /* the map, for the per-key lookup */
            IronHIR_Block *loop_blk = blk;    /* where the loop goes */
            /* A `copy` block may make the copied key equal to another key or
             * to none: such a loop finds each value by the entry its key was
             * copied from, which a walk of the table keeps track of (#4081). */
            IronHIR_VarId walk = IRON_HIR_VAR_INVALID;
            Iron_Type *walk_t = NULL;
            if (it_map || it_set) {
                Iron_Type *key_t = it_t->object.elem;
                Iron_Type *list_t = iron_type_make_array(mod->arena, key_t, -1, false);
                if (it_map) {
                    /* A binding or a field of one is read where it is, by
                     * the snapshot and by every lookup. Anything else is
                     * evaluated once: a call on the way (`make().items`,
                     * `m.get(k).items`) ran again for every entry, and each
                     * run's temporary was gone before the body read the
                     * value it lent (#1572). */
                    Iron_Node *root = fs->iterable;
                    while (root && root->kind == IRON_NODE_FIELD_ACCESS)
                        root = ((Iron_FieldAccess *)root)->object;
                    bool place = root && root->kind == IRON_NODE_IDENT;
                    if (place) {
                        map_again = lower_expr_hir(ctx, fs->iterable);
                    } else {
                        /* Bind it once, iterate the binding. A table
                         * inside a temporary (`make().items`) needs the
                         * temporary for as long as it is read: the loop
                         * holds it in a block of its own and drops it when
                         * it is left. */
                        IronHIR_Expr **handle = made_handle_of(&iterable);
                        IronHIR_Expr **owner = handle ? handle : place_start(&iterable);
                        /* A table of the object behind a handle a call made
                         * whose copy runs a block of the program is read
                         * where the object has it, like the table of a
                         * named handle (#2579). */
                        bool in_place = handle &&
                                        !iron_type_map_value_lends(it_t->object.elem2) &&
                                        type_copy_runs_block(ctx, it_t);
                        if (owner != &iterable && (*owner)->type &&
                            !iron_hir_expr_is_place(iterable)) {
                            loop_blk = iron_hir_block_create(mod);
                            bind_place_start(ctx, owner, "__for_owner", loop_blk, span);
                        }
                        if (in_place) map_again = field_path_again(mod, iterable);
                        if (!map_again) {
                            const char *nm = for_temp_name(mod, "__for_map", ctx->lift_counter++);
                            Iron_Type *bind_t = iterable->type;
                            IronHIR_VarId mv = iron_hir_alloc_var(mod, nm, bind_t, false);
                            IronHIR_Stmt *let = iron_hir_stmt_let(mod, mv, bind_t, iterable, false, span);
                            /* A table that cannot be copied (its values are
                             * lent, 9.10) and that belongs to something else
                             * (`m.get(k)`, `xs[i]`, `xs.get(i).items`) is read
                             * in place: the binding views it and neither copies
                             * nor drops it. A copy duplicated nocopy values,
                             * which were then dropped twice (#1572). Every
                             * table that lends on the way stays pinned until
                             * the loop is left. */
                            if (it_t == bind_t && iron_type_map_value_lends(it_t->object.elem2) &&
                                iron_hir_expr_is_place(iterable)) {
                                let->let.borrows = true;
                                if (iron_hir_scope_map_loans(iterable) && loop_blk == blk)
                                    loop_blk = iron_hir_block_create(mod);
                            }
                            iron_hir_block_add_stmt(loop_blk, let);
                            iterable = iron_hir_expr_ident(mod, mv, nm, bind_t, span);
                            map_again = iron_hir_expr_ident(mod, mv, nm, bind_t, span);
                        }
                    }
                }
                if (map_again && fs->var_name2 && type_copy_runs_copy_block(ctx, key_t)) {
                    IronHIR_Expr *walked = field_path_again(mod, map_again);
                    if (!walked) walked = lower_expr_hir(ctx, fs->iterable);
                    walk_t = iron_type_make_ptr(mod->arena, iron_type_make_primitive(IRON_TYPE_UINT8), true);
                    walk = iron_hir_alloc_var(mod, "__for_walk", walk_t, false);
                    if (loop_blk == blk) loop_blk = iron_hir_block_create(mod);
                    iron_hir_block_add_stmt(loop_blk, iron_hir_stmt_let(mod, walk, walk_t,
                        iron_hir_expr_method_call(mod, walked, "walk", NULL, 0, walk_t, span), false, span));
                }
                iterable = iron_hir_expr_method_call(mod, iterable, it_map ? "keys" : "values",
                                                     NULL, 0, list_t, span);
                for (ptrdiff_t vi = arrlen(mod->name_table) - 1; vi >= 0; vi--) {
                    if (mod->name_table[vi].id == loop_var) {
                        mod->name_table[vi].type = key_t;
                        break;
                    }
                }
            }

            if (iterable && iterable->type &&
                iterable->type->kind == IRON_TYPE_STRING) {
                /* for c in s iterates s.chars(): one String per character. */
                Iron_Type *chars_ty = iron_type_make_array(
                    mod->arena, iterable->type, -1, false);
                iterable = iron_hir_expr_method_call(mod, iterable, "chars",
                                                     NULL, 0, chars_ty, span);
                /* The loop variable's HIR type mirrors the iterable's. */
                for (ptrdiff_t vi = arrlen(mod->name_table) - 1; vi >= 0; vi--) {
                    if (mod->name_table[vi].id == loop_var) {
                        mod->name_table[vi].type = chars_ty;
                        break;
                    }
                }
            }

            /* A list or an array that is a part of a temporary, or that
             * lies behind a temporary handle (`for s in get()` with a
             * `shared` list, `for s in make().row`, `for s in grid()[0]`),
             * whose elements cannot be copied: the loop keeps the temporary
             * in a binding of a block of its own and runs over the part of
             * that binding, as `val t = get()` followed by `for s in t`
             * does (#2433). Read out of the temporary, the list was cloned
             * or the bytes of the array were copied, the temporary was
             * dropped, and what the loop then read owned each `nocopy`
             * object, lock or `Box` of an element a second time, or not
             * any more (#2664). Elements that can be copied are read out of
             * a copy the loop owns, as before, unless copying them runs a
             * block of the program and they lie behind a handle: the object
             * keeps them, and the loop runs over them where they are, as
             * it does over `h.xs` (#2579). */
            IronHIR_Expr **made = !it_map && !it_set && iterable ? made_handle_of(&iterable) : NULL;
            if (!it_map && !it_set && iterable && iterable->type &&
                iterable->type->kind == IRON_TYPE_ARRAY && iterable->type->array.elem &&
                (iron_type_kept_nocopy_part(iterable->type->array.elem) ||
                 iron_type_lent_part(iterable->type->array.elem) ||
                 (made &&
                  type_copy_runs_block(ctx, iterable->type->array.elem))) &&
                !iron_hir_expr_is_place(iterable)) {
                IronHIR_Expr **owner = made ? made : place_start(&iterable);
                /* What is bound is a value of its own: the result of a
                 * call, or a value that is built here (`(shared Bag(0)).l`,
                 * `[mk(0), mk(1)][0]`). A list a call returns is the loop's
                 * own as a temporary and is released by it; an array of fixed
                 * size or a bounded vector keeps its elements in its bytes
                 * and is bound as a part of a temporary is. */
                IronHIR_Expr *root = *owner;
                bool owned = made ||
                    (iron_hir_expr_is_owned_temporary(root) || root->kind == IRON_HIR_EXPR_HEAP ||
                     root->kind == IRON_HIR_EXPR_RC || root->kind == IRON_HIR_EXPR_CONSTRUCT ||
                     root->kind == IRON_HIR_EXPR_ARRAY_LIT);
                /* (A list written as a literal is bound as well: the loop
                 * then keeps its variable as it does over a `val`.) */
                bool inline_elems = iterable->type->array.size >= 0 || iterable->type->array.is_bounded ||
                                    (root && root->kind == IRON_HIR_EXPR_ARRAY_LIT);
                if (owned && (owner != &iterable || inline_elems) && root->type) {
                    loop_blk = iron_hir_block_create(mod);
                    bind_place_start(ctx, owner, "__for_owner", loop_blk, span);
                }
            }

            push_scope(ctx);
            declare_var(ctx, fs->var_name, loop_var);
            IronHIR_Block *body_blk = iron_hir_block_create(mod);
            if (it_map && fs->var_name2 && map_again) {
                /* val v = m.get(k): an owned copy of the entry's value. */
                Iron_Type *val_t = it_t->object.elem2;
                IronHIR_VarId vv = iron_hir_alloc_var(mod, hir_local_name(ctx, fs->var_name2), val_t, false);
                IronHIR_Expr **gargs = (IronHIR_Expr **)iron_arena_alloc(
                    mod->arena, sizeof(IronHIR_Expr *), _Alignof(IronHIR_Expr *));
                if (!gargs) iron_oom_abort("hir_lower.c:for map get");
                bool by_walk = walk != IRON_HIR_VAR_INVALID;
                gargs[0] = by_walk ? iron_hir_expr_ident(mod, walk, "__for_walk", walk_t, span)
                                   : iron_hir_expr_ident(mod, loop_var, fs->var_name, it_t->object.elem, span);
                IronHIR_Expr *get = iron_hir_expr_method_call(mod, map_again, "get", gargs, 1, val_t, span);
                get->method_call.by_walk = by_walk;
                IronHIR_Stmt *let = iron_hir_stmt_let(mod, vv, val_t, get, false, span);
                /* A value holding an interface or nocopy part is lent to the body, as a
                 * list element is: the table keeps owning it (#1313). */
                if (iron_hir_map_get_lends(get)) {
                    let->let.borrows = true;
                    get->method_call.scoped_loan = true;
                }
                iron_hir_block_add_stmt(body_blk, let);
                declare_var(ctx, fs->var_name2, vv);
            }
            lower_block_hir(ctx, (Iron_Block *)fs->body, body_blk);
            pop_scope(ctx);

            IronHIR_Stmt *s = iron_hir_stmt_for(mod, loop_var, iterable,
                                                  body_blk, span);
            /* A slice made in the header whose bounds only read (#2357). */
            {
                const Iron_Node *it = fs->iterable;
                for (int depth = 0; depth < 8 && it && it->kind == IRON_NODE_METHOD_CALL &&
                                    ((const Iron_MethodCallExpr *)it)->intrinsic == IRON_INTR_VIEW_AS_READ &&
                                    ((const Iron_MethodCallExpr *)it)->arg_count == 0; depth++)
                    it = ((const Iron_MethodCallExpr *)it)->object;
                s->for_loop.header_slice = iron_for_header_slice(it) != NULL;
            }
            iron_hir_block_add_stmt(loop_blk, s);
            if (loop_blk != blk)
                iron_hir_block_add_stmt(blk, iron_hir_stmt_block(mod, loop_blk, span));
        }
        return NULL;
    }

    /* ── Match statement ───────────────────────────────────────────────────── */
    case IRON_NODE_MATCH: {
        Iron_MatchStmt *ms    = (Iron_MatchStmt *)node;
        Iron_Type      *scrut_ty = expr_type(ms->subject);
        Iron_Type      *scrut_base = scrut_ty && scrut_ty->kind == IRON_TYPE_NULLABLE
                                     ? scrut_ty->nullable.inner : scrut_ty;
        if (scrut_base && scrut_base->kind == IRON_TYPE_INTERFACE) {
            /* A type match (#179) is an if/else chain of tag tests. The
             * subject is read in place when it is a local binding, else
             * evaluated once into a temporary; each arm's binding is a
             * read-only view of the payload. */
            Iron_Type *bool_ty = iron_type_make_primitive(IRON_TYPE_BOOL);
            IronHIR_Block *subject_block = blk;
            IronHIR_VarId subj = IRON_HIR_VAR_INVALID;
            const char *subj_name = "__type_match";
            if (ms->subject && ms->subject->kind == IRON_NODE_IDENT) {
                subj = lookup_var(ctx, ((Iron_Ident *)ms->subject)->name);
                subj_name = ((Iron_Ident *)ms->subject)->name;
            }
            bool subj_is_local = subj != IRON_HIR_VAR_INVALID;
            /* An optional binding narrowed by a null check is read in place
             * as the optional it is stored as, like one that is not narrowed
             * (#2432). (A loop variable's HIR type is its iterable's.) */
            if (subj_is_local && scrut_ty->kind == IRON_TYPE_INTERFACE) {
                ptrdiff_t li = hmgeti(ctx->loop_elems, subj);
                Iron_Type *stored = li >= 0 ? ctx->loop_elems[li].value : hir_var_type(mod, subj);
                if (narrowed_is_unwrap(stored, scrut_ty)) scrut_ty = stored;
            }
            if (subj == IRON_HIR_VAR_INVALID) {
                subj_name = "__type_match";
                subj = iron_hir_alloc_var(mod, subj_name, scrut_ty, false);
                IronHIR_Expr *sv = lower_expr_hir(ctx, ms->subject);
                /* A part of the object behind a handle a call made: the
                 * match keeps the handle and reads the part where the
                 * object has it, as `val h = get(); match h.shape` does
                 * (#2579). Read out of the handle, a value that cannot be
                 * copied was dropped by the match and by the object. */
                IronHIR_Block *owner_block = NULL;
                IronHIR_Expr **handle = made_handle_of(&sv);
                if (handle) {
                    owner_block = iron_hir_block_create(mod);
                    iron_hir_block_add_stmt(blk, iron_hir_stmt_block(mod, owner_block, span));
                    bind_place_start(ctx, handle, "__match_owner", owner_block, span);
                    subject_block = blk = owner_block;
                } else {
                    match_keeps_temporary(ctx, &sv, &subject_block, span);
                }
                IronHIR_Stmt *let = iron_hir_stmt_let(mod, subj, scrut_ty, sv, false, span);
                if (iron_hir_expr_is_place(sv) && iron_type_kept_nocopy_part(scrut_ty) &&
                    !iron_hir_map_get_lends(sv)) {
                    /* A value that cannot be copied, read where another
                     * owner keeps it (a field, an element, a global): the
                     * binding owned the same bytes and dropped them a
                     * second time, and an element read with `get` was
                     * viewed with nothing to keep it (#2397). The match is
                     * lent the value instead, for a block of its own; a
                     * table on the way to it stays pinned for that block. */
                    if (subject_block == blk) subject_block = iron_hir_block_create(mod);
                    let->let.subject_lent = true;
                    iron_hir_scope_map_loans(sv);
                } else if (iron_type_holds_interface(sv->type) &&
                           (iron_hir_map_get_lends(sv) ||
                            (iron_hir_expr_is_borrowed_elem(sv) &&
                             iron_hir_expr_is_owned_temporary(sv->method_call.object)))) {
                    /* What a map lends is viewed for the match and its
                     * table stays pinned; an element of a list that is a
                     * temporary (`items().get(0)`) is viewed too, the
                     * list being kept for the match and out of reach of
                     * the arms. A `get` of any other list has nothing
                     * that keeps the element while the arms run, so it is
                     * copied for the match as `xs[i]` is: an arm that
                     * replaced the element read freed memory (#2409). */
                    subject_block = iron_hir_block_create(mod);
                    sv->method_call.scoped_loan = true;
                    let->let.borrows = true;
                } else if (!iron_hir_expr_is_place(sv)) {
                    /* A temporary (`match shape(1) { ... }`) is the
                     * match's own and is dropped when the match is left,
                     * as an enum subject is (#2913); held in the block
                     * around the match, it lived to the end of that block
                     * and its `drop` block ran there. */
                    subject_block = iron_hir_block_create(mod);
                }
                iron_hir_block_add_stmt(subject_block, let);
            }
            IronHIR_Block *else_blk = NULL;
            if (ms->else_body) {
                else_blk = iron_hir_block_create(mod);
                lower_block_hir(ctx, (Iron_Block *)ms->else_body, else_blk);
            }
            for (int i = ms->case_count - 1; i >= 0; i--) {
                Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                if (!mc || !mc->pattern) continue;
                const char *tn = NULL, *bname = NULL;
                if (mc->pattern->kind == IRON_NODE_PATTERN) {
                    Iron_Pattern *p = (Iron_Pattern *)mc->pattern;
                    tn = p->variant_name;
                    if (p->binding_count == 1 && p->binding_names) bname = p->binding_names[0];
                } else if (mc->pattern->kind == IRON_NODE_IDENT) {
                    tn = ((Iron_Ident *)mc->pattern)->name;
                }
                Iron_Symbol *ts = tn ? iron_scope_lookup_any(ctx->global_scope, tn) : NULL;
                Iron_Type *tt = ts ? ts->type : NULL;
                if (!tt) continue;
                IronHIR_Expr *subj_ref = iron_hir_expr_ident(mod, subj, subj_name, scrut_ty, span);
                IronHIR_Expr *cond = iron_hir_expr_is(mod, subj_ref, tt, span);
                cond->type = bool_ty;
                IronHIR_Block *then_blk = iron_hir_block_create(mod);
                push_scope(ctx);
                if (bname) {
                    IronHIR_VarId bv = iron_hir_alloc_var(mod, hir_local_name(ctx, bname), tt, false);
                    declare_var(ctx, bname, bv);
                    __typeof__(ctx->type_views[0].value) tv = { subj, subj_name, scrut_ty, tt, NULL };
                    /* The subject is read in place: the arm states its
                     * view of it first, for a subject that other code can
                     * replace while the arm runs (#2019). */
                    if (subject_block == blk && subj_is_local) {
                        IronHIR_VarId vv = iron_hir_alloc_var(mod, "__type_view", scrut_ty, false);
                        IronHIR_Expr *sref = iron_hir_expr_ident(mod, subj, subj_name, scrut_ty, span);
                        tv.view = iron_hir_stmt_let(mod, vv, scrut_ty, sref, false, span);
                        tv.view->let.type_view = true;
                        tv.view->let.view_arm = then_blk;
                        iron_hir_block_add_stmt(then_blk, tv.view);
                    }
                    hmput(ctx->type_views, bv, tv);
                }
                lower_block_hir(ctx, (Iron_Block *)mc->body, then_blk);
                pop_scope(ctx);
                /* Without an else arm the checker proved the match
                 * exhaustive: the last arm needs no test, so the chain ends
                 * in an else and a match whose arms all return terminates. */
                if (!else_blk) {
                    else_blk = then_blk;
                    continue;
                }
                IronHIR_Stmt *ifs = iron_hir_stmt_if(mod, cond, then_blk, else_blk, span);
                IronHIR_Block *chain = iron_hir_block_create(mod);
                iron_hir_block_add_stmt(chain, ifs);
                else_blk = chain;
            }
            if (else_blk)
                iron_hir_block_add_stmt(subject_block, iron_hir_stmt_block(mod, else_blk, span));
            if (subject_block != blk)
                iron_hir_block_add_stmt(blk, iron_hir_stmt_block(mod, subject_block, span));
            return NULL;
        }
        IronHIR_Expr   *scrut = lower_expr_hir(ctx, ms->subject);
        IronHIR_MatchArm *arms = NULL;
        /* A payload enum produced for the match alone (`match make() {...}`)
         * belongs to nothing else: hold it in a binding of a block around
         * the match, as `val r = make(); match r {...}` would, so it is
         * dropped when the match ends or an arm leaves it (#1119). */
        IronHIR_Block *match_blk = blk;
        IronHIR_VarId subj_var = IRON_HIR_VAR_INVALID;
        /* A part of the object behind a handle a call made belongs to that
         * object: the handle is held instead, and the subject is read where
         * the object has it (#2579). */
        IronHIR_Expr **handle = scrut ? made_handle_of(&scrut) : NULL;
        if (handle && scrut_ty && scrut_ty->kind == IRON_TYPE_ENUM && scrut_ty->enu.decl &&
            scrut_ty->enu.decl->has_payloads) {
            match_blk = iron_hir_block_create(mod);
            bind_place_start(ctx, handle, "__match_owner", match_blk, span);
        } else if (scrut_ty && scrut_ty->kind == IRON_TYPE_ENUM && scrut_ty->enu.decl &&
                   scrut_ty->enu.decl->has_payloads &&
                   match_keeps_temporary(ctx, &scrut, &match_blk, span)) {
            /* The arms view the payload in the temporary. */
        } else if (scrut_ty && scrut_ty->kind == IRON_TYPE_ENUM && scrut_ty->enu.decl &&
                   scrut_ty->enu.decl->has_payloads && iron_hir_expr_is_owned_temporary(scrut)) {
            match_blk = iron_hir_block_create(mod);
            IronHIR_VarId sv = iron_hir_alloc_var(mod, "__match_subj", scrut_ty, false);
            subj_var = sv;
            IronHIR_Stmt *let = iron_hir_stmt_let(mod, sv, scrut_ty, scrut, false, span);
            let->let.match_subject = true;
            iron_hir_block_add_stmt(match_blk, let);
            scrut = iron_hir_expr_ident(mod, sv, "__match_subj", scrut_ty, span);
        }

        for (int i = 0; i < ms->case_count; i++) {
            Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
            IronHIR_Expr  *pat = lower_expr_hir(ctx, mc->pattern);
            IronHIR_Block *mbody = iron_hir_block_create(mod);

            /* For ADT patterns: push scope, inject binding LET stmts, lower body */
            if (mc->pattern && mc->pattern->kind == IRON_NODE_PATTERN) {
                Iron_Pattern *ast_pat = (Iron_Pattern *)mc->pattern;
                push_scope(ctx);
                inject_pattern_let_stmts(ctx, mbody, scrut, scrut_ty,
                                          ast_pat, "", span);
                /* The one payload of an arm of a subject held for the
                 * match alone can move out of it (`$take_payload`, #2245):
                 * the subject is then not dropped. */
                if (subj_var != IRON_HIR_VAR_INVALID && ast_pat->binding_count == 1 &&
                    ast_pat->binding_names && ast_pat->binding_names[0] &&
                    !(ast_pat->nested_patterns && ast_pat->nested_patterns[0]) &&
                    !iron_type_enum_has_boxed_payload(scrut_ty)) {
                    int pvi = -1;
                    for (int v = 0; v < scrut_ty->enu.decl->variant_count; v++) {
                        Iron_EnumVariant *ev = (Iron_EnumVariant *)scrut_ty->enu.decl->variants[v];
                        if (ev && ev->name && strcmp(ev->name, ast_pat->variant_name) == 0) pvi = v;
                    }
                    IronHIR_VarId pv = lookup_var(ctx, ast_pat->binding_names[0]);
                    if (pvi >= 0 && pv != IRON_HIR_VAR_INVALID &&
                        ((Iron_EnumVariant *)scrut_ty->enu.decl->variants[pvi])->payload_count == 1)
                        hmput(ctx->payload_owners, pv, subj_var);
                }
                lower_block_hir(ctx, (Iron_Block *)mc->body, mbody);
                pop_scope(ctx);
            } else {
                lower_block_hir(ctx, (Iron_Block *)mc->body, mbody);
            }

            IronHIR_MatchArm arm;
            arm.pattern = pat;
            arm.guard   = NULL;
            arm.body    = mbody;
            arrput(arms, arm);
        }

        /* Also handle the else body if present */
        if (ms->else_body) {
            IronHIR_Expr  *null_pat = iron_hir_expr_null_lit(mod, NULL, span);
            IronHIR_Block *else_blk = iron_hir_block_create(mod);
            lower_block_hir(ctx, (Iron_Block *)ms->else_body, else_blk);
            IronHIR_MatchArm arm;
            arm.pattern = null_pat;
            arm.guard   = NULL;
            arm.body    = else_blk;
            arrput(arms, arm);
        }

        int arm_count = (int)arrlen(arms);
        IronHIR_Stmt *s = iron_hir_stmt_match(mod, scrut, HIR_ARR(mod, arms), arm_count, span);
        iron_hir_block_add_stmt(match_blk, s);
        if (match_blk != blk)
            iron_hir_block_add_stmt(blk, iron_hir_stmt_block(mod, match_blk, span));
        return NULL;
    }

    /* ── Return ────────────────────────────────────────────────────────────── */
    case IRON_NODE_RETURN: {
        Iron_ReturnStmt *rs = (Iron_ReturnStmt *)node;
        IronHIR_Expr    *val = rs->value ? lower_expr_hir(ctx, rs->value) : NULL;
        /* The getter of a `pub` field returns a copy of the field, which
         * the caller owns and ends. Every other owning type gets that
         * copy where a place is returned; a list never does, because user
         * code cannot return a list it does not own without `copy()` or
         * `take()` (E0328), a rule the generated body is exempt from.
         * Without the copy the field and the caller's list shared one
         * buffer and both freed it (#2880; the setter: #1827). */
        if (ctx->in_synth_getter && val && val->type &&
            val->type->kind == IRON_TYPE_ARRAY && val->type->array.size < 0 &&
            !val->type->array.is_bounded) {
            IronHIR_Expr **no_args = NULL;
            val = iron_hir_expr_method_call(mod, val, "copy", no_args, 0, val->type, span);
        }
        IronHIR_Stmt    *s   = iron_hir_stmt_return(mod, val, span);
        s->return_stmt.deferred_names_value = deferred_names_value(ctx, rs->value);
        iron_hir_block_add_stmt(blk, s);
        return NULL;
    }

    /* ── Defer ─────────────────────────────────────────────────────────────── */
    case IRON_NODE_DEFER: {
        Iron_DeferStmt *ds = (Iron_DeferStmt *)node;

        /* Phase 32 DEFER-01: `defer` accepts any statement. Build a defer
         * body (an IronHIR_Block) by lowering ds->expr; the downstream
         * emit_scope_defers / emit_defer_cleanup inline-lower whatever
         * statements defer_body holds at every normal exit edge, in LIFO order
         * (DEFER-03) ahead of local drops (DEFER-04). No machinery change.
         *
         * Pitfall 4: produce NO HIR node before lowering on a genuinely
         * un-lowerable body (NULL / error). */
        if (!ds->expr || ds->expr->kind == IRON_NODE_ERROR) {
            return NULL;
        }

        IronHIR_Block  *defer_body = iron_hir_block_create(mod);
        if (ds->expr->kind == IRON_NODE_FREE) {
            /* `defer free <ident>` fast-path — kept byte-identical to Phase 21
             * so existing `defer free` codegen is unchanged. ds->expr is the
             * IRON_NODE_FREE statement node; lower_expr_hir cannot lower FREE,
             * so we lower its operand and build an IRON_HIR_STMT_FREE. */
            Iron_FreeStmt *fs = (Iron_FreeStmt *)ds->expr;
            IronHIR_Expr *free_val = lower_expr_hir(ctx, fs->expr);
            IronHIR_Stmt *dstmt = iron_hir_stmt_free(mod, free_val, span);
            iron_hir_block_add_stmt(defer_body, dstmt);
        } else if (ds->expr->kind == IRON_NODE_BLOCK) {
            /* `defer { ... }` — lower each inner statement into defer_body
             * (lower_block_hir swaps ctx->current_block + brackets a defer
             * scope around the inner statements). */
            lower_block_hir(ctx, (Iron_Block *)ds->expr, defer_body);
        } else {
            /* General single statement — lower it directly into defer_body by
             * temporarily retargeting ctx->current_block (mirrors the
             * self-append discipline lower_block_hir relies on). */
            IronHIR_Block *saved_block = ctx->current_block;
            ctx->current_block = defer_body;
            lower_stmt_hir(ctx, ds->expr);
            ctx->current_block = saved_block;
        }
        IronHIR_Stmt *s = iron_hir_stmt_defer(mod, defer_body, span);
        iron_hir_block_add_stmt(blk, s);
        /* Push deferred block onto the current scope's defer stack */
        if (ctx->defer_depth > 0) {
            arrput(ctx->defer_stacks[ctx->defer_depth - 1], defer_body);
            arrput(ctx->defer_nodes[ctx->defer_depth - 1], ds->expr);
        }
        return NULL;
    }

    /* ── Free ──────────────────────────────────────────────────────────────── */
    case IRON_NODE_FREE: {
        Iron_FreeStmt *fs = (Iron_FreeStmt *)node;
        IronHIR_Expr  *val = narrowed_binding(lower_expr_hir(ctx, fs->expr));
        IronHIR_Stmt  *s   = iron_hir_stmt_free(mod, val, span);
        iron_hir_block_add_stmt(blk, s);
        return NULL;
    }

    /* ── Leak ──────────────────────────────────────────────────────────────── */
    case IRON_NODE_LEAK: {
        Iron_LeakStmt *ls = (Iron_LeakStmt *)node;
        IronHIR_Expr  *val = narrowed_binding(lower_expr_hir(ctx, ls->expr));
        IronHIR_Stmt  *s   = iron_hir_stmt_leak(mod, val, span);
        iron_hir_block_add_stmt(blk, s);
        return NULL;
    }

    /* ── Spawn ─────────────────────────────────────────────────────────────── */
    case IRON_NODE_SPAWN: {
        Iron_SpawnStmt *ss = (Iron_SpawnStmt *)node;
        const char     *hname = ss->handle_name ? ss->handle_name : "__spawn_handle";

        /* Assign lifted name first so the HIR stmt can store it */
        char lifted_name[64];
        snprintf(lifted_name, sizeof(lifted_name), "__spawn_%d",
                 ctx->lift_counter++);
        char *name_copy = (char *)iron_arena_alloc(
            ctx->module->arena,
            strlen(lifted_name) + 1,
            _Alignof(char));
        if (!name_copy) iron_oom_abort("hir_lower.c:lower_stmt_hir spawn lifted_name");
        memcpy(name_copy, lifted_name, strlen(lifted_name) + 1);

        /* Lowered once, at lift time (see the val-binding spawn above). */
        IronHIR_Block *spawn_body = iron_hir_block_create(mod);

        IronHIR_Stmt *s = iron_hir_stmt_spawn(mod, hname, spawn_body, name_copy, span);
        if (ss->pool_expr) s->spawn.pool = lower_expr_hir(ctx, ss->pool_expr);
        s->spawn.surely_awaited = ss->surely_awaited;

        /* Module globals are NOT captures — the spawned body reads the
         * file-scope static directly (compact the AST list in place). */
        ss->capture_count = filter_global_captures(ctx, ss->captures,
                                                   ss->capture_count);

        /* Resolve capture VarIds from the current (enclosing) scope.
         * capture analysis (pass 3b of semantic pipeline) has already populated
         * ss->captures[]. We resolve each capture name to its outer-scope VarId
         * while the outer scope is still live (Pass 2). */
        if (ss->capture_count > 0 && ss->captures) {
            s->spawn.capture_var_ids = resolve_captures(
                ctx, ss->captures, ss->capture_count, span, &s->spawn.capture_reads);
            s->spawn.captures        = ss->captures;
            s->spawn.capture_count   = ss->capture_count;
        }

        iron_hir_block_add_stmt(blk, s);

        /* Queue for lifting — store capture info while outer scope is still live */
        LiftPending lp;
        memset(&lp, 0, sizeof(lp));
        lp.kind             = LIFT_SPAWN;
        lp.ast_node         = node;
        lp.lifted_name      = name_copy;
        lp.enclosing_func   = ctx->current_func_name;
        lp.captures         = ss->captures;
        lp.capture_count    = ss->capture_count;
        lp.capture_var_ids  = s->spawn.capture_var_ids; /* resolved in outer scope above */
        lp.capture_reads    = s->spawn.capture_reads;
        arrput(ctx->pending_lifts, lp);
        return NULL;
    }

    /* ── Block statement ───────────────────────────────────────────────────── */
    case IRON_NODE_BLOCK: {
        Iron_Block    *inner  = (Iron_Block *)node;
        IronHIR_Block *hblk   = iron_hir_block_create(mod);
        push_scope(ctx);
        lower_block_hir(ctx, inner, hblk);
        pop_scope(ctx);
        IronHIR_Stmt *s = iron_hir_stmt_block(mod, hblk, span);
        iron_hir_block_add_stmt(blk, s);
        return NULL;
    }

    /* Phase 28 ARENA-04/05 (Plan 28-04): `in <arena> { ... }` default-arena
     * block. Lower the arena expression, then the body with in_arena_depth
     * bumped so bare `heap T(...)` inside resolves to the TLS-current arena.
     * hir_to_lir emits ARENA_PUSH on entry + ARENA_POP on every exit edge. */
    case IRON_NODE_IN_ARENA: {
        Iron_InArenaBlock *ia = (Iron_InArenaBlock *)node;
        IronHIR_Expr *arena = ia->arena_expr
            ? lower_expr_hir(ctx, ia->arena_expr) : NULL;
        IronHIR_Block *hblk = iron_hir_block_create(mod);
        ctx->in_arena_depth++;
        push_scope(ctx);
        if (ia->body && ia->body->kind == IRON_NODE_BLOCK) {
            lower_block_hir(ctx, (Iron_Block *)ia->body, hblk);
        }
        pop_scope(ctx);
        ctx->in_arena_depth--;
        IronHIR_Stmt *s = iron_hir_stmt_in_arena(mod, arena, hblk, span);
        iron_hir_block_add_stmt(blk, s);
        return NULL;
    }

    /* ── Expression statement ──────────────────────────────────────────────── */
    /* -Wswitch-enum opt-out: statement lowering handles every real statement
     * kind explicitly above; every other Iron_NodeKind is an expression used
     * as a statement and is routed through lower_expr_hir. */
    default: {
        /* All expressions used as statements */
        IronHIR_Expr *e = lower_expr_hir(ctx, node);
        if (e) {
            IronHIR_Stmt *s = iron_hir_stmt_expr(mod, e, span);
            iron_hir_block_add_stmt(blk, s);
        }
        return NULL;
    }

    } /* end switch */

    return NULL;
}

/* ─────────────────────────────────────────────────────────────────────────── */
/* ── Expression lowering ─────────────────────────────────────────────────── */
/* ─────────────────────────────────────────────────────────────────────────── */

/* 2026-07 remediation (init-body execution): `T(args)` must RUN a
 * user-declared anonymous `init` body, not just map args onto fields
 * positionally. Typecheck already dispatches the arg check against the
 * init's params when one exists (Plan 85-02 PART A), but codegen previously
 * fell through to the v2.2 positional designated-initializer emit, silently
 * skipping the body's side effects (docs/language_definition.md "Init —
 * Mandatory Constructors": Type(args) constructs via the anonymous init).
 *
 * When `ty` is a non-generic object type declaring a user anonymous init
 * with a NON-EMPTY body, lower the construction to the same static-call
 * shape named inits use (FUNC_REF(Type) + method "init"), which hir_to_lir
 * turns into `Iron_<type>_init(&zero_self, args...)` returning Self — so
 * the body runs exactly once. Returns NULL when the positional
 * designated-initializer path should be kept:
 *   - no anon init, or an EMPTY body (the fieldless synth init keeps the
 *     zero-cost positional path; an empty `{}` construct is
 *     behavior-equivalent),
 *   - generic object (generic init mangling/mono is not wired).
 * Callers: the IRON_NODE_CALL constructor shape (TypeName(args) parses as
 * CALL with a type-named callee) and the IRON_NODE_CONSTRUCT shape.
 * heap/rc/arena allocation forms wrap these expressions and lower their
 * inner value generically, so the init still runs exactly once there. */
static IronHIR_Expr *try_lower_anon_init_call(IronHIR_LowerCtx *ctx,
                                              Iron_Type *ty,
                                              Iron_Node **ast_args,
                                              int arg_count,
                                              Iron_Span span) {
    if (!ty || ty->kind != IRON_TYPE_OBJECT || !ty->object.decl ||
        !ty->object.decl->name || ty->object.decl->generic_param_count != 0 ||
        !ctx->program) {
        return NULL;
    }
    const char *tname = ty->object.decl->name;
    Iron_MethodDecl *anon_init = NULL;
    for (int di = 0; di < ctx->program->decl_count; di++) {
        Iron_Node *d = ctx->program->decls[di];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        Iron_MethodDecl *md = (Iron_MethodDecl *)d;
        if (!md->is_init || md->init_name) continue;
        if (!md->type_name || strcmp(md->type_name, tname) != 0) continue;
        anon_init = md;
        break;
    }
    bool init_has_body = anon_init && anon_init->body &&
        anon_init->body->kind == IRON_NODE_BLOCK &&
        ((Iron_Block *)anon_init->body)->stmt_count > 0;
    /* The init of a library stub has its body in the library's archive:
     * the construction calls it (#1611). */
    if (anon_init && anon_init->body && !init_has_body &&
        iron_origin_is_library_stub(anon_init->span.filename))
        init_has_body = true;
    if (!init_has_body) return NULL;

    IronHIR_Module *mod = ctx->module;
    IronHIR_Expr **cargs = NULL;
    for (int i = 0; i < arg_count; i++) {
        IronHIR_Expr *a = lower_expr_hir(ctx, ast_args[i]);
        arrput(cargs, a);
    }
    IronHIR_Expr *tref = iron_hir_expr_func_ref(mod, tname, ty, span);
    return iron_hir_expr_method_call(mod, tref, "init", HIR_ARR(mod, cargs), arg_count,
                                     ty, span);
}

/* The closure value of a named function: a thunk taking the closure
 * environment slot plus the function's parameters, calling it through. */
static IronHIR_Expr *make_func_value(IronHIR_LowerCtx *ctx, const char *name,
                                     Iron_Type *type, Iron_Span span) {
    IronHIR_Module *mod = ctx->module;
    IronHIR_Func *target = iron_hir_module_find_func(mod, name);
    if (!target) return iron_hir_expr_func_ref(mod, name, type, span);
    size_t nlen = strlen(name) + 9;
    char *thunk = (char *)iron_arena_alloc(mod->arena, nlen, 1);
    if (!thunk) iron_oom_abort("hir_lower.c:make_func_value name");
    /* Thunk names go into C verbatim. Give an archive reference its
     * own prefix instead of copying the @ or aliasing a local thunk. */
    if (name[0] == '@') snprintf(thunk, nlen, "__libref_%s", name + 1);
    else snprintf(thunk, nlen, "__fnref_%s", name);
    int n = target->param_count;
    IronHIR_Param *params = (IronHIR_Param *)iron_arena_alloc(
        mod->arena, (size_t)(n + 1) * sizeof(IronHIR_Param), _Alignof(IronHIR_Param));
    if (!params) iron_oom_abort("hir_lower.c:make_func_value params");
    if (shgeti(ctx->fnref_thunks, thunk) < 0) {
        shput(ctx->fnref_thunks, thunk, 1);
        params[0].name = "_env";
        params[0].type = NULL;
        params[0].var_id = iron_hir_alloc_var(mod, "_env", NULL, false);
        IronHIR_Expr **args = NULL;
        for (int i = 0; i < n; i++) {
            params[i + 1].name = target->params[i].name;
            params[i + 1].type = target->params[i].type;
            params[i + 1].var_id = iron_hir_alloc_var(mod, target->params[i].name,
                                                      target->params[i].type, false);
            arrput(args, iron_hir_expr_ident(mod, params[i + 1].var_id,
                                             params[i + 1].name,
                                             params[i + 1].type, span));
        }
        IronHIR_Func *lifted = iron_hir_func_create(mod, thunk, params, n + 1,
                                                    target->return_type);
        lifted->body = iron_hir_block_create(mod);
        IronHIR_Expr *call = iron_hir_expr_call(
            mod, iron_hir_expr_func_ref(mod, name, type, span), HIR_ARR(mod, args), n,
            target->return_type, span);
        bool is_void = !target->return_type ||
                       target->return_type->kind == IRON_TYPE_VOID;
        iron_hir_block_add_stmt(lifted->body,
            is_void ? iron_hir_stmt_expr(mod, call, span)
                    : iron_hir_stmt_return(mod, call, span));
        iron_hir_module_add_func(mod, lifted);
    }
    return iron_hir_expr_closure(mod, params + 1, n, target->return_type, NULL,
                                 type, thunk, NULL, 0, span);
}

static IronHIR_Expr *lower_expr_hir(IronHIR_LowerCtx *ctx, Iron_Node *node) {
    if (!node) return NULL;
    IronHIR_Module *mod  = ctx->module;
    Iron_Span       span = node->span;

    for (ptrdiff_t i = 0; i < arrlen(ctx->ca_operands); i++) {
        const IronHIR_Expr *once = ctx->ca_operands[i].once;
        if (ctx->ca_operands[i].node == node)
            return iron_hir_expr_ident(mod, once->ident.var_id, once->ident.name, once->type, span);
    }

    switch ((int)(node->kind)) {

    /* ── Integer literal ─────────────────────────────────────────────────── */
    case IRON_NODE_INT_LIT: {
        Iron_IntLit *lit = (Iron_IntLit *)node;
        /* Parse base-10 ALWAYS. The lexer has already normalized hex (0x…)
         * and binary (0b…) literals to plain decimal text (see
         * lexer.c:iron_lex_number, which snprintf's the converted value), so
         * every IRON_TOK_INTEGER value string is a decimal digit run. Base 0
         * here re-interpreted a leading zero as C octal: `val x = 010` became
         * 8 instead of 10. Overflow behavior is unchanged (strtoll saturates
         * identically in base 10; hex/binary are range-checked in the lexer). */
        errno = 0;
        int64_t val = (int64_t)strtoll(lit->value, NULL, 10);
        /* A UInt64 / UInt literal above the largest Int: its bit pattern. */
        if (errno == ERANGE && lit->value[0] != '-')
            val = (int64_t)strtoull(lit->value, NULL, 10);
        return iron_hir_expr_int_lit(mod, val, lit->resolved_type, span);
    }

    /* ── Float literal ───────────────────────────────────────────────────── */
    case IRON_NODE_FLOAT_LIT: {
        Iron_FloatLit *lit = (Iron_FloatLit *)node;
        double val = strtod(lit->value, NULL);
        return iron_hir_expr_float_lit(mod, val, lit->resolved_type, span);
    }

    /* ── String literal ──────────────────────────────────────────────────── */
    case IRON_NODE_STRING_LIT: {
        Iron_StringLit *lit = (Iron_StringLit *)node;
        IronHIR_Expr *se = iron_hir_expr_string_lit(mod, lit->value, lit->resolved_type, span);
        se->string_lit.len = lit->len;   /* may hold zero bytes (#453) */
        return se;
    }

    /* ── Interpolated string ─────────────────────────────────────────────── */
    case IRON_NODE_INTERP_STRING: {
        Iron_InterpString *is = (Iron_InterpString *)node;
        IronHIR_Expr **parts = NULL;
        for (int i = 0; i < is->part_count; i++) {
            /* The checker wrote the to_string() call of an interpolated `T?`
             * and typed its receiver `T` (#3686): the value is the `T?`,
             * and the call is made below, where there is one. */
            Iron_Node *part = is->parts[i];
            Iron_ExprNode *opt = NULL;
            Iron_Type *payload = NULL;
            if (part && part->kind == IRON_NODE_METHOD_CALL &&
                ((Iron_MethodCallExpr *)part)->receiver_is_optional) {
                part = ((Iron_MethodCallExpr *)part)->object;
                opt = (Iron_ExprNode *)part;
                payload = opt->resolved_type;
                opt->resolved_type = iron_type_make_nullable(mod->arena, payload);
            }
            IronHIR_Expr *p = lower_expr_hir(ctx, part);
            if (opt) opt->resolved_type = payload;
            /* A checked pointer to a scalar interpolates as its pointee,
             * like an unchecked one, through a generation checked load. */
            if (p && p->type && p->type->kind == IRON_TYPE_PTR &&
                !p->type->ptr.is_unchecked && p->type->ptr.pointee &&
                type_is_scalar_pointee(p->type->ptr.pointee)) {
                p = iron_hir_expr_deref(mod, p, ptr_gen_source(is->parts[i]),
                                        p->type->ptr.pointee, span);
            }
            /* A T? of an object with to_string() (#451, the checker allowed
             * it) prints "null" or the method's text. The part becomes
             * `$opt_to_string(p, v.to_string())`: hir_to_lir evaluates p
             * once, and only when it is not null binds v to its payload
             * and runs the call. */
            if (p && p->type && p->type->kind == IRON_TYPE_NULLABLE &&
                p->type->nullable.inner &&
                (p->type->nullable.inner->kind == IRON_TYPE_OBJECT ||
                 (p->type->nullable.inner->kind == IRON_TYPE_RC &&
                  p->type->nullable.inner->rc.inner &&
                  p->type->nullable.inner->rc.inner->kind == IRON_TYPE_OBJECT))) {
                Iron_Type *inner = p->type->nullable.inner;
                Iron_Type *str_t = iron_type_make_primitive(IRON_TYPE_STRING);
                IronHIR_VarId vid = iron_hir_alloc_var(mod, "__interp_opt", inner, false);
                IronHIR_Expr *recv = iron_hir_expr_ident(mod, vid, "__interp_opt", inner, span);
                IronHIR_Expr **cargs = NULL;
                arrput(cargs, iron_hir_expr_method_call(mod, recv, "to_string", NULL, 0,
                                                        str_t, span));
                p = iron_hir_expr_method_call(mod, p, "$opt_to_string", HIR_ARR(mod, cargs), 1, str_t,
                                              span);
            }
            /* FIX-03 / AUDIT-04 §7: SAFETY — lower_expr_hir may return NULL
             * (e.g., unrecognized inner node kind); storing NULL here is
             * safe — consumers tolerate NULL entries (see emit_c.c
             * emit_interp_string walker). The loop CANNOT fail partway in
             * a way that leaves `parts` half-built and then aborts: no
             * call in lower_expr_hir ever aborts or longjmps, and the
             * iron_hir_expr_interp_string constructor below uses
             * iron_oom_abort on its own arena_alloc failure (noreturn),
             * so the only exit from this block is `return` with `parts`
             * already ownership-transferred to the HIR expr. */
            arrput(parts, p);
        }
        int part_count = (int)arrlen(parts);
        return iron_hir_expr_interp_string(mod, HIR_ARR(mod, parts), part_count,
                                           is->resolved_type, span);
    }

    /* ── Bool literal ────────────────────────────────────────────────────── */
    case IRON_NODE_BOOL_LIT: {
        Iron_BoolLit *lit = (Iron_BoolLit *)node;
        return iron_hir_expr_bool_lit(mod, lit->value, lit->resolved_type, span);
    }

    /* ── Null literal ────────────────────────────────────────────────────── */
    case IRON_NODE_NULL_LIT: {
        Iron_NullLit *lit = (Iron_NullLit *)node;
        return iron_hir_expr_null_lit(mod, lit->resolved_type, span);
    }

    /* ── Identifier ──────────────────────────────────────────────────────── */
    case IRON_NODE_IDENT: {
        Iron_Ident *id = (Iron_Ident *)node;

        /* 1. Look in lexical scope stack (locals and params) */
        IronHIR_VarId var_id = lookup_var(ctx, id->name);
        if (var_id != IRON_HIR_VAR_INVALID && ctx->type_views &&
            hmgeti(ctx->type_views, var_id) >= 0) {
            return type_view_read(ctx, var_id, span);
        }
        if (var_id != IRON_HIR_VAR_INVALID) {
            /* A T? binding narrowed to T by a null check reads its payload:
             * the identifier keeps the binding's own T? type and a CAST to
             * T unwraps it (emitted as `.value`). Assignment targets keep
             * the slot. */
            Iron_Type *decl_t = hir_var_type(mod, var_id);
            /* An interface binding narrowed by `x is T` (#179) is read
             * through a view of its payload: a CAST from the interface. */
            /* (The checker's symbol type: a collection loop variable's HIR
             * type is its iterable's. The variable of an environment has the
             * type it was captured with, which may be the narrowed one.) */
            Iron_Type *iface_decl_t = (id->resolved_sym && id->resolved_sym->type &&
                                       !iron_hir_var_capture(mod, var_id))
                ? id->resolved_sym->type : decl_t;
            /* The variable of a loop over a list or a view: its HIR type is
             * the iterable's, its slot holds the element recorded when the
             * loop was lowered (#2227). Nothing is told from the type of
             * the use, which may itself be a list or a view. */
            Iron_Type *loop_elem = hmgeti(ctx->loop_elems, var_id) >= 0
                ? hmget(ctx->loop_elems, var_id) : NULL;
            if (loop_elem) { iface_decl_t = loop_elem; decl_t = loop_elem; }
            if (!ctx->lowering_assign_target &&
                narrowed_is_iface_view(iface_decl_t, id->resolved_type)) {
                IronHIR_Expr *slot = iron_hir_expr_ident(mod, var_id, id->name,
                                                         iface_decl_t, span);
                return iron_hir_expr_cast(mod, slot, id->resolved_type, span);
            }
            if (!ctx->lowering_assign_target &&
                narrowed_is_unwrap(decl_t, id->resolved_type)) {
                IronHIR_Expr *slot = iron_hir_expr_ident(mod, var_id, id->name,
                                                         decl_t, span);
                return iron_hir_expr_cast(mod, slot, id->resolved_type, span);
            }
            return iron_hir_expr_ident(mod, var_id, id->name,
                                       id->resolved_type, span);
        }

        /* 1b. Bare enum variant (only valid as a match arm pattern): lower
         * it like the qualified `Enum.Variant` pattern so the match switch
         * gets a case for it instead of treating it as the default arm. */
        if (id->resolved_sym &&
            id->resolved_sym->sym_kind == IRON_SYM_ENUM_VARIANT &&
            id->resolved_sym->type &&
            id->resolved_sym->type->kind == IRON_TYPE_ENUM &&
            id->resolved_sym->type->enu.decl) {
            return iron_hir_expr_pattern(mod,
                id->resolved_sym->type->enu.decl->name, id->name,
                -1, NULL, NULL, 0, span);
        }

        /* 2. Module-level global (2026-07 remediation): emit the marker ident
         * (var_id == IRON_HIR_VAR_INVALID + name) and record the reference.
         * hir_to_lir routes it through a per-function global-slot ALLOCA
         * aliased to the file-scope static; the initializer runs once in the
         * synthesized __iron_module_init, so mutable and impure-init globals
         * are now first-class across any number of functions. */
        {
            ptrdiff_t cidx = shgeti(ctx->global_decls_map, id->name);
            if (cidx >= 0) {
                Iron_Node *gdecl = ctx->global_decls_map[cidx].value;
                Iron_Type *gd = global_decl_type(gdecl, id->name);
                Iron_Type *ty = id->resolved_type ? id->resolved_type : gd;
                /* A global val narrowed by a null check or a type test reads
                 * its payload like a narrowed local: CAST(marker typed with
                 * the declared type). Only a val: nothing can assign it after
                 * the check. The checker does not narrow a global var
                 * (#1588): a call or another thread may assign it. */
                if (gdecl && gdecl->kind == IRON_NODE_VAL_DECL &&
                    !ctx->lowering_assign_target &&
                    (narrowed_is_unwrap(gd, ty) || narrowed_is_iface_view(gd, ty)))
                    return iron_hir_expr_cast(mod, make_global_ident(ctx, id->name, gd, span),
                                              ty, span);
                return make_global_ident(ctx, id->name, ty, span);
            }
        }

        /* 4. Function reference: check module funcs (a renamed user
         * function by its own HIR name, #481). */
        const char *fn_name = func_ref_hir_name(ctx, id);
        IronHIR_Func *named = iron_hir_module_find_func(mod, fn_name);
        /* A C extern (`extern func`, which has a C name) is a value like any
         * other function: the thunk calls it, so the call gets the extern
         * argument conversions. A runtime stub (extern without a C name) is
         * not called this way. */
        if (named && !ctx->lowering_callee && id->resolved_type &&
            id->resolved_type->kind == IRON_TYPE_FUNC &&
            (!named->is_extern || named->extern_c_name))
            return make_func_value(ctx, fn_name, id->resolved_type, span);
        if (named) return iron_hir_expr_func_ref(mod, fn_name, id->resolved_type, span);

        /* 5. Unresolved — emit func_ref as fallback for extern/builtin names */
        return iron_hir_expr_func_ref(mod, fn_name, id->resolved_type, span);
    }

    /* ── Binary expression ───────────────────────────────────────────────── */
    case IRON_NODE_BINARY: {
        Iron_BinaryExpr *bin = (Iron_BinaryExpr *)node;
        IronHIR_Expr *lhs = lower_expr_hir(ctx, bin->left);
        IronHIR_Expr *rhs = lower_expr_hir(ctx, bin->right);

        /* `x == null` / `x != null`: on a T? test has_value; any other
         * operand is never null. Compared as values these emitted an
         * optional struct against a NULL pointer. */
        if ((bin->op == IRON_TOK_EQUALS || bin->op == IRON_TOK_NOT_EQUALS) &&
            lhs && rhs &&
            (lhs->kind == IRON_HIR_EXPR_NULL_LIT) != (rhs->kind == IRON_HIR_EXPR_NULL_LIT)) {
            IronHIR_Expr *other = lhs->kind == IRON_HIR_EXPR_NULL_LIT ? rhs : lhs;
            bool eq = bin->op == IRON_TOK_EQUALS;
            Iron_Type *ot = other->type;
            /* A narrowed identifier arrives as CAST(slot): test the slot. */
            if (other->kind == IRON_HIR_EXPR_CAST && other->cast.value &&
                other->cast.value->type &&
                other->cast.value->type->kind == IRON_TYPE_NULLABLE) {
                other = other->cast.value;
                ot = other->type;
            }
            if (ot && ot->kind == IRON_TYPE_NULLABLE) {
                return eq ? iron_hir_expr_is_null(mod, other, span)
                          : iron_hir_expr_is_not_null(mod, other, span);
            }
            if (iron_hir_type_is_never_null(ot))
                return lower_never_null_test(mod, other, eq, span);
        }

        /* Phase 96 STR-01: lower String + String as a runtime call to
         * iron_string_concat. The bit is set by typecheck.c when op ==
         * IRON_TOK_PLUS and both operands are IRON_TYPE_STRING; otherwise
         * fall through to the standard binop lowering. The func_ref + call
         * pattern matches the precedent for Iron_int_to_string (lowercase
         * iron_string_concat is a known runtime symbol; the C-name resolver
         * in src/lir/emit_helpers.c keeps lowercase iron_* names verbatim
         * to bypass the Iron_-prefix mangler, and src/lir/emit_c.c special-
         * cases the call site to wrap both args with `&` since the runtime
         * helper takes `const Iron_String *`). */
        if (bin->is_string_concat) {
            IronHIR_Expr *callee = iron_hir_expr_func_ref(
                mod, "iron_string_concat", bin->resolved_type, span);
            IronHIR_Expr **args = NULL;
            arrput(args, lhs);
            arrput(args, rhs);
            return iron_hir_expr_call(mod, callee, HIR_ARR(mod, args), 2,
                                      bin->resolved_type, span);
        }

        IronHIR_BinOp hop = ast_op_to_hir_binop(bin->op);
        return iron_hir_expr_binop(mod, hop, lhs, rhs,
                                   bin->resolved_type, span);
    }

    /* ── Unary expression ────────────────────────────────────────────────── */
    case IRON_NODE_UNARY: {
        Iron_UnaryExpr *un = (Iron_UnaryExpr *)node;

        /* The context gives the signed literal its type (Int or Int64).
         * Lowering the magnitude first would saturate it to INT64_MAX. */
        if (iron_is_int_min_literal(node))
            return iron_hir_expr_int_lit(mod, INT64_MIN, un->resolved_type, span);

        if ((int)un->op == IRON_OP_IMPLICIT_ADDRESS) {
            IronHIR_Expr *target = lower_expr_hir(ctx, un->operand);
            return iron_hir_expr_addr_of(mod, target,
                                         addr_gen_source(un->operand),
                                         un->resolved_type, span);
        }

        if ((int)un->op == IRON_TOK_TRY) {
            IronHIR_Expr *operand = lower_expr_hir(ctx, un->operand);
            return iron_hir_expr_try(mod, operand, un->resolved_type, span);
        }

        IronHIR_UnOp hop;
        switch ((int)un->op) {
            case IRON_TOK_MINUS: hop = IRON_HIR_UNOP_NEG;  break;
            case IRON_TOK_NOT:   hop = IRON_HIR_UNOP_NOT;  break;
            case IRON_TOK_TILDE: hop = IRON_HIR_UNOP_BNOT; break;
            /* AUDIT-02 #4 fix: non-unary tokens silently mapped to NEG. This
             * arm only fires on malformed AST from parser error recovery. */
            /* -Wswitch-enum opt-out: Iron_TokenKind has ~80 values; only the
             * prefix-operator tokens are legal as unary ops. */
            default:             hop = IRON_HIR_UNOP_NEG;  break;
        }
        IronHIR_Expr *operand = lower_expr_hir(ctx, un->operand);
        return iron_hir_expr_unop(mod, hop, operand, un->resolved_type, span);
    }

    /* ── Call expression ─────────────────────────────────────────────────── */
    case IRON_NODE_CALL: {
        Iron_CallExpr *ce = (Iron_CallExpr *)node;
        /* `Channel[Int](4)` and the other runtime-backed containers: lower
         * the namespace call the type checker synthesized, typed as the
         * construct (explicit element type applied). */
        if (ce->desugared) {
            if (ce->desugared->kind == IRON_NODE_METHOD_CALL)
                ((Iron_MethodCallExpr *)ce->desugared)->resolved_type = ce->resolved_type;
            return lower_expr_hir(ctx, ce->desugared);
        }

        /* Primitive cast: Float(x), Int(x), etc. */
        if (ce->is_primitive_cast && ce->arg_count == 1) {
            /* Determine target type from callee name */
            Iron_Type *target_ty = ce->resolved_type;
            if (ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Ident *callee_id = (Iron_Ident *)ce->callee;
                if (strcmp(callee_id->name, "Float") == 0)
                    target_ty = iron_type_make_primitive(IRON_TYPE_FLOAT);
                else if (strcmp(callee_id->name, "Int") == 0)
                    target_ty = iron_type_make_primitive(IRON_TYPE_INT);
                else if (strcmp(callee_id->name, "String") == 0)
                    target_ty = iron_type_make_primitive(IRON_TYPE_STRING);
            }
            IronHIR_Expr *val = lower_expr_hir(ctx, ce->args[0]);
            return iron_hir_expr_cast(mod, val, target_ty, span);
        }

        /* 2026-07 remediation (init-body execution): the constructor shape
         * `TypeName(args)` parses as a CALL whose callee IDENT names the
         * resolved object type (downstream hir_to_lir turns the object-typed
         * FUNC_REF callee into IRON_LIR_CONSTRUCT). When the object declares
         * a user anonymous init with a body, route through the init call
         * instead so the body's side effects run — see
         * try_lower_anon_init_call. */
        if (!ce->is_primitive_cast && ce->callee &&
            ce->callee->kind == IRON_NODE_IDENT &&
            ce->resolved_type && ce->resolved_type->kind == IRON_TYPE_OBJECT &&
            ce->resolved_type->object.decl &&
            ce->resolved_type->object.decl->name &&
            ((Iron_Ident *)ce->callee)->name &&
            strcmp(((Iron_Ident *)ce->callee)->name,
                   ce->resolved_type->object.decl->name) == 0) {
            IronHIR_Expr *init_call = try_lower_anon_init_call(
                ctx, ce->resolved_type, ce->args, ce->arg_count, span);
            if (init_call) return init_call;
        }

        /* Build arg list */
        IronHIR_Expr **args = NULL;
        for (int i = 0; i < ce->arg_count; i++) {
            IronHIR_Expr *a = lower_expr_hir(ctx, ce->args[i]);
            arrput(args, a);
        }
        if (is_builtin_assert_without_msg(ce)) {
            /* assert(cond): the message defaults to the source location,
             * the path as assert_eq and panics give it (the basename was
             * ambiguous between files of a package). */
            const char *file = node->span.filename ? node->span.filename : "?";
            char loc[4200];
            snprintf(loc, sizeof(loc), "%s:%u", file, (unsigned)node->span.line);
            const char *loc_copy = iron_arena_strdup(mod->arena, loc, strlen(loc));
            if (!loc_copy) iron_oom_abort("hir_lower.c:assert location message");
            arrput(args, iron_hir_expr_string_lit(
                mod, loc_copy, iron_type_make_primitive(IRON_TYPE_STRING), span));
        }
        int arg_count = (int)arrlen(args);
        /* `make().expect(message)` whose value is never copied implicitly
         * (#2245): the value of the Ok moves out of the temporary, lowered
         * by hir_to_lir (`$expect`). The prelude's function is not called. */
        if (ce->callee && ce->callee->kind == IRON_NODE_IDENT &&
            ((Iron_Ident *)ce->callee)->result_moves && arg_count == 2) {
            IronHIR_Expr **margs = NULL;
            arrput(margs, args[1]);
            IronHIR_Expr *recv = args[0];
            arrfree(args);
            return iron_hir_expr_method_call(mod, recv, "$expect", HIR_ARR(mod, margs), 1,
                                             ce->resolved_type, span);
        }
        bool saved_callee = ctx->lowering_callee;
        ctx->lowering_callee = ce->callee && ce->callee->kind == IRON_NODE_IDENT;
        IronHIR_Expr *callee = lower_expr_hir(ctx, ce->callee);
        ctx->lowering_callee = saved_callee;
        return iron_hir_expr_call(mod, callee, HIR_ARR(mod, args), arg_count,
                                   ce->resolved_type, span);
    }

    /* ── Method call ─────────────────────────────────────────────────────── */
    case IRON_NODE_METHOD_CALL: {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
        if (mc->object && mc->object->kind == IRON_NODE_IDENT &&
            !strcmp(((Iron_Ident *)mc->object)->name, "Ptr") && mc->arg_count == 1) {
            if (!strcmp(mc->method, "cast"))
                return iron_hir_expr_cast(mod, lower_expr_hir(ctx, mc->args[0]), mc->resolved_type, span);
            if (!strcmp(mc->method, "of")) {
                Iron_Symbol *root = iron_walk_to_root_binding(mc->args[0]);
                IronHIR_VarId id = root ? lookup_var(ctx, root->name) : IRON_HIR_VAR_INVALID;
                if (id != IRON_HIR_VAR_INVALID) mod->name_table[id].needs_storage = true;
            }
        }
        if (mc->is_task_take) {
            IronHIR_Expr **args = NULL;
            arrput(args, lower_expr_hir(ctx, mc->object));
            return iron_hir_expr_call(mod, iron_hir_expr_func_ref(mod, "iron_task_take", NULL, span),
                                      HIR_ARR(mod, args), 1, mc->resolved_type, span);
        }

        /* The owned result of a getter is the copy `.copy()` asks for. */
        if (iron_is_getter_copy_request(node)) return lower_expr_hir(ctx, mc->object);
        if (mc->moves_place) {
            /* The move out of the optional a `var` parameter refers to, in
             * the prelude's `__opt_take` (#1473): the place keeps null. */
            return iron_hir_expr_method_call(mod, lower_expr_hir(ctx, mc->object), "$take", NULL,
                                             0, mc->resolved_type, span);
        }
        if (mc->moves_payload) {
            /* The value of a match arm that moves the arm's one payload
             * out of a subject nothing else owns (#2245): the payload as
             * it is, and the subject's binding is marked as holding
             * nothing (`$take_payload` in hir_to_lir). Without the owner
             * the move is refused there. */
            IronHIR_Expr *payload = lower_expr_hir(ctx, mc->object);
            IronHIR_Expr **owner = NULL;
            ptrdiff_t oi = payload && payload->kind == IRON_HIR_EXPR_IDENT
                ? hmgeti(ctx->payload_owners, payload->ident.var_id) : -1;
            if (oi >= 0) {
                IronHIR_VarId ov = ctx->payload_owners[oi].value;
                mod->name_table[ov].is_taken = true;
                /* (The payload's own binding, where it holds a copy.) */
                mod->name_table[payload->ident.var_id].is_taken = true;
                arrput(owner, iron_hir_expr_ident(mod, ov, "__match_subj",
                                                  mod->name_table[ov].type, span));
            }
            else if (mc->moves_match_result && payload &&
                     payload->kind == IRON_HIR_EXPR_IDENT &&
                     payload->ident.var_id != IRON_HIR_VAR_INVALID) {
                /* The hidden binding of a value match initializes the
                 * binding the program declared (`val x = match r { Ok(x)
                 * -> x ... }`): it is its own owner. */
                IronHIR_VarId ov = payload->ident.var_id;
                mod->name_table[ov].is_taken = true;
                arrput(owner, iron_hir_expr_ident(mod, ov, payload->ident.name,
                                                  mod->name_table[ov].type, span));
            }
            int owner_count = (int)arrlen(owner);
            return iron_hir_expr_method_call(mod, payload, "$take_payload", HIR_ARR(mod, owner),
                                             owner_count, mc->resolved_type, span);
        }
        if (mc->moves_binding) {
            /* The move of #1473, lowered by hir_to_lir (`$take`). */
            IronHIR_Expr *place = lower_expr_hir(ctx, mc->object);
            /* (`if o != null { o.take() }` reads the payload of the binding.) */
            IronHIR_Expr *binding = place && place->kind == IRON_HIR_EXPR_CAST
                ? place->cast.value : place;
            if (binding && binding->kind == IRON_HIR_EXPR_IDENT &&
                binding->ident.var_id != IRON_HIR_VAR_INVALID)
                mod->name_table[binding->ident.var_id].is_taken = true;
            return iron_hir_expr_method_call(mod, place, "$take", NULL, 0, mc->resolved_type,
                                             span);
        }
        /* `x.copy()` of a value that naming it copies and whose copy the
         * place that receives it makes (a number, a string, a handle, a
         * function value): the value itself. An enum, a fixed array and a
         * bounded vector are not lowered this way (typecheck.c, #1566). */
        if (mc->is_value_copy) return lower_expr_hir(ctx, mc->object);
        if (mc->is_builtin_copy) {
            /* Explicit object duplicate: lowered by hir_to_lir as the
             * copy glue applied to the receiver's value. */
            return iron_hir_expr_method_call(mod, lower_expr_hir(ctx, mc->object),
                                              "$copy", NULL, 0,
                                              mc->resolved_type, span);
        }
        if (mc->is_memberwise) {
            /* Generated `T.__fields(v1, ..., vn)`: the positional
             * construction of T, no init runs. */
            Iron_Type *ty = mc->resolved_type;
            const char  **names = NULL;
            IronHIR_Expr **vals = NULL;
            for (int i = 0; i < mc->arg_count; i++) {
                const char *fname = NULL;
                if (ty && ty->kind == IRON_TYPE_OBJECT && ty->object.decl &&
                    i < ty->object.decl->field_count)
                    fname = ((Iron_Field *)ty->object.decl->fields[i])->name;
                arrput(names, fname);
                arrput(vals, lower_expr_hir(ctx, mc->args[i]));
            }
            return iron_hir_expr_construct(mod, ty, HIR_ARR(mod, names), HIR_ARR(mod, vals),
                                           mc->arg_count, span);
        }
        if (mc->intrinsic == IRON_INTR_KEY_EQUALS) {
            /* Use the normal == operation, including its holds for a
             * String whose storage the right operand may change. */
            IronHIR_Expr *lhs = lower_expr_hir(ctx, mc->object);
            IronHIR_Expr *rhs = lower_expr_hir(ctx, mc->args[0]);
            return iron_hir_expr_binop(mod, IRON_HIR_BINOP_EQ, lhs, rhs,
                                       mc->resolved_type, span);
        }
        if (mc->is_builtin_to_string) {
            /* Numeric / Bool `x.to_string()`: the same code as "{x}". */
            IronHIR_Expr **parts = NULL;
            arrput(parts, lower_expr_hir(ctx, mc->object));
            return iron_hir_expr_interp_string(mod, HIR_ARR(mod, parts), 1,
                                               mc->resolved_type, span);
        }

        /* Phase 27 POL-08 / POL-09 (Plan 27-02): intercept .weak() and
         * .shared() built-in method calls before generic method-call
         * lowering. Typecheck has already validated the receiver kind and
         * argument count (E0300 / E0299 fired upstream when the receiver
         * was wrong); here we just dispatch to the dedicated HIR kind.
         * All expression AST nodes share the Iron_ExprNode prefix
         * (PROT-01 — see ast.h IRON_ASSERT_EXPR_PREFIX), so we read
         * resolved_type generically without dispatching on node kind. */
        if (mc->method && mc->object) {
            Iron_Type *recv_t = ((Iron_ExprNode *)mc->object)->resolved_type;
            if (recv_t && recv_t->kind == IRON_TYPE_RC &&
                strcmp(mc->method, "weak") == 0) {
                IronHIR_Expr *strong = lower_expr_hir(ctx, mc->object);
                return iron_hir_expr_weak_rc_downgrade(
                    mod, strong, mc->resolved_type, span);
            }
            if (recv_t && recv_t->kind == IRON_TYPE_WEAK_RC &&
                strcmp(mc->method, "shared") == 0) {
                IronHIR_Expr *weak = lower_expr_hir(ctx, mc->object);
                return iron_hir_expr_weak_rc_upgrade(
                    mod, weak, mc->resolved_type, span);
            }
        }

        IronHIR_Expr **args = NULL;
        for (int i = 0; i < mc->arg_count; i++) {
            IronHIR_Expr *a = lower_expr_hir(ctx, mc->args[i]);
            arrput(args, a);
        }
        int arg_count = (int)arrlen(args);
        IronHIR_Expr *obj  = lower_expr_hir(ctx, mc->object);
        /* Phase 20 PTR-06 (Plan 20-02b): when the analyzer flagged
         * mc->is_auto_deref=true (set by Plan 20-02a typecheck.c at
         * IRON_NODE_METHOD_CALL when the receiver is *T), the receiver
         * passed downstream is the pointee value reached through
         * iron_check_pointer_gen. Today's lowering preserves that flag
         * implicitly via mc->resolved_type pointing at the pointee — the
         * full DEREF-before-dispatch wiring is deferred to the receiver-
         * lvalue chain rework in Phase 20-03 (closure capture lifts the
         * full DEREF semantics by-value). The flag-read here documents
         * that the HIR layer is aware of the analyzer's tag. */
        (void)mc->is_auto_deref;  /* read flag — explicit handling tracked in 20-03 */
        /* A String / Int / Int32 / Float method through a pointer (#575):
         * the method takes the value, so read it through the pointer (a
         * generation checked load for a checked pointer). Object methods
         * take the pointer itself and are left as they were. A method of
         * what a `shared` handle behind the pointer refers to is called
         * on the handle (#2882). */
        if (mc->is_auto_deref && obj && obj->type && obj->type->kind == IRON_TYPE_PTR &&
            obj->type->ptr.pointee &&
            (obj->type->ptr.pointee->kind == IRON_TYPE_STRING ||
             obj->type->ptr.pointee->kind == IRON_TYPE_INT ||
             obj->type->ptr.pointee->kind == IRON_TYPE_INT32 ||
             obj->type->ptr.pointee->kind == IRON_TYPE_FLOAT ||
             obj->type->ptr.pointee->kind == IRON_TYPE_RC)) {
            obj = iron_hir_expr_deref(mod, obj, ptr_gen_source(mc->object),
                                      obj->type->ptr.pointee, span);
        }
        /* `hs.get(i)` of a list of handles reads the element `hs[i]` is
         * (#2549). */
        if (list_get_reads_handle(mc, obj, arg_count) ||
            unchecked_get_of_temporary(mc, obj, arg_count)) {
            IronHIR_Expr *elem = iron_hir_expr_index(mod, obj, args[0], mc->resolved_type, span);
            elem->index.unchecked = strcmp(mc->method, "get_unchecked") == 0;
            arrfree(args);
            return elem;
        }
        IronHIR_Expr *mce = iron_hir_expr_method_call(mod, obj, mc->method,
                                                      HIR_ARR(mod, args), arg_count,
                                                      mc->resolved_type, span);
        mce->method_call.intrinsic = mc->intrinsic;
        return mce;
    }

    /* ── Field access ────────────────────────────────────────────────────── */
    case IRON_NODE_FIELD_ACCESS: {
        Iron_FieldAccess *fa = (Iron_FieldAccess *)node;
        if (fa->target_text)
            return iron_hir_expr_string_lit(mod, fa->target_text, fa->resolved_type, span);
        if (fa->simd_query < 0)
            return iron_hir_expr_int_lit(mod, -fa->simd_query, fa->resolved_type, span);
        if (fa->simd_query > 0) {
            IronHIR_Expr *ns = iron_hir_expr_int_lit(mod, 0, fa->resolved_type, span);
            IronHIR_Expr *q = iron_hir_expr_method_call(mod, ns, fa->field, NULL, 0, fa->resolved_type, span);
            q->method_call.intrinsic = fa->simd_query;
            return q;
        }
        IronHIR_Expr *obj = lower_expr_hir(ctx, fa->object);
        /* Phase 83-02 ACCESS-05: pub-getter dispatch.
         * When the typechecker flagged this read as a pub-field access, lower
         * it as a zero-arg method call against the synthesized getter named
         * after the field. The synthesized getter body uses direct field load
         * (its inner FieldAccess has is_pub_access=false), so no recursion.
         *
         * Non-pub reads fall through to the normal field-load path,
         * preserving the pure-superset guard. */
        /* A dynamic list field is read in place: the value is a borrowed
         * view of the field (#174), and a getter call would look like a
         * call returning a fresh list the caller owns. */
        bool list_field = fa->resolved_type &&
            fa->resolved_type->kind == IRON_TYPE_ARRAY &&
            fa->resolved_type->array.size < 0 && !fa->resolved_type->array.is_bounded;
        /* A read of a pub field is a field load like any other (#547).
         * The getter is synthesized and only returns the field, but calling
         * it copied the whole value: `app.cfg.port` copied the Config,
         * retaining and then releasing each of its strings, which on a hot
         * path shared by threads is atomic traffic on the same counters.
         * The visibility check is the type checker's. A write is a store
         * in place as well (#2880). */
        (void)list_field;
        /* Phase 20 PTR-06 (Plan 20-02b): is_auto_deref flag (set by Plan
         * 20-02a typecheck.c when receiver resolves to IRON_TYPE_PTR)
         * marks the receiver chain as needing iron_check_pointer_gen
         * before the field load. The receiver's resolved_type already
         * carries the pointee at this layer (analyzer unwraps for the
         * field lookup), so the field-load path is shape-equivalent to
         * the non-pointer path. End-to-end DEREF + LIR PTR_LOAD wiring
         * for read-side field access lives in the lvalue-chain rework
         * (Plan 20-03 closure work) — this read of fa->is_auto_deref
         * documents the flag is consumed at HIR. */
        (void)fa->is_auto_deref;  /* read flag — explicit handling tracked in 20-03 */
        /* A field path narrowed by a null check or type test (#200) reads
         * the field at its declared type and casts, as a narrowed
         * identifier does: T? to T unwraps, an interface to an implementor
         * or another interface is a view. Assignment targets keep the
         * field itself. */
        if (!ctx->lowering_assign_target && fa->resolved_type && fa->object) {
            Iron_Type *ot = ((Iron_ExprNode *)fa->object)->resolved_type;
            if (ot && ot->kind == IRON_TYPE_RC && ot->rc.inner) ot = ot->rc.inner;
            if (ot && ot->kind == IRON_TYPE_PTR && ot->ptr.pointee) ot = ot->ptr.pointee;
            Iron_Type *decl_t = NULL;
            if (ot && ot->kind == IRON_TYPE_OBJECT && ot->object.decl) {
                Iron_ObjectDecl *od = ot->object.decl;
                for (int fi = 0; fi < od->field_count; fi++) {
                    Iron_Field *f = (Iron_Field *)od->fields[fi];
                    if (f && f->name && fa->field && strcmp(f->name, fa->field) == 0) {
                        decl_t = f->resolved_type;
                        break;
                    }
                }
            }
            if (decl_t && decl_t != fa->resolved_type) {
                Iron_Type *base = decl_t->kind == IRON_TYPE_NULLABLE ? decl_t->nullable.inner : decl_t;
                bool unwrap = decl_t->kind == IRON_TYPE_NULLABLE &&
                              fa->resolved_type->kind != IRON_TYPE_NULLABLE &&
                              fa->resolved_type->kind != IRON_TYPE_ERROR;
                bool view = base && base->kind == IRON_TYPE_INTERFACE &&
                            (fa->resolved_type->kind == IRON_TYPE_OBJECT ||
                             (fa->resolved_type->kind == IRON_TYPE_INTERFACE &&
                              fa->resolved_type->interface.decl != base->interface.decl));
                if (unwrap || view) {
                    IronHIR_Expr *raw = iron_hir_expr_field_access(mod, obj, fa->field, decl_t, span);
                    return iron_hir_expr_cast(mod, raw, fa->resolved_type, span);
                }
            }
        }
        return iron_hir_expr_field_access(mod, obj, fa->field,
                                           fa->resolved_type, span);
    }

    /* ── Index access ────────────────────────────────────────────────────── */
    case IRON_NODE_INDEX: {
        Iron_IndexExpr *ix = (Iron_IndexExpr *)node;
        IronHIR_Expr *arr = lower_expr_hir(ctx, ix->object);
        IronHIR_Expr *idx = lower_expr_hir(ctx, ix->index);
        if (arr && arr->type && arr->type->kind == IRON_TYPE_STRING) {
            /* s[i] is s.char_at(i) (code point position). */
            IronHIR_Expr **cargs = NULL;
            arrput(cargs, idx);
            return iron_hir_expr_method_call(mod, arr, "char_at", HIR_ARR(mod, cargs), 1,
                                             arr->type, span);
        }
        return iron_hir_expr_index(mod, arr, idx, ix->resolved_type, span);
    }

    /* ── Slice ───────────────────────────────────────────────────────────── */
    case IRON_NODE_SLICE: {
        Iron_SliceExpr *sl = (Iron_SliceExpr *)node;
        IronHIR_Expr *arr   = lower_expr_hir(ctx, sl->object);
        IronHIR_Expr *start = sl->start ? lower_expr_hir(ctx, sl->start) : NULL;
        IronHIR_Expr *end   = sl->end   ? lower_expr_hir(ctx, sl->end)   : NULL;
        if (arr && arr->type && arr->type->kind == IRON_TYPE_STRING) {
            /* s[a..b] is s.substring(a, b) (code point positions), and
             * s[a..] is the hidden s._substring_from(a), which runs to
             * the end: substring checks its range, so no constant can
             * stand for an open end. */
            Iron_Type *int_ty = iron_type_make_primitive(IRON_TYPE_INT);
            IronHIR_Expr **cargs = NULL;
            arrput(cargs, start ? start : iron_hir_expr_int_lit(mod, 0, int_ty, span));
            if (!end)
                return iron_hir_expr_method_call(mod, arr, "_substring_from", HIR_ARR(mod, cargs), 1,
                                                 arr->type, span);
            arrput(cargs, end);
            return iron_hir_expr_method_call(mod, arr, "substring", HIR_ARR(mod, cargs), 2,
                                             arr->type, span);
        }
        return iron_hir_expr_slice(mod, arr, start, end, sl->resolved_type, span);
    }

    /* ── Lambda ──────────────────────────────────────────────────────────── */
    case IRON_NODE_LAMBDA: {
        Iron_LambdaExpr *le = (Iron_LambdaExpr *)node;

        /* Build HIR params for the lambda */
        IronHIR_Param *hir_params = build_hir_params(ctx, le->params,
                                                       le->param_count);

        /* Push scope and declare params */
        push_scope(ctx);
        for (int p = 0; p < le->param_count; p++) {
            Iron_Param *ap = (Iron_Param *)le->params[p];
            IronHIR_VarId pid = iron_hir_alloc_var(mod, ap->name,
                                                     hir_params
                                                     ? hir_params[p].type
                                                     : NULL,
                                                     false);
            if (hir_params) hir_params[p].var_id = pid;
            declare_var(ctx, ap->name, pid);
        }
        /* The body is lowered once, when the lambda is lifted (LIFT_LAMBDA).
         * Lowering it here as well lifted every lambda nested inside it
         * twice; the copy made here captured variable ids of this
         * throwaway scope, and its env type was never emitted. */
        IronHIR_Block *lambda_body = iron_hir_block_create(mod);
        pop_scope(ctx);

        /* Assign lifted name now so the closure expr can store it */
        char lifted_name[64];
        snprintf(lifted_name, sizeof(lifted_name), "__lambda_%d",
                 ctx->lift_counter++);
        char *name_copy = (char *)iron_arena_alloc(
            ctx->module->arena,
            strlen(lifted_name) + 1,
            _Alignof(char));
        if (!name_copy) iron_oom_abort("hir_lower.c:lower_expr_hir lambda lifted_name");
        memcpy(name_copy, lifted_name, strlen(lifted_name) + 1);

        /* Extract the actual return type from the lambda's function type.
         * le->resolved_type is the whole func type (e.g. func(Int)->Int);
         * closure.return_type should be just the return portion (Int). */
        Iron_Type *ret_ty = NULL;
        if (le->resolved_type && le->resolved_type->kind == IRON_TYPE_FUNC) {
            ret_ty = le->resolved_type->func.return_type;
        } else {
            ret_ty = le->resolved_type;
        }

        /* Module globals are NOT captures — the lifted body reads the
         * file-scope static directly (compact the AST list in place, which
         * every downstream consumer aliases). Runs AFTER the lambda param
         * scope is popped so a shadowing local stays a genuine capture. */
        le->capture_count = filter_global_captures(ctx, le->captures,
                                                   le->capture_count);

        IronHIR_Expr *result = iron_hir_expr_closure(mod,
                                                       hir_params ? hir_params : NULL,
                                                       le->param_count,
                                                       ret_ty, lambda_body,
                                                       le->resolved_type, name_copy,
                                                       le->captures, le->capture_count,
                                                       span);

        /* Resolve capture VarIds from the current (enclosing) scope */
        if (le->capture_count > 0) {
            result->closure.capture_var_ids = resolve_captures(
                ctx, le->captures, le->capture_count, span, &result->closure.capture_reads);
        }

        /* Queue for lifting */
        LiftPending lp;
        memset(&lp, 0, sizeof(lp));
        lp.kind                 = LIFT_LAMBDA;
        lp.ast_node             = node;
        lp.lifted_name          = name_copy;
        lp.enclosing_func       = ctx->current_func_name;
        lp.is_readonly_context  = ctx->current_func_is_readonly;
        lp.capture_var_ids      = result->closure.capture_var_ids;
        lp.capture_reads        = result->closure.capture_reads;
        arrput(ctx->pending_lifts, lp);

        return result;
    }

    /* ── Heap allocation ─────────────────────────────────────────────────── */
    case IRON_NODE_HEAP: {
        Iron_HeapExpr *he = (Iron_HeapExpr *)node;
        IronHIR_Expr  *inner = lower_expr_hir(ctx, he->inner);
        /* Phase 28 ARENA-03/05 (Plan 28-04): route to arena allocation when
         * the explicit `heap(in: arena)` form is used, OR when a bare
         * `heap T(...)` appears lexically inside an `in arena {}` block (the
         * arena is then the TLS-current arena, arena_expr NULL → emit_c emits
         * iron_arena_rt_current()). Outside any block, bare heap stays a plain
         * IRON_HIR_EXPR_HEAP. */
        if (he->arena_expr || ctx->in_arena_depth > 0) {
            IronHIR_Expr *arena = he->arena_expr
                ? lower_expr_hir(ctx, he->arena_expr) : NULL;
            return iron_hir_expr_arena_alloc(mod, inner, arena,
                                             he->allow_drop_skip,
                                             he->resolved_type, span);
        }
        return iron_hir_expr_heap(mod, inner, he->auto_free, he->escapes,
                                   he->resolved_type, span);
    }

    /* ── RC allocation ───────────────────────────────────────────────────── */
    case IRON_NODE_RC: {
        Iron_RcExpr  *rc    = (Iron_RcExpr *)node;
        IronHIR_Expr *inner = lower_expr_hir(ctx, rc->inner);
        return iron_hir_expr_rc(mod, inner, rc->resolved_type, span);
    }

    /* Phase 27 POL-08 (Plan 27-02): `weak null` constructor lowers to a
     * dedicated HIR expression kind that emit_c renders as a literal NULL
     * pointer in the weak slot. */
    case IRON_NODE_WEAK_RC_NULL: {
        Iron_WeakRcNullExpr *wn = (Iron_WeakRcNullExpr *)node;
        return iron_hir_expr_weak_rc_null(mod, wn->resolved_type, span);
    }

    /* ── Object construction ─────────────────────────────────────────────── */
    case IRON_NODE_CONSTRUCT: {
        Iron_ConstructExpr *ce    = (Iron_ConstructExpr *)node;
        Iron_Type          *ty    = ce->resolved_type;
        const char        **names = NULL;
        IronHIR_Expr      **vals  = NULL;

        /* `Channel[Int](4)` and the other runtime-backed containers: the
         * type checker rewrote the construct into the namespace call the
         * rest of the pipeline lowers; the construct's type (with the
         * explicit element type applied) is the call's type. */
        if (ce->desugared) {
            if (ce->desugared->kind == IRON_NODE_METHOD_CALL)
                ((Iron_MethodCallExpr *)ce->desugared)->resolved_type = ty;
            return lower_expr_hir(ctx, ce->desugared);
        }

        /* 2026-07 remediation (init-body execution): route `T(args)` through
         * the anonymous init when one with a body exists — see
         * try_lower_anon_init_call above the CALL case. */
        {
            IronHIR_Expr *init_call = try_lower_anon_init_call(
                ctx, ty, ce->args, ce->arg_count, span);
            if (init_call) return init_call;
        }

        /* Construct args map to positional fields — use NULL names */
        for (int i = 0; i < ce->arg_count; i++) {
            const char *fname = NULL;
            if (ty && ty->kind == IRON_TYPE_OBJECT && ty->object.decl) {
                Iron_ObjectDecl *od = ty->object.decl;
                if (i < od->field_count) {
                    fname = ((Iron_Field *)od->fields[i])->name;
                }
            }
            arrput(names, fname);
            IronHIR_Expr *v = lower_expr_hir(ctx, ce->args[i]);
            arrput(vals, v);
        }
        int fc = (int)arrlen(names);
        return iron_hir_expr_construct(mod, ty, HIR_ARR(mod, names), HIR_ARR(mod, vals), fc, span);
    }

    /* ── Array literal ───────────────────────────────────────────────────── */
    case IRON_NODE_ARRAY_LIT: {
        Iron_ArrayLit *al = (Iron_ArrayLit *)node;

        /* Phase 59 01d: tuple literal — lower to IRON_HIR_EXPR_CONSTRUCT with
         * field names "v0", "v1", ... so downstream hir_to_lir emits an
         * IRON_LIR_CONSTRUCT which emit_c turns into a C99 designated
         * initializer. Zero new HIR kinds required. */
        if (al->resolved_type && al->resolved_type->kind == IRON_TYPE_TUPLE) {
            int n = al->element_count;
            IronHIR_Expr **tup_vals = NULL;
            const char **tup_names  = NULL;
            for (int i = 0; i < n; i++) {
                IronHIR_Expr *v = lower_expr_hir(ctx, al->elements[i]);
                arrput(tup_vals, v);
                /* Field name "v<i>" — max 12 chars for i up to 9 digits. */
                char *fname = (char *)iron_arena_alloc(ctx->module->arena, 12, 1);
                if (!fname) iron_oom_abort("hir_lower.c:lower_expr_hir tuple_array_lit fname");
                snprintf(fname, 12, "v%d", i);
                arrput(tup_names, fname);
            }
            return iron_hir_expr_construct(mod, al->resolved_type,
                                           HIR_ARR(mod, tup_names), HIR_ARR(mod, tup_vals), n, span);
        }

        IronHIR_Expr **elems = NULL;
        for (int i = 0; i < al->element_count; i++) {
            IronHIR_Expr *e = lower_expr_hir(ctx, al->elements[i]);
            arrput(elems, e);
        }
        int ec = (int)arrlen(elems);
        Iron_Type *elem_ty = NULL;
        if (al->resolved_type && al->resolved_type->kind == IRON_TYPE_ARRAY) {
            elem_ty = al->resolved_type->array.elem;
        }
        return iron_hir_expr_array_lit(mod, elem_ty, HIR_ARR(mod, elems), ec,
                                       al->resolved_type, span);
    }

    /* ── Await ───────────────────────────────────────────────────────────── */
    case IRON_NODE_AWAIT: {
        Iron_AwaitExpr *ae = (Iron_AwaitExpr *)node;
        IronHIR_Expr   *handle = lower_expr_hir(ctx, ae->handle);
        return iron_hir_expr_await(mod, handle, ae->resolved_type, span);
    }

    /* ── Comptime (already evaluated by analyzer; lower inner directly) ─── */
    case IRON_NODE_COMPTIME: {
        Iron_ComptimeExpr *ce = (Iron_ComptimeExpr *)node;
        return lower_expr_hir(ctx, ce->inner);
    }

    /* ── Is expression ───────────────────────────────────────────────────── */
    case IRON_NODE_IS: {
        Iron_IsExpr  *ie = (Iron_IsExpr *)node;
        IronHIR_Expr *val = lower_expr_hir(ctx, ie->expr);
        if (ie->type_name && strcmp(ie->type_name, "Null") == 0) {
            /* 2026-07 remediation (`is Null` lowering): the old lowering built
             * IRON_HIR_EXPR_IS_NULL, whose LIR/emit path unconditionally reads
             * `.has_value` on the operand — invalid C for pointer-repr
             * nullable objects (`void *`) and for non-nullable operands
             * (`((int64_t)3LL).has_value`, the audit's `(!NULL.has_value)`
             * shape). Make `x is Null` behave exactly like the working
             * `x == null` comparison surface:
             *   - operand of nullable type (T?) → lower to the same HIR the
             *     parser's `x == null` binary produces (BINOP_EQ against a
             *     null literal), so every representation `== null` handles is
             *     handled identically here;
             *   - any other operand type → statically `false` (a non-nullable
             *     value is never null; typecheck accepts the test, so emit a
             *     well-typed constant instead of invalid C). */
            Iron_Type *bool_ty = iron_type_make_primitive(IRON_TYPE_BOOL);
            Iron_Type *val_ty  = val ? val->type : NULL;
            bool is_nullable   =
                (val_ty && (val_ty->kind == IRON_TYPE_NULLABLE ||
                            val_ty->kind == IRON_TYPE_NULL)) ||
                (val && val->kind == IRON_HIR_EXPR_NULL_LIT);
            if (!is_nullable) {
                if (iron_hir_type_is_never_null(val_ty))
                    return lower_never_null_test(mod, val, true, span);
                return iron_hir_expr_bool_lit(mod, false, bool_ty, span);
            }
            if (val && val->kind == IRON_HIR_EXPR_NULL_LIT)
                return iron_hir_expr_bool_lit(mod, true, bool_ty, span);
            /* A narrowed identifier arrives as CAST(slot): test the slot. */
            if (val && val->kind == IRON_HIR_EXPR_CAST && val->cast.value)
                val = val->cast.value;
            return iron_hir_expr_is_null(mod, val, span);
        }
        /* Type test (#179): the checked-against type travels on the node;
         * the expression itself is Bool. */
        Iron_Type *check_ty = ie->target_type;
        if (val && val->kind == IRON_HIR_EXPR_CAST && val->cast.value)
            val = val->cast.value;   /* a narrowed binding: test its value */
        IronHIR_Expr *is_e = iron_hir_expr_is(mod, val, check_ty, span);
        is_e->type = ie->resolved_type;
        return is_e;
    }

    /* ── ADT enum variant construction ─────────────────────────────────── */
    case IRON_NODE_ENUM_CONSTRUCT: {
        Iron_EnumConstruct *ec = (Iron_EnumConstruct *)node;
        Iron_Type *ty = ec->resolved_type;
        /* Find variant index */
        int variant_idx = -1;
        if (ty && ty->kind == IRON_TYPE_ENUM && ty->enu.decl) {
            Iron_EnumDecl *ed = ty->enu.decl;
            for (int i = 0; i < ed->variant_count; i++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[i];
                if (strcmp(ev->name, ec->variant_name) == 0) {
                    variant_idx = i;
                    break;
                }
            }
        }
        /* Lower args */
        IronHIR_Expr **args = NULL;
        for (int i = 0; i < ec->arg_count; i++) {
            IronHIR_Expr *a = lower_expr_hir(ctx, ec->args[i]);
            arrput(args, a);
        }
        int ac = (int)arrlen(args);
        return iron_hir_expr_enum_construct(mod, ty, ec->enum_name, ec->variant_name,
                                             variant_idx, HIR_ARR(mod, args), ac, span);
    }

    /* ── ADT pattern ─────────────────────────────────────────────────────── */
    case IRON_NODE_PATTERN: {
        Iron_Pattern *pat = (Iron_Pattern *)node;
        /* Variant index is -1 here; resolved from match scrutinee type in hir_to_lir.c */
        int variant_idx = -1;
        /* Lower nested patterns recursively */
        IronHIR_Expr **nested = NULL;
        for (int i = 0; i < pat->binding_count; i++) {
            if (pat->nested_patterns && pat->nested_patterns[i]) {
                IronHIR_Expr *np = lower_expr_hir(ctx, pat->nested_patterns[i]);
                arrput(nested, np);
            } else {
                arrput(nested, NULL);
            }
        }
        /* Copy binding names */
        const char **names = NULL;
        for (int i = 0; i < pat->binding_count; i++) {
            arrput(names, pat->binding_names ? pat->binding_names[i] : NULL);
        }
        return iron_hir_expr_pattern(mod, pat->enum_name, pat->variant_name,
                                      variant_idx, HIR_ARR(mod, names), HIR_ARR(mod, nested),
                                     pat->binding_count, span);
    }

    /* ── Error or unsupported node ───────────────────────────────────────── */
    /* -Wswitch-enum opt-out: lower_expr_hir handles every valid expression
     * AST kind; statement / declaration kinds that reach here are poisoned
     * to a null literal so later verification stages can emit a coherent
     * diagnostic. */
    case IRON_NODE_ERROR:
    default:
        /* Return null literal as poison for unsupported nodes */
        return iron_hir_expr_null_lit(mod, expr_type(node), span);

    } /* end switch */
}

/* ─────────────────────────────────────────────────────────────────────────── */
/* ── Block lowering helper ───────────────────────────────────────────────── */
/* ─────────────────────────────────────────────────────────────────────────── */

/* Does an arm of `m` give its value to the binding `name` (the store
 * iron_match_value_lower wrote as the arm's last statement, or as that of
 * a match the arm ends in)? */
static bool match_gives_to(const Iron_MatchStmt *m, const char *name, int depth);
static bool arm_gives_to(const Iron_Node *body, const char *name, int depth) {
    if (!body || body->kind != IRON_NODE_BLOCK || depth > 64) return false;
    const Iron_Block *b = (const Iron_Block *)body;
    const Iron_Node *last = b->stmt_count > 0 ? b->stmts[b->stmt_count - 1] : NULL;
    if (!last) return false;
    if (last->kind == IRON_NODE_MATCH)
        return match_gives_to((const Iron_MatchStmt *)last, name, depth + 1);
    if (last->kind != IRON_NODE_ASSIGN) return false;
    const Iron_AssignStmt *as = (const Iron_AssignStmt *)last;
    return as->match_arm_value && as->target && as->target->kind == IRON_NODE_IDENT &&
           ((const Iron_Ident *)as->target)->name &&
           strcmp(((const Iron_Ident *)as->target)->name, name) == 0;
}
static bool match_gives_to(const Iron_MatchStmt *m, const char *name, int depth) {
    for (int i = 0; i < m->case_count; i++) {
        const Iron_MatchCase *mc = (const Iron_MatchCase *)m->cases[i];
        if (mc && mc->kind == IRON_NODE_MATCH_CASE && arm_gives_to(mc->body, name, depth))
            return true;
    }
    return arm_gives_to(m->else_body, name, depth);
}

/* `stmt`, just lowered into `out`, is the match that gives its value to a
 * binding kept in a counted cell (the VAR_DECL case): the cell is made
 * here, from the value the arms stored in the frame's own binding, which
 * moves into it. From here on the name is the cell's. */
static void finish_boxed_match_result(IronHIR_LowerCtx *ctx, Iron_Node *stmt, IronHIR_Block *out) {
    if (!stmt || stmt->kind != IRON_NODE_MATCH) return;
    IronHIR_Module *mod = ctx->module;
    for (ptrdiff_t i = arrlen(ctx->boxed_results); i-- > 0;) {
        Iron_VarDecl *vd = ctx->boxed_results[i].decl;
        if (ctx->boxed_results[i].depth != ctx->scope_depth ||
            ctx->boxed_results[i].func != ctx->current_func ||
            !match_gives_to((const Iron_MatchStmt *)stmt, vd->name, 0))
            continue;
        IronHIR_VarId hidden = ctx->boxed_results[i].hidden;
        Iron_Type *ty = mod->name_table[hidden].type;
        IronHIR_VarId id = iron_hir_alloc_var(mod, hir_local_name(ctx, vd->name), ty, true);
        iron_hir_var_set_boxed(mod, id);
        IronHIR_Expr *value = iron_hir_expr_method_call(
            mod, iron_hir_expr_ident(mod, hidden, "__match_value", ty, stmt->span), "$take", NULL,
            0, ty, stmt->span);
        IronHIR_Stmt *s = iron_hir_stmt_let(mod, id, ty, value, true, stmt->span);
        s->let.align = vd->align;
        iron_hir_block_add_stmt(out, s);
        declare_var(ctx, vd->name, id);
        arrdel(ctx->boxed_results, i);
    }
}

static void lower_block_hir(IronHIR_LowerCtx *ctx, Iron_Block *block,
                             IronHIR_Block *out) {
    if (!block || !out) return;

    IronHIR_Block *saved_block = ctx->current_block;
    ctx->current_block = out;

    /* Every lowered block gets its own LEXICAL scope in addition to its defer
     * scope. Without it, a `val x` inside an if/while/match-arm body called
     * declare_var into the ENCLOSING frame, clobbering the outer `x`'s VarId;
     * references to the outer `x` after the block then pointed at the inner
     * LET (declared in a nested HIR block) and the HIR verifier rejected the
     * valid shadowing program with E0951. The verifier (hir_verify.c
     * verify_block) already scopes per-block; this makes lowering match. */
    push_scope(ctx);
    push_defer_scope_hir(ctx);
    for (int i = 0; i < block->stmt_count; i++) {
        lower_stmt_hir(ctx, block->stmts[i]);
        finish_boxed_match_result(ctx, block->stmts[i], out);
    }
    pop_defer_scope_hir(ctx);
    pop_scope(ctx);

    ctx->current_block = saved_block;
}

/* ─────────────────────────────────────────────────────────────────────────── */
/* ── Pass 1: Register module-level declarations ──────────────────────────── */
/* ─────────────────────────────────────────────────────────────────────────── */


static void lower_module_decls_hir(IronHIR_LowerCtx *ctx) {
    IronHIR_Module *mod = ctx->module;

    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *decl = ctx->program->decls[i];

        switch ((int)(decl->kind)) {

        case IRON_NODE_FUNC_DECL: {
            Iron_FuncDecl *fd   = (Iron_FuncDecl *)decl;
            /* Declared for the types of its parameters only. */
            if (iron_origin_is_stub_changes_types(fd->span.filename, fd->name)) break;
            /* Declared for the library's initialization, which the module
             * runs before its own (#1612). */
            if (iron_origin_is_stub_library_init(fd->span.filename, fd->name)) {
                arrput(ctx->library_inits, fd->name + sizeof(IRON_STUB_LIBRARY_INIT) - 1);
                break;
            }
            IronHIR_Param *params = build_hir_params_named(ctx, fd->params,
                                                            fd->param_count,
                                                            fd->name);
            Iron_Type *ret_ty = fd->resolved_return_type;
            if (!ret_ty) {
                ret_ty = resolve_type_ann(ctx, fd->return_type);
            }
            IronHIR_Func *f = iron_hir_func_create(mod, user_func_hir_name(ctx, fd),
                                                     params, fd->param_count,
                                                     ret_ty);
            f->is_extern    = fd->is_extern;
            f->extern_c_name = fd->extern_c_name;
            f->source_decl = decl;
            if (fd->body && fd->body->kind == IRON_NODE_BLOCK) {
                f->end_span = fd->body->span;
                f->end_span.line = fd->body->span.end_line;
            }
            bool bodiless =
                !fd->is_generic_instance && fd->body && fd->body->kind == IRON_NODE_BLOCK &&
                ((Iron_Block *)fd->body)->stmt_count == 0 &&
                iron_stdlib_origin_is_stub_file(fd->span.filename);
            /* A function of a library stub is an Iron function defined in
             * the library's archive, not a native one (#1616). */
            f->is_library_decl = bodiless && iron_origin_is_library_stub(fd->span.filename);
            f->is_runtime_stub = bodiless && !f->is_library_decl;
            /* Phase 20 PTR-10 (Plan 20-02b): propagate takes_local_addr from
             * AST decl (set by Plan 20-02a's mark_takes_local_addr_pass). */
            f->takes_local_addr = fd->takes_local_addr;
            f->hints = fd->hints;
            f->public_api = fd->is_pub;
            f->from_stdlib = iron_stdlib_origin_classify(fd->span.filename) == 1;
            f->target_features = fd->target_features;
            f->multiversion = fd->multiversion;
            f->is_user_func = !fd->is_extern &&
                iron_stdlib_origin_classify(fd->span.filename) == 0;
            if (fd->is_fusible && f->is_user_func) {
                f->is_fusible_hint   = true;
                f->fusible_hint_span = fusible_hint_span(fd->span, fd->directives,
                                                         fd->directive_count);
                f->fusible_hint_name = fd->name;
            }
            /* Phase 22 READ-08: propagate is_readonly from AST FuncDecl.
             * Top-level free functions use is_readonly directly (no is_pure
             * on free functions per Iron design). */
            f->is_readonly = fd->is_readonly;
            /* PARM-02: record which params were declared `var name: T` so
             * hir_to_lir can implement mutable-reference semantics. Free
             * function decls only — methods and lifted lambdas never
             * populate param_is_var (their call forms don't support the
             * by-ref ABI). Allocated only when at least one param is var. */
            {
                bool any_var = false;
                for (int p = 0; p < fd->param_count; p++) {
                    Iron_Param *ap = (Iron_Param *)fd->params[p];
                    if (ap && ap->is_var) { any_var = true; break; }
                }
                if (any_var) {
                    bool *pv = (bool *)iron_arena_alloc(
                        mod->arena, (size_t)fd->param_count * sizeof(bool),
                        _Alignof(bool));
                    if (!pv) iron_oom_abort("hir_lower.c:func_decl param_is_var");
                    for (int p = 0; p < fd->param_count; p++) {
                        Iron_Param *ap = (Iron_Param *)fd->params[p];
                        pv[p] = ap && ap->is_var;
                    }
                    f->param_is_var = pv;
                }
            }
            iron_hir_module_add_func(mod, f);
            break;
        }

        case IRON_NODE_METHOD_DECL: {
            Iron_MethodDecl *md = (Iron_MethodDecl *)decl;

            /* Phase 33 OQ-02 unblock: the box.iron `func Box.new[T]() / unwrap[T]()
             * / is_null() / free()` declarations are BY-NAME compiler builtins
             * (the Ptr.cast precedent), NOT real foreign-stub functions. Their
             * empty bodies + method-level generic return types would otherwise
             * lower to broken foreign C prototypes (e.g. `Iron_box_new(void value)`
             * because `value: T` collapses to void, plus a missing C symbol),
             * which fails clang for EVERY compilation since box.iron is always
             * prepended. Skip lowering them entirely; real Box dispatch + the
             * emit_ensure_box codegen is the dedicated OQ-02 follow-up plan
             * (deferred-items 33-01). This keeps all non-Box compilation — and
             * the OQ-06 interface-collection corpus — clean. */
            if (md->type_name && strcmp(md->type_name, "Box") == 0) {
                break;
            }

            /* Phase 33 STDLIB-07/08/09 (Plan 33-05): the nocopy resource-type
             * surfaces (mutex/rwlock/channel/filehandle.iron) are by-name
             * compiler builtins exactly like Box above — their empty-body
             * `func Mutex.new[T] / lock[T] / Channel.send[T] / ...` stubs would
             * otherwise lower to broken foreign C prototypes (`void value`
             * params from method-level `T`) and collide with the pre-existing
             * runtime Iron_Mutex / Iron_Channel typedefs + Iron_channel_send/recv
             * symbols, breaking EVERY compilation (these surfaces are always
             * prepended). Skip lowering them; real dispatch + emit_ensure_*
             * codegen is the positive-path follow-up. */
            if (md->type_name &&
                (strcmp(md->type_name, "Mutex") == 0 ||
                 strcmp(md->type_name, "MutexGuard") == 0 ||
                 strcmp(md->type_name, "RWLock") == 0 ||
                 strcmp(md->type_name, "RWReadGuard") == 0 ||
                 strcmp(md->type_name, "RWWriteGuard") == 0 ||
                 strcmp(md->type_name, "Channel") == 0 ||
                 /* FileHandle.open and the functions behind it are
                  * ordinary library code (#1868); close and the drop are
                  * the builtins. */
                 (strcmp(md->type_name, "FileHandle") == 0 &&
                  md->method_name && (strcmp(md->method_name, "close") == 0 ||
                                      strcmp(md->method_name, "drop") == 0)))) {
                break;
            }

            if (md->type_name && !strcmp(md->type_name, "Ptr") && !strcmp(md->method_name, "of"))
                break;

            /* list.iron's `func [T].map[U](...)` and the other list
             * extensions are stubs too: calls dispatch to the runtime's
             * Iron_List_<T>_* functions. Lowered, their `T` resolved to a
             * user type of that name (`object T`), and the stubs failed LIR
             * verification for every program declaring one. */
            if (md->is_array_extension) {
                break;
            }

            /* Build mangled name: typeName_methodName (lowercase type name
             * to match Iron's C convention: Iron_io_read_file, not Iron_IO_read_file) */
            char mangled[256];
            method_decl_hir_name(mangled, sizeof(mangled), md);

            /* For empty-body stubs (C-implemented methods), skip self param
             * to match the C runtime signature. Instance methods with bodies
             * get self as first param. */
            /* Stub: no body, OR body is an empty block (e.g., func Time.sleep(ms: Int) {}) */
            bool is_stub = (!md->body);
            if (!is_stub && md->body && md->body->kind == IRON_NODE_BLOCK) {
                Iron_Block *blk = (Iron_Block *)md->body;
                /* Only stdlib wrapper files declare runtime stubs; an empty
                 * user method is an ordinary method with a self param.
                 * Treating it as a stub dropped self and left the symbol
                 * undefined at link time. */
                if (!md->is_generic_instance && blk->stmt_count == 0 &&
                    iron_stdlib_origin_is_stub_file(md->span.filename))
                    is_stub = true;
            }
            /* A method of a library stub is an Iron method defined in the
             * library's archive: it has the signature the library's build
             * gave it, which is the one of a method with a body, not the
             * native one of a standard library wrapper (#1616). */
            bool is_library_decl = is_stub && md->body &&
                iron_origin_is_library_stub(md->span.filename);
            if (is_library_decl) is_stub = false;
            int total_params;
            IronHIR_Param *params;

            if (is_stub) {
                /* Stub method: only explicit params (no self).
                 *
                 * Phase 98 PATCH-01: when migrating stdlib from standalone
                 * form `func TYPE.method(...)` to patch-body form
                 * `patch object TYPE { func method(...) }`, the patch parser
                 * synthesizes a `self: TYPE` first parameter
                 * (parser.c:4102-4128). For empty-body stubs whose C
                 * runtime ABI is namespace-only (no self at the C
                 * boundary), we must strip the synth_self so the HIR
                 * func signature matches the runtime header.
                 *
                 * Two distinct C ABI conventions exist among stub stdlib
                 * methods:
                 *
                 *   (A) Header-declared receiver-style. iron_runtime.h
                 *       declares Iron_string_upper(Iron_String self),
                 *       Iron_list_len(Iron_List_T self), etc. These match
                 *       the synth_self shape; keep self in HIR.
                 *
                 *   (B) Namespace-only. iron_math.h declares
                 *       Iron_math_sin(double x) (no self). iron_raylib.c
                 *       defines Iron_window_init(...), Iron_audio_init(),
                 *       Iron_random_seed(int64_t) etc. with no self at
                 *       the C boundary. These do NOT match the synth_self
                 *       shape; strip self from HIR so the call-site arity
                 *       matches the runtime header.
                 *
                 * Discriminator: prefix of the mangled name. The list is
                 * locked here (rather than discovered dynamically) so the
                 * codemod's allowlist of namespace-only stdlib types
                 * (Math + raylib namespaces Window/Audio/Files/Random/
                 * Text/Draw/Keyboard/Mouse/Gamepad/Touch/Gestures/RMath)
                 * matches what the HIR layer recognises. Trailing
                 * underscore prevents prefix collisions (math_ != matrix_). */
                int skip_self = 0;
                if (md->is_receiver_form && md->param_count > 0) {
                    Iron_Param *p0 = (Iron_Param *)md->params[0];
                    if (p0 && p0->name && strcmp(p0->name, "self") == 0) {
                        static const char *k_no_self_prefixes[] = {
                            "math_",  "io_",   "time_", "log_",
                            "hint_",  "int_",  "int32_", "float_",
                            "float32_",
                            /* raylib namespace types - no self at C boundary */
                            "window_", "audio_",   "files_",
                            "random_", "text_",    "draw_",
                            "keyboard_", "mouse_", "gamepad_",
                            "touch_",   "gestures_", "rmath_",
                            NULL
                        };
                        for (int pi = 0; k_no_self_prefixes[pi]; pi++) {
                            size_t plen = strlen(k_no_self_prefixes[pi]);
                            if (strncmp(mangled, k_no_self_prefixes[pi], plen) == 0) {
                                skip_self = 1;
                                break;
                            }
                        }
                        /* Iron_string_from_byte specifically: the
                         * runtime declares it as `(int64_t b)` with no
                         * self (an inconsistency among the receiver-style
                         * Iron_string_* prefixes). Hard-coded here rather
                         * than via a generic factory heuristic because
                         * raylib factories like Iron_image_from_rectangle
                         * DO take self at the C boundary - the
                         * convention is per-symbol, not per-prefix. */
                        if (!skip_self && md->method_name &&
                            strncmp(mangled, "string_from_byte", 16) == 0) {
                            skip_self = 1;
                        }
                    }
                }
                total_params = md->param_count - skip_self;
                params = NULL;
                if (total_params > 0) {
                    params = (IronHIR_Param *)iron_arena_alloc(
                        mod->arena,
                        (size_t)total_params * sizeof(IronHIR_Param),
                        _Alignof(IronHIR_Param));
                    if (!params) iron_oom_abort("hir_lower.c:lower_module_decls_hir stub_params");
                    for (int p = 0; p < total_params; p++) {
                        Iron_Param *ap = (Iron_Param *)md->params[p + skip_self];
                        params[p].name   = ap->name;
                        params[p].type   = param_type_hir(ctx, ap);
                        params[p].var_id = IRON_HIR_VAR_INVALID;
                    }
                }
            } else if (md->is_receiver_form) {
                /* v2.1 receiver-method form: `func (r: Type) method(...)`.
                 * The parser desugars into a MethodDecl whose first param
                 * IS the receiver (declared name kept). Don't auto-prepend
                 * `self` — the receiver is visible in the body under the
                 * declared name, matching the existing stdlib pattern
                 * `func Duration.to_ms(d: Duration) { return d.ms }`. */
                total_params = md->param_count;
                /* A `static func` with no parameters has none at all. */
                params = total_params == 0 ? NULL : (IronHIR_Param *)iron_arena_alloc(
                    mod->arena,
                    (size_t)total_params * sizeof(IronHIR_Param),
                    _Alignof(IronHIR_Param));
                if (!params && total_params > 0) iron_oom_abort("hir_lower.c:lower_module_decls_hir receiver_method_params");
                for (int p = 0; p < md->param_count; p++) {
                    Iron_Param *ap = (Iron_Param *)md->params[p];
                    params[p].name   = ap->name;
                    params[p].type   = param_type_hir(ctx, ap);
                    params[p].var_id = IRON_HIR_VAR_INVALID;
                }
            } else {
                /* Classic `func Type.method(...)` form: prepend self + explicit params */
                total_params = md->param_count + 1;
                params = (IronHIR_Param *)iron_arena_alloc(
                    mod->arena,
                    (size_t)total_params * sizeof(IronHIR_Param),
                    _Alignof(IronHIR_Param));
                if (!params) iron_oom_abort("hir_lower.c:lower_module_decls_hir method_params");

                /* Self param: resolve to the object type by name */
                Iron_Type *self_type = NULL;
                if (ctx->program && md->type_name) {
                    for (int di = 0; di < ctx->program->decl_count; di++) {
                        Iron_Node *d = ctx->program->decls[di];
                        if (d->kind == IRON_NODE_OBJECT_DECL) {
                            Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
                            if (strcmp(od->name, md->type_name) == 0) {
                                self_type = iron_type_make_object(mod->arena, od);
                                break;
                            }
                        } else if (d->kind == IRON_NODE_ENUM_DECL) {
                            Iron_EnumDecl *ed = (Iron_EnumDecl *)d;
                            if (strcmp(ed->name, md->type_name) == 0) {
                                self_type = iron_type_make_enum(mod->arena, ed);
                                break;
                            }
                        }
                    }
                }
                params[0].name   = "self";
                params[0].type   = self_type;
                params[0].var_id = IRON_HIR_VAR_INVALID;

                /* Explicit params */
                for (int p = 0; p < md->param_count; p++) {
                    Iron_Param *ap = (Iron_Param *)md->params[p];
                    params[p + 1].name   = ap->name;
                    params[p + 1].type   = param_type_hir(ctx, ap);
                    params[p + 1].var_id = IRON_HIR_VAR_INVALID;
                }
            }

            Iron_Type *ret_ty = md->resolved_return_type;
            if (!ret_ty) ret_ty = resolve_type_ann(ctx, md->return_type);

            /* Copy mangled name to arena */
            size_t mlen = strlen(mangled) + 1;
            char *mname = (char *)iron_arena_alloc(mod->arena, mlen, _Alignof(char));
            if (!mname) iron_oom_abort("hir_lower.c:lower_module_decls_hir method_mangled_name");
            memcpy(mname, mangled, mlen);

            IronHIR_Func *f = iron_hir_func_create(mod, mname, params,
                                                     total_params, ret_ty);
            f->is_runtime_stub = is_stub;
            f->is_library_decl = is_library_decl;
            f->from_stdlib = iron_stdlib_origin_classify(md->span.filename) == 1;
            f->is_user_method = !is_stub && iron_stdlib_origin_classify(md->span.filename) == 0;
            f->source_decl = decl;
            if (md->is_fusible && !is_stub &&
                iron_stdlib_origin_classify(md->span.filename) == 0) {
                f->is_fusible_hint   = true;
                f->fusible_hint_span = fusible_hint_span(md->span, md->directives,
                                                         md->directive_count);
                f->fusible_hint_name = md->method_name;
            }
            if (md->body && md->body->kind == IRON_NODE_BLOCK) {
                f->end_span = md->body->span;
                f->end_span.line = md->body->span.end_line;
            }
            /* Phase 80 MUT-07: propagate receiver mut-ness to the HIR func so
             * HIR→LIR can fire self_by_addr at call sites. Gated on
             * is_receiver_form + params[0]->is_mut_receiver so non-receiver-form
             * methods, stub bodies, and free functions stay false.
             *
             * Phase 98 PATCH-01: stubs (FFI-bound to C runtime) MUST stay
             * false even when patch-body parser synthesized a mutating self.
             * The C runtime takes the receiver by value (or by no receiver
             * at all for static-style calls); firing self_by_addr would
             * pass `&value` to a function expecting the value. */
            if (md->is_receiver_form && md->param_count > 0 && !is_stub) {
                Iron_Param *recv = (Iron_Param *)md->params[0];
                if (recv && (recv->is_mut_receiver ||
                    (iron_method_recv_count(md) && !md->is_init &&
                     iron_type_lent_part(params[0].type)))) {
                    f->is_mut_receiver_method = true;
                    f->is_lent_receiver_method = !recv->is_mut_receiver;
                }
            }
            /* Map source parameters to their ABI positions: the receiver
             * can be prepended for an Iron method or removed for a native
             * namespace stub. Only explicit var parameters pass by address. */
            int off = total_params - md->param_count;
            int first = iron_method_recv_count(md);
            for (int p = first; p < md->param_count; p++) {
                Iron_Param *ap = (Iron_Param *)md->params[p];
                if (!ap || !ap->is_var) continue;
                if (!f->param_is_var) {
                    f->param_is_var = (bool *)iron_arena_alloc(
                        mod->arena, (size_t)total_params * sizeof(bool), _Alignof(bool));
                    if (!f->param_is_var) iron_oom_abort("hir_lower.c:method_decl param_is_var");
                    memset(f->param_is_var, 0, (size_t)total_params * sizeof(bool));
                }
                f->param_is_var[p + off] = true;
            }
            /* Phase 20 PTR-10 (Plan 20-02b): propagate takes_local_addr from
             * AST method decl (set by Plan 20-02a's mark_takes_local_addr_pass). */
            f->takes_local_addr = md->takes_local_addr;
            f->hints = md->hints;
            /* Phase 22 READ-08: propagate is_readonly from AST MethodDecl.
             * Methods inherit readonly when EITHER is_readonly OR is_pure
             * (pure >= readonly one-way subsumption per OQ-05). */
            f->is_readonly = md->is_readonly || md->is_pure;
            iron_hir_module_add_func(mod, f);
            break;
        }

        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)decl;
            /* A destructuring `val (a, b) = e` registers each name; all
             * map to the one declaration, whose initializer runs once. */
            for (int bi = 0; bi < vd->binding_count; bi++) {
                const char *bn = vd->binding_names[bi];
                if (!bn || shgeti(ctx->global_decls_map, bn) >= 0) continue;
                shput(ctx->global_decls_map, (char *)bn, decl);
                arrput(ctx->global_decl_order, bn);
                if (global_decl_always_active(decl))
                    activate_global(ctx, bn);
            }
            if (vd->name && vd->binding_count == 0 &&
                shgeti(ctx->global_decls_map, vd->name) < 0) {
                shput(ctx->global_decls_map, (char *)vd->name, decl);
                arrput(ctx->global_decl_order, vd->name);
                /* Every global of the program is initialized before main
                 * (manual 5.7), read or not: an initializer may have side
                 * effects. (The standard library's stay lazy.) */
                if (global_decl_always_active(decl))
                    activate_global(ctx, vd->name);
            }
            break;
        }

        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)decl;
            if (vd->name &&
                shgeti(ctx->global_decls_map, vd->name) < 0) {
                shput(ctx->global_decls_map, (char *)vd->name, decl);
                arrput(ctx->global_decl_order, vd->name);
                if (global_decl_always_active(decl))
                    activate_global(ctx, vd->name);
            }
            break;
        }

        case IRON_NODE_OBJECT_DECL:
        case IRON_NODE_INTERFACE_DECL:
        case IRON_NODE_ENUM_DECL:
        case IRON_NODE_IMPORT_DECL:
        /* -Wswitch-enum opt-out: pass 1 collects globals; type-level decls
         * and everything non-declarative (expressions, statements reaching
         * pass 1 by mistake) are legitimate no-ops. */
        default:
            /* Type-level declarations: HIR module has no type_decls section.
             * Object/interface/enum info is preserved via the AST program reference
             * and accessed during HIR-to-LIR lowering. */
            break;
        }
    }
}

/* ─────────────────────────────────────────────────────────────────────────── */
/* ── Pass 2: Lower function bodies ──────────────────────────────────────── */
/* ─────────────────────────────────────────────────────────────────────────── */

static void lower_func_body_hir(IronHIR_LowerCtx *ctx,
                                 Iron_FuncDecl *fd) {
    if (!fd->body) return;  /* extern func — no body */

    IronHIR_Func *fn = find_hir_func(ctx->module, user_func_hir_name(ctx, fd));
    if (!fn) return;

    ctx->current_func             = fn;
    ctx->current_func_name        = fn->name;
    /* Phase 22 OQ-04: propagate readonly bit so lambda-queue site can
     * populate LiftPending.is_readonly_context. */
    ctx->current_func_is_readonly = fd->is_readonly;

    /* Create the function body block */
    fn->body = iron_hir_block_create(ctx->module);

    push_scope(ctx);

    /* Register params as VarIds in scope */
    for (int p = 0; p < fd->param_count; p++) {
        Iron_Param    *ap = (Iron_Param *)fd->params[p];
        Iron_Type     *pt = (p < fn->param_count) ? fn->params[p].type : NULL;
        IronHIR_VarId  pid = iron_hir_alloc_var(ctx->module, ap->name, pt, false);
        fn->params[p].var_id = pid;
        declare_var(ctx, ap->name, pid);
    }

    /* Lower body */
    IronHIR_Block *saved = ctx->current_block;
    ctx->current_block = fn->body;
    push_defer_scope_hir(ctx);

    Iron_Block *body = (Iron_Block *)fd->body;
    for (int i = 0; i < body->stmt_count; i++) {
        lower_stmt_hir(ctx, body->stmts[i]);
        finish_boxed_match_result(ctx, body->stmts[i], fn->body);
    }

    pop_defer_scope_hir(ctx);
    ctx->current_block = saved;

    pop_scope(ctx);
    ctx->current_func = NULL;
}

static void lower_method_body_hir(IronHIR_LowerCtx *ctx, Iron_MethodDecl *md) {
    if (!md->body) return;

    char mangled[256];
    method_decl_hir_name(mangled, sizeof(mangled), md);

    IronHIR_Func *fn = find_hir_func(ctx->module, mangled);
    if (!fn) return;

    ctx->current_func             = fn;
    ctx->current_func_name        = fn->name;
    /* Phase 22 OQ-04: propagate readonly bit; pure methods are also readonly. */
    ctx->current_func_is_readonly = (md->is_readonly || md->is_pure);

    fn->body = iron_hir_block_create(ctx->module);

    push_scope(ctx);

    /* Register params (fn->params[0] = self, fn->params[1..] = explicit) */
    for (int p = 0; p < fn->param_count; p++) {
        const char    *pname = fn->params[p].name;
        Iron_Type     *pt    = fn->params[p].type;
        IronHIR_VarId  pid   = iron_hir_alloc_var(ctx->module, pname, pt, false);
        fn->params[p].var_id = pid;
        declare_var(ctx, pname, pid);
    }

    IronHIR_Block *saved = ctx->current_block;
    ctx->current_block = fn->body;
    push_defer_scope_hir(ctx);

    Iron_Block *body = (Iron_Block *)md->body;
    ctx->in_synth_setter = md->is_synth_accessor && md->param_count == 2;
    ctx->in_synth_getter = md->is_synth_accessor && md->param_count == 1;
    for (int i = 0; i < body->stmt_count; i++) {
        lower_stmt_hir(ctx, body->stmts[i]);
        finish_boxed_match_result(ctx, body->stmts[i], fn->body);
    }
    ctx->in_synth_setter = false;
    ctx->in_synth_getter = false;

    /* Phase 85 INIT-11: init always returns Self implicitly. The parser
     * forbids explicit `return <expr>` inside init (INIT-11 + E0252), so the
     * only control path into C-land is natural-exit. Append an implicit
     * `return self` at the tail of the lowered body so the init function
     * (whose resolved_return_type is now the enclosing object type) produces
     * a properly-typed C return. The definite-assignment pass (Plan 85-02)
     * already guaranteed every field was written on every exit path before
     * this point, so reading `self` here is safe. */
    if (md->is_init) fn->is_init = true;
    if (md->is_drop) fn->is_drop = true;
    if (md->is_init && fn->param_count > 0 &&
        fn->params[0].name && strcmp(fn->params[0].name, "self") == 0) {
        /* On the closing `}` (a debugger steps there after the last
         * statement, not back to the `init` line). */
        Iron_Span ret_span = md->span;
        if (md->body && md->body->span.end_line > 0) {
            ret_span.line = md->body->span.end_line;
            ret_span.col = md->body->span.end_col;
        }
        IronHIR_Expr *self_expr = iron_hir_expr_ident(
            ctx->module, fn->params[0].var_id,
            fn->params[0].name, fn->params[0].type, ret_span);
        IronHIR_Stmt *ret_s = iron_hir_stmt_return(ctx->module, self_expr, ret_span);
        iron_hir_block_add_stmt(fn->body, ret_s);
    }

    pop_defer_scope_hir(ctx);
    ctx->current_block = saved;

    pop_scope(ctx);
    ctx->current_func = NULL;
}

static void lower_func_bodies_hir(IronHIR_LowerCtx *ctx) {
    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *decl = ctx->program->decls[i];
        if (decl->kind == IRON_NODE_FUNC_DECL) {
            if (iron_origin_is_stub_changes_types(decl->span.filename, ((Iron_FuncDecl *)decl)->name) ||
                iron_origin_is_stub_library_init(decl->span.filename, ((Iron_FuncDecl *)decl)->name))
                continue;
            lower_func_body_hir(ctx, (Iron_FuncDecl *)decl);
        } else if (decl->kind == IRON_NODE_METHOD_DECL) {
            lower_method_body_hir(ctx, (Iron_MethodDecl *)decl);
        }
    }
}

/* ─────────────────────────────────────────────────────────────────────────── */
/* ── Pass 3: Lift pending lambdas/spawn/pfor to top-level HIR functions ─── */
/* ─────────────────────────────────────────────────────────────────────────── */

/* The variable the lifted body `lp` declares for its capture `c`. The
 * variable of a loop is a copy of the element for the body as well (#3107);
 * one captured as a read (`x is T`, the binding of a type match arm) names
 * the element where it is. */
static IronHIR_VarId alloc_lifted_capture(IronHIR_LowerCtx *ctx, const LiftPending *lp,
                                          const Iron_CaptureEntry *cap, int c) {
    IronHIR_VarId id = iron_hir_alloc_capture(ctx->module, cap, c);
    IronHIR_VarId of = c < (int)arrlen(lp->capture_var_ids) ? lp->capture_var_ids[c] : IRON_HIR_VAR_INVALID;
    bool read = lp->capture_reads && lp->capture_reads[c];
    if (!read && of != IRON_HIR_VAR_INVALID && (ptrdiff_t)of < arrlen(ctx->module->name_table))
        ctx->module->name_table[id].is_loop_copy = ctx->module->name_table[of].is_loop_copy;
    return id;
}

static void lower_lift_pending_hir(IronHIR_LowerCtx *ctx) {
    /* Lifting a lambda lowers its body, which queues the lambdas nested in
     * it: iterate to the live length (they used to be dropped) and work on
     * a copy, since queueing can reallocate the array. */
    for (int i = 0; i < (int)arrlen(ctx->pending_lifts); i++) {
        LiftPending lp_copy = ctx->pending_lifts[i];
        LiftPending *lp = &lp_copy;
        IronHIR_Module *mod = ctx->module;

        switch (lp->kind) {

        case LIFT_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)lp->ast_node;
            IronHIR_Param *params = build_hir_params(ctx, le->params,
                                                       le->param_count);
            /* Extract actual return type from the function type */
            Iron_Type *ret_ty = le->resolved_type;
            if (ret_ty && ret_ty->kind == IRON_TYPE_FUNC) {
                ret_ty = ret_ty->func.return_type;
            }

            /* Always prepend a void *_env parameter as the first param.
             * All lifted lambda functions use a uniform calling convention:
             * fn(void *_env, arg0, arg1, ...). For non-capturing closures,
             * _env is NULL at call sites and ignored inside the function.
             * This ensures indirect calls through Iron_Closure always work
             * regardless of whether the closure captures variables. */
            IronHIR_Param *final_params = NULL;
            int total_params = le->param_count + 1;
            final_params = (IronHIR_Param *)iron_arena_alloc(
                mod->arena,
                (size_t)total_params * sizeof(IronHIR_Param),
                _Alignof(IronHIR_Param));
            if (!final_params) iron_oom_abort("hir_lower.c:lower_lift_pending_hir LAMBDA final_params");
            /* _env placeholder — VarId set below after alloc */
            final_params[0].name   = "_env";
            final_params[0].type   = NULL; /* void* — emit_c handles NULL-typed params */
            final_params[0].var_id = IRON_HIR_VAR_INVALID;
            for (int p = 0; p < le->param_count; p++) {
                final_params[p + 1] = params ? params[p] : (IronHIR_Param){0};
            }

            IronHIR_Func *lifted = iron_hir_func_create(mod, lp->lifted_name,
                                                          final_params, total_params,
                                                          ret_ty);
            lifted->body = iron_hir_block_create(mod);

            /* Store capture metadata on the lifted function */
            lifted->captures       = le->captures;
            lifted->capture_count  = le->capture_count;

            /* Push scope and declare params */
            push_scope(ctx);
            ctx->current_func = lifted;
            ctx->current_func_name = lp->lifted_name;

            /* Declare _env param in scope (always present — uniform calling convention) */
            {
                IronHIR_VarId env_vid = iron_hir_alloc_var(mod, "_env", NULL, false);
                final_params[0].var_id = env_vid;
                declare_var(ctx, "_env", env_vid);
            }

            for (int p = 0; p < le->param_count; p++) {
                Iron_Param *ap = (Iron_Param *)le->params[p];
                int pi = p + 1; /* offset 1 for _env at position 0 */
                Iron_Type  *pt = params ? params[p].type : NULL;
                IronHIR_VarId pid = iron_hir_alloc_var(mod, ap->name, pt, false);
                if (final_params) final_params[pi].var_id = pid;
                declare_var(ctx, ap->name, pid);
            }

            /* Declare captured variables in scope and emit LET statements into
             * the lifted function body. This ensures hir_to_lir creates an ALLOCA
             * for each captured variable, which emit_c.c then redirects to env field
             * accesses via the capture_alias_map. */
            IronHIR_Block *saved = ctx->current_block;
            ctx->current_block = lifted->body;
            push_defer_scope_hir(ctx);

            if (le->capture_count > 0) {
                for (int c = 0; c < le->capture_count; c++) {
                    IronHIR_VarId cvid = alloc_lifted_capture(ctx, lp, &le->captures[c], c);
                    declare_var(ctx, le->captures[c].name, cvid);
                    /* Emit a mutable var LET (no initializer) so hir_to_lir creates an
                     * ALLOCA with the captured variable's name_hint. The ALLOCA will be
                     * redirected to env field accesses by emit_c.c. */
                    Iron_Span zero_span = {0};
                    IronHIR_Stmt *cap_let = iron_hir_stmt_let(mod, cvid,
                                                                le->captures[c].type,
                                                                NULL, /* no init */
                                                                true, /* mutable: alloca always created */
                                                                zero_span);
                    iron_hir_block_add_stmt(lifted->body, cap_let);
                }
            }

            lower_block_hir(ctx, (Iron_Block *)le->body, lifted->body);
            pop_defer_scope_hir(ctx);
            ctx->current_block = saved;

            pop_scope(ctx);
            ctx->current_func = NULL;
            /* Phase 22 READ-08: consume LiftPending bit set by Plan 22-02 at
             * queue site (~line 1561). The lifted lambda inherits readonly
             * context from the enclosing function. */
            lifted->is_readonly = lp->is_readonly_context;
            iron_hir_module_add_func(mod, lifted);
            break;
        }

        case LIFT_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)lp->ast_node;
            /* The result type the type checker found (the body's first
             * return value at any depth); the top-level scan is the
             * fallback for a spawn the checker did not see. */
            Iron_Type *spawn_ret_ty = ss->result_type;
            if (!spawn_ret_ty && ss->body) {
                Iron_Block *sblk = (Iron_Block *)ss->body;
                for (int ri = 0; ri < sblk->stmt_count; ri++) {
                    if (sblk->stmts[ri]->kind == IRON_NODE_RETURN) {
                        Iron_ReturnStmt *rs = (Iron_ReturnStmt *)sblk->stmts[ri];
                        if (rs->value) {
                            /* All expr nodes share layout: { span, kind, resolved_type } */
                            Iron_IntLit *rexpr = (Iron_IntLit *)rs->value;
                            spawn_ret_ty = rexpr->resolved_type;
                        }
                        break;
                    }
                }
            }

            /* Spawn body is a block; create a function with the inferred return type.
             * If there are captures, prepend a void *_env parameter (like lifted lambdas)
             * so emit_c can pass the env struct to the spawned function. */
            int cap_count = lp->capture_count;
            Iron_CaptureEntry *cap_meta = lp->captures;

            IronHIR_Param *final_params = NULL;
            int total_params = 0;
            if (cap_count > 0) {
                total_params = 1; /* only _env */
                final_params = (IronHIR_Param *)iron_arena_alloc(
                    mod->arena,
                    (size_t)total_params * sizeof(IronHIR_Param),
                    _Alignof(IronHIR_Param));
                if (!final_params) iron_oom_abort("hir_lower.c:lower_lift_pending_hir SPAWN final_params");
                final_params[0].name   = "_env";
                final_params[0].type   = NULL; /* void* */
                final_params[0].var_id = IRON_HIR_VAR_INVALID;
            }

            IronHIR_Func *lifted = iron_hir_func_create(mod, lp->lifted_name,
                                                          final_params, total_params,
                                                          spawn_ret_ty);
            lifted->body = iron_hir_block_create(mod);
            if (lp->ast_node && lp->ast_node->kind == IRON_NODE_SPAWN) {
                lifted->task_name = ((Iron_SpawnStmt *)lp->ast_node)->name;
                lifted->spawn_span = lp->ast_node->span;
                lifted->spawn_parent = lp->enclosing_func;
            }

            /* Store capture metadata on the lifted function (same as for lambdas) */
            lifted->captures      = cap_meta;
            lifted->capture_count = cap_count;

            push_scope(ctx);
            ctx->current_func = lifted;
            ctx->current_func_name = lp->lifted_name;

            /* Declare _env param in scope if there are captures */
            if (cap_count > 0 && final_params) {
                IronHIR_VarId env_vid = iron_hir_alloc_var(mod, "_env", NULL, false);
                final_params[0].var_id = env_vid;
                declare_var(ctx, "_env", env_vid);
            }

            IronHIR_Block *saved = ctx->current_block;
            ctx->current_block = lifted->body;
            push_defer_scope_hir(ctx);

            /* Declare captured variables in scope and emit LET statements, just
             * like LIFT_LAMBDA. emit_c redirects accesses to env field reads. */
            if (cap_count > 0 && cap_meta) {
                for (int c = 0; c < cap_count; c++) {
                    IronHIR_VarId cvid = alloc_lifted_capture(ctx, lp, &cap_meta[c], c);
                    declare_var(ctx, cap_meta[c].name, cvid);
                    Iron_Span zero_span = {0};
                    IronHIR_Stmt *cap_let = iron_hir_stmt_let(mod, cvid,
                                                                cap_meta[c].type,
                                                                NULL, /* no init */
                                                                true, /* mutable: alloca always created */
                                                                zero_span);
                    iron_hir_block_add_stmt(lifted->body, cap_let);
                }
            }

            lower_block_hir(ctx, (Iron_Block *)ss->body, lifted->body);
            pop_defer_scope_hir(ctx);
            ctx->current_block = saved;

            pop_scope(ctx);
            ctx->current_func = NULL;
            iron_hir_module_add_func(mod, lifted);
            break;
        }

        case LIFT_PARALLEL_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)lp->ast_node;
            /* pfor chunk function: takes the loop variable as first Int param.
             * If there are captures, prepend a void *_env parameter. */
            int pfor_cap_count = lp->capture_count;
            Iron_CaptureEntry *pfor_cap_meta = lp->captures;

            Iron_Type *int_ty = iron_type_make_primitive(IRON_TYPE_INT);
            /* Total params: optionally _env + the loop variable */
            int total_pfor_params = (pfor_cap_count > 0) ? 2 : 1;
            IronHIR_Param *params = (IronHIR_Param *)iron_arena_alloc(
                mod->arena,
                (size_t)total_pfor_params * sizeof(IronHIR_Param),
                _Alignof(IronHIR_Param));
            if (!params) iron_oom_abort("hir_lower.c:lower_lift_pending_hir PARALLEL_FOR params");
            int loop_var_idx = 0;
            if (pfor_cap_count > 0) {
                /* _env as first param */
                params[0].name   = "_env";
                params[0].type   = NULL; /* void* */
                params[0].var_id = IRON_HIR_VAR_INVALID;
                loop_var_idx = 1;
            }
            params[loop_var_idx].name   = fs->var_name;
            params[loop_var_idx].type   = int_ty;
            params[loop_var_idx].var_id = IRON_HIR_VAR_INVALID;

            IronHIR_Func *lifted = iron_hir_func_create(mod, lp->lifted_name,
                                                          params, total_pfor_params, NULL);
            lifted->body = iron_hir_block_create(mod);

            /* Store capture metadata on the lifted function */
            lifted->captures      = pfor_cap_meta;
            lifted->capture_count = pfor_cap_count;

            push_scope(ctx);
            ctx->current_func = lifted;
            ctx->current_func_name = lp->lifted_name;

            /* Declare _env param in scope if there are captures */
            if (pfor_cap_count > 0) {
                IronHIR_VarId env_vid = iron_hir_alloc_var(mod, "_env", NULL, false);
                params[0].var_id = env_vid;
                declare_var(ctx, "_env", env_vid);
            }

            IronHIR_VarId pid = iron_hir_alloc_var(mod, fs->var_name, int_ty, false);
            params[loop_var_idx].var_id = pid;
            declare_var(ctx, fs->var_name, pid);

            IronHIR_Block *saved = ctx->current_block;
            ctx->current_block = lifted->body;
            push_defer_scope_hir(ctx);

            /* Declare captured variables in scope and emit LET stmts */
            if (pfor_cap_count > 0 && pfor_cap_meta) {
                for (int c = 0; c < pfor_cap_count; c++) {
                    IronHIR_VarId cvid = alloc_lifted_capture(ctx, lp, &pfor_cap_meta[c], c);
                    declare_var(ctx, pfor_cap_meta[c].name, cvid);
                    Iron_Span zero_span = {0};
                    IronHIR_Stmt *cap_let = iron_hir_stmt_let(mod, cvid,
                                                                pfor_cap_meta[c].type,
                                                                NULL,
                                                                true,
                                                                zero_span);
                    iron_hir_block_add_stmt(lifted->body, cap_let);
                }
            }

            lower_block_hir(ctx, (Iron_Block *)fs->body, lifted->body);
            pop_defer_scope_hir(ctx);
            ctx->current_block = saved;

            pop_scope(ctx);
            ctx->current_func = NULL;
            iron_hir_module_add_func(mod, lifted);
            break;
        }

        } /* end switch */
    }
}

/* ─────────────────────────────────────────────────────────────────────────── */

/* ── Constant global initializers ────────────────────────────────────────── */

static bool const_scalar_type(const Iron_Type *t) {
    if (!t) return false;
    if (iron_type_is_integer(t)) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT32: case IRON_TYPE_FLOAT64:
    case IRON_TYPE_BOOL: case IRON_TYPE_STRING:
        return true;
    default:
        return false;
    }
}

static bool const_scalar_expr(const IronHIR_Expr *e, const Iron_Type *t) {
    if (!e || !t) return false;
    if (e->kind == IRON_HIR_EXPR_UNOP && e->unop.op == IRON_HIR_UNOP_NEG && e->unop.operand)
        e = e->unop.operand;
    switch ((int)e->kind) {
    case IRON_HIR_EXPR_INT_LIT:
        return iron_type_is_integer(t) || t->kind == IRON_TYPE_FLOAT ||
               t->kind == IRON_TYPE_FLOAT32 || t->kind == IRON_TYPE_FLOAT64;
    case IRON_HIR_EXPR_FLOAT_LIT: {
        /* A NaN or an infinity (a comptime result) keeps the run-time
         * initializer, which spells them the way the rest of the C does. */
        double f = e->float_lit.value;
        if (f != f || f > 1.7976931348623157e308 || f < -1.7976931348623157e308)
            return false;
        return t->kind == IRON_TYPE_FLOAT || t->kind == IRON_TYPE_FLOAT32 ||
               t->kind == IRON_TYPE_FLOAT64;
    }
    case IRON_HIR_EXPR_BOOL_LIT:   return t->kind == IRON_TYPE_BOOL;
    case IRON_HIR_EXPR_STRING_LIT: return t->kind == IRON_TYPE_STRING && e->string_lit.value;
    default: return false;
    }
}

/* Whether a global `val` of type `t` initialized with `e` is constant data:
 * a scalar literal, or a literal list / fixed array / bounded vector of
 * scalar literals. Such a global becomes `static const` initialized data. */
static bool global_init_is_const(const IronHIR_Expr *e, const Iron_Type *t) {
    if (!e || !t) return false;
    if (const_scalar_type(t)) return const_scalar_expr(e, t);
    if (t->kind != IRON_TYPE_ARRAY || !const_scalar_type(t->array.elem)) return false;
    if (e->kind != IRON_HIR_EXPR_ARRAY_LIT) return false;
    if (t->array.size >= 0 && e->array_lit.element_count > t->array.size) return false;
    if (t->array.size < 0 && t->array.is_bounded) return false;
    for (int i = 0; i < e->array_lit.element_count; i++)
        if (!const_scalar_expr(e->array_lit.elements[i], t->array.elem)) return false;
    return true;
}

/* ── Pass 2.5: synthesize __iron_module_init + publish module globals ────── */

/* Builds the module initializer function for every ACTIVE (referenced)
 * top-level binding, in declaration order, and publishes the final
 * IronHIR_Global list on the module.
 *
 * Ordering contract (documented in hir.h): initializer assignments appear in
 * DECLARATION order regardless of discovery order. The resolver has already
 * put the globals' declarations in dependency order (order_global_inits in
 * resolve.c: a global whose initializer reads another, also through the
 * functions it calls, comes after it; a cycle is E0345), so no initializer
 * reads a global before it is set. emit_c.c calls the function from main()
 * after iron_runtime_init() and before Iron_main().
 *
 * Fixed point: lowering one global's initializer can activate further
 * globals (its init reads them, or a lambda literal inside it captures
 * one). Newly activated globals get their assignment INSERTED at the
 * declaration-order position via hir_block_insert_stmt_at. Runs BEFORE
 * pass 3 so any lambda queued here is lifted normally. */
static void synthesize_module_init_hir(IronHIR_LowerCtx *ctx) {
    /* A global of the program is initialized before main even when nothing
     * reads it: its initializer may print or call functions (manual 5.7).
     * Unreferenced stdlib globals stay out. */
    for (int di = 0; di < (int)arrlen(ctx->global_decl_order); di++) {
        ptrdiff_t mi = shgeti(ctx->global_decls_map, ctx->global_decl_order[di]);
        if (mi < 0) continue;
        Iron_Node *decl = ctx->global_decls_map[mi].value;
        if (!decl->span.filename || !global_decl_always_active(decl)) continue;
        activate_global(ctx, ctx->global_decl_order[di]);
    }
    if (shlen(ctx->global_active_set) == 0) return;
    IronHIR_Module *mod = ctx->module;

    IronHIR_Func *initfn = iron_hir_func_create(
        mod, "__iron_module_init", NULL, 0,
        iron_type_make_primitive(IRON_TYPE_VOID));
    initfn->body = iron_hir_block_create(mod);

    ctx->current_func             = initfn;
    ctx->current_func_name        = "__iron_module_init";
    ctx->current_func_is_readonly = false;

    IronHIR_Block *saved = ctx->current_block;
    ctx->current_block = initfn->body;
    push_scope(ctx);
    push_defer_scope_hir(ctx);

    /* name -> 1 once its assignment (or lack thereof) has been synthesized */
    struct { char *key; int value; } *emitted = NULL;
    /* name -> constant initializer of a constant-data `val` */
    struct { char *key; IronHIR_Expr *value; } *const_inits = NULL;
    /* decl-order indices of init-bearing assignments already in the body,
     * ascending — parallel to the body's statement order */
    int *emitted_decl_idx = NULL;

    bool progress = true;
    while (progress) {
        progress = false;
        for (int di = 0; di < (int)arrlen(ctx->global_decl_order); di++) {
            const char *nm = ctx->global_decl_order[di];
            if (shgeti(ctx->global_active_set, nm) < 0) continue;
            if (shgeti(emitted, nm) >= 0) continue;
            shput(emitted, (char *)nm, 1);
            progress = true;

            ptrdiff_t mi = shgeti(ctx->global_decls_map, nm);
            if (mi < 0) continue;
            Iron_Node *decl     = ctx->global_decls_map[mi].value;
            Iron_Node *init_ast = global_decl_init(decl);
            if (!init_ast) continue;  /* bare decl — static stays zero */
            Iron_Type *gtype    = global_decl_type(decl, nm);
            Iron_Span  gspan    = ((Iron_ValDecl *)decl)->span;

            IronHIR_Stmt *as = NULL;
            if (global_is_destructure(decl)) {
                /* `val (a, b) = e`: the initializer runs once and its
                 * elements move into every name's global (in a block, so
                 * a wildcard's hidden binding is dropped at its end). */
                Iron_ValDecl *dv = (Iron_ValDecl *)decl;
                for (int bi = 0; bi < dv->binding_count; bi++) {
                    if (!dv->binding_names[bi]) continue;
                    activate_global(ctx, dv->binding_names[bi]);
                    shput(emitted, (char *)dv->binding_names[bi], 1);
                }
                IronHIR_Block *dblk = iron_hir_block_create(mod);
                IronHIR_Block *outer = ctx->current_block;
                ctx->current_block = dblk;
                push_scope(ctx);
                lower_destructure_hir(ctx, dv, true, gspan);
                pop_scope(ctx);
                ctx->current_block = outer;
                as = iron_hir_stmt_block(mod, dblk, gspan);
            }

            /* `val t = spawn(...)`: the task starts here, and the global
             * takes its handle (#3017). */
            if (!as && init_ast && init_ast->kind == IRON_NODE_SPAWN) {
                IronHIR_Block *sblk = iron_hir_block_create(mod);
                IronHIR_Block *outer = ctx->current_block;
                ctx->current_block = sblk;
                push_scope(ctx);
                IronHIR_Expr *handle = lower_spawn_handle(ctx, (Iron_SpawnStmt *)init_ast, nm,
                                                          gtype, gspan);
                iron_hir_block_add_stmt(sblk, iron_hir_stmt_assign(
                    mod, make_global_ident(ctx, nm, gtype, gspan), handle, gspan));
                pop_scope(ctx);
                ctx->current_block = outer;
                as = iron_hir_stmt_block(mod, sblk, gspan);
            }

            /* May activate more globals (fixed point) and queue lambda
             * lifts (processed by pass 3, which runs after this). */
            IronHIR_Expr *init_e = as ? NULL : lower_expr_hir(ctx, init_ast);
            /* A global made with `heap` lives until the program ends, and
             * nothing frees it (E0212): the global itself is where the value
             * is kept, and it is dropped at the end like any other. Kept in
             * a cell, the handle had no place in the global (#2723), or the
             * cell was lost once the value was copied out of it (#2650). */
            while (init_e && (init_e->kind == IRON_HIR_EXPR_HEAP || init_e->kind == IRON_HIR_EXPR_ARENA_ALLOC))
                init_e = init_e->kind == IRON_HIR_EXPR_HEAP ? init_e->heap.inner
                                                            : init_e->arena_alloc.inner;
            /* Constant data: initialized statically, no assignment (so it
             * also holds its value before __iron_module_init runs). */
            if (!as && decl->kind == IRON_NODE_VAL_DECL && global_init_is_const(init_e, gtype)) {
                shput(const_inits, (char *)nm, init_e);
                continue;
            }
            if (!as) {
                IronHIR_Expr *target = make_global_ident(ctx, nm, gtype, gspan);
                as = iron_hir_stmt_assign(mod, target, init_e, gspan);
            }

            /* Declaration-order insertion position. */
            int pos = 0;
            while (pos < (int)arrlen(emitted_decl_idx) &&
                   emitted_decl_idx[pos] < di) pos++;
            hir_block_insert_stmt_at(initfn->body, pos, as);
            /* Append + shift (see hir_block_insert_stmt_at for why not arrins). */
            arrput(emitted_decl_idx, di);
            for (int i = (int)arrlen(emitted_decl_idx) - 1; i > pos; i--)
                emitted_decl_idx[i] = emitted_decl_idx[i - 1];
            emitted_decl_idx[pos] = di;
        }
    }

    shfree(emitted);
    arrfree(emitted_decl_idx);

    pop_defer_scope_hir(ctx);
    pop_scope(ctx);
    ctx->current_block     = saved;
    ctx->current_func      = NULL;
    ctx->current_func_name = NULL;

    iron_hir_module_add_func(mod, initfn);

    /* Publish the active globals, declaration order. Names/types/spans are
     * AST-owned (the program outlives HIR consumers in the pipeline). */
    int count = 0;
    for (int di = 0; di < (int)arrlen(ctx->global_decl_order); di++) {
        if (shgeti(ctx->global_active_set, ctx->global_decl_order[di]) >= 0)
            count++;
    }
    if (count == 0) { shfree(const_inits); return; }
    IronHIR_Global *globals = (IronHIR_Global *)iron_arena_alloc(
        mod->arena, (size_t)count * sizeof(IronHIR_Global),
        _Alignof(IronHIR_Global));
    if (!globals) iron_oom_abort("hir_lower.c:synthesize_module_init_hir globals");
    int gi = 0;
    for (int di = 0; di < (int)arrlen(ctx->global_decl_order); di++) {
        const char *nm = ctx->global_decl_order[di];
        if (shgeti(ctx->global_active_set, nm) < 0) continue;
        ptrdiff_t mi = shgeti(ctx->global_decls_map, nm);
        if (mi < 0) continue;
        Iron_Node    *decl = ctx->global_decls_map[mi].value;
        Iron_ValDecl *vd   = (Iron_ValDecl *)decl;  /* shared prefix */
        globals[gi].name       = nm;
        globals[gi].type       = global_decl_type(decl, nm);
        globals[gi].is_mutable = (decl->kind == IRON_NODE_VAR_DECL);
        globals[gi].has_init   = (global_decl_init(decl) != NULL);
        globals[gi].span       = vd->span;
        globals[gi].is_library_decl = global_decl_is_library(decl);
        globals[gi].is_pub     = decl->kind == IRON_NODE_VAR_DECL
                                     ? ((Iron_VarDecl *)decl)->is_pub
                                     : vd->is_pub;
        /* (Not a name the library's stub declares: each side has its own.) */
        if (iron_stdlib_origin_classify(vd->span.filename) == 1) globals[gi].is_pub = false;
        if (g_stub_globals && shgeti(g_stub_globals, nm) >= 0)
            globals[gi].is_pub = true;
        {
            ptrdiff_t ci = shgeti(const_inits, nm);
            globals[gi].const_init = ci >= 0 ? const_inits[ci].value : NULL;
        }
        gi++;
    }
    shfree(const_inits);
    mod->globals      = globals;
    mod->global_count = gi;
}

/* ── Pass 4: what a dispatcher calls for a readonly implementor (#2986) ──── */

/* A method an interface declares as changing its receiver may be readonly in
 * an implementor. The dispatcher is given the address of the value and the
 * method takes the object: the caller keeps nothing, since the call works on
 * the place, and the dispatcher handed over a plain copy that shared the
 * lists of the place, which the method's own callees could free. The
 * dispatcher calls a function that takes the receiver by address and calls
 * the method on it, `return self.m(..)`: the receiver and the arguments are
 * kept as they are for that call written in a method. Where nothing has to
 * be kept, the optimizer removes the function again
 * (iron_lir_drop_plain_dispatch_calls). */
static void synthesize_dispatch_calls_hir(IronHIR_LowerCtx *ctx) {
    IronHIR_Module *mod = ctx->module;
    struct { char *key; Iron_InterfaceDecl *value; } *ifaces = NULL;
    struct { char *key; Iron_ObjectDecl *value; } *objects = NULL;
    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *d = ctx->program->decls[i];
        if (d->kind == IRON_NODE_INTERFACE_DECL)
            shput(ifaces, (char *)((Iron_InterfaceDecl *)d)->name, (Iron_InterfaceDecl *)d);
        else if (d->kind == IRON_NODE_OBJECT_DECL && ((Iron_ObjectDecl *)d)->implements_count > 0)
            shput(objects, (char *)((Iron_ObjectDecl *)d)->name, (Iron_ObjectDecl *)d);
    }
    int count = shlen(objects) > 0 ? mod->func_count : 0;
    for (int fi = 0; fi < count; fi++) {
        IronHIR_Func *f = mod->funcs[fi];
        if (!f->is_readonly || f->is_runtime_stub || f->param_count == 0 || !f->source_decl ||
            f->source_decl->kind != IRON_NODE_METHOD_DECL)
            continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)f->source_decl;
        if (md->is_static || md->is_init || !md->type_name || !md->method_name) continue;
        ptrdiff_t oi = shgeti(objects, md->type_name);
        if (oi < 0) continue;
        const Iron_ObjectDecl *od = objects[oi].value;
        bool changes = false;
        for (int j = 0; j < od->implements_count && !changes; j++) {
            ptrdiff_t ii = od->implements_names[j] ? shgeti(ifaces, od->implements_names[j]) : -1;
            const Iron_InterfaceDecl *it = ii >= 0 ? ifaces[ii].value : NULL;
            for (int m = 0; it && m < it->method_count && !changes; m++) {
                const Iron_FuncDecl *sig = (const Iron_FuncDecl *)it->method_sigs[m];
                changes = sig && sig->kind == IRON_NODE_FUNC_DECL && sig->name &&
                          strcmp(sig->name, md->method_name) == 0 && !sig->is_readonly &&
                          !sig->is_pure && iron_iface_sig_dispatchable(sig);
            }
        }
        if (!changes) continue;

        size_t len = strlen("Dispatch__") + strlen(f->name) + 1;
        char *name = (char *)iron_arena_alloc(mod->arena, len, 1);
        IronHIR_Param *params = (IronHIR_Param *)iron_arena_alloc(
            mod->arena, (size_t)f->param_count * sizeof(IronHIR_Param), _Alignof(IronHIR_Param));
        IronHIR_Expr **args = (IronHIR_Expr **)iron_arena_alloc(
            mod->arena, (size_t)f->param_count * sizeof(IronHIR_Expr *), _Alignof(IronHIR_Expr *));
        if (!name || !params || !args) iron_oom_abort("hir_lower.c:synthesize_dispatch_calls_hir");
        /* (No function or method of a program has a name in upper case here:
         * plan_user_func_names, method_hir_name.) */
        snprintf(name, len, "Dispatch__%s", f->name);
        for (int p = 0; p < f->param_count; p++) {
            params[p] = f->params[p];
            params[p].var_id = iron_hir_alloc_var(mod, params[p].name, params[p].type, false);
            args[p] = iron_hir_expr_ident(mod, params[p].var_id, params[p].name, params[p].type, md->span);
        }
        IronHIR_Func *g = iron_hir_func_create(mod, name, params, f->param_count, f->return_type);
        g->dispatch_of = f->name;
        g->is_mut_receiver_method = true;
        g->is_lent_receiver_method = f->is_lent_receiver_method;
        g->is_readonly = true;
        g->from_stdlib = f->from_stdlib;
        g->param_is_var = f->param_is_var;
        g->end_span = f->end_span;
        g->body = iron_hir_block_create(mod);
        IronHIR_Expr *call = iron_hir_expr_method_call(mod, args[0], md->method_name, args + 1,
                                                       f->param_count - 1, f->return_type, md->span);
        bool returns = f->return_type && f->return_type->kind != IRON_TYPE_VOID;
        iron_hir_block_add_stmt(g->body, returns ? iron_hir_stmt_return(mod, call, md->span)
                                                 : iron_hir_stmt_expr(mod, call, md->span));
        iron_hir_module_add_func(mod, g);
    }
    shfree(ifaces);
    shfree(objects);
}

/* ─────────────────────────────────────────────────────────────────────────── */
/* ── Public API ──────────────────────────────────────────────────────────── */
/* ─────────────────────────────────────────────────────────────────────────── */

IronHIR_Module *iron_hir_lower(Iron_Program *program, Iron_Scope *global_scope,
                               Iron_Arena *hir_arena, Iron_DiagList *diags) {
    (void)hir_arena; /* HIR module creates its own arena */
    if (!program || !diags) return NULL;

    /* Initialize primitive type singletons (idempotent) */
    iron_types_init(NULL);

    /* Create the module */
    IronHIR_Module *module = iron_hir_module_create("module");
    if (!module) return NULL;

    /* Initialize lowering context */
    IronHIR_LowerCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.program      = program;
    ctx.global_scope = global_scope;
    ctx.diags        = diags;
    ctx.module       = module;

    /* Pass 1: register declarations + collect top-level bindings */
    plan_user_func_names(&ctx);
    lower_module_decls_hir(&ctx);

    /* Pass 2: lower function bodies */
    lower_func_bodies_hir(&ctx);

    /* Globals are initialized after the globals their initializers read,
     * through the functions they call too (manual 5.7); otherwise in
     * declaration order. Reorder global_decl_order accordingly. */
    {
        Iron_Node **order = NULL;
        iron_global_init_order(program, NULL, NULL, &order);
        const char **names = NULL;
        for (ptrdiff_t i = 0; i < arrlen(order); i++) {
            if (global_is_destructure(order[i])) {
                Iron_ValDecl *dv = (Iron_ValDecl *)order[i];
                for (int bi = 0; bi < dv->binding_count; bi++) {
                    const char *bn = dv->binding_names[bi];
                    ptrdiff_t mi = bn ? shgeti(ctx.global_decls_map, bn) : -1;
                    if (mi >= 0 && ctx.global_decls_map[mi].value == order[i]) arrput(names, bn);
                }
                continue;
            }
            const char *nm = order[i]->kind == IRON_NODE_VAR_DECL
                                 ? ((Iron_VarDecl *)order[i])->name
                                 : ((Iron_ValDecl *)order[i])->name;
            ptrdiff_t mi = nm ? shgeti(ctx.global_decls_map, nm) : -1;
            if (mi >= 0 && ctx.global_decls_map[mi].value == order[i]) arrput(names, nm);
        }
        if (arrlen(names) == arrlen(ctx.global_decl_order)) {
            arrfree(ctx.global_decl_order);
            ctx.global_decl_order = names;
        } else {
            arrfree(names);
        }
        arrfree(order);
    }

    /* Pass 2.5: synthesize __iron_module_init for referenced module globals
     * (before pass 3 so lambdas inside global initializers get lifted). */
    synthesize_module_init_hir(&ctx);

    /* Pass 3: lift pending lambdas/spawn/pfor */
    lower_lift_pending_hir(&ctx);

    /* Pass 4: the calls dispatchers make to readonly implementors */
    synthesize_dispatch_calls_hir(&ctx);

    /* Clean up context-owned resources */
    arrfree(ctx.pending_lifts);
    if (ctx.defer_stacks) {
        for (int d = 0; d < (int)arrlen(ctx.defer_stacks); d++) {
            arrfree(ctx.defer_stacks[d]);
        }
        arrfree(ctx.defer_stacks);
        for (int d = 0; d < (int)arrlen(ctx.defer_nodes); d++) arrfree(ctx.defer_nodes[d]);
        arrfree(ctx.defer_nodes);
    }
    for (int d = 0; d < ctx.scope_depth; d++) {
        shfree(ctx.scope_stack[d]);
    }
    arrfree(ctx.scope_stack);
    hmfree(ctx.type_views);
    hmfree(ctx.loop_elems);
    hmfree(ctx.payload_owners);
    arrfree(ctx.boxed_results);
    arrfree(ctx.ca_operands);
    if (arrlen(ctx.library_inits) > 0) {
        size_t n = (size_t)arrlen(ctx.library_inits);
        module->library_inits = (const char **)iron_arena_alloc(
            module->arena, n * sizeof(const char *), _Alignof(const char *));
        if (!module->library_inits) iron_oom_abort("hir_lower.c:iron_hir_lower library_inits");
        memcpy(module->library_inits, ctx.library_inits, n * sizeof(const char *));
        module->library_init_count = (int)n;
    }
    arrfree(ctx.library_inits);
    shfree(ctx.global_decls_map);
    arrfree(ctx.global_decl_order);
    shfree(ctx.global_active_set);
    hmfree(ctx.func_renames);
    shfree(ctx.fnref_thunks);
    hmfree(ctx.func_renames);
    shfree(ctx.func_renames_by_name);

    /* Verify the output module */
    Iron_DiagList verify_diags;
    memset(&verify_diags, 0, sizeof(verify_diags));
    Iron_Arena varena = iron_arena_create(64 * 1024);
    bool ok = iron_hir_verify(module, &verify_diags, &varena);
    if (!ok) {
        /* Verification failed — print errors now (while varena is still live),
         * then bump caller's error count so NULL return is handled correctly. */
        iron_diag_print_all(&verify_diags, NULL);
        diags->error_count += verify_diags.error_count > 0 ? verify_diags.error_count : 1;
        iron_diaglist_free(&verify_diags);
        iron_arena_free(&varena);
        iron_hir_module_destroy(module);
        return NULL;
    }
    iron_diaglist_free(&verify_diags);
    iron_arena_free(&varena);

    if (diags->error_count > 0) {
        iron_hir_module_destroy(module);
        return NULL;
    }

    return module;
}
