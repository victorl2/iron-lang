/* init_check.c -- Definite assignment analysis for Iron.
 *
 * Runs after type checking. For each function:
 *   1. Collect `var` declarations without initializers (uninit vars).
 *   2. Walk statements tracking a "definitely assigned" name set.
 *   3. On identifier use, check if name is in the uninit set AND not
 *      in the definitely-assigned set => emit E0314.
 *   4. On assignment to a tracked var, add to definitely-assigned set.
 *
 * Control flow (Plan 02):
 *   - if/else: intersection of assigned sets from both branches
 *   - match: intersection of all arm assigned sets
 *   - loops: body assignments not trusted (may not execute)
 *   - early return: branch that returns is excluded from merge
 */

#include "analyzer/init_check.h"
#include "analyzer/check_reuse.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdbool.h>

/* ── Cancellation helper (HARD-05) ─────────────────────────────────────────── */
static inline bool iron_cancel_requested(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

/* Max tracked uninitialized variables per function scope */
#define MAX_UNINIT_VARS 256

typedef struct {
    Iron_Arena    *arena;
    Iron_DiagList *diags;

    /* Names of var declarations without initializers in current function */
    const char   *uninit_vars[MAX_UNINIT_VARS];
    int           uninit_count;

    /* Names of variables definitely assigned at current program point.
     * Uses a bool parallel array indexed same as uninit_vars. */
    bool          assigned[MAX_UNINIT_VARS];

    /* Set true when a RETURN statement is encountered in current branch.
     * Used for control flow merging: a branch that returns is excluded
     * from the intersection at merge points. */
    bool          has_return;

    /* HARD-05: cooperative cancellation flag (NULL means never cancel). */
    const _Atomic bool *cancel_flag;

    /* WR-02 / HARD-09 defensive: emitted a one-time NOTE when the
     * MAX_UNINIT_VARS=256 tracking cap was hit and further uninit vars
     * were silently dropped. Prevents silent false-negatives on huge
     * functions. */
    bool          cap_warned;
} InitCheckCtx;

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static int find_uninit_index(InitCheckCtx *ctx, const char *name) {
    for (int i = 0; i < ctx->uninit_count; i++) {
        if (strcmp(ctx->uninit_vars[i], name) == 0) return i;
    }
    return -1;
}

static void mark_assigned(InitCheckCtx *ctx, const char *name) {
    int idx = find_uninit_index(ctx, name);
    if (idx >= 0) ctx->assigned[idx] = true;
}

static bool is_assigned(InitCheckCtx *ctx, const char *name) {
    int idx = find_uninit_index(ctx, name);
    if (idx < 0) return true;  /* not in uninit set => always safe */
    return ctx->assigned[idx];
}

static void emit_uninit_error(InitCheckCtx *ctx, Iron_Span span,
                              const char *name) {
    char buf[256];
    snprintf(buf, sizeof(buf),
             "variable '%s' may be used before initialization", name);
    const char *msg_copy = iron_arena_strdup(ctx->arena, buf, strlen(buf));
    if (!msg_copy) { /* HARD-09 REPLACE (init_check.c:emit_uninit_error msg) */ msg_copy = "analyzer error"; }
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                   IRON_ERR_POSSIBLY_UNINITIALIZED, span,
                   msg_copy, NULL);
}

/* ── Snapshot helpers for control flow merging ───────────────────────────── */

/* Save current assigned state into a snapshot buffer */
static void save_assigned(InitCheckCtx *ctx, bool *snapshot) {
    memcpy(snapshot, ctx->assigned, sizeof(bool) * MAX_UNINIT_VARS);
}

/* Restore assigned state from a snapshot */
static void restore_assigned(InitCheckCtx *ctx, const bool *snapshot) {
    memcpy(ctx->assigned, snapshot, sizeof(bool) * MAX_UNINIT_VARS);
}

/* Intersect: a[i] = a[i] AND b[i]
 * After if/else, a var is only definitely assigned if BOTH branches assigned it. */
static void intersect_assigned_pair(bool *a, const bool *b, int count) {
    for (int i = 0; i < count; i++) {
        a[i] = a[i] && b[i];
    }
}

/* Union: assigned[i] = assigned[i] OR other[i]
 * Used when one branch returns -- surviving path's assignments are kept. */
static void union_assigned(InitCheckCtx *ctx, const bool *other) {
    for (int i = 0; i < ctx->uninit_count; i++) {
        ctx->assigned[i] = ctx->assigned[i] || other[i];
    }
}

/* ── Expression walker ───────────────────────────────────────────────────── */

