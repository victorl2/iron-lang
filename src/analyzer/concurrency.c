/* concurrency.c — Concurrency checking pass for Iron.
 *
 * Pass 4 of the semantic pipeline: validates concurrency constructs.
 *
 * Current checks:
 *   1. Parallel-for bodies may not mutate outer non-mutex variables (E0208).
 *      "Outer" means declared outside the parallel-for body block.
 *      Reading outer variables is fine.
 *   2. Spawn block capture analysis: mutable captures of outer variables
 *      flagged as potential data races (W0604).
 */

#include "analyzer/concurrency.h"
#include "analyzer/borrow_config.h"
#include "analyzer/intrinsics.h"
#include "analyzer/method_index.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"
#include "lexer/lexer.h"
#include "util/strbuf.h"

#include <string.h>
#include <stdio.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdbool.h>

/* ── Cancellation helper (HARD-05) ─────────────────────────────────────────── */
static inline bool iron_cancel_requested(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

/* ── Context ─────────────────────────────────────────────────────────────── */

typedef struct {
    Iron_Arena    *arena;
    const char   **aw_unstable; /* stb_ds: bindings whose value may change at a
                                 * time the await walk does not see: assigned
                                 * in a lambda, a task or a defer, or with
                                 * their address taken */
    const char   **aw_shared;   /* stb_ds: bindings a lambda or task mentions,
                                 * or with their address taken: something
                                 * else may reorder a list they hold */
    const char   **aw_call_roots; /* stb_ds: parameters and loop variables with
                                 * an awaited element: the caller's value,
                                 * which any call may reorder */
    Iron_Node    **aw_defers;   /* registered bodies on the current path */
    struct AwLoop *aw_loop;     /* nearest loop that a jump can leave */
    int            aw_no_incr;  /* inside a loop that `break` or `continue`
                                 * leaves early: an increment may be skipped */
    Iron_DiagList *diags;

    /* Names of variables local to the current parallel-for body.
     * An assignment to a name NOT in this set is an outer mutation. */
    const char   **local_names;   /* stb_ds dynamic array */

    /* Are we currently inside a parallel-for body? */
    bool           in_parallel;

    /* Spawn capture analysis state */
    bool           in_spawn;
    const char   **spawn_writes;  /* stb_ds: names written inside spawn body */
    const char   **spawn_reads;   /* stb_ds: names read inside spawn body   */
    const char   **spawn_mutable_reads; /* mutable outer bindings read by task */

    /* HARD-05: cooperative cancellation flag (NULL means never cancel). */
    const _Atomic bool *cancel_flag;

    /* Loop variable of the innermost parallel for (its element is private
     * to one iteration: xs[i] with i the loop variable is disjoint). */
    const char   *par_loop_var;
    Iron_Program *program;

    /* local_names below this index belong to the code around the innermost
     * parallel for (for a nested one, to the enclosing iteration): they are
     * outer variables to its body. */
    int           local_floor;

    /* The function being walked is borrow-checked: a captured `var` that
     * races is E0379 there (borrow_threads.c), which replaces W0604. */
    bool          race_is_error;

    /* The program's methods by name, for method_call_mutates (built on
     * first use). */
    Iron_MethodIndex *methods;

    /* The turns of the innermost parallel for run one at a time
     * (iron_parallel_for_one_turn_at_a_time). */
    bool          turns_locked;
} ConcurrencyCtx;

/* ── Helpers ─────────────────────────────────────────────────────────────── */

/* Recursively extract the root identifier name from an expression.
 * Handles bare identifiers, field access chains, and index expressions. */
static Iron_Ident *expr_root_ident(Iron_Node *node) {
    if (!node) return NULL;
    switch ((int)(node->kind)) {
        case IRON_NODE_IDENT:
            return (Iron_Ident *)node;
        case IRON_NODE_FIELD_ACCESS:
            return expr_root_ident(((Iron_FieldAccess *)node)->object);
        case IRON_NODE_INDEX:
            return expr_root_ident(((Iron_IndexExpr *)node)->object);
        /* -Wswitch-enum opt-out: identifier-root extractor only handles the
         * three kinds that can be aliased storage locations. */
        default:
            return NULL;
    }
}

static const char *expr_ident_name(Iron_Node *node) {
    Iron_Ident *id = expr_root_ident(node);
    return id ? id->name : NULL;
}

static bool name_is_local(ConcurrencyCtx *ctx, const char *name) {
    int n = arrlen(ctx->local_names);
    for (int i = ctx->local_floor; i < n; i++) {
        if (ctx->local_names[i] && strcmp(ctx->local_names[i], name) == 0)
            return true;
    }
    return false;
}

static bool name_in_range(const char **names, int first, const char *name) {
    for (int i = first; i < arrlen(names); i++)
        if (names[i] && name && strcmp(names[i], name) == 0) return true;
    return false;
}

static void emit_err(ConcurrencyCtx *ctx, int code, Iron_Span span,
                     const char *msg) {
    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
    if (!msg_copy) { /* HARD-09 REPLACE (concurrency.c:emit_err msg) */ msg_copy = "analyzer error"; }
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR, code, span,
                   msg_copy, NULL);
}

static void emit_warn(ConcurrencyCtx *ctx, int code, Iron_Span span,
                      const char *msg) {
    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
    if (!msg_copy) { /* HARD-09 REPLACE (concurrency.c:emit_warn msg) */ msg_copy = "analyzer error"; }
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_WARNING, code, span,
                   msg_copy, NULL);
}

/* ── Collect locally-defined names in a block ─────────────────────────────── */

/* Collect all val/var declaration names from a list of statements.
 * These are the names local to the parallel-for body. */
static void collect_local_names(ConcurrencyCtx *ctx,
                                 Iron_Node **stmts, int count) {
    for (int i = 0; i < count; i++) {
        Iron_Node *s = stmts[i];
        if (!s) continue;
        if (s->kind == IRON_NODE_VAL_DECL) {
            Iron_ValDecl *vd = (Iron_ValDecl *)s;
            /* Tuple destructure (`val (a, b) = ...`) has name == NULL and
             * carries its bindings in binding_names[] (NULL entry = `_`);
             * pushing NULL would crash the strcmp in name_is_local. */
            if (vd->name) arrpush(ctx->local_names, vd->name);
            for (int bi = 0; bi < vd->binding_count; bi++) {
                if (vd->binding_names && vd->binding_names[bi])
                    arrpush(ctx->local_names, vd->binding_names[bi]);
            }
        } else if (s->kind == IRON_NODE_VAR_DECL) {
            if (((Iron_VarDecl *)s)->name)
                arrpush(ctx->local_names, ((Iron_VarDecl *)s)->name);
        } else if (s->kind == IRON_NODE_BLOCK) {
            Iron_Block *blk = (Iron_Block *)s;
            collect_local_names(ctx, blk->stmts, blk->stmt_count);
        }
    }
}

/* ── Spawn capture analysis: collect outer refs from spawn body ───────────── */

#define MAX_SPAWN_CAPTURES 64

static bool method_call_mutates(ConcurrencyCtx *ctx, Iron_MethodCallExpr *mc, bool through_handle);

/* Recursively walk a spawn body, recording outer-variable writes and reads. */
static void collect_spawn_refs(ConcurrencyCtx *ctx, Iron_Node *node) {
    if (!node) return;

    /* Bound check: stop collecting if we hit the limit */
    if (arrlen(ctx->spawn_writes) + arrlen(ctx->spawn_reads) +
        arrlen(ctx->spawn_mutable_reads) >= MAX_SPAWN_CAPTURES)
        return;

    switch ((int)(node->kind)) {
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)node;
            /* Write: extract root name from assignment target */
            const char *tgt_name = expr_ident_name(as->target);
            if (tgt_name && !name_is_local(ctx, tgt_name)) {
                arrpush(ctx->spawn_writes, tgt_name);
            }
            /* The RHS may read outer variables -- recurse */
            collect_spawn_refs(ctx, as->value);
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            /* Register as local, then check init for reads. Tuple
             * destructure (`val (a, b) = ...`) has name == NULL and
             * carries its bindings in binding_names[] (NULL entry = `_`). */
            if (vd->name) arrpush(ctx->local_names, vd->name);
            for (int bi = 0; bi < vd->binding_count; bi++) {
                if (vd->binding_names && vd->binding_names[bi])
                    arrpush(ctx->local_names, vd->binding_names[bi]);
            }
            collect_spawn_refs(ctx, vd->init);
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)node;
            /* Register as local, then check init for reads */
            if (vd->name) arrpush(ctx->local_names, vd->name);
            collect_spawn_refs(ctx, vd->init);
            break;
        }
        case IRON_NODE_IDENT: {
            /* An identifier in expression context: potential outer read */
            const char *name = ((Iron_Ident *)node)->name;
            if (name && !name_is_local(ctx, name)) {
                arrpush(ctx->spawn_reads, name);
                Iron_Symbol *sym = ((Iron_Ident *)node)->resolved_sym;
                if (sym && sym->is_mutable &&
                    !name_in_range(ctx->spawn_mutable_reads, 0, name))
                    arrpush(ctx->spawn_mutable_reads, name);
            }
            break;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *blk = (Iron_Block *)node;
            for (int i = 0; i < blk->stmt_count; i++) {
                collect_spawn_refs(ctx, blk->stmts[i]);
            }
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            collect_spawn_refs(ctx, is->condition);
            collect_spawn_refs(ctx, is->body);
            for (int i = 0; i < is->elif_count; i++) {
                collect_spawn_refs(ctx, is->elif_bodies[i]);
            }
            if (is->else_body) collect_spawn_refs(ctx, is->else_body);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            collect_spawn_refs(ctx, ws->condition);
            collect_spawn_refs(ctx, ws->body);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            /* The iterable is evaluated/read by the task too. Omitting it
             * let `for x in shared_list` borrow a mutable outer list while
             * the parent resized that list concurrently. */
            collect_spawn_refs(ctx, fs->iterable);
            if (fs->var_name) arrpush(ctx->local_names, fs->var_name);
            collect_spawn_refs(ctx, fs->body);
            break;
        }
        /* AUDIT-02 #12 fix: CALL / METHOD_CALL / MATCH / DEFER / FREE / LEAK
         * were previously missed, so spawn-body analysis silently ignored
         * reads/writes that occurred inside function calls, match arms, and
         * defer/free/leak statements. */
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)node;
            collect_spawn_refs(ctx, ce->callee);
            for (int i = 0; i < ce->arg_count; i++) {
                collect_spawn_refs(ctx, ce->args[i]);
            }
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
            const char *root = expr_ident_name(mc->object);
            bool on_type = mc->object && mc->object->kind == IRON_NODE_IDENT &&
                           ((Iron_Ident *)mc->object)->resolved_sym &&
                           ((Iron_Ident *)mc->object)->resolved_sym->sym_kind == IRON_SYM_TYPE;
            if (root && !on_type && !name_is_local(ctx, root) &&
                method_call_mutates(ctx, mc, false))
                arrpush(ctx->spawn_writes, root);
            collect_spawn_refs(ctx, mc->object);
            for (int i = 0; i < mc->arg_count; i++) {
                collect_spawn_refs(ctx, mc->args[i]);
            }
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            collect_spawn_refs(ctx, ms->subject);
            for (int i = 0; i < ms->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                if (mc && mc->body) collect_spawn_refs(ctx, mc->body);
            }
            if (ms->else_body) collect_spawn_refs(ctx, ms->else_body);
            break;
        }
        case IRON_NODE_DEFER: {
            Iron_DeferStmt *ds = (Iron_DeferStmt *)node;
            collect_spawn_refs(ctx, ds->expr);
            break;
        }
        case IRON_NODE_FREE: {
            Iron_FreeStmt *fs = (Iron_FreeStmt *)node;
            collect_spawn_refs(ctx, fs->expr);
            break;
        }
        case IRON_NODE_LEAK: {
            Iron_LeakStmt *ls = (Iron_LeakStmt *)node;
            collect_spawn_refs(ctx, ls->expr);
            break;
        }
        /* HARD-04: graceful no-op on parser ErrorNode. */
        case IRON_NODE_ERROR:
            break;

        /* HARD-04: sentinel — never a real node kind. */
        case IRON_NODE_COUNT:
            break;

        /* -Wswitch-enum opt-out: collect_spawn_refs is a generic walker that
         * only cares about statements that can read or write a variable; all
         * remaining Iron_NodeKind values are legitimate no-ops here. */
        default:
            break;
    }
}

