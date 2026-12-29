/* escape.c — Escape analysis pass for Iron.
 *
 * Pass 3 of the semantic pipeline: determines whether heap-allocated values
 * outlive their declaring scope.
 *
 * For each function:
 *   1. Collect heap allocations and their binding names.
 *   2. Collect free/leak targets.
 *   3. Determine escape: return expressions, assignments to outer-scope variables.
 *   4. Mark auto_free on non-escaping heap nodes.
 *   5. Emit E0207 for escaping heaps without free/leak.
 *   6. Validate free/leak operands (E0212, E0213, E0214).
 */

#include "analyzer/escape.h"
#include "analyzer/check_reuse.h"
#include "analyzer/borrow_conditions.h"
#include "analyzer/list_ownership.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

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

/* Associates a bound name with its heap expression node. */
typedef struct {
    const char    *name;        /* variable name that holds the heap value */
    Iron_HeapExpr *heap_node;   /* the IRON_NODE_HEAP expression */
} HeapBinding;

/* A `free` that is reached with its binding already freed; `deferred`: when
 * a scope is left. */
struct Again { const Iron_Node *node; int binding; bool deferred; };

typedef struct {
    Iron_Arena    *arena;
    Iron_DiagList *diags;

    /* Heap bindings in the current function */
    HeapBinding   *heap_bindings;  /* stb_ds dynamic array */

    /* Names that have been freed (via free stmt) */
    const char   **freed_names;    /* stb_ds dynamic array */

    /* Names whose current allocation was released by an immediate free/leak.
     * A fresh heap assignment consumes this state. Deferred releases do not
     * count: replacing the binding before scope exit would leak the old value. */
    const char   **released_names; /* stb_ds dynamic array */
    int            defer_depth;

    /* Names that have been leaked (via leak stmt) */
    const char   **leaked_names;   /* stb_ds dynamic array */

    /* Names that escape (appear in return or outer assignment) */
    const char   **escaped_names;  /* stb_ds dynamic array */

    /* Phase 31 DBG-06: names that have already had a `free` recorded in
     * lexical order within the current function. A later `free` of a name
     * already in this set may be a second one (W0607): freed_again() says
     * whether a path leads from one to the other. */
    const char   **seen_freed_names;  /* stb_ds dynamic array */

    /* W0607: the function, how many `spawn` bodies are open, the names a
     * `spawn` body frees, and, once a second `free` was met, the ones a
     * path reaches with the value already freed. */
    Iron_Node       *function;
    int              spawn_depth;
    const char     **task_freed_names;  /* stb_ds dynamic array */
    struct Again    *again;             /* stb_ds dynamic array */
    bool             again_known;       /* the paths were followed to the end */
    bool             again_done;
    const Iron_FlowBindings *bindings;  /* those `again` numbers */

    /* HARD-05: cooperative cancellation flag (NULL means never cancel). */
    const _Atomic bool *cancel_flag;
} EscapeCtx;

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static bool name_in_list(const char **list, const char *name) {
    int n = arrlen(list);
    for (int i = 0; i < n; i++) {
        if (strcmp(list[i], name) == 0) return true;
    }
    return false;
}

static void remove_name(const char ***list, const char *name) {
    int n = arrlen(*list);
    for (int i = n - 1; i >= 0; i--) {
        if (strcmp((*list)[i], name) == 0) {
            arrdel(*list, i);
            return;
        }
    }
}

/* Find the HeapExpr binding for a given name, or NULL. */
static Iron_HeapExpr *find_heap_for_name(EscapeCtx *ctx, const char *name) {
    int n = arrlen(ctx->heap_bindings);
    for (int i = 0; i < n; i++) {
        if (strcmp(ctx->heap_bindings[i].name, name) == 0) {
            return ctx->heap_bindings[i].heap_node;
        }
    }
    return NULL;
}

/* Emit a diagnostic. */
static void emit_err(EscapeCtx *ctx, int code, Iron_Span span, const char *msg) {
    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
    if (!msg_copy) { /* HARD-09 REPLACE (escape.c:emit_err msg) */ msg_copy = "analyzer error"; }
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR, code, span,
                   msg_copy, NULL);
}

