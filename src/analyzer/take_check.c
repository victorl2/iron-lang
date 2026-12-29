/* take_check.c -- a binding moved by take() is not used again (#1473).
 *
 * `x.take()` on a local binding of a type that has no empty state (an
 * interface value, an object, tuple, enum or fixed array that holds a list,
 * an interface value or a nocopy part) moves the value out and ends the
 * binding: the value now belongs to whatever received the call's result,
 * and the frame holds nothing. The type checker decides which calls are
 * such moves (Iron_MethodCallExpr.moves_binding); this
 * pass makes sure the binding is not read afterwards. It runs in every
 * build, with the borrow checker off, on or strict, because nothing at run
 * time stands in for it: the generated code reads the binding's storage
 * without a check.
 *
 * Each function body, lambda body and spawn body is one unit. For every
 * binding of the unit that some take() names, the pass follows one of
 * three states along every path:
 *
 *     live      the binding holds its value
 *     moved     take() moved it out on every path that reaches here
 *     maybe     take() moved it out on some of them
 *
 * `x.take()` needs `x` live and makes it moved. Any other mention of `x`
 * while it is not live is E0337. `x = v` makes it live again. Branches join
 * (live with moved is maybe); a loop body is walked until its entry state
 * stops changing, so a take() whose binding is declared outside the loop
 * and not assigned again before the next iteration is reported at the
 * take() itself; `return`, `break` and `continue` end a path after running
 * the deferred blocks they leave, in which a moved binding is as unusable
 * as anywhere else.
 *
 * The analysis is exact only because the frame is the one way to the
 * value. So a binding that a lambda or a spawn body mentions is not
 * taken from at all (a captured `var` lives in a cell the closures share,
 * a captured `val` is borrowed by them), a take() inside a lambda or a
 * spawn body names a binding declared in that body, and a take() inside a
 * deferred block names a binding declared in that block: all E0338. */

#include "analyzer/take_check.h"
#include "analyzer/check_reuse.h"
#include "analyzer/scope.h"
#include "lexer/lexer.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

enum { TK_LIVE = 0, TK_MOVED = 1, TK_MAYBE = 2 };

typedef struct {
    uint8_t          state;
    const Iron_Node *site;    /* the take() that moved it */
} TkSlot;

typedef struct {
    TkSlot *slots;            /* stb_ds, one per tracked binding */
    bool    dead;             /* the path has left */
} TkFlow;

typedef struct TkLoop {
    ptrdiff_t defer_base;
    TkFlow    breaks, continues;
} TkLoop;

typedef struct { const Iron_Node *key; int value; } TkIndex;
typedef struct { const Iron_Node *key; bool value; } TkSeen;

typedef struct {
    Iron_Arena         *arena;
    Iron_DiagList      *diags;
    const _Atomic bool *cancel;
    /* The unit being checked. */
    Iron_Node          *unit;       /* its body */
    TkIndex            *tracked;    /* declaration -> slot index */
    const Iron_Node   **decls;      /* slot index -> declaration */
    Iron_Node         **defers;     /* pending deferred blocks, innermost last */
    TkLoop             *loop;
    TkSeen             *reported;   /* a node is reported once */
    /* Bodies found inside the unit, checked after it as units of their own. */
    Iron_Node         **nested;
    /* The tracked bindings the expression being read has named so far, and
     * how many expressions deep the walk is (`a and b` reads b on its own). */
    const Iron_Node   **named;
    int                 expr_depth;
    /* The tracked bindings the `for` loops around this point run over. */
    const Iron_Node   **iterated;
    /* Every take() that belongs to a unit this pass read. */
    TkSeen             *scanned;
} Tk;

static bool tk_cancelled(const Tk *c) {
    return c->cancel && atomic_load_explicit(c->cancel, memory_order_relaxed);
}

/* ── The declaration an identifier names ─────────────────────────────────── */

static const Iron_Node *ident_decl(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    return sym ? sym->decl_node : NULL;
}

static bool is_binding_take(const Iron_Node *n) {
    return n && n->kind == IRON_NODE_METHOD_CALL &&
           ((const Iron_MethodCallExpr *)n)->moves_binding;
}

static const char *decl_name(const Iron_Node *d) {
    if (!d) return "?";
    if (d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->name;
    if (d->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)d)->name;
    if (d->kind == IRON_NODE_PATTERN && ((const Iron_Pattern *)d)->binding_count == 1 &&
        ((const Iron_Pattern *)d)->binding_names && ((const Iron_Pattern *)d)->binding_names[0])
        return ((const Iron_Pattern *)d)->binding_names[0];
    return "?";
}

