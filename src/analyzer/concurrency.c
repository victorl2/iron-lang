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
#include "analyzer/borrow_receiver.h"
#include "analyzer/borrow_builtins.h"
#include "analyzer/borrow_summary.h"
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
    /* The innermost lambda around the code being walked: its facts are its
     * own, placed where it is called (#2429). */
    Iron_Node    *cur_lambda;
    /* Which of the values a second name may have been given is looked at
     * (turn_origin), and how many choices there are. */
    int           turn_pick, turn_picks;
    bool          turn_around;    /* TurnEdge.around of the call looked at */
    bool          turn_address;   /* the place found is what a pointer is to */
    const Iron_ForStmt *turn_loop;   /* the loop whose variable marks the own element, for a
                                      * place its body names; else NULL */
    bool          turn_lost;      /* there were more choices than are looked at */
    const Iron_Symbol **turn_path;   /* stb_ds: the names being followed (turn_origin) */
    struct { const Iron_Node *key; char value; } *turn_whole;   /* stb_ds: places a call is given */
    struct TurnNameOf *turn_names;   /* stb_ds hash map: what each binding is given */
    bool               turn_named;   /* turn_names is filled */
    struct TurnKeptOf *turn_kept;    /* stb_ds hash map: what is done with a handle */
    struct TurnFreshOf *turn_makes;  /* stb_ds hash map: does the function give new objects */
    struct TurnReadsOf *turn_reads;  /* stb_ds hash map: the globals a function reads */
    struct TurnWait   *turn_waits;   /* stb_ds: functions the turns run beside a place of
                                      * the function itself, looked at last */
    struct TurnStored *turn_stored;  /* stb_ds: functions put where a call may find them */
    struct { const Iron_Type *key; const Iron_Node **value; } *turn_blocks;   /* stb_ds: the `drop`
                                      * and `copy` blocks a value of the type runs */
    const Iron_Node *view_target;   /* what the assignment looked at writes */
    /* Uses of a writable view that write nothing (par_view_use). */
    struct { Iron_Node *key; char value; } *view_reads;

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
    if (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_NULLABLE)
        return false;
    /* The one answer of borrow_receiver.h, by the tiers. */
    Iron_ReceiverUse use = iron_builtin_receiver_use(t, mc->method);
    if (use != IRON_RECEIVER_UNKNOWN) return use == IRON_RECEIVER_CHANGED;
    if (t->kind == IRON_TYPE_INTERFACE && t->interface.decl && through_handle) {
        if (ctx->program && !ctx->methods)
            ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
        /* (UNKNOWN: a built-in, `copy()` or `take()`, which has rules of
         * its own.) */
        return iron_iface_receiver_use(ctx->methods, t->interface.decl, mc->method) == IRON_RECEIVER_CHANGED;
    }
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl) return false;
    const char *tn = t->object.decl->name;
    /* Mutex / Channel / RWLock operations synchronize: they are the way to
     * share state across iterations. */
    if (tn && (strcmp(tn, "Mutex") == 0 || strcmp(tn, "MutexGuard") == 0 ||
               strcmp(tn, "Channel") == 0 || strcmp(tn, "RWLock") == 0 ||
               strcmp(tn, "RWReadGuard") == 0 || strcmp(tn, "RWWriteGuard") == 0))
        return false;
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
    bool              shared;    /* what the turn declared itself is no other turn's */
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
    if (s->q->shared && is_local(s->ctx, root)) return true;
    if (!older && (decl_is_global(root->resolved_sym->decl_node) || place_behind_handle(place)))
        return true;
    s->q->write = root;
    s->q->assigned = n->kind == IRON_NODE_ASSIGN;
    return false;
}

static void closure_scan_post(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) ((ClosureScan *)v->ctx)->depth--;
}

/* `func go(f: func() -> Void) { spawn("a") { f() } }` (#4306): a task that `go` leaves behind runs
 * what it was given for `param`, and does not wait for a lock that the turn holds. Said only where
 * that is sure: nobody has a handle of the task, and neither it nor a function on the way there
 * uses anything that may put it in an order with the turn (may_order). */
typedef struct {
    ConcurrencyCtx   *ctx;
    const Iron_Node  *param;
    const Iron_Node **parents;   /* stb_ds */
    const Iron_Node ***seen;     /* stb_ds: the parameters that were looked at */
    int               in_task;
    bool              found, orders;
} TaskRuns;

static const Iron_Node *turn_param_node(const Iron_Node *callee, int k);
static const Iron_Node *turn_method_called(ConcurrencyCtx *ctx, const Iron_MethodCallExpr *mc);

static const Iron_Node *callee_in_view(ConcurrencyCtx *ctx, const Iron_Node *call) {
    if (call->kind == IRON_NODE_METHOD_CALL) return turn_method_called(ctx, (const Iron_MethodCallExpr *)call);
    const Iron_Node *callee = ((const Iron_CallExpr *)call)->callee;
    const Iron_Symbol *sym = callee && callee->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_FUNCTION ? sym->decl_node : NULL;
}

static bool task_runs_param(ConcurrencyCtx *ctx, const Iron_Node *fn, int index, const Iron_Node ***seen);

static bool names_decl(const Iron_Node *n, const Iron_Node *d) {
    return n && n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym && ((const Iron_Ident *)n)->resolved_sym->decl_node == d;
}

/* A lock, an atomic, a channel, a task or a group of them, `await`, and another function, which may
 * use one. */
static bool may_order(ConcurrencyCtx *ctx, const Iron_Node *n, bool followed) {
    static const char *const ORDERS[] = { "Mutex", "MutexGuard", "RWLock", "RWReadGuard", "RWWriteGuard", "Channel", "AtomicInt", "AtomicBool", "AtomicCell", "TaskGroup", "Tasks", "Pool", "IronTaskHandle", "Task" };
    if (n->kind == IRON_NODE_AWAIT || n->kind == IRON_NODE_WHILE) return true;
    if (!followed && (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) && callee_in_view(ctx, n)) return true;
    if (n->kind != IRON_NODE_IDENT && n->kind != IRON_NODE_FIELD_ACCESS && n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_Type *t = closure_type_of(n);
    const char *name = t && t->kind == IRON_TYPE_OBJECT && t->object.decl ? t->object.decl->name : NULL;
    for (size_t i = 0; name && i < sizeof(ORDERS) / sizeof(*ORDERS); i++)
        if (strcmp(name, ORDERS[i]) == 0) return true;
    return false;
}

static bool task_runs_visit(Iron_Visitor *v, Iron_Node *n) {
    TaskRuns *s = v->ctx;
    bool followed = false;
    if (n->kind == IRON_NODE_SPAWN) {
        const Iron_Node *parent = arrlen(s->parents) ? arrlast(s->parents) : NULL;
        if (!parent || parent->kind != IRON_NODE_BLOCK || ((const Iron_SpawnStmt *)n)->pool_expr || ((const Iron_SpawnStmt *)n)->handle_name) s->orders = true;
        s->in_task++;
    } else if (n->kind == IRON_NODE_IDENT && s->in_task && names_decl(n, s->param)) {
        s->found = true;
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        Iron_Node *const *args = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->args : ((const Iron_MethodCallExpr *)n)->args;
        const int argc = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->arg_count : ((const Iron_MethodCallExpr *)n)->arg_count;
        for (int i = 0; i < argc; i++)
            if (names_decl(args[i], s->param)) s->found |= followed = task_runs_param(s->ctx, callee_in_view(s->ctx, n), i, s->seen);
    }
    s->orders |= may_order(s->ctx, n, followed);
    arrpush(s->parents, n);
    return !s->orders;
}

static void task_runs_post(Iron_Visitor *v, Iron_Node *n) {
    TaskRuns *s = v->ctx;
    if (arrlen(s->parents) && arrlast(s->parents) == n) (void)arrpop(s->parents);
    if (n->kind == IRON_NODE_SPAWN && s->in_task) s->in_task--;
}

static bool task_runs_param(ConcurrencyCtx *ctx, const Iron_Node *fn, int index, const Iron_Node ***seen) {
    const bool method = fn && fn->kind == IRON_NODE_METHOD_DECL;
    if (!fn || (!method && fn->kind != IRON_NODE_FUNC_DECL)) return false;
    const Iron_Node *param = turn_param_node(fn, index);
    Iron_Node *body = method ? ((const Iron_MethodDecl *)fn)->body : ((const Iron_FuncDecl *)fn)->body;
    if (!body || !param || arrlen(*seen) >= 8) return false;
    for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
        if ((*seen)[i] == param) return false;
    arrput(*seen, param);
    TaskRuns s = { .ctx = ctx, .param = param, .seen = seen };
    Iron_Visitor v = { .ctx = &s, .visit_node = task_runs_visit, .post_visit = task_runs_post };
    iron_ast_walk(body, &v);
    arrfree(s.parents);
    return s.found && !s.orders;
}

/* (Who has the handle that the call gives back is not looked up.) */
static bool left_to_task(ConcurrencyCtx *ctx, const Iron_Node *call, const Iron_Node *arg) {
    Iron_Node *const *args = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->args : call->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)call)->args : NULL;
    const int argc = !args ? 0 : call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->arg_count : ((const Iron_MethodCallExpr *)call)->arg_count;
    const Iron_Type *gives = closure_type_of(call);
    if (gives && gives->kind != IRON_TYPE_VOID) return false;
    for (int i = 0; i < argc; i++)
        if (args[i] == arg) {
            const Iron_Node **seen = NULL;
            const bool runs = task_runs_param(ctx, callee_in_view(ctx, call), i, &seen);
            arrfree(seen);
            return runs;
        }
    return false;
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
    /* Turns that run one at a time run the closure one at a time, but for a task they leave behind. */
    if (!q.write && !ctx->turns_locked) closure_value(&q, in, e, false);
    if (!q.write && ctx->turns_locked && given && left_to_task(ctx, call, e)) {
        q.shared = true;
        closure_value(&q, in, e, true);
    }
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

/* ── A writable view from outside the loop (#2429) ───────────────────────────
 *
 * `xs.view_mut()` in the body is a write of `xs`, whatever is done with it
 * (#2323): it is the means to write any element. A `ViewMut` made before
 * the loop is that means as well, so a turn may use it only where it stays
 * a place the element rule reads: `v[k]` (an assignment is of the turn's
 * own element, or an error as for a list), a method that only reads, and a
 * `View` parameter, which takes the read-only form. Given away, bound to
 * another name, or changed whole (`fill`, `copy_from`), it is a write. */
static bool is_writable_view(const Iron_Node *n) {
    const Iron_Type *t = n ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
    return t && t->kind == IRON_TYPE_VIEW && t->view.is_mut;
}

static void par_view_read(ConcurrencyCtx *ctx, Iron_Node *n) {
    if (is_writable_view(n)) hmput(ctx->view_reads, n, 1);
    /* (reading a part of a view reads the view) */
    while (n && n->kind == IRON_NODE_METHOD_CALL && is_writable_view(n) &&
           ((Iron_MethodCallExpr *)n)->method && strcmp(((Iron_MethodCallExpr *)n)->method, "slice") == 0) {
        n = ((Iron_MethodCallExpr *)n)->object;
        if (is_writable_view(n)) hmput(ctx->view_reads, n, 1);
    }
}

/* Declared in the body of the loop, or its variable: the turn's own. */
static bool par_turn_declares(const Iron_ForStmt *loop, const Iron_Symbol *sym) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || !loop) return false;
    if (d == (const Iron_Node *)loop) return true;
    if (!loop->body || d->span.filename != loop->body->span.filename) return false;
    Iron_Span in = d->span, out = loop->body->span;
    return (in.line > out.line || (in.line == out.line && in.col >= out.col)) &&
           (in.line < out.end_line || (in.line == out.end_line && in.col <= out.end_col));
}

typedef struct { const Iron_ForStmt *loop; bool found; } ParNames;

static bool par_names_turn_visit(Iron_Visitor *v, Iron_Node *n) {
    ParNames *k = v->ctx;
    if (n->kind == IRON_NODE_IDENT && par_turn_declares(k->loop, ((const Iron_Ident *)n)->resolved_sym))
        k->found = true;
    return !k->found;
}

/* The views `n` only reads through. */
/* Does the expression name something of the turn? */
static bool par_names_turn(ConcurrencyCtx *ctx, Iron_Node *e) {
    ParNames k = { (const Iron_ForStmt *)ctx->par_loop, false };
    Iron_Visitor v = { .ctx = &k, .visit_node = par_names_turn_visit, .post_visit = NULL };
    if (e && k.loop) iron_ast_walk(e, &v);
    return k.found;
}

static void par_view_reads(ConcurrencyCtx *ctx, Iron_Node *n) {
    Iron_Node **args = NULL;
    int argc = 0;
    const Iron_Type *ft = NULL;
    switch ((int)n->kind) {
        case IRON_NODE_INDEX: {
            /* (`v.slice(0, 2)[0] = i` is a write by a view that has no name) */
            Iron_Node *o = ((Iron_IndexExpr *)n)->object;
            if (n == ctx->view_target && o && o->kind == IRON_NODE_METHOD_CALL) return;
            par_view_read(ctx, o);
            return;
        }
        case IRON_NODE_FOR:
            par_view_read(ctx, ((Iron_ForStmt *)n)->iterable);
            return;
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            args = mc->args;
            argc = mc->arg_count;
            if (is_writable_view(mc->object) && mc->method) {
                if (strcmp(mc->method, "slice") == 0) {
                    /* A part that starts at the same place in every turn is
                     * one part. One that starts at a place the turn computes
                     * may be its own: that is for the checked modes. */
                    if (argc > 0 && par_names_turn(ctx, args[0])) par_view_read(ctx, mc->object);
                } else if (strcmp(mc->method, "fill") != 0 && strcmp(mc->method, "copy_from") != 0 &&
                           mc->intrinsic) {
                    par_view_read(ctx, mc->object);
                }
            }
            /* What a view or a list operation is given it reads. (`store`
             * of a vector writes it.) */
            const Iron_Type *ot = mc->object ? ((Iron_ExprNode *)mc->object)->resolved_type : NULL;
            if (mc->intrinsic && ot && (ot->kind == IRON_TYPE_VIEW || ot->kind == IRON_TYPE_ARRAY))
                for (int i = 0; i < argc; i++) par_view_read(ctx, args[i]);
            else if (mc->intrinsic && argc == 2 && par_names_turn(ctx, args[1]))
                par_view_read(ctx, args[0]);   /* (`q.store(v, i * 4)`: as a slice that starts there) */
            const Iron_MethodDecl *md = NULL;
            const Iron_Type *t = mc->object ? ((Iron_ExprNode *)mc->object)->resolved_type : NULL;
            const Iron_Ident *id = mc->object && mc->object->kind == IRON_NODE_IDENT
                                       ? (const Iron_Ident *)mc->object : NULL;
            const char *tn = id && id->resolved_sym && id->resolved_sym->sym_kind == IRON_SYM_TYPE
                                 ? id->name : NULL;
            while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
                t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
            if (!tn && t && t->kind == IRON_TYPE_OBJECT && t->object.decl) tn = t->object.decl->name;
            bool any = false;
            for (int i = 0; i < argc; i++) any = any || is_writable_view(args[i]);
            if (!any || !tn || !mc->method || !ctx->program) return;
            if (!ctx->methods)
                ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
            md = iron_method_index_find(ctx->methods, tn, mc->method, NULL);
            int recv = md ? iron_method_recv_count(md) : 0;
            for (int i = 0; md && i < argc && recv + i < md->param_count; i++) {
                const Iron_Param *p = (const Iron_Param *)md->params[recv + i];
                const Iron_Type *pt = p ? p->resolved_type : NULL;
                if (pt && pt->kind == IRON_TYPE_VIEW && !pt->view.is_mut) par_view_read(ctx, args[i]);
            }
            return;
        }
        case IRON_NODE_CALL:
            args = ((Iron_CallExpr *)n)->args;
            argc = ((Iron_CallExpr *)n)->arg_count;
            ft = ((Iron_CallExpr *)n)->callee
                     ? ((Iron_ExprNode *)((Iron_CallExpr *)n)->callee)->resolved_type : NULL;
            for (int i = 0; ft && ft->kind == IRON_TYPE_FUNC && i < argc && i < ft->func.param_count; i++) {
                const Iron_Type *pt = ft->func.param_types[i];
                if (pt && pt->kind == IRON_TYPE_VIEW && !pt->view.is_mut) par_view_read(ctx, args[i]);
            }
            return;
        default:
            return;
    }
}

static void par_view_use(ConcurrencyCtx *ctx, Iron_Node *n) {
    if (n->kind != IRON_NODE_IDENT || ctx->turns_locked || !is_writable_view(n) ||
        hmgeti(ctx->view_reads, n) >= 0)
        return;
    const char *name = ((const Iron_Ident *)n)->name;
    if (!name || par_turn_declares((const Iron_ForStmt *)ctx->par_loop, ((const Iron_Ident *)n)->resolved_sym))
        return;
    char msg[320];
    snprintf(msg, sizeof(msg),
             "cannot use the writable view '%s' this way in parallel for body: every iteration could "
             "write any element through it; assign the iteration's own element ('%s[%s] = ...'), read "
             "through as_view(), or use mutex for shared state (E0208)",
             name, name, ctx->par_loop_var ? ctx->par_loop_var : "i");
    emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, n->span, msg);
}