/* Phase 31 DBG-05/06: emit a WARNING-level diagnostic. Mirrors emit_err but at
 * IRON_DIAG_WARNING level — best-effort lints must NOT set any error flag that
 * blocks compilation (ironc check still exits 0). Renders as `W06xx`
 * (diagnostics.c:141 uses 'W' for IRON_DIAG_WARNING + %04d). */
static void emit_warn(EscapeCtx *ctx, int code, Iron_Span span, const char *msg) {
    const char *msg_copy = iron_arena_strdup(ctx->arena, msg, strlen(msg));
    if (!msg_copy) { /* HARD-09 REPLACE (escape.c:emit_warn msg) */ msg_copy = "analyzer warning"; }
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_WARNING, code, span,
                   msg_copy, NULL);
}

/* ── Name extraction from expression nodes ───────────────────────────────── */

/* Get the root identifier name from an expression.  Recurses through
 * field-access and index nodes to find the underlying identifier.
 * Returns NULL if the expression is not rooted in an identifier. */
static const char *expr_ident_name(Iron_Node *node) {
    if (!node) return NULL;
    switch ((int)(node->kind)) {
        case IRON_NODE_IDENT:
            return ((Iron_Ident *)node)->name;
        case IRON_NODE_FIELD_ACCESS:
            return expr_ident_name(((Iron_FieldAccess *)node)->object);
        case IRON_NODE_INDEX:
            return expr_ident_name(((Iron_IndexExpr *)node)->object);
        /* -Wswitch-enum opt-out: expr_ident_name only unwraps the three node
         * kinds that can be rooted in an identifier; every other expression
         * (calls, literals, binary ops, etc.) legitimately returns NULL so
         * the caller knows it is not an aliasable storage location. */
        default:
            return NULL;
    }
}

/* The heap binding an expression hands out when it is returned, assigned or
 * passed on: the binding itself (`e`) or an address inside it (`&e.f`). A
 * field or element read (`e.hp`) copies a value out and is not an escape
 * of the heap object; it was reported as E0207. */