static void report(Tk *c, const Iron_Node *at, int code, const char *msg, const char *help,
                   const Iron_Node *other, const char *other_label) {
    if (hmgeti(c->reported, at) >= 0) return;
    hmput(c->reported, at, true);
    const char *m = iron_arena_strdup(c->arena, msg, strlen(msg));
    const char *h = help ? iron_arena_strdup(c->arena, help, strlen(help)) : NULL;
    if (other)
        iron_diag_emit_labeled(c->diags, c->arena, IRON_DIAG_ERROR, code, at->span, m, NULL,
                               other->span, other_label, NULL, h);
    else
        iron_diag_emit(c->diags, c->arena, IRON_DIAG_ERROR, code, at->span, m, h);
}

/* ── Scans ───────────────────────────────────────────────────────────────── */

/* The take() calls of a unit, its own and not those of the lambdas and
 * spawn bodies inside it, which are units themselves. */
typedef struct {
    Iron_Visitor base;
    Tk          *c;
    Iron_Node   *root;
    bool         collect_nested;
} TkScan;

static bool is_unit_boundary(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN;
}

static Iron_Node *boundary_body(Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA ? ((Iron_LambdaExpr *)n)->body
                                       : ((Iron_SpawnStmt *)n)->body;
}

static bool scan_takes_visit(Iron_Visitor *v, Iron_Node *n) {
    TkScan *s = (TkScan *)v;
    if (n != s->root && is_unit_boundary(n)) {
        if (s->collect_nested) arrput(s->c->nested, n);
        return false;
    }
    if (is_binding_take(n)) {
        hmput(s->c->scanned, (const Iron_Node *)n, true);
        const Iron_Node *d = ident_decl(((Iron_MethodCallExpr *)n)->object);
        if (d && hmgeti(s->c->tracked, d) < 0) {
            hmput(s->c->tracked, d, (int)arrlen(s->c->decls));
            arrput(s->c->decls, d);
        }
    }
    return true;
}

/* Declarations made inside a subtree (a lambda, a spawn body, a deferred
 * block): a take() written there may name only these. */
typedef struct {
    Iron_Visitor base;
    TkSeen      *own;
} TkDecls;

static bool decls_visit(Iron_Visitor *v, Iron_Node *n) {
    TkDecls *s = (TkDecls *)v;
    /* (A pattern declares the payload a value match may move out, #2245.) */
    if (n->kind == IRON_NODE_VAL_DECL || n->kind == IRON_NODE_VAR_DECL ||
        n->kind == IRON_NODE_PATTERN)
        hmput(s->own, n, true);
    return true;
}

/* Mentions, inside a lambda or a spawn body of the unit, of the unit's
 * tracked bindings: such a binding is reachable from outside the frame. */
typedef struct {
    Iron_Visitor     base;
    Tk              *c;
    const Iron_Node *closure;       /* the lambda or spawn being walked */
    TkSeen          *shared;        /* tracked declaration -> mentioned by a closure */
    const Iron_Node **shared_at;    /* parallel to the unit's slots: the closure, or NULL */
} TkShared;

static bool shared_visit(Iron_Visitor *v, Iron_Node *n) {
    TkShared *s = (TkShared *)v;
    if (n->kind != IRON_NODE_IDENT) return true;
    const Iron_Node *d = ident_decl(n);
    ptrdiff_t at = d ? hmgeti(s->c->tracked, d) : -1;
    if (at >= 0 && !s->shared_at[s->c->tracked[at].value])
        s->shared_at[s->c->tracked[at].value] = s->closure;
    return true;
}

/* ── Flow states ─────────────────────────────────────────────────────────── */

static TkFlow flow_copy(const TkFlow *f) {
    TkFlow out = { NULL, f->dead };
    arrsetlen(out.slots, arrlen(f->slots));
    if (arrlen(f->slots) > 0)
        memcpy(out.slots, f->slots, (size_t)arrlen(f->slots) * sizeof(TkSlot));
    return out;
}

/* dst := dst joined with src. A dead path takes no part. */
static void flow_join(TkFlow *dst, const TkFlow *src) {
    if (src->dead) return;
    if (dst->dead) {
        arrfree(dst->slots);
        *dst = flow_copy(src);
        return;
    }
    for (ptrdiff_t i = 0; i < arrlen(dst->slots); i++) {
        TkSlot *a = &dst->slots[i];
        const TkSlot *b = &src->slots[i];
        if (a->state == b->state) {
            if (!a->site) a->site = b->site;
            continue;
        }
        if (!a->site) a->site = b->site;
        a->state = TK_MAYBE;
    }
}