/* A task the turn starts is of the turn. What it does with a `var` from
 * outside the loop is the thread rule's in every build; a view is no `var`
 * and is held here to what the body itself may do with it. */
static bool par_task_views_visit(Iron_Visitor *v, Iron_Node *n) {
    ConcurrencyCtx *ctx = v->ctx;
    if (n->kind == IRON_NODE_ASSIGN) ctx->view_target = ((Iron_AssignStmt *)n)->target;
    par_view_reads(ctx, n);
    par_view_use(ctx, n);
    if (n->kind != IRON_NODE_ASSIGN) return true;
    Iron_Node *target = ((Iron_AssignStmt *)n)->target;
    const Iron_Ident *root = expr_root_ident(target);
    if (!root || !is_writable_view((const Iron_Node *)root) || is_own_element(ctx, target) ||
        par_turn_declares((const Iron_ForStmt *)ctx->par_loop, root->resolved_sym))
        return true;
    char msg[256];
    snprintf(msg, sizeof(msg),
             "cannot mutate outer variable '%s' in a task of a parallel for body; use mutex for shared "
             "state (E0208)", root->name ? root->name : "?");
    emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, n->span, msg);
    return true;
}

static void par_task_views(ConcurrencyCtx *ctx, Iron_Node *spawn) {
    if (ctx->turns_locked) return;
    Iron_Visitor v = { .ctx = ctx, .visit_node = par_task_views_visit, .post_visit = NULL };
    iron_ast_walk(((Iron_SpawnStmt *)spawn)->body, &v);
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
    par_view_reads(ctx, n);
    switch ((int)n->kind) {
        case IRON_NODE_SPAWN:
            par_task_views(ctx, n);
            check_closures_run_in(ctx, n);
            return false;
        case IRON_NODE_LAMBDA:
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
            par_view_use(ctx, n);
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
            ctx->view_target = as->target;
            check_expr_for_mutation(ctx, as->target);
            ctx->view_target = NULL;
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
            par_view_reads(ctx, node);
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
    /* A closure made outside the loop that the body names: what it uses is
     * used by the turn (#2429). `via` is the name, `closures` (stb_ds)
     * those looked at. */
    Iron_Node          *via;
    const Iron_Node   **closures;
} TurnElements;

static void turn_fact_runs(TurnElements *t, Iron_Node *use, const Iron_Node *decl, const Iron_Type *type);
static void turn_fact_below(TurnElements *t, Iron_Node *use);
static bool turn_more_handle(const Iron_Node *n);
static const Iron_Type *turn_expr_type(const Iron_Node *n);
static const Iron_Type *turn_strip_nullable(const Iron_Type *t);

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
    if (t->via && !opaque) {
        /* (one root or two, a use in a closure was compared just now) */
        arrfree(steps);
        return;
    }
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

/* The type of the function-typed field `x.f(...)` calls, when the type has
 * no method `f`. */
static const Iron_Type *turn_called_field(ConcurrencyCtx *ctx, const Iron_ObjectDecl *od, const char *name) {
    int count = 0;
    (void)iron_method_index_methods(ctx->methods, od->name, name, &count);
    for (int i = 0; count == 0 && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, name) == 0)
            return f->resolved_type ? f->resolved_type : f->field_type_cached;
    }
    return NULL;
}

/* The methods and the `init`s the call or the construction `n` may run, for
 * an interface those of every type that implements it, added to `*out`
 * (stb_ds); and the type of the function value in a field it calls. */
static const Iron_Type *turn_methods_run(ConcurrencyCtx *ctx, const Iron_Node *n, const Iron_Node ***out) {
    if (!ctx->program) return NULL;
    if (!ctx->methods) ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    const char *tn = NULL, *method = NULL;
    const Iron_Type *t = NULL;
    if (n->kind == IRON_NODE_CONSTRUCT) {
        tn = ((const Iron_ConstructExpr *)n)->type_name;
    } else if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *c = ((const Iron_CallExpr *)n)->callee;
        const Iron_Symbol *sym = c && c->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)c)->resolved_sym : NULL;
        if (sym && sym->sym_kind == IRON_SYM_TYPE) tn = ((const Iron_Ident *)c)->name;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        if (!mc->object || !mc->method) return NULL;
        method = mc->method;
        const Iron_Symbol *sym = mc->object->kind == IRON_NODE_IDENT
                                     ? ((const Iron_Ident *)mc->object)->resolved_sym : NULL;
        if (sym && sym->sym_kind == IRON_SYM_TYPE) {
            tn = ((const Iron_Ident *)mc->object)->name;
        } else {
            t = ((const Iron_ExprNode *)mc->object)->resolved_type;
            while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC ||
                         t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_PTR))
                t = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner
                    : t->kind == IRON_TYPE_RC     ? t->rc.inner
                    : t->kind == IRON_TYPE_PTR    ? t->ptr.pointee
                                                  : t->weak_rc.inner;
            if (!t || t->kind == IRON_TYPE_ERROR || t->kind == IRON_TYPE_ARRAY) return NULL;
            if (t->kind == IRON_TYPE_OBJECT && t->object.decl) tn = t->object.decl->name;
            else if (t->kind != IRON_TYPE_INTERFACE && !mc->intrinsic) tn = iron_type_to_string(t, ctx->arena);
        }
    }
    int types = 1;
    Iron_ObjectDecl **impls = NULL;
    if (t && t->kind == IRON_TYPE_INTERFACE && t->interface.decl && t->interface.decl->name)
        impls = iron_method_index_implementors(ctx->methods, t->interface.decl->name, &types);
    for (int k = 0; k < types; k++) {
        const char *of = impls ? (impls[k] ? impls[k]->name : NULL) : tn;
        if (!of) continue;
        int count = 0;
        Iron_MethodDecl **mds = method ? iron_method_index_methods(ctx->methods, of, method, &count)
                                       : iron_method_index_inits(ctx->methods, of, &count);
        for (int i = 0; i < count; i++)
            if (mds[i] && mds[i]->body) arrput(*out, (const Iron_Node *)mds[i]);
    }
    if (method && t && t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        const Iron_Type *ft = turn_called_field(ctx, t->object.decl, method);
        while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
        if (ft && ft->kind == IRON_TYPE_FUNC) return ft;
    }
    return NULL;
}

/* Add the `drop` and `copy` blocks that a value of type `t` runs when it
 * ends or is copied: its own, and those of every part of it. */
static void turn_type_blocks(ConcurrencyCtx *ctx, const Iron_Type *t, Iron_TypeSeen *seen,
                             const Iron_Node ***out) {
    if (!t) return;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: turn_type_blocks(ctx, t->nullable.inner, seen, out); return;
        case IRON_TYPE_RC:       turn_type_blocks(ctx, t->rc.inner, seen, out); return;
        case IRON_TYPE_ARRAY:    turn_type_blocks(ctx, t->array.elem, seen, out); return;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++) turn_type_blocks(ctx, t->tuple.elem_types[i], seen, out);
            return;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types || !iron_type_enter(seen, t)) return;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    turn_type_blocks(ctx, t->enu.variant_payload_types[v][k], seen, out);
            }
            return;
        case IRON_TYPE_INTERFACE: {
            if (!t->interface.decl || !t->interface.decl->name || !iron_seen_enter(seen, t->interface.decl)) return;
            int count = 0;
            Iron_ObjectDecl **impls = iron_method_index_implementors(ctx->methods, t->interface.decl->name, &count);
            for (int i = 0; i < count; i++) {
                Iron_Type self = { .kind = IRON_TYPE_OBJECT, .object.decl = impls[i] };
                if (impls[i]) turn_type_blocks(ctx, &self, seen, out);
            }
            return;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            turn_type_blocks(ctx, t->object.elem, seen, out);
            turn_type_blocks(ctx, t->object.elem2, seen, out);
            if (!od || !od->name || !iron_type_enter(seen, t)) return;
            int count = 0;
            Iron_MethodDecl **ms = iron_method_index_type_methods(ctx->methods, od->name, &count);
            for (int i = 0; i < count; i++)
                if (ms[i] && (ms[i]->is_drop || ms[i]->is_copy) && ms[i]->body) arrput(*out, (const Iron_Node *)ms[i]);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f) turn_type_blocks(ctx, f->resolved_type ? f->resolved_type : f->field_type_cached, seen, out);
            }
            return;
        }
        default: return;
    }
}

/* Add the `drop` and `copy` blocks that `n` may run: a binding, what an
 * assignment replaces, a value a call gives, and what a list or a map lets
 * go of. */
static void turn_blocks_run(ConcurrencyCtx *ctx, Iron_Node *n, const Iron_Node ***out) {
    const Iron_Type *types[2] = { NULL, NULL };
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL:
            types[0] = ((Iron_ValDecl *)n)->declared_type;
            types[1] = turn_expr_type(((Iron_ValDecl *)n)->init);
            break;
        case IRON_NODE_VAR_DECL:
            types[0] = ((Iron_VarDecl *)n)->declared_type;
            types[1] = turn_expr_type(((Iron_VarDecl *)n)->init);
            break;
        case IRON_NODE_ASSIGN: types[0] = turn_expr_type(((Iron_AssignStmt *)n)->target); break;
        case IRON_NODE_CALL:
        case IRON_NODE_CONSTRUCT: types[0] = turn_expr_type(n); break;
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            types[0] = is_lent_item(n) ? NULL : turn_expr_type(n);
            if (mc->object && method_call_mutates(ctx, mc, true)) types[1] = turn_expr_type(mc->object);
            break;
        }
        default: return;
    }
    if (!ctx->methods && ctx->program)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    for (int k = 0; k < 2; k++) {
        if (!types[k] || (k == 1 && types[1] == types[0])) continue;
        ptrdiff_t at = hmgeti(ctx->turn_blocks, types[k]);
        if (at < 0) {
            const Iron_Node **made = NULL;
            Iron_TypeSeen seen;
            iron_seen_init(&seen);
            turn_type_blocks(ctx, types[k], &seen, &made);
            iron_seen_free(&seen);
            hmput(ctx->turn_blocks, types[k], made);
            at = hmgeti(ctx->turn_blocks, types[k]);
        }
        const Iron_Node **of = ctx->turn_blocks[at].value;
        for (ptrdiff_t i = 0; i < arrlen(of); i++) arrput(*out, of[i]);
    }
}

/* `x.m()`, `T.m()`, `T(...)`: a method the turns run. */
static void turn_named_method(TurnElements *t, Iron_Node *n) {
    const Iron_Node **runs = NULL;
    const Iron_Type *field = turn_methods_run(t->ctx, n, &runs);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) turn_fact_runs(t, n, runs[i], NULL);
    if (field) turn_fact_runs(t, n, NULL, field);
    arrfree(runs);
}

/* What the call `n` is given whole, the receiver too, it may reach into. */
static void turn_mark_whole(ConcurrencyCtx *ctx, const Iron_Node *n) {
    Iron_Node **args = NULL;
    int argc = 0;
    if (n->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)n)->args;
        argc = ((const Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)n)->args;
        argc = ((const Iron_ConstructExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        args = mc->args;
        argc = mc->arg_count;
        const Iron_Type *t = mc->object ? turn_strip_nullable(turn_expr_type(mc->object)) : NULL;
        /* (an operation of a list or a view, and `h.copy()`, reach nothing
         * behind a handle) */
        if (t && !mc->intrinsic && t->kind != IRON_TYPE_ARRAY && t->kind != IRON_TYPE_VIEW && !turn_more_handle(n))
            hmput(ctx->turn_whole, mc->object, 1);
    }
    for (int i = 0; i < argc; i++)
        if (args[i]) hmput(ctx->turn_whole, args[i], 1);
}

/* A place below what a call gives (`cur().xs[0]`), or a handle a call gives
 * that is used whole. */
static bool turn_below_call(ConcurrencyCtx *ctx, Iron_Node *n) {
    if (is_turn_place(n)) return false;
    if (n->kind == IRON_NODE_FIELD_ACCESS || n->kind == IRON_NODE_INDEX) return true;
    return (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) && hmgeti(ctx->turn_whole, n) >= 0;
}

/* The function or the closure an expression is, through `val`s, those of
 * the program too: NULL when it is not in view. */
static const Iron_Node *turn_function_value(const Iron_Node *e) {
    const Iron_Node *fn = iron_borrow_function_value(e);
    for (int depth = 0; !fn && depth < 64 && e && e->kind == IRON_NODE_IDENT; depth++) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count) return NULL;
        e = ((const Iron_ValDecl *)d)->init;
        fn = iron_borrow_function_value(e);
    }
    return fn;
}

/* A function value the body names: the closure it was made from is run by
 * the turn, and a function is known by what it reads. */
static void turn_named_function(Iron_Visitor *v, Iron_Node *n) {
    TurnElements *t = v->ctx;
    const Iron_Type *ty = ((const Iron_ExprNode *)n)->resolved_type;
    while (ty && ty->kind == IRON_TYPE_NULLABLE) ty = ty->nullable.inner;
    if (!ty || ty->kind != IRON_TYPE_FUNC) return;
    const Iron_Node *fn = turn_function_value(n);
    if (!fn) {
        const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
        /* (a function of the turn's own is made of code of the body) */
        if (!sym || !sym->decl_node || !span_within(sym->decl_node->span, t->loop->body->span) ||
            sym->decl_node->kind != IRON_NODE_PARAM)
            turn_fact_runs(t, n, NULL, ty);
        return;
    }
    if (fn->kind == IRON_NODE_FUNC_DECL) {
        turn_fact_runs(t, n, fn, NULL);
        return;
    }
    if (fn->kind != IRON_NODE_LAMBDA || !((const Iron_LambdaExpr *)fn)->body ||
        span_within(fn->span, t->loop->body->span))
        return;
    for (ptrdiff_t i = 0; i < arrlen(t->closures); i++)
        if (t->closures[i] == fn) return;
    arrput(t->closures, fn);
    Iron_Node *was = t->via;
    if (!was) t->via = n;
    iron_ast_walk(((const Iron_LambdaExpr *)fn)->body, v);
    t->via = was;
}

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
    turn_mark_whole(t->ctx, n);
    if (turn_below_call(t->ctx, n)) turn_fact_below(t, n);
    const Iron_Node **blocks = NULL;
    turn_blocks_run(t->ctx, n, &blocks);
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) turn_fact_runs(t, n, blocks[i], NULL);
    arrfree(blocks);
    if (n->kind == IRON_NODE_CALL || (n->kind == IRON_NODE_METHOD_CALL && !is_lent_item(n) && !is_map_value(n)))
        turn_named_function(v, n);   /* (a function that a call gives) */
    switch ((int)n->kind) {
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            turn_named_method(t, n);
            /* What a list or a map lends in place, as the subscript below. */
            if (is_lent_item(n) || is_map_value(n)) {
                if (!is_turn_place(n)) return true;
                turn_named_function(v, n);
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
        case IRON_NODE_CALL:
        case IRON_NODE_CONSTRUCT:
            turn_named_method(t, n);
            return true;
        case IRON_NODE_IDENT:
        case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX:
            if (!is_turn_place(n)) return true;
            turn_named_function(v, n);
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
    arrfree(t.closures);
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
    const Iron_Type   *object;  /* TF_DEREF of a `shared` or `weak` handle: what it is to */
    const Iron_Type   *pointee; /* TF_DEREF of a checked pointer: what it is to */
    const char        *key;     /* TF_INDEX: the literal text that is the key of a map, or NULL */
} TurnStep;

/* TR_CAPTURE: a binding of the code around the lambda the fact is of.
 * TR_RUNS: no place, a function the turns run (`id`: its declaration).
 *   With no `id`, any function of the type `type` the program stores.
 * TR_VALUE: what an expression that is no place gives (`id`), as a call.
 * TR_SOME: a handle the function came by that its callers cannot name
 *   (`id`): some object of its type. */
enum { TR_NONE, TR_SELF, TR_PARAM, TR_GLOBAL, TR_LOCAL, TR_CAPTURE, TR_RUNS, TR_VALUE, TR_SOME };

#define TURN_REF_MAX 24

typedef struct {
    int         root;     /* TR_* */
    int         param;    /* TR_PARAM: its index among the parameters after the receiver */
    const void *id;       /* TR_GLOBAL: the declaration; TR_LOCAL, TR_CAPTURE: the symbol */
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
    int         own;      /* a write: the step that is the own element's index, or -1 */
    const Iron_Type *type;   /* of the root; TR_RUNS with no `id`: of the function */
    const Iron_Type *end;    /* a use of the whole value by a call (the receiver, an
                              * argument): its type. The call may reach what it holds. */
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
    /* `val t = spawn("w") { ... }`: a spawn is a statement, with its name
     * where an expression has its type. The declaration has the type. */
    if (!n || n->kind == IRON_NODE_SPAWN) return NULL;
    return ((const Iron_ExprNode *)n)->resolved_type;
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
    from = turn_strip_nullable(from);
    if (from->kind == IRON_TYPE_RC) st.object = turn_strip_nullable(from->rc.inner);
    else if (from->kind == IRON_TYPE_WEAK_RC) st.object = turn_strip_nullable(from->weak_rc.inner);
    else if (from->kind == IRON_TYPE_PTR) st.pointee = turn_strip_nullable(from->ptr.pointee);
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
    r->type = turn_strip_nullable(ty);
    r->own = -1;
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
    } else if (decl && decl->kind == IRON_NODE_LAMBDA) {
        params = ((Iron_LambdaExpr *)decl)->params;
        count = ((Iron_LambdaExpr *)decl)->param_count;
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
    } else if (decl && decl->kind == IRON_NODE_LAMBDA && sym &&
               !(d && span_within(d->span, decl->span))) {
        r->root = TR_CAPTURE;
    }
}