/* ── Check assignments inside a parallel-for body ─────────────────────────── */

/* Forward declaration */
/* True when `n` is exactly the current parallel loop variable. */
static bool is_par_loop_var(ConcurrencyCtx *ctx, Iron_Node *n) {
    return ctx->par_loop_var && n && n->kind == IRON_NODE_IDENT &&
           ((Iron_Ident *)n)->name &&
           strcmp(((Iron_Ident *)n)->name, ctx->par_loop_var) == 0;
}

/* `outer[i]` where i is the parallel loop variable: each iteration owns a
 * distinct element, so writing it (or calling a mutating method on it) is
 * not a race. */
static bool is_own_element(ConcurrencyCtx *ctx, Iron_Node *n) {
    return n && n->kind == IRON_NODE_INDEX &&
           is_par_loop_var(ctx, ((Iron_IndexExpr *)n)->index);
}

static bool list_method_mutates(const char *m) {
    static const char *const k[] = { "push", "pop", "set", "insert", "remove",
                                     "clear", "reverse", "sort", "take",
                                     "set_unchecked", NULL };
    for (int i = 0; k[i]; i++) if (m && strcmp(m, k[i]) == 0) return true;
    return false;
}

/* Whether a method call can mutate its receiver, from the receiver type.
 * With `through_handle` a `shared` handle (or an optional one) is the
 * object it shares: a method that changes it changes the one object every
 * turn of a parallel `for` reaches through the handle (#1830). */
static bool method_call_mutates(ConcurrencyCtx *ctx, Iron_MethodCallExpr *mc, bool through_handle) {
    Iron_Type *t = mc->object ? ((Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (ctx->turns_locked) through_handle = false;
    if (through_handle && t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (through_handle && t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (!t || !mc->method) return false;
    if (t->kind == IRON_TYPE_ARRAY) return list_method_mutates(mc->method);
    if (t->kind == IRON_TYPE_INTERFACE && t->interface.decl && through_handle) {
        /* As E0235 and the thread rule have it: the tier of the signature
         * decides, and for a signature with none, whether some
         * implementation in the program is neither `readonly` nor `pure`. */
        const Iron_InterfaceDecl *iface = t->interface.decl;
        const Iron_FuncDecl *sig = NULL;
        for (int i = 0; !sig && i < iface->method_count; i++) {
            const Iron_Node *m = iface->method_sigs[i];
            if (m && m->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)m)->name &&
                strcmp(((const Iron_FuncDecl *)m)->name, mc->method) == 0)
                sig = (const Iron_FuncDecl *)m;
        }
        /* Not a method of the interface: a built-in (`copy()`, `take()`),
         * which has rules of its own. */
        if (!sig) return false;
        if (sig->is_readonly || sig->is_pure) return false;
        if (!iface->name || !ctx->program) return true;
        if (!ctx->methods)
            ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
        return iron_method_index_iface_may_mutate(ctx->methods, iface->name, sig->name);
    }
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl) return false;
    const char *tn = t->object.decl->name;
    /* Mutex / Channel / RWLock operations synchronize: they are the way to
     * share state across iterations. */
    if (tn && (strcmp(tn, "Mutex") == 0 || strcmp(tn, "MutexGuard") == 0 ||
               strcmp(tn, "Channel") == 0 || strcmp(tn, "RWLock") == 0 ||
               strcmp(tn, "RWReadGuard") == 0 || strcmp(tn, "RWWriteGuard") == 0))
        return false;
    if (tn && strcmp(tn, "Map") == 0)
        return strcmp(mc->method, "put") == 0 || strcmp(mc->method, "remove") == 0 ||
               strcmp(mc->method, "clear") == 0;
    if (tn && strcmp(tn, "Set") == 0)
        return strcmp(mc->method, "add") == 0 || strcmp(mc->method, "remove") == 0 ||
               strcmp(mc->method, "clear") == 0;
    if (!ctx->program) return false;
    if (!ctx->methods)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    Iron_MethodDecl *md = iron_method_index_find(ctx->methods, tn, mc->method, NULL);
    return md && !md->is_readonly && !md->is_pure;
}

/* Names declared in a lambda (params + local val/var) are its own. */
static bool lambda_declares(Iron_LambdaExpr *le, Iron_Node *n, const char *name);

static bool block_declares(Iron_Node *n, const char *name) {
    if (!n || n->kind != IRON_NODE_BLOCK) return false;
    Iron_Block *b = (Iron_Block *)n;
    for (int i = 0; i < b->stmt_count; i++) {
        Iron_Node *st = b->stmts[i];
        if (!st) continue;
        if (st->kind == IRON_NODE_VAL_DECL && ((Iron_ValDecl *)st)->name &&
            strcmp(((Iron_ValDecl *)st)->name, name) == 0) return true;
        if (st->kind == IRON_NODE_VAR_DECL && ((Iron_VarDecl *)st)->name &&
            strcmp(((Iron_VarDecl *)st)->name, name) == 0) return true;
    }
    return false;
}

static bool lambda_declares(Iron_LambdaExpr *le, Iron_Node *n, const char *name) {
    (void)n;
    for (int i = 0; i < le->param_count; i++) {
        Iron_Param *p = (Iron_Param *)le->params[i];
        if (p && p->name && strcmp(p->name, name) == 0) return true;
    }
    return block_declares(le->body, name);
}

/* The first captured variable a lambda assigns, or NULL. */
static const char *lambda_writes_capture(Iron_LambdaExpr *le, Iron_Node *n) {
    if (!n) return NULL;
    switch ((int)n->kind) {
        case IRON_NODE_ASSIGN: {
            const char *root = expr_ident_name(((Iron_AssignStmt *)n)->target);
            if (root && !lambda_declares(le, NULL, root)) return root;
            return NULL;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *b = (Iron_Block *)n;
            for (int i = 0; i < b->stmt_count; i++) {
                const char *w = lambda_writes_capture(le, b->stmts[i]);
                if (w) return w;
            }
            return NULL;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is_ = (Iron_IfStmt *)n;
            const char *w = lambda_writes_capture(le, is_->body);
            for (int i = 0; !w && i < is_->elif_count; i++)
                w = lambda_writes_capture(le, is_->elif_bodies[i]);
            if (!w) w = lambda_writes_capture(le, is_->else_body);
            return w;
        }
        case IRON_NODE_WHILE: return lambda_writes_capture(le, ((Iron_WhileStmt *)n)->body);
        case IRON_NODE_FOR:   return lambda_writes_capture(le, ((Iron_ForStmt *)n)->body);
        default: return NULL;
    }
}

/* Scan an expression in a parallel-for body for writes that race: a
 * mutating method call on an outer binding (other than this iteration's
 * own element), an outer binding or a part of one given to a `var`
 * parameter (the callee may write it, whatever it is), or a call to a
 * local closure that assigns a captured variable (the closure's write is
 * a write to the outer variable). Every expression inside the one given
 * is looked at, wherever it stands: an operand, an argument, an element
 * of a list or tuple literal, a condition. A lambda and a nested task
 * are not entered: what their bodies do has its own rules. */
static bool par_expr_visit(Iron_Visitor *v, Iron_Node *n) {
    ConcurrencyCtx *ctx = (ConcurrencyCtx *)v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_LAMBDA:
        case IRON_NODE_SPAWN:
        case IRON_NODE_COMPTIME:   /* runs in the compiler */
            return false;
        case IRON_NODE_FOR:
            if (((Iron_ForStmt *)n)->is_parallel) return false;
            break;
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            const char *root = expr_ident_name(mc->object);
            /* `Json.int(i)`, `Crypto.sha256(s)`: a static function called
             * through its type's name, not a method of an outer binding. */
            bool on_type = mc->object && mc->object->kind == IRON_NODE_IDENT &&
                           ((Iron_Ident *)mc->object)->resolved_sym &&
                           ((Iron_Ident *)mc->object)->resolved_sym->sym_kind == IRON_SYM_TYPE;
            if (on_type) {
                /* `Tally.bump(count)`: a method named through its type is
                 * called on its first argument (#1830). */
                if (ctx->turns_locked) break;
                Iron_Node *recv = mc->arg_count > 0 ? mc->args[0] : NULL;
                const char *tn = ((Iron_Ident *)mc->object)->name;
                const char *rr = recv ? expr_ident_name(recv) : NULL;
                Iron_MethodDecl *md = NULL;
                if (rr && tn && mc->method && ctx->program) {
                    if (!ctx->methods)
                        ctx->methods = iron_method_index_new(ctx->program->decls,
                                                             ctx->program->decl_count);
                    md = iron_method_index_find(ctx->methods, tn, mc->method, NULL);
                }
                if (md && !md->is_static && !md->is_readonly && !md->is_pure &&
                    !name_is_local(ctx, rr) && !is_own_element(ctx, recv)) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "cannot call mutating method '%s' on outer variable '%s' "
                             "in parallel for body; use mutex for shared state (E0208)",
                             mc->method, rr);
                    emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, mc->span, msg);
                }
                break;
            }
            if (root && !name_is_local(ctx, root) && !is_own_element(ctx, mc->object) &&
                method_call_mutates(ctx, mc, true)) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "cannot call mutating method '%s' on outer variable '%s' "
                         "in parallel for body; use mutex for shared state (E0208)",
                         mc->method ? mc->method : "?", root);
                emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, mc->span, msg);
            }
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)n;
            if (!ce->callee || ce->callee->kind != IRON_NODE_IDENT) break;
            Iron_Ident *id = (Iron_Ident *)ce->callee;
            Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
            Iron_Node *init = NULL;
            if (d && d->kind == IRON_NODE_VAL_DECL) init = ((Iron_ValDecl *)d)->init;
            else if (d && d->kind == IRON_NODE_VAR_DECL) init = ((Iron_VarDecl *)d)->init;
            if (init && init->kind == IRON_NODE_LAMBDA) {
                Iron_LambdaExpr *le = (Iron_LambdaExpr *)init;
                const char *w = lambda_writes_capture(le, le->body);
                if (w && !name_is_local(ctx, w)) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "closure '%s' assigns captured variable '%s'; calling it "
                             "in a parallel for body races (E0208)",
                             id->name ? id->name : "?", w);
                    emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, ce->span, msg);
                }
            }
            break;
        }
        case IRON_NODE_IDENT:
        case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX: {
            bool var_arg = n->kind == IRON_NODE_IDENT ? ((Iron_Ident *)n)->is_var_arg
                         : n->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)n)->is_var_arg
                                                             : ((Iron_IndexExpr *)n)->is_var_arg;
            const char *root = var_arg ? expr_ident_name(n) : NULL;
            /* As for an assignment: `f(outer[i])` with i the parallel loop
             * variable hands over this iteration's own element. */
            if (root && !name_is_local(ctx, root) && !is_own_element(ctx, n)) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "cannot pass outer variable '%s' to a 'var' parameter in parallel "
                         "for body; use mutex for shared state (E0208)",
                         root);
                emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, n->span, msg);
            }
            break;
        }
        default:
            break;
    }
    return true;
}