static bool flow_same(const TkFlow *a, const TkFlow *b) {
    if (a->dead != b->dead) return false;
    if (a->dead) return true;
    for (ptrdiff_t i = 0; i < arrlen(a->slots); i++)
        if (a->slots[i].state != b->slots[i].state) return false;
    return true;
}

static TkFlow flow_dead(void) {
    TkFlow f = { NULL, true };
    return f;
}

/* ── Uses ────────────────────────────────────────────────────────────────── */

static void tk_stmt(Tk *c, Iron_Node *n, TkFlow *f);
static void tk_expr(Tk *c, Iron_Node *n, TkFlow *f);
static void run_defers(Tk *c, ptrdiff_t base, TkFlow *f);

static void use_binding(Tk *c, Iron_Node *ident, TkFlow *f, bool taking) {
    const Iron_Node *d = ident_decl(ident);
    ptrdiff_t at = d ? hmgeti(c->tracked, d) : -1;
    if (at < 0) return;
    TkSlot *slot = &f->slots[c->tracked[at].value];
    const char *name = decl_name(d);
    bool named = false;
    for (ptrdiff_t i = 0; i < arrlen(c->named); i++) named = named || c->named[i] == d;
    if (taking && named && slot->state == TK_LIVE) {
        /* Every operand is read before the operation runs, and a read of a
         * place is not a copy: `width(b.name, eat(b.take()))` would hand
         * `width` a string that `eat` freed. */
        char msg[320], help[320];
        snprintf(msg, sizeof(msg),
                 "cannot take() '%s' in an expression that has already read it", name);
        snprintf(help, sizeof(help),
                 "what was read of '%s' is still in use when take() moves the value away: "
                 "finish the read in a statement of its own, before the take()", name);
        report(c, ident, IRON_ERR_TAKE_SOURCE, msg, help, NULL, NULL);
    }
    if (!taking && !named) arrput(c->named, d);
    for (ptrdiff_t i = 0; taking && i < arrlen(c->iterated); i++) {
        if (c->iterated[i] != d) continue;
        /* The loop reads the items where they are. */
        char msg[320];
        snprintf(msg, sizeof(msg), "cannot take() '%s' inside a `for` loop that runs over it "
                 "or over a part of it", name);
        report(c, ident, IRON_ERR_TAKE_SOURCE, msg,
               "move the value after the loop, or loop over a `copy()`", NULL, NULL);
        break;
    }
    if (slot->state != TK_LIVE) {
        char msg[320], help[320];
        const char *some = slot->state == TK_MAYBE ? " on some paths to here" : "";
        if (taking && slot->site == ident)
            snprintf(msg, sizeof(msg),
                     "'%s' is moved by this take() in an earlier iteration of the loop", name);
        else if (d->kind == IRON_NODE_PATTERN)
            /* The payload a value match gave as its value (#2245). */
            snprintf(msg, sizeof(msg), "'%s' is used after the match gave it as its value%s",
                     name, some);
        else
            snprintf(msg, sizeof(msg), "'%s' is used after take() moved its value out%s", name, some);
        if (d->kind == IRON_NODE_PATTERN)
            snprintf(help, sizeof(help),
                     "the value an arm gives moves out of the matched value into the binding "
                     "of the match: a deferred block of the arm runs after that, so use '%s' "
                     "before the last line of the arm", name);
        else
        snprintf(help, sizeof(help),
                 "a value moved by take() belongs to what received it: use it there, take a "
                 "copy first with %s.copy(), or assign '%s' a new value before this use",
                 name, name);
        const Iron_Node *site = slot->site && slot->site != ident ? slot->site : NULL;
        report(c, ident, IRON_ERR_USE_AFTER_TAKE, msg, help, site, "moved out here");
    }
    if (taking) {
        slot->state = TK_MOVED;
        slot->site = ident;
    }
}

typedef struct {
    Iron_Visitor base;
    Tk          *c;
    TkFlow      *f;
} TkWalk;

/* An expression, in evaluation order. The generic walker visits every
 * kind of node, so no expression form is left out; the forms whose
 * operands do not all run are handled here first. */