static const char *escaping_ident_name(Iron_Node *node) {
    if (!node) return NULL;
    if (node->kind == IRON_NODE_IDENT) return ((Iron_Ident *)node)->name;
    if (node->kind == IRON_NODE_UNARY &&
        ((Iron_UnaryExpr *)node)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        return expr_ident_name(((Iron_UnaryExpr *)node)->operand);
    return NULL;
}

/* ── Collect pass: walk a block and record heap bindings, freed, leaked ───── */

/* Forward-declare the recursive collector. */
static void collect_stmts(EscapeCtx *ctx, Iron_Node **stmts, int count);
static void collect_stmt(EscapeCtx *ctx, Iron_Node *node);

static void collect_stmt(EscapeCtx *ctx, Iron_Node *node) {
    if (!node) return;
    switch ((int)(node->kind)) {
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            /* Tuple destructure (`val (a, b) = ...`) has name == NULL;
             * recording a NULL-named binding would crash the strcmp-based
             * lookups (find_heap_for_name / name_in_list). */
            if (vd->name && vd->init && vd->init->kind == IRON_NODE_HEAP) {
                HeapBinding b;
                b.name      = vd->name;
                b.heap_node = (Iron_HeapExpr *)vd->init;
                arrpush(ctx->heap_bindings, b);
            }
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)node;
            if (vd->name && vd->init && vd->init->kind == IRON_NODE_HEAP) {
                HeapBinding b;
                b.name      = vd->name;
                b.heap_node = (Iron_HeapExpr *)vd->init;
                arrpush(ctx->heap_bindings, b);
            }
            break;
        }
        case IRON_NODE_FREE: {
            Iron_FreeStmt *fs = (Iron_FreeStmt *)node;
            const char *name = expr_ident_name(fs->expr);
            if (name) {
                arrpush(ctx->freed_names, name);
                if (ctx->defer_depth == 0 && !name_in_list(ctx->released_names, name))
                    arrpush(ctx->released_names, name);
            }
            break;
        }
        case IRON_NODE_LEAK: {
            Iron_LeakStmt *ls = (Iron_LeakStmt *)node;
            const char *name = expr_ident_name(ls->expr);
            if (name) {
                arrpush(ctx->leaked_names, name);
                if (ctx->defer_depth == 0 && !name_in_list(ctx->released_names, name))
                    arrpush(ctx->released_names, name);
            }
            break;
        }
        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *rs = (Iron_ReturnStmt *)node;
            const char *name = escaping_ident_name(rs->value);
            if (name) {
                arrpush(ctx->escaped_names, name);
            }
            break;
        }
        case IRON_NODE_ASSIGN: {
            /* If we assign a heap value to something in the outer scope,
             * the RHS name escapes. */
            Iron_AssignStmt *as = (Iron_AssignStmt *)node;
            if (as->target && as->target->kind == IRON_NODE_IDENT &&
                as->value && as->value->kind == IRON_NODE_HEAP) {
                const char *lhs = ((Iron_Ident *)as->target)->name;
                Iron_HeapExpr *bound = lhs ? find_heap_for_name(ctx, lhs) : NULL;
                Iron_HeapExpr *replacement = (Iron_HeapExpr *)as->value;
                if (bound && !bound->arena_expr && !replacement->arena_expr) {
                    if (!name_in_list(ctx->released_names, lhs)) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "heap binding '%s' must be freed or leaked "
                                 "before reassignment; the old allocation would leak",
                                 lhs);
                        emit_err(ctx, IRON_ERR_ESCAPE_NO_FREE, as->span, msg);
                    } else {
                        remove_name(&ctx->released_names, lhs);
                    }
                }
            }
            const char *rhs = escaping_ident_name(as->value);
            if (rhs) {
                /* Conservative: if the rhs is a heap-bound name, mark it escaped.
                 * (We can't easily determine if lhs is outer without full scope
                 *  analysis; for correctness in phase 2 we treat any assignment
                 *  of a heap value as a potential escape.) */
                if (find_heap_for_name(ctx, rhs)) {
                    arrpush(ctx->escaped_names, rhs);
                }
            }
            break;
        }
        case IRON_NODE_CALL: {
            /* Conservatively mark any heap binding passed as a function
             * argument as escaped -- the callee may store the pointer. */
            Iron_CallExpr *call = (Iron_CallExpr *)node;
            for (int i = 0; i < call->arg_count; i++) {
                const char *arg_name = escaping_ident_name(call->args[i]);
                if (arg_name && find_heap_for_name(ctx, arg_name)) {
                    arrpush(ctx->escaped_names, arg_name);
                }
            }
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            /* Same conservative treatment for method call arguments. */
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
            for (int i = 0; i < mc->arg_count; i++) {
                const char *arg_name = escaping_ident_name(mc->args[i]);
                if (arg_name && find_heap_for_name(ctx, arg_name)) {
                    arrpush(ctx->escaped_names, arg_name);
                }
            }
            break;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *blk = (Iron_Block *)node;
            collect_stmts(ctx, blk->stmts, blk->stmt_count);
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            if (is->body) collect_stmt(ctx, is->body);
            for (int i = 0; i < is->elif_count; i++) {
                collect_stmt(ctx, is->elif_bodies[i]);
            }
            if (is->else_body) collect_stmt(ctx, is->else_body);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            if (ws->body) collect_stmt(ctx, ws->body);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            if (fs->body) collect_stmt(ctx, fs->body);
            break;
        }
        /* AUDIT-02 #10 fix: MATCH / DEFER / SPAWN were previously missed,
         * so escape analysis silently ignored heap bindings / frees / leaks
         * that occurred inside a match arm, defer body, or spawn block. */
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            for (int i = 0; i < ms->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                if (mc && mc->body) collect_stmt(ctx, mc->body);
            }
            if (ms->else_body) collect_stmt(ctx, ms->else_body);
            break;
        }
        case IRON_NODE_DEFER: {
            Iron_DeferStmt *ds = (Iron_DeferStmt *)node;
            ctx->defer_depth++;
            if (ds->expr) collect_stmt(ctx, ds->expr);
            ctx->defer_depth--;
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)node;
            if (ss->body) collect_stmt(ctx, ss->body);
            break;
        }
        /* HARD-04: graceful no-op on parser ErrorNode. */
        case IRON_NODE_ERROR:
            break;

        /* HARD-04: sentinel — never a real node kind. */
        case IRON_NODE_COUNT:
            break;

        /* -Wswitch-enum opt-out: escape.c::collect_stmt only cares about
         * statements that can produce, free, leak, or escape a heap binding;
         * every other Iron_NodeKind is intentionally a no-op here. */
        default:
            break;
    }
}

