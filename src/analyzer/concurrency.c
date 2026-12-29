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

#include "analyzer/typecheck.h"
#include "hir/stdlib_origin.h"
#include "analyzer/concurrency.h"
#include "analyzer/check_reuse.h"
#include "analyzer/borrow_config.h"
#include "analyzer/intrinsics.h"
#include "analyzer/list_ownership.h"
#include "analyzer/method_index.h"
#include "analyzer/types.h"
#include "analyzer/borrow_builtins.h"
#include "vendor/stb_ds.h"
#include "lexer/lexer.h"
#include "util/strbuf.h"

#include <string.h>
#include <errno.h>
#include <stdlib.h>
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

    /* The declarations of the bindings local to the current parallel-for
     * body (a `val`, a `var`, the `for` of a loop variable). A write whose
     * root resolves to anything else is an outer mutation. A name does not
     * tell: an outer binding keeps its own until the body declares another
     * of that name, and a closure keeps it for good (#2306). */
    const Iron_Node **local_decls;   /* stb_ds dynamic array */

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
    /* That loop: the variable is told from a binding of the same name
     * declared inside the body by what the identifier resolves to. */
    const Iron_Node *par_loop;
    /* stb_ds: the own elements (`xs[i]`) the parallel loops being walked
     * write, of bindings declared outside them. Each loop checks the ones
     * written in its body, a nested parallel loop's included, against
     * every other use of the list (check_turn_elements). */
    Iron_Node   **own_writes;
    Iron_Program *program;

    /* local_decls below this index belong to the code around the innermost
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

    /* The function or method being walked, NULL for the value of a global;
     * and whether the loop being walked stands in a lambda, a task or a
     * `defer` of it (turn facts, #2305). */
    Iron_Node    *cur_decl;
    int           in_hidden;
    struct TurnFactsOf *turn_facts;   /* stb_ds hash map: declaration -> its facts */
    int           turn_fact_count;
    struct { Iron_Node *key; char value; } *turn_reported;  /* calls reported */

    /* Closures the turns run (#3790): what the local bindings of the
     * functions looked at are given after their declaration, and the
     * parameters whose closures the turns of a loop run. */
    struct ClosureValuesOf *closure_values;   /* stb_ds hash map: declaration -> values */
    struct { const Iron_Node *key; char value; } *closure_scanned;   /* functions in it */
    struct TurnParam *turn_params;            /* stb_ds */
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
        /* What a `get` lends is in its collection: a method that changes
         * it changes the collection (#1832). */
        case IRON_NODE_METHOD_CALL:
            return iron_ast_get_lends(node)
                       ? expr_root_ident(((Iron_MethodCallExpr *)node)->object) : NULL;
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

static bool decl_in_range(const Iron_Node **decls, int first, const Iron_Ident *id) {
    const Iron_Node *d = id && id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    if (!d) return false;
    for (int i = first; i < arrlen(decls); i++)
        if (decls[i] == d) return true;
    return false;
}

/* Whether what the identifier names is declared in the body being walked. */
static bool is_local(ConcurrencyCtx *ctx, const Iron_Ident *id) {
    return decl_in_range(ctx->local_decls, ctx->local_floor, id);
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

/* ── Collect the bindings a block declares ────────────────────────────────── */

/* The val/var declarations of a list of statements. The walk of a body adds
 * each one as it comes to it; this is for a task started in the body, which
 * is walked after that. */
static void collect_local_decls(ConcurrencyCtx *ctx,
                                 Iron_Node **stmts, int count) {
    for (int i = 0; i < count; i++) {
        Iron_Node *s = stmts[i];
        if (!s) continue;
        if (s->kind == IRON_NODE_VAL_DECL || s->kind == IRON_NODE_VAR_DECL) {
            arrpush(ctx->local_decls, s);
        } else if (s->kind == IRON_NODE_BLOCK) {
            Iron_Block *blk = (Iron_Block *)s;
            collect_local_decls(ctx, blk->stmts, blk->stmt_count);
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
            const Iron_Ident *tgt = expr_root_ident(as->target);
            if (tgt && tgt->name && !is_local(ctx, tgt)) {
                arrpush(ctx->spawn_writes, tgt->name);
            }
            /* The RHS may read outer variables -- recurse */
            collect_spawn_refs(ctx, as->value);
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            /* Register as local, then check init for reads. */
            arrpush(ctx->local_decls, node);
            collect_spawn_refs(ctx, vd->init);
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)node;
            /* Register as local, then check init for reads */
            arrpush(ctx->local_decls, node);
            collect_spawn_refs(ctx, vd->init);
            break;
        }
        case IRON_NODE_IDENT: {
            /* An identifier in expression context: potential outer read */
            const char *name = ((Iron_Ident *)node)->name;
            if (name && !is_local(ctx, (Iron_Ident *)node)) {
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
            arrpush(ctx->local_decls, node);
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
            const Iron_Ident *root = expr_root_ident(mc->object);
            bool on_type = mc->object && mc->object->kind == IRON_NODE_IDENT &&
                           ((Iron_Ident *)mc->object)->resolved_sym &&
                           ((Iron_Ident *)mc->object)->resolved_sym->sym_kind == IRON_SYM_TYPE;
            if (root && root->name && !on_type && !is_local(ctx, root) &&
                method_call_mutates(ctx, mc, false))
                arrpush(ctx->spawn_writes, root->name);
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

/* An element of a list in place: `xs[k]`, and `xs.get(k)` or
 * `xs.get_unchecked(k)` where the list lends the element (a value with an
 * interface value or a `nocopy` part in it, iron_ast_get_lends). */
static bool is_lent_item(const Iron_Node *n) { return iron_ast_lent_item_index(n) != NULL; }

/* `m.get(k)` of a map that lends its values: the value in place, as a
 * step to what lies in it. It is never a turn's own element, whatever the
 * key: `m.get(i)` is looked up in the table of every turn. A list in the
 * map has own elements like any other, `m.get(k)[i]` (#2575). */
static bool is_map_value(const Iron_Node *n) {
    return iron_ast_get_lends(n) && !is_lent_item(n) && ((const Iron_MethodCallExpr *)n)->arg_count == 1;
}

static bool is_item(const Iron_Node *n) {
    return n && (n->kind == IRON_NODE_INDEX || is_lent_item(n));
}

static Iron_Node *item_index(const Iron_Node *n) {
    return n->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)n)->index
                                      : ((const Iron_MethodCallExpr *)n)->args[0];
}

/* A step of a place: a field, an element or a value of a map in place. */
static bool is_place_step(const Iron_Node *n) {
    return n && (n->kind == IRON_NODE_FIELD_ACCESS || is_item(n) || is_map_value(n));
}

static Iron_Node *place_step_object(const Iron_Node *n) {
    return n->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)n)->object
           : n->kind == IRON_NODE_INDEX      ? ((const Iron_IndexExpr *)n)->object
                                             : ((const Iron_MethodCallExpr *)n)->object;
}

/* True when `n` is exactly the current parallel loop variable. */
static bool is_par_loop_var(ConcurrencyCtx *ctx, Iron_Node *n) {
    if (!ctx->par_loop_var || !n || n->kind != IRON_NODE_IDENT || !((Iron_Ident *)n)->name ||
        strcmp(((Iron_Ident *)n)->name, ctx->par_loop_var) != 0)
        return false;
    /* A `val i` or the variable of a plain `for i` declared in the body has
     * the name and is not the loop variable (#2215). */
    const Iron_Symbol *sym = ((Iron_Ident *)n)->resolved_sym;
    return !sym || !ctx->par_loop || sym->decl_node == ctx->par_loop;
}

/* `outer[i]` where i is the parallel loop variable: each iteration owns a
 * distinct element, so writing it (or calling a mutating method on it) is
 * not a race. `outer.get(i)` of a list that lends its elements is the
 * same element (#2410). */
static bool is_own_element(ConcurrencyCtx *ctx, Iron_Node *n) {
    return is_item(n) && is_par_loop_var(ctx, item_index(n));
}

/* is_own_element for a place the body writes whose root is an outer
 * binding: the write is kept for check_turn_elements. */
static bool writes_own_element(ConcurrencyCtx *ctx, Iron_Node *n) {
    if (!is_own_element(ctx, n)) return false;
    arrpush(ctx->own_writes, n);
    return true;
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
    if (t->kind == IRON_TYPE_ARRAY) return iron_list_method_changes(mc->method);
    /* A `StringBuilder` operation, as the thread rule and the purity tiers
     * have it: all but `len()` and `bytes()` change the builder (#2323). */
    if (mc->intrinsic) {
        const Iron_IntrinsicInfo *info = iron_intrinsic_info((Iron_Intrinsic)mc->intrinsic);
        if (info && (info->recv & IRON_INTR_RECV_SB) && !(info->recv & IRON_INTR_RECV_STATIC))
            return info->id != IRON_INTR_SB_LEN && info->id != IRON_INTR_SB_BYTES;
    }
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
               strcmp(mc->method, "clear") == 0 || strcmp(mc->method, "take") == 0;
    if (tn && strcmp(tn, "Set") == 0)
        return strcmp(mc->method, "add") == 0 || strcmp(mc->method, "remove") == 0 ||
               strcmp(mc->method, "clear") == 0 || strcmp(mc->method, "take") == 0;
    if (!ctx->program) return false;
    if (!ctx->methods)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    Iron_MethodDecl *md = iron_method_index_find(ctx->methods, tn, mc->method, NULL);
    return md && !md->is_readonly && !md->is_pure;
}

/* ── Closures the turns run (#3790) ────────────────────────────────────────
 *
 * A closure made outside the turn is one closure for every turn: what it
 * captured by reference is one variable, and a turn that calls it writes
 * what the closure writes. So a turn may not call such a closure, or give
 * it to a call, when it changes a binding it did not declare.
 *
 * Which closures a value may be is followed through the names it has: a
 * `val`, a `var` and all it is assigned, the elements of a list or a map,
 * what a function returns. A parameter is what the callers give it, and is
 * looked at in each call of the function (turn_params, check_turn_facts).
 * A function value in a field is not followed (#2437).
 *
 * What the closure changes is what the body of the loop may not change
 * either: an assignment, a method that changes its receiver, a place given
 * to a `var` parameter, in the closure, in one inside it, and in one it
 * runs in its turn. Two writes are the thread rule's, which knows the locks
 * (borrow_threads.c): one to a global, and one through a `shared` or `weak`
 * handle. The assignment written in the lambda a name is declared with
 * keeps the older rule, which takes both. */

typedef struct ClosureValuesOf { const Iron_Node *key; Iron_Node **value; } ClosureValuesOf;

typedef struct TurnParam {
    Iron_Node  *decl;      /* the function */
    int         index;     /* of the parameter */
    Iron_Span   span;      /* where a turn runs it */
    const char *origin;    /* the function whose loop it is */
} TurnParam;

/* One question: does this value change something, when a turn runs it? */
typedef struct {
    ConcurrencyCtx   *ctx;
    const Iron_Node **seen;      /* stb_ds: closures and bindings looked at */
    const Iron_Ident *write;     /* the captured binding that is changed */
    bool              assigned;  /* by an assignment */
    const TurnParam  *through;   /* the fact being placed at a call, or NULL */
    Iron_Span         at;        /* where the turn runs it */
} ClosureQuery;

/* A body being read: what is declared in it is its own. */
typedef struct {
    ConcurrencyCtx   *ctx;
    ClosureQuery     *q;         /* NULL: only the closures it runs, each asked
                                  * about and reported by itself */
    const Iron_Node **own;       /* stb_ds */
    bool              direct;    /* the lambda the called name is declared with */
    bool              older;     /* the older rule alone: the turn declares the
                                  * name, and the lambda is read where it stands
                                  * for the rest, or the turns run one at a time */
    int               depth;     /* lambdas and tasks around the node */
} ClosureScan;

static void closure_value(ClosureQuery *q, const ClosureScan *in, Iron_Node *e, bool outside);
static const char *turn_decl_name(ConcurrencyCtx *ctx, const Iron_Node *decl);
static void check_closures_of_call(ConcurrencyCtx *ctx, const ClosureScan *in, Iron_Node *call);

static const Iron_Type *closure_strip(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t;
}

static const Iron_Type *closure_type_of(const Iron_Node *e) {
    return e ? closure_strip(((const Iron_ExprNode *)e)->resolved_type) : NULL;
}

static bool is_function_typed(const Iron_Node *e) {
    const Iron_Type *t = closure_type_of(e);
    return t && t->kind == IRON_TYPE_FUNC;
}

static bool type_is_collection(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_ARRAY ||
                 (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
                  strcmp(t->object.decl->name, "Map") == 0));
}

/* A value that is a closure, or a list or a map that may hold some. */
static bool may_hold_closure(const Iron_Node *e) {
    const Iron_Type *t = closure_type_of(e);
    for (int i = 0; t && t->kind == IRON_TYPE_ARRAY && i < 64; i++) t = closure_strip(t->array.elem);
    return t && (t->kind == IRON_TYPE_FUNC || type_is_collection(t));
}

static bool decl_is_global(const Iron_Node *d) {
    return d && ((d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
                 (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global));
}

/* Does the place lie behind a `shared` or a `weak` handle? */
static bool place_behind_handle(const Iron_Node *n) {
    for (; is_place_step(n); n = place_step_object(n)) {
        const Iron_Type *t = closure_type_of(place_step_object(n));
        if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC)) return true;
    }
    return false;
}

/* The receiver of `Tally.bump(count)` when `bump` may change it: a method
 * named through its type is called on its first argument (#1830). */
static Iron_Node *changed_through_type(ConcurrencyCtx *ctx, const Iron_MethodCallExpr *mc) {
    const Iron_Node *o = mc->object;
    if (!o || o->kind != IRON_NODE_IDENT || !((const Iron_Ident *)o)->name || !mc->method ||
        mc->arg_count < 1 || !ctx->program)
        return NULL;
    if (!ctx->methods)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    const Iron_MethodDecl *md =
        iron_method_index_find(ctx->methods, ((const Iron_Ident *)o)->name, mc->method, NULL);
    return md && !md->is_static && !md->is_readonly && !md->is_pure ? mc->args[0] : NULL;
}

