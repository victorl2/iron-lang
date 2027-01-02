/* borrow_stretch.c: when a global handle names one object (#1826).
 *
 * After `val k = h`, with `h` a global `var` that holds a `shared` handle,
 * `k` names one object for good and `h` names it until `h` is assigned. So
 * a mention of `h`, or a call of a function that uses `h`, is about the
 * object of `k` when no assignment of `h` may run between the two. This
 * file numbers the nodes of a function for one global: two nodes in one
 * stretch have no such assignment between them, in the order the statements
 * are written, which is the order they run in the first time.
 *
 *   - Every node that may assign the global ends the stretch
 *     (iron_borrow_operand_may_assign_global: an assignment, a call whose
 *     callee does, a function value nobody can name, a `drop` or `copy`
 *     block). So does waiting for a task, which may have assigned it.
 *   - An arm of an `if` or a `match` starts where the condition ended. What
 *     follows is in the same stretch when no arm assigns, but for an arm
 *     that leaves the block.
 *   - The body of a loop that assigns the global runs again after the
 *     assignment. What it does before that, and under no condition, it does
 *     in the first turn too, where the global is what it was before the
 *     loop: such a body has a number of its own that carries the one before
 *     it (`carry`), and what the first turn may not get to has another that
 *     carries nothing (`base`): it may be what later turns alone do. That is
 *     what is under a condition there, what follows a `continue`, the body
 *     of a loop inside that may have no turn, and what a callee does not do
 *     on every call (borrow_sure.c).
 *   - A lambda that a callee runs before it returns is code of the place of
 *     the call, when neither the callee nor another function it is given
 *     assigns the global. One bound
 *     to a `val` is read where it runs: what it does before it assigns is
 *     numbered with the lambda (`run_of`) and looked up at the call.
 *   - Any other lambda and the block of a task run at a time that is not
 *     followed: a number of their own.
 *   - A `defer` runs when its block ends.
 *   - `h = k` gives the global back the object it named at `val k = h`: the
 *     stretch of the copy goes on. */

#include "analyzer/borrow_stretch.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_sure.h"
#include "analyzer/scope.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>

typedef struct {
    int  number;
    int  block;
    bool maybe;   /* the first turn of a loop around may not get here */
    bool bound;   /* the value is given to a local, which has it up to the end of its block */
} Place;
typedef struct { const Iron_Node *key; Place value; } NodeNumber;
typedef struct { const Iron_Node *key; char value; } NodeMark;

typedef struct {
    int              carry;    /* the number before the loop whose body this is, or 0 */
    int              base;     /* the number this one is, under a condition; 0: itself */
    int              maybe;    /* the one that is this under a condition; 0: itself */
    const Iron_Node *run_of;   /* where this lambda, bound to a `val`, starts */
} Stretch;

struct Iron_Stretches {
    const Iron_BorrowSummaries *table;
    const Iron_Node *decl, *global;
    bool        but_params;
    NodeNumber *at;        /* stb_ds */
    NodeMark   *bound_values;   /* stb_ds */
    NodeMark   *assigns;   /* stb_ds: the nodes that may assign the global */
    Stretch    *all;       /* stb_ds, by number */
    int         now;
    int        *block_end; /* stb_ds: the number each block ends with */
    int         block;     /* the innermost one */
    bool        skipped;   /* the rest of this turn of the innermost loop may be left out */
    bool        left;      /* the rest of the lambda that is run here may be */
    bool        maybe;     /* the first turn of a loop around may not get here */
    const Iron_Node *turns;   /* the outermost loop whose body assigns, or NULL */
    const Iron_Node *nearest; /* the innermost such loop: whose first turn is asked for */
    int         inside;    /* the loops and the lambdas run here, inside that one */
    int         lambdas;   /* the lambdas run here */
    bool        bound;     /* in a lambda bound to a `val`, that runs elsewhere */
    int         ends;      /* `defer`s of the open block that assign */
};

static int stretch_new(Iron_Stretches *s, int carry, const Iron_Node *run_of) {
    Stretch t = { carry, 0, 0, run_of };
    int at = (int)arrlen(s->all);
    if (carry || run_of) t.maybe = at + 1;
    arrput(s->all, t);
    Stretch m = { 0, at, 0, NULL };
    if (t.maybe) arrput(s->all, m);
    return at;
}