static bool expr_visit(Iron_Visitor *v, Iron_Node *n) {
    TkWalk *w = (TkWalk *)v;
    Tk *c = w->c;
    TkFlow *f = w->f;
    if (f->dead) return false;
    switch ((int)n->kind) {
        case IRON_NODE_LAMBDA:
        case IRON_NODE_SPAWN:
            /* A unit of its own; what it mentions is not taken from. */
            return false;
        case IRON_NODE_IDENT:
            use_binding(c, n, f, false);
            return false;
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            if (!mc->moves_binding) return true;
            use_binding(c, mc->object, f, true);
            return false;
        }
        case IRON_NODE_BINARY: {
            /* `a and b`, `a or b`: b may not run. */
            Iron_BinaryExpr *be = (Iron_BinaryExpr *)n;
            if ((int)be->op != (int)IRON_TOK_AND && (int)be->op != (int)IRON_TOK_OR) return true;
            tk_expr(c, be->left, f);
            TkFlow right = flow_copy(f);
            tk_expr(c, be->right, &right);
            flow_join(f, &right);
            arrfree(right.slots);
            return false;
        }
        case IRON_NODE_UNARY: {
            /* `try x` may return once x is evaluated: the deferred bodies
             * run on that path with what has been taken so far. */
            Iron_UnaryExpr *ue = (Iron_UnaryExpr *)n;
            if ((int)ue->op != (int)IRON_TOK_TRY) return true;
            tk_expr(c, ue->operand, f);
            if (!f->dead) {
                TkFlow left = flow_copy(f);
                run_defers(c, 0, &left);
                arrfree(left.slots);
            }
            return false;
        }
        default:
            return true;
    }
}

static void tk_expr(Tk *c, Iron_Node *n, TkFlow *f) {
    if (!n || f->dead) return;
    TkWalk w;
    memset(&w, 0, sizeof(w));
    w.base.visit_node = expr_visit;
    w.c = c;
    w.f = f;
    if (c->expr_depth++ == 0 && c->named) arrsetlen(c->named, 0);
    iron_ast_walk(n, &w.base);
    c->expr_depth--;
}

/* ── Statements ──────────────────────────────────────────────────────────── */

/* Run the deferred blocks of the scopes being left, innermost first. */
static void run_defers(Tk *c, ptrdiff_t base, TkFlow *f) {
    ptrdiff_t count = arrlen(c->defers);
    if (base >= count || f->dead) return;
    Iron_Node **active = c->defers;
    TkLoop *outer = c->loop;
    c->defers = NULL;
    c->loop = NULL;
    for (ptrdiff_t i = count; i-- > base;) {
        tk_stmt(c, active[i], f);
        run_defers(c, 0, f);
        if (c->defers) arrsetlen(c->defers, 0);
    }
    arrfree(c->defers);
    c->defers = active;
    c->loop = outer;
}

static void fresh_binding(Tk *c, const Iron_Node *decl, TkFlow *f) {
    ptrdiff_t at = hmgeti(c->tracked, decl);
    if (at < 0 || f->dead) return;
    f->slots[c->tracked[at].value].state = TK_LIVE;
    f->slots[c->tracked[at].value].site = NULL;
}

static void tk_branches(Tk *c, TkFlow *f, Iron_Node **conds, Iron_Node **bodies, int count,
                        Iron_Node *else_body, bool has_else_path) {
    TkFlow out = flow_dead();
    TkFlow rest = flow_copy(f);      /* the state when the earlier tests failed */
    for (int i = 0; i < count; i++) {
        if (conds && conds[i]) tk_expr(c, conds[i], &rest);
        TkFlow br = flow_copy(&rest);
        tk_stmt(c, bodies[i], &br);
        flow_join(&out, &br);
        arrfree(br.slots);
    }
    if (else_body) tk_stmt(c, else_body, &rest);
    if (else_body || has_else_path) flow_join(&out, &rest);
    arrfree(rest.slots);
    arrfree(f->slots);
    *f = out;
}