static bool named_through_type(const Iron_MethodCallExpr *mc) {
    const Iron_Node *o = mc->object;
    return o && o->kind == IRON_NODE_IDENT && ((const Iron_Ident *)o)->resolved_sym &&
           ((const Iron_Ident *)o)->resolved_sym->sym_kind == IRON_SYM_TYPE;
}

static bool is_var_argument(const Iron_Node *n) {
    return n->kind == IRON_NODE_IDENT          ? ((const Iron_Ident *)n)->is_var_arg
           : n->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)n)->is_var_arg
           : n->kind == IRON_NODE_INDEX        ? ((const Iron_IndexExpr *)n)->is_var_arg
                                               : false;
}

/* The place the node changes, or NULL. */
static Iron_Node *closure_changes(ConcurrencyCtx *ctx, Iron_Node *n) {
    if (n->kind == IRON_NODE_ASSIGN) return ((Iron_AssignStmt *)n)->target;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
        if (named_through_type(mc)) return changed_through_type(ctx, mc);
        const Iron_Type *t = closure_type_of(mc->object);
        if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC)) return NULL;
        return method_call_mutates(ctx, mc, true) ? mc->object : NULL;
    }
    return is_var_argument(n) ? n : NULL;
}

/* ── What a binding is given after its declaration ── */

typedef struct { ConcurrencyCtx *ctx; } ClosureValues;

static void closure_value_add(ConcurrencyCtx *ctx, const Iron_Ident *root, Iron_Node *value) {
    const Iron_Node *d = root && root->resolved_sym ? root->resolved_sym->decl_node : NULL;
    if (!d || !value || !may_hold_closure(value)) return;
    ptrdiff_t at = hmgeti(ctx->closure_values, d);
    Iron_Node **list = at >= 0 ? ctx->closure_values[at].value : NULL;
    arrpush(list, value);
    hmput(ctx->closure_values, d, list);
}

static bool closure_values_visit(Iron_Visitor *v, Iron_Node *n) {
    ConcurrencyCtx *ctx = ((ClosureValues *)v->ctx)->ctx;
    if (n->kind == IRON_NODE_ASSIGN) {
        Iron_AssignStmt *as = (Iron_AssignStmt *)n;
        closure_value_add(ctx, expr_root_ident(as->target), as->value);
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        /* `fs.push(f)`, `m.put(k, f)` */
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
        if (type_is_collection(closure_type_of(mc->object)))
            for (int i = 0; i < mc->arg_count; i++)
                closure_value_add(ctx, expr_root_ident(mc->object), mc->args[i]);
    }
    return true;
}

static Iron_Node *function_body(const Iron_Node *fn) {
    return !fn                                ? NULL
           : fn->kind == IRON_NODE_FUNC_DECL   ? ((const Iron_FuncDecl *)fn)->body
           : fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->body
           : fn->kind == IRON_NODE_LAMBDA      ? ((const Iron_LambdaExpr *)fn)->body
                                               : NULL;
}

/* Read the function once for what its bindings are given. */
static void closure_values_of(ConcurrencyCtx *ctx, const Iron_Node *fn) {
    if (!function_body(fn) || hmgeti(ctx->closure_scanned, fn) >= 0) return;
    hmput(ctx->closure_scanned, fn, 1);
    ClosureValues cv = { ctx };
    Iron_Visitor v = { .ctx = &cv, .visit_node = closure_values_visit, .post_visit = NULL };
    iron_ast_walk(function_body(fn), &v);
}

static void closures_free(ConcurrencyCtx *ctx) {
    for (ptrdiff_t i = 0; i < hmlen(ctx->closure_values); i++) arrfree(ctx->closure_values[i].value);
    hmfree(ctx->closure_values);
    hmfree(ctx->closure_scanned);
    arrfree(ctx->turn_params);
}

/* ── The closures a value may be ── */

static bool closure_seen(ClosureQuery *q, const Iron_Node *n) {
    for (ptrdiff_t i = 0; i < arrlen(q->seen); i++)
        if (q->seen[i] == n) return true;
    arrpush(q->seen, n);
    return false;
}

/* The function or the lambda, of the function being walked, whose parameter
 * this is. */
typedef struct {
    const Iron_Node *param;
    Iron_Node       *fn;
    int              index;
} ParamOwner;

static bool param_owner_visit(Iron_Visitor *v, Iron_Node *n) {
    ParamOwner *po = (ParamOwner *)v->ctx;
    if (po->fn) return false;
    Iron_Node **params = n->kind == IRON_NODE_FUNC_DECL     ? ((Iron_FuncDecl *)n)->params
                         : n->kind == IRON_NODE_METHOD_DECL ? ((Iron_MethodDecl *)n)->params
                         : n->kind == IRON_NODE_LAMBDA      ? ((Iron_LambdaExpr *)n)->params
                                                            : NULL;
    int count = n->kind == IRON_NODE_FUNC_DECL     ? ((Iron_FuncDecl *)n)->param_count
                : n->kind == IRON_NODE_METHOD_DECL ? ((Iron_MethodDecl *)n)->param_count
                : n->kind == IRON_NODE_LAMBDA      ? ((Iron_LambdaExpr *)n)->param_count
                                                   : 0;
    for (int i = 0; i < count; i++)
        if (params[i] == po->param) {
            po->fn = n;
            /* (the receiver is no argument of a call) */
            po->index = i - (n->kind == IRON_NODE_METHOD_DECL
                                 ? iron_method_recv_count((Iron_MethodDecl *)n) : 0);
        }
    return !po->fn;
}

/* The turns run what the caller gives the parameter. */
static void closure_param(ClosureQuery *q, const Iron_Node *param) {
    ConcurrencyCtx *ctx = q->ctx;
    if (!ctx->cur_decl) return;
    ParamOwner po = { .param = param };
    Iron_Visitor v = { .ctx = &po, .visit_node = param_owner_visit, .post_visit = NULL };
    iron_ast_walk(ctx->cur_decl, &v);
    if (!po.fn || po.index < 0) return;
    for (ptrdiff_t k = 0; k < arrlen(ctx->turn_params); k++)
        if (ctx->turn_params[k].decl == po.fn && ctx->turn_params[k].index == po.index) return;
    TurnParam tp = { po.fn, po.index, q->through ? q->through->span : q->at,
                     q->through                             ? q->through->origin
                     : po.fn->kind == IRON_NODE_LAMBDA ? "a closure"
                                                      : turn_decl_name(ctx, po.fn) };
    arrpush(ctx->turn_params, tp);
}

typedef struct { ClosureQuery *q; } ClosureReturns;

static bool closure_returns_visit(Iron_Visitor *v, Iron_Node *n) {
    ClosureQuery *q = ((ClosureReturns *)v->ctx)->q;
    if (q->write || n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind == IRON_NODE_RETURN) closure_value(q, NULL, ((Iron_ReturnStmt *)n)->value, true);
    return true;
}

/* What a call made outside the turn returns: one closure, with the locals
 * of that one call in it, or one of those the call is given. */
static void closure_returned(ClosureQuery *q, const Iron_Node *fn) {
    if (!function_body(fn) || closure_seen(q, fn)) return;
    closure_values_of(q->ctx, fn);
    ClosureReturns r = { q };
    Iron_Visitor v = { .ctx = &r, .visit_node = closure_returns_visit, .post_visit = NULL };
    iron_ast_walk(function_body(fn), &v);
}

static void check_closure_run(ConcurrencyCtx *ctx, const ClosureScan *in, Iron_Node *call,
                              Iron_Node *e, bool given);
static bool closure_scan_visit(Iron_Visitor *v, Iron_Node *n);
static void closure_scan_post(Iron_Visitor *v, Iron_Node *n);

static void closure_body(ClosureQuery *q, Iron_LambdaExpr *le, bool direct, bool older) {
    if (!le->body || closure_seen(q, (Iron_Node *)le)) return;
    ClosureScan s = { .ctx = q->ctx, .q = q, .direct = direct, .older = older };
    for (int i = 0; i < le->param_count; i++)
        if (le->params[i]) arrpush(s.own, le->params[i]);
    Iron_Visitor v = { .ctx = &s, .visit_node = closure_scan_visit, .post_visit = closure_scan_post };
    iron_ast_walk(le->body, &v);
    arrfree(s.own);
}

/* Is the binding one of the code that is read: of the closure (`in`), or
 * of the turn? What it was declared with is read there, where it stands. */
static bool closure_binding_inside(const ClosureQuery *q, const ClosureScan *in, const Iron_Ident *id) {
    if (in && decl_in_range(in->own, 0, id)) return true;
    return (!in || !in->q) && is_local(q->ctx, id);
}

/* Every closure `e` may be. `outside`: `e` is computed once, outside the
 * code that is read (`in`, or the turn), so that a closure written in it
 * is one for every turn. A closure written inside is read where it is
 * written, and a call made inside gives one of its own. */
static void closure_value(ClosureQuery *q, const ClosureScan *in, Iron_Node *e, bool outside) {
    ConcurrencyCtx *ctx = q->ctx;
    if (!e || q->write) return;
    switch ((int)e->kind) {
        case IRON_NODE_LAMBDA:
            if (outside) closure_body(q, (Iron_LambdaExpr *)e, false, false);
            return;
        case IRON_NODE_IDENT: {
            const Iron_Ident *id = (const Iron_Ident *)e;
            Iron_Node *d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
            if (!d) return;
            /* Any function may give a global another closure. */
            if (decl_is_global(d))
                for (int i = 0; d->kind == IRON_NODE_VAR_DECL && ctx->program && i < ctx->program->decl_count; i++)
                    closure_values_of(ctx, ctx->program->decls[i]);
            bool inside = !outside && closure_binding_inside(q, in, id);
            if (d->kind == IRON_NODE_PARAM) {
                if (!inside) closure_param(q, d);
                return;
            }
            if (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL &&
                d->kind != IRON_NODE_FOR)
                return;
            if (closure_seen(q, d)) return;
            closure_values_of(ctx, ctx->cur_decl);
            Iron_Node *init = d->kind == IRON_NODE_VAL_DECL   ? ((Iron_ValDecl *)d)->init
                              : d->kind == IRON_NODE_VAR_DECL ? ((Iron_VarDecl *)d)->init
                                                              : ((Iron_ForStmt *)d)->iterable;
            closure_value(q, in, init, !inside);
            for (ptrdiff_t i = 0; !q->write; i++) {
                /* (the table may grow while the values are followed) */
                ptrdiff_t at = hmgeti(ctx->closure_values, d);
                if (at < 0 || i >= arrlen(ctx->closure_values[at].value)) break;
                closure_value(q, in, ctx->closure_values[at].value[i], !inside);
            }
            return;
        }
        case IRON_NODE_ARRAY_LIT:
            for (int i = 0; i < ((Iron_ArrayLit *)e)->element_count; i++)
                closure_value(q, in, ((Iron_ArrayLit *)e)->elements[i], outside);
            return;
        case IRON_NODE_INDEX:
            /* The turn's own element is a closure no other turn runs,
             * unless the list holds it twice. */
            if (outside || !is_own_element(ctx, e))
                closure_value(q, in, ((Iron_IndexExpr *)e)->object, outside);
            return;
        case IRON_NODE_SLICE:
            closure_value(q, in, ((Iron_SliceExpr *)e)->object, outside);
            return;
        case IRON_NODE_BINARY:
            closure_value(q, in, ((Iron_BinaryExpr *)e)->left, outside);
            closure_value(q, in, ((Iron_BinaryExpr *)e)->right, outside);
            return;
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)e;
            if (!outside || !may_hold_closure(e)) return;
            for (int i = 0; i < ce->arg_count; i++)
                if (may_hold_closure(ce->args[i])) closure_value(q, in, ce->args[i], true);
            if (!ce->callee || ce->callee->kind != IRON_NODE_IDENT) return;
            const Iron_Symbol *sym = ((Iron_Ident *)ce->callee)->resolved_sym;
            const Iron_Node *fn = sym ? sym->decl_node : NULL;
            if (fn && fn->kind == IRON_NODE_VAL_DECL) fn = ((const Iron_ValDecl *)fn)->init;
            closure_returned(q, fn);
            return;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)e;
            const Iron_Type *t = closure_type_of(mc->object);
            if (type_is_collection(t)) {
                /* What a list or a map gives out: an element, a copy. */
                if (outside || !is_own_element(ctx, e)) closure_value(q, in, mc->object, outside);
                return;
            }
            if (!outside || !may_hold_closure(e)) return;
            for (int i = 0; i < mc->arg_count; i++)
                if (may_hold_closure(mc->args[i])) closure_value(q, in, mc->args[i], true);
            const char *tn = named_through_type(mc) ? ((Iron_Ident *)mc->object)->name : NULL;
            if (t && t->kind == IRON_TYPE_RC) t = closure_strip(t->rc.inner);
            if (!tn && t && t->kind == IRON_TYPE_OBJECT && t->object.decl) tn = t->object.decl->name;
            if (!tn || !mc->method || !ctx->program) return;
            if (!ctx->methods)
                ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
            closure_returned(q, (const Iron_Node *)iron_method_index_find(ctx->methods, tn,
                                                                          mc->method, NULL));
            return;
        }
        default:
            return;
    }
}