static void check_expr_for_mutation(ConcurrencyCtx *ctx, Iron_Node *n) {
    if (!n) return;
    Iron_Visitor v = { .ctx = ctx, .visit_node = par_expr_visit, .post_visit = NULL };
    iron_ast_walk(n, &v);
}

static void check_body_stmts(ConcurrencyCtx *ctx, Iron_Node **stmts, int count);

static void check_stmt_for_mutation(ConcurrencyCtx *ctx, Iron_Node *node) {
    if (!node) return;
    switch ((int)(node->kind)) {
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)node;
            if (!as->target) break;

            /* Extract root variable name from the assignment target.
             * Handles bare identifiers, field access chains (obj.field),
             * and index expressions (arr[i]). */
            const char *name = expr_ident_name(as->target);
            if (!name) break;  /* Non-identifier-rooted target; skip */

            check_expr_for_mutation(ctx, as->value);
            /* If the target root is NOT in our local set, it's an outer variable.
             * `outer[i] = v` with i the parallel loop variable writes this
             * iteration's own element and is allowed. */
            if (!name_is_local(ctx, name) && !is_own_element(ctx, as->target)) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "cannot mutate outer variable '%s' in parallel for body; "
                         "use mutex for shared state (E0208)",
                         name);
                emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, as->span, msg);
            }
            break;
        }
        case IRON_NODE_BLOCK: {
            /* Bindings declared in the block are local to it (an `if` or
             * loop body inside the parallel body declares them too); they
             * go out of scope at its end. */
            Iron_Block *blk = (Iron_Block *)node;
            int saved = (int)arrlen(ctx->local_names);
            check_body_stmts(ctx, blk->stmts, blk->stmt_count);
            arrsetlen(ctx->local_names, saved);
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            check_expr_for_mutation(ctx, ms->subject);
            for (int i = 0; i < ms->case_count; i++)
                if (ms->cases[i] && ms->cases[i]->kind == IRON_NODE_MATCH_CASE)
                    check_stmt_for_mutation(ctx, ((Iron_MatchCase *)ms->cases[i])->body);
            if (ms->else_body) check_stmt_for_mutation(ctx, ms->else_body);
            break;
        }
        case IRON_NODE_IN_ARENA:
            check_stmt_for_mutation(ctx, ((Iron_InArenaBlock *)node)->body);
            break;
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            check_expr_for_mutation(ctx, is->condition);
            if (is->body) check_stmt_for_mutation(ctx, is->body);
            for (int i = 0; i < is->elif_count; i++) {
                check_expr_for_mutation(ctx, is->elif_conds[i]);
                check_stmt_for_mutation(ctx, is->elif_bodies[i]);
            }
            if (is->else_body) check_stmt_for_mutation(ctx, is->else_body);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            check_expr_for_mutation(ctx, ws->condition);
            if (ws->body) check_stmt_for_mutation(ctx, ws->body);
            break;
        }
        /* What a `defer` runs at the end of the iteration is part of it. */
        case IRON_NODE_DEFER:
            check_stmt_for_mutation(ctx, ((Iron_DeferStmt *)node)->expr);
            break;
        /* Sequential nested for loops within a parallel body:
         * still check their bodies for outer mutations. */
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            check_expr_for_mutation(ctx, fs->iterable);
            /* A nested parallel for is checked on its own, against the
             * bindings of this iteration too (walk_nested_in_parallel_body). */
            if (fs->is_parallel) break;
            /* Record the nested loop variable as local */
            int saved = (int)arrlen(ctx->local_names);
            if (fs->var_name) arrpush(ctx->local_names, fs->var_name);
            if (fs->var_name2) arrpush(ctx->local_names, fs->var_name2);
            if (fs->body) check_stmt_for_mutation(ctx, fs->body);
            arrsetlen(ctx->local_names, saved);
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            check_expr_for_mutation(ctx, vd->init);
            if (vd->name) arrpush(ctx->local_names, vd->name);
            for (int bi = 0; bi < vd->binding_count; bi++)
                if (vd->binding_names && vd->binding_names[bi])
                    arrpush(ctx->local_names, vd->binding_names[bi]);
            break;
        }
        case IRON_NODE_VAR_DECL:
            check_expr_for_mutation(ctx, ((Iron_VarDecl *)node)->init);
            if (((Iron_VarDecl *)node)->name)
                arrpush(ctx->local_names, ((Iron_VarDecl *)node)->name);
            break;
        case IRON_NODE_RETURN:
            check_expr_for_mutation(ctx, ((Iron_ReturnStmt *)node)->value);
            break;
        /* Expression statements: calls and method calls. */
        default:
            check_expr_for_mutation(ctx, node);
            break;
    }
}

static void check_body_stmts(ConcurrencyCtx *ctx, Iron_Node **stmts, int count) {
    for (int i = 0; i < count; i++) {
        check_stmt_for_mutation(ctx, stmts[i]);
    }
}

/* ── Walk the full function body looking for parallel-for statements ────────── */

static void walk_stmts(ConcurrencyCtx *ctx, Iron_Node **stmts, int count);
static void walk_stmt(ConcurrencyCtx *ctx, Iron_Node *node);

/* After mutation checking in parallel-for bodies, also walk for nested
 * spawn/parallel-for blocks that need their own analysis. */
static void walk_nested_in_parallel_body(ConcurrencyCtx *ctx, Iron_Node *node) {
    if (!node) return;
    switch ((int)(node->kind)) {
        case IRON_NODE_BLOCK: {
            Iron_Block *blk = (Iron_Block *)node;
            for (int i = 0; i < blk->stmt_count; i++)
                walk_nested_in_parallel_body(ctx, blk->stmts[i]);
            break;
        }
        case IRON_NODE_SPAWN:
            /* Delegate to walk_stmt which handles spawn capture analysis */
            walk_stmt(ctx, node);
            break;
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            if (is->body) walk_nested_in_parallel_body(ctx, is->body);
            for (int i = 0; i < is->elif_count; i++)
                walk_nested_in_parallel_body(ctx, is->elif_bodies[i]);
            if (is->else_body) walk_nested_in_parallel_body(ctx, is->else_body);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            if (fs->is_parallel) {
                /* its own analysis: this iteration's bindings are outer */
                walk_stmt(ctx, node);
                break;
            }
            if (fs->body) walk_nested_in_parallel_body(ctx, fs->body);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            if (ws->body) walk_nested_in_parallel_body(ctx, ws->body);
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            for (int i = 0; i < ms->case_count; i++)
                if (ms->cases[i] && ms->cases[i]->kind == IRON_NODE_MATCH_CASE)
                    walk_nested_in_parallel_body(ctx, ((Iron_MatchCase *)ms->cases[i])->body);
            if (ms->else_body) walk_nested_in_parallel_body(ctx, ms->else_body);
            break;
        }
        case IRON_NODE_IN_ARENA:
            walk_nested_in_parallel_body(ctx, ((Iron_InArenaBlock *)node)->body);
            break;
        /* -Wswitch-enum opt-out: only descends into nested control flow that
         * could legitimately contain a spawn / parallel-for. */
        default:
            break;
    }
}