static void next(Iron_Stretches *s) { s->now = stretch_new(s, 0, NULL); }

/* ── The nodes that assign ───────────────────────────────────────────────── */

static bool is_wait(const Iron_Node *n) {
    return n->kind == IRON_NODE_AWAIT ||
           (n->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)n)->is_task_take);
}

static bool find_visit(Iron_Visitor *v, Iron_Node *n) {
    Iron_Stretches *s = v->ctx;
    if (is_wait(n) || iron_borrow_operand_may_assign_global(s->table, n, s->global,
                                                            s->but_params ? s->decl : NULL))
        hmput(s->assigns, (const Iron_Node *)n, 1);
    return true;
}

typedef struct {
    const Iron_Stretches *s;
    const Iron_Node     **lambdas;   /* stb_ds: bound to a `val`, read by their names */
    bool                  found;
} AnyAssign;

static bool any_visit(Iron_Visitor *v, Iron_Node *n) {
    AnyAssign *x = v->ctx;
    if (x->found) return false;
    if (hmgeti(((Iron_Stretches *)x->s)->assigns, (const Iron_Node *)n) >= 0) {
        x->found = true;
        return false;
    }
    const Iron_Node *l = n->kind == IRON_NODE_IDENT ? iron_borrow_bound_lambda(n) : NULL;
    for (int i = 0; l && i < (int)arrlen(x->lambdas); i++)
        if (x->lambdas[i] == l) l = NULL;
    if (l && ((const Iron_LambdaExpr *)l)->body) {
        arrput(x->lambdas, l);
        iron_ast_walk(((const Iron_LambdaExpr *)l)->body, v);
    }
    return !x->found;
}

/* May something in `n` assign the global, the lambdas bound to a `val` that
 * it names included? */
static bool any_assigns(const Iron_Stretches *s, const Iron_Node *n) {
    if (!n || hmlen(s->assigns) == 0) return false;
    AnyAssign x = { s, NULL, false };
    Iron_Visitor v = { &x, any_visit, NULL };
    iron_ast_walk((Iron_Node *)n, &v);
    arrfree(x.lambdas);
    return x.found;
}

/* ── The numbers ─────────────────────────────────────────────────────────── */

static void number(Iron_Stretches *s, Iron_Node *n);

static void put(Iron_Stretches *s, const Iron_Node *n) {
    Place p = { s->now, s->block, s->maybe, hmgeti(s->bound_values, n) >= 0 };
    hmput(s->at, n, p);
}

static int number_of(const Iron_Stretches *s, const Iron_Node *n) {
    ptrdiff_t at = hmgeti(((Iron_Stretches *)s)->at, n);
    return at >= 0 ? s->at[at].value.number : IRON_STRETCH_NONE;
}

static int base_of(const Iron_Stretches *s, int at) {
    return s->all[at].base ? s->all[at].base : at;
}

/* What a later turn alone may do. */
static int maybe_of(const Iron_Stretches *s, int at) {
    return s->all[at].maybe ? s->all[at].maybe : at;
}

/* From here on under a condition. */
static void condition(Iron_Stretches *s) {
    s->now = maybe_of(s, s->now);
    s->maybe = true;
}

static bool leaves_block(const Iron_Node *n) {
    if (n && n->kind == IRON_NODE_BLOCK) {
        const Iron_Block *b = (const Iron_Block *)n;
        return b->stmt_count > 0 && leaves_block(b->stmts[b->stmt_count - 1]);
    }
    return n && (n->kind == IRON_NODE_RETURN || n->kind == IRON_NODE_BREAK ||
                 n->kind == IRON_NODE_CONTINUE);
}

/* The arms of an `if` or a `match`: each starts at `start`. */
typedef struct { int start; bool changed, skipped, left, maybe; } Arms;

static Arms arms_open(const Iron_Stretches *s) {
    Arms a = { s->now, false, s->skipped, s->left, s->maybe };
    return a;
}

static void arm(Iron_Stretches *s, Arms *a, Iron_Node *body) {
    if (!body) return;
    s->now = a->start;
    condition(s);
    int before = s->now;   /* (`maybe` stays on up to arms_close) */
    number(s, body);
    if (s->now != before && !leaves_block(body)) {
        /* (A number of the arm's own for a turn of a loop is no change.) */
        if (base_of(s, s->now) != base_of(s, before)) a->changed = true;
    }
}