static void tk_loop(Tk *c, Iron_Node *n, TkFlow *f) {
    Iron_Node *cond = NULL, *body;
    ptrdiff_t iterated_base = arrlen(c->iterated);
    if (n->kind == IRON_NODE_WHILE) {
        cond = ((Iron_WhileStmt *)n)->condition;
        body = ((Iron_WhileStmt *)n)->body;
    } else {
        Iron_ForStmt *fs = (Iron_ForStmt *)n;
        tk_expr(c, fs->iterable, f);
        /* What the iterable named is held for the whole loop. */
        for (ptrdiff_t i = 0; i < arrlen(c->named); i++) arrput(c->iterated, c->named[i]);
        tk_expr(c, fs->pool_expr, f);
        body = fs->body;
    }
    TkLoop *outer = c->loop;
    /* The state at the top of an iteration: the state before the loop
     * joined with the state at the end of every earlier iteration. Three
     * states per binding, so this settles within a few rounds. */
    TkFlow entry = flow_copy(f);
    TkFlow after = flow_dead();
    for (int round = 0; round < 8; round++) {
        TkLoop exits = { arrlen(c->defers), flow_dead(), flow_dead() };
        c->loop = &exits;
        TkFlow it = flow_copy(&entry);
        if (cond) tk_expr(c, cond, &it);
        /* The loop ends when the test fails (or the items run out). */
        arrfree(after.slots);
        after = flow_copy(&it);
        tk_stmt(c, body, &it);
        flow_join(&it, &exits.continues);
        flow_join(&after, &exits.breaks);
        arrfree(exits.continues.slots);
        arrfree(exits.breaks.slots);
        TkFlow next = flow_copy(&entry);
        flow_join(&next, &it);
        arrfree(it.slots);
        bool settled = flow_same(&next, &entry);
        arrfree(entry.slots);
        entry = next;
        if (settled) break;
    }
    c->loop = outer;
    if (c->iterated) arrsetlen(c->iterated, iterated_base);
    arrfree(entry.slots);
    arrfree(f->slots);
    *f = after;
}

static void tk_stmt(Tk *c, Iron_Node *n, TkFlow *f) {
    if (!n || f->dead || tk_cancelled(c)) return;
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: {
            Iron_Block *b = (Iron_Block *)n;
            ptrdiff_t base = arrlen(c->defers);
            for (int i = 0; i < b->stmt_count && !f->dead; i++) tk_stmt(c, b->stmts[i], f);
            run_defers(c, base, f);
            if (c->defers) arrsetlen(c->defers, base);
            break;
        }
        case IRON_NODE_VAL_DECL:
            tk_expr(c, ((Iron_ValDecl *)n)->init, f);
            fresh_binding(c, n, f);
            break;
        case IRON_NODE_VAR_DECL:
            tk_expr(c, ((Iron_VarDecl *)n)->init, f);
            fresh_binding(c, n, f);
            break;
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            tk_expr(c, as->value, f);
            const Iron_Node *d = ident_decl(as->target);
            if (d && hmgeti(c->tracked, d) >= 0 && (int)as->op == (int)IRON_TOK_ASSIGN)
                fresh_binding(c, d, f);        /* `x = v`: live again */
            else
                tk_expr(c, as->target, f);     /* `x.f = v`, `x[i] = v`, `x += v` read x */
            break;
        }
        case IRON_NODE_RETURN:
            tk_expr(c, ((Iron_ReturnStmt *)n)->value, f);
            run_defers(c, 0, f);
            f->dead = true;
            break;
        case IRON_NODE_IF: {
            Iron_IfStmt *is_ = (Iron_IfStmt *)n;
            int count = 1 + is_->elif_count;
            Iron_Node **conds = NULL, **bodies = NULL;
            arrput(conds, is_->condition);
            arrput(bodies, is_->body);
            for (int i = 0; i < is_->elif_count; i++) {
                arrput(conds, is_->elif_conds[i]);
                arrput(bodies, is_->elif_bodies[i]);
            }
            tk_branches(c, f, conds, bodies, count, is_->else_body, true);
            arrfree(conds);
            arrfree(bodies);
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *m = (Iron_MatchStmt *)n;
            tk_expr(c, m->subject, f);
            Iron_Node **bodies = NULL;
            for (int i = 0; i < m->case_count; i++) {
                Iron_Node *cn = m->cases[i];
                if (cn && cn->kind == IRON_NODE_MATCH_CASE) {
                    arrput(bodies, ((Iron_MatchCase *)cn)->body);
                    /* An arm binds its payload anew each time it runs: the
                     * payload a value match moved out in an earlier
                     * iteration (#2245) was that iteration's. */
                    fresh_binding(c, ((Iron_MatchCase *)cn)->pattern, f);
                }
            }
            /* The arms of a match on an enum cover it (E0224). For any
             * other subject keep the path on which no arm ran. */
            const Iron_Type *st = m->subject ? ((Iron_ExprNode *)m->subject)->resolved_type : NULL;
            bool covered = st && st->kind == IRON_TYPE_ENUM;
            tk_branches(c, f, NULL, bodies, (int)arrlen(bodies), m->else_body, !covered);
            arrfree(bodies);
            break;
        }
        case IRON_NODE_WHILE:
        case IRON_NODE_FOR:
            tk_loop(c, n, f);
            break;
        case IRON_NODE_IN_ARENA:
            tk_expr(c, ((Iron_InArenaBlock *)n)->arena_expr, f);
            tk_stmt(c, ((Iron_InArenaBlock *)n)->body, f);
            break;
        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE:
            if (c->loop) {
                TkLoop *loop = c->loop;
                run_defers(c, loop->defer_base, f);
                flow_join(n->kind == IRON_NODE_BREAK ? &loop->breaks : &loop->continues, f);
            }
            f->dead = true;
            break;
        case IRON_NODE_DEFER:
            arrput(c->defers, ((Iron_DeferStmt *)n)->expr);
            break;
        case IRON_NODE_SPAWN:
            /* A unit of its own. */
            break;
        case IRON_NODE_FREE:
            tk_expr(c, ((Iron_FreeStmt *)n)->expr, f);
            break;
        case IRON_NODE_LEAK:
            tk_expr(c, ((Iron_LeakStmt *)n)->expr, f);
            break;
        default:
            tk_expr(c, n, f);     /* an expression statement */
            break;
    }
}