static void walk_stmt(ConcurrencyCtx *ctx, Iron_Node *node) {
    if (!node) return;
    /* HARD-05: cancel poll at recursive statement walker entry. */
    if (iron_cancel_requested(ctx->cancel_flag)) return;
    switch ((int)(node->kind)) {
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            if (fs->is_parallel && fs->body) {
                /* Enter parallel analysis */
                bool prev_in_parallel = ctx->in_parallel;
                ctx->in_parallel = true;

                /* Save local names count so we can restore after this for-stmt */
                int saved_count = arrlen(ctx->local_names);
                /* What is local so far (an enclosing parallel body's
                 * bindings) is outer to this body. */
                int prev_floor = ctx->local_floor;
                ctx->local_floor = saved_count;

                /* The loop variable itself is local */
                if (fs->var_name) {
                    arrpush(ctx->local_names, fs->var_name);
                }
                const char *prev_loop_var = ctx->par_loop_var;
                ctx->par_loop_var = fs->var_name;
                bool prev_locked = ctx->turns_locked;
                ctx->turns_locked = iron_parallel_for_one_turn_at_a_time(node);

                /* Collect all val/var decls inside the body as local */
                if (fs->body->kind == IRON_NODE_BLOCK) {
                    Iron_Block *body = (Iron_Block *)fs->body;
                    collect_local_names(ctx, body->stmts, body->stmt_count);
                }

                /* Check assignments in the body */
                check_stmt_for_mutation(ctx, fs->body);

                /* Walk nested spawn/parallel-for blocks inside the body */
                walk_nested_in_parallel_body(ctx, fs->body);

                /* Restore local names to pre-parallel-for state */
                arrsetlen(ctx->local_names, saved_count);
                ctx->local_floor = prev_floor;
                ctx->in_parallel = prev_in_parallel;
                ctx->par_loop_var = prev_loop_var;
                ctx->turns_locked = prev_locked;
            } else {
                /* Sequential for: walk body recursively for nested parallel fors */
                if (fs->body) walk_stmt(ctx, fs->body);
            }
            break;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *blk = (Iron_Block *)node;
            walk_stmts(ctx, blk->stmts, blk->stmt_count);
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            if (is->body) walk_stmt(ctx, is->body);
            for (int i = 0; i < is->elif_count; i++) {
                walk_stmt(ctx, is->elif_bodies[i]);
            }
            if (is->else_body) walk_stmt(ctx, is->else_body);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            if (ws->body) walk_stmt(ctx, ws->body);
            break;
        }
        /* A parallel for in a match arm or an `in a { }` body was never
         * checked (a racy write there compiled). */
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            for (int i = 0; i < ms->case_count; i++)
                if (ms->cases[i] && ms->cases[i]->kind == IRON_NODE_MATCH_CASE)
                    walk_stmt(ctx, ((Iron_MatchCase *)ms->cases[i])->body);
            if (ms->else_body) walk_stmt(ctx, ms->else_body);
            break;
        }
        case IRON_NODE_IN_ARENA:
            walk_stmt(ctx, ((Iron_InArenaBlock *)node)->body);
            break;
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)node;
            if (!ss->body) break;

            /* Save state */
            bool prev_in_spawn = ctx->in_spawn;
            int saved_local_count  = arrlen(ctx->local_names);
            int saved_write_count  = arrlen(ctx->spawn_writes);
            int saved_read_count   = arrlen(ctx->spawn_reads);
            int saved_mutable_read_count = arrlen(ctx->spawn_mutable_reads);

            ctx->in_spawn = true;

            /* Collect local names from spawn body block first */
            if (ss->body->kind == IRON_NODE_BLOCK) {
                Iron_Block *body = (Iron_Block *)ss->body;
                collect_local_names(ctx, body->stmts, body->stmt_count);
            }

            /* Walk spawn body to collect outer refs */
            collect_spawn_refs(ctx, ss->body);

            /* Emit warnings for each outer write */
            int cur_writes = ctx->race_is_error ? saved_write_count : arrlen(ctx->spawn_writes);
            for (int w = saved_write_count; w < cur_writes; w++) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "spawn block '%s' mutates outer variable '%s'; "
                         "potential data race",
                         ss->name ? ss->name : "<anonymous>",
                         ctx->spawn_writes[w]);
                emit_warn(ctx, IRON_WARN_SPAWN_DATA_RACE, ss->span, msg);
            }

            /* A task that only reads a mutable outer binding can still race:
             * the parent continues immediately after spawn and may resize or
             * overwrite it before await. Warn at capture time, just as for a
             * write capture. Skip names already reported as task writes. */
            for (int r = saved_mutable_read_count;
                 !ctx->race_is_error && r < arrlen(ctx->spawn_mutable_reads); r++) {
                const char *name = ctx->spawn_mutable_reads[r];
                if (name_in_range(ctx->spawn_writes, saved_write_count, name))
                    continue;
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "spawn block '%s' reads mutable outer variable '%s'; "
                         "the parent may mutate it concurrently",
                         ss->name ? ss->name : "<anonymous>", name);
                emit_warn(ctx, IRON_WARN_SPAWN_DATA_RACE, ss->span, msg);
            }

            /* Restore state */
            arrsetlen(ctx->local_names,  saved_local_count);
            arrsetlen(ctx->spawn_writes, saved_write_count);
            arrsetlen(ctx->spawn_reads,  saved_read_count);
            arrsetlen(ctx->spawn_mutable_reads, saved_mutable_read_count);
            ctx->in_spawn = prev_in_spawn;
            break;
        }
        /* `val h = spawn(...) { }`: the spawn is the initializer. Without
         * this the commonest form of spawn was never checked (no W0604). */
        case IRON_NODE_VAL_DECL: {
            Iron_Node *init = ((Iron_ValDecl *)node)->init;
            if (init && init->kind == IRON_NODE_SPAWN) walk_stmt(ctx, init);
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_Node *init = ((Iron_VarDecl *)node)->init;
            if (init && init->kind == IRON_NODE_SPAWN) walk_stmt(ctx, init);
            break;
        }
        /* -Wswitch-enum opt-out: top-level walker only recurses into control
         * flow and spawn / parallel-for kinds. */
        default:
            break;
    }
}

static void walk_stmts(ConcurrencyCtx *ctx, Iron_Node **stmts, int count) {
    for (int i = 0; i < count; i++) {
        walk_stmt(ctx, stmts[i]);
    }
}

/* ── Per-function analysis ────────────────────────────────────────────────── */

/* ── Await-once analysis ────────────────────────────────────────────────────
 *
 * `await h` joins the task and frees its handle, so a handle can be awaited
 * once: a second await used a freed handle and hung forever. This walks
 * each function body tracking the handles that MAY already have been
 * awaited on the current path (branches are merged, loop bodies are
 * processed twice so a second iteration is seen, `return` ends a path, and
 * declaring a binding makes it a fresh handle) and reports an await of a
 * handle in that set. */

/* A handle is tracked as a place: a root binding followed by fields and
 * indices, written as a string. An index is one of
 *
 *     [#3]   an integer literal
 *     [$i]   the current value of the binding `i`
 *     [!i]   some value `i` had earlier and cannot have now: `i` has only
 *            been incremented since, or is the variable of a `range` loop
 *            in a later iteration
 *     [?]    unknown
 *
 * Two places overlap unless they differ in a field name, in two integer
 * literals, or in `[$i]` against `[!i]` of the same binding. So awaiting
 * `jobs[0]` and `jobs[1]`, or `jobs[i]` once per iteration, is accepted,
 * and anything not provably distinct is treated as the same handle. */
typedef struct {
    const char *place;
    Iron_Node  *site;
    bool        elsewhere;
    bool        certain;  /* consumed on every incoming path */
} AwaitOrigin;

typedef struct {
    AwaitOrigin *origins;
    bool         dead;    /* the path has returned */
} AwaitState;

typedef struct AwLoop {
    ptrdiff_t defer_base;
    AwaitState breaks, continues;
} AwLoop;

typedef struct { Iron_Node *key; AwaitOrigin value; } AwaitReported;

/* Length of the root name of a place. */
static size_t aw_root_len(const char *p) {
    size_t n = 0;
    while (p[n] && p[n] != '.' && p[n] != '[') n++;
    return n;
}

static bool aw_root_is(const char *p, const char *root) {
    size_t n = aw_root_len(p);
    return strlen(root) == n && strncmp(p, root, n) == 0;
}

/* Length of the component starting at p ('.' or '['), 0 at the end. */
static size_t aw_comp_len(const char *p) {
    if (!*p) return 0;
    size_t n = 1;
    if (p[0] == '[') {
        while (p[n] && p[n] != ']') n++;
        return p[n] ? n + 1 : n;
    }
    while (p[n] && p[n] != '.' && p[n] != '[') n++;
    return n;
}

static bool aw_overlap(const char *a, const char *b) {
    size_t ra = aw_root_len(a), rb = aw_root_len(b);
    if (ra != rb || strncmp(a, b, ra) != 0) return false;
    a += ra; b += rb;
    for (;;) {
        size_t la = aw_comp_len(a), lb = aw_comp_len(b);
        if (la == 0 || lb == 0) return true;      /* one contains the other */
        if (a[0] != b[0]) return true;            /* field against index: unknown */
        if (a[0] == '.') {
            if (la != lb || strncmp(a, b, la) != 0) return false;
        } else {
            char ka = a[1], kb = b[1];
            bool same_text = la == lb && strncmp(a + 2, b + 2, la - 2) == 0;
            if (ka == '#' && kb == '#' && !same_text) return false;
            if (((ka == '$' && kb == '!') || (ka == '!' && kb == '$')) && same_text)
                return false;
        }
        a += la; b += lb;
    }
}

static void aw_merge_sites(AwaitOrigin *dst, AwaitOrigin src) {
    dst->elsewhere |= src.elsewhere || dst->site != src.site;
}

static ptrdiff_t aw_find_place(const AwaitState *s, const char *place) {
    for (ptrdiff_t i = 0; i < arrlen(s->origins); i++)
        if (strcmp(s->origins[i].place, place) == 0) return i;
    return -1;
}

/* Forget every place rooted at the binding `root`. */
static void aw_remove(AwaitState *s, const char *root) {
    for (ptrdiff_t i = arrlen(s->origins) - 1; i >= 0; i--)
        if (aw_root_is(s->origins[i].place, root)) arrdelswap(s->origins, i);
}

/* One declaration may bind several names. Keep both components, including
 * the whole identifier, for roots, index variables and capture facts. */
static const char *aw_var_key(ConcurrencyCtx *ctx, const char *name, const void *decl) {
    if (!name || !decl) return name;
    char suffix[32 + 2 * sizeof(void *)];
    int n = snprintf(suffix, sizeof(suffix), "@%p", decl);
    size_t len = strlen(name);
    char *key = iron_arena_alloc(ctx->arena, len + (size_t)n + 1, 1);
    if (!key) return NULL;
    memcpy(key, name, len);
    memcpy(key + len, suffix, (size_t)n + 1);
    return key;
}

static const char *aw_root_key(ConcurrencyCtx *ctx, Iron_Node *place) {
    Iron_Ident *id = expr_root_ident(place);
    return id ? aw_var_key(ctx, id->name, id->resolved_sym ? id->resolved_sym->decl_node : NULL)
              : NULL;
}

/* Rewrite the indices that name the binding `var`: `[$var]` becomes
 * `[!var]` when `earlier` (its value moved on to one it has not had), and
 * both become `[?]` otherwise (its value is no longer known). */