static bool closure_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    ClosureScan *s = (ClosureScan *)v->ctx;
    if (s->q && s->q->write) return false;
    switch ((int)n->kind) {
        case IRON_NODE_COMPTIME:
            return false;
        case IRON_NODE_LAMBDA:
        case IRON_NODE_SPAWN:
            s->depth++;
            break;
        case IRON_NODE_PARAM:
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL:
        case IRON_NODE_FOR:
            arrpush(s->own, n);
            break;
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
            if (!s->older) check_closures_of_call(s->ctx, s, n);
            break;
        case IRON_NODE_RETURN: {
            /* A closure that hands one out: what called it runs that. */
            Iron_Node *value = ((Iron_ReturnStmt *)n)->value;
            if (!s->older && value && may_hold_closure(value))
                check_closure_run(s->ctx, s, n, value, true);
            break;
        }
        default:
            break;
    }
    if (!s->q || s->q->write) return true;
    const Iron_Node *place = closure_changes(s->ctx, n);
    const Iron_Ident *root = expr_root_ident((Iron_Node *)place);
    if (!root || !root->name || !root->resolved_sym || decl_in_range(s->own, 0, root)) return true;
    bool older = s->direct && s->depth == 0 && n->kind == IRON_NODE_ASSIGN;
    if (s->older && (!older || is_local(s->ctx, root))) return true;
    if (!older && (decl_is_global(root->resolved_sym->decl_node) || place_behind_handle(place)))
        return true;
    s->q->write = root;
    s->q->assigned = n->kind == IRON_NODE_ASSIGN;
    return false;
}

static void closure_scan_post(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) ((ClosureScan *)v->ctx)->depth--;
}

/* The closure `e` that `call` runs: called, or given to it. */
static void check_closure_run(ConcurrencyCtx *ctx, const ClosureScan *in, Iron_Node *call,
                              Iron_Node *e, bool given) {
    if (in && in->q) {
        closure_value(in->q, in, e, false);
        return;
    }
    ClosureQuery q = { .ctx = ctx, .at = call->span };
    const Iron_Ident *id = e->kind == IRON_NODE_IDENT ? (const Iron_Ident *)e : NULL;
    Iron_Node *d = id && id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    Iron_Node *init = !d || given                       ? NULL
                      : d->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)d)->init
                      : d->kind == IRON_NODE_VAR_DECL ? ((Iron_VarDecl *)d)->init
                                                      : NULL;
    if (init && init->kind == IRON_NODE_LAMBDA && !(in && decl_in_range(in->own, 0, id)))
        closure_body(&q, (Iron_LambdaExpr *)init, true, ctx->turns_locked || is_local(ctx, id));
    /* Turns that run one at a time run the closure one at a time. */
    if (!q.write && !ctx->turns_locked) closure_value(&q, in, e, false);
    if (q.write) {
        const Iron_Ident *root = expr_root_ident(e);
        const char *name = root && root->name ? root->name : NULL;
        char msg[320];
        snprintf(msg, sizeof(msg),
                 "closure %s%s%s%s captured variable '%s'; %s in a parallel for body races (E0208)",
                 name ? "'" : "", name ? name : "", name ? "' " : "",
                 q.assigned ? "assigns" : "changes", q.write->name,
                 given ? "giving it to a call" : "calling it");
        emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, call->span, msg);
    }
    arrfree(q.seen);
}

static void check_closures_of_call(ConcurrencyCtx *ctx, const ClosureScan *in, Iron_Node *call) {
    Iron_Node **args = NULL;
    int argc = 0;
    if (call->kind == IRON_NODE_CALL) {
        Iron_CallExpr *ce = (Iron_CallExpr *)call;
        if (is_function_typed(ce->callee)) check_closure_run(ctx, in, call, ce->callee, false);
        args = ce->args;
        argc = ce->arg_count;
    } else {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)call;
        /* A list of closures keeps what it is given, and a map: it is run
         * where it is taken out. `xs.map(f)` runs it. */
        const Iron_Type *t = closure_type_of(mc->object);
        if (type_is_collection(t) && (t->kind != IRON_TYPE_ARRAY || may_hold_closure(mc->object))) return;
        args = mc->args;
        argc = mc->arg_count;
    }
    for (int i = 0; i < argc; i++)
        if (args[i] && may_hold_closure(args[i])) check_closure_run(ctx, in, call, args[i], true);
}

/* The closures that a lambda or a task of the turn runs. */
static void check_closures_run_in(ConcurrencyCtx *ctx, Iron_Node *n) {
    ClosureScan s = { .ctx = ctx };
    Iron_Visitor v = { .ctx = &s, .visit_node = closure_scan_visit, .post_visit = closure_scan_post };
    iron_ast_walk(n, &v);
    arrfree(s.own);
}

/* `each(add)`, where the turns of a loop in `each` run what they are given. */
static void check_closure_given(ConcurrencyCtx *ctx, Iron_Node *call, Iron_Node *arg, const TurnParam *tp) {
    if (!arg) return;
    ClosureQuery q = { .ctx = ctx, .through = tp, .at = tp->span };
    closure_value(&q, NULL, arg, true);
    if (q.write) {
        char msg[400];
        snprintf(msg, sizeof(msg),
                 "this closure %s captured variable '%s', and every turn of the parallel for of '%s' "
                 "runs it: the turns race (E0208)",
                 q.assigned ? "assigns" : "changes", q.write->name, tp->origin);
        iron_diag_emit_labeled(ctx->diags, ctx->arena, IRON_DIAG_ERROR, IRON_ERR_PARALLEL_MUTATION,
                               call->span, iron_arena_strdup(ctx->arena, msg, strlen(msg)),
                               "given to the turns here", tp->span, "run by every turn here", NULL,
                               "keep what the closure changes in a `Mutex`, or give each turn a value of its own");
    }
    arrfree(q.seen);
}

/* Scan an expression in a parallel-for body for writes that race: a
 * mutating method call on an outer binding (other than this iteration's
 * own element), an outer binding or a part of one given to a `var`
 * parameter (the callee may write it, whatever it is), or a closure made
 * outside the turn that changes a captured variable and is called or given
 * to a call (its write is a write to the outer variable). Every expression
 * inside the one given is looked at, wherever it stands: an operand, an
 * argument, an element of a list or tuple literal, a condition. A lambda
 * and a nested task are entered for the closures they run alone: what
 * their bodies write has its own rules. */
static bool par_expr_visit(Iron_Visitor *v, Iron_Node *n) {
    ConcurrencyCtx *ctx = (ConcurrencyCtx *)v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_LAMBDA:
        case IRON_NODE_SPAWN:
            check_closures_run_in(ctx, n);
            return false;
        case IRON_NODE_COMPTIME:   /* runs in the compiler */
            return false;
        case IRON_NODE_FOR:
            if (((Iron_ForStmt *)n)->is_parallel) return false;
            break;
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            check_closures_of_call(ctx, NULL, n);
            const Iron_Ident *rid = expr_root_ident(mc->object);
            const char *root = rid ? rid->name : NULL;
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
                const Iron_Ident *rrid = expr_root_ident(recv);
                const char *rr = rrid ? rrid->name : NULL;
                Iron_MethodDecl *md = NULL;
                if (rr && tn && mc->method && ctx->program) {
                    if (!ctx->methods)
                        ctx->methods = iron_method_index_new(ctx->program->decls,
                                                             ctx->program->decl_count);
                    md = iron_method_index_find(ctx->methods, tn, mc->method, NULL);
                }
                if (md && !md->is_static && !md->is_readonly && !md->is_pure &&
                    !is_local(ctx, rrid) && !writes_own_element(ctx, recv)) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "cannot call mutating method '%s' on outer variable '%s' "
                             "in parallel for body; use mutex for shared state (E0208)",
                             mc->method, rr);
                    emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, mc->span, msg);
                }
                break;
            }
            if (root && !is_local(ctx, rid) && method_call_mutates(ctx, mc, true) &&
                !writes_own_element(ctx, mc->object)) {
                char msg[256];
                bool list = mc->object && ((Iron_ExprNode *)mc->object)->resolved_type &&
                            ((Iron_ExprNode *)mc->object)->resolved_type->kind == IRON_TYPE_ARRAY;
                if (list && mc->method && strcmp(mc->method, "view_mut") == 0)
                    /* (the view is the means to write any element) */
                    snprintf(msg, sizeof(msg),
                             "cannot take a writable view of outer variable '%s' in parallel "
                             "for body: every iteration could write any element through it; "
                             "read through view(), or use mutex for shared state (E0208)",
                             root);
                else
                    snprintf(msg, sizeof(msg),
                             "cannot call mutating method '%s' on outer variable '%s' "
                             "in parallel for body; use mutex for shared state (E0208)",
                             mc->method ? mc->method : "?", root);
                emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, mc->span, msg);
            }
            break;
        }
        case IRON_NODE_CALL: {
            check_closures_of_call(ctx, NULL, n);
            break;
        }
        case IRON_NODE_IDENT:
        case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX: {
            bool var_arg = n->kind == IRON_NODE_IDENT ? ((Iron_Ident *)n)->is_var_arg
                         : n->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)n)->is_var_arg
                                                             : ((Iron_IndexExpr *)n)->is_var_arg;
            const Iron_Ident *rid = var_arg ? expr_root_ident(n) : NULL;
            const char *root = rid ? rid->name : NULL;
            /* As for an assignment: `f(outer[i])` with i the parallel loop
             * variable hands over this iteration's own element. */
            if (root && !is_local(ctx, rid) && !writes_own_element(ctx, n)) {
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
            const Iron_Ident *root = expr_root_ident(as->target);
            const char *name = root ? root->name : NULL;
            /* What the target itself runs is part of the body: the call
             * that gives the place (`xs.view_mut()[0] = v`, whose root is
             * the view, not `xs`) and a call in an index (#2323). */
            check_expr_for_mutation(ctx, as->target);
            check_expr_for_mutation(ctx, as->value);
            if (!name) break;  /* not rooted at a binding */

            /* A target root the body does not declare is an outer variable.
             * `outer[i] = v` with i the parallel loop variable writes this
             * iteration's own element and is allowed. */
            if (!is_local(ctx, root) && !writes_own_element(ctx, as->target)) {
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
            int saved = (int)arrlen(ctx->local_decls);
            check_body_stmts(ctx, blk->stmts, blk->stmt_count);
            arrsetlen(ctx->local_decls, saved);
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
            int saved = (int)arrlen(ctx->local_decls);
            arrpush(ctx->local_decls, node);
            if (fs->body) check_stmt_for_mutation(ctx, fs->body);
            arrsetlen(ctx->local_decls, saved);
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            check_expr_for_mutation(ctx, vd->init);
            arrpush(ctx->local_decls, node);
            break;
        }
        case IRON_NODE_VAR_DECL:
            check_expr_for_mutation(ctx, ((Iron_VarDecl *)node)->init);
            arrpush(ctx->local_decls, node);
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

/* ── The other elements of a list whose own element a turn writes (#2215) ──
 *
 * `xs[i]` with `i` the loop variable is the turn's own element and may be
 * written. Every other turn writes its own at the same time, so a turn may
 * not use the list in a way that reaches another turn's element: an index
 * that is not the loop variable, a loop over the list, the list given to a
 * call or copied. The rule reads the body alone.
 *
 * A place is its root binding and the steps from it, a field or an index
 * each. The write is `L[i]`, with `i` at step `d`. Another place of the
 * same root is apart from every other turn's write when
 *   (a) its step `d` is `[i]` too, or a step of both is the value of the
 *       key `i` of a map: the two turns differ there;
 *   (b) it and the write differ at one step, by two field names, by two
 *       integer literals or by two literal keys of a map: two parts of the
 *       value;
 *   (c) it has at most `d` steps and is the receiver of `len()`, or of a
 *       call that reads the table of a map and none of its values
 *       (is_table_read): no write of an element changes the length of the
 *       list or of one around it, or the keys of a map around it.
 * Anything else may be an element another turn is writing. A value is a
 * tree, so two places that differ at a step do not overlap; an object
 * reached through two `shared` handles is not, and that is the thread
 * rule's (check_turns, borrow_threads.c). */

typedef struct {
    Iron_Node  *root;   /* the identifier */
    Iron_Node **step;   /* place steps (is_place_step), root first; of the arena */
    int         n;
    bool        ok;     /* rooted at an identifier */
} TurnPlace;

/* The root of a place, and the number of steps to it. */
static Iron_Node *turn_place_root(Iron_Node *n, int *steps) {
    int k = 0;
    while (is_place_step(n)) {
        k++;
        n = place_step_object(n);
    }
    if (steps) *steps = k;
    return n && n->kind == IRON_NODE_IDENT ? n : NULL;
}

static bool is_turn_place(Iron_Node *n) { return turn_place_root(n, NULL) != NULL; }

/* A place of any depth: a place too deep to compare would be a use the
 * rule does not see. */
static TurnPlace turn_place_of(Iron_Arena *arena, Iron_Node *n) {
    TurnPlace p;
    memset(&p, 0, sizeof(p));
    int k = 0;
    Iron_Node *root = turn_place_root(n, &k);
    if (!root) return p;
    if (k > 0) {
        p.step = iron_arena_alloc(arena, sizeof(Iron_Node *) * (size_t)k, _Alignof(Iron_Node *));
        if (!p.step) return p;
        for (int i = k - 1; i >= 0; i--) {
            p.step[i] = n;
            n = place_step_object(n);
        }
    }
    p.root = root;
    p.n = k;
    p.ok = true;
    return p;
}

static bool same_root(const Iron_Node *a, const Iron_Node *b) {
    const Iron_Ident *x = (const Iron_Ident *)a, *y = (const Iron_Ident *)b;
    if (x->resolved_sym && y->resolved_sym) return x->resolved_sym == y->resolved_sym;
    return x->name && y->name && strcmp(x->name, y->name) == 0;
}

static bool span_within(Iron_Span in, Iron_Span out) {
    if (in.filename != out.filename) return false;
    if (in.line < out.line || (in.line == out.line && in.col < out.col)) return false;
    return in.line < out.end_line || (in.line == out.end_line && in.col <= out.end_col);
}

static bool is_var_of_loop(const Iron_Node *n, const Iron_ForStmt *loop) {
    if (!n || n->kind != IRON_NODE_IDENT) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    return sym && sym->decl_node == (const Iron_Node *)loop;
}

static bool step_is_turn(const Iron_Node *step, const Iron_ForStmt *loop) {
    return is_item(step) && is_var_of_loop(item_index(step), loop);
}

/* `m.get(i)`: the value of a key that is the turn's own. The value is not
 * one the turn may write (is_map_value), but what another turn writes
 * below its own `m.get(i)` is in the value of another key. */
static bool step_is_turn_key(const Iron_Node *step, const Iron_ForStmt *loop) {
    return is_map_value(step) && is_var_of_loop(item_index(step), loop);
}

/* `-1`, a key a map may have: `*n` becomes the literal without its sign. */
static bool is_negated(const Iron_Node **n) {
    if (!*n || (*n)->kind != IRON_NODE_UNARY || (int)((const Iron_UnaryExpr *)*n)->op != (int)IRON_TOK_MINUS)
        return false;
    *n = ((const Iron_UnaryExpr *)*n)->operand;
    return true;
}

/* Two steps that name two parts of one value. */
static bool steps_apart(const Iron_Node *a, const Iron_Node *b) {
    if (a->kind == IRON_NODE_FIELD_ACCESS || b->kind == IRON_NODE_FIELD_ACCESS) {
        if (a->kind != b->kind) return false;
        const char *x = ((const Iron_FieldAccess *)a)->field, *y = ((const Iron_FieldAccess *)b)->field;
        return x && y && strcmp(x, y) != 0;
    }
    /* (the element of a loop is apart from nothing) */
    bool map = is_map_value(a) && is_map_value(b);
    if (!map && (!is_item(a) || !is_item(b))) return false;
    const Iron_Node *i = item_index(a), *j = item_index(b);
    /* Two keys of a map, each a text with nothing put into it. */
    if (map && i && j && i->kind == IRON_NODE_STRING_LIT && j->kind == IRON_NODE_STRING_LIT) {
        const char *x = ((const Iron_StringLit *)i)->value, *y = ((const Iron_StringLit *)j)->value;
        return x && y && strcmp(x, y) != 0;
    }
    bool below_i = map && is_negated(&i), below_j = map && is_negated(&j);
    if (!i || !j || i->kind != IRON_NODE_INT_LIT || j->kind != IRON_NODE_INT_LIT) return false;
    const char *x = ((const Iron_IntLit *)i)->value, *y = ((const Iron_IntLit *)j)->value;
    if (!x || !y || !*x || !*y) return false;
    /* The lexer keeps every integer literal in decimal, whatever its
     * writing: `010` is ten. */
    char *ex = NULL, *ey = NULL;
    errno = 0;
    unsigned long long vx = strtoull(x, &ex, 10), vy = strtoull(y, &ey, 10);
    if (errno || !ex || !ey || *ex || *ey) return false;
    return vx != vy || (below_i != below_j && vx != 0);
}

typedef struct {
    Iron_Node *at;      /* the place written */
    TurnPlace  place;
    int        d;       /* the step that is `[i]` */
} TurnWrite;

typedef struct {
    ConcurrencyCtx     *ctx;
    const Iron_ForStmt *loop;
    TurnWrite          *writes;   /* stb_ds */
    bool                var_written;
    Iron_Node          *var_write_at;
} TurnElements;

static void turn_fact_record(TurnElements *t, Iron_Node *use, Iron_Node *root, Iron_Node **steps,
                             bool is_len);

/* The loop whose variable `root` is, when that variable is the element in
 * place: `for row in g` makes `row` another name of an element of `g`
 * for the body of the loop. A number or a Bool is read into the variable
 * when its turn starts, and `range` has no elements. */
static const Iron_ForStmt *element_loop_of(const Iron_Node *root) {
    const Iron_Symbol *sym = ((const Iron_Ident *)root)->resolved_sym;
    if (!sym || !sym->decl_node || sym->decl_node->kind != IRON_NODE_FOR) return NULL;
    const Iron_ForStmt *fs = (const Iron_ForStmt *)sym->decl_node;
    if (!fs->iterable) return NULL;
    const Iron_Type *ty = ((const Iron_ExprNode *)root)->resolved_type;
    if (!ty) ty = sym->type;
    if (ty && (iron_type_is_numeric(ty) || ty->kind == IRON_TYPE_BOOL)) return NULL;
    if (fs->iterable->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)fs->iterable;
        const Iron_Ident *id = call->callee && call->callee->kind == IRON_NODE_IDENT
                                   ? (const Iron_Ident *)call->callee : NULL;
        if (id && id->name && strcmp(id->name, "range") == 0 && id->resolved_sym &&
            !id->resolved_sym->decl_node)
            return NULL;
    }
    return fs;
}