static void check_expr_uses(InitCheckCtx *ctx, Iron_Node *expr) {
    if (!expr) return;
    /* HARD-05: cancel poll at recursive walker entry. */
    if (iron_cancel_requested(ctx->cancel_flag)) return;

    switch ((int)(expr->kind)) {
    case IRON_NODE_IDENT: {
        Iron_Ident *id = (Iron_Ident *)expr;
        if (find_uninit_index(ctx, id->name) >= 0 &&
            !is_assigned(ctx, id->name)) {
            emit_uninit_error(ctx, id->span, id->name);
        }
        break;
    }
    case IRON_NODE_BINARY: {
        Iron_BinaryExpr *bin = (Iron_BinaryExpr *)expr;
        check_expr_uses(ctx, bin->left);
        check_expr_uses(ctx, bin->right);
        break;
    }
    case IRON_NODE_UNARY: {
        Iron_UnaryExpr *un = (Iron_UnaryExpr *)expr;
        check_expr_uses(ctx, un->operand);
        break;
    }
    case IRON_NODE_CALL: {
        Iron_CallExpr *call = (Iron_CallExpr *)expr;
        check_expr_uses(ctx, call->callee);
        for (int i = 0; i < call->arg_count; i++) {
            check_expr_uses(ctx, call->args[i]);
        }
        break;
    }
    case IRON_NODE_METHOD_CALL: {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)expr;
        check_expr_uses(ctx, mc->object);
        for (int i = 0; i < mc->arg_count; i++) {
            check_expr_uses(ctx, mc->args[i]);
        }
        break;
    }
    case IRON_NODE_FIELD_ACCESS: {
        Iron_FieldAccess *fa = (Iron_FieldAccess *)expr;
        check_expr_uses(ctx, fa->object);
        break;
    }
    case IRON_NODE_INDEX: {
        Iron_IndexExpr *ix = (Iron_IndexExpr *)expr;
        check_expr_uses(ctx, ix->object);
        check_expr_uses(ctx, ix->index);
        break;
    }
    case IRON_NODE_ARRAY_LIT: {
        Iron_ArrayLit *al = (Iron_ArrayLit *)expr;
        for (int i = 0; i < al->element_count; i++) {
            check_expr_uses(ctx, al->elements[i]);
        }
        break;
    }
    case IRON_NODE_SLICE: {
        Iron_SliceExpr *sl = (Iron_SliceExpr *)expr;
        check_expr_uses(ctx, sl->object);
        check_expr_uses(ctx, sl->start);
        check_expr_uses(ctx, sl->end);
        break;
    }
    case IRON_NODE_HEAP: {
        Iron_HeapExpr *he = (Iron_HeapExpr *)expr;
        check_expr_uses(ctx, he->arena_expr);
        check_expr_uses(ctx, he->inner);
        break;
    }
    case IRON_NODE_RC: {
        Iron_RcExpr *rc = (Iron_RcExpr *)expr;
        check_expr_uses(ctx, rc->inner);
        break;
    }
    case IRON_NODE_CONSTRUCT: {
        Iron_ConstructExpr *ce = (Iron_ConstructExpr *)expr;
        for (int i = 0; i < ce->arg_count; i++) {
            check_expr_uses(ctx, ce->args[i]);
        }
        break;
    }
    case IRON_NODE_IS: {
        Iron_IsExpr *ie = (Iron_IsExpr *)expr;
        check_expr_uses(ctx, ie->expr);
        break;
    }
    case IRON_NODE_AWAIT: {
        Iron_AwaitExpr *aw = (Iron_AwaitExpr *)expr;
        check_expr_uses(ctx, aw->handle);
        break;
    }
    case IRON_NODE_INTERP_STRING: {
        Iron_InterpString *is_node = (Iron_InterpString *)expr;
        for (int i = 0; i < is_node->part_count; i++) {
            check_expr_uses(ctx, is_node->parts[i]);
        }
        break;
    }
    case IRON_NODE_LAMBDA: {
        /* Lambda bodies are separate scopes; skip for now. */
        break;
    }
    /* HARD-04: graceful no-op on parser ErrorNode. */
    case IRON_NODE_ERROR:
        break;

    /* HARD-04: sentinel — never a real node kind. */
    case IRON_NODE_COUNT:
        break;

    /* -Wswitch-enum opt-out: init-check walker only visits expression kinds
     * that can read a name; literals, nulls, bools, and helper kinds are
     * intentional no-ops. */
    default:
        /* Literals and other leaf nodes -- nothing to check. */
        break;
    }
}