static void collect_stmts(EscapeCtx *ctx, Iron_Node **stmts, int count) {
    for (int i = 0; i < count; i++) {
        collect_stmt(ctx, stmts[i]);
    }
}

/* ── A second free (W0607) ────────────────────────────────────────────────── */

/* Follows which bindings were freed along the paths of a function, as the
 * rule on consumed bindings does (borrow_consume.c), on every build. Run
 * only for a function that frees one name at two places. The state is the
 * set of freed bindings and what the conditions of the path say of it. */
typedef struct {
    Iron_FlowBindings  *table;
    int                 words;
    Iron_PathConditions conds;
    struct Again       *again;   /* stb_ds */
} Frees;

static size_t frees_bytes(const Frees *c) {
    return sizeof(uint64_t) * ((size_t)c->words + iron_path_facts_words(&c->conds, c->words));
}
static void frees_init(Iron_Flow *f, void *state) { memset(state, 0, frees_bytes(iron_flow_ctx(f))); }
static void frees_copy(Iron_Flow *f, void *dst, const void *src) {
    memcpy(dst, src, frees_bytes(iron_flow_ctx(f)));
}
static bool frees_join(Iron_Flow *f, void *dst, const void *src) {
    const Frees *c = iron_flow_ctx(f);
    uint64_t *d = dst;
    const uint64_t *s = src;
    bool changed = iron_path_facts_join(&c->conds, d + c->words, s + c->words, c->words, d, NULL, s, NULL);
    for (int i = 0; i < c->words; i++) {
        if (s[i] & ~d[i]) changed = true;
        d[i] |= s[i];
    }
    return changed;
}
static void frees_forget(uint64_t *freed, int idx) {
    if (idx >= 0) freed[idx / 64] &= ~(UINT64_C(1) << (idx % 64));
}
static void frees_declare(Iron_Flow *f, void *state, Iron_FlowBinding b, const Iron_Node *init) {
    const Frees *c = iron_flow_ctx(f);
    (void)init;
    frees_forget(state, iron_flow_binding_index(c->table, b));
    iron_path_facts_declared(&c->conds, (uint64_t *)state + c->words, c->words, b);
}
static void frees_assume(Iron_Flow *f, void *state, const Iron_Node *condition, bool truth) {
    const Frees *c = iron_flow_ctx(f);
    iron_path_facts_hold(&c->conds, (uint64_t *)state + c->words, c->words,
                         iron_path_conditions_decided(&c->conds, condition, truth), state, NULL);
}

/* The binding the operand of a `free` starts with, -1 when it is none. */
static int freed_binding(const Iron_FlowBindings *table, const Iron_Node *e) {
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX))
        e = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                                              : ((const Iron_IndexExpr *)e)->object;
    return e && e->kind == IRON_NODE_IDENT
               ? iron_flow_binding_index(table, iron_flow_ident_binding(e)) : -1;
}

static void frees_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    Frees *c = iron_flow_ctx(f);
    uint64_t *freed = state;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        iron_path_facts_declared(&c->conds, freed + c->words, c->words, iron_flow_ident_binding(as->target));
        if (as->op == (Iron_OpKind)IRON_TOK_ASSIGN && as->target && as->target->kind == IRON_NODE_IDENT)
            frees_forget(freed, iron_flow_binding_index(c->table, iron_flow_ident_binding(as->target)));
        return;
    }
    if (n->kind != IRON_NODE_FREE) return;
    int idx = freed_binding(c->table, ((const Iron_FreeStmt *)n)->expr);
    if (idx < 0) return;
    if (iron_flow_final(f) && ((freed[idx / 64] >> (idx % 64)) & 1)) {
        struct Again again = { n, idx, iron_flow_exiting_scope(f) != NULL };
        arrput(c->again, again);
    }
    freed[idx / 64] |= UINT64_C(1) << (idx % 64);
    iron_path_facts_made(&c->conds, freed + c->words, c->words, idx);
}