static bool turn_ref_same_root(const TurnRef *a, const TurnRef *b) {
    if (a->root != b->root) return false;
    if (a->root == TR_PARAM) return a->param == b->param;
    if (a->root == TR_GLOBAL || a->root == TR_LOCAL || a->root == TR_CAPTURE || a->root == TR_VALUE ||
        a->root == TR_SOME)
        return a->id == b->id;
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
    if (a->root == TR_RUNS && b->root == TR_RUNS)
        return a->id == b->id && (a->id || a->type == b->type || iron_type_same_value(a->type, b->type));
    if (!turn_ref_same_root(a, b) || a->n != b->n || a->copy != b->copy || a->wild != b->wild ||
        a->owns != b->owns || a->end != b->end)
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
    if (n < r->n) {
        r->wild = true;
        r->own = -1;
    }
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

static bool turn_type_is_shared(const Iron_Type *t) {
    t = turn_strip_nullable(t);
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
}

static const Iron_Type *turn_shared_object(const Iron_Type *t) {
    t = turn_strip_nullable(t);
    if (!t) return NULL;
    return turn_strip_nullable(t->kind == IRON_TYPE_RC ? t->rc.inner
                               : t->kind == IRON_TYPE_WEAK_RC ? t->weak_rc.inner : NULL);
}

/* ── A second name (#2429) ───────────────────────────────────────────────────
 *
 * `val k = h` with `h` a `shared` handle, `val p: *C = c`, `val v =
 * xs.view_mut()`: `k`, `p` and `v` hold no value of their own, they are
 * another name of what they were made from. A place is followed through
 * them to the binding that has the value, so that two names of one value
 * have one root. A `var` is every value it is given: turn_pick chooses
 * one, and the caller looks at each choice (turn_picks); past
 * TURN_PICKS_MAX choices the caller is told (turn_lost) and refuses. A name
 * that is being followed (turn_path) gives itself nothing new: `rest =
 * rest.slice(1, n)`, `val t = a; a = b; b = t`. A copy of an object or of a
 * list is a value of its own and is not followed. */
typedef struct {
    Iron_Node        *home;      /* the function or method it is declared in */
    Iron_Node       **values;    /* stb_ds: what it is initialized with and assigned */
    Iron_Node       **aimed;     /* stb_ds: what a call that it is given to as a
                                  * `var` parameter may assign it a view of */
} TurnName;
typedef struct TurnNameOf { const Iron_Node *key; TurnName value; } TurnNameOf;

static bool turn_is_view_source(const Iron_Node *n) {
    const Iron_Type *t = turn_strip_nullable(turn_expr_type(n));
    return t && (t->kind == IRON_TYPE_VIEW || t->kind == IRON_TYPE_ARRAY);
}

static TurnName *turn_name_slot(ConcurrencyCtx *ctx, const Iron_Node *decl) {
    ptrdiff_t at = hmgeti(ctx->turn_names, decl);
    if (at < 0) {
        TurnName none = { NULL, NULL, NULL };
        hmput(ctx->turn_names, decl, none);
        at = hmgeti(ctx->turn_names, decl);
    }
    return &ctx->turn_names[at].value;
}

static bool turn_name_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    ConcurrencyCtx *ctx = v->ctx;
    if (n->kind == IRON_NODE_VAL_DECL || n->kind == IRON_NODE_VAR_DECL) {
        TurnName *name = turn_name_slot(ctx, n);
        name->home = ctx->cur_decl;
        Iron_Node *init = n->kind == IRON_NODE_VAR_DECL ? ((Iron_VarDecl *)n)->init
                          : ((Iron_ValDecl *)n)->binding_count ? NULL : ((Iron_ValDecl *)n)->init;
        if (init) arrput(name->values, init);
    } else if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        const Iron_Symbol *sym = as->target && as->target->kind == IRON_NODE_IDENT
                                     ? ((const Iron_Ident *)as->target)->resolved_sym : NULL;
        if (as->value && sym && sym->decl_node) arrput(turn_name_slot(ctx, sym->decl_node)->values, as->value);
    } else if (n->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *l = (const Iron_LambdaExpr *)n;
        for (int i = 0; i < l->param_count; i++) turn_name_slot(ctx, l->params[i])->home = ctx->cur_decl;
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        const bool call = n->kind == IRON_NODE_CALL;
        Iron_Node **args = call ? ((Iron_CallExpr *)n)->args : ((Iron_MethodCallExpr *)n)->args;
        const int argc = call ? ((Iron_CallExpr *)n)->arg_count : ((Iron_MethodCallExpr *)n)->arg_count;
        for (int k = 0; k < argc; k++) {
            const Iron_Symbol *sym = args[k] && args[k]->kind == IRON_NODE_IDENT &&
                                             ((const Iron_Ident *)args[k])->is_var_arg
                                         ? ((const Iron_Ident *)args[k])->resolved_sym : NULL;
            if (!sym || !sym->decl_node) continue;
            for (int i = 0; i < argc; i++)
                if (i != k && turn_is_view_source(args[i]))
                    arrput(turn_name_slot(ctx, sym->decl_node)->aimed, args[i]);
        }
    }
    return true;
}

/* What the binding `decl` is given, anywhere in the program. */
static const TurnName *turn_name_of(ConcurrencyCtx *ctx, const Iron_Node *decl) {
    if (!ctx->turn_named && ctx->program) {
        ctx->turn_named = true;
        Iron_Node *saved = ctx->cur_decl;
        Iron_Visitor v = { .ctx = ctx, .visit_node = turn_name_uses_visit, .post_visit = NULL };
        for (int i = 0; i < ctx->program->decl_count; i++) {
            Iron_Node *d = ctx->program->decls[i];
            if (!d) continue;
            ctx->cur_decl = d;
            Iron_Node *body = d->kind == IRON_NODE_FUNC_DECL     ? ((Iron_FuncDecl *)d)->body
                              : d->kind == IRON_NODE_METHOD_DECL ? ((Iron_MethodDecl *)d)->body
                              : d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_VAR_DECL ? d : NULL;
            Iron_Node **params = d->kind == IRON_NODE_FUNC_DECL     ? ((Iron_FuncDecl *)d)->params
                                 : d->kind == IRON_NODE_METHOD_DECL ? ((Iron_MethodDecl *)d)->params : NULL;
            const int count = d->kind == IRON_NODE_FUNC_DECL     ? ((Iron_FuncDecl *)d)->param_count
                              : d->kind == IRON_NODE_METHOD_DECL ? ((Iron_MethodDecl *)d)->param_count : 0;
            for (int k = 0; k < count; k++) turn_name_slot(ctx, params[k])->home = d;
            if (body) iron_ast_walk(body, &v);
        }
        ctx->cur_decl = saved;
    }
    ptrdiff_t at = decl ? hmgeti(ctx->turn_names, decl) : -1;
    return at >= 0 ? &ctx->turn_names[at].value : NULL;
}

#define TURN_PICKS_MAX 4096

static Iron_Node *turn_pick_of(ConcurrencyCtx *ctx, Iron_Node **values) {
    int n = (int)arrlen(values);
    if (n == 0) return NULL;
    int of = ctx->turn_picks;
    if (n > TURN_PICKS_MAX / of) ctx->turn_lost = true;
    else ctx->turn_picks = of * n;
    return values[n > 1 && of <= ctx->turn_pick ? (ctx->turn_pick / of) % n : 0];
}

static Iron_Node *turn_body_of(Iron_Node *decl) {
    if (!decl) return NULL;
    if (decl->kind == IRON_NODE_FUNC_DECL) return ((Iron_FuncDecl *)decl)->body;
    if (decl->kind == IRON_NODE_METHOD_DECL) return ((Iron_MethodDecl *)decl)->body;
    if (decl->kind == IRON_NODE_LAMBDA) return ((Iron_LambdaExpr *)decl)->body;
    return NULL;
}

/* `h.copy()`, `h.weak()`, `w.shared()`: another handle to the object. */
static bool turn_more_handle(const Iron_Node *n) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    const Iron_Type *rt = turn_strip_nullable(turn_expr_type(mc->object));
    const Iron_Type *vt = turn_strip_nullable(turn_expr_type(n));
    if (!mc->method || mc->arg_count != 0 || !turn_type_is_shared(rt) || !turn_type_is_shared(vt) ||
        !iron_type_same_value(turn_shared_object(rt), turn_shared_object(vt)))
        return false;
    if (rt->kind == IRON_TYPE_RC) return strcmp(mc->method, "copy") == 0 || strcmp(mc->method, "weak") == 0;
    return strcmp(mc->method, "copy") == 0 || strcmp(mc->method, "shared") == 0 ||
           strcmp(mc->method, "upgrade") == 0;
}

/* Is `n`, or what a view operation in it is applied to, a name that is
 * being followed? */
static bool turn_on_path(ConcurrencyCtx *ctx, const Iron_Node *n) {
    while (n && n->kind == IRON_NODE_METHOD_CALL &&
           (turn_is_view_source(((const Iron_MethodCallExpr *)n)->object) || turn_more_handle(n)))
        n = ((const Iron_MethodCallExpr *)n)->object;
    if (!n || n->kind != IRON_NODE_IDENT) return false;
    for (ptrdiff_t i = 0; i < arrlen(ctx->turn_path); i++)
        if (ctx->turn_path[i] == ((const Iron_Ident *)n)->resolved_sym) return true;
    return false;
}

/* Take the names that are being followed out of `values`, from `first` on. */
static void turn_off_path_from(ConcurrencyCtx *ctx, Iron_Node **values, ptrdiff_t first, bool *sliced) {
    ptrdiff_t kept = first;
    for (ptrdiff_t i = first; i < arrlen(values); i++) {
        if (!turn_on_path(ctx, values[i])) values[kept++] = values[i];
        else if (values[i]->kind != IRON_NODE_IDENT) *sliced = true;
    }
    if (values) arrsetlen(values, kept);
}

static void turn_off_path(ConcurrencyCtx *ctx, Iron_Node **values, bool *sliced) {
    turn_off_path_from(ctx, values, 0, sliced);
}

/* What the binding `id`, the last of turn_path, names is another name of,
 * or NULL. `*sliced`: it may be a part of that, as a view a function gave
 * is. */
static Iron_Node *turn_origin(ConcurrencyCtx *ctx, Iron_Node *id, bool *sliced) {
    const Iron_Symbol *sym = ((const Iron_Ident *)id)->resolved_sym;
    Iron_Node *d = sym ? sym->decl_node : NULL;
    const Iron_Type *t = turn_strip_nullable(turn_expr_type(id) ? turn_expr_type(id)
                                                                : sym ? sym->type : NULL);
    if (!d || !t || (t->kind != IRON_TYPE_VIEW && !turn_type_is_handle(t))) return NULL;
    const bool local = d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global;
    if (!local && d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_PARAM) return NULL;
    const TurnName *name = turn_name_of(ctx, d);
    if (!name) return NULL;
    Iron_Node **values = NULL;
    for (ptrdiff_t i = 0; i < arrlen(name->values); i++) arrput(values, name->values[i]);
    turn_off_path(ctx, values, sliced);
    const ptrdiff_t assigned = arrlen(values);
    for (ptrdiff_t i = 0; i < arrlen(name->aimed); i++) arrput(values, name->aimed[i]);
    turn_off_path_from(ctx, values, assigned, sliced);
    /* (a parameter is what it was given too: the last choice) */
    if (d->kind == IRON_NODE_PARAM && arrlen(values) > 0) arrput(values, id);
    Iron_Node *from = turn_pick_of(ctx, values);
    for (ptrdiff_t i = assigned; i < arrlen(values); i++)
        if (values[i] == from && from != id) *sliced = true;
    arrfree(values);
    return from == id ? NULL : from;
}

/* `p.xs` with `p` a pointer to the place found: the step out of the
 * pointer, at `at`, is no step from the place. */
static void turn_drop_address(ConcurrencyCtx *ctx, TurnStep **steps, ptrdiff_t at) {
    if (ctx->turn_address && arrlen(*steps) > at && (*steps)[at].kind == TF_DEREF) arrdel(*steps, at);
    ctx->turn_address = false;
}

/* An expression that is no place (TR_VALUE): a `shared` handle in what it
 * gives is to some object of its type. A number is nothing at all. */
static bool turn_value_ref(ConcurrencyCtx *ctx, Iron_Node *e, TurnRef *out) {
    const Iron_Type *t = turn_strip_nullable(turn_expr_type(e));
    if (!t || iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING ||
        t->kind == IRON_TYPE_FUNC || t->kind == IRON_TYPE_PTR)
        return false;
    memset(out, 0, sizeof(*out));
    out->type = t;
    out->own = -1;
    out->root = TR_VALUE;
    out->id = e;
    out->handle = turn_type_is_shared(t);
    out->copy = -1;
    const char *n = NULL;
    if (e->kind == IRON_NODE_METHOD_CALL) n = ((Iron_MethodCallExpr *)e)->method;
    else if (e->kind == IRON_NODE_CALL && ((Iron_CallExpr *)e)->callee &&
             ((Iron_CallExpr *)e)->callee->kind == IRON_NODE_IDENT)
        n = ((Iron_Ident *)((Iron_CallExpr *)e)->callee)->name;
    char buf[80];
    if (n || out->handle) snprintf(buf, sizeof(buf), "%s(...)", n ? n : "shared");
    else snprintf(buf, sizeof(buf), "the value given");
    out->name = iron_arena_strdup(ctx->arena, buf, strlen(buf));
    return true;
}

static bool turn_arg_ref(ConcurrencyCtx *ctx, Iron_Node *arg, TurnRef *out, TurnStep **steps, int depth,
                         bool *address, bool *sliced);

/* A view a function gives is a part of one it was given (E0369). */
static bool turn_view_given(ConcurrencyCtx *ctx, Iron_Node *call, Iron_Node **args, int argc, TurnRef *out,
                            TurnStep **steps, int depth, bool *sliced) {
    Iron_Node **values = NULL;
    for (int i = 0; i < argc; i++)
        if (turn_is_view_source(args[i])) arrput(values, args[i]);
    turn_off_path(ctx, values, sliced);
    Iron_Node *from = turn_pick_of(ctx, values);
    arrfree(values);
    *sliced = true;
    return from ? turn_arg_ref(ctx, from, out, steps, depth + 1, NULL, sliced)
                : turn_value_ref(ctx, call, out);
}

/* The place an argument is, for the function `ctx->cur_decl` that makes
 * the call: false for a value of its own (a number, a literal, a copy),
 * which is one with nothing. `*sliced`: it is a part of a view,
 * whose positions are not those of what the view is of. */
static bool turn_arg_ref(ConcurrencyCtx *ctx, Iron_Node *arg, TurnRef *out, TurnStep **steps, int depth,
                         bool *address, bool *sliced) {
    if (!arg) return false;
    if (depth > 1000) {
        ctx->turn_lost = true;
        return false;
    }
    switch ((int)arg->kind) {
        case IRON_NODE_UNARY: {
            /* The address of a place, taken for a pointer parameter: the
             * place. */
            Iron_Node *operand = ((Iron_UnaryExpr *)arg)->operand;
            if ((int)((Iron_UnaryExpr *)arg)->op == (int)IRON_TOK_TRY) return turn_value_ref(ctx, arg, out);
            if (!operand || !turn_type_is_handle(turn_expr_type(arg)) ||
                turn_type_is_handle(turn_expr_type(operand)))
                return false;
            if (address) *address = true;
            return turn_arg_ref(ctx, operand, out, steps, depth + 1, NULL, sliced);
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)arg;
            const Iron_Type *rt = turn_strip_nullable(turn_expr_type(mc->object));
            const Iron_Type *vt = turn_strip_nullable(turn_expr_type(arg));
            /* Another handle to the same object: `h.copy()`, `h.weak()`,
             * `w.shared()` (#2429). */
            if (turn_more_handle(arg))
                return turn_arg_ref(ctx, mc->object, out, steps, depth + 1, NULL, sliced);
            /* A view made of a list, an array or a view: where that is. */
            bool view = mc->method && rt && vt && vt->kind == IRON_TYPE_VIEW &&
                        (rt->kind == IRON_TYPE_ARRAY || rt->kind == IRON_TYPE_VIEW);
            if (!view && !iron_is_lending_getter(arg)) {
                if (!mc->intrinsic && vt && vt->kind == IRON_TYPE_VIEW)
                    return turn_view_given(ctx, arg, mc->args, mc->arg_count, out, steps, depth, sliced);
                return turn_value_ref(ctx, arg, out);
            }
            if (!turn_arg_ref(ctx, mc->object, out, steps, depth + 1, NULL, sliced)) return false;
            ptrdiff_t at = arrlen(*steps);
            if (!view) turn_step_push(steps, arg, ctx->turn_loop);
            turn_drop_address(ctx, steps, at);
            if (!view) {
                /* (an element) */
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
            ptrdiff_t at = arrlen(*steps);
            turn_step_push(steps, arg, ctx->turn_loop);
            turn_drop_address(ctx, steps, at);
            /* (an index into a part of a view is not the index it reads as) */
            if (*sliced && arg->kind == IRON_NODE_INDEX)
                (*steps)[arrlen(*steps) - 1].lit = (*steps)[arrlen(*steps) - 1].turn = false;
            return true;
        }
        case IRON_NODE_IDENT: {
            const Iron_ForStmt *fs = element_loop_of(arg);
            if (!fs) {
                /* A second name of a place: the place (#2429). What is not
                 * one leaves the name a value of its own, and so does a
                 * step from itself (`n = n.next`): some value of its type. */
                for (ptrdiff_t i = 0; i < arrlen(ctx->turn_path); i++)
                    if (ctx->turn_path[i] == ((const Iron_Ident *)arg)->resolved_sym) return false;
                bool cut = *sliced;
                arrput(ctx->turn_path, ((const Iron_Ident *)arg)->resolved_sym);
                Iron_Node *from = turn_origin(ctx, arg, sliced);
                if (from) {
                    ptrdiff_t at = arrlen(*steps);
                    bool addr = false;
                    /* (a handle made or given here is what the name holds) */
                    bool found = turn_arg_ref(ctx, from, out, steps, depth + 1, NULL, sliced) &&
                                 !(out->root == TR_VALUE && out->id == from);
                    (void)arrpop(ctx->turn_path);
                    if (found) {
                        const Iron_Type *ft = turn_expr_type(from);
                        if (from->kind == IRON_NODE_UNARY || !turn_type_is_handle(ft))
                            addr = turn_type_is_handle(turn_expr_type(arg));
                        ctx->turn_address = addr || (ctx->turn_address && from->kind == IRON_NODE_IDENT);
                        return true;
                    }
                    if (arrlen(*steps) > at) arrsetlen(*steps, at);
                } else {
                    (void)arrpop(ctx->turn_path);
                }
                *sliced = cut;
                ctx->turn_address = false;
                turn_ref_root(ctx, ctx->cur_decl, arg, out);
                return true;
            }
            if (!turn_arg_ref(ctx, fs->iterable, out, steps, depth + 1, NULL, sliced)) return false;
            turn_step_push(steps, (const Iron_Node *)fs, NULL);
            return true;
        }
        case IRON_NODE_CALL: {
            const Iron_Type *vt = turn_strip_nullable(turn_expr_type(arg));
            if (vt && vt->kind == IRON_TYPE_VIEW)
                return turn_view_given(ctx, arg, ((Iron_CallExpr *)arg)->args, ((Iron_CallExpr *)arg)->arg_count,
                                       out, steps, depth, sliced);
            return turn_value_ref(ctx, arg, out);
        }
        default:
            return turn_value_ref(ctx, arg, out);
    }
}