static void arms_close(Iron_Stretches *s, const Arms *a) {
    s->now = a->start;
    s->maybe = a->maybe;
    if (a->changed) next(s);
    if ((s->skipped && !a->skipped) || (s->left && !a->left)) condition(s);
}

/* A loop, or a lambda run here: `head` runs on the way in and again after
 * each turn, `turns` says that there is a first turn whenever this place is
 * reached. */
static void loop(Iron_Stretches *s, const Iron_Node *whole, Iron_Node *head, Iron_Node *body,
                 bool turns) {
    bool skipped = s->skipped, maybe = s->maybe, left = s->left;
    const Iron_Node *was_turns = s->turns, *nearest = s->nearest;
    int inside = s->inside;
    s->skipped = false;
    bool assigns = any_assigns(s, head) || any_assigns(s, body);
    int before = s->now;
    if (!turns) condition(s);
    if (s->turns) s->inside++;
    else if (assigns) {
        /* (Whether the loop itself is reached is the same in every turn.) */
        s->turns = whole;
        s->maybe = false;
    }
    if (assigns) {
        s->now = stretch_new(s, s->now, NULL);
        s->nearest = whole;
    }
    if (head) number(s, head);
    if (body) number(s, body);
    s->turns = was_turns;
    s->nearest = nearest;
    s->inside = inside;
    s->maybe = maybe;
    s->skipped = skipped;
    s->now = before;
    if (assigns) next(s);
    if (s->left && !left) condition(s);
}

/* Has the loop `n` a turn whenever the turn of the loops around gets to it? */
static bool turns_surely(const Iron_Stretches *s, const Iron_Node *n) {
    return (!s->turns && !s->bound) || iron_borrow_loop_turns_surely(n, s->turns ? s->nearest : NULL,
                                                                    s->global);
}

/* Code that runs at a time which is not followed. */
static void apart(Iron_Stretches *s, Iron_Node *body) {
    int before = s->now, inside = s->inside, lambdas = s->lambdas;
    bool skipped = s->skipped, left = s->left, maybe = s->maybe;
    const Iron_Node *turns = s->turns;
    s->skipped = s->left = s->maybe = false;
    s->turns = NULL;
    s->inside = s->lambdas = 0;
    next(s);
    if (body) number(s, body);
    s->now = before;
    s->inside = inside;
    s->lambdas = lambdas;
    s->turns = turns;
    s->skipped = skipped;
    s->left = left;
    s->maybe = maybe;
    if (any_assigns(s, body)) next(s);
}

static void lambda_params(Iron_Stretches *s, const Iron_LambdaExpr *le) {
    for (int i = 0; i < le->param_count; i++)
        if (le->params[i]) put(s, le->params[i]);
}

/* A lambda the call that is being numbered runs, however often. `surely`:
 * at least once. */
static void lambda_here(Iron_Stretches *s, Iron_Node *n, bool surely) {
    bool left = s->left;
    s->left = false;
    s->lambdas++;
    put(s, n);
    lambda_params(s, (const Iron_LambdaExpr *)n);
    loop(s, n, NULL, ((const Iron_LambdaExpr *)n)->body, surely);
    s->lambdas--;
    s->left = left;
}

static const Iron_Node *named_lambda(const Iron_Node *e) {
    return e && e->kind == IRON_NODE_IDENT ? iron_borrow_bound_lambda(e) : NULL;
}

static int call_operands(const Iron_Node *n, Iron_Node **first, Iron_Node ***args) {
    *first = NULL;
    if (n->kind == IRON_NODE_CALL) {
        *first = ((const Iron_CallExpr *)n)->callee;
        *args = ((const Iron_CallExpr *)n)->args;
        return ((const Iron_CallExpr *)n)->arg_count;
    }
    if (n->kind == IRON_NODE_METHOD_CALL) {
        *first = ((const Iron_MethodCallExpr *)n)->object;
        *args = ((const Iron_MethodCallExpr *)n)->args;
        return ((const Iron_MethodCallExpr *)n)->arg_count;
    }
    *args = ((const Iron_ConstructExpr *)n)->args;
    return ((const Iron_ConstructExpr *)n)->arg_count;
}

/* Does the call `n` give its callee a lambda that assigns, other than
 * `lambda`? Which of the two the callee runs first is not known. */