/* ── Where a take() may be written ───────────────────────────────────────── */

/* take() calls under `root` (not crossing into nested units) that name a
 * binding declared outside `root`. */
typedef struct {
    Iron_Visitor base;
    Tk          *c;
    Iron_Node   *root;
    TkSeen      *own;
    const char  *what;       /* the unit and why it cannot move the binding */
    const char  *help;
    bool         stop_at_units;
} TkOutside;

static bool outside_visit(Iron_Visitor *v, Iron_Node *n) {
    TkOutside *s = (TkOutside *)v;
    if (s->stop_at_units && n != s->root && is_unit_boundary(n)) return false;
    if (!is_binding_take(n)) return true;
    Iron_Node *obj = ((Iron_MethodCallExpr *)n)->object;
    const Iron_Node *d = ident_decl(obj);
    if (!d || hmgeti(s->own, d) >= 0) return true;
    /* The move the type checker wrote for the value of a match (#2964). A
     * match in a deferred expression is refused where it stands (E0398):
     * the program wrote no take() to be told about. */
    if (((Iron_MethodCallExpr *)n)->moves_match_result && s->c->diags->error_count > 0) return true;
    char msg[320];
    snprintf(msg, sizeof(msg), "cannot take() '%s': it is declared outside %s", decl_name(d),
             s->what);
    report(s->c, n, IRON_ERR_TAKE_SOURCE, msg, s->help, NULL, NULL);
    return true;
}

static void check_takes_inside(Tk *c, Iron_Node *root, const char *what, const char *help,
                               bool stop_at_units) {
    TkDecls ds;
    memset(&ds, 0, sizeof(ds));
    ds.base.visit_node = decls_visit;
    iron_ast_walk(root, &ds.base);
    TkOutside o;
    memset(&o, 0, sizeof(o));
    o.base.visit_node = outside_visit;
    o.c = c;
    o.root = root;
    o.own = ds.own;
    o.what = what;
    o.help = help;
    o.stop_at_units = stop_at_units;
    iron_ast_walk(root, &o.base);
    hmfree(o.own);   /* (a lookup in an empty table made one there) */
}

typedef struct {
    Iron_Visitor base;
    Tk          *c;
    Iron_Node   *root;
} TkDefers;

static bool defers_visit(Iron_Visitor *v, Iron_Node *n) {
    TkDefers *s = (TkDefers *)v;
    if (n != s->root && is_unit_boundary(n)) return false;
    if (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel && ((Iron_ForStmt *)n)->body)
        check_takes_inside(s->c, ((Iron_ForStmt *)n)->body,
                           "the parallel loop body, which runs on several tasks",
                           "move the value before the loop, or make one in the body", true);
    if (n->kind == IRON_NODE_DEFER && ((Iron_DeferStmt *)n)->expr)
        check_takes_inside(s->c, ((Iron_DeferStmt *)n)->expr,
                           "the deferred block, which runs as its scope is left",
                           "a deferred block runs when its block ends, after a `return` has "
                           "read its value: move the value where the block's statements run",
                           true);
    return true;
}

typedef struct {
    Iron_Visitor      base;
    Tk               *c;
    Iron_Node        *root;
    const Iron_Node **shared_at;
} TkSharedReport;