/* The type of what the view `n` is of, a view when it is not known. */
static const Iron_Type *turn_view_of(ConcurrencyCtx *ctx, Iron_Node *n) {
    const Iron_Type *t = turn_strip_nullable(turn_expr_type(n));
    const ptrdiff_t path = arrlen(ctx->turn_path);
    while (n && t && t->kind == IRON_TYPE_VIEW) {
        bool sliced = false;
        if (n->kind == IRON_NODE_METHOD_CALL) {
            n = ((Iron_MethodCallExpr *)n)->object;
        } else if (n->kind == IRON_NODE_IDENT) {
            arrput(ctx->turn_path, ((const Iron_Ident *)n)->resolved_sym);
            n = turn_origin(ctx, n, &sliced);
        } else {
            break;
        }
        if (n) t = turn_strip_nullable(turn_expr_type(n));
    }
    if (ctx->turn_path) arrsetlen(ctx->turn_path, path);
    return t;
}

/* A use in the body of a parallel `for` (`steps`: its place, with the
 * variable of a loop over a place replaced by that place) beside the own
 * elements the loop writes under other roots. */
/* A place of the loop's body for the function `ctx->cur_decl`: its root
 * followed through second names, then its own steps. `*at` receives the
 * number of steps the names gave. */
static bool turn_body_ref(ConcurrencyCtx *ctx, Iron_Node *root, Iron_Node **steps, int n,
                          const Iron_ForStmt *loop, TurnRef *out, int d, int *out_d) {
    TurnStep *st = NULL;
    bool sliced = false;
    ctx->turn_address = false;
    /* A view bound in the body: what it was made from is a use of the body
     * and is compared there, with the loop variable in it. A handle is
     * followed: the use of the body is of where it was kept, not of the
     * object. */
    const Iron_Symbol *sym = ((const Iron_Ident *)root)->resolved_sym;
    const int picks = ctx->turn_picks;
    bool inside = sym && sym->decl_node && loop && loop->body &&
                  span_within(sym->decl_node->span, loop->body->span);
    if ((inside || element_loop_of(root)) && !turn_type_is_shared(turn_expr_type(root))) {
        turn_ref_root(ctx, ctx->cur_decl, root, out);
    } else {
        ctx->turn_loop = loop;
        const bool found = turn_arg_ref(ctx, root, out, &st, 0, NULL, &sliced);
        ctx->turn_loop = NULL;
        if (!found) {
            arrfree(st);
            return false;
        }
    }
    bool pointed = ctx->turn_address;
    ctx->turn_address = false;
    *out_d = -1;
    for (int k = 0; k < n; k++) {
        ptrdiff_t at = arrlen(st);
        turn_step_push(&st, steps[k], loop);
        if (k == 0) {
            ctx->turn_address = pointed;
            turn_drop_address(ctx, &st, at);
            TurnStep *first = arrlen(st) > at ? &st[arrlen(st) - 1] : NULL;
            if (first && first->view) {
                const int all = ctx->turn_picks;
                ctx->turn_picks = picks;   /* (the choices made above) */
                const Iron_Type *of = turn_view_of(ctx, root);
                ctx->turn_picks = all;
                if (of && of->kind == IRON_TYPE_ARRAY) {
                    first->heap = !turn_elements_inline(of);
                    first->view = false;
                }
                if (sliced) first->lit = first->turn = false;
            }
        }
        if (k == d) *out_d = (int)arrlen(st) - 1;
    }
    out->own = *out_d;
    if (*out_d >= 0 && !st[*out_d].turn) *out_d = -1;
    if (!turn_ref_keep(ctx, out, st)) return false;
    if (out->wild) *out_d = out->own = -1;
    return true;
}

static bool turn_fact_hits(const TurnRef *w, int d, const TurnRef *u, bool is_len);
static bool turn_may_be_one(ConcurrencyCtx *ctx, const TurnRef *w, int d, const TurnRef *u, bool is_len);
static bool turn_sole(ConcurrencyCtx *ctx, const TurnRef *r);
static bool turn_ref_derefs(const TurnRef *r);
static void turn_ref_end(ConcurrencyCtx *ctx, TurnRef *r, const Iron_Node *use);

static bool turn_root_nameable(const TurnRef *r) {
    return r->root == TR_SELF || r->root == TR_PARAM || r->root == TR_GLOBAL || r->root == TR_CAPTURE ||
           r->root == TR_RUNS || r->root == TR_SOME;
}

/* More second names than are looked at (TURN_PICKS_MAX): nothing is known. */
static void turn_lost_error(ConcurrencyCtx *ctx, Iron_Span at) {
    emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, at,
             "cannot tell what this names while a parallel for writes its own elements: the views or "
             "handles here are assigned in too many ways to follow; give the values to a function that "
             "has the loop (E0208)");
}

/* A use that reaches another turn's element by a second name, in the body
 * of the loop itself. */
static void turn_second_name_error(TurnElements *t, Iron_Node *use, Iron_Node *root, const TurnWrite *tw,
                                   const TurnRef *w, const TurnRef *u) {
    ConcurrencyCtx *ctx = t->ctx;
    Iron_Span at = t->via ? t->via->span : use->span;
    for (int i = 0; i < ctx->diags->count; i++) {
        const Iron_Diagnostic *dg = &ctx->diags->items[i];
        if (dg->code == IRON_ERR_PARALLEL_MUTATION && dg->span.filename == at.filename &&
            dg->span.line == at.line && dg->span.col == at.col)
            return;
    }
    const char *var = t->loop->var_name;
    const char *name = root && ((Iron_Ident *)root)->name ? ((Iron_Ident *)root)->name : "?";
    const char *wt = turn_ref_text(ctx, w, var), *ut = turn_ref_text(ctx, u, var);
    char msg[700];
    if (t->via)
        snprintf(msg, sizeof(msg),
                 "cannot run '%s' in parallel for body: the closure uses '%s', every turn writes its "
                 "own element '%s', and another turn may be writing what the closure reaches (E0208)",
                 ((Iron_Ident *)t->via)->name ? ((Iron_Ident *)t->via)->name : "?", ut, wt);
    else
        snprintf(msg, sizeof(msg),
                 "cannot use '%s' this way in parallel for body: it and '%s' name one value ('%s'), "
                 "every turn writes its own element of it, and another turn may be writing the element "
                 "this reaches (E0208)",
                 name, ((Iron_Ident *)tw->place.root)->name ? ((Iron_Ident *)tw->place.root)->name : "?",
                 u->name ? u->name : "?");
    iron_diag_emit_labeled(ctx->diags, ctx->arena, IRON_DIAG_ERROR, IRON_ERR_PARALLEL_MUTATION, at,
                           iron_arena_strdup(ctx->arena, msg, strlen(msg)), "not the turn's own element",
                           t->via ? use->span : tw->at->span,
                           t->via ? "used here" : "the turn's own element is written here", NULL,
                           "copy an element no turn writes before the loop (`val first = xs[0]`), or "
                           "write a plain `for` when a turn needs another turn's element");
}

/* A function that the turns of a loop run, beside a place of the function
 * with the loop: looked at when the functions the program stores are known. */
typedef struct TurnWait {
    Iron_Node  *decl;     /* the function with the loop */
    Iron_Node  *use;
    TurnRef     w, u;
    int         d;
    const char *var;
} TurnWait;

/* A root that a caller may say more of. */
static bool turn_root_open(const TurnRef *r) {
    return r->root == TR_SELF || r->root == TR_PARAM || r->root == TR_CAPTURE;
}

static bool turn_ref_derefs(const TurnRef *r) {
    for (int k = 0; k < r->n; k++)
        if (r->step[k].kind == TF_DEREF && r->step[k].object) return true;
    return false;
}

/* Is it reached through a handle, or a pointer? */
static bool turn_ref_through(const TurnRef *r) {
    for (int k = 0; k < r->n; k++)
        if (r->step[k].kind == TF_DEREF && (r->step[k].object || r->step[k].pointee)) return true;
    return false;
}

/* One pair, for the facts of `key` (the function or lambda that has the
 * loop, ctx->cur_decl). `u` is a place (`use`), or a function the turns
 * run. True when it was reported. */
static bool turn_fact_pair(TurnElements *t, Iron_Node *use, Iron_Node *root, Iron_Node **steps, int n,
                           bool is_len, const TurnWrite *tw, const TurnRef *runs) {
    ConcurrencyCtx *ctx = t->ctx;
    TurnFact f;
    memset(&f, 0, sizeof(f));
    int ud = -1;
    bool ok = turn_body_ref(ctx, tw->place.root, tw->place.step, tw->place.n, t->loop, &f.w, tw->d, &f.d);
    if (runs) f.u = *runs;
    else ok = turn_body_ref(ctx, root, steps, n, t->loop, &f.u, -1, &ud) && ok;
    if (!ok) return false;
    if (!runs) turn_ref_end(ctx, &f.u, use);
    const bool below = runs && runs->root != TR_RUNS;
    if (below) {
        /* What a call gives, beside a place of the turns: the handles that
         * are both of the body are the thread rule's too, which does not
         * see through the call. */
        if (!turn_root_open(&f.w)) {
            if (!turn_may_be_one(ctx, &f.w, f.d, &f.u, false)) return false;
            char msg[500];
            snprintf(msg, sizeof(msg),
                     "cannot use '%s' this way in parallel for body: it may be in the same shared object as "
                     "'%s', every turn writes its own element of that, and another turn may be writing what "
                     "this reaches (E0208)",
                     turn_ref_text(ctx, &f.u, t->loop->var_name), turn_ref_text(ctx, &f.w, t->loop->var_name));
            emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, use->span, msg);
            return true;
        }
        runs = NULL;
        f.u.root = TR_SOME;
    }
    f.is_len = is_len;
    /* A copy of the written element, or of a part of it, is apart from
     * it only when nothing in it lies outside its bytes; a copy of a
     * value around the element holds a copy of the element. */
    f.u.owns = runs || below || turn_type_shares(ctx, turn_expr_type(use));
    f.w.owns = turn_type_shares(ctx, turn_expr_type(tw->d >= 0 && tw->d < tw->place.n
                                                    ? tw->place.step[tw->d] : tw->at));
    if (!runs && !below) {
        /* Two names of one value in the body. A handle that the body names
         * is the thread rule's (check_turns, borrow_threads.c), and so is
         * a pointer the loop captures (E0379 in every build). */
        const Iron_Type *wt = turn_strip_nullable(turn_expr_type(tw->place.root));
        const Iron_Type *ut = turn_strip_nullable(turn_expr_type(root));
        bool mine = t->via || (wt && wt->kind == IRON_TYPE_VIEW) || (ut && ut->kind == IRON_TYPE_VIEW);
        bool one = turn_ref_same_root(&f.w, &f.u);
        if (mine && ((one && turn_fact_hits(&f.w, f.d, &f.u, is_len)) ||
                     ((one || !turn_root_nameable(&f.w) || !turn_root_nameable(&f.u)) &&
                      turn_may_be_one(ctx, &f.w, f.d, &f.u, is_len)))) {
            turn_second_name_error(t, use, root, tw, &f.w, &f.u);
            return true;
        }
        if (one) return false;
    }
    if (runs && !turn_root_open(&f.w)) {
        TurnWait wait = { ctx->cur_decl, use, f.w, *runs, f.d, t->loop->var_name };
        for (ptrdiff_t i = 0; i < arrlen(ctx->turn_waits); i++) {
            const TurnWait *o = &ctx->turn_waits[i];
            if (o->decl == wait.decl && o->d == wait.d && turn_ref_same(&o->u, &wait.u) &&
                turn_ref_same(&o->w, &wait.w))
                return false;
        }
        arrput(ctx->turn_waits, wait);
        return false;
    }
    /* A handle the callers cannot name, to some object of its type. */
    if (!runs && (f.u.root == TR_LOCAL || f.u.root == TR_VALUE) && turn_root_open(&f.w) &&
        (turn_ref_derefs(&f.u) || f.u.end) && !turn_sole(ctx, &f.u))
        f.u.root = TR_SOME;
    if (!turn_root_nameable(&f.w) || !turn_root_nameable(&f.u)) return false;
    if (f.w.root == TR_GLOBAL && (f.u.root == TR_GLOBAL || f.u.root == TR_RUNS)) return false;
    f.use_span = use->span;
    f.wtext = turn_ref_text(ctx, &f.w, t->loop->var_name);
    f.utext = turn_ref_text(ctx, &f.u, t->loop->var_name);
    f.origin = turn_decl_name(ctx, ctx->cur_decl);
    turn_fact_add(ctx, ctx->cur_decl, &f);
    return false;
}

/* `runs`: a function the turns run, or a place that is no place of the body
 * (turn_fact_below), in place of a use of a place. */
static void turn_fact_any(TurnElements *t, Iron_Node *use, Iron_Node *root, Iron_Node **steps, int n,
                          bool is_len, const TurnRef *runs) {
    ConcurrencyCtx *ctx = t->ctx;
    Iron_Node *decls[2] = { ctx->cur_decl, ctx->cur_lambda };
    int saved = ctx->turn_pick;
    bool done = false;
    for (int k = 0; !done && k < 2; k++) {
        if (!decls[k]) continue;
        ctx->cur_decl = decls[k];
        for (ptrdiff_t w = 0; !done && w < arrlen(t->writes); w++) {
            const TurnWrite *tw = &t->writes[w];
            if (use == tw->at || (!t->via && root && same_root(root, tw->place.root))) continue;
            for (int pick = 0; !done; pick++) {
                ctx->turn_pick = pick;
                ctx->turn_picks = 1;
                done = turn_fact_pair(t, use, root, steps, n, is_len, tw, runs);
                if (pick + 1 >= ctx->turn_picks) break;
            }
            if (!done && ctx->turn_lost) {
                turn_lost_error(ctx, use->span);
                done = true;
            }
            ctx->turn_lost = false;
        }
    }
    ctx->cur_decl = decls[0];
    ctx->turn_pick = saved;
}

static void turn_fact_record(TurnElements *t, Iron_Node *use, Iron_Node *root, Iron_Node **steps,
                             bool is_len) {
    if (root) turn_fact_any(t, use, root, steps, (int)arrlen(steps), is_len, NULL);
}

/* A function the turns run: it may name the global a caller makes one with
 * the value whose own elements they write. */
static TurnRef turn_ref_runs(ConcurrencyCtx *ctx, const Iron_Node *decl, const Iron_Type *type) {
    TurnRef r;
    memset(&r, 0, sizeof(r));
    r.root = TR_RUNS;
    r.id = decl;
    r.type = decl ? NULL : type;
    r.name = decl ? turn_decl_name(ctx, decl) : "a function value";
    r.copy = r.own = -1;
    return r;
}

/* What a use reaches when it is the whole value a call is given. */
static void turn_ref_end(ConcurrencyCtx *ctx, TurnRef *r, const Iron_Node *use) {
    r->end = hmgeti(ctx->turn_whole, use) >= 0 ? turn_strip_nullable(turn_expr_type(use)) : NULL;
}