/* `m.len()`, `m.has(k)`, `m.keys()`: the keys of a map are read and none
 * of its values. */
static bool is_table_read(const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    return mc->method && t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, "Map") == 0 && t->object.elem2 &&
           (strcmp(mc->method, "len") == 0 || strcmp(mc->method, "has") == 0 ||
            strcmp(mc->method, "keys") == 0);
}

/* The map whose key the variable of the loop `fs` named `root` is: `k` of
 * `for (k, v) in m` and of `for k in m.keys()`. A key is no part of a
 * value: to use one is to have read the table. NULL for any other loop,
 * and for a map that is not a place. */
static Iron_Node *key_loop_map(const Iron_ForStmt *fs, const Iron_Node *root) {
    Iron_Node *over = fs->iterable;
    const char *name = ((const Iron_Ident *)root)->name;
    if (fs->var_name2) {
        if (!fs->var_name || !name || strcmp(fs->var_name, name) != 0) return NULL;
    } else {
        if (!over || over->kind != IRON_NODE_METHOD_CALL) return NULL;
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)over;
        if (!is_table_read(mc) || strcmp(mc->method, "keys") != 0) return NULL;
        over = mc->object;
    }
    return turn_place_root(over, NULL) ? over : NULL;
}

/* Does the expression name the binding `root`, itself or as the element
 * of a loop over it? */
typedef struct { const Iron_Node *root; bool found; } TurnNames;

static bool turn_names_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnNames *tn = v->ctx;
    if (tn->found) return false;
    if (n->kind != IRON_NODE_IDENT) return true;
    if (same_root(n, tn->root)) {
        tn->found = true;
    } else {
        const Iron_ForStmt *fs = element_loop_of(n);
        if (fs) iron_ast_walk(fs->iterable, v);
    }
    return !tn->found;
}

/* The place a use reaches, with the variable of a loop over a place
 * replaced by that place and one step for the element (the loop itself:
 * no index and no field, so it is apart from nothing). `*opaque` is set
 * to the iterable when the loop is over something that is not a place (a
 * call, a view): what it reaches is then whatever it names. */
static bool turn_place_expand(TurnElements *t, Iron_Node *use, Iron_Node ***steps, Iron_Node **root,
                              Iron_Node **opaque) {
    Iron_Node *r = turn_place_root(use, NULL);
    if (!r) return false;
    /* A loop of the body: its iterable is a use the walk comes to, and
     * its element is where that use is. */
    const Iron_ForStmt *fs = element_loop_of(r);
    if (fs && ((const Iron_Node *)fs == (const Iron_Node *)t->loop ||
               span_within(fs->span, t->loop->body->span)))
        fs = NULL;
    if (fs) {
        if (!turn_place_root(fs->iterable, NULL)) {
            if (!*opaque) *opaque = fs->iterable;
            *root = r;
            return true;
        }
        if (!turn_place_expand(t, fs->iterable, steps, root, opaque)) return false;
        if (*opaque) return true;
        arrput(*steps, (Iron_Node *)fs);
    } else {
        *root = r;
    }
    ptrdiff_t at = arrlen(*steps);
    int k = 0;
    (void)turn_place_root(use, &k);
    arrsetlen(*steps, at + k);
    for (int i = k - 1; i >= 0; i--) {
        (*steps)[at + i] = use;
        use = place_step_object(use);
    }
    return true;
}

static void turn_use(TurnElements *t, Iron_Node *use, bool is_len) {
    Iron_Node *own_root = turn_place_root(use, NULL);
    if (!own_root) return;
    Iron_Node **steps = NULL, *root = NULL, *opaque = NULL, *place = use;
    const Iron_ForStmt *around = element_loop_of(own_root);
    if (around && around != t->loop && !span_within(around->span, t->loop->body->span)) {
        Iron_Node *map = key_loop_map(around, own_root);
        if (map) {
            place = map;
            is_len = true;
        }
    }
    if (!turn_place_expand(t, place, &steps, &root, &opaque)) {
        arrfree(steps);
        return;
    }
    /* A write under another root: one value with this one when a caller
     * makes the two roots one (turn facts, below). */
    if (!opaque) turn_fact_record(t, use, root, steps, is_len);
    TurnPlace p = { .root = root, .n = (int)arrlen(steps), .ok = true };
    bool any = false;
    for (ptrdiff_t w = 0; !any && w < arrlen(t->writes); w++) {
        if (use == t->writes[w].at) continue;
        if (opaque) {
            TurnNames tn = { t->writes[w].place.root, false };
            Iron_Visitor nv = { .ctx = &tn, .visit_node = turn_names_visit, .post_visit = NULL };
            iron_ast_walk(opaque, &nv);
            any = tn.found;
        } else {
            any = same_root(root, t->writes[w].place.root);
        }
    }
    if (!any) {
        arrfree(steps);
        return;
    }
    if (p.n > 0) {
        p.step = iron_arena_alloc(t->ctx->arena, sizeof(Iron_Node *) * (size_t)p.n, _Alignof(Iron_Node *));
        if (p.step) memcpy(p.step, steps, sizeof(Iron_Node *) * (size_t)p.n);
        else p.ok = false;
    }
    arrfree(steps);
    if (!p.ok) {
        /* Out of memory: not a use the rule may leave unseen. */
        emit_err(t->ctx, IRON_ERR_PARALLEL_MUTATION, use->span,
                 "out of memory while checking the elements a parallel for body uses (E0208)");
        return;
    }
    for (ptrdiff_t w = 0; w < arrlen(t->writes); w++) {
        const TurnWrite *tw = &t->writes[w];
        if (use == tw->at) continue;
        if (opaque) {
            /* The element of a loop over a call or a view that names the
             * list: nothing is known of where it lies. */
            TurnNames tn = { tw->place.root, false };
            Iron_Visitor nv = { .ctx = &tn, .visit_node = turn_names_visit, .post_visit = NULL };
            iron_ast_walk(opaque, &nv);
            if (!tn.found) continue;
        } else {
            if (!same_root(p.root, tw->place.root)) continue;
            if (p.n > tw->d && step_is_turn(p.step[tw->d], t->loop)) continue;
            if (is_len && p.n <= tw->d) continue;
            bool apart = false;
            for (int k = 0; !apart && k < p.n && k < tw->place.n; k++)
                apart = steps_apart(p.step[k], tw->place.step[k]) ||
                        (step_is_turn_key(p.step[k], t->loop) &&
                         step_is_turn_key(tw->place.step[k], t->loop));
            if (apart) continue;
        }
        /* A write that is not of the turn's own element is reported as
         * one: one error for it is enough. */
        for (int i = 0; i < t->ctx->diags->count; i++) {
            const Iron_Diagnostic *dg = &t->ctx->diags->items[i];
            if (dg->code == IRON_ERR_PARALLEL_MUTATION && dg->span.filename == use->span.filename &&
                dg->span.line == use->span.line && dg->span.col == use->span.col)
                return;
        }
        const char *name = ((Iron_Ident *)tw->place.root)->name ? ((Iron_Ident *)tw->place.root)->name
                                                                : "?";
        const char *var = t->loop->var_name ? t->loop->var_name : "i";
        char msg[400], help[400];
        if (!same_root(own_root, tw->place.root))
            snprintf(msg, sizeof(msg),
                     "cannot use '%s' in parallel for body: it is an element of '%s' in place, "
                     "every turn writes its own element of '%s', and another turn may be "
                     "writing what this reaches (E0208)",
                     ((Iron_Ident *)own_root)->name ? ((Iron_Ident *)own_root)->name : "?", name, name);
        else
            snprintf(msg, sizeof(msg),
                     "cannot use '%s' this way in parallel for body: every turn writes its own "
                     "element of it, and another turn may be writing the element this reaches "
                     "(E0208)",
                     name);
        snprintf(help, sizeof(help),
                 "index it by '%s' alone; write a plain `for` when a turn needs another turn's "
                 "element (`xs[i] = f(xs[i - 1])`), and copy an element no turn writes before "
                 "the loop (`val first = xs[0]`)",
                 var);
        iron_diag_emit_labeled(t->ctx->diags, t->ctx->arena, IRON_DIAG_ERROR,
                               IRON_ERR_PARALLEL_MUTATION, use->span,
                               iron_arena_strdup(t->ctx->arena, msg, strlen(msg)),
                               "not the turn's own element", tw->at->span,
                               "the turn's own element is written here", NULL,
                               iron_arena_strdup(t->ctx->arena, help, strlen(help)));
        return;
    }
}

static bool turn_elements_visit(Iron_Visitor *v, Iron_Node *n);

/* The index expressions of a place are code of their own. */
static void turn_walk_indexes(Iron_Visitor *v, Iron_Node *n) {
    while (is_place_step(n)) {
        if (n->kind == IRON_NODE_INDEX) {
            Iron_IndexExpr *ix = (Iron_IndexExpr *)n;
            if (ix->index) iron_ast_walk(ix->index, v);
            for (int i = 1; i < ix->type_arg_count; i++)
                if (ix->type_args[i]) iron_ast_walk(ix->type_args[i], v);
        } else if (n->kind == IRON_NODE_METHOD_CALL) {
            iron_ast_walk(item_index(n), v);
        }
        n = place_step_object(n);
    }
}