static bool shared_report_visit(Iron_Visitor *v, Iron_Node *n) {
    TkSharedReport *s = (TkSharedReport *)v;
    if (n != s->root && is_unit_boundary(n)) return false;
    if (!is_binding_take(n)) return true;
    const Iron_Node *d = ident_decl(((Iron_MethodCallExpr *)n)->object);
    ptrdiff_t at = d ? hmgeti(s->c->tracked, d) : -1;
    const Iron_Node *closure = at >= 0 ? s->shared_at[s->c->tracked[at].value] : NULL;
    if (!closure) return true;
    char msg[320], help[320];
    if (closure->kind == IRON_NODE_UNARY) {
        snprintf(msg, sizeof(msg), "cannot take() '%s': its address is taken, and the pointer "
                 "would be left with a place whose value moved away", decl_name(d));
        snprintf(help, sizeof(help), "point at the value where it is kept after the move, or "
                 "give the pointer a binding of its own (`val kept = %s.copy()`)", decl_name(d));
        report(s->c, n, IRON_ERR_TAKE_SOURCE, msg, help, closure, "its address is taken here");
        return true;
    }
    bool task = closure->kind == IRON_NODE_SPAWN;
    if (d->kind == IRON_NODE_PATTERN) {
        /* The payload a value match gives as its value (#2245). */
        snprintf(msg, sizeof(msg), "the match cannot give '%s' as its value: %s mentions it, so "
                 "the arm is not the only code that can reach the value", decl_name(d),
                 task ? "a spawn body" : "a closure");
        snprintf(help, sizeof(help), "bind the match first and let the %s mention that binding",
                 task ? "task" : "closure");
    } else {
    snprintf(msg, sizeof(msg), "cannot take() '%s': %s mentions it, so this function is not "
             "the only one that can reach the value", decl_name(d),
             task ? "a spawn body" : "a closure");
    snprintf(help, sizeof(help), "move the value before the %s is written, or let the %s use a "
             "binding of its own (`var kept = %s.take()` and mention `kept` there)",
             task ? "spawn" : "closure", task ? "task" : "closure", decl_name(d));
    }
    report(s->c, n, IRON_ERR_TAKE_SOURCE, msg, help, closure,
           task ? "the task that reads it" : "the closure that mentions it");
    return true;
}

/* `p = b`, `f(b)` with a pointer on the receiving side: the address of
 * the binding, or of a place in it, is taken. */
typedef struct {
    Iron_Visitor      base;
    Tk               *c;
    const Iron_Node **shared_at;
} TkAddressed;

static bool addressed_visit(Iron_Visitor *v, Iron_Node *n) {
    TkAddressed *s = (TkAddressed *)v;
    if (n->kind != IRON_NODE_UNARY ||
        (int)((Iron_UnaryExpr *)n)->op != (int)IRON_OP_IMPLICIT_ADDRESS)
        return true;
    Iron_Node *e = ((Iron_UnaryExpr *)n)->operand;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX))
        e = e->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)e)->object
                                              : ((Iron_IndexExpr *)e)->object;
    const Iron_Node *d = ident_decl(e);
    ptrdiff_t at = d ? hmgeti(s->c->tracked, d) : -1;
    if (at >= 0 && !s->shared_at[s->c->tracked[at].value])
        s->shared_at[s->c->tracked[at].value] = n;
    return true;
}

static void report_shared_takes(Tk *c, Iron_Node *root, const Iron_Node **shared_at) {
    TkSharedReport s;
    memset(&s, 0, sizeof(s));
    s.base.visit_node = shared_report_visit;
    s.c = c;
    s.root = root;
    s.shared_at = shared_at;
    iron_ast_walk(root, &s.base);
}

/* ── One unit ────────────────────────────────────────────────────────────── */