/* The body of a task runs beside the function, and a lambda when it is
 * called: neither is followed. */
static Iron_FlowClosureAction frees_closure(Iron_Flow *f, void *state, Iron_Node *n,
                                            Iron_FlowClosureKind kind) {
    (void)f; (void)state; (void)n;
    return kind == IRON_FLOW_CLOSURE_PARALLEL_FOR ? IRON_FLOW_CLOSURE_INLINE : IRON_FLOW_CLOSURE_SKIP;
}

/* `fs` frees a name that an earlier `free` of the function names: does a
 * path lead from one to the other with the value already freed? True when
 * that is not known. A deferred `free` runs after the one written below it,
 * and is then the second. */
static bool freed_again(EscapeCtx *ctx, const Iron_FreeStmt *fs, const char *name) {
    if (ctx->spawn_depth > 0 || name_in_list(ctx->task_freed_names, name)) return true;
    Frees c;
    memset(&c, 0, sizeof(c));
    if (!ctx->again_done) {
        ctx->again_done = true;
        c.table = iron_flow_bindings(ctx->function, ctx->arena);
        c.words = (iron_flow_binding_count(c.table) + 63) / 64;
        iron_path_conditions_plan(&c.conds, ctx->function, c.table);
        Iron_FlowClient client = { .ctx = &c, .state_size = frees_bytes(&c), .init = frees_init,
                                   .copy = frees_copy, .join = frees_join, .declare = frees_declare,
                                   .stmt = frees_stmt, .closure = frees_closure };
        ctx->again_known = c.words > 0 && iron_flow_run_assuming(&client, ctx->function, ctx->arena,
                                                                 ctx->cancel_flag, frees_assume);
        arrfree(ctx->again);
        ctx->again = c.again;
        ctx->bindings = c.table;
    }
    int idx = ctx->again_known ? freed_binding(ctx->bindings, fs->expr) : -1;
    if (idx < 0) return true;
    for (ptrdiff_t i = 0; i < arrlen(ctx->again); i++)
        if (ctx->again[i].node == (const Iron_Node *)fs ||
            (ctx->again[i].deferred && ctx->again[i].binding == idx)) return true;
    return false;
}

/* ── Validate pass: free/leak operand checks ──────────────────────────────── */

static void validate_free_leak(EscapeCtx *ctx, Iron_Node **stmts, int count);
static void validate_node(EscapeCtx *ctx, Iron_Node *node);

/* Whether `e` names a `val` made with `heap(in: a)`. It never holds another
 * cell, and the arena releases its cells together (manual 6.6), so a `free`
 * of it can only stop the program. A `var` may have been given a cell of its
 * own since, and a plain `heap` takes the arena of the `in` block it runs
 * in: those are the run-time check's (iron_heap_free_check). */
static bool names_arena_value(const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_IDENT) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    const Iron_Node *decl = sym ? sym->decl_node : NULL;
    if (!decl || decl->kind != IRON_NODE_VAL_DECL) return false;
    const Iron_Node *init = ((const Iron_ValDecl *)decl)->init;
    return init && init->kind == IRON_NODE_HEAP && ((const Iron_HeapExpr *)init)->arena_expr;
}