static bool turn_ref_below_call_pick(ConcurrencyCtx *ctx, Iron_Node *n, TurnRef *out) {
    TurnStep *st = NULL;
    bool sliced = false;
    ctx->turn_address = false;
    memset(out, 0, sizeof(*out));
    const bool found = turn_arg_ref(ctx, n, out, &st, 0, NULL, &sliced) && out->root == TR_VALUE;
    ctx->turn_address = false;
    if (!found) {
        arrfree(st);
        return false;
    }
    out->owns = turn_type_shares(ctx, turn_expr_type(n));
    if (!turn_ref_keep(ctx, out, st)) return false;
    turn_ref_end(ctx, out, n);
    return (turn_ref_through(out) || out->end) && !turn_sole(ctx, out);
}

/* The places `n` may be whose root is what a call gives, but for those in a
 * new object and those that hold no handle (stb_ds). ctx->turn_lost: there
 * are more than are followed. */
static TurnRef *turn_refs_below_call(ConcurrencyCtx *ctx, Iron_Node *n) {
    const int pick = ctx->turn_pick, picks = ctx->turn_picks;
    TurnRef *refs = NULL;
    for (int k = 0;; k++) {
        TurnRef r;
        ctx->turn_pick = k;
        ctx->turn_picks = 1;
        if (turn_ref_below_call_pick(ctx, n, &r)) arrput(refs, r);
        if (k + 1 >= ctx->turn_picks) break;
    }
    ctx->turn_pick = pick;
    ctx->turn_picks = picks;
    return refs;
}

static void turn_fact_below(TurnElements *t, Iron_Node *use) {
    TurnRef *refs = turn_refs_below_call(t->ctx, use);
    if (t->ctx->turn_lost) turn_lost_error(t->ctx, use->span);
    else
        for (ptrdiff_t i = 0; i < arrlen(refs); i++) turn_fact_any(t, use, NULL, NULL, 0, false, &refs[i]);
    t->ctx->turn_lost = false;
    arrfree(refs);
}

static void turn_fact_runs(TurnElements *t, Iron_Node *use, const Iron_Node *decl, const Iron_Type *type) {
    TurnRef r = turn_ref_runs(t->ctx, decl, type);
    turn_fact_any(t, use, NULL, NULL, 0, false, &r);
}

/* The place `p` of a function called, in the function that calls it:
 * `*base` receives the number of steps the argument gave. */
static bool turn_ref_at_call(ConcurrencyCtx *ctx, const TurnRef *p, Iron_Node *recv, Iron_Node **args,
                             int argc, TurnRef *out, int *base, bool *sliced) {
    *base = 0;
    *sliced = false;
    if (p->root == TR_GLOBAL || p->root == TR_RUNS || p->root == TR_SOME) {
        *out = *p;
        return true;
    }
    Iron_Ident held;
    if (p->root == TR_CAPTURE) {
        /* What a lambda names of the code around it, as this function has
         * it: the same binding in a function that is not around it. */
        const Iron_Symbol *sym = (const Iron_Symbol *)p->id;
        const Iron_Node *in = ctx->cur_decl;
        if (!in || !(span_within(sym->span, in->span) || sym->decl_node == in ||
                     (sym->decl_node && span_within(sym->decl_node->span, in->span)))) {
            *out = *p;
            return true;
        }
        memset(&held, 0, sizeof(held));
        held.span = sym->span;
        held.kind = IRON_NODE_IDENT;
        held.name = p->name;
        held.resolved_sym = (Iron_Symbol *)sym;
        held.resolved_type = sym->type;
    }
    Iron_Node *a = p->root == TR_CAPTURE ? (Iron_Node *)&held
                   : p->root == TR_SELF ? recv : (p->param < argc ? args[p->param] : NULL);
    /* (a capture is the binding itself, not a copy of it) */
    TurnStep *st = NULL;
    bool address = false;
    *sliced = false;
    ctx->turn_address = false;
    if (!a || !turn_arg_ref(ctx, a, out, &st, 0, &address, sliced)) {
        arrfree(st);
        return false;
    }
    /* (a pointer whose place was found is that place) */
    bool pointed = ctx->turn_address;
    ctx->turn_address = false;
    if (pointed && p->handle) address = true;
    /* A handle given where the function has the object. */
    if (!p->handle && !pointed) turn_step_deref(&st, turn_expr_type(a));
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
    const Iron_Type *at = turn_view_of(ctx, a);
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
    out->end = p->end;
    out->own = p->own >= 0 && !p->wild ? *base + p->own : -1;
    if (!turn_ref_keep(ctx, out, st)) return false;
    if (out->wild) out->own = -1;
    return true;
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
    }
    /* (the length of the list the turns write an element of is not written,
     * whatever part of it they write) */
    if (is_len && w->own >= 0 && !u->wild && u->n <= w->own) return false;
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
    else if (r->root == TR_CAPTURE) snprintf(buf, size, "the captured '%s'", r->name);
    else if (r->root == TR_SOME) snprintf(buf, size, "the handle '%s' it came by", r->name);
    else snprintf(buf, size, "its parameter '%s'", r->name);
    return buf;
}

/* ── Two handles that may hold one object (#2429) ────────────────────────────
 *
 * `h.run2(k)` with `h` and `k` two bindings of one `shared` object: the
 * places have two roots, or one root and two elements, and meet in the
 * object. As for two bindings the body names (check_turns), two handles to
 * one type may hold one object unless one of them is a local or a global
 * that holds a new object and never gives the handle away. */
typedef struct TurnKeptOf {
    const Iron_Node  *key;      /* the binding */
    struct TurnKept {
        bool              kept;      /* put somewhere, or given to code not in view */
        const Iron_Node **params;    /* stb_ds: the parameters it is given to */
    } value;
} TurnKeptOf;
typedef struct TurnKept TurnKept;

typedef struct {
    ConcurrencyCtx  *ctx;
    const Iron_Node *decl;
    TurnKept         out;
    Iron_Node      **seen;    /* stb_ds: the uses that keep nothing */
    const Iron_Node **lambdas; /* stb_ds: those met */
} TurnKeptScan;

static const Iron_Node *turn_param_node(const Iron_Node *callee, int k) {
    if (!turn_body_of((Iron_Node *)callee)) return NULL;
    Iron_Node **params = NULL;
    int count = 0;
    if (callee->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)callee)->params;
        count = ((const Iron_FuncDecl *)callee)->param_count;
    } else if (callee->kind == IRON_NODE_METHOD_DECL) {
        params = ((const Iron_MethodDecl *)callee)->params;
        count = ((const Iron_MethodDecl *)callee)->param_count;
        k += iron_method_recv_count((const Iron_MethodDecl *)callee);
    } else if (callee->kind == IRON_NODE_LAMBDA) {
        params = ((const Iron_LambdaExpr *)callee)->params;
        count = ((const Iron_LambdaExpr *)callee)->param_count;
    }
    return k < count ? params[k] : NULL;
}

static bool turn_names_decl(const Iron_Node *n, const Iron_Node *decl) {
    const Iron_Symbol *sym = n && n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    return sym && sym->decl_node == decl;
}

/* The method a call names on a type or on an object, NULL when it is not
 * one that is known. */
static const Iron_Node *turn_method_called(ConcurrencyCtx *ctx, const Iron_MethodCallExpr *mc) {
    if (!mc->object || !mc->method || !ctx->program) return NULL;
    if (!ctx->methods) ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    const Iron_Symbol *sym = mc->object->kind == IRON_NODE_IDENT
                                 ? ((const Iron_Ident *)mc->object)->resolved_sym : NULL;
    const char *tn = NULL;
    if (sym && sym->sym_kind == IRON_SYM_TYPE) {
        tn = ((const Iron_Ident *)mc->object)->name;
    } else {
        const Iron_Type *t = turn_shared_object(turn_expr_type(mc->object));
        if (!t) t = turn_strip_nullable(turn_expr_type(mc->object));
        if (t && t->kind == IRON_TYPE_OBJECT && t->object.decl) tn = t->object.decl->name;
    }
    return tn ? (const Iron_Node *)iron_method_index_find(ctx->methods, tn, mc->method, NULL) : NULL;
}

static void turn_kept_args(TurnKeptScan *k, const Iron_Node *callee, Iron_Node **args, int argc, int skip) {
    for (int i = 0; callee && i < argc; i++) {
        if (!turn_names_decl(args[i], k->decl) || i < skip) continue;
        const Iron_Node *param = turn_param_node(callee, i - skip);
        if (!param) continue;
        arrput(k->out.params, param);
        arrput(k->seen, args[i]);
    }
}

static bool turn_kept_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnKeptScan *k = v->ctx;
    if (k->out.kept) return false;
    Iron_Node *object = NULL;
    switch ((int)n->kind) {
        case IRON_NODE_FIELD_ACCESS: object = ((Iron_FieldAccess *)n)->object; break;
        case IRON_NODE_INDEX:        object = ((Iron_IndexExpr *)n)->object; break;
        case IRON_NODE_LAMBDA:       arrput(k->lambdas, n); break;
        case IRON_NODE_ASSIGN:
            /* (what a `var` is given is looked at with its other values) */
            if (k->decl->kind == IRON_NODE_VAR_DECL && turn_names_decl(((Iron_AssignStmt *)n)->target, k->decl))
                arrput(k->seen, ((Iron_AssignStmt *)n)->target);
            break;
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            const char *m = mc->method ? mc->method : "";
            /* (`copy()` and `weak()` of a handle are more handles) */
            if (strcmp(m, "copy") != 0 && strcmp(m, "weak") != 0) object = mc->object;
            const Iron_Node *md = turn_method_called(k->ctx, mc);
            const Iron_Symbol *sym = mc->object && mc->object->kind == IRON_NODE_IDENT
                                         ? ((Iron_Ident *)mc->object)->resolved_sym : NULL;
            /* `T.m(x, ...)`: the first argument is the receiver, which is
             * the object and not the handle. */
            bool first = md && sym && sym->sym_kind == IRON_SYM_TYPE && !((const Iron_MethodDecl *)md)->is_static;
            if (first && mc->arg_count > 0 && turn_names_decl(mc->args[0], k->decl)) arrput(k->seen, mc->args[0]);
            turn_kept_args(k, md, mc->args, mc->arg_count, first ? 1 : 0);
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)n;
            const Iron_Symbol *f = ce->callee && ce->callee->kind == IRON_NODE_IDENT
                                       ? ((Iron_Ident *)ce->callee)->resolved_sym : NULL;
            const Iron_Node *fn = f && f->decl_node && f->decl_node->kind == IRON_NODE_FUNC_DECL
                                      ? f->decl_node : turn_function_value(ce->callee);
            turn_kept_args(k, fn, ce->args, ce->arg_count, 0);
            break;
        }
        case IRON_NODE_IDENT: {
            if (!turn_names_decl(n, k->decl)) break;
            bool fine = false;
            for (ptrdiff_t i = 0; !fine && i < arrlen(k->seen); i++) fine = k->seen[i] == n;
            /* A closure holds a parameter under a name of its own, which the
             * caller does not see; a local it holds is that local. */
            for (ptrdiff_t i = 0; fine && k->decl->kind == IRON_NODE_PARAM && i < arrlen(k->lambdas); i++)
                fine = !span_within(n->span, k->lambdas[i]->span) ||
                       span_within(k->decl->span, k->lambdas[i]->span);
            if (!fine) k->out.kept = true;
            break;
        }
        default: break;
    }
    if (object && object->kind == IRON_NODE_IDENT) arrput(k->seen, object);
    return !k->out.kept;
}

/* What the code that sees the binding `decl` does with the handle in it
 * but reach into it. `given`: a use that is known to keep nothing. */
static TurnKept turn_kept_scan(ConcurrencyCtx *ctx, const Iron_Node *decl, Iron_Node *home, Iron_Node *given) {
    TurnKeptScan k = { ctx, decl, { false, NULL }, NULL, NULL };
    if (given) arrput(k.seen, given);
    Iron_Visitor v = { .ctx = &k, .visit_node = turn_kept_visit, .post_visit = NULL };
    Iron_Node *body = turn_body_of(home);
    /* (a method written in C has no body, or an empty one: `ch.send(h)`) */
    const bool shown = body && !(decl->kind == IRON_NODE_PARAM && body->kind == IRON_NODE_BLOCK &&
                                 ((Iron_Block *)body)->stmt_count == 0);
    if (shown) {
        iron_ast_walk(body, &v);
    } else if (home && (decl->kind != IRON_NODE_PARAM ||
                        (home->kind != IRON_NODE_FUNC_DECL && home->kind != IRON_NODE_METHOD_DECL))) {
        /* A global: every function may use it. (Or a parameter of a closure
         * in the value of one.) */
        for (int i = 0; !k.out.kept && i < ctx->program->decl_count; i++) {
            Iron_Node *g = ctx->program->decls[i];
            Iron_Node *b = !g ? NULL : g->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)g)->init
                              : g->kind == IRON_NODE_VAR_DECL ? ((Iron_VarDecl *)g)->init : turn_body_of(g);
            if (b) iron_ast_walk(b, &v);
        }
    } else {
        k.out.kept = true;
    }
    arrfree(k.seen);
    arrfree(k.lambdas);
    return k.out;
}

/* Is the handle in `decl`, declared in `home`, put anywhere by the code that
 * sees it, or by a function it is given to? */
static bool turn_handle_kept(ConcurrencyCtx *ctx, const Iron_Node *decl, Iron_Node *home, Iron_Node *given) {
    TurnKept first = { false, NULL };
    if (given) first = turn_kept_scan(ctx, decl, home, given);
    else arrput(first.params, decl);
    const Iron_Node **work = first.params;
    struct { const Iron_Node *key; char value; } *seen = NULL;
    bool kept = first.kept;
    while (!kept && arrlen(work) > 0) {
        const Iron_Node *param = arrpop(work);
        if (hmgeti(seen, param) >= 0) continue;
        hmput(seen, param, 1);
        ptrdiff_t at = hmgeti(ctx->turn_kept, param);
        if (at < 0) {
            const TurnName *name = turn_name_of(ctx, param);
            TurnKept made = turn_kept_scan(ctx, param, param == decl ? home : name ? name->home : NULL, NULL);
            hmput(ctx->turn_kept, param, made);
            at = hmgeti(ctx->turn_kept, param);
        }
        const TurnKept *p = &ctx->turn_kept[at].value;
        kept = p->kept;
        for (ptrdiff_t i = 0; !kept && i < arrlen(p->params); i++) arrput(work, p->params[i]);
    }
    arrfree(work);
    hmfree(seen);
    return kept;
}

static bool turn_fresh(ConcurrencyCtx *ctx, Iron_Node *e);

/* Does the local `decl` hold, whatever it is given, an object made for it? */
static bool turn_local_fresh(ConcurrencyCtx *ctx, const Iron_Node *decl) {
    if (!decl || (decl->kind != IRON_NODE_VAL_DECL && decl->kind != IRON_NODE_VAR_DECL)) return false;
    const TurnName *name = turn_name_of(ctx, decl);
    if (!name || arrlen(name->values) == 0) return false;
    /* (turn_names may grow no more, but its values are read by index: the
     * calls below look other names up) */
    for (ptrdiff_t i = 0; i < arrlen(name->values); i++)
        if (!turn_fresh(ctx, name->values[i])) return false;
    return true;
}

typedef struct { ConcurrencyCtx *ctx; int returns; bool other; Iron_Node *home; } TurnReturns;

static bool turn_returns_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnReturns *r = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind != IRON_NODE_RETURN) return !r->other;
    Iron_Node *e = ((Iron_ReturnStmt *)n)->value;
    r->returns++;
    if (e && e->kind == IRON_NODE_IDENT) {
        /* A local with a new object, returned once and kept nowhere. */
        const Iron_Symbol *sym = ((Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d || turn_decl_is_global(r->ctx, d) || !turn_local_fresh(r->ctx, d) ||
            turn_handle_kept(r->ctx, d, r->home, e))
            r->other = true;
    } else if (!turn_fresh(r->ctx, e)) {
        r->other = true;
    }
    return false;
}

typedef struct TurnFreshOf { const Iron_Node *key; bool value; } TurnFreshOf;

/* A `shared` handle to an object made here. */
static bool turn_fresh(ConcurrencyCtx *ctx, Iron_Node *e) {
    if (!e) return false;
    if (e->kind == IRON_NODE_RC) {
        const Iron_Node *in = ((Iron_RcExpr *)e)->inner;
        return in && (in->kind == IRON_NODE_CONSTRUCT || in->kind == IRON_NODE_CALL);
    }
    const Iron_Node *f = NULL;
    if (e->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)e;
        const Iron_Symbol *sym = ce->callee && ce->callee->kind == IRON_NODE_IDENT
                                     ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
        if (sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_FUNC_DECL) f = sym->decl_node;
    } else if (e->kind == IRON_NODE_METHOD_CALL && !((const Iron_MethodCallExpr *)e)->intrinsic) {
        f = turn_method_called(ctx, (const Iron_MethodCallExpr *)e);
    }
    Iron_Node *body = f ? turn_body_of((Iron_Node *)f) : NULL;
    if (!body) return false;
    ptrdiff_t at = hmgeti(ctx->turn_makes, f);
    if (at >= 0) return ctx->turn_makes[at].value;
    hmput(ctx->turn_makes, f, false);   /* (one that calls itself is not looked into) */
    TurnReturns r = { ctx, 0, false, (Iron_Node *)f };
    Iron_Visitor v = { .ctx = &r, .visit_node = turn_returns_visit, .post_visit = NULL };
    iron_ast_walk(body, &v);
    const bool fresh = r.returns > 0 && !r.other;
    hmput(ctx->turn_makes, f, fresh);
    return fresh;
}