static void aw_index_changed(ConcurrencyCtx *ctx, AwaitState *s, const char *var,
                             bool earlier) {
    if (!var) return;
    size_t var_len = strlen(var);
    for (ptrdiff_t i = 0; i < arrlen(s->origins); i++) {
        const char *p = s->origins[i].place;
        if (!strchr(p, '[')) continue;
        size_t len = strlen(p);
        char *out = (char *)iron_arena_alloc(ctx->arena, len + 1, 1);
        if (!out) continue;
        size_t o = 0;
        bool changed = false;
        const char *q = p;
        size_t rl = aw_root_len(q);
        memcpy(out, q, rl); o += rl; q += rl;
        for (size_t cl; (cl = aw_comp_len(q)) != 0; q += cl) {
            bool names_var = q[0] == '[' && (q[1] == '$' || q[1] == '!') && cl >= 3 &&
                             cl - 3 == var_len && memcmp(q + 2, var, var_len) == 0;
            if (!names_var) { memcpy(out + o, q, cl); o += cl; continue; }
            if (earlier) {
                if (q[1] == '$') changed = true;
                memcpy(out + o, q, cl);
                out[o + 1] = '!';
                o += cl;
            } else {
                changed = true;
                out[o++] = '['; out[o++] = '?'; out[o++] = ']';
            }
        }
        out[o] = '\0';
        if (changed) s->origins[i].place = out;
    }
}

static AwaitState aw_copy(const AwaitState *s) {
    AwaitState c = { NULL, s->dead };
    for (ptrdiff_t i = 0; i < arrlen(s->origins); i++) arrput(c.origins, s->origins[i]);
    return c;
}

/* dst := dst joined with src (a dead path contributes nothing). */
static void aw_join(AwaitState *dst, const AwaitState *src) {
    if (src->dead) return;
    if (dst->dead) {
        arrfree(dst->origins);
        *dst = aw_copy(src);
        return;
    }
    for (ptrdiff_t i = 0; i < arrlen(dst->origins); i++) {
        AwaitOrigin *old = &dst->origins[i];
        ptrdiff_t j = aw_find_place(src, old->place);
        old->certain &= j >= 0 && src->origins[j].certain;
    }
    for (ptrdiff_t i = 0; i < arrlen(src->origins); i++) {
        AwaitOrigin other = src->origins[i];
        ptrdiff_t j = aw_find_place(dst, other.place);
        if (j >= 0) {
            aw_merge_sites(&dst->origins[j], other);
        } else {
            other.certain = false;
            arrput(dst->origins, other);
        }
    }
}

static void aw_stmt(ConcurrencyCtx *ctx, Iron_Node *n, AwaitState *s,
                    AwaitReported **reported);

/* A parameter or a binding declared in a function body: only this body
 * changes it (a global may be changed by any call). */
static bool aw_is_local(const Iron_Symbol *sym) {
    if (!sym) return false;
    if (sym->sym_kind == IRON_SYM_PARAM) return true;
    if (sym->sym_kind != IRON_SYM_VARIABLE || !sym->decl_node) return false;
    switch ((int)sym->decl_node->kind) {
        case IRON_NODE_VAL_DECL: return !((Iron_ValDecl *)sym->decl_node)->is_global;
        case IRON_NODE_VAR_DECL: return !((Iron_VarDecl *)sym->decl_node)->is_global;
        case IRON_NODE_FOR:      return true;
        default:                 return false;
    }
}

/* Append the path without truncating field names or index bindings. */
static void aw_place_text(ConcurrencyCtx *ctx, Iron_Node *n, Iron_StrBuf *buf, bool shared) {
    if (n->kind == IRON_NODE_IDENT) {
        const char *key = aw_root_key(ctx, n);
        iron_strbuf_append(buf, key, strlen(key));
        return;
    }
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        Iron_FieldAccess *fa = (Iron_FieldAccess *)n;
        aw_place_text(ctx, fa->object, buf, shared);
        iron_strbuf_append_char(buf, '.');
        if (fa->field) iron_strbuf_append(buf, fa->field, strlen(fa->field));
        return;
    }
    Iron_IndexExpr *ix = (Iron_IndexExpr *)n;
    aw_place_text(ctx, ix->object, buf, shared);
    Iron_Node *index = ix->index;
    const char *value = NULL;
    char kind = '?';
    if (!shared && index && index->kind == IRON_NODE_INT_LIT) {
        const char *d = ((Iron_IntLit *)index)->value;
        if (d && *d && d[strspn(d, "0123456789")] == '\0') {
            while (*d == '0' && d[1]) d++;
            kind = '#';
            value = d;
        }
    } else if (!shared && index && index->kind == IRON_NODE_IDENT &&
               aw_is_local(((Iron_Ident *)index)->resolved_sym)) {
        value = aw_root_key(ctx, index);
        for (ptrdiff_t k = 0; value && k < arrlen(ctx->aw_unstable); k++)
            if (strcmp(ctx->aw_unstable[k], value) == 0) value = NULL;
        if (value) kind = '$';
    }
    iron_strbuf_append_char(buf, '[');
    iron_strbuf_append_char(buf, kind);
    if (value) iron_strbuf_append(buf, value, strlen(value));
    iron_strbuf_append_char(buf, ']');
}

/* Who else can reorder the list an awaited element sits in. */
enum {
    AW_OWNER_SELF,     /* a local of this body that nothing else reaches */
    AW_OWNER_CALLER,   /* a parameter or a loop variable: any call may */
    AW_OWNER_OTHER     /* a global, or reached through a handle or a
                        * pointer: anything may, at any time */
};

static int aw_place_owner(ConcurrencyCtx *ctx, Iron_Node *place) {
    int own = AW_OWNER_SELF;
    Iron_Node *n = place;
    for (;;) {
        Iron_Node *inner = NULL;
        if (n->kind == IRON_NODE_FIELD_ACCESS) inner = ((Iron_FieldAccess *)n)->object;
        else if (n->kind == IRON_NODE_INDEX) inner = ((Iron_IndexExpr *)n)->object;
        else break;
        if (!inner) return AW_OWNER_OTHER;
        /* What holds the element must be a plain value all the way down:
         * through an `rc` handle, a pointer or an interface the same list
         * is reachable under another name. */
        Iron_Type *ty = ((Iron_ExprNode *)inner)->resolved_type;
        if (!ty) return AW_OWNER_OTHER;
        switch ((int)ty->kind) {
            case IRON_TYPE_OBJECT:
            case IRON_TYPE_ARRAY:
            case IRON_TYPE_TUPLE:
                break;
            default:
                return AW_OWNER_OTHER;
        }
        n = inner;
    }
    if (n->kind != IRON_NODE_IDENT) return AW_OWNER_OTHER;
    Iron_Ident *id = (Iron_Ident *)n;
    Iron_Symbol *sym = id->resolved_sym;
    if (!id->name || !aw_is_local(sym)) return AW_OWNER_OTHER;
    const char *root = aw_root_key(ctx, n);
    for (ptrdiff_t k = 0; k < arrlen(ctx->aw_shared); k++)
        if (strcmp(ctx->aw_shared[k], root) == 0) return AW_OWNER_OTHER;
    if (sym->sym_kind == IRON_SYM_PARAM ||
        (sym->decl_node && sym->decl_node->kind == IRON_NODE_FOR))
        own = AW_OWNER_CALLER;
    return own;
}

static void aw_consume(ConcurrencyCtx *ctx, Iron_Node *handle, Iron_Node *n,
                       AwaitState *s, AwaitReported **reported) {
    const char *h = expr_ident_name(handle);
    if (!h) return;
    int own = aw_place_owner(ctx, handle);
    Iron_StrBuf buf = iron_strbuf_create(64);
    aw_place_text(ctx, handle, &buf, own == AW_OWNER_OTHER);
    const char *place = iron_arena_strdup(ctx->arena, iron_strbuf_get(&buf), buf.len);
    iron_strbuf_free(&buf);
    if (own == AW_OWNER_CALLER && place && strchr(place, '[')) {
        const char *root = aw_root_key(ctx, handle);
        bool seen = false;
        for (ptrdiff_t k = 0; k < arrlen(ctx->aw_call_roots); k++)
            if (strcmp(ctx->aw_call_roots[k], root) == 0) seen = true;
        if (!seen) arrput(ctx->aw_call_roots, root);
    }
    if (!place) return;
    AwaitOrigin prior = {0};
    for (ptrdiff_t i = 0; i < arrlen(s->origins); i++) {
        AwaitOrigin old = s->origins[i];
        if (!aw_overlap(old.place, place)) continue;
        if (prior.site) aw_merge_sites(&prior, old);
        else prior = old;
    }
    if (prior.site) {
        ptrdiff_t i = hmgeti(*reported, n);
        if (i < 0) hmput(*reported, n, prior);
        else aw_merge_sites(&(*reported)[i].value, prior);
    }

    AwaitOrigin now = { .place = place, .site = n, .certain = true };
    ptrdiff_t i = aw_find_place(s, place);
    if (i < 0) {
        arrput(s->origins, now);
    } else {
        AwaitOrigin *old = &s->origins[i];
        /* A refused use cannot be the first consumption of the same
         * handle. Unknown indices can still denote different handles. */
        if (!old->certain || strstr(place, "[?]")) aw_merge_sites(old, now);
        old->certain = true;
    }
}

/* The elements under the binding `root` may have been moved or replaced:
 * which index holds which handle is no longer known. */
static void aw_root_disturbed(ConcurrencyCtx *ctx, AwaitState *s, const char *root) {
    for (ptrdiff_t i = 0; i < arrlen(s->origins); i++) {
        const char *p = s->origins[i].place;
        if (!aw_root_is(p, root) || !strchr(p, '[')) continue;
        char *out = (char *)iron_arena_alloc(ctx->arena, strlen(p) + 1, 1);
        if (!out) continue;
        size_t o = aw_root_len(p);
        memcpy(out, p, o);
        const char *q = p + o;
        for (size_t cl; (cl = aw_comp_len(q)) != 0; q += cl) {
            if (q[0] == '[') { memcpy(out + o, "[?]", 3); o += 3; }
            else { memcpy(out + o, q, cl); o += cl; }
        }
        out[o] = '\0';
        s->origins[i].place = out;
    }
}

/* A value handed to a call, or the receiver of a method, may be changed by
 * it: an index that names the binding is no longer known, and neither is
 * the position of the handles under it. */
static void aw_arg_may_change(ConcurrencyCtx *ctx, Iron_Node *arg, AwaitState *s) {
    if (!arg) return;
    if (arg->kind == IRON_NODE_IDENT && ((Iron_Ident *)arg)->integer_value_arg) return;
    if (arg->kind == IRON_NODE_UNARY && ((Iron_UnaryExpr *)arg)->op == IRON_OP_IMPLICIT_ADDRESS)
        arg = ((Iron_UnaryExpr *)arg)->operand;
    const char *root = aw_root_key(ctx, arg);
    if (!root) return;
    aw_root_disturbed(ctx, s, root);
    if (arg->kind == IRON_NODE_IDENT) aw_index_changed(ctx, s, root, false);
}