static void check_unit(Tk *c, Iron_Node *unit_node, Iron_Node *body) {
    if (!body) return;
    hmfree(c->tracked);
    arrsetlen(c->decls, 0);
    ptrdiff_t first_nested = arrlen(c->nested);

    TkScan scan;
    memset(&scan, 0, sizeof(scan));
    scan.base.visit_node = scan_takes_visit;
    scan.c = c;
    scan.root = unit_node ? unit_node : body;
    scan.collect_nested = true;
    iron_ast_walk(scan.root, &scan.base);

    if (arrlen(c->decls) > 0) {
        /* A take() in a deferred block names a binding of that block. */
        TkDefers dv;
        memset(&dv, 0, sizeof(dv));
        dv.base.visit_node = defers_visit;
        dv.c = c;
        dv.root = scan.root;
        iron_ast_walk(scan.root, &dv.base);

        /* A binding a closure or a task mentions is not the frame's alone. */
        const Iron_Node **shared_at = NULL;
        arrsetlen(shared_at, arrlen(c->decls));
        memset(shared_at, 0, (size_t)arrlen(c->decls) * sizeof(*shared_at));
        for (ptrdiff_t i = first_nested; i < arrlen(c->nested); i++) {
            TkShared sh;
            memset(&sh, 0, sizeof(sh));
            sh.base.visit_node = shared_visit;
            sh.c = c;
            sh.closure = c->nested[i];
            sh.shared_at = shared_at;
            iron_ast_walk(c->nested[i], &sh.base);
        }
        TkAddressed ad;
        memset(&ad, 0, sizeof(ad));
        ad.base.visit_node = addressed_visit;
        ad.c = c;
        ad.shared_at = shared_at;
        iron_ast_walk(scan.root, &ad.base);
        bool any_shared = false;
        for (ptrdiff_t i = 0; i < arrlen(c->decls); i++) any_shared |= shared_at[i] != NULL;
        if (any_shared) report_shared_takes(c, scan.root, shared_at);

        TkFlow f = { NULL, false };
        arrsetlen(f.slots, arrlen(c->decls));
        for (ptrdiff_t i = 0; i < arrlen(c->decls); i++) {
            f.slots[i].state = TK_LIVE;
            f.slots[i].site = NULL;
        }
        c->loop = NULL;
        arrsetlen(c->defers, 0);
        tk_stmt(c, body, &f);
        if (!f.dead) run_defers(c, 0, &f);
        arrfree(f.slots);
        arrfree(shared_at);
    }
}

static void check_function(Tk *c, Iron_Node *body) {
    if (!body) return;
    arrsetlen(c->nested, 0);
    if (is_unit_boundary(body)) arrput(c->nested, body);   /* `val f = func() { ... }` */
    else check_unit(c, NULL, body);
    /* The lambdas and spawn bodies found on the way, and those inside them. */
    for (ptrdiff_t i = 0; i < arrlen(c->nested) && !tk_cancelled(c); i++) {
        Iron_Node *u = c->nested[i];
        Iron_Node *ubody = boundary_body(u);
        if (!ubody) continue;
        check_takes_inside(c, ubody,
                           u->kind == IRON_NODE_SPAWN
                               ? "the spawn body, which runs on another task"
                               : "the closure, which may run later or more than once",
                           "move the value into a binding the closure owns before it is "
                           "written: a captured `var` lives as long as the closures that use it",
                           true);
        check_unit(c, u, ubody);
    }
}

/* A take() in code no unit above covered would be a move nothing checks:
 * it is refused rather than trusted. */
static bool unread_visit(Iron_Visitor *v, Iron_Node *n) {
    Tk *c = (Tk *)v->ctx;
    if (is_binding_take(n) && hmgeti(c->scanned, (const Iron_Node *)n) < 0)
        report(c, n, IRON_ERR_TAKE_SOURCE,
               "cannot take() here: a value can be moved only in the body of a function, a "
               "method or a lambda", NULL, NULL, NULL);
    return true;
}

void iron_take_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags,
                     const _Atomic bool *cancel_flag) {
    /* Nothing to follow in a program without such a take(): the type
     * checker counts them. */
    if (!program || !program->has_binding_take) return;
    Tk c;
    memset(&c, 0, sizeof(c));
    c.arena = arena;
    c.diags = diags;
    c.cancel = cancel_flag;
    for (int i = 0; i < program->decl_count && !tk_cancelled(&c); i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl || iron_check_reuse_skip(decl, diags)) continue;
        if (decl->kind == IRON_NODE_FUNC_DECL) check_function(&c, ((Iron_FuncDecl *)decl)->body);
        else if (decl->kind == IRON_NODE_METHOD_DECL)
            check_function(&c, ((Iron_MethodDecl *)decl)->body);
        /* A lambda in the initializer of a global is a unit as well. */
        else if (decl->kind == IRON_NODE_VAL_DECL)
            check_function(&c, ((Iron_ValDecl *)decl)->init);
        else if (decl->kind == IRON_NODE_VAR_DECL)
            check_function(&c, ((Iron_VarDecl *)decl)->init);
    }
    Iron_Visitor unread = { .ctx = &c, .visit_node = unread_visit, .post_visit = NULL };
    for (int i = 0; i < program->decl_count && !tk_cancelled(&c); i++)
        if (program->decls[i] && !iron_check_reuse_skip(program->decls[i], diags))
            iron_ast_walk(program->decls[i], &unread);
    (void)iron_check_reuse_skip(NULL, diags);
    hmfree(c.scanned);
    hmfree(c.tracked);
    hmfree(c.reported);
    arrfree(c.decls);
    arrfree(c.defers);
    arrfree(c.nested);
    arrfree(c.named);
    arrfree(c.iterated);
}