static bool other_assigns(const Iron_Stretches *s, const Iron_Node *n, const Iron_Node *lambda) {
    Iron_Node *first, **args;
    int count = call_operands(n, &first, &args);
    for (int i = 0; i < count; i++) {
        const Iron_Node *l = args[i] && args[i]->kind == IRON_NODE_LAMBDA ? args[i]
                                                                         : named_lambda(args[i]);
        if (l && l != lambda && any_assigns(s, args[i])) return true;
    }
    return false;
}

/* Does the callee of `n` run `lambda`, which it is given by name, whenever
 * it is called? */
static bool given_surely(const Iron_Stretches *s, const Iron_Node *n, const Iron_Node *lambda) {
    Iron_Node *first, **args;
    int count = call_operands(n, &first, &args);
    for (int i = 0; i < count; i++)
        if (named_lambda(args[i]) == lambda && iron_borrow_argument_runs_surely(s->table, n, i))
            return true;
    return false;
}

static void call(Iron_Stretches *s, Iron_Node *n) {
    Iron_Node *first, **args;
    int count = call_operands(n, &first, &args);
    /* The operands, then the callee, then the lambdas it was given: one
     * bound to a `val` runs with the callee, not where its name is read. */
    bool runs_named = false;
    for (int i = -1; i < count; i++) {
        Iron_Node *a = i < 0 ? first : args[i];
        if (!a || a->kind == IRON_NODE_LAMBDA) continue;
        if (named_lambda(a)) {
            put(s, a);
            runs_named = runs_named || any_assigns(s, a);
        } else {
            number(s, a);
        }
    }
    put(s, n);
    if (hmgeti(s->assigns, (const Iron_Node *)n) >= 0) next(s);
    if (first && first->kind == IRON_NODE_LAMBDA) lambda_here(s, first, true);
    for (int i = 0; i < count; i++) {
        if (!args[i] || args[i]->kind != IRON_NODE_LAMBDA) continue;
        if (iron_borrow_call_runs_argument(s->table, n, i) && !other_assigns(s, n, args[i])) {
            lambda_here(s, args[i], iron_borrow_argument_runs_surely(s->table, n, i));
        } else {
            put(s, args[i]);
            lambda_params(s, (const Iron_LambdaExpr *)args[i]);
            apart(s, ((Iron_LambdaExpr *)args[i])->body);
        }
    }
    if (runs_named) next(s);
}

/* `h = k`, with `k` a copy of `h` itself (`val k = h`): from here on the
 * global names what it named at the copy. The number of the copy, or 0: also
 * when a `drop` block of what `h` let go of may assign `h` again. */
static int given_back(const Iron_Stretches *s, const Iron_AssignStmt *as) {
    const Iron_Node *t = as->target, *from = as->value;
    if (as->op != (Iron_OpKind)IRON_TOK_ASSIGN || !t || t->kind != IRON_NODE_IDENT)
        return IRON_STRETCH_NONE;
    const Iron_Symbol *sym = ((const Iron_Ident *)t)->resolved_sym;
    if (!sym || sym->decl_node != s->global) return IRON_STRETCH_NONE;
    const Iron_Node **blocks = NULL;
    iron_borrow_blocks_replaced(s->decl, (const Iron_Node *)as, &blocks);
    bool again = false;
    for (int i = 0; i < (int)arrlen(blocks); i++)
        again = again || iron_borrow_operand_writes_assign_global(
                             iron_borrow_structural_writes_of(blocks[i]), s->global, false);
    arrfree(blocks);
    if (again) return IRON_STRETCH_NONE;
    for (int i = 0; from && from->kind == IRON_NODE_IDENT && i < 8; i++) {
        sym = ((const Iron_Ident *)from)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (i > 0 && d == s->global) {
            return number_of(s, from);
        }
        if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->is_global ||
            ((const Iron_ValDecl *)d)->binding_count > 0)
            return IRON_STRETCH_NONE;
        from = ((const Iron_ValDecl *)d)->init;
    }
    return IRON_STRETCH_NONE;
}