/* Code this body does not see runs: a list that belongs to the caller may
 * have been reordered. */
static void aw_foreign_code_ran(ConcurrencyCtx *ctx, AwaitState *s) {
    for (ptrdiff_t k = 0; k < arrlen(ctx->aw_call_roots); k++)
        aw_root_disturbed(ctx, s, ctx->aw_call_roots[k]);
}

/* The awaits and takes written in a lambda. */
typedef struct {
    Iron_Visitor base;
    Iron_Node  **found;   /* the AWAIT and take() nodes (stb_ds) */
    Iron_Node  **decls;   /* the bindings declared in it (stb_ds) */
} AwLambdaScan;

static bool aw_lambda_visit(Iron_Visitor *v, Iron_Node *node) {
    AwLambdaScan *sc = (AwLambdaScan *)v;
    if (node->kind == IRON_NODE_SPAWN) return false;   /* a task of its own */
    if (node->kind == IRON_NODE_VAL_DECL || node->kind == IRON_NODE_VAR_DECL ||
        node->kind == IRON_NODE_PARAM)
        arrput(sc->decls, node);
    if (node->kind == IRON_NODE_AWAIT ||
        (node->kind == IRON_NODE_METHOD_CALL && ((Iron_MethodCallExpr *)node)->is_task_take))
        arrput(sc->found, node);
    return true;
}

static void aw_run_defers(ConcurrencyCtx *ctx, ptrdiff_t base, AwaitState *s,
                          AwaitReported **reported);
static void aw_expr(ConcurrencyCtx *ctx, Iron_Node *n, AwaitState *s,
                    AwaitReported **reported) {
    if (!n || s->dead) return;
    switch ((int)n->kind) {
        case IRON_NODE_LAMBDA: {
            /* The lambda may run at any time from here on, once or more:
             * a handle it awaits or takes may be gone from now on, and one
             * gone already is gone when it runs. */
            AwLambdaScan sc;
            memset(&sc, 0, sizeof(sc));
            sc.base.visit_node = aw_lambda_visit;
            iron_ast_walk(n, &sc.base);
            for (ptrdiff_t i = 0; i < arrlen(sc.found); i++) {
                Iron_Node *x = sc.found[i];
                Iron_Node *h = x->kind == IRON_NODE_AWAIT ? ((Iron_AwaitExpr *)x)->handle
                                                          : ((Iron_MethodCallExpr *)x)->object;
                /* A handle of the lambda's own is its own to follow. */
                Iron_Ident *root = expr_root_ident(h);
                const Iron_Node *d = root && root->resolved_sym ? root->resolved_sym->decl_node : NULL;
                bool own = !d;
                for (ptrdiff_t j = 0; !own && j < arrlen(sc.decls); j++) own = sc.decls[j] == d;
                if (!own) aw_consume(ctx, h, x, s, reported);
            }
            arrfree(sc.found);
            arrfree(sc.decls);
            break;
        }
        case IRON_NODE_AWAIT: {
            Iron_AwaitExpr *ae = (Iron_AwaitExpr *)n;
            aw_expr(ctx, ae->handle, s, reported);
            aw_consume(ctx, ae->handle, n, s, reported);
            break;
        }
        case IRON_NODE_BINARY:
            aw_expr(ctx, ((Iron_BinaryExpr *)n)->left, s, reported);
            aw_expr(ctx, ((Iron_BinaryExpr *)n)->right, s, reported);
            break;
        case IRON_NODE_UNARY:
            aw_expr(ctx, ((Iron_UnaryExpr *)n)->operand, s, reported);
            /* `try x` may return here: the deferred bodies run on that
             * path with the handles as they are now. */
            if ((int)((Iron_UnaryExpr *)n)->op == IRON_TOK_TRY && !s->dead) {
                AwaitState left = aw_copy(s);
                aw_run_defers(ctx, 0, &left, reported);
                arrfree(left.origins);
            }
            break;
        case IRON_NODE_CALL: {
            Iron_CallExpr *c = (Iron_CallExpr *)n;
            for (int i = 0; i < c->arg_count; i++) aw_expr(ctx, c->args[i], s, reported);
            for (int i = 0; i < c->arg_count; i++) aw_arg_may_change(ctx, c->args[i], s);
            aw_foreign_code_ran(ctx, s);
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            aw_expr(ctx, mc->object, s, reported);
            if (mc->is_task_take) aw_consume(ctx, mc->object, n, s, reported);
            for (int i = 0; i < mc->arg_count; i++) aw_expr(ctx, mc->args[i], s, reported);
            for (int i = 0; i < mc->arg_count; i++) aw_arg_may_change(ctx, mc->args[i], s);
            /* A user method may rearrange caller-owned lists even when its
             * receiver is read-only and its name is len or is_empty. */
            Iron_Type *recv = mc->object ? ((Iron_ExprNode *)mc->object)->resolved_type : NULL;
            bool builtin_len = mc->is_builtin_len || mc->intrinsic == IRON_INTR_VIEW_LEN ||
                               mc->intrinsic == IRON_INTR_SB_LEN ||
                               (recv && recv->kind == IRON_TYPE_STRING && mc->method &&
                                strcmp(mc->method, "len") == 0);
            if (!mc->is_task_take && !builtin_len) {
                aw_arg_may_change(ctx, mc->object, s);
                aw_foreign_code_ran(ctx, s);
            }
            break;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *is_ = (Iron_InterpString *)n;
            for (int i = 0; i < is_->part_count; i++) aw_expr(ctx, is_->parts[i], s, reported);
            aw_foreign_code_ran(ctx, s);   /* a `to_string` method */
            break;
        }
        case IRON_NODE_FIELD_ACCESS: aw_expr(ctx, ((Iron_FieldAccess *)n)->object, s, reported); break;
        case IRON_NODE_INDEX:
            aw_expr(ctx, ((Iron_IndexExpr *)n)->object, s, reported);
            aw_expr(ctx, ((Iron_IndexExpr *)n)->index, s, reported);
            break;
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *ct = (Iron_ConstructExpr *)n;
            for (int i = 0; i < ct->arg_count; i++) aw_expr(ctx, ct->args[i], s, reported);
            aw_foreign_code_ran(ctx, s);   /* an `init` block */
            break;
        }
        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *al = (Iron_ArrayLit *)n;
            for (int i = 0; i < al->element_count; i++) aw_expr(ctx, al->elements[i], s, reported);
            break;
        }
        /* -Wswitch-enum opt-out: lambdas run later (not on this path);
         * leaves contain no await. */
        default:
            break;
    }
}

static void aw_block(ConcurrencyCtx *ctx, Iron_Node *n, AwaitState *s,
                     AwaitReported **reported) {
    aw_stmt(ctx, n, s, reported);
}

/* A literal from 1 to 16. */
static bool aw_small_step(Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_INT_LIT) return false;
    const char *v = ((Iron_IntLit *)n)->value;
    if (!v || !*v) return false;
    long step = 0;
    for (const char *c = v; *c; c++) {
        if (*c < '0' || *c > '9') return false;
        step = step * 10 + (*c - '0');
        if (step > 16) return false;
    }
    return step >= 1;
}

/* `i += 1` or `i = i + 1`: `i` takes a value it has not had since it was
 * last set any other way. That holds only while the addition cannot wrap
 * around, so the variable must be 64 bits wide and the step a literal from
 * 1 to 16: coming back to an earlier value then takes 2^60 additions. */
static bool aw_is_increment(Iron_AssignStmt *as) {
    Iron_Ident *t = (Iron_Ident *)as->target;
    Iron_Type *ty = t->resolved_type;
    if (!ty && t->resolved_sym) ty = t->resolved_sym->type;
    if (!ty || !t->resolved_sym) return false;
    switch ((int)ty->kind) {
        case IRON_TYPE_INT: case IRON_TYPE_INT64:
        case IRON_TYPE_UINT: case IRON_TYPE_UINT64:
            break;
        default:
            return false;
    }
    if (as->op == IRON_TOK_PLUS_ASSIGN) return aw_small_step(as->value);
    if (as->op != IRON_TOK_ASSIGN || !as->value || as->value->kind != IRON_NODE_BINARY)
        return false;
    Iron_BinaryExpr *b = (Iron_BinaryExpr *)as->value;
    if (b->op != IRON_TOK_PLUS) return false;
    Iron_Node *var = b->left, *lit = b->right;
    if (var && var->kind == IRON_NODE_INT_LIT) { var = b->right; lit = b->left; }
    return var && var->kind == IRON_NODE_IDENT &&
           ((Iron_Ident *)var)->resolved_sym == t->resolved_sym && aw_small_step(lit);
}

/* `for i in range(...)`: the variable has a different value in each
 * iteration. */
static bool aw_is_range_loop(Iron_ForStmt *fs) {
    if (!fs || fs->var_name2 || !fs->iterable || fs->iterable->kind != IRON_NODE_CALL)
        return false;
    Iron_CallExpr *c = (Iron_CallExpr *)fs->iterable;
    if (!c->callee || c->callee->kind != IRON_NODE_IDENT) return false;
    Iron_Ident *id = (Iron_Ident *)c->callee;
    /* The built-in, which has no declaration: not a binding named range. */
    return id->name && strcmp(id->name, "range") == 0 &&
           id->resolved_sym && !id->resolved_sym->decl_node &&
           id->resolved_sym->sym_kind == IRON_SYM_FUNCTION &&
           (c->arg_count == 1 || c->arg_count == 2);
}

/* Does the loop with this body have a `break` or `continue` of its own
 * (not one of a loop nested in it, nor of a lambda)? */
typedef struct {
    Iron_Visitor base;
    int          nested;
    bool         found;
} AwJumpScan;

static bool aw_jump_visit(Iron_Visitor *v, Iron_Node *node) {
    AwJumpScan *sc = (AwJumpScan *)v;
    if (node->kind == IRON_NODE_WHILE || node->kind == IRON_NODE_FOR ||
        node->kind == IRON_NODE_LAMBDA || node->kind == IRON_NODE_SPAWN)
        sc->nested++;
    else if ((node->kind == IRON_NODE_BREAK || node->kind == IRON_NODE_CONTINUE) &&
             sc->nested == 0)
        sc->found = true;
    return true;
}

static void aw_jump_leave(Iron_Visitor *v, Iron_Node *node) {
    AwJumpScan *sc = (AwJumpScan *)v;
    if (node->kind == IRON_NODE_WHILE || node->kind == IRON_NODE_FOR ||
        node->kind == IRON_NODE_LAMBDA || node->kind == IRON_NODE_SPAWN)
        sc->nested--;
}