static bool turn_elements_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnElements *t = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            /* What a list or a map lends in place, as the subscript below. */
            if (is_lent_item(n) || is_map_value(n)) {
                if (!is_turn_place(n)) return true;
                turn_use(t, n, false);
                turn_walk_indexes(v, n);
                return false;
            }
            if (is_table_read(mc) && is_turn_place(mc->object)) {
                turn_use(t, mc->object, true);
                turn_walk_indexes(v, mc->object);
                for (int i = 0; i < mc->arg_count; i++)
                    if (mc->args[i]) iron_ast_walk(mc->args[i], v);
                return false;
            }
            const Iron_Type *rt = mc->object ? ((Iron_ExprNode *)mc->object)->resolved_type : NULL;
            if (!mc->method || strcmp(mc->method, "len") != 0 || mc->arg_count != 0 || !rt ||
                (rt->kind != IRON_TYPE_ARRAY && rt->kind != IRON_TYPE_VIEW) || !is_turn_place(mc->object))
                return true;
            turn_use(t, mc->object, true);
            turn_walk_indexes(v, mc->object);
            return false;
        }
        case IRON_NODE_IDENT:
        case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX:
            if (!is_turn_place(n)) return true;
            turn_use(t, n, false);
            turn_walk_indexes(v, n);
            return false;
        default:
            return true;
    }
}

/* The loop variable assigned or given to a `var` parameter: `xs[i]` is
 * then not one element for the whole turn. */
static bool turn_var_written_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnElements *t = v->ctx;
    if (t->var_written) return false;
    Iron_Node *w = NULL;
    if (n->kind == IRON_NODE_ASSIGN) w = ((Iron_AssignStmt *)n)->target;
    else if (n->kind == IRON_NODE_IDENT && ((Iron_Ident *)n)->is_var_arg) w = n;
    if (w && is_var_of_loop(w, t->loop)) {
        t->var_written = true;
        t->var_write_at = n;
    }
    return !t->var_written;
}

/* `first`: the index in ctx->own_writes of the first write found in this
 * loop's body. */
static void check_turn_elements(ConcurrencyCtx *ctx, Iron_ForStmt *loop, ptrdiff_t first) {
    if (ctx->turns_locked || !loop->body || arrlen(ctx->own_writes) <= first) return;
    TurnElements t = { .ctx = ctx, .loop = loop };
    Iron_Visitor wv = { .ctx = &t, .visit_node = turn_var_written_visit, .post_visit = NULL };
    iron_ast_walk(loop->body, &wv);
    for (ptrdiff_t i = first; i < arrlen(ctx->own_writes); i++) {
        Iron_Node *at = ctx->own_writes[i];
        if (!is_turn_place(at)) continue;
        TurnWrite tw = { .at = at, .place = turn_place_of(ctx->arena, at), .d = -1 };
        if (!tw.place.ok) {
            emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, at->span,
                     "out of memory while checking the elements a parallel for body uses (E0208)");
            continue;
        }
        /* A binding of the turn: each turn has one. */
        const Iron_Symbol *sym = ((Iron_Ident *)tw.place.root)->resolved_sym;
        if (sym && sym->decl_node && sym->decl_node != (const Iron_Node *)loop &&
            span_within(sym->span, loop->body->span))
            continue;
        for (int k = tw.place.n - 1; tw.d < 0 && k >= 0; k--)
            if (step_is_turn(tw.place.step[k], loop)) tw.d = k;
        const char *name = ((Iron_Ident *)tw.place.root)->name ? ((Iron_Ident *)tw.place.root)->name
                                                               : "?";
        char msg[400];
        if (tw.d < 0) {
            /* The own element of a parallel loop inside this one: every
             * turn of this loop runs that loop. */
            snprintf(msg, sizeof(msg),
                     "cannot mutate outer variable '%s' in parallel for body: the parallel for "
                     "around this one runs it in every turn, and the element written is not "
                     "indexed by '%s'; use mutex for shared state (E0208)",
                     name, loop->var_name ? loop->var_name : "?");
            emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, at->span, msg);
            continue;
        }
        if (t.var_written) {
            snprintf(msg, sizeof(msg),
                     "cannot mutate outer variable '%s' in parallel for body: the body assigns "
                     "the loop variable '%s', so the element written is not the turn's own; "
                     "use mutex for shared state (E0208)",
                     name, loop->var_name ? loop->var_name : "?");
            emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, at->span, msg);
            continue;
        }
        arrpush(t.writes, tw);
    }
    if (arrlen(t.writes) > 0) {
        Iron_Visitor v = { .ctx = &t, .visit_node = turn_elements_visit, .post_visit = NULL };
        iron_ast_walk(loop->body, &v);
    }
    arrfree(t.writes);
}

/* ── One value under two names of a function (#2305) ────────────────────────
 *
 * The rule above knows a value by its root binding. Two roots a function
 * is given are two values in its body, and one when its caller makes them
 * so: `b.run2(b)` makes `self` and the parameter one object, and
 * `self.xs[i] = o.xs[0]` in a parallel `for` of `run2` is then the write of
 * a turn's own element beside the read of another turn's. Nothing in
 * `run2` is wrong for any other argument, so the fact belongs to the call.
 *
 * A *turn fact* of a function is a pair the rule above would have compared
 * had the two roots been one: the own element a parallel `for` of the
 * function writes under one root its caller can name (the receiver, a
 * parameter, a global), and a use in the body of that loop under another.
 * At a call each fact of the function called is placed through the
 * receiver and the arguments. When the two places then have one root, the
 * comparison of the rule above is made on them, and the call is E0208 when
 * the use may reach another turn's element. When they still have two roots
 * that the caller's own callers can name, the pair is a fact of the caller.
 *
 * What a caller makes one is memory, and a parameter that is not `var`, as
 * the receiver of a `readonly` or `pure` method, is given a copy of the
 * value: its own bytes, sharing what the value keeps elsewhere (the
 * elements of a list, the object behind a handle). So a place is kept with
 * the step at which it was copied, and the use reaches what the turns
 * write only when the written element lies behind a step out of the value
 * (`heap`) at or below the last copy. A fixed array in an object given by
 * value is a snapshot; a list in it is the caller's list. */

enum { TF_FIELD, TF_INDEX, TF_ELEM, TF_DEREF };

typedef struct {
    uint8_t            kind;
    bool               heap;    /* what it reaches lies outside the bytes of what it steps from */
    bool               turn;    /* `[i]`, with `i` the variable of the fact's loop */
    bool               lit;     /* an index that is an integer literal */
    bool               view;    /* an index into a view: `heap` is what the view is of, once known */
    unsigned long long val;
    const char        *field;
    const char        *key;     /* TF_INDEX: the literal text that is the key of a map, or NULL */
} TurnStep;

enum { TR_NONE, TR_SELF, TR_PARAM, TR_GLOBAL, TR_LOCAL };

#define TURN_REF_MAX 24

typedef struct {
    int         root;     /* TR_* */
    int         param;    /* TR_PARAM: its index among the parameters after the receiver */
    const void *id;       /* TR_GLOBAL: the declaration; TR_LOCAL: the symbol */
    const char *name;
    bool        handle;   /* the root holds a handle or a pointer, not the value */
    bool        view;     /* the root holds a view */
    bool        owns;     /* a use: the value at its end is not plain data, so a copy of it
                           * shares memory with what it was copied from; a write: the
                           * same of the own element */
    TurnStep   *step;     /* of the arena */
    int         n;
    int         copy;     /* steps above the last copy of the value; -1: never copied */
    bool        wild;     /* cut at TURN_REF_MAX steps: only its first steps are known */
} TurnRef;

typedef struct {
    TurnRef     w, u;
    int         d;        /* the step of `w` that is `[i]` */
    bool        is_len;
    Iron_Span   use_span;
    const char *wtext, *utext;   /* as written in the function that has the loop */
    const char *origin;          /* that function */
} TurnFact;

typedef struct TurnFactsOf { Iron_Node *key; TurnFact *value; } TurnFactsOf;

static const Iron_Type *turn_strip_nullable(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t;
}

static bool turn_type_is_handle(const Iron_Type *t) {
    t = turn_strip_nullable(t);
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_PTR);
}

/* The elements of a fixed array and of a bounded vector lie in the value;
 * those of anything else that is indexed do not. */
static bool turn_elements_inline(const Iron_Type *t) {
    t = turn_strip_nullable(t);
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size != -1;
}

static const Iron_Type *turn_expr_type(const Iron_Node *n) {
    return n ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
}

/* A value whose bytes are all of it: a number, a Bool, and an object, a
 * fixed array, a bounded vector, a tuple, an optional or an enum made of
 * such values only, with no `drop` or `copy` block. A copy of anything
 * else may share memory with what it was copied from: the compiled call
 * gives a value that owns a list as its bytes, with the bytes of every
 * string, optional and enum payload in it still the caller's (#2305). */
static bool turn_type_plain(ConcurrencyCtx *ctx, const Iron_Type *t, const Iron_Type **path, int depth) {
    if (!t || depth >= 16) return false;
    for (int i = 0; i < depth; i++)
        if (path[i] == t) return false;
    path[depth] = t;
    switch (t->kind) {
        case IRON_TYPE_INT: case IRON_TYPE_INT8: case IRON_TYPE_INT16: case IRON_TYPE_INT32:
        case IRON_TYPE_INT64: case IRON_TYPE_UINT: case IRON_TYPE_UINT8: case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32: case IRON_TYPE_UINT64: case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT32:
        case IRON_TYPE_FLOAT64: case IRON_TYPE_BOOL: case IRON_TYPE_SIMD:
            return true;
        case IRON_TYPE_NULLABLE:
            return turn_type_plain(ctx, t->nullable.inner, path, depth + 1);
        case IRON_TYPE_ARRAY:
            return t->array.size != -1 && turn_type_plain(ctx, t->array.elem, path, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (!turn_type_plain(ctx, t->tuple.elem_types[i], path, depth + 1)) return false;
            return true;
        case IRON_TYPE_ENUM: {
            if (!t->enu.decl) return false;
            if (!t->enu.decl->has_payloads) return true;
            if (!t->enu.variant_payload_types || iron_type_enum_has_boxed_payload(t)) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                Iron_EnumVariant *ev = (Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev) return false;
                if (ev->payload_count > 0 && !t->enu.variant_payload_types[v]) return false;
                for (int k = 0; k < ev->payload_count; k++)
                    if (!turn_type_plain(ctx, t->enu.variant_payload_types[v][k], path, depth + 1))
                        return false;
            }
            return true;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || !od->name || od->is_nocopy || t->object.elem || iron_type_is_shared_handle(t) ||
                iron_type_lent_part(t) || iron_type_nocopy_part(t))
                return false;
            if (!ctx->methods)
                ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
            int mn = 0;
            Iron_MethodDecl **ms = iron_method_index_type_methods(ctx->methods, od->name, &mn);
            for (int i = 0; i < mn; i++)
                if (ms[i] && (ms[i]->is_drop || ms[i]->is_copy)) return false;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
                if (!turn_type_plain(ctx, ft, path, depth + 1)) return false;
            }
            return true;
        }
        case IRON_TYPE_STRING: case IRON_TYPE_INTERFACE: case IRON_TYPE_FUNC: case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC: case IRON_TYPE_PTR: case IRON_TYPE_VIEW: case IRON_TYPE_GENERIC_PARAM:
        case IRON_TYPE_VOID: case IRON_TYPE_NULL: case IRON_TYPE_ERROR:
            return false;
    }
    return false;
}

static bool turn_type_shares(ConcurrencyCtx *ctx, const Iron_Type *t) {
    const Iron_Type *path[16];
    return !turn_type_plain(ctx, t, path, 0);
}

static void turn_step_deref(TurnStep **out, const Iron_Type *from) {
    if (!turn_type_is_handle(from)) return;
    TurnStep st = { .kind = TF_DEREF, .heap = true };
    arrpush(*out, st);
}

static void turn_step_literal(TurnStep *st, const Iron_Node *lit) {
    const char *x = ((const Iron_IntLit *)lit)->value;
    char *end = NULL;
    errno = 0;
    unsigned long long v = x && *x ? strtoull(x, &end, 10) : 0;
    if (x && *x && !errno && end && !*end) {
        st->lit = true;
        st->val = v;
    }
}

/* The steps of one node of a place: a field, an index, the element of a
 * loop (`loop` is the loop the turn flags are of, or NULL). */
static void turn_step_push(TurnStep **out, const Iron_Node *step, const Iron_ForStmt *loop) {
    TurnStep st;
    memset(&st, 0, sizeof(st));
    if (step->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)step;
        const Iron_Type *ot = turn_expr_type(fa->object);
        if (turn_type_is_handle(ot)) {
            turn_step_deref(out, ot);
        } else if (fa->is_auto_deref) {
            TurnStep dr = { .kind = TF_DEREF, .heap = true };
            arrpush(*out, dr);
        }
        st.kind = TF_FIELD;
        st.field = fa->field ? fa->field : "";
    } else if (step->kind == IRON_NODE_INDEX) {
        const Iron_IndexExpr *ix = (const Iron_IndexExpr *)step;
        const Iron_Type *ot = turn_expr_type(ix->object);
        turn_step_deref(out, ot);
        ot = turn_strip_nullable(ot);
        st.kind = TF_INDEX;
        st.heap = !turn_elements_inline(ot);
        st.view = ot && ot->kind == IRON_TYPE_VIEW;
        st.turn = loop && step_is_turn(step, loop);
        /* The positions of a view are not those of what it is a view of. */
        if (ix->index && ix->index->kind == IRON_NODE_INT_LIT && ot && ot->kind == IRON_TYPE_ARRAY)
            turn_step_literal(&st, ix->index);
    } else if (step->kind == IRON_NODE_FOR) {
        const Iron_ForStmt *fs = (const Iron_ForStmt *)step;
        const Iron_Type *ot = turn_expr_type(fs->iterable);
        turn_step_deref(out, ot);
        ot = turn_strip_nullable(ot);
        st.kind = TF_ELEM;
        st.heap = !turn_elements_inline(ot);
        st.view = ot && ot->kind == IRON_TYPE_VIEW;
    } else {
        /* `xs.get(k)`: an element; the turn's own when the list lends it
         * and `k` is the loop variable. */
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)step;
        const Iron_Type *ot = turn_expr_type(mc->object);
        turn_step_deref(out, ot);
        ot = turn_strip_nullable(ot);
        st.kind = TF_INDEX;
        st.heap = !turn_elements_inline(ot);
        st.view = ot && ot->kind == IRON_TYPE_VIEW;
        st.turn = loop && step_is_turn(step, loop);
        if (mc->arg_count == 1 && mc->args[0] && mc->args[0]->kind == IRON_NODE_INT_LIT && ot &&
            (ot->kind == IRON_TYPE_ARRAY || is_map_value(step)))
            turn_step_literal(&st, mc->args[0]);
        if (is_map_value(step) && mc->args[0] && mc->args[0]->kind == IRON_NODE_STRING_LIT)
            st.key = ((const Iron_StringLit *)mc->args[0])->value;
    }
    arrpush(*out, st);
}