/* The binding at the root of `r` holds a new object that no other handle
 * reaches. */
static bool turn_sole(ConcurrencyCtx *ctx, const TurnRef *r) {
    if (r->root == TR_VALUE) return turn_fresh(ctx, (Iron_Node *)r->id);
    const Iron_Node *d = NULL;
    if (r->root == TR_LOCAL || r->root == TR_CAPTURE)
        d = r->id ? ((const Iron_Symbol *)r->id)->decl_node : NULL;
    else if (r->root == TR_GLOBAL && ((const Iron_Node *)r->id)->kind == IRON_NODE_VAL_DECL)
        d = r->id;
    const TurnName *name = d ? turn_name_of(ctx, d) : NULL;
    return name && turn_local_fresh(ctx, d) && !turn_handle_kept(ctx, d, name->home, NULL);
}

/* A list or a tuple written here with new objects in it. */
static bool turn_literal_fresh(ConcurrencyCtx *ctx, const TurnRef *r) {
    const Iron_Node *e = r->root == TR_VALUE ? (const Iron_Node *)r->id : NULL;
    if (!e || e->kind != IRON_NODE_ARRAY_LIT) return false;
    const Iron_ArrayLit *al = (const Iron_ArrayLit *)e;
    for (int i = 0; i < al->element_count; i++)
        if (!turn_fresh(ctx, al->elements[i])) return false;
    return true;
}

static bool turn_object_same(ConcurrencyCtx *ctx, const Iron_Type *a, const Iron_Type *b) {
    if (!a || !b) return false;
    if (a == b || iron_type_same_value(a, b)) return true;
    if (a->kind != IRON_TYPE_INTERFACE) {
        const Iron_Type *t = a;
        a = b;
        b = t;
    }
    if (a->kind != IRON_TYPE_INTERFACE || !a->interface.decl || !a->interface.decl->name) return false;
    if (b->kind == IRON_TYPE_INTERFACE) return true;
    if (b->kind != IRON_TYPE_OBJECT || !ctx->methods) return false;
    int count = 0;
    Iron_ObjectDecl **impls = iron_method_index_implementors(ctx->methods, a->interface.decl->name, &count);
    for (int i = 0; i < count; i++)
        if (impls[i] == b->object.decl) return true;
    return false;
}

/* The same place up to the handle at step `k` of each. */
static bool turn_same_prefix(const TurnRef *a, const TurnRef *b, int k) {
    if (!turn_ref_same_root(a, b)) return false;
    for (int i = 0; i < k; i++) {
        const TurnStep *x = &a->step[i], *y = &b->step[i];
        if (x->kind != y->kind) return false;
        if (x->kind == TF_FIELD && strcmp(x->field, y->field) != 0) return false;
        if ((x->kind == TF_INDEX || x->kind == TF_ELEM) && !(x->turn && y->turn) &&
            !(x->lit && y->lit && x->val == y->val))
            return false;
    }
    return true;
}

static TurnRef turn_ref_below(const TurnRef *r, int k) {
    TurnRef out = *r;
    out.step = r->step + k + 1;
    out.n = r->n - k - 1;
    out.own = r->own > k ? r->own - k - 1 : -1;
    /* (what lies behind the handle was not copied with it) */
    out.copy = r->copy > k ? r->copy - k - 1 : -1;
    return out;
}

/* Does a value of type `t` hold a `shared` or `weak` handle to an object of
 * type `x`, at any depth and behind other handles? A closure in it is a
 * function the turns run, and is looked at as one. */
static bool turn_type_holds(ConcurrencyCtx *ctx, const Iron_Type *t, const Iron_Type *x, Iron_TypeSeen *seen) {
    if (!t) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC: {
            const Iron_Type *in = turn_shared_object(t);
            return turn_object_same(ctx, in, x) || turn_type_holds(ctx, in, x, seen);
        }
        case IRON_TYPE_NULLABLE: return turn_type_holds(ctx, t->nullable.inner, x, seen);
        case IRON_TYPE_ARRAY:    return turn_type_holds(ctx, t->array.elem, x, seen);
        case IRON_TYPE_VIEW:     return turn_type_holds(ctx, t->view.elem, x, seen);
        case IRON_TYPE_PTR:      return turn_type_holds(ctx, t->ptr.pointee, x, seen);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (turn_type_holds(ctx, t->tuple.elem_types[i], x, seen)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types || !iron_type_enter(seen, t)) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    if (turn_type_holds(ctx, t->enu.variant_payload_types[v][k], x, seen)) return true;
            }
            return false;
        case IRON_TYPE_INTERFACE: {
            if (!t->interface.decl || !t->interface.decl->name || !iron_seen_enter(seen, t->interface.decl))
                return false;
            int count = 0;
            Iron_ObjectDecl **impls =
                iron_method_index_implementors(ctx->methods, t->interface.decl->name, &count);
            for (int i = 0; i < count; i++) {
                Iron_Type self = { .kind = IRON_TYPE_OBJECT, .object.decl = impls[i] };
                if (impls[i] && turn_type_holds(ctx, &self, x, seen)) return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (turn_type_holds(ctx, t->object.elem, x, seen) || turn_type_holds(ctx, t->object.elem2, x, seen))
                return true;
            if (!od || !iron_type_enter(seen, t)) return false;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && turn_type_holds(ctx, f->resolved_type ? f->resolved_type : f->field_type_cached, x, seen))
                    return true;
            }
            return false;
        }
        default: return false;
    }
}

/* `u` is given whole to a call: may that reach the object the turns write
 * an element of, through a handle in it? */
static bool turn_end_may(ConcurrencyCtx *ctx, const TurnRef *w, int d, const TurnRef *u) {
    /* (a handle to a new object: what it holds was put there by someone) */
    const bool sole = turn_type_is_shared(u->end) && !turn_ref_derefs(u) && turn_sole(ctx, u);
    for (int p = 0; p < w->n && (d < 0 || p < d); p++) {
        if (w->step[p].kind != TF_DEREF || !w->step[p].object) continue;
        Iron_TypeSeen seen;
        iron_seen_init(&seen);
        const Iron_Type *from = sole ? turn_shared_object(u->end) : u->end;
        const bool holds = turn_type_holds(ctx, from, w->step[p].object, &seen);
        iron_seen_free(&seen);
        if (holds && !(p == 0 && turn_sole(ctx, w))) return true;
    }
    return false;
}

static bool turn_may_be_one(ConcurrencyCtx *ctx, const TurnRef *w, int d, const TurnRef *u, bool is_len) {
    if (ctx->turn_around && (w->root == TR_LOCAL || w->root == TR_VALUE || u->root == TR_LOCAL ||
                             u->root == TR_VALUE))
        return false;
    if (!ctx->methods && ctx->program)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    if (u->end && turn_end_may(ctx, w, d, u)) return true;
    int sole = -1;
    int first = 0;
    while (first < u->n && u->step[first].kind != TF_DEREF) first++;
    for (int p = 0; p < w->n && (d < 0 || p < d); p++) {
        if (w->step[p].kind != TF_DEREF || !w->step[p].object) continue;
        for (int q = 0; q < u->n; q++) {
            if (u->step[q].kind != TF_DEREF || !u->step[q].object ||
                !turn_object_same(ctx, w->step[p].object, u->step[q].object))
                continue;
            /* One handle: what lies below it was compared as it is. */
            if (p == q && turn_same_prefix(w, u, p)) continue;
            TurnRef a = turn_ref_below(w, p), b = turn_ref_below(u, q);
            if (!turn_fact_hits(&a, d >= 0 ? d - p - 1 : -1, &b, is_len)) continue;
            if (p == 0 && turn_sole(ctx, w)) continue;
            if (q == 0) {
                if (sole < 0) sole = turn_sole(ctx, u);
                if (sole) continue;
            } else if (q == first && turn_literal_fresh(ctx, u)) {
                continue;
            }
            return true;
        }
    }
    return false;
}

/* ── What a function value reads ─────────────────────────────────────────── */

typedef struct {
    ConcurrencyCtx *ctx;
    TurnRef        *refs;       /* stb_ds: the places, and the functions it runs (TR_RUNS) */
    bool            globals;    /* only places of globals */
} TurnUses;

/* More names than are followed: it may be anything. */
static void turn_uses_lost(TurnUses *tu) {
    if (!tu->ctx->turn_lost) return;
    TurnRef lost;
    memset(&lost, 0, sizeof(lost));
    lost.name = "?";
    arrput(tu->refs, lost);
    tu->ctx->turn_lost = false;
}

static bool turn_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnUses *tu = v->ctx;
    ConcurrencyCtx *ctx = tu->ctx;
    turn_mark_whole(ctx, n);
    const Iron_Node **blocks = NULL;
    turn_blocks_run(ctx, n, &blocks);
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) arrput(tu->refs, turn_ref_runs(ctx, blocks[i], NULL));
    arrfree(blocks);
    if (turn_below_call(ctx, n)) {
        TurnRef *below = turn_refs_below_call(ctx, n);
        for (ptrdiff_t i = 0; i < arrlen(below); i++) {
            below[i].root = TR_SOME;
            arrput(tu->refs, below[i]);
        }
        arrfree(below);
        turn_uses_lost(tu);
    }
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_Type *given = turn_strip_nullable(turn_expr_type(n));
        if (given && given->kind == IRON_TYPE_FUNC) arrput(tu->refs, turn_ref_runs(ctx, NULL, given));
    }
    if ((n->kind == IRON_NODE_METHOD_CALL && !is_lent_item(n) && !is_map_value(n)) || n->kind == IRON_NODE_CALL ||
        n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node **runs = NULL;
        const Iron_Type *field = turn_methods_run(ctx, n, &runs);
        for (ptrdiff_t i = 0; i < arrlen(runs); i++) {
            TurnRef r = turn_ref_runs(ctx, runs[i], NULL);
            arrput(tu->refs, r);
        }
        if (field) arrput(tu->refs, turn_ref_runs(ctx, NULL, field));
        arrfree(runs);
        return true;
    }
    if (n->kind != IRON_NODE_IDENT && !is_place_step(n)) return true;
    if (!is_turn_place(n)) return true;
    const Iron_Type *ft = turn_strip_nullable(turn_expr_type(n));
    if (ft && ft->kind == IRON_TYPE_FUNC) {
        const Iron_Node *fn = turn_function_value(n);
        /* (a parameter of the function around a closure: what that was given) */
        if (fn && fn->kind == IRON_NODE_PARAM && !span_within(fn->span, ctx->cur_decl->span)) fn = NULL;
        if (!fn || fn->kind == IRON_NODE_FUNC_DECL || (fn->kind == IRON_NODE_LAMBDA && tu->globals)) {
            arrput(tu->refs, turn_ref_runs(ctx, fn, ft));
            if (fn) return false;
        }
    }
    const int saved_pick = ctx->turn_pick, saved_picks = ctx->turn_picks;
    for (int pick = 0;; pick++) {
        TurnRef r;
        TurnStep *st = NULL;
        bool sliced = false;
        ctx->turn_pick = pick;
        ctx->turn_picks = 1;
        ctx->turn_address = false;
        memset(&r, 0, sizeof(r));
        if (turn_arg_ref(ctx, n, &r, &st, 0, NULL, &sliced)) {
            r.owns = turn_type_shares(ctx, turn_expr_type(n));
            bool keep = turn_ref_keep(ctx, &r, st);
            turn_ref_end(ctx, &r, n);
            if (keep && tu->globals && r.root != TR_GLOBAL && r.root != TR_CAPTURE &&
                !(r.root == TR_SELF && ctx->cur_decl->kind == IRON_NODE_LAMBDA)) {
                /* What the function was given is a use of the call that gave
                 * it; a handle it came by is to some object. */
                const Iron_Node *md = ctx->cur_decl;
                const bool block = md->kind == IRON_NODE_METHOD_DECL && (((const Iron_MethodDecl *)md)->is_drop ||
                                                                         ((const Iron_MethodDecl *)md)->is_copy);
                /* (no call gives a `drop` its `self`) */
                keep = (r.root == TR_LOCAL || r.root == TR_VALUE || (r.root == TR_SELF && block)) && (turn_ref_through(&r) || r.end) &&
                       !turn_sole(ctx, &r);
                r.root = TR_SOME;
            }
            if (keep) arrput(tu->refs, r);
        } else {
            arrfree(st);
        }
        if (pick + 1 >= ctx->turn_picks) break;
    }
    turn_uses_lost(tu);
    ctx->turn_pick = saved_pick;
    ctx->turn_picks = saved_picks;
    ctx->turn_address = false;
    Iron_Node *p = n;
    while (is_place_step(p)) {
        if (is_item(p)) iron_ast_walk(item_index(p), v);
        p = place_step_object(p);
    }
    return false;
}

/* The places `fn` uses, for the function ctx->cur_decl. */
static TurnRef *turn_uses_of(ConcurrencyCtx *ctx, Iron_Node *fn, bool globals) {
    TurnUses tu = { ctx, NULL, globals };
    if (!ctx->methods) ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    Iron_Visitor v = { .ctx = &tu, .visit_node = turn_uses_visit, .post_visit = NULL };
    Iron_Node *body = turn_body_of(fn);
    if (body) iron_ast_walk(body, &v);
    return tu.refs;
}

typedef struct TurnReadsOf { const Iron_Node *key; TurnRef *value; } TurnReadsOf;
typedef struct TurnStored { const Iron_Node *value; const Iron_Type *type; } TurnStored;

/* What a function reads whoever calls it: globals, and for a closure what it
 * holds of the code around it. */
static const TurnRef *turn_reads_of(ConcurrencyCtx *ctx, const Iron_Node *fn, ptrdiff_t *count) {
    ptrdiff_t at = hmgeti(ctx->turn_reads, fn);
    if (at < 0) {
        Iron_Node *saved = ctx->cur_decl;
        ctx->cur_decl = (Iron_Node *)fn;
        TurnRef *refs = turn_uses_of(ctx, (Iron_Node *)fn, true);
        ctx->cur_decl = saved;
        hmput(ctx->turn_reads, fn, refs);
        at = hmgeti(ctx->turn_reads, fn);
    }
    *count = arrlen(ctx->turn_reads[at].value);
    return ctx->turn_reads[at].value;
}

static bool turn_type_has(const Iron_Type *t, const Iron_Type *x, Iron_TypeSeen *seen) {
    if (!t) return false;
    if (t == x || iron_type_same_value(t, x)) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return turn_type_has(t->nullable.inner, x, seen);
        case IRON_TYPE_ARRAY:    return turn_type_has(t->array.elem, x, seen);
        case IRON_TYPE_RC:       return turn_type_has(t->rc.inner, x, seen);
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (turn_type_has(t->object.elem, x, seen) || turn_type_has(t->object.elem2, x, seen)) return true;
            if (!od || !iron_type_enter(seen, t)) return false;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && turn_type_has(f->resolved_type ? f->resolved_type : f->field_type_cached, x, seen))
                    return true;
            }
            return false;
        }
        /* (an address in a tuple, an enum or an interface value: not told) */
        case IRON_TYPE_TUPLE: case IRON_TYPE_ENUM: case IRON_TYPE_INTERFACE: return true;
        default: return false;
    }
}

/* Does a value of type `t` hold a checked pointer to what may be a part of
 * a value of type `of`? */
static bool turn_type_points(ConcurrencyCtx *ctx, const Iron_Type *t, const Iron_Type *of, Iron_TypeSeen *seen) {
    if (!t) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_PTR: {
            Iron_TypeSeen in;
            iron_seen_init(&in);
            const bool may = !of || turn_type_has(of, turn_strip_nullable(t->ptr.pointee), &in);
            iron_seen_free(&in);
            return may;
        }
        case IRON_TYPE_NULLABLE: return turn_type_points(ctx, t->nullable.inner, of, seen);
        case IRON_TYPE_RC:       return turn_type_points(ctx, t->rc.inner, of, seen);
        case IRON_TYPE_WEAK_RC:  return turn_type_points(ctx, t->weak_rc.inner, of, seen);
        case IRON_TYPE_ARRAY:    return turn_type_points(ctx, t->array.elem, of, seen);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (turn_type_points(ctx, t->tuple.elem_types[i], of, seen)) return true;
            return false;
        case IRON_TYPE_INTERFACE: {
            if (!t->interface.decl || !t->interface.decl->name || !iron_seen_enter(seen, t->interface.decl))
                return false;
            int count = 0;
            Iron_ObjectDecl **impls =
                iron_method_index_implementors(ctx->methods, t->interface.decl->name, &count);
            for (int i = 0; i < count; i++) {
                Iron_Type self = { .kind = IRON_TYPE_OBJECT, .object.decl = impls[i] };
                if (impls[i] && turn_type_points(ctx, &self, of, seen)) return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (turn_type_points(ctx, t->object.elem, of, seen) || turn_type_points(ctx, t->object.elem2, of, seen))
                return true;
            if (!od || !iron_type_enter(seen, t)) return false;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && turn_type_points(ctx, f->resolved_type ? f->resolved_type : f->field_type_cached, of, seen))
                    return true;
            }
            return false;
        }
        default: return false;
    }
}