/* `e` is bound to a local: it, and what it is made of, ends with the block. */
static void bound_value(Iron_Stretches *s, const Iron_Node *e) {
    if (!e) return;
    hmput(s->bound_values, e, 1);
    if (e->kind == IRON_NODE_CONSTRUCT) {
        const Iron_ConstructExpr *c = (const Iron_ConstructExpr *)e;
        for (int i = 0; i < c->arg_count; i++) bound_value(s, c->args[i]);
    } else if (e->kind == IRON_NODE_ARRAY_LIT) {
        const Iron_ArrayLit *a = (const Iron_ArrayLit *)e;
        for (int i = 0; i < a->element_count; i++) bound_value(s, a->elements[i]);
    }
}

static bool number_visit(Iron_Visitor *v, Iron_Node *n) {
    Iron_Stretches *s = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
        case IRON_NODE_CONSTRUCT:
            call(s, n);
            return false;
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            if (as->value) number(s, as->value);
            if (as->target) number(s, as->target);
            put(s, n);
            int back = given_back(s, as);
            /* (Under a condition what a turn copied is given back in a turn
             * that need not be the first.) */
            if (back != IRON_STRETCH_NONE) s->now = s->maybe ? maybe_of(s, back) : back;
            else if (hmgeti(s->assigns, (const Iron_Node *)n) >= 0) next(s);
            return false;
        }
        case IRON_NODE_IDENT:
            put(s, n);
            /* A name of a lambda that is no operand of a call: stored, or
             * bound to another name. It may run from here on. */
            if (any_assigns(s, n)) next(s);
            return false;
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)n;
            put(s, n);
            if (is->condition) number(s, is->condition);
            Arms a = arms_open(s);
            arm(s, &a, is->body);
            for (int i = 0; i < is->elif_count; i++) {
                /* The condition is asked when the arms before it were not
                 * taken, and what follows it comes after it. */
                s->now = a.start;
                condition(s);
                int before = s->now;
                if (is->elif_conds[i]) number(s, is->elif_conds[i]);
                if (s->now != before) {
                    a.changed = true;
                    a.start = s->now;
                }
                arm(s, &a, is->elif_bodies[i]);
            }
            arm(s, &a, is->else_body);
            arms_close(s, &a);
            return false;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)n;
            put(s, n);
            if (ms->subject) number(s, ms->subject);
            Arms a = arms_open(s);
            for (int i = 0; i < ms->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)ms->cases[i];
                if (!mc) continue;
                if (mc->kind != IRON_NODE_MATCH_CASE) { arm(s, &a, ms->cases[i]); continue; }
                s->now = a.start;
                put(s, (const Iron_Node *)mc);
                if (mc->pattern) number(s, mc->pattern);
                arm(s, &a, mc->body);
            }
            arm(s, &a, ms->else_body);
            arms_close(s, &a);
            return false;
        }
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *be = (Iron_BinaryExpr *)n;
            put(s, n);
            if (be->left) number(s, be->left);
            if (be->right &&
                (be->op == (Iron_OpKind)IRON_TOK_AND || be->op == (Iron_OpKind)IRON_TOK_OR)) {
                Arms a = arms_open(s);
                arm(s, &a, be->right);
                arms_close(s, &a);
            } else if (be->right) {
                number(s, be->right);
            }
            if (hmgeti(s->assigns, (const Iron_Node *)n) >= 0) next(s);
            return false;
        }
        case IRON_NODE_WHILE:
            put(s, n);
            loop(s, n, ((Iron_WhileStmt *)n)->condition, ((Iron_WhileStmt *)n)->body,
                 turns_surely(s, n));
            return false;
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)n;
            if (fs->iterable) number(s, fs->iterable);
            if (fs->pool_expr) number(s, fs->pool_expr);
            put(s, n);
            /* The turns of a parallel loop run beside each other, and all
             * of them before what follows it. */
            if (fs->is_parallel && any_assigns(s, fs->body)) apart(s, fs->body);
            else loop(s, n, NULL, fs->body, turns_surely(s, n));
            return false;
        }
        case IRON_NODE_CONTINUE:
            put(s, n);
            s->skipped = true;
            return false;
        case IRON_NODE_BREAK:
            put(s, n);
            /* (Of the loop in question itself: no later turn comes.) */
            if (!s->turns || s->inside > 0) s->skipped = true;
            return false;
        case IRON_NODE_LAMBDA:
            put(s, n);
            lambda_params(s, (const Iron_LambdaExpr *)n);
            apart(s, ((Iron_LambdaExpr *)n)->body);
            return false;
        case IRON_NODE_SPAWN:
            put(s, n);
            if (((Iron_SpawnStmt *)n)->pool_expr) number(s, ((Iron_SpawnStmt *)n)->pool_expr);
            apart(s, ((Iron_SpawnStmt *)n)->body);
            return false;
        case IRON_NODE_DEFER: {
            put(s, n);
            Iron_Node *e = ((Iron_DeferStmt *)n)->expr;
            int before = s->now;
            /* (With no assignment anywhere the end of the block is in the
             * stretch of the rest.) */
            if (hmlen(s->assigns) > 0) next(s);
            if (e) number(s, e);
            s->now = before;
            if (any_assigns(s, e)) s->ends++;
            return false;
        }
        case IRON_NODE_VAR_DECL:
            if (((Iron_VarDecl *)n)->init) bound_value(s, ((Iron_VarDecl *)n)->init);
            put(s, n);
            return true;
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)n;
            put(s, n);
            if (vd->init) bound_value(s, vd->init);
            if (vd->is_global || vd->binding_count > 0 || !vd->init ||
                vd->init->kind != IRON_NODE_LAMBDA)
                return true;
            /* Read where it runs. */
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)vd->init;
            put(s, vd->init);
            lambda_params(s, le);
            int before = s->now, inside = s->inside, lambdas = s->lambdas;
            bool skipped = s->skipped, left = s->left, maybe = s->maybe;
            const Iron_Node *turns = s->turns;
            s->turns = NULL;
            s->inside = s->lambdas = 0;
            s->maybe = false;
            bool bound = s->bound;
            s->bound = true;
            s->now = stretch_new(s, 0, vd->init);
            if (le->body) lambda_here(s, vd->init, true);
            s->now = before;
            s->bound = bound;
            s->inside = inside;
            s->lambdas = lambdas;
            s->turns = turns;
            s->skipped = skipped;
            s->left = left;
            s->maybe = maybe;
            return false;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *b = (Iron_Block *)n;
            put(s, n);
            int ends = s->ends, around = s->block;
            s->ends = 0;
            s->block = (int)arrlen(s->block_end);
            arrput(s->block_end, IRON_STRETCH_NONE);
            for (int i = 0; i < b->stmt_count; i++)
                if (b->stmts[i]) number(s, b->stmts[i]);
            s->block_end[s->block] = s->now;
            if (s->ends > 0) next(s);
            s->ends = ends;
            s->block = around;
            return false;
        }
        default:
            put(s, n);
            return true;
    }
}