static bool turn_decl_is_global(ConcurrencyCtx *ctx, const Iron_Node *d) {
    if (!d || !ctx->program || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL))
        return false;
    for (int i = 0; i < ctx->program->decl_count; i++)
        if (ctx->program->decls[i] == d) return true;
    return false;
}

/* What the root identifier of a place is to the function `decl`. */
static void turn_ref_root(ConcurrencyCtx *ctx, Iron_Node *decl, const Iron_Node *root, TurnRef *r) {
    const Iron_Ident *id = (const Iron_Ident *)root;
    const Iron_Symbol *sym = id->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    memset(r, 0, sizeof(*r));
    r->root = TR_LOCAL;
    r->id = sym ? (const void *)sym : (const void *)root;
    r->name = id->name ? id->name : "?";
    r->copy = -1;
    const Iron_Type *ty = id->resolved_type ? id->resolved_type : (sym ? sym->type : NULL);
    r->handle = turn_type_is_handle(ty);
    /* A view is where the list it was made of is: nothing is copied. */
    const Iron_Type *st = turn_strip_nullable(ty);
    r->view = st && st->kind == IRON_TYPE_VIEW;
    /* A value that is, or holds, one that is never copied is given by its
     * address whatever the parameter says. */
    bool by_address = r->view || (ty && iron_type_lent_part(ty) != NULL);
    Iron_Node **params = NULL;
    int count = 0, recv = 0;
    bool self_copied = false, is_method = false;
    if (decl && decl->kind == IRON_NODE_METHOD_DECL) {
        Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
        params = md->params;
        count = md->param_count;
        recv = iron_method_recv_count(md);
        self_copied = md->is_readonly || md->is_pure;
        is_method = !md->is_static;
    } else if (decl && decl->kind == IRON_NODE_FUNC_DECL) {
        params = ((Iron_FuncDecl *)decl)->params;
        count = ((Iron_FuncDecl *)decl)->param_count;
    }
    for (int k = 0; d && k < count; k++) {
        if (params[k] != d) continue;
        const Iron_Param *p = (const Iron_Param *)d;
        if (k < recv) {
            r->root = TR_SELF;
            r->copy = self_copied && !by_address ? 0 : -1;
        } else {
            r->root = TR_PARAM;
            r->param = k - recv;
            r->copy = p->kind == IRON_NODE_PARAM && (p->is_var || by_address) ? -1 : 0;
        }
        return;
    }
    if (is_method && d == decl && id->name && strcmp(id->name, "self") == 0) {
        r->root = TR_SELF;
        r->copy = self_copied ? 0 : -1;
        return;
    }
    if (turn_decl_is_global(ctx, d)) {
        r->root = TR_GLOBAL;
        r->id = d;
    }
}

static bool turn_ref_same_root(const TurnRef *a, const TurnRef *b) {
    if (a->root != b->root) return false;
    if (a->root == TR_PARAM) return a->param == b->param;
    if (a->root == TR_GLOBAL || a->root == TR_LOCAL) return a->id == b->id;
    return a->root == TR_SELF;
}

static bool turn_step_same(const TurnStep *a, const TurnStep *b) {
    if (a->kind != b->kind || a->heap != b->heap || a->turn != b->turn || a->lit != b->lit ||
        a->view != b->view)
        return false;
    if (a->lit && a->val != b->val) return false;
    if (!a->key != !b->key || (a->key && strcmp(a->key, b->key) != 0)) return false;
    if (a->kind == TF_FIELD) return strcmp(a->field, b->field) == 0;
    return true;
}

static bool turn_ref_same(const TurnRef *a, const TurnRef *b) {
    if (!turn_ref_same_root(a, b) || a->n != b->n || a->copy != b->copy || a->wild != b->wild ||
        a->owns != b->owns)
        return false;
    for (int k = 0; k < a->n; k++)
        if (!turn_step_same(&a->step[k], &b->step[k])) return false;
    return true;
}

/* Keep the steps gathered in `st` (stb_ds, freed here) in the arena. */
static bool turn_ref_keep(ConcurrencyCtx *ctx, TurnRef *r, TurnStep *st) {
    int n = (int)arrlen(st);
    if (n > TURN_REF_MAX) {
        n = TURN_REF_MAX;
        r->wild = true;
    }
    r->n = n;
    /* (a copy below the steps that are known: at the last of them) */
    if (r->copy > n) r->copy = n;
    r->step = NULL;
    if (n > 0) {
        r->step = iron_arena_alloc(ctx->arena, sizeof(TurnStep) * (size_t)n, _Alignof(TurnStep));
        if (r->step) memcpy(r->step, st, sizeof(TurnStep) * (size_t)n);
    }
    arrfree(st);
    return n == 0 || r->step != NULL;
}

/* The place as it reads: `self.xs[i]`, `o.rows[0]`, `g.xs[..]`. */
static const char *turn_ref_text(ConcurrencyCtx *ctx, const TurnRef *r, const char *var) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    iron_strbuf_appendf(&sb, "%s", r->name ? r->name : "?");
    for (int k = 0; k < r->n; k++) {
        const TurnStep *st = &r->step[k];
        if (st->kind == TF_FIELD) iron_strbuf_appendf(&sb, ".%s", st->field);
        else if (st->kind == TF_INDEX && st->turn) iron_strbuf_appendf(&sb, "[%s]", var ? var : "i");
        else if (st->kind == TF_INDEX && st->key) iron_strbuf_appendf(&sb, "[\"%s\"]", st->key);
        else if (st->kind == TF_INDEX && st->lit) iron_strbuf_appendf(&sb, "[%llu]", st->val);
        else if (st->kind == TF_INDEX || st->kind == TF_ELEM) iron_strbuf_appendf(&sb, "[..]");
    }
    const char *text = iron_arena_strdup(ctx->arena, sb.data ? sb.data : "?", sb.data ? sb.len : 1);
    iron_strbuf_free(&sb);
    return text ? text : "?";
}

/* (an instance of a generic is named `two__Int`: as written, `two`) */
static void turn_cut_instance(char *name) {
    char *at = strstr(name, "__");
    if (at && at != name) *at = '\0';
}

static const char *turn_decl_name(ConcurrencyCtx *ctx, const Iron_Node *decl) {
    char buf[200], type[96], method[96];
    if (decl && decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        snprintf(type, sizeof(type), "%s", md->type_name ? md->type_name : "?");
        snprintf(method, sizeof(method), "%s", md->method_name ? md->method_name : "?");
        turn_cut_instance(type);
        turn_cut_instance(method);
        snprintf(buf, sizeof(buf), "%s.%s", type, method);
    } else if (decl && decl->kind == IRON_NODE_FUNC_DECL) {
        snprintf(buf, sizeof(buf), "%s", ((const Iron_FuncDecl *)decl)->name
                                             ? ((const Iron_FuncDecl *)decl)->name : "?");
        turn_cut_instance(buf);
    } else {
        snprintf(buf, sizeof(buf), "?");
    }
    const char *text = iron_arena_strdup(ctx->arena, buf, strlen(buf));
    return text ? text : "?";
}

/* Know less of a place: its first `keep` steps. */
static bool turn_ref_widen(ConcurrencyCtx *ctx, TurnRef *r, int keep) {
    int n = r->n < keep ? r->n : keep;
    TurnStep *st = n > 0 ? iron_arena_alloc(ctx->arena, sizeof(TurnStep) * (size_t)n, _Alignof(TurnStep))
                         : NULL;
    if (n > 0 && !st) return false;
    for (int k = 0; k < n; k++) st[k] = r->step[k];
    if (n < r->n) r->wild = true;
    r->step = st;
    r->n = n;
    if (r->copy > n) r->copy = n;
    return true;
}

/* A function that calls itself with a longer place each time (`visit(
 * n.kids[0], o)`, `visit(n.kids[1], o)`) has a fact for every path, all
 * of one loop's pair (`wtext`, `utext`: the strings of the fact the loop
 * gave). Past TURN_FACTS_EXACT facts of one pair a new one is kept by its
 * first steps only, and past TURN_FACTS_MAX by its roots: fewer things
 * are known apart, never more, and the facts of a function are few. */
#define TURN_FACTS_EXACT 8
#define TURN_FACTS_MAX   32

/* Add `f` to the facts of `decl`; false when it has it. */
static bool turn_fact_add(ConcurrencyCtx *ctx, Iron_Node *decl, const TurnFact *given) {
    ptrdiff_t at = hmgeti(ctx->turn_facts, decl);
    TurnFact *list = at >= 0 ? ctx->turn_facts[at].value : NULL;
    TurnFact wide = *given;
    const TurnFact *f = given;
    int same = 0;
    for (ptrdiff_t i = 0; i < arrlen(list); i++)
        if (list[i].wtext == given->wtext && list[i].utext == given->utext) same++;
    if (same >= TURN_FACTS_EXACT) {
        int keep = same >= TURN_FACTS_MAX ? 0 : 4;
        if (!turn_ref_widen(ctx, &wide.w, keep) || !turn_ref_widen(ctx, &wide.u, keep)) return false;
        if (wide.w.wild) wide.d = -1;
        f = &wide;
    }
    for (ptrdiff_t i = 0; i < arrlen(list); i++)
        if (list[i].d == f->d && list[i].is_len == f->is_len && turn_ref_same(&list[i].w, &f->w) &&
            turn_ref_same(&list[i].u, &f->u))
            return false;
    arrpush(list, *f);
    hmput(ctx->turn_facts, decl, list);
    ctx->turn_fact_count++;
    return true;
}

/* A use in the body of a parallel `for` (`steps`: its place, with the
 * variable of a loop over a place replaced by that place) beside the own
 * elements the loop writes under other roots. */
static void turn_fact_record(TurnElements *t, Iron_Node *use, Iron_Node *root, Iron_Node **steps,
                             bool is_len) {
    ConcurrencyCtx *ctx = t->ctx;
    if (!ctx->cur_decl || !root) return;
    TurnRef u;
    bool have_u = false;
    for (ptrdiff_t w = 0; w < arrlen(t->writes); w++) {
        const TurnWrite *tw = &t->writes[w];
        if (use == tw->at || same_root(root, tw->place.root)) continue;
        if (!have_u) {
            turn_ref_root(ctx, ctx->cur_decl, root, &u);
            if (u.root == TR_LOCAL) return;
            have_u = true;
        }
        TurnFact f;
        memset(&f, 0, sizeof(f));
        turn_ref_root(ctx, ctx->cur_decl, tw->place.root, &f.w);
        if (f.w.root == TR_LOCAL || (f.w.root == TR_GLOBAL && u.root == TR_GLOBAL)) continue;
        f.u = u;
        TurnStep *ws = NULL, *us = NULL;
        f.d = -1;
        for (int k = 0; k < tw->place.n; k++) {
            turn_step_push(&ws, tw->place.step[k], t->loop);
            if (k == tw->d) f.d = (int)arrlen(ws) - 1;
        }
        for (ptrdiff_t k = 0; k < arrlen(steps); k++) turn_step_push(&us, steps[k], t->loop);
        bool ok = turn_ref_keep(ctx, &f.w, ws);
        ok = turn_ref_keep(ctx, &f.u, us) && ok;
        if (!ok) {
            emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, use->span,
                     "out of memory while checking the elements a parallel for body uses (E0208)");
            return;
        }
        if (f.w.wild) f.d = -1;
        f.is_len = is_len;
        /* A copy of the written element, or of a part of it, is apart from
         * it only when nothing in it lies outside its bytes; a copy of a
         * value around the element holds a copy of the element. */
        f.u.owns = turn_type_shares(ctx, turn_expr_type(use));
        f.w.owns = turn_type_shares(ctx, turn_expr_type(tw->d >= 0 && tw->d < tw->place.n
                                                        ? tw->place.step[tw->d] : tw->at));
        f.use_span = use->span;
        f.wtext = turn_ref_text(ctx, &f.w, t->loop->var_name);
        f.utext = turn_ref_text(ctx, &f.u, t->loop->var_name);
        f.origin = turn_decl_name(ctx, ctx->cur_decl);
        turn_fact_add(ctx, ctx->cur_decl, &f);
    }
}

/* The place an argument is, for the function `ctx->cur_decl` that makes
 * the call: false for a value of its own (a call's result, a literal, a
 * copy), which is one with nothing. `*sliced`: it is a part of a view,
 * whose positions are not those of what the view is of. */