static void validate_node(EscapeCtx *ctx, Iron_Node *node) {
    if (!node) return;
    switch ((int)(node->kind)) {
        case IRON_NODE_FREE: {
            Iron_FreeStmt *fs = (Iron_FreeStmt *)node;
            if (iron_report_lent_use(ctx->arena, ctx->diags, fs->expr, "free", "consume")) break;
            const char *name = expr_ident_name(fs->expr);
            if (name) {
                Iron_HeapExpr *he = find_heap_for_name(ctx, name);
                if (!he) {
                    /* free on non-heap value */
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "'free' on '%s': not a heap-allocated value", name);
                    emit_err(ctx, IRON_ERR_FREE_NON_HEAP, fs->span, msg);
                } else if (names_arena_value(fs->expr)) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "'free' on '%s': the value was allocated in an arena, which "
                             "releases its values together (reset, restore, or its end)", name);
                    emit_err(ctx, IRON_ERR_FREE_NON_HEAP, fs->span, msg);
                } else {
                    /* Phase 31 DBG-06 (W0607 unreachable-free): a heap binding
                     * freed a second time in lexical order within the same
                     * function, with a path from the first to the second,
                     * is a static double-free: the second `free` finds the
                     * value already gone. validate_node walks statements in
                     * lexical order, so the first `free` records the name
                     * and a later one asks freed_again(). A WARNING, never
                     * an error. */
                    if (name_in_list(ctx->seen_freed_names, name)) {
                        if (freed_again(ctx, fs, name)) {
                            char msg[256];
                            snprintf(msg, sizeof(msg),
                                     "'free %s' is unreachable: '%s' was already "
                                     "freed earlier in this function", name, name);
                            emit_warn(ctx, IRON_WARN_UNREACHABLE_FREE, fs->span, msg);
                        }
                    } else {
                        arrpush(ctx->seen_freed_names, name);
                    }
                    if (ctx->spawn_depth > 0) arrpush(ctx->task_freed_names, name);
                }
            }
            break;
        }
        case IRON_NODE_LEAK: {
            Iron_LeakStmt *ls = (Iron_LeakStmt *)node;
            const char *name = expr_ident_name(ls->expr);
            if (name) {
                /* Check if this is a heap allocation */
                Iron_HeapExpr *he = find_heap_for_name(ctx, name);
                if (!he) {
                    /* PROT-04 walkthrough (AUDIT-01 row 9, M-severity):
                     * expr_ident_name returns non-NULL for a FieldAccess
                     * chain root as well as a bare Iron_Ident, so ls->expr
                     * might be an Iron_FieldAccess that shares only the
                     * expression prefix with Iron_Ident. Reading
                     * id->resolved_sym on a FieldAccess would read the
                     * `object` field offset and produce wrong symbol
                     * resolution. Guard on ls->expr->kind before the cast;
                     * fall through to the non-RC diagnostic path on
                     * non-ident shapes. */
                    bool is_rc = false;
                    if (ls->expr->kind == IRON_NODE_IDENT) {
                        /* HARD-10 REPLACE (audit row escape.c:293):
                         * guard above (ls->expr->kind == IRON_NODE_IDENT) is
                         * the authoritative kind check; the redundant assert
                         * has been dropped so an IRON_NODE_ERROR never aborts
                         * here (unreachable given the guard but principled). */
                        Iron_Ident *id = (Iron_Ident *)ls->expr;
                        /* Check if it's an rc value via resolved_sym->type */
                        if (id->resolved_sym &&
                            id->resolved_sym->type &&
                            id->resolved_sym->type->kind == IRON_TYPE_RC) {
                            is_rc = true;
                        }
                        /* Also check if the leaked ident itself has RC type */
                        if (!is_rc && id->resolved_type &&
                            id->resolved_type->kind == IRON_TYPE_RC) {
                            is_rc = true;
                        }
                    }
                    /* else: ls->expr is a field-access or other non-ident
                     * leak target. Fall through with is_rc=false; the
                     * "not a heap-allocated value" diagnostic below is the
                     * correct error for a non-ident leak that doesn't
                     * match any heap binding. */
                    if (is_rc) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "'leak' on '%s': shared values manage their own lifetime", name);
                        emit_err(ctx, IRON_ERR_LEAK_RC, ls->span, msg);
                    } else {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "'leak' on '%s': not a heap-allocated value", name);
                        emit_err(ctx, IRON_ERR_LEAK_NON_HEAP, ls->span, msg);
                    }
                } else {
                    /* It IS a heap allocation — check if it's also rc-typed */
                    /* (rc heap allocations are exempt from escape, not from E0214) */
                    /* A heap expr wrapping an rc: check inner type */
                    /* This is an unusual combo; skip for now */
                }
            } else {
                /* Leak of a non-identifier expression — check type */
                if (ls->expr) {
                    Iron_Node *e = ls->expr;
                    /* If it's an rc node directly */
                    if (e->kind == IRON_NODE_RC) {
                        emit_err(ctx, IRON_ERR_LEAK_RC, ls->span,
                                 "'leak' on shared value: shared values manage their own lifetime");
                    }
                }
            }
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)node;
            if (as->target && as->target->kind == IRON_NODE_IDENT &&
                as->value && as->value->kind == IRON_NODE_HEAP) {
                const char *name = ((Iron_Ident *)as->target)->name;
                if (name) remove_name(&ctx->seen_freed_names, name);
            }
            break;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *blk = (Iron_Block *)node;
            validate_free_leak(ctx, blk->stmts, blk->stmt_count);
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            if (is->body) validate_node(ctx, is->body);
            for (int i = 0; i < is->elif_count; i++) {
                validate_node(ctx, is->elif_bodies[i]);
            }
            if (is->else_body) validate_node(ctx, is->else_body);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            if (ws->body) validate_node(ctx, ws->body);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            if (fs->body) validate_node(ctx, fs->body);
            break;
        }
        /* AUDIT-02 #11 fix: validate_node was previously ignoring MATCH /
         * DEFER / SPAWN bodies, so a `free`/`leak` inside a match arm or
         * defer block silently evaded validation. */
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            for (int i = 0; i < ms->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                if (mc && mc->body) validate_node(ctx, mc->body);
            }
            if (ms->else_body) validate_node(ctx, ms->else_body);
            break;
        }
        case IRON_NODE_DEFER: {
            Iron_DeferStmt *ds = (Iron_DeferStmt *)node;
            if (ds->expr) validate_node(ctx, ds->expr);
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)node;
            ctx->spawn_depth++;
            if (ss->body) validate_node(ctx, ss->body);
            ctx->spawn_depth--;
            break;
        }
        /* HARD-04: graceful no-op on parser ErrorNode. */
        case IRON_NODE_ERROR:
            break;

        /* -Wswitch-enum opt-out: validate_node only inspects stmts that can
         * reference a freed/leaked binding or introduce a nested scope. */
        default:
            break;
    }
}