static bool aw_loop_jumps(Iron_Node *body) {
    if (!body) return false;
    AwJumpScan sc;
    memset(&sc, 0, sizeof(sc));
    sc.base.visit_node = aw_jump_visit;
    sc.base.post_visit = aw_jump_leave;
    iron_ast_walk(body, &sc.base);
    return sc.found;
}

/* Run just the registered bodies of the scopes being left. A cleanup has
 * its own nested defers and loops. Other paths still need the registrations. */
static void aw_run_defers(ConcurrencyCtx *ctx, ptrdiff_t base, AwaitState *s,
                          AwaitReported **reported) {
    ptrdiff_t count = arrlen(ctx->aw_defers);
    if (base == count || s->dead) return;
    Iron_Node **active = ctx->aw_defers;
    AwLoop *outer = ctx->aw_loop;
    ctx->aw_defers = NULL;
    ctx->aw_loop = NULL;
    for (ptrdiff_t i = count; i-- > base;) {
        aw_stmt(ctx, active[i], s, reported);
        /* A single-statement cleanup can itself register a defer. */
        aw_run_defers(ctx, 0, s, reported);
        if (ctx->aw_defers) arrsetlen(ctx->aw_defers, 0);
    }
    arrfree(ctx->aw_defers);
    ctx->aw_defers = active;
    ctx->aw_loop = outer;
}

/* Each iteration binds new values, even when a loop variable shadows an
 * already consumed handle. Its state never escapes into the enclosing block.
 * `later` marks the simulated second iteration: an index naming the
 * variable of a `range` loop then refers to an earlier value. */
static void aw_loop_body(ConcurrencyCtx *ctx, Iron_Node *loop, Iron_Node *body,
                         AwaitState *s, AwaitReported **reported, bool later) {
    Iron_ForStmt *fs = loop->kind == IRON_NODE_FOR ? (Iron_ForStmt *)loop : NULL;
    const char *names[] = {fs ? fs->var_name : NULL, fs ? fs->var_name2 : NULL};
    bool range = aw_is_range_loop(fs);
    for (int i = 0; i < 2; i++) {
        if (!names[i]) continue;
        aw_remove(s, aw_var_key(ctx, names[i], loop));
        aw_index_changed(ctx, s, aw_var_key(ctx, names[i], loop), later && range);
    }
    aw_block(ctx, body, s, reported);
    for (int i = 0; i < 2; i++) {
        if (!names[i]) continue;
        aw_remove(s, aw_var_key(ctx, names[i], loop));
    }
}

static void aw_stmt(ConcurrencyCtx *ctx, Iron_Node *n, AwaitState *s,
                    AwaitReported **reported) {
    if (!n || s->dead) return;
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: {
            Iron_Block *b = (Iron_Block *)n;
            ptrdiff_t base = arrlen(ctx->aw_defers);
            for (int i = 0; i < b->stmt_count && !s->dead; i++)
                aw_stmt(ctx, b->stmts[i], s, reported);
            aw_run_defers(ctx, base, s, reported);
            if (ctx->aw_defers) arrsetlen(ctx->aw_defers, base);
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)n;
            aw_expr(ctx, vd->init, s, reported);
            if (vd->name) {   /* a fresh binding */
                aw_remove(s, aw_var_key(ctx, vd->name, n));
                aw_index_changed(ctx, s, aw_var_key(ctx, vd->name, n), false);
            }
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)n;
            aw_expr(ctx, vd->init, s, reported);
            if (vd->name) {
                aw_remove(s, aw_var_key(ctx, vd->name, n));
                aw_index_changed(ctx, s, aw_var_key(ctx, vd->name, n), false);
            }
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *sp = (Iron_SpawnStmt *)n;
            if (sp->handle_name) {
                aw_remove(s, aw_var_key(ctx, sp->handle_name, n));
                aw_index_changed(ctx, s, aw_var_key(ctx, sp->handle_name, n), false);
            }
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            aw_expr(ctx, as->value, s, reported);
            const char *t = aw_root_key(ctx, as->target);
            if (t && as->target && as->target->kind == IRON_NODE_IDENT) {
                aw_remove(s, t);
                /* A `break` or `continue` of an enclosing loop may skip the
                 * increment, so there it proves nothing. */
                aw_index_changed(ctx, s, t,
                                 ctx->aw_no_incr == 0 && aw_is_increment(as));
            } else if (t) {
                aw_root_disturbed(ctx, s, t);
            }
            break;
        }
        case IRON_NODE_RETURN:
            aw_expr(ctx, ((Iron_ReturnStmt *)n)->value, s, reported);
            aw_run_defers(ctx, 0, s, reported);
            s->dead = true;
            break;
        case IRON_NODE_IF: {
            Iron_IfStmt *is_ = (Iron_IfStmt *)n;
            aw_expr(ctx, is_->condition, s, reported);
            AwaitState out = { NULL, true };
            AwaitState br = aw_copy(s);
            aw_block(ctx, is_->body, &br, reported);
            aw_join(&out, &br);
            arrfree(br.origins);
            for (int i = 0; i < is_->elif_count; i++) {
                AwaitState eb = aw_copy(s);
                aw_expr(ctx, is_->elif_conds[i], &eb, reported);
                aw_block(ctx, is_->elif_bodies[i], &eb, reported);
                aw_join(&out, &eb);
                arrfree(eb.origins);
            }
            AwaitState el = aw_copy(s);
            if (is_->else_body) aw_block(ctx, is_->else_body, &el, reported);
            aw_join(&out, &el);
            arrfree(el.origins);
            arrfree(s->origins);
            *s = out;
            break;
        }
        case IRON_NODE_IN_ARENA:
            aw_block(ctx, ((Iron_InArenaBlock *)n)->body, s, reported);
            break;
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *m = (Iron_MatchStmt *)n;
            aw_expr(ctx, m->subject, s, reported);
            AwaitState out = { NULL, true };
            for (int i = 0; i < m->case_count; i++) {
                Iron_Node *cn = m->cases[i];
                if (!cn || cn->kind != IRON_NODE_MATCH_CASE) continue;
                AwaitState cb = aw_copy(s);
                aw_block(ctx, ((Iron_MatchCase *)cn)->body, &cb, reported);
                aw_join(&out, &cb);
                arrfree(cb.origins);
            }
            AwaitState el = aw_copy(s);
            if (m->else_body) aw_block(ctx, m->else_body, &el, reported);
            aw_join(&out, &el);
            arrfree(el.origins);
            arrfree(s->origins);
            *s = out;
            break;
        }
        case IRON_NODE_WHILE:
        case IRON_NODE_FOR: {
            Iron_Node *body;
            if (n->kind == IRON_NODE_WHILE) {
                aw_expr(ctx, ((Iron_WhileStmt *)n)->condition, s, reported);
                body = ((Iron_WhileStmt *)n)->body;
            } else {
                aw_expr(ctx, ((Iron_ForStmt *)n)->iterable, s, reported);
                body = ((Iron_ForStmt *)n)->body;
            }
            /* The loop's own variables hide outer bindings of the same
             * name: an index that named one is not known inside. */
            if (n->kind == IRON_NODE_FOR) {
                Iron_ForStmt *fs = (Iron_ForStmt *)n;
                if (fs->var_name) aw_index_changed(ctx, s, aw_var_key(ctx, fs->var_name, n), false);
                if (fs->var_name2) aw_index_changed(ctx, s, aw_var_key(ctx, fs->var_name2, n), false);
            }
            AwLoop exits = { arrlen(ctx->aw_defers), { NULL, true }, { NULL, true } };
            AwLoop *outer = ctx->aw_loop;
            ctx->aw_loop = &exits;
            bool jumps = aw_loop_jumps(body);
            if (jumps) ctx->aw_no_incr++;
            /* Two passes: the second iteration sees handles the first
             * awaited. The loop may also run zero times. */
            AwaitState it = aw_copy(s);
            aw_loop_body(ctx, n, body, &it, reported, false);
            aw_join(&it, &exits.continues);
            arrfree(exits.continues.origins);
            exits.continues = (AwaitState){ NULL, true };
            AwaitState it2 = aw_copy(&it);
            if (!it.dead) {
                aw_join(&it2, s);
                aw_loop_body(ctx, n, body, &it2, reported, true);
            }
            aw_join(s, &it);
            aw_join(s, &it2);
            aw_join(s, &exits.breaks);
            aw_join(s, &exits.continues);
            arrfree(exits.breaks.origins);
            arrfree(exits.continues.origins);
            ctx->aw_loop = outer;
            if (jumps) ctx->aw_no_incr--;
            if (n->kind == IRON_NODE_FOR) {
                Iron_ForStmt *fs = (Iron_ForStmt *)n;
                if (fs->var_name) aw_index_changed(ctx, s, aw_var_key(ctx, fs->var_name, n), false);
                if (fs->var_name2) aw_index_changed(ctx, s, aw_var_key(ctx, fs->var_name2, n), false);
            }
            arrfree(it.origins);
            arrfree(it2.origins);
            break;
        }
        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE:
            if (ctx->aw_loop) {
                AwLoop *loop = ctx->aw_loop;
                aw_run_defers(ctx, loop->defer_base, s, reported);
                aw_join(n->kind == IRON_NODE_BREAK ? &loop->breaks : &loop->continues, s);
                s->dead = true;
            }
            break;
        case IRON_NODE_DEFER:
            arrput(ctx->aw_defers, ((Iron_DeferStmt *)n)->expr);
            break;
        default:
            /* Expression statements. */
            aw_expr(ctx, n, s, reported);
            break;
    }
}

typedef struct {
    Iron_Visitor    base;
    ConcurrencyCtx *ctx;
    int             closures;   /* lambdas, task bodies, parallel loops entered */
    int             defers;     /* defer statements entered */
} AwUnstableScan;

static bool aw_scan_is_closure(Iron_Node *node) {
    return node->kind == IRON_NODE_LAMBDA || node->kind == IRON_NODE_SPAWN ||
           (node->kind == IRON_NODE_FOR && ((Iron_ForStmt *)node)->is_parallel);
}