static bool turn_arg_ref(ConcurrencyCtx *ctx, Iron_Node *arg, TurnRef *out, TurnStep **steps, int depth,
                         bool *address, bool *sliced) {
    if (!arg || depth > 64) return false;
    switch ((int)arg->kind) {
        case IRON_NODE_UNARY: {
            /* The address of a place, taken for a pointer parameter: the
             * place. */
            Iron_Node *operand = ((Iron_UnaryExpr *)arg)->operand;
            if (!address || depth > 0 || !operand || !turn_type_is_handle(turn_expr_type(arg)) ||
                turn_type_is_handle(turn_expr_type(operand)))
                return false;
            *address = true;
            return turn_arg_ref(ctx, operand, out, steps, depth + 1, NULL, sliced);
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)arg;
            const Iron_Type *rt = turn_strip_nullable(turn_expr_type(mc->object));
            const Iron_Type *vt = turn_strip_nullable(turn_expr_type(arg));
            /* A view made of a list, an array or a view: where that is. */
            bool view = mc->method && rt && vt && vt->kind == IRON_TYPE_VIEW &&
                        (rt->kind == IRON_TYPE_ARRAY || rt->kind == IRON_TYPE_VIEW);
            if (!view && !iron_is_lending_getter(arg)) return false;
            if (!turn_arg_ref(ctx, mc->object, out, steps, depth + 1, NULL, sliced)) return false;
            if (!view) {
                turn_step_push(steps, arg, NULL);
            } else if (mc->arg_count != 0 || (strcmp(mc->method, "view") != 0 &&
                                              strcmp(mc->method, "view_mut") != 0 &&
                                              strcmp(mc->method, "as_view") != 0)) {
                *sliced = true;
            }
            return true;
        }
        case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX: {
            Iron_Node *object = arg->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)arg)->object
                                                                    : ((Iron_IndexExpr *)arg)->object;
            if (!turn_arg_ref(ctx, object, out, steps, depth + 1, NULL, sliced)) return false;
            turn_step_push(steps, arg, NULL);
            /* (an index into a part of a view is not the index it reads as) */
            if (*sliced && arg->kind == IRON_NODE_INDEX) (*steps)[arrlen(*steps) - 1].lit = false;
            return true;
        }
        case IRON_NODE_IDENT: {
            const Iron_ForStmt *fs = element_loop_of(arg);
            if (!fs) {
                turn_ref_root(ctx, ctx->cur_decl, arg, out);
                return true;
            }
            if (!turn_arg_ref(ctx, fs->iterable, out, steps, depth + 1, NULL, sliced)) return false;
            turn_step_push(steps, (const Iron_Node *)fs, NULL);
            return true;
        }
        default:
            return false;
    }
}

/* The place `p` of a function called, in the function that calls it:
 * `*base` receives the number of steps the argument gave. */
static bool turn_ref_at_call(ConcurrencyCtx *ctx, const TurnRef *p, Iron_Node *recv, Iron_Node **args,
                             int argc, TurnRef *out, int *base, bool *sliced) {
    *base = 0;
    *sliced = false;
    if (p->root == TR_GLOBAL) {
        *out = *p;
        return true;
    }
    Iron_Node *a = p->root == TR_SELF ? recv : (p->param < argc ? args[p->param] : NULL);
    TurnStep *st = NULL;
    bool address = false;
    *sliced = false;
    if (!a || !turn_arg_ref(ctx, a, out, &st, 0, &address, sliced)) {
        arrfree(st);
        return false;
    }
    /* A handle given where the function has the object. */
    if (!p->handle) turn_step_deref(&st, turn_expr_type(a));
    *base = (int)arrlen(st);
    int from = 0;
    int copy = p->copy;
    if (address) {
        /* The pointer is to the place itself: its step out of the pointer
         * is no step, and nothing was copied. */
        if (p->n > 0 && p->step[0].kind == TF_DEREF) {
            from = 1;
            *base -= 1;
        }
        /* (a copy the function made of what the pointer is to stays one) */
        if (from == 0 || copy < 1) copy = -1;
    }
    for (int k = from; k < p->n; k++) arrpush(st, p->step[k]);
    /* What a view is of is known here: a list, or an array that lies in
     * the value. */
    const Iron_Node *of = a;
    while (of->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)of)->object &&
           turn_strip_nullable(turn_expr_type(of)) &&
           turn_strip_nullable(turn_expr_type(of))->kind == IRON_TYPE_VIEW)
        of = ((const Iron_MethodCallExpr *)of)->object;
    const Iron_Type *at = turn_strip_nullable(turn_expr_type(of));
    if (p->view && p->n > 0 && at && at->kind == IRON_TYPE_ARRAY) {
        TurnStep *first = &st[arrlen(st) - p->n];
        if (first->view) {
            first->heap = !turn_elements_inline(at);
            first->view = false;
        }
    }
    /* A part of a view: the index into it is another index of the whole. */
    if (*sliced && p->view && p->n > 0) {
        TurnStep *first = &st[arrlen(st) - p->n];
        first->lit = false;
        first->turn = false;
    }
    out->copy = copy >= 0 ? *base + copy : out->copy;
    out->wild = p->wild;
    out->owns = p->owns;
    return turn_ref_keep(ctx, out, st);
}

static bool turn_steps_apart(const TurnStep *a, const TurnStep *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == TF_FIELD) return strcmp(a->field, b->field) != 0;
    if (a->kind != TF_INDEX) return false;
    if (a->key && b->key) return strcmp(a->key, b->key) != 0;
    return a->lit && b->lit && a->val != b->val;
}

/* May the use `u` reach an element another turn writes as `w`? Both have
 * one root. The three ways apart are those of the rule above. */
static bool turn_fact_hits(const TurnRef *w, int d, const TurnRef *u, bool is_len) {
    if (d >= 0 && !u->wild) {
        if (u->n > d && u->step[d].turn) return false;
        if (is_len && u->n <= d) return false;
    }
    for (int k = 0; k < w->n && k < u->n; k++)
        if (turn_steps_apart(&w->step[k], &u->step[k])) return false;
    int copied = w->copy > u->copy ? w->copy : u->copy;
    if (copied < 0 || w->wild || u->wild) return true;
    /* Below the last copy the two are one memory where a step leaves the
     * bytes: on the way to the written element, or under it, where the
     * use reads what the element owns and the write replaces or moves. */
    for (int k = copied; k < w->n || k < u->n; k++)
        if (k < w->n ? w->step[k].heap : u->step[k].heap) return true;
    if (is_len) return false;
    return u->n >= w->n ? u->owns : w->owns;
}

static const char *turn_root_words(const TurnRef *r, char *buf, size_t size) {
    if (r->root == TR_SELF) snprintf(buf, size, "its receiver");
    else if (r->root == TR_GLOBAL) snprintf(buf, size, "the global '%s'", r->name);
    else snprintf(buf, size, "its parameter '%s'", r->name);
    return buf;
}

/* The facts of `callee` at one call of it in ctx->cur_decl, from the
 * `*done`th on (those before were placed here already). `recv` is NULL
 * for a new object. True when the caller gained a fact. */
static bool turn_call_facts(ConcurrencyCtx *ctx, Iron_Node *call, Iron_Node *callee, Iron_Node *recv,
                            Iron_Node **args, int argc, int *done) {
    ptrdiff_t at = hmgeti(ctx->turn_facts, callee);
    if (at < 0) return false;
    bool gained = false;
    ptrdiff_t first = *done;
    *done = (int)arrlen(ctx->turn_facts[at].value);
    /* (the list may move, and grow, when the caller is the callee: what
     * is added is placed when the callee comes up again) */
    for (ptrdiff_t i = first; i < *done; i++) {
        TurnFact f = ctx->turn_facts[at].value[i];
        TurnFact g = f;
        int wb = 0, ub = 0;
        bool wsliced = false, usliced = false;
        if (!turn_ref_at_call(ctx, &f.w, recv, args, argc, &g.w, &wb, &wsliced) ||
            !turn_ref_at_call(ctx, &f.u, recv, args, argc, &g.u, &ub, &usliced))
            continue;
        g.d = f.d >= 0 && !g.w.wild && !wsliced && wb + f.d < g.w.n ? wb + f.d : -1;
        if (!turn_ref_same_root(&g.w, &g.u)) {
            /* Two values here; one for a caller that makes them so. */
            if (g.w.root == TR_LOCAL || g.u.root == TR_LOCAL ||
                (g.w.root == TR_GLOBAL && g.u.root == TR_GLOBAL) || !ctx->cur_decl)
                continue;
            if (turn_fact_add(ctx, ctx->cur_decl, &g)) gained = true;
            at = hmgeti(ctx->turn_facts, callee);
            continue;
        }
        if (!turn_fact_hits(&g.w, g.d, &g.u, g.is_len)) continue;
        if (hmgeti(ctx->turn_reported, call) >= 0) continue;
        hmput(ctx->turn_reported, call, 1);
        /* `f(xs, xs)` for a `var` parameter is E0328 already. */
        bool said = false;
        for (int k = 0; !said && k < ctx->diags->count; k++) {
            const Iron_Diagnostic *dg = &ctx->diags->items[k];
            said = dg->code == IRON_ERR_LIST_IMPLICIT_COPY && dg->level == IRON_DIAG_ERROR &&
                   span_within(dg->span, call->span);
        }
        if (said) continue;
        const char *name = turn_decl_name(ctx, callee);
        char a[120], b[120], where[260], msg[900], label[200];
        if (strcmp(f.origin, name) == 0) snprintf(where, sizeof(where), "its parallel for");
        else snprintf(where, sizeof(where), "the parallel for of '%s', which it calls,", f.origin);
        snprintf(msg, sizeof(msg),
                 "cannot call '%s' here: %s and %s reach one value in this call ('%s'), and %s writes "
                 "'%s' in every turn while it uses '%s': another turn may be writing what that "
                 "reaches (E0208)",
                 name, turn_root_words(&f.w, a, sizeof(a)), turn_root_words(&f.u, b, sizeof(b)),
                 g.w.name ? g.w.name : "?", where, f.wtext, f.utext);
        snprintf(label, sizeof(label), "'%s' is given under two names", g.w.name ? g.w.name : "?");
        iron_diag_emit_labeled(ctx->diags, ctx->arena, IRON_DIAG_ERROR, IRON_ERR_PARALLEL_MUTATION,
                               call->span, iron_arena_strdup(ctx->arena, msg, strlen(msg)),
                               iron_arena_strdup(ctx->arena, label, strlen(label)), f.use_span,
                               "used here while every turn writes its own element", NULL,
                               "give the call a copy for the one it only reads (`x.copy()`), or two "
                               "different values");
    }
    return gained;
}

/* One call of the program: what may be called, by whom, with what. */
typedef struct {
    Iron_Node  *caller;    /* NULL in the value of a global */
    Iron_Node  *call;
    Iron_Node  *callee;
    Iron_Node  *recv;      /* NULL for a new object and a function */
    Iron_Node **args;
    int         argc;
    int         done;      /* facts of the callee placed at this call */
} TurnEdge;

typedef struct { Iron_Node *key; int *value; } TurnEdgesOf;

typedef struct {
    ConcurrencyCtx *ctx;
    TurnEdge       *edges;      /* stb_ds */
    TurnEdgesOf    *by_callee;  /* stb_ds hash map: the edges that call it */
} TurnCalls;

static void turn_edge(TurnCalls *tc, Iron_Node *call, Iron_Node *callee, Iron_Node *recv,
                      Iron_Node **args, int argc) {
    TurnEdge e = { tc->ctx->cur_decl, call, callee, recv, args, argc, 0 };
    ptrdiff_t at = hmgeti(tc->by_callee, callee);
    int *list = at >= 0 ? tc->by_callee[at].value : NULL;
    arrpush(list, (int)arrlen(tc->edges));
    hmput(tc->by_callee, callee, list);
    arrpush(tc->edges, e);
}

static void turn_call_methods(TurnCalls *tc, Iron_Node *call, const char *type_name, const char *method,
                              Iron_Node *recv, Iron_Node **args, int argc, bool on_type) {
    ConcurrencyCtx *ctx = tc->ctx;
    int count = 0;
    Iron_MethodDecl **mds = iron_method_index_methods(ctx->methods, type_name, method, &count);
    for (int i = 0; i < count; i++) {
        Iron_MethodDecl *md = mds[i];
        if (!md) continue;
        Iron_Node *r = recv;
        Iron_Node **a = args;
        int n = argc;
        if (on_type) {
            /* `T.m(x, ...)`: a method called on its first argument; a
             * `static func` and an `init` have no receiver given. */
            r = NULL;
            if (!md->is_static && !md->is_init && argc > 0) {
                r = args[0];
                a = args + 1;
                n = argc - 1;
            }
        }
        turn_edge(tc, call, (Iron_Node *)md, r, a, n);
    }
}