static void validate_free_leak(EscapeCtx *ctx, Iron_Node **stmts, int count) {
    for (int i = 0; i < count; i++) {
        validate_node(ctx, stmts[i]);
    }
}

/* ── Per-function analysis ────────────────────────────────────────────────── */

static void analyze_function_body(EscapeCtx *ctx, Iron_Node *function, Iron_Node *body_node) {
    if (!body_node || body_node->kind != IRON_NODE_BLOCK) return;
    /* HARD-05: cancel poll at per-function analysis entry. */
    if (iron_cancel_requested(ctx->cancel_flag)) return;
    Iron_Block *body = (Iron_Block *)body_node;

    /* Reset per-function state */
    arrsetlen(ctx->heap_bindings, 0);
    arrsetlen(ctx->freed_names,   0);
    arrsetlen(ctx->released_names, 0);
    arrsetlen(ctx->leaked_names,  0);
    arrsetlen(ctx->escaped_names, 0);
    arrsetlen(ctx->seen_freed_names, 0);  /* Phase 31 DBG-06 */
    ctx->defer_depth = 0;
    ctx->function = function;
    ctx->spawn_depth = 0;
    ctx->again_done = false;
    arrsetlen(ctx->task_freed_names, 0);

    /* Collect heap bindings, free/leak targets, and escape sources */
    collect_stmts(ctx, body->stmts, body->stmt_count);

    /* Validate free/leak operands */
    validate_free_leak(ctx, body->stmts, body->stmt_count);

    /* Classify each heap binding */
    int n = arrlen(ctx->heap_bindings);
    for (int i = 0; i < n; i++) {
        const char    *name = ctx->heap_bindings[i].name;
        Iron_HeapExpr *he   = ctx->heap_bindings[i].heap_node;

        /* rc values are exempt from escape analysis */
        if (he->resolved_type && he->resolved_type->kind == IRON_TYPE_RC) {
            continue;
        }
        /* Phase 28 ARENA-02: arena-targeted allocations
         * (`heap(in: arena, ...) T(...)`) are reclaimed by the arena's
         * reset/destroy, never by `free` — exempt from E0207/W0606. The
         * skipped-destructor acknowledgement is W0605's job (ARENA-09
         * allow_drop_skip), not the free lint's. */
        if (he->arena_expr) {
            continue;
        }
        /* Check if the bound variable's type is rc (set by typechecker) */
        /* (The heap node might be wrapped in an rc expression; check inner) */

        bool is_freed  = name_in_list(ctx->freed_names,  name);
        bool is_leaked = name_in_list(ctx->leaked_names, name);
        bool is_escaped = name_in_list(ctx->escaped_names, name);

        if (is_escaped) {
            he->escapes = true;
            he->auto_free = false;
            if (!is_freed && !is_leaked) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "heap value '%s' escapes its declaring scope "
                         "without 'free' or 'leak'; possible memory leak (E0207)",
                         name);
                emit_err(ctx, IRON_ERR_ESCAPE_NO_FREE, he->span, msg);
            }
        } else {
            /* Does not escape — auto-freed at block exit */
            he->auto_free = true;
            he->escapes   = false;
            /* Phase 31 DBG-05 (W0606 forgotten-free): a non-escaping heap
             * binding that is never freed and never leaked genuinely leaks at
             * runtime (emit_c.c deliberately never built the auto_free codegen
             * — emit_c.c:3662 "PHASE-31"). Best-effort lint, WARNING level.
             * Suppressed by `leak <binding>` (POL-05, is_leaked → leaked_names)
             * and satisfied by `defer free <binding>` (the IRON_NODE_DEFER arm
             * in collect_stmt recurses into the inner free → freed_names).
             * Emitted ONLY here (the non-escaping branch); the escaping branch
             * already emits E0207. */
            if (!is_freed && !is_leaked) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "heap value '%s' is never freed "
                         "(use 'free %s', 'defer free %s', or 'leak %s')",
                         name, name, name, name);
                emit_warn(ctx, IRON_WARN_FORGOTTEN_FREE, he->span, msg);
            }
        }
    }
}