/* ── Statement walker ────────────────────────────────────────────────────── */

static void check_stmt_init(InitCheckCtx *ctx, Iron_Node *node) {
    if (!node) return;
    /* HARD-05: cancel poll at recursive statement walker entry. */
    if (iron_cancel_requested(ctx->cancel_flag)) return;

    switch ((int)(node->kind)) {
    case IRON_NODE_VAR_DECL: {
        Iron_VarDecl *vd = (Iron_VarDecl *)node;
        if (vd->init == NULL) {
            /* Phase 23 VEC-01: bounded vectors ([T; <=N]) are implicitly
             * zero-initialized at declaration (emitted as `= {0}` in C).
             * Treat them as definitely assigned so push/index calls on an
             * uninit-declared bvar do not fire E0314. */
            if (vd->declared_type &&
                vd->declared_type->kind == IRON_TYPE_ARRAY &&
                vd->declared_type->array.is_bounded) {
                /* Skip uninit registration — bvec is implicitly zero-init. */
                break;
            }
            /* The binding of a value match with a rejected arm (E0397):
             * that arm is the error, not the reads after it. */
            if (vd->match_arm_error) break;
            /* Register as potentially uninitialized */
            if (vd->name && ctx->uninit_count < MAX_UNINIT_VARS) {
                ctx->uninit_vars[ctx->uninit_count] = vd->name;
                ctx->assigned[ctx->uninit_count] = false;
                ctx->uninit_count++;
            } else if (vd->name && !ctx->cap_warned) {
                /* WR-02: emit a one-time NOTE when the tracking cap is hit
                 * so users know definite-assignment analysis is no longer
                 * sound past this point in the function. NOTE-level does
                 * not bump error_count; read-before-write bugs may still
                 * exist past the cap but will not be flagged. */
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_NOTE,
                               IRON_ERR_POSSIBLY_UNINITIALIZED, vd->span,
                               "definite-assignment tracking cap reached "
                               "(256 vars per function); further uninit "
                               "vars are not checked",
                               NULL);
                ctx->cap_warned = true;
            }
        } else {
            /* Init expression may reference other uninit vars */
            check_expr_uses(ctx, vd->init);
        }
        break;
    }
    case IRON_NODE_VAL_DECL: {
        Iron_ValDecl *vd = (Iron_ValDecl *)node;
        /* val always has init -- check RHS for references to uninit vars */
        check_expr_uses(ctx, vd->init);
        break;
    }
    case IRON_NODE_ASSIGN: {
        Iron_AssignStmt *as = (Iron_AssignStmt *)node;
        /* Check RHS first (evaluated before assignment) */
        check_expr_uses(ctx, as->value);
        /* Mark target as assigned if it's an identifier */
        if (as->target && as->target->kind == IRON_NODE_IDENT) {
            Iron_Ident *id = (Iron_Ident *)as->target;
            mark_assigned(ctx, id->name);
        }
        break;
    }
    case IRON_NODE_RETURN: {
        Iron_ReturnStmt *rs = (Iron_ReturnStmt *)node;
        if (rs->value) check_expr_uses(ctx, rs->value);
        ctx->has_return = true;
        break;
    }
    case IRON_NODE_BREAK:
    case IRON_NODE_CONTINUE:
        /* Leaves the branch like a return: its assignments do not reach the
         * code after an `if`. The enclosing loop discards them anyway. */
        ctx->has_return = true;
        break;
    case IRON_NODE_BLOCK: {
        Iron_Block *blk = (Iron_Block *)node;
        for (int i = 0; i < blk->stmt_count; i++) {
            check_stmt_init(ctx, blk->stmts[i]);
        }
        break;
    }
    case IRON_NODE_IF: {
        Iron_IfStmt *ifs = (Iron_IfStmt *)node;
        check_expr_uses(ctx, ifs->condition);

        if (ifs->else_body) {
            /* if/else (possibly with elif): assigned after = intersection
             * of all non-returning branches.  Collect snapshots from each
             * branch, then merge. */
            bool before[MAX_UNINIT_VARS];
            save_assigned(ctx, before);

            /* Total branches: 1 (if) + elif_count + 1 (else) */
            int total_branches = 1 + ifs->elif_count + 1;
            bool snapshots[MAX_UNINIT_VARS]; /* accumulated result */
            bool branch_snap[MAX_UNINIT_VARS];
            bool all_return = true;
            bool first_non_return = true;

            /* Walk if-body */
            ctx->has_return = false;
            check_stmt_init(ctx, ifs->body);
            save_assigned(ctx, branch_snap);
            if (!ctx->has_return) {
                memcpy(snapshots, branch_snap, sizeof(bool) * MAX_UNINIT_VARS);
                first_non_return = false;
            }
            all_return = all_return && ctx->has_return;

            /* Walk elif branches */
            for (int i = 0; i < ifs->elif_count; i++) {
                restore_assigned(ctx, before);
                check_expr_uses(ctx, ifs->elif_conds[i]);
                ctx->has_return = false;
                check_stmt_init(ctx, ifs->elif_bodies[i]);
                save_assigned(ctx, branch_snap);
                if (!ctx->has_return) {
                    if (first_non_return) {
                        memcpy(snapshots, branch_snap, sizeof(bool) * MAX_UNINIT_VARS);
                        first_non_return = false;
                    } else {
                        intersect_assigned_pair(snapshots, branch_snap, ctx->uninit_count);
                    }
                }
                all_return = all_return && ctx->has_return;
            }

            /* Walk else-body */
            restore_assigned(ctx, before);
            ctx->has_return = false;
            check_stmt_init(ctx, ifs->else_body);
            save_assigned(ctx, branch_snap);
            if (!ctx->has_return) {
                if (first_non_return) {
                    memcpy(snapshots, branch_snap, sizeof(bool) * MAX_UNINIT_VARS);
                    first_non_return = false;
                } else {
                    intersect_assigned_pair(snapshots, branch_snap, ctx->uninit_count);
                }
            }
            all_return = all_return && ctx->has_return;

            (void)total_branches;

            if (all_return) {
                ctx->has_return = true;
                restore_assigned(ctx, before);
            } else {
                /* Merge: before | intersection of non-returning branches */
                restore_assigned(ctx, before);
                if (!first_non_return) {
                    union_assigned(ctx, snapshots);
                }
                ctx->has_return = false;
            }
        } else {
            /* if without else: body assignments are NOT definite
             * (the else path is implicit empty -- skips all assignments) */
            bool before[MAX_UNINIT_VARS];
            save_assigned(ctx, before);
            ctx->has_return = false;
            check_stmt_init(ctx, ifs->body);
            /* Restore to before state -- assignments in if-only are not definite */
            restore_assigned(ctx, before);
            ctx->has_return = false;
        }
        break;
    }
    case IRON_NODE_WHILE: {
        Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
        check_expr_uses(ctx, ws->condition);
        /* Loop may execute zero times: save state, walk body, restore */
        bool before[MAX_UNINIT_VARS];
        save_assigned(ctx, before);
        ctx->has_return = false;
        check_stmt_init(ctx, ws->body);
        restore_assigned(ctx, before);
        ctx->has_return = false;
        break;
    }
    case IRON_NODE_FOR: {
        Iron_ForStmt *fs = (Iron_ForStmt *)node;
        if (fs->iterable) check_expr_uses(ctx, fs->iterable);
        /* Loop may execute zero times: save state, walk body, restore */
        bool before[MAX_UNINIT_VARS];
        save_assigned(ctx, before);
        ctx->has_return = false;
        check_stmt_init(ctx, fs->body);
        restore_assigned(ctx, before);
        ctx->has_return = false;
        break;
    }
    case IRON_NODE_MATCH: {
        Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
        check_expr_uses(ctx, ms->subject);

        /* One arm always runs: a match without an else arm covers every
         * case or is an error (E0224), so a binding every arm sets is set
         * after it. A match that gives a value relies on this (manual
         * 4.7.1). */
        if (ms->case_count > 0 && !ms->is_comptime) {
            bool before[MAX_UNINIT_VARS];
            save_assigned(ctx, before);

            bool result[MAX_UNINIT_VARS];
            bool arm_snap[MAX_UNINIT_VARS];
            bool all_return = true;
            bool first_non_return = true;

            /* Walk each case arm */
            for (int i = 0; i < ms->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                restore_assigned(ctx, before);
                ctx->has_return = false;
                check_stmt_init(ctx, mc->body);
                save_assigned(ctx, arm_snap);
                if (!ctx->has_return) {
                    if (first_non_return) {
                        memcpy(result, arm_snap, sizeof(bool) * MAX_UNINIT_VARS);
                        first_non_return = false;
                    } else {
                        intersect_assigned_pair(result, arm_snap, ctx->uninit_count);
                    }
                }
                all_return = all_return && ctx->has_return;
            }

            /* Walk else body */
            if (ms->else_body) {
                restore_assigned(ctx, before);
                ctx->has_return = false;
                check_stmt_init(ctx, ms->else_body);
                save_assigned(ctx, arm_snap);
                if (!ctx->has_return) {
                    if (first_non_return) {
                        memcpy(result, arm_snap, sizeof(bool) * MAX_UNINIT_VARS);
                        first_non_return = false;
                    } else {
                        intersect_assigned_pair(result, arm_snap, ctx->uninit_count);
                    }
                }
                all_return = all_return && ctx->has_return;
            }

            if (all_return) {
                ctx->has_return = true;
                restore_assigned(ctx, before);
            } else {
                restore_assigned(ctx, before);
                if (!first_non_return) {
                    union_assigned(ctx, result);
                }
                ctx->has_return = false;
            }
        } else {
            /* Match without else or no cases: walk but don't trust assignments */
            bool before[MAX_UNINIT_VARS];
            save_assigned(ctx, before);
            for (int i = 0; i < ms->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                restore_assigned(ctx, before);
                check_stmt_init(ctx, mc->body);
            }
            if (ms->else_body) {
                restore_assigned(ctx, before);
                check_stmt_init(ctx, ms->else_body);
            }
            restore_assigned(ctx, before);
            ctx->has_return = false;
        }
        break;
    }
    case IRON_NODE_FREE: {
        Iron_FreeStmt *fs = (Iron_FreeStmt *)node;
        check_expr_uses(ctx, fs->expr);
        break;
    }
    case IRON_NODE_LEAK: {
        Iron_LeakStmt *ls = (Iron_LeakStmt *)node;
        check_expr_uses(ctx, ls->expr);
        break;
    }
    case IRON_NODE_DEFER: {
        Iron_DeferStmt *ds = (Iron_DeferStmt *)node;
        check_expr_uses(ctx, ds->expr);
        break;
    }
    /* -Wswitch-enum opt-out: init-check statement walker handles every named
     * statement kind; any remaining Iron_NodeKind (expressions used as
     * statements, helpers, etc.) is routed through check_expr_uses. */
    default:
        /* Expression statement -- check for uses */
        check_expr_uses(ctx, node);
        break;
    }
}