static bool turn_calls_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnCalls *tc = (TurnCalls *)v->ctx;
    ConcurrencyCtx *ctx = tc->ctx;
    if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *ce = (Iron_CallExpr *)n;
        if (!ce->callee || ce->callee->kind != IRON_NODE_IDENT) return true;
        Iron_Ident *id = (Iron_Ident *)ce->callee;
        const Iron_Symbol *sym = id->resolved_sym;
        if (!sym) return true;
        if (sym->sym_kind == IRON_SYM_TYPE && id->name) {
            int count = 0;
            Iron_MethodDecl **inits = iron_method_index_inits(ctx->methods, id->name, &count);
            for (int i = 0; i < count; i++)
                if (inits[i]) turn_edge(tc, n, (Iron_Node *)inits[i], NULL, ce->args, ce->arg_count);
        } else if (sym->decl_node && sym->decl_node->kind == IRON_NODE_FUNC_DECL) {
            turn_edge(tc, n, sym->decl_node, NULL, ce->args, ce->arg_count);
        } else if (sym->decl_node && sym->decl_node->kind == IRON_NODE_VAL_DECL &&
                   ((Iron_ValDecl *)sym->decl_node)->init &&
                   ((Iron_ValDecl *)sym->decl_node)->init->kind == IRON_NODE_LAMBDA) {
            /* (for the parameters whose closures the turns run) */
            turn_edge(tc, n, ((Iron_ValDecl *)sym->decl_node)->init, NULL, ce->args, ce->arg_count);
        }
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        Iron_ConstructExpr *ce = (Iron_ConstructExpr *)n;
        int count = 0;
        Iron_MethodDecl **inits = ce->type_name
                                      ? iron_method_index_inits(ctx->methods, ce->type_name, &count)
                                      : NULL;
        for (int i = 0; i < count; i++)
            if (inits[i]) turn_edge(tc, n, (Iron_Node *)inits[i], NULL, ce->args, ce->arg_count);
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
        if (!mc->object || !mc->method) return true;
        if (mc->object->kind == IRON_NODE_IDENT && ((Iron_Ident *)mc->object)->resolved_sym &&
            ((Iron_Ident *)mc->object)->resolved_sym->sym_kind == IRON_SYM_TYPE) {
            if (((Iron_Ident *)mc->object)->name)
                turn_call_methods(tc, n, ((Iron_Ident *)mc->object)->name, mc->method, NULL, mc->args,
                                  mc->arg_count, true);
            return true;
        }
        const Iron_Type *t = turn_strip_nullable(turn_expr_type(mc->object));
        if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC))
            t = turn_strip_nullable(t->rc.inner);
        else if (t && t->kind == IRON_TYPE_PTR)
            t = turn_strip_nullable(t->ptr.pointee);
        if (t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name) {
            turn_call_methods(tc, n, t->object.decl->name, mc->method, mc->object, mc->args,
                              mc->arg_count, false);
        } else if (t && t->kind == IRON_TYPE_INTERFACE && t->interface.decl && t->interface.decl->name) {
            /* Every method that may be the one called. */
            int count = 0;
            Iron_ObjectDecl **impls =
                iron_method_index_implementors(ctx->methods, t->interface.decl->name, &count);
            for (int i = 0; i < count; i++)
                if (impls[i] && impls[i]->name)
                    turn_call_methods(tc, n, impls[i]->name, mc->method, mc->object, mc->args,
                                      mc->arg_count, false);
        } else if (t && t->kind != IRON_TYPE_ARRAY && t->kind != IRON_TYPE_ERROR) {
            /* A method a `patch object` gave a type that is no object. */
            const char *tn = iron_type_to_string(t, ctx->arena);
            if (tn)
                turn_call_methods(tc, n, tn, mc->method, mc->object, mc->args, mc->arg_count, false);
        }
    }
    return true;
}

/* Place the turn facts at every call of the program, until no function
 * gains one. Run when some parallel `for` gave a fact. */
static void check_turn_facts(ConcurrencyCtx *ctx) {
    if ((ctx->turn_fact_count == 0 && !arrlen(ctx->turn_params)) || !ctx->program) return;
    if (!ctx->methods)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    TurnCalls tc = { ctx, NULL, NULL };
    Iron_Visitor v = { .ctx = &tc, .visit_node = turn_calls_visit, .post_visit = NULL };
    for (int i = 0; i < ctx->program->decl_count; i++) {
        Iron_Node *decl = ctx->program->decls[i];
        if (!decl) continue;
        Iron_Node *body = NULL;
        ctx->cur_decl = NULL;
        if (decl->kind == IRON_NODE_FUNC_DECL) {
            body = ((Iron_FuncDecl *)decl)->body;
            ctx->cur_decl = decl;
        } else if (decl->kind == IRON_NODE_METHOD_DECL) {
            body = ((Iron_MethodDecl *)decl)->body;
            ctx->cur_decl = decl;
        } else if (decl->kind == IRON_NODE_VAL_DECL) {
            body = ((Iron_ValDecl *)decl)->init;
        } else if (decl->kind == IRON_NODE_VAR_DECL) {
            body = ((Iron_VarDecl *)decl)->init;
        }
        if (body) iron_ast_walk(body, &v);
    }
    /* The functions whose facts are new: those a loop gave one, then the
     * callers that gained one. A function has at most TURN_FACTS_MAX
     * facts of one loop's pair and one more for each pair of its roots,
     * so the list empties. */
    Iron_Node **work = NULL;
    struct { Iron_Node *key; char value; } *queued = NULL;
    for (ptrdiff_t i = 0; i < hmlen(ctx->turn_facts); i++) {
        arrpush(work, ctx->turn_facts[i].key);
        hmput(queued, ctx->turn_facts[i].key, 1);
    }
    while (arrlen(work) > 0 && !iron_cancel_requested(ctx->cancel_flag)) {
        Iron_Node *callee = arrpop(work);
        (void)hmdel(queued, callee);
        ptrdiff_t at = hmgeti(tc.by_callee, callee);
        if (at < 0) continue;
        int *list = tc.by_callee[at].value;
        for (ptrdiff_t i = 0; i < arrlen(list); i++) {
            TurnEdge *e = &tc.edges[list[i]];
            ctx->cur_decl = e->caller;
            if (turn_call_facts(ctx, e->call, e->callee, e->recv, e->args, e->argc, &e->done) &&
                hmgeti(queued, e->caller) < 0) {
                arrpush(work, e->caller);
                hmput(queued, e->caller, 1);
            }
        }
    }
    /* A parameter whose closure the turns run: what each call gives it.
     * A call that gives the caller's own parameter adds that one. */
    for (ptrdiff_t k = 0; k < arrlen(ctx->turn_params) && !iron_cancel_requested(ctx->cancel_flag); k++) {
        TurnParam tp = ctx->turn_params[k];
        ptrdiff_t at = hmgeti(tc.by_callee, tp.decl);
        for (ptrdiff_t i = 0; at >= 0 && i < arrlen(tc.by_callee[at].value); i++) {
            const TurnEdge *e = &tc.edges[tc.by_callee[at].value[i]];
            ctx->cur_decl = e->caller;
            if (tp.index < e->argc) check_closure_given(ctx, e->call, e->args[tp.index], &tp);
        }
    }
    ctx->cur_decl = NULL;
    arrfree(work);
    hmfree(queued);
    for (ptrdiff_t i = 0; i < hmlen(tc.by_callee); i++) arrfree(tc.by_callee[i].value);
    hmfree(tc.by_callee);
    arrfree(tc.edges);
}

static void turn_facts_free(ConcurrencyCtx *ctx) {
    for (ptrdiff_t i = 0; i < hmlen(ctx->turn_facts); i++) arrfree(ctx->turn_facts[i].value);
    hmfree(ctx->turn_facts);
    hmfree(ctx->turn_reported);
}

/* ── Walk the full function body looking for parallel-for statements ────────── */

static void walk_stmts(ConcurrencyCtx *ctx, Iron_Node **stmts, int count);
static void walk_stmt(ConcurrencyCtx *ctx, Iron_Node *node);

/* A parallel `for` the statement walk does not come to (#2301): one written
 * in a lambda, in the body of a task, in a `defer`, in a block that is the
 * value of an expression. Its body writes what is outer to it as any other
 * does, and it was never looked at. The statement walk goes from a block
 * through `if`, `for`, `while`, `match` and `in`; a loop with anything else
 * between it and the block the search starts at is one it missed, and is
 * walked here. A loop the statement walk came to is not entered: its own
 * walk searches its body. */
typedef struct {
    ConcurrencyCtx *ctx;
    int             hidden;    /* nodes around this one the statement walk does not enter */
} HiddenLoops;

static bool statement_walk_enters(Iron_NodeKind kind) {
    return kind == IRON_NODE_BLOCK || kind == IRON_NODE_IF || kind == IRON_NODE_FOR ||
           kind == IRON_NODE_WHILE || kind == IRON_NODE_MATCH || kind == IRON_NODE_MATCH_CASE ||
           kind == IRON_NODE_IN_ARENA;
}

static bool hidden_loops_visit(Iron_Visitor *v, Iron_Node *n) {
    HiddenLoops *h = (HiddenLoops *)v->ctx;
    if (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel) {
        if (h->hidden > 0) {
            h->ctx->in_hidden++;
            walk_stmt(h->ctx, n);
            h->ctx->in_hidden--;
        }
        return false;
    }
    if (!statement_walk_enters(n->kind)) h->hidden++;
    return true;
}

static void hidden_loops_post(Iron_Visitor *v, Iron_Node *n) {
    HiddenLoops *h = (HiddenLoops *)v->ctx;
    if (!statement_walk_enters(n->kind)) h->hidden--;
}

/* `root` is a block the statement walk has been through, or the value of
 * a global (`in_value`: no statement walk reaches anything in it). */
static void walk_hidden_loops(ConcurrencyCtx *ctx, Iron_Node *root, bool in_value) {
    if (!root) return;
    HiddenLoops h = { ctx, in_value ? 1 : 0 };
    Iron_Visitor v = { .ctx = &h, .visit_node = hidden_loops_visit,
                       .post_visit = hidden_loops_post };
    iron_ast_walk(root, &v);
}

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

                /* Save the count of local bindings so we can restore after this for-stmt */
                int saved_count = arrlen(ctx->local_decls);
                /* What is local so far (an enclosing parallel body's
                 * bindings) is outer to this body. */
                int prev_floor = ctx->local_floor;
                ctx->local_floor = saved_count;

                /* The loop variable itself is local */
                arrpush(ctx->local_decls, node);
                const char *prev_loop_var = ctx->par_loop_var;
                ctx->par_loop_var = fs->var_name;
                const Iron_Node *prev_loop = ctx->par_loop;
                ctx->par_loop = node;
                ptrdiff_t first_own = arrlen(ctx->own_writes);
                bool prev_locked = ctx->turns_locked;
                ctx->turns_locked = iron_parallel_for_one_turn_at_a_time(node);

                /* The val/var declarations of the body are local */
                if (fs->body->kind == IRON_NODE_BLOCK) {
                    Iron_Block *body = (Iron_Block *)fs->body;
                    collect_local_decls(ctx, body->stmts, body->stmt_count);
                }

                /* Check assignments in the body */
                check_stmt_for_mutation(ctx, fs->body);

                /* Walk nested spawn/parallel-for blocks inside the body */
                walk_nested_in_parallel_body(ctx, fs->body);
                /* And the parallel loops in its lambdas, tasks and defers:
                 * this iteration's bindings are outer to them too. */
                walk_hidden_loops(ctx, fs->body, false);

                /* What the body does with the lists whose own element it,
                 * or a parallel loop inside it, writes. The loop around
                 * this one looks at the same writes when it is done. */
                check_turn_elements(ctx, fs, first_own);
                if (!prev_in_parallel) arrsetlen(ctx->own_writes, first_own);

                /* Restore the local bindings to pre-parallel-for state */
                arrsetlen(ctx->local_decls, saved_count);
                ctx->local_floor = prev_floor;
                ctx->in_parallel = prev_in_parallel;
                ctx->par_loop_var = prev_loop_var;
                ctx->par_loop = prev_loop;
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
            int saved_local_count  = arrlen(ctx->local_decls);
            int saved_write_count  = arrlen(ctx->spawn_writes);
            int saved_read_count   = arrlen(ctx->spawn_reads);
            int saved_mutable_read_count = arrlen(ctx->spawn_mutable_reads);

            ctx->in_spawn = true;

            /* What the block of the task declares is local to it */
            if (ss->body->kind == IRON_NODE_BLOCK) {
                Iron_Block *body = (Iron_Block *)ss->body;
                collect_local_decls(ctx, body->stmts, body->stmt_count);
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
            arrsetlen(ctx->local_decls,  saved_local_count);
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
    /* TaskGroup.all and race await each element of the list they are lent
     * once, between calls of `push` on another list, which this would take
     * for code that may reorder it (#3348). */
    if (iron_stdlib_origin_is_stub_file(n->span.filename)) return;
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

/* `g.await_within(ms, task)` of a TaskGroup awaits `task` (#3348). */
static bool group_awaits_argument(const Iron_MethodCallExpr *mc) {
    return mc->arg_count == 2 && iron_is_task_group_call((const Iron_Node *)mc, "await_within");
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
            if (group_awaits_argument(mc)) {
                aw_expr(ctx, mc->args[1], s, reported);
                aw_consume(ctx, mc->args[1], n, s, reported);
                break;
            }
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
    walk_hidden_loops(ctx, body_node, false);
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
    closures_free(&ctx);
    arrfree(ctx.local_decls);
    arrfree(ctx.own_writes);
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
    ctx.local_decls  = NULL;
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
        if (!decl || iron_check_reuse_skip_taskless(decl, diags)) continue;
        Iron_BorrowEnforcement enforcement = iron_borrow_enforcement(objects, decl);
        ctx.race_is_error = enforcement.mode != IRON_BORROW_OFF && !enforcement.vouched;
        switch ((int)(decl->kind)) {
            case IRON_NODE_FUNC_DECL: {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
                ctx.cur_decl = decl;
                if (fd->body) analyze_function(&ctx, fd->body);
                ctx.cur_decl = NULL;
                break;
            }
            case IRON_NODE_METHOD_DECL: {
                Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
                ctx.cur_decl = decl;
                if (md->body) analyze_function(&ctx, md->body);
                ctx.cur_decl = NULL;
                break;
            }
            /* A global made from a lambda: the parallel loops in it. */
            case IRON_NODE_VAL_DECL:
                walk_hidden_loops(&ctx, ((Iron_ValDecl *)decl)->init, true);
                break;
            case IRON_NODE_VAR_DECL:
                walk_hidden_loops(&ctx, ((Iron_VarDecl *)decl)->init, true);
                break;
            /* -Wswitch-enum opt-out: concurrency analysis only runs on
             * function and method bodies and the values of globals. */
            default:
                break;
        }
    }

    (void)iron_check_reuse_skip(NULL, diags);
    if (!iron_cancel_requested(cancel_flag)) check_turn_facts(&ctx);
    turn_facts_free(&ctx);
    closures_free(&ctx);

    arrfree(ctx.local_decls);
    arrfree(ctx.own_writes);
    arrfree(ctx.spawn_writes);
    arrfree(ctx.spawn_reads);
    arrfree(ctx.spawn_mutable_reads);
    iron_method_index_free(ctx.methods);
    iron_object_index_free(objects);
}