static void number_leave(Iron_Visitor *v, Iron_Node *n) {
    Iron_Stretches *s = v->ctx;
    /* (Out of the function no later turn comes.) */
    if (s->lambdas > 0 && !s->left && iron_borrow_leaves_function(n)) {
        s->left = true;
        condition(s);
    }
    switch ((int)n->kind) {
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT:
        case IRON_NODE_ASSIGN: case IRON_NODE_BINARY: case IRON_NODE_IDENT:
            return;   /* (Counted by the visit.) */
        default:
            if (hmgeti(s->assigns, (const Iron_Node *)n) >= 0) next(s);
    }
}

static void number(Iron_Stretches *s, Iron_Node *n) {
    Iron_Visitor v = { s, number_visit, number_leave };
    iron_ast_walk(n, &v);
}

/* ── What the rule asks ──────────────────────────────────────────────────── */

Iron_Stretches *iron_borrow_stretches_make(const Iron_BorrowSummaries *table,
                                           const Iron_Node *decl, const Iron_Node *global,
                                           bool but_params) {
    Iron_Stretches *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->table = table;
    s->decl = decl;
    s->global = global;
    s->but_params = but_params;
    Stretch none = { 0, 0, 0, NULL };
    arrput(s->all, none);   /* IRON_STRETCH_NONE */
    arrput(s->all, none);   /* IRON_STRETCH_ENTRY */
    s->now = IRON_STRETCH_ENTRY;
    arrput(s->block_end, IRON_STRETCH_NONE);
    Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL     ? ((const Iron_FuncDecl *)decl)->body
                      : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->body
                      : decl->kind == IRON_NODE_VAL_DECL    ? ((const Iron_ValDecl *)decl)->init
                      : decl->kind == IRON_NODE_VAR_DECL    ? ((const Iron_VarDecl *)decl)->init
                                                            : NULL;
    if (!body) return s;
    Iron_Visitor v = { s, find_visit, NULL };
    iron_ast_walk(body, &v);
    number(s, body);
    return s;
}