/* ── Per-function analysis ───────────────────────────────────────────────── */

static void check_function(InitCheckCtx *ctx, Iron_FuncDecl *fn) {
    ctx->uninit_count = 0;
    ctx->has_return = false;
    ctx->cap_warned = false;  /* WR-02: reset per function. */
    memset(ctx->assigned, 0, sizeof(ctx->assigned));

    /* Parameters are always initialized -- do NOT register them. */
    /* Walk the body. */
    if (fn->body) {
        check_stmt_init(ctx, fn->body);
    }
}

/* ── Public entry point ──────────────────────────────────────────────────── */

void iron_init_check(Iron_Program *program, Iron_Scope *global_scope,
                     Iron_Arena *arena, Iron_DiagList *diags,
                     const _Atomic bool *cancel_flag) {
    (void)global_scope;

    if (!program) return;
    /* HARD-05: pre-entry cancel check. */
    if (iron_cancel_requested(cancel_flag)) return;

    for (int i = 0; i < program->decl_count; i++) {
        /* HARD-05: cancel poll inside top-level decl loop. */
        if (iron_cancel_requested(cancel_flag)) return;
        Iron_Node *decl = program->decls[i];
        if (!decl || iron_check_reuse_skip(decl, diags)) continue;

        if (decl->kind == IRON_NODE_FUNC_DECL) {
            InitCheckCtx ctx;
            ctx.arena = arena;
            ctx.diags = diags;
            ctx.uninit_count = 0;
            ctx.has_return = false;
            ctx.cancel_flag = cancel_flag;
            ctx.cap_warned = false;  /* WR-02: per-function cap note. */
            memset(ctx.assigned, 0, sizeof(ctx.assigned));
            check_function(&ctx, (Iron_FuncDecl *)decl);
        } else if (decl->kind == IRON_NODE_METHOD_DECL) {
            Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
            /* Methods have same structure as functions for body analysis */
            InitCheckCtx ctx;
            ctx.arena = arena;
            ctx.diags = diags;
            ctx.uninit_count = 0;
            ctx.has_return = false;
            ctx.cancel_flag = cancel_flag;
            ctx.cap_warned = false;  /* WR-02: per-method cap note. */
            memset(ctx.assigned, 0, sizeof(ctx.assigned));
            if (md->body) {
                check_stmt_init(&ctx, md->body);
            }
        }
    }
    (void)iron_check_reuse_skip(NULL, diags);
}