static bool aw_unstable_visit(Iron_Visitor *v, Iron_Node *node) {
    AwUnstableScan *sc = (AwUnstableScan *)v;
    ConcurrencyCtx *ctx = sc->ctx;
    if (aw_scan_is_closure(node)) sc->closures++;
    if (node->kind == IRON_NODE_DEFER) sc->defers++;
    /* Assigned where the walk does not follow the order of execution. */
    if ((sc->closures > 0 || sc->defers > 0) && node->kind == IRON_NODE_ASSIGN) {
        Iron_Node *t = ((Iron_AssignStmt *)node)->target;
        if (t && t->kind == IRON_NODE_IDENT && ((Iron_Ident *)t)->name)
            arrput(ctx->aw_unstable, aw_root_key(ctx, t));
    }
    if ((sc->closures > 0 || sc->defers > 0) && node->kind == IRON_NODE_IDENT &&
        ((Iron_Ident *)node)->integer_writeback_arg)
        arrput(ctx->aw_unstable, aw_root_key(ctx, node));
    /* Its address exists: something may write through it, or reorder the
     * list it holds, later. */
    Iron_Node *addr = NULL;
    if (node->kind == IRON_NODE_UNARY && ((Iron_UnaryExpr *)node)->op == IRON_OP_IMPLICIT_ADDRESS)
        addr = ((Iron_UnaryExpr *)node)->operand;
    const char *an = aw_root_key(ctx, addr);
    if (an) {
        arrput(ctx->aw_unstable, an);
        arrput(ctx->aw_shared, an);
    }
    /* A closure that mentions a list can reorder it when it runs. */
    if (sc->closures > 0 && node->kind == IRON_NODE_IDENT && ((Iron_Ident *)node)->name)
        arrput(ctx->aw_shared, aw_root_key(ctx, node));
    return true;
}

static void aw_unstable_leave(Iron_Visitor *v, Iron_Node *node) {
    AwUnstableScan *sc = (AwUnstableScan *)v;
    if (aw_scan_is_closure(node)) sc->closures--;
    if (node->kind == IRON_NODE_DEFER) sc->defers--;
}

static void check_await_once(ConcurrencyCtx *ctx, Iron_Node *body) {
    AwaitState s = { NULL, false };
    AwaitReported *reported = NULL;
    AwUnstableScan sc;
    memset(&sc, 0, sizeof(sc));
    sc.base.visit_node = aw_unstable_visit;
    sc.base.post_visit = aw_unstable_leave;
    sc.ctx = ctx;
    ctx->aw_unstable = NULL;
    ctx->aw_shared = NULL;
    ctx->aw_call_roots = NULL;
    ctx->aw_no_incr = 0;
    iron_ast_walk(body, &sc.base);
    aw_stmt(ctx, body, &s, &reported);
    arrfree(ctx->aw_defers);
    arrfree(ctx->aw_unstable);
    arrfree(ctx->aw_shared);
    arrfree(ctx->aw_call_roots);
    ctx->aw_unstable = NULL;
    ctx->aw_shared = NULL;
    ctx->aw_call_roots = NULL;
    arrfree(s.origins);
    /* Another visit through a loop or a defer may supply another origin. */
    for (ptrdiff_t i = 0; i < hmlen(reported); i++) {
        Iron_Node *use = reported[i].key;
        Iron_Node *handle = use->kind == IRON_NODE_AWAIT ? ((Iron_AwaitExpr *)use)->handle
                                                         : ((Iron_MethodCallExpr *)use)->object;
        AwaitOrigin prior = reported[i].value;
        char msg[256], related[96];
        snprintf(msg, sizeof(msg), "handle '%s' may already have been awaited or moved",
                 expr_ident_name(handle));
        snprintf(related, sizeof(related), "%s here%s",
                 prior.site->kind == IRON_NODE_AWAIT ? "awaited" : "moved by take()",
                 prior.elsewhere ? " or elsewhere" : "");
        iron_diag_emit_labeled(ctx->diags, ctx->arena, IRON_DIAG_ERROR, IRON_ERR_AWAIT_TWICE,
                               use->span, msg, NULL, prior.site->span, related, NULL,
                               "await a handle once; after take(), use the handle it was moved to");
    }
    hmfree(reported);
}

static void analyze_function(ConcurrencyCtx *ctx, Iron_Node *body_node) {
    if (!body_node || body_node->kind != IRON_NODE_BLOCK) return;
    Iron_Block *body = (Iron_Block *)body_node;
    walk_stmts(ctx, body->stmts, body->stmt_count);
    check_await_once(ctx, body_node);
}

/* ── Public API ───────────────────────────────────────────────────────────── */

typedef struct {
    const char *guard;
    int         named;      /* times the guard is named */
    int         used;       /* of them, as the receiver of get() or set() */
    bool        task;       /* the body starts a task */
} TurnGuard;

static bool turn_guard_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnGuard *g = (TurnGuard *)v->ctx;
    /* (a deferred statement runs as the turn ends: not followed) */
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_DEFER) g->task = true;
    if (n->kind == IRON_NODE_IDENT && ((Iron_Ident *)n)->name &&
        strcmp(((Iron_Ident *)n)->name, g->guard) == 0)
        g->named++;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
        if (mc->object && mc->object->kind == IRON_NODE_IDENT && mc->method &&
            ((Iron_Ident *)mc->object)->name &&
            strcmp(((Iron_Ident *)mc->object)->name, g->guard) == 0 &&
            (strcmp(mc->method, "get") == 0 || strcmp(mc->method, "set") == 0))
            g->used++;
    }
    return true;
}

bool iron_parallel_for_one_turn_at_a_time(const Iron_Node *loop) {
    if (!loop || loop->kind != IRON_NODE_FOR) return false;
    const Iron_ForStmt *fs = (const Iron_ForStmt *)loop;
    if (!fs->is_parallel || !fs->body || fs->body->kind != IRON_NODE_BLOCK) return false;
    const Iron_Block *body = (const Iron_Block *)fs->body;
    /* A loop over a list is a loop over its indices whose body first binds
     * the element (`val x = xs[i]`): the lock is taken after that. */
    int first = 0;
    const char *element = NULL;
    if (body->stmt_count > 0 && body->stmts[0] && body->stmts[0]->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *ed = (const Iron_ValDecl *)body->stmts[0];
        const Iron_Node *ix = ed->init && ed->init->kind == IRON_NODE_INDEX
                                  ? ((const Iron_IndexExpr *)ed->init)->index : NULL;
        if (ix && ix->kind == IRON_NODE_IDENT && fs->var_name && ((const Iron_Ident *)ix)->name &&
            strcmp(((const Iron_Ident *)ix)->name, fs->var_name) == 0) {
            element = ed->name;
            first = 1;
        }
    }
    if (body->stmt_count <= first || !body->stmts[first] ||
        body->stmts[first]->kind != IRON_NODE_VAL_DECL)
        return false;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)body->stmts[first];
    if (!vd->name || !vd->init || vd->init->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)vd->init;
    if (!mc->method || !mc->object || mc->object->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *lock = (const Iron_Ident *)mc->object;
    /* Nothing of the body is declared yet: the lock is the loop variable
     * (another lock in each turn) or a binding from outside the loop. */
    if (!lock->name || (fs->var_name && strcmp(lock->name, fs->var_name) == 0) ||
        (element && strcmp(lock->name, element) == 0))
        return false;
    const Iron_Node *d = lock->resolved_sym ? lock->resolved_sym->decl_node : NULL;
    if (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_PARAM)) return false;
    const Iron_Type *t = lock->resolved_type;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
    const char *tn = t->object.decl->name;
    if (!((strcmp(tn, "Mutex") == 0 && strcmp(mc->method, "lock") == 0) ||
          (strcmp(tn, "RWLock") == 0 && strcmp(mc->method, "write") == 0)))
        return false;
    TurnGuard g = { .guard = vd->name };
    Iron_Visitor v = { .ctx = &g, .visit_node = turn_guard_visit, .post_visit = NULL };
    for (int i = first + 1; i < body->stmt_count; i++)
        if (body->stmts[i]) iron_ast_walk(body->stmts[i], &v);
    return !g.task && g.named == g.used;
}

bool iron_parallel_for_writes_outer(Iron_Program *program, Iron_Node *loop,
                                    struct Iron_MethodIndex **methods, Iron_Arena *arena) {
    if (!program || !loop || loop->kind != IRON_NODE_FOR || !arena) return false;
    Iron_DiagList scratch = iron_diaglist_create();
    ConcurrencyCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.arena   = arena;
    ctx.diags   = &scratch;
    ctx.program = program;
    ctx.methods = methods ? *methods : NULL;
    walk_stmt(&ctx, loop);
    bool reported = false;
    for (int i = 0; !reported && i < scratch.count; i++)
        reported = scratch.items[i].code == IRON_ERR_PARALLEL_MUTATION;
    if (methods) *methods = ctx.methods;
    else if (ctx.methods) iron_method_index_free(ctx.methods);
    arrfree(ctx.local_names);
    arrfree(ctx.spawn_writes);
    arrfree(ctx.spawn_reads);
    arrfree(ctx.spawn_mutable_reads);
    iron_diaglist_free(&scratch);
    return reported;
}

void iron_concurrency_check(Iron_Program *program, Iron_Scope *global_scope,
                            Iron_Arena *arena, Iron_DiagList *diags,
                            const _Atomic bool *cancel_flag) {
    if (!program) return;
    /* HARD-05: pre-entry cancel check. */
    if (iron_cancel_requested(cancel_flag)) return;
    (void)global_scope;

    ConcurrencyCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.arena        = arena;
    ctx.diags        = diags;
    ctx.local_names  = NULL;
    ctx.in_parallel  = false;
    ctx.in_spawn     = false;
    ctx.spawn_writes = NULL;
    ctx.spawn_reads  = NULL;
    ctx.spawn_mutable_reads = NULL;
    ctx.cancel_flag  = cancel_flag;
    ctx.par_loop_var = NULL;
    ctx.program      = program;
    ctx.methods      = NULL;
    Iron_ObjectIndex *objects =
        iron_object_index_new(program->decls, program->decl_count + program->prelude_decl_count);

    for (int i = 0; i < program->decl_count; i++) {
        /* HARD-05: cancel poll inside top-level decl loop. */
        if (iron_cancel_requested(cancel_flag)) break;
        Iron_Node *decl = program->decls[i];
        if (!decl) continue;
        Iron_BorrowEnforcement enforcement = iron_borrow_enforcement(objects, decl);
        ctx.race_is_error = enforcement.mode != IRON_BORROW_OFF && !enforcement.vouched;
        switch ((int)(decl->kind)) {
            case IRON_NODE_FUNC_DECL: {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
                if (fd->body) analyze_function(&ctx, fd->body);
                break;
            }
            case IRON_NODE_METHOD_DECL: {
                Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
                if (md->body) analyze_function(&ctx, md->body);
                break;
            }
            /* -Wswitch-enum opt-out: concurrency analysis only runs on
             * function and method bodies. */
            default:
                break;
        }
    }

    arrfree(ctx.local_names);
    arrfree(ctx.spawn_writes);
    arrfree(ctx.spawn_reads);
    arrfree(ctx.spawn_mutable_reads);
    iron_method_index_free(ctx.methods);
    iron_object_index_free(objects);
}