/* ── Public API ───────────────────────────────────────────────────────────── */

void iron_escape_analyze(Iron_Program *program, Iron_Scope *global_scope,
                         Iron_Arena *arena, Iron_DiagList *diags,
                         const _Atomic bool *cancel_flag) {
    if (!program) return;
    /* HARD-05: pre-entry cancel check. */
    if (iron_cancel_requested(cancel_flag)) return;
    (void)global_scope; /* not needed for intra-procedural analysis */

    EscapeCtx ctx;
    ctx.arena         = arena;
    ctx.diags         = diags;
    ctx.heap_bindings = NULL;
    ctx.freed_names   = NULL;
    ctx.released_names = NULL;
    ctx.leaked_names  = NULL;
    ctx.escaped_names = NULL;
    ctx.seen_freed_names = NULL;  /* Phase 31 DBG-06 */
    ctx.defer_depth   = 0;
    ctx.function      = NULL;
    ctx.spawn_depth   = 0;
    ctx.task_freed_names = NULL;
    ctx.again         = NULL;
    ctx.again_known   = false;
    ctx.again_done    = false;
    ctx.bindings      = NULL;
    ctx.cancel_flag   = cancel_flag;

    for (int i = 0; i < program->decl_count; i++) {
        /* HARD-05: cancel poll inside top-level decl loop. */
        if (iron_cancel_requested(cancel_flag)) break;
        Iron_Node *decl = program->decls[i];
        if (!decl || iron_check_reuse_skip(decl, diags)) continue;
        switch ((int)(decl->kind)) {
            case IRON_NODE_FUNC_DECL: {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
                if (fd->body) analyze_function_body(&ctx, decl, fd->body);
                break;
            }
            case IRON_NODE_METHOD_DECL: {
                Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
                if (md->body) analyze_function_body(&ctx, decl, md->body);
                break;
            }
            /* HARD-04: graceful no-op on parser ErrorNode at top level. */
            case IRON_NODE_ERROR:
                break;

            /* -Wswitch-enum opt-out: escape analysis only runs on function
             * and method bodies; every other top-level Iron_NodeKind is
             * intentionally skipped. */
            default:
                break;
        }
    }

    (void)iron_check_reuse_skip(NULL, diags);
    arrfree(ctx.heap_bindings);
    arrfree(ctx.freed_names);
    arrfree(ctx.released_names);
    arrfree(ctx.leaked_names);
    arrfree(ctx.escaped_names);
    arrfree(ctx.seen_freed_names);  /* Phase 31 DBG-06 */
    arrfree(ctx.task_freed_names);
    arrfree(ctx.again);
}