static bool turn_held_points(ConcurrencyCtx *ctx, const TurnRef *w, const TurnRef *held) {
    if (held->end) {
        Iron_TypeSeen seen;
        iron_seen_init(&seen);
        const bool may = turn_type_points(ctx, held->end, w->type, &seen);
        iron_seen_free(&seen);
        if (may) return true;
    }
    for (int k = 0; k < held->n; k++) {
        const Iron_Type *to = held->step[k].pointee;
        if (held->step[k].kind != TF_DEREF || !to) continue;
        Iron_TypeSeen seen;
        iron_seen_init(&seen);
        const bool may = !w->type || turn_type_has(w->type, to, &seen);
        iron_seen_free(&seen);
        if (may) return true;
    }
    return false;
}

/* What a closure holds of the code around it, beside a place of a function
 * it is not known to be written in: the same binding, or `self` of what may
 * be the same value. */
static bool turn_held_hits(ConcurrencyCtx *ctx, const TurnRef *w, int d, const TurnRef *held) {
    /* A pointer in the closure is to a value of its type: that of the turns
     * when theirs is of that type or may have one in it. */
    if (turn_held_points(ctx, w, held)) return true;
    if (held->root == TR_CAPTURE && (w->root == TR_CAPTURE || w->root == TR_LOCAL)) {
        if (w->id != held->id) return false;
    } else if (held->root != TR_SELF || !w->type || !held->type) {
        return false;
    } else {
        const Iron_Type *a = turn_shared_object(w->type), *b = turn_shared_object(held->type);
        if (!iron_type_same_value(a ? a : w->type, b ? b : held->type)) return false;
    }
    return turn_fact_hits(w, d, held, false);
}

typedef struct {
    const Iron_Node **work;   /* stb_ds */
    struct { const Iron_Node *key; char value; } *seen;
} TurnRunSet;

/* Add the function `runs` is, or every one it may be. */
static void turn_run_add(ConcurrencyCtx *ctx, TurnRunSet *set, const TurnRef *runs) {
    const ptrdiff_t n = runs->id ? 1 : arrlen(ctx->turn_stored);
    for (ptrdiff_t i = 0; i < n; i++) {
        const Iron_Node *fn = runs->id;
        if (!fn) {
            const TurnStored *st = &ctx->turn_stored[i];
            if (st->type != runs->type && !iron_type_same_value(st->type, runs->type)) continue;
            fn = st->value;
        }
        if (hmgeti(set->seen, fn) >= 0) continue;
        hmput(set->seen, fn, 1);
        arrput(set->work, fn);
    }
}

/* Does a function the turns run (`runs`) reach, itself or through what it
 * calls, an element of a value that they write as `w`? `*may`: two handles
 * that may hold one object, not one value for certain. `direct`: only by
 * functions that are named where they are called. */
static bool turn_runs_reach(ConcurrencyCtx *ctx, const TurnRef *runs, const TurnRef *w, int d, TurnRef *hit,
                            bool *may) {
    TurnRunSet set = { NULL, NULL };
    bool found = false;
    turn_run_add(ctx, &set, runs);
    while (!found && arrlen(set.work) > 0) {
        ptrdiff_t count = 0;
        const TurnRef *refs = turn_reads_of(ctx, arrpop(set.work), &count);
        for (ptrdiff_t i = 0; !found && i < count; i++) {
            const TurnRef *u = &refs[i];
            if (u->root == TR_RUNS) {
                turn_run_add(ctx, &set, u);
                continue;
            }
            if (u->root == TR_NONE) {
                *hit = *u;
                found = *may = true;
                break;
            }
            found = u->root == TR_GLOBAL ? (turn_ref_same_root(w, u) && turn_fact_hits(w, d, u, false)) ||
                                               turn_held_points(ctx, w, u)
                                         : turn_held_hits(ctx, w, d, u);
            if (!found) found = *may = turn_may_be_one(ctx, w, d, u, false);
            if (found) *hit = *u;
        }
    }
    arrfree(set.work);
    hmfree(set.seen);
    return found;
}

/* The functions that waited (turn_fact_pair), now that those the program
 * stores are known. */
static void turn_waits_close(ConcurrencyCtx *ctx) {
    for (ptrdiff_t i = 0; i < arrlen(ctx->turn_waits); i++) {
        TurnWait t = ctx->turn_waits[i];
        TurnRef hit;
        bool may = false;
        ctx->cur_decl = t.decl;
        /* (E0380 may say it too, for a global that both name as it is; but
         * the thread rule leaves a loop with a lock in it alone) */
        if (!turn_runs_reach(ctx, &t.u, &t.w, t.d, &hit, &may)) continue;
        bool said = false;
        for (int k = 0; !said && k < ctx->diags->count; k++) {
            const Iron_Diagnostic *dg = &ctx->diags->items[k];
            said = dg->code == IRON_ERR_PARALLEL_MUTATION && dg->span.filename == t.use->span.filename &&
                   dg->span.line == t.use->span.line && dg->span.col == t.use->span.col;
        }
        if (said) continue;
        char msg[600];
        snprintf(msg, sizeof(msg),
                 "cannot run '%s' in parallel for body: it may use '%s', which %s '%s', every turn writes "
                 "its own element of that, and another turn may be writing what the function reaches "
                 "(E0208)",
                 t.u.name, turn_ref_text(ctx, &hit, t.var),
                 may ? "may lie in the same shared object as" : "is of the same value as",
                 turn_ref_text(ctx, &t.w, t.var));
        emit_err(ctx, IRON_ERR_PARALLEL_MUTATION, t.use->span, msg);
    }
    ctx->cur_decl = NULL;
}

/* ── The facts of a function at a call ───────────────────────────────────── */

/* A function with one of its parameters known: `apply(rd, g)` runs `apply`
 * with `f` the function `rd`. Its facts are kept under it, not under
 * `apply`, whose other callers give it other functions (#2429). */
typedef struct {
    Iron_Node       *decl;     /* the function */
    const Iron_Node *param;    /* the parameter */
    const Iron_Node *value;    /* the function or the lambda it holds */
} TurnFrame;
typedef struct { const Iron_Node *param, *value; } TurnFrameKey;

static const char *turn_callee_name(ConcurrencyCtx *ctx, const Iron_Node *call, const Iron_Node *callee) {
    if (!callee || callee->kind != IRON_NODE_LAMBDA) return turn_decl_name(ctx, callee);
    const Iron_Node *f = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->callee : NULL;
    return f && f->kind == IRON_NODE_IDENT && ((const Iron_Ident *)f)->name ? ((const Iron_Ident *)f)->name
                                                                            : "a closure";
}

/* One fact at one call, for one choice of second names. `u` is the use
 * when it is not one of `f` (a place a closure given to the function
 * uses). True when the caller, `key`, gained a fact. */
static bool turn_place_fact(ConcurrencyCtx *ctx, Iron_Node *key, Iron_Node *call, Iron_Node *callee,
                            const TurnFact *f, const TurnRef *given, Iron_Node *recv, Iron_Node **args,
                            int argc) {
    TurnFact g = *f;
    if (given && given->root == TR_NONE) {
        ctx->turn_lost = true;
        return false;
    }
    int wb = 0, ub = 0;
    bool wsliced = false, usliced = false;
    if (!turn_ref_at_call(ctx, &f->w, recv, args, argc, &g.w, &wb, &wsliced)) return false;
    if (given) g.u = *given;
    else if (!turn_ref_at_call(ctx, &f->u, recv, args, argc, &g.u, &ub, &usliced)) return false;
    g.d = f->d >= 0 && !g.w.wild && !wsliced && wb + f->d < g.w.n ? wb + f->d : -1;
    bool one = turn_ref_same_root(&g.w, &g.u), may = false;
    TurnRef hit;
    if (g.u.root == TR_RUNS) {
        if (turn_root_open(&g.w)) return key && turn_fact_add(ctx, key, &g);
        if (!turn_runs_reach(ctx, &g.u, &g.w, g.d, &hit, &may)) return false;
        if (may) g.u.name = hit.name;
        one = true;
    } else if (one) {
        if (!turn_fact_hits(&g.w, g.d, &g.u, g.is_len)) {
            may = turn_may_be_one(ctx, &g.w, g.d, &g.u, g.is_len);
            if (!may) return false;
        }
    } else {
        /* Two values here; one for a caller that makes them so. */
        /* A closure is called where what it holds has no name: its value is
         * the one it was made with, and the other is known here. */
        const bool held = (g.w.root == TR_CAPTURE && !turn_root_open(&g.u)) ||
                          (g.u.root == TR_CAPTURE && !turn_root_open(&g.w));
        may = held && turn_may_be_one(ctx, &g.w, g.d, &g.u, g.is_len);
        if (turn_root_open(&g.w) && (g.u.root == TR_LOCAL || g.u.root == TR_VALUE) &&
            (turn_ref_derefs(&g.u) || g.u.end) && !turn_sole(ctx, &g.u))
            g.u.root = TR_SOME;
        bool up = !may && turn_root_nameable(&g.w) && turn_root_nameable(&g.u) &&
                  (turn_root_open(&g.w) || turn_root_open(&g.u));
        if (up) return key && turn_fact_add(ctx, key, &g);
        if (!may) may = turn_may_be_one(ctx, &g.w, g.d, &g.u, g.is_len);
        if (!may) return false;
    }
    if (hmgeti(ctx->turn_reported, call) >= 0) return false;
    hmput(ctx->turn_reported, call, 1);
    /* `f(xs, xs)` for a `var` parameter is E0328 already. */
    for (int k = 0; k < ctx->diags->count; k++) {
        const Iron_Diagnostic *dg = &ctx->diags->items[k];
        if (dg->code == IRON_ERR_LIST_IMPLICIT_COPY && dg->level == IRON_DIAG_ERROR &&
            span_within(dg->span, call->span))
            return false;
    }
    const char *name = turn_callee_name(ctx, call, callee);
    char a[120], b[200], where[260], msg[900], label[200];
    if (strcmp(f->origin, name) == 0) snprintf(where, sizeof(where), "its parallel for");
    else snprintf(where, sizeof(where), "the parallel for of '%s', which it calls,", f->origin);
    if (f->u.root == TR_RUNS)
        snprintf(b, sizeof(b), "the function '%s' it runs", f->u.name ? f->u.name : "?");
    else if (given)
        snprintf(b, sizeof(b), "the function given as '%s'", f->u.name ? f->u.name : "?");
    else
        turn_root_words(&f->u, b, sizeof(b));
    if (may)
        snprintf(msg, sizeof(msg),
                 "cannot call '%s' here: %s and %s may hold one shared object in this call ('%s' and "
                 "'%s'), and %s writes '%s' in every turn while it uses '%s': another turn may be "
                 "writing what that reaches (E0208)",
                 name, turn_root_words(&f->w, a, sizeof(a)), b, g.w.name ? g.w.name : "?",
                 g.u.name ? g.u.name : "?", where, f->wtext, f->utext);
    else
        snprintf(msg, sizeof(msg),
                 "cannot call '%s' here: %s and %s reach one value in this call ('%s'), and %s writes "
                 "'%s' in every turn while it uses '%s': another turn may be writing what that "
                 "reaches (E0208)",
                 name, turn_root_words(&f->w, a, sizeof(a)), b, g.w.name ? g.w.name : "?", where,
                 f->wtext, f->utext);
    if (may) snprintf(label, sizeof(label), "two handles that may hold one object");
    else snprintf(label, sizeof(label), "'%s' is given under two names", g.w.name ? g.w.name : "?");
    iron_diag_emit_labeled(ctx->diags, ctx->arena, IRON_DIAG_ERROR, IRON_ERR_PARALLEL_MUTATION,
                           call->span, iron_arena_strdup(ctx->arena, msg, strlen(msg)),
                           iron_arena_strdup(ctx->arena, label, strlen(label)), f->use_span,
                           "used here while every turn writes its own element", NULL,
                           "give the call a copy for the one it only reads (`x.copy()`), or two "
                           "different values");
    return false;
}

/* The function an argument is, when it is in view. `*type`: its type, when
 * it is a function that is not. */
static const Iron_Node *turn_given_function(const Iron_Node *arg, const Iron_Type **type) {
    const Iron_Type *t = turn_strip_nullable(turn_expr_type(arg));
    if (!t || t->kind != IRON_TYPE_FUNC) return NULL;
    const Iron_Node *fn = turn_function_value(arg);
    if (!fn) *type = t;
    return fn && (fn->kind == IRON_NODE_FUNC_DECL || fn->kind == IRON_NODE_LAMBDA) ? fn : NULL;
}

/* The facts kept under `from` (the function `callee`, or a frame of it) at
 * one call of it in ctx->cur_decl, from the `*done`th on (those before
 * were placed here already). `recv` is NULL for a new object. True when
 * the caller, `key`, gained a fact. */
static bool turn_call_facts(ConcurrencyCtx *ctx, Iron_Node *key, Iron_Node *call, Iron_Node *from,
                            Iron_Node *callee, Iron_Node *recv, Iron_Node **args, int argc, int *done) {
    ptrdiff_t at = hmgeti(ctx->turn_facts, from);
    if (at < 0) return false;
    bool gained = false;
    ptrdiff_t first = *done;
    *done = (int)arrlen(ctx->turn_facts[at].value);
    /* (the list may move, and grow, when the caller is the callee: what
     * is added is placed when the callee comes up again) */
    for (ptrdiff_t i = first; i < *done; i++) {
        TurnFact f = ctx->turn_facts[hmgeti(ctx->turn_facts, from)].value[i];
        /* A function parameter the turns run: what is given for it. */
        const Iron_Type *hidden = NULL;
        const Iron_Node *fn = f.u.root == TR_PARAM && f.u.n == 0 && f.u.param < argc
                                  ? turn_given_function(args[f.u.param], &hidden) : NULL;
        TurnRef *given = NULL;
        if (hidden || (fn && fn->kind == IRON_NODE_FUNC_DECL)) {
            arrput(given, turn_ref_runs(ctx, fn, hidden));
        } else if (fn) {
            ctx->turn_pick = 0;
            ctx->turn_picks = 1;
            given = turn_uses_of(ctx, (Iron_Node *)fn, false);
        }
        for (ptrdiff_t u = 0; u < (fn || hidden ? arrlen(given) : 1); u++) {
            for (int pick = 0;; pick++) {
                ctx->turn_pick = pick;
                ctx->turn_picks = 1;
                if (turn_place_fact(ctx, key, call, callee, &f, given ? &given[u] : NULL, recv, args, argc))
                    gained = true;
                if (pick + 1 >= ctx->turn_picks) break;
            }
            if (ctx->turn_lost && hmgeti(ctx->turn_reported, call) < 0) {
                hmput(ctx->turn_reported, call, 1);
                turn_lost_error(ctx, call->span);
            }
            ctx->turn_lost = false;
        }
        ctx->turn_pick = 0;
        arrfree(given);
    }
    return gained;
}

/* One call of the program: what may be called, by whom, with what. */
typedef struct {
    Iron_Node  *key;       /* the facts gained are of it: the caller, or a frame of it */
    Iron_Node  *caller;    /* NULL in the value of a global */
    Iron_Node  *call;
    Iron_Node  *from;      /* the facts placed are of it: the callee, or a frame of it */
    Iron_Node  *callee;
    Iron_Node  *recv;      /* NULL for a new object and a function */
    Iron_Node **args;
    int         argc;
    int         done;      /* facts of the callee placed at this call */
    bool        around;    /* the call is in a lambda of the caller: a parameter of it
                            * is known where the lambda is called, not here */
    bool        named;     /* the call as it is written, once: not a frame, not a guess */
} TurnEdge;

typedef struct { Iron_Node *key; int *value; } TurnEdgesOf;

/* What a function does with a function parameter: calls it, or gives it to
 * another (`callee`, its argument `arg`). */
typedef struct {
    const Iron_Node *param;
    Iron_Node       *caller, *call, *callee, *recv;
    Iron_Node      **args;
    int              argc, arg;
} TurnParamUse;

/* A call of a function value that nothing in view shows. */
typedef struct {
    Iron_Node       *caller, *call;
    Iron_Node      **args;
    int              argc;
    const Iron_Type *type;
} TurnUnknown;

/* A function value that nothing in view shows, given to a function. */
typedef struct {
    Iron_Node       *keys[2], *call, *callee, *recv;
    Iron_Node      **args;
    int              argc, arg;
    const Iron_Type *type;
    ptrdiff_t        done;     /* stored functions placed */
} TurnHidden;

typedef struct { const Iron_Node *key; const Iron_Type *value; } TurnTypeOf;
typedef struct { const Iron_Node *key; char value; } TurnNodeSet;

typedef struct {
    ConcurrencyCtx *ctx;
    TurnEdge       *edges;      /* stb_ds */
    TurnEdgesOf    *by_callee;  /* stb_ds hash map: the edges that place its facts */
    Iron_Node     **lambdas;    /* stb_ds: the lambdas around the node visited */
    TurnParamUse   *uses;       /* stb_ds */
    TurnUnknown    *unknown;    /* stb_ds */
    TurnHidden     *hidden;     /* stb_ds */
    TurnFrame     **frames;     /* stb_ds, each of the arena */
    struct { TurnFrameKey key; TurnFrame *value; } *frame_of;   /* stb_ds hash map */
    struct { const Iron_Node *key; int *value; } *uses_of;      /* stb_ds: indexes in `uses` */
    TurnNodeSet    *followed;   /* function values whose use is one of the above */
    TurnTypeOf     *param_kept; /* parameters whose function is put somewhere */
} TurnCalls;