void iron_borrow_stretches_free(Iron_Stretches *s) {
    if (!s) return;
    hmfree(s->at);
    hmfree(s->assigns);
    hmfree(s->bound_values);
    arrfree(s->all);
    arrfree(s->block_end);
    free(s);
}

bool iron_borrow_stretch_assigns(const Iron_Stretches *s, const Iron_Node *n) {
    return !s || hmgeti(((Iron_Stretches *)s)->assigns, n) >= 0;
}

bool iron_borrow_stretch_call_assigns(const Iron_Stretches *s, const Iron_Node *n) {
    return !s || any_assigns(s, n);
}

int iron_borrow_stretch_at(const Iron_Stretches *s, const Iron_Node *n,
                           const Iron_StretchRun *runs, int run_count) {
    int at = s && n ? number_of(s, n) : IRON_STRETCH_NONE;
    bool maybe = false;   /* a run of a lambda on the way may not get here */
    while (at != IRON_STRETCH_NONE) {
        /* (In a loop, or under a condition, before the lambda assigns.) */
        int start = at;
        while (!s->all[start].run_of && (s->all[start].carry || s->all[start].base))
            start = s->all[start].carry ? s->all[start].carry : s->all[start].base;
        const Iron_Node *lambda = s->all[start].run_of;
        if (!lambda) break;
        if (s->all[at].base) {
            /* Under a condition in a loop of the lambda: a later turn. */
            if (s->all[at].base != start) break;
            maybe = true;
        }
        int r = run_count - 1;
        while (r >= 0 && runs[r].lambda != lambda) r--;
        if (r < 0) break;
        const Iron_Node *by = runs[r].call;
        bool named = by && by->kind == IRON_NODE_CALL &&
                     iron_borrow_bound_lambda(((const Iron_CallExpr *)by)->callee) == lambda;
        if (!by || (!named && (iron_borrow_stretch_assigns(s, by) || other_assigns(s, by, lambda))))
            return IRON_STRETCH_NONE;
        if (!named && !given_surely(s, by, lambda)) maybe = true;
        at = number_of(s, by);
        run_count = r;
    }
    return maybe && at != IRON_STRETCH_NONE ? maybe_of(s, at) : at;
}

bool iron_borrow_stretch_later(const Iron_Stretches *s, const Iron_Node *n,
                               const Iron_StretchRun *runs, int run_count) {
    for (int r = run_count; s && n; r--) {
        ptrdiff_t at = hmgeti(((Iron_Stretches *)s)->at, n);
        if (at >= 0 && s->at[at].value.maybe) return true;
        if (r == 0) return false;
        n = runs[r - 1].call;
        bool named = n && n->kind == IRON_NODE_CALL &&
                     iron_borrow_bound_lambda(((const Iron_CallExpr *)n)->callee) ==
                         runs[r - 1].lambda;
        if (n && !named && !given_surely(s, n, runs[r - 1].lambda)) return true;
    }
    return false;
}

int iron_borrow_stretch_maybe(const Iron_Stretches *s, int at) {
    return s && at != IRON_STRETCH_NONE ? maybe_of(s, at) : at;
}

bool iron_borrow_stretch_ends_here(const Iron_Stretches *s, const Iron_Node *n) {
    ptrdiff_t at = s && n ? hmgeti(((Iron_Stretches *)s)->at, n) : -1;
    if (at < 0) return false;
    if (!s->at[at].value.bound) return true;
    int end = s->block_end[s->at[at].value.block];
    return end != IRON_STRETCH_NONE && base_of(s, end) == base_of(s, s->at[at].value.number);
}

bool iron_borrow_stretch_same(const Iron_Stretches *s, int a, int b) {
    if (!s || a == IRON_STRETCH_NONE || b == IRON_STRETCH_NONE) return false;
    if (base_of(s, a) == base_of(s, b)) return true;
    for (int round = 0; round < 2; round++) {
        int to = base_of(s, b);
        for (int p = a; !s->all[p].base && s->all[p].carry;) {
            p = s->all[p].carry;
            if (base_of(s, p) == to) return true;
        }
        int t = a;
        a = b;
        b = t;
    }
    return false;
}