static void turn_edge_add(TurnCalls *tc, Iron_Node *key, Iron_Node *caller, Iron_Node *call,
                          Iron_Node *from, Iron_Node *callee, Iron_Node *recv, Iron_Node **args,
                          int argc) {
    TurnEdge e = { key, caller, call, from, callee, recv, args, argc, 0, false, false };
    e.around = arrlen(tc->lambdas) > 0 && !(caller && caller->kind == IRON_NODE_LAMBDA);
    ptrdiff_t at = hmgeti(tc->by_callee, from);
    int *list = at >= 0 ? tc->by_callee[at].value : NULL;
    arrpush(list, (int)arrlen(tc->edges));
    hmput(tc->by_callee, from, list);
    arrpush(tc->edges, e);
}

static const Iron_Node *turn_param_at(const Iron_Node *callee, int arg) {
    Iron_Node **params = NULL;
    int count = 0;
    if (callee->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)callee)->params;
        count = ((const Iron_FuncDecl *)callee)->param_count;
    } else if (callee->kind == IRON_NODE_METHOD_DECL) {
        params = ((const Iron_MethodDecl *)callee)->params;
        count = ((const Iron_MethodDecl *)callee)->param_count;
        arg += iron_method_recv_count((const Iron_MethodDecl *)callee);
    } else if (callee->kind == IRON_NODE_LAMBDA) {
        params = ((const Iron_LambdaExpr *)callee)->params;
        count = ((const Iron_LambdaExpr *)callee)->param_count;
    }
    return arg < count ? params[arg] : NULL;
}

/* The frame of `callee` with its argument `arg` the function `value`. */
static Iron_Node *turn_frame(TurnCalls *tc, Iron_Node *callee, int arg, const Iron_Node *value) {
    const Iron_Node *param = turn_param_at(callee, arg);
    if (!param) return NULL;
    TurnFrameKey id = { param, value };
    ptrdiff_t at = hmgeti(tc->frame_of, id);
    if (at >= 0) return (Iron_Node *)(void *)tc->frame_of[at].value;
    TurnFrame *f = iron_arena_alloc(tc->ctx->arena, sizeof(TurnFrame), _Alignof(TurnFrame));
    if (!f) return NULL;
    f->decl = callee;
    f->param = param;
    f->value = value;
    arrput(tc->frames, f);
    hmput(tc->frame_of, id, f);
    return (Iron_Node *)(void *)f;   /* only a key */
}

static void turn_followed(TurnCalls *tc, const Iron_Node *n) { hmput(tc->followed, n, 1); }

/* `fn` is run or given on under the name of a parameter. A closure that does
 * that holds what the parameter was given: it is put somewhere. */
static void turn_param_held(TurnCalls *tc, const Iron_Node *fn, const Iron_Type *type) {
    if (arrlen(tc->lambdas) && !span_within(fn->span, arrlast(tc->lambdas)->span))
        hmput(tc->param_kept, fn, type);
}

static void turn_edge(TurnCalls *tc, Iron_Node *call, Iron_Node *callee, Iron_Node *recv,
                      Iron_Node **args, int argc) {
    Iron_Node *callers[2] = { tc->ctx->cur_decl, arrlen(tc->lambdas) ? arrlast(tc->lambdas) : NULL };
    for (int k = 0; k < (callers[1] ? 2 : 1); k++)
        turn_edge_add(tc, callers[k], callers[k], call, callee, callee, recv, args, argc);
    tc->edges[arrlen(tc->edges) - (callers[1] ? 2 : 1)].named = true;
    bool body = turn_body_of(callee) != NULL;
    for (int i = 0; i < argc; i++) {
        const Iron_Type *t = turn_strip_nullable(turn_expr_type(args[i]));
        if (!body || !t || t->kind != IRON_TYPE_FUNC) continue;
        const Iron_Node *fn = turn_function_value(args[i]);
        if (!turn_param_at(callee, i)) continue;
        if (!fn) {
            TurnHidden h = { { callers[0], callers[1] }, call, callee, recv, args, argc, i, t, 0 };
            arrput(tc->hidden, h);
            continue;
        }
        turn_followed(tc, args[i]);
        if (fn->kind == IRON_NODE_PARAM) {
            turn_param_held(tc, fn, t);
            TurnParamUse u = { fn, callers[0], call, callee, recv, args, argc, i };
            arrput(tc->uses, u);
            continue;
        }
        Iron_Node *frame = turn_frame(tc, callee, i, fn);
        for (int k = 0; frame && k < (callers[1] ? 2 : 1); k++)
            turn_edge_add(tc, callers[k], callers[k], call, frame, callee, recv, args, argc);
    }
}

/* A call of the function value `f` (NULL: of one a field holds). */
static void turn_value_call(TurnCalls *tc, Iron_Node *call, Iron_Node *f, const Iron_Type *type,
                            Iron_Node **args, int argc) {
    type = turn_strip_nullable(type);
    if (!type || type->kind != IRON_TYPE_FUNC) return;
    const Iron_Node *fn = f ? turn_function_value(f) : NULL;
    if (fn) turn_followed(tc, f);
    if (fn && fn->kind != IRON_NODE_PARAM) {
        turn_edge(tc, call, (Iron_Node *)fn, NULL, args, argc);
    } else if (fn) {
        turn_param_held(tc, fn, type);
        TurnParamUse u = { fn, tc->ctx->cur_decl, call, NULL, NULL, args, argc, 0 };
        arrput(tc->uses, u);
    } else {
        TurnUnknown u = { tc->ctx->cur_decl, call, args, argc, type };
        arrput(tc->unknown, u);
    }
}

static void turn_store(TurnCalls *tc, const Iron_Node *value, const Iron_Type *type) {
    ConcurrencyCtx *ctx = tc->ctx;
    for (ptrdiff_t i = 0; i < arrlen(ctx->turn_stored); i++)
        if (ctx->turn_stored[i].value == value) return;
    TurnStored s = { value, type };
    arrput(ctx->turn_stored, s);
}

/* A function value named where no rule above follows it. */
static void turn_value_kept(TurnCalls *tc, const Iron_Node *n) {
    const Iron_Type *t = turn_strip_nullable(turn_expr_type(n));
    if (!t || t->kind != IRON_TYPE_FUNC || hmgeti(tc->followed, n) >= 0) return;
    const Iron_Node *fn = turn_function_value(n);
    if (!fn) return;
    if (fn->kind == IRON_NODE_PARAM) hmput(tc->param_kept, fn, t);
    else turn_store(tc, fn, t);
}

/* The calls a frame makes of its function, and the functions it gives it
 * to; then the calls of a function value that is not in view, which may
 * run any function of the type that the program puts somewhere (as the
 * call of an interface method may run every implementation). */
static void turn_frames_close(TurnCalls *tc) {
    ConcurrencyCtx *ctx = tc->ctx;
    for (ptrdiff_t k = 0; k < arrlen(tc->uses); k++) {
        ptrdiff_t of = hmgeti(tc->uses_of, tc->uses[k].param);
        int *list = of >= 0 ? tc->uses_of[of].value : NULL;
        arrput(list, (int)k);
        hmput(tc->uses_of, tc->uses[k].param, list);
    }
    ptrdiff_t done = 0;
    bool more = true;
    while (more) {
        for (; done < arrlen(tc->frames); done++) {
            TurnFrame *f = tc->frames[done];
            Iron_Node *key = (Iron_Node *)(void *)f;
            const ptrdiff_t of = hmgeti(tc->uses_of, f->param);
            const int *list = of >= 0 ? tc->uses_of[of].value : NULL;
            for (ptrdiff_t k = 0; k < arrlen(list); k++) {
                TurnParamUse u = tc->uses[list[k]];
                if (!u.callee) {
                    turn_edge_add(tc, key, u.caller, u.call, (Iron_Node *)f->value, (Iron_Node *)f->value,
                                  NULL, u.args, u.argc);
                    continue;
                }
                Iron_Node *to = turn_frame(tc, u.callee, u.arg, f->value);
                if (to) turn_edge_add(tc, key, u.caller, u.call, to, u.callee, u.recv, u.args, u.argc);
            }
            ptrdiff_t kept = hmgeti(tc->param_kept, f->param);
            if (kept >= 0) turn_store(tc, f->value, tc->param_kept[kept].value);
        }
        /* A function given that nothing shows: any that is stored. */
        for (ptrdiff_t i = 0; i < arrlen(tc->hidden); i++) {
            TurnHidden h = tc->hidden[i];
            for (; h.done < arrlen(ctx->turn_stored); h.done++) {
                const TurnStored st = ctx->turn_stored[h.done];
                if (st.type != h.type && !iron_type_same_value(st.type, h.type)) continue;
                Iron_Node *frame = turn_frame(tc, h.callee, h.arg, st.value);
                for (int k = 0; frame && k < (h.keys[1] ? 2 : 1); k++)
                    turn_edge_add(tc, h.keys[k], h.keys[k], h.call, frame, h.callee, h.recv, h.args, h.argc);
            }
            tc->hidden[i].done = h.done;
        }
        more = done < arrlen(tc->frames);
    }
    for (ptrdiff_t i = 0; i < arrlen(tc->unknown); i++) {
        const TurnUnknown *u = &tc->unknown[i];
        for (ptrdiff_t k = 0; k < arrlen(ctx->turn_stored); k++) {
            const TurnStored *s = &ctx->turn_stored[k];
            if (s->type != u->type && !iron_type_same_value(s->type, u->type)) continue;
            turn_edge_add(tc, u->caller, u->caller, u->call, (Iron_Node *)s->value, (Iron_Node *)s->value,
                          NULL, u->args, u->argc);
        }
    }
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
    if (n->kind == IRON_NODE_VAL_DECL && !((Iron_ValDecl *)n)->is_global &&
        ((Iron_ValDecl *)n)->binding_count == 0 && ((Iron_ValDecl *)n)->init)
        turn_followed(tc, ((Iron_ValDecl *)n)->init);   /* (its name is) */
    if (n->kind == IRON_NODE_IDENT || n->kind == IRON_NODE_LAMBDA) turn_value_kept(tc, n);
    if (n->kind == IRON_NODE_LAMBDA) arrput(tc->lambdas, n);
    if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *ce = (Iron_CallExpr *)n;
        if (!ce->callee) return true;
        if (ce->callee->kind != IRON_NODE_IDENT) {
            turn_value_call(tc, n, ce->callee, turn_expr_type(ce->callee), ce->args, ce->arg_count);
            return true;
        }
        Iron_Ident *id = (Iron_Ident *)ce->callee;
        const Iron_Symbol *sym = id->resolved_sym;
        if (!sym) return true;
        if (sym->sym_kind == IRON_SYM_TYPE && id->name) {
            int count = 0;
            Iron_MethodDecl **inits = iron_method_index_inits(ctx->methods, id->name, &count);
            for (int i = 0; i < count; i++)
                if (inits[i]) turn_edge(tc, n, (Iron_Node *)inits[i], NULL, ce->args, ce->arg_count);
        } else if (sym->decl_node && sym->decl_node->kind == IRON_NODE_FUNC_DECL) {
            turn_followed(tc, ce->callee);
            turn_edge(tc, n, sym->decl_node, NULL, ce->args, ce->arg_count);
        } else {
            turn_value_call(tc, n, ce->callee, turn_expr_type(ce->callee), ce->args, ce->arg_count);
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
            const Iron_Type *ft = turn_called_field(ctx, t->object.decl, mc->method);
            if (ft) turn_value_call(tc, n, NULL, ft, mc->args, mc->arg_count);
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

static void turn_calls_post(Iron_Visitor *v, Iron_Node *n) {
    TurnCalls *tc = (TurnCalls *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA && arrlen(tc->lambdas) && arrlast(tc->lambdas) == n)
        (void)arrpop(tc->lambdas);
}

/* Place the turn facts at every call of the program, until no function
 * gains one. Run when some parallel `for` gave a fact. */
static void check_turn_facts(ConcurrencyCtx *ctx) {
    if ((ctx->turn_fact_count == 0 && arrlen(ctx->turn_waits) == 0 && !arrlen(ctx->turn_params)) ||
        !ctx->program)
        return;
    if (!ctx->methods)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    TurnCalls tc;
    memset(&tc, 0, sizeof(tc));
    tc.ctx = ctx;
    Iron_Visitor v = { .ctx = &tc, .visit_node = turn_calls_visit, .post_visit = turn_calls_post };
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
            if (body && ((Iron_ValDecl *)decl)->binding_count == 0) turn_followed(&tc, body);
        } else if (decl->kind == IRON_NODE_VAR_DECL) {
            body = ((Iron_VarDecl *)decl)->init;
        }
        if (body) iron_ast_walk(body, &v);
    }
    turn_frames_close(&tc);
    turn_waits_close(ctx);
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
            ctx->turn_around = e->around;
            if (turn_call_facts(ctx, e->key, e->call, e->from, e->callee, e->recv, e->args, e->argc,
                                &e->done) &&
                hmgeti(queued, e->key) < 0) {
                arrpush(work, e->key);
                hmput(queued, e->key, 1);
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
            if (e->named && tp.index < e->argc) check_closure_given(ctx, e->call, e->args[tp.index], &tp);
        }
    }
    ctx->cur_decl = NULL;
    ctx->turn_around = false;
    arrfree(work);
    hmfree(queued);
    for (ptrdiff_t i = 0; i < hmlen(tc.by_callee); i++) arrfree(tc.by_callee[i].value);
    hmfree(tc.by_callee);
    arrfree(tc.edges);
    arrfree(tc.lambdas);
    arrfree(tc.uses);
    arrfree(tc.unknown);
    arrfree(tc.hidden);
    hmfree(tc.frame_of);
    for (ptrdiff_t i = 0; i < hmlen(tc.uses_of); i++) arrfree(tc.uses_of[i].value);
    hmfree(tc.uses_of);
    arrfree(tc.frames);
    hmfree(tc.followed);
    hmfree(tc.param_kept);
}

static void turn_facts_free(ConcurrencyCtx *ctx) {
    for (ptrdiff_t i = 0; i < hmlen(ctx->turn_facts); i++) arrfree(ctx->turn_facts[i].value);
    hmfree(ctx->turn_facts);
    hmfree(ctx->turn_reported);
    arrfree(ctx->turn_path);
    for (ptrdiff_t i = 0; i < hmlen(ctx->turn_names); i++) {
        arrfree(ctx->turn_names[i].value.values);
        arrfree(ctx->turn_names[i].value.aimed);
    }
    hmfree(ctx->turn_names);
    for (ptrdiff_t i = 0; i < hmlen(ctx->turn_kept); i++) arrfree(ctx->turn_kept[i].value.params);
    hmfree(ctx->turn_kept);
    hmfree(ctx->turn_makes);
    hmfree(ctx->turn_whole);
    for (ptrdiff_t i = 0; i < hmlen(ctx->turn_blocks); i++) arrfree(ctx->turn_blocks[i].value);
    hmfree(ctx->turn_blocks);
    for (ptrdiff_t i = 0; i < hmlen(ctx->turn_reads); i++) arrfree(ctx->turn_reads[i].value);
    hmfree(ctx->turn_reads);
    arrfree(ctx->turn_waits);
    arrfree(ctx->turn_stored);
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
    Iron_Node     **lambdas;   /* stb_ds: the lambdas around this node */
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
            Iron_Node *around = h->ctx->cur_lambda;
            if (arrlen(h->lambdas)) h->ctx->cur_lambda = arrlast(h->lambdas);
            h->ctx->in_hidden++;
            walk_stmt(h->ctx, n);
            h->ctx->in_hidden--;
            h->ctx->cur_lambda = around;
        }
        return false;
    }
    if (!statement_walk_enters(n->kind)) h->hidden++;
    if (n->kind == IRON_NODE_LAMBDA) arrput(h->lambdas, n);
    return true;
}

static void hidden_loops_post(Iron_Visitor *v, Iron_Node *n) {
    HiddenLoops *h = (HiddenLoops *)v->ctx;
    if (!statement_walk_enters(n->kind)) h->hidden--;
    if (n->kind == IRON_NODE_LAMBDA && arrlen(h->lambdas)) (void)arrpop(h->lambdas);
}

/* `root` is a block the statement walk has been through, or the value of
 * a global (`in_value`: no statement walk reaches anything in it). */
static void walk_hidden_loops(ConcurrencyCtx *ctx, Iron_Node *root, bool in_value) {
    if (!root) return;
    HiddenLoops h = { ctx, in_value ? 1 : 0, NULL };
    Iron_Visitor v = { .ctx = &h, .visit_node = hidden_loops_visit,
                       .post_visit = hidden_loops_post };
    iron_ast_walk(root, &v);
    arrfree(h.lambdas);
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
    turn_facts_free(&ctx);
    hmfree(ctx.view_reads);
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
    hmfree(ctx.view_reads);

    arrfree(ctx.local_decls);
    arrfree(ctx.own_writes);
    arrfree(ctx.spawn_writes);
    arrfree(ctx.spawn_reads);
    arrfree(ctx.spawn_mutable_reads);
    iron_method_index_free(ctx.methods);
    iron_object_index_free(objects);
}
