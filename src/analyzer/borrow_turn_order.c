/* borrow_turn_order.c: which uses in the turns of a parallel `for` are never
 * at once, by the text of the function (#4029).
 *
 * borrow_lent.c compares what one turn takes out of a channel with what another
 * one does to the object of a global, by the types and the names. Turns that do
 * so and are right have an order, and three kinds of order can be read off the
 * function that has the loop:
 *
 *   - both uses are made by one turn: `if i == 0 { go(c)  peek() }`
 *     (`turns_at`);
 *   - one turn waits for the other: `go(c)  d.send(1)` there and `d.recv()
 *     peek()` here, on a channel that only these touch (`told`);
 *   - the object of the global is not on the channel any more when the loop
 *     starts: `c.send(cur)  c.recv()  c.send(shared Acc(1))`
 *     (`iron_turn_order_own_messages`).
 *
 * The first two hold for one run of the loop, and say nothing about a second one
 * or a task beside it: they count when nothing else runs then (`alone`).
 *
 * Each answers yes only for what is seen to be so. Anything that is not read
 * here, a lambda around a use or a channel with a second name, is a no. */
#include "analyzer/borrow_turn_order.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_runs.h"
#include "analyzer/channel_methods.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const Iron_Node *key; const Iron_Node *value; } Parents;

struct Iron_TurnOrder {
    const Iron_Program         *program;
    const Iron_BorrowSummaries *table;
    const Iron_Node            *fn;
    const Iron_ForStmt         *loop;
    Parents                    *parents;   /* stb_ds, of the function */
    const Iron_Node           **around;    /* stb_ds, while they are read */
    int                         alone;     /* 0: not asked, 1: yes, 2: no */
};

static bool parents_visit(Iron_Visitor *v, Iron_Node *n) {
    Iron_TurnOrder *o = v->ctx;
    if (arrlen(o->around) && hmgeti(o->parents, (const Iron_Node *)n) < 0) hmput(o->parents, (const Iron_Node *)n, arrlast(o->around));
    arrput(o->around, n);
    return true;
}

static void parents_post(Iron_Visitor *v, Iron_Node *n) {
    (void)n;
    (void)arrpop(((Iron_TurnOrder *)v->ctx)->around);
}

static void read_parents(Iron_TurnOrder *o, const Iron_Node *root) {
    Iron_Visitor v = { o, parents_visit, parents_post };
    iron_ast_walk((Iron_Node *)root, &v);
    arrsetlen(o->around, 0);
}

Iron_TurnOrder *iron_turn_order_new(const Iron_Program *program, const Iron_BorrowSummaries *table, const Iron_Node *fn, const Iron_ForStmt *loop) {
    Iron_TurnOrder *o = calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->program = program;
    o->table = table;
    o->fn = fn;
    o->loop = loop;
    read_parents(o, fn);
    return o;
}

void iron_turn_order_free(Iron_TurnOrder *o) {
    if (!o) return;
    hmfree(o->parents);
    arrfree(o->around);
    free(o);
}

static const Iron_Node *parent(Iron_TurnOrder *o, const Iron_Node *n) {
    ptrdiff_t at = n ? hmgeti(o->parents, n) : -1;
    return at < 0 ? NULL : o->parents[at].value;
}

static const Iron_Type *type_of(const Iron_Node *e) {
    return e && e->kind >= IRON_NODE_INT_LIT && e->kind <= IRON_NODE_AWAIT ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
}

static bool is_channel(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    return iron_sync_type(t) && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, "Channel") == 0;
}

static const Iron_Node *named(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym ? sym->decl_node : NULL;
}

/* ── Which turns come to a place ─────────────────────────────────────────── */

typedef struct { Iron_Span at; const Iron_Node *found; bool two; Iron_TurnOrder *o; } Find;

static bool same_span(Iron_Span a, Iron_Span b) {
    return a.line == b.line && a.col == b.col && a.end_line == b.end_line && a.end_col == b.end_col;
}

static bool find_visit(Iron_Visitor *v, Iron_Node *n) {
    Find *f = v->ctx;
    if (!same_span(n->span, f->at)) return true;
    if (!f->found) {
        f->found = n;
        return true;
    }
    /* (`x` in `x` as a statement: one place) */
    const Iron_Node *p = n;
    while (p && p != f->found) p = parent(f->o, p);
    f->two |= !p;
    return true;
}

/* The node of a use, in the body of the loop; NULL when that is not one. */
static const Iron_Node *node_at(Iron_TurnOrder *o, Iron_Span at) {
    Find f = { at, NULL, false, o };
    Iron_Visitor v = { &f, find_visit, NULL };
    iron_ast_walk(o->loop->body, &v);
    return f.two ? NULL : f.found;
}

typedef struct { long long low, high; } Turns;

static bool literal(const Iron_Node *e, long long *n) {
    const Iron_IntLit *l = e && e->kind == IRON_NODE_INT_LIT ? (const Iron_IntLit *)e : NULL;
    if (!l || !l->value || l->exceeds_int || l->value[0] < '0' || l->value[0] > '9' || (l->value[0] == '0' && l->value[1])) return false;
    char *end = NULL;
    errno = 0;
    *n = strtoll(l->value, &end, 10);
    return errno == 0 && end && *end == '\0' && *n < INT_MAX;
}

/* Leaves the turns for which the condition is `yes`. */
static void narrow(Iron_TurnOrder *o, const Iron_Node *cond, bool yes, Turns *t) {
    const Iron_BinaryExpr *b = cond && cond->kind == IRON_NODE_BINARY ? (const Iron_BinaryExpr *)cond : NULL;
    if (!b) return;
    int op = (int)b->op;
    if (op == (yes ? IRON_TOK_AND : IRON_TOK_OR)) {
        narrow(o, b->left, yes, t);
        narrow(o, b->right, yes, t);
        return;
    }
    long long n;
    const Iron_Node *loop = (const Iron_Node *)o->loop;
    if (named(b->right) == loop && literal(b->left, &n)) {
        op = op == IRON_TOK_LESS ? IRON_TOK_GREATER : op == IRON_TOK_GREATER ? IRON_TOK_LESS
           : op == IRON_TOK_LESS_EQ ? IRON_TOK_GREATER_EQ : op == IRON_TOK_GREATER_EQ ? IRON_TOK_LESS_EQ : op;
    } else if (named(b->left) != loop || !literal(b->right, &n)) {
        return;
    }
    if (!yes)
        op = op == IRON_TOK_EQUALS ? IRON_TOK_NOT_EQUALS : op == IRON_TOK_NOT_EQUALS ? IRON_TOK_EQUALS
           : op == IRON_TOK_LESS ? IRON_TOK_GREATER_EQ : op == IRON_TOK_GREATER_EQ ? IRON_TOK_LESS
           : op == IRON_TOK_GREATER ? IRON_TOK_LESS_EQ : op == IRON_TOK_LESS_EQ ? IRON_TOK_GREATER : 0;
    if (op == IRON_TOK_EQUALS || op == IRON_TOK_GREATER_EQ) t->low = n > t->low ? n : t->low;
    if (op == IRON_TOK_EQUALS || op == IRON_TOK_LESS_EQ) t->high = n < t->high ? n : t->high;
    if (op == IRON_TOK_GREATER && n + 1 > t->low) t->low = n + 1;
    if (op == IRON_TOK_LESS && n - 1 < t->high) t->high = n - 1;
    if (op == IRON_TOK_NOT_EQUALS && n == t->low) t->low++;
    if (op == IRON_TOK_NOT_EQUALS && n == t->high) t->high--;
}

/* The numbers `i` that the loop over `range` has. A loop over a list has the
 * same element twice when the list does. */
static bool range_of(Iron_TurnOrder *o, Turns *t) {
    const Iron_CallExpr *c = o->loop->iterable && o->loop->iterable->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)o->loop->iterable : NULL;
    const Iron_Ident *id = c && c->callee && c->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)c->callee : NULL;
    if (!id || !id->name || strcmp(id->name, "range") != 0 || !id->resolved_sym || id->resolved_sym->decl_node || c->arg_count < 1 || c->arg_count > 2)
        return false;
    long long n;
    t->low = c->arg_count == 1 ? 0 : literal(c->args[0], &n) ? n : LLONG_MIN;
    t->high = literal(c->args[c->arg_count - 1], &n) ? n - 1 : LLONG_MAX;
    return true;
}

/* Which turns may come to the node? False when that is not known: a lambda may
 * be called anywhere. */
static bool turns_at(Iron_TurnOrder *o, const Iron_Node *n, Turns *t) {
    if (!n || !range_of(o, t)) return false;
    for (const Iron_Node *p = parent(o, n); n != (const Iron_Node *)o->loop; n = p, p = parent(o, p)) {
        if (!p || p->kind == IRON_NODE_LAMBDA) return false;
        if (p->kind != IRON_NODE_IF) continue;
        const Iron_IfStmt *f = (const Iron_IfStmt *)p;
        if (n == f->condition) continue;
        int at = 0;   /* how many of the conditions were not so */
        while (at < f->elif_count && n != f->body && n != f->elif_bodies[at] && n != f->elif_conds[at]) at++;
        if (n == f->body) {
            narrow(o, f->condition, true, t);
            continue;
        }
        narrow(o, f->condition, false, t);
        for (int i = 0; i < at; i++) narrow(o, f->elif_conds[i], false, t);
        if (at < f->elif_count && n == f->elif_bodies[at]) narrow(o, f->elif_conds[at], true, t);
    }
    return true;
}

static bool one_turn(Iron_TurnOrder *o, const Iron_Node *n, long long *k) {
    Turns t;
    if (!turns_at(o, n, &t) || t.low != t.high) return false;
    *k = t.low;
    return true;
}

/* ── One turn waits for another ──────────────────────────────────────────── */

static int index_in(const Iron_Node *block, const Iron_Node *stmt) {
    const Iron_Block *b = block && block->kind == IRON_NODE_BLOCK ? (const Iron_Block *)block : NULL;
    for (int i = 0; b && i < b->stmt_count; i++)
        if (b->stmts[i] == stmt) return i;
    return -1;
}

/* The statement of `block` that has `n` in it. NULL when there is none, and when
 * `n` is not done with that statement, or done by code that has its own time. */
static const Iron_Node *statement_of(Iron_TurnOrder *o, const Iron_Node *block, const Iron_Node *n) {
    for (const Iron_Node *p = parent(o, n); p; n = p, p = parent(o, p)) {
        if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_DEFER) return NULL;
        if (p == block) return n;
    }
    return NULL;
}

/* A statement that is `ch.m(..)`, or `val x = ch.m(..)`. */
static const Iron_MethodCallExpr *channel_call(const Iron_Node *s) {
    if (s && s->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)s)->binding_count == 0) s = ((const Iron_ValDecl *)s)->init;
    const Iron_MethodCallExpr *mc = s && s->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)s : NULL;
    return mc && mc->method && is_channel(type_of(mc->object)) && named(mc->object) ? mc : NULL;
}

static bool is_loop(const Iron_Node *n) { return n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_WHILE; }

/* `T(..)`: not a call of a function, which may have kept what it returns. */
static bool constructs(const Iron_Node *e) {
    if (e && e->kind == IRON_NODE_CONSTRUCT) return true;
    const Iron_CallExpr *c = e && e->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)e : NULL;
    const Iron_Ident *id = c && c->callee && c->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)c->callee : NULL;
    return c && (c->desugared || (id && id->resolved_sym && id->resolved_sym->sym_kind == IRON_SYM_TYPE));
}

/* A channel that the function made itself, outside the loop, for each run of it. */
static bool made_for_loop(Iron_TurnOrder *o, const Iron_Node *d) {
    const Iron_ValDecl *v = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    if (!v || v->is_global || v->binding_count || !v->init || !is_channel(type_of(v->init))) return false;
    const Iron_Node *in = v->init;
    if (in->kind == IRON_NODE_RC) in = ((const Iron_RcExpr *)in)->inner;
    if (!constructs(in)) return false;
    const Iron_Node *block = parent(o, d);
    for (const Iron_Node *n = (const Iron_Node *)o->loop, *p = parent(o, n); p; n = p, p = parent(o, p)) {
        if (p == block) return index_in(block, d) >= 0 && index_in(block, d) < index_in(block, n);
        if (is_loop(p) || p->kind == IRON_NODE_LAMBDA || p->kind == IRON_NODE_SPAWN || p->kind == IRON_NODE_DEFER) return false;
    }
    return false;
}

typedef struct {
    Iron_TurnOrder *o;
    const Iron_Node      *channel, *use;
    long long             turn;     /* the one that makes the use */
    bool                  wrong;
} Told;

typedef struct { const Iron_Node *decl; const Iron_Node *at[2]; int count; } Mentions;

static bool mentions_visit(Iron_Visitor *v, Iron_Node *n) {
    Mentions *m = v->ctx;
    if (n->kind == IRON_NODE_IDENT && named(n) == m->decl) {
        if (m->count < 2) m->at[m->count] = n;
        m->count++;
    }
    return true;
}

static Mentions mentions_in(const Iron_Node *root, const Iron_Node *decl) {
    Mentions m = { decl, { NULL, NULL }, 0 };
    Iron_Visitor v = { &m, mentions_visit, NULL };
    if (root) iron_ast_walk((Iron_Node *)root, &v);
    return m;
}

/* The one method that the function `*of` of the call calls on the channel `arg` it
 * is given; NULL when that is not all it does with it. */
static const Iron_MethodCallExpr *only_method(Iron_TurnOrder *o, const Iron_Node *call, const Iron_Node *arg, const Iron_FuncDecl **of) {
    const Iron_CallExpr *c = (const Iron_CallExpr *)call;
    const Iron_Node *d = iron_borrow_call_target(o->table, call);
    const Iron_FuncDecl *f = d && d->kind == IRON_NODE_FUNC_DECL && !iron_borrow_decl_is_foreign(d) ? (const Iron_FuncDecl *)d : NULL;
    if (!f || !f->body || f->body->kind != IRON_NODE_BLOCK || f->param_count != c->arg_count) return NULL;
    const Iron_Node *param = NULL;
    for (int i = 0; i < c->arg_count; i++)
        if (c->args[i] == arg) param = f->params[i];
    if (!param || param->kind != IRON_NODE_PARAM || ((const Iron_Param *)param)->is_var) return NULL;
    if (hmgeti(o->parents, (const Iron_Node *)f->body) < 0) read_parents(o, d);
    Mentions m = mentions_in(f->body, param);
    if (m.count != 1) return NULL;
    const Iron_Node *p = parent(o, m.at[0]);
    const Iron_MethodCallExpr *mc = p && p->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)p : NULL;
    *of = f;
    return mc && mc->object == m.at[0] && mc->method ? mc : NULL;
}

static bool takes_only(Iron_TurnOrder *o, const Iron_Node *call, const Iron_Node *arg) {
    const Iron_FuncDecl *f;
    const Iron_MethodCallExpr *mc = only_method(o, call, arg, &f);
    return mc && iron_channel_receives(mc->method);
}

static bool sends_only(Iron_TurnOrder *o, const Iron_Node *call, const Iron_Node *arg) {
    const Iron_FuncDecl *f;
    const Iron_MethodCallExpr *mc = only_method(o, call, arg, &f);
    return mc && strcmp(mc->method, "send") == 0 && statement_of(o, f->body, (const Iron_Node *)mc);
}

/* Is the call `give(c)` of a function that is `ch.send(x)` and nothing more? All
 * it reads is what it sends. */
static bool is_the_send(Iron_TurnOrder *o, const Iron_Node *call) {
    const Iron_Node *d = call->kind == IRON_NODE_CALL ? iron_borrow_call_target(o->table, call) : NULL;
    const Iron_FuncDecl *f = d && d->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)d : NULL;
    const Iron_Block *b = f && f->body && f->body->kind == IRON_NODE_BLOCK ? (const Iron_Block *)f->body : NULL;
    const Iron_MethodCallExpr *mc = b && b->stmt_count == 1 ? channel_call(b->stmts[0]) : NULL;
    return mc && strcmp(mc->method, "send") == 0 && mc->arg_count == 1 && named(mc->args[0]);
}

/* Is the message sent by that turn alone, once, and after the use? */
static bool sent_after(const Told *k, const Iron_Node *send) {
    const Iron_Node *block = parent(k->o, send);
    long long turn;
    if (!block || index_in(block, send) < 0 || !one_turn(k->o, send, &turn) || turn != k->turn) return false;
    const Iron_Node *before = statement_of(k->o, block, k->use);
    if (send == k->use ? !is_the_send(k->o, send) : !before || index_in(block, before) >= index_in(block, send)) return false;
    /* A second round of a loop would make the use again. */
    for (const Iron_Node *p = block; p && p != (const Iron_Node *)k->o->loop; p = parent(k->o, p))
        if (is_loop(p) || p->kind == IRON_NODE_SPAWN || p->kind == IRON_NODE_DEFER) return false;
    return true;
}

static bool told_visit(Iron_Visitor *v, Iron_Node *n) {
    Told *k = v->ctx;
    if (k->wrong || n->kind != IRON_NODE_IDENT || named(n) != k->channel) return !k->wrong;
    const Iron_Node *p = parent(k->o, n);
    const Iron_MethodCallExpr *mc = p && p->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)p : NULL;
    if (p && p->kind == IRON_NODE_CALL) k->wrong = !takes_only(k->o, p, n) && !(sends_only(k->o, p, n) && sent_after(k, p));
    else if (!mc || mc->object != n || !mc->method) k->wrong = true;
    else if (strcmp(mc->method, "send") == 0) k->wrong = !sent_after(k, p);
    else k->wrong = !iron_channel_receives(mc->method);
    return !k->wrong;
}

static bool all_sent_after(Iron_TurnOrder *o, const Iron_Node *channel, const Iron_Node *use, long long turn) {
    Told k = { o, channel, use, turn, false };
    Iron_Visitor v = { &k, told_visit, NULL };
    iron_ast_walk((Iron_Node *)o->fn, &v);
    return !k.wrong;
}

/* Does another turn come to `b` only with a message that is sent when `a` is
 * over? */
static bool told(Iron_TurnOrder *o, const Iron_Node *a, const Iron_Node *b) {
    long long turn;
    if (!one_turn(o, a, &turn)) return false;
    /* Each block around `b`, and what stands before it there. */
    for (const Iron_Node *n = b, *p = parent(o, b); p && n != (const Iron_Node *)o->loop; n = p, p = parent(o, p)) {
        if (n->kind == IRON_NODE_LAMBDA) return false;
        for (int i = index_in(p, n) - 1; i >= 0; i--) {
            const Iron_MethodCallExpr *wait = channel_call(((const Iron_Block *)p)->stmts[i]);
            if (!wait || strcmp(wait->method, "recv") != 0 || !made_for_loop(o, named(wait->object))) continue;
            if (all_sent_after(o, named(wait->object), a, turn)) return true;
        }
    }
    return false;
}

/* ── Does the loop run once at a time, with no task beside it? ──────────── */

typedef struct { Iron_TurnOrder *o; const Iron_Node *before; bool found; } Starts;

static bool leaves_task(const Iron_TurnOrder *o, const Iron_Node *n) {
    const Iron_BlockRun *runs = iron_borrow_runs_of(n);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(o->table, iron_borrow_run_block(runs[i].run));
        if (!s || s->detaches) return true;
    }
    if (n->kind == IRON_NODE_SPAWN) return true;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CONSTRUCT) return false;
    const Iron_Node *d = iron_borrow_call_target(o->table, n), *held = NULL;
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(o->table, d) : NULL;
    return s ? s->detaches : iron_borrow_value_call(o->table, n, &held);
}

/* (Into the statements before `before`, all of them with none.) */
static bool starts_visit(Iron_Visitor *v, Iron_Node *n) {
    Starts *k = v->ctx;
    if (k->found || n == k->before) return false;
    if (k->before && (n->span.line > k->before->span.line ||
                      (n->span.line == k->before->span.line && n->span.col >= k->before->span.end_col && n->span.col > k->before->span.col))) return false;
    k->found = leaves_task(k->o, n);
    return !k->found;
}

typedef struct { const Iron_Node *decl; const Iron_Node **at; bool other; const Iron_Node *callee; } Calls;

static bool calls_visit(Iron_Visitor *v, Iron_Node *n) {
    Calls *k = v->ctx;
    if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *callee = ((const Iron_CallExpr *)n)->callee;
        if (named(callee) == k->decl) {
            arrput(k->at, n);
            k->callee = callee;
        }
    } else if (n->kind == IRON_NODE_IDENT && named(n) == k->decl && n != k->callee) {
        k->other = true;
    }
    return true;
}

/* Is the place in `fn` come to by the thread of `main` alone, while no task that
 * was started runs? */
static bool alone_at(Iron_TurnOrder *o, const Iron_Node *fn, const Iron_Node *place, int depth) {
    const Iron_FuncDecl *f = fn && fn->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)fn : NULL;
    if (!f || !f->name || !f->body || depth > 8) return false;
    if (hmgeti(o->parents, (const Iron_Node *)f->body) < 0) read_parents(o, fn);
    const Iron_Node *before = place;
    for (const Iron_Node *p = parent(o, place); p != fn; p = parent(o, p)) {
        if (!p || p->kind == IRON_NODE_LAMBDA || p->kind == IRON_NODE_SPAWN || p->kind == IRON_NODE_DEFER ||
            (p->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)p)->is_parallel)) return false;
        if (is_loop(p)) before = NULL;   /* (what stands behind it runs before the next round) */
    }
    Starts k = { o, before, false };
    Iron_Visitor v = { &k, starts_visit, NULL };
    iron_ast_walk(f->body, &v);
    if (k.found) return false;
    Calls c = { fn, NULL, false, NULL };
    Iron_Visitor w = { &c, calls_visit, NULL };
    const Iron_Node **in = NULL;   /* stb_ds: the function of each call */
    for (int i = 0; i < o->program->decl_count && !c.other; i++) {
        iron_ast_walk(o->program->decls[i], &w);
        while (arrlen(in) < arrlen(c.at)) arrput(in, o->program->decls[i]);
    }
    bool main = strcmp(f->name, "main") == 0;
    bool alone = !c.other && (main ? arrlen(c.at) == 0 : arrlen(c.at) > 0 && arrlen(c.at) <= 8);
    for (ptrdiff_t i = 0; alone && i < arrlen(c.at); i++) alone = alone_at(o, in[i], c.at[i], depth + 1);
    arrfree(in);
    arrfree(c.at);
    return alone;
}

static bool alone(Iron_TurnOrder *o) {
    if (o->alone) return o->alone == 1;
    bool yes = alone_at(o, o->fn, (const Iron_Node *)o->loop, 0);
    /* (A global may have a task from its initializer.) */
    Starts k = { o, NULL, false };
    Iron_Visitor v = { &k, starts_visit, NULL };
    for (int i = 0; yes && i < o->program->decl_count; i++) {
        Iron_Node *d = o->program->decls[i];
        if (d && (d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_VAR_DECL)) iron_ast_walk(d, &v);
        yes = !k.found;
    }
    o->alone = yes ? 1 : 2;
    return yes;
}

bool iron_turn_order_apart(Iron_TurnOrder *o, Iron_Span a, bool a_late, Iron_Span b, bool b_late) {
    const Iron_Node *x = o ? node_at(o, a) : NULL, *y = x ? node_at(o, b) : NULL;
    if (!y) return false;
    long long i, k;
    return ((one_turn(o, x, &i) && one_turn(o, y, &k) && i == k) || (!a_late && told(o, x, y)) || (!b_late && told(o, y, x))) && alone(o);
}

bool iron_turn_order_sent_after(Iron_TurnOrder *o, const Iron_Node *channel, Iron_Span use) {
    const Iron_Node *n = o && made_for_loop(o, channel) ? node_at(o, use) : NULL;
    long long turn;
    return n && one_turn(o, n, &turn) && all_sent_after(o, channel, n, turn) && alone(o);
}

/* ── What is on the channel when the loop starts ─────────────────────────── */

/* What a function does with the channel it is given. */
typedef enum { DOES_OTHER, TAKES_ONE, TAKES_SOME, PUTS_ONE } Does;

/* Is `n` done once, whenever the statement `s` around it is? */
static bool surely_done(Iron_TurnOrder *o, const Iron_Node *s, const Iron_Node *n) {
    while (n && n != s) {
        n = parent(o, n);
        if (!n) return false;
        switch ((int)n->kind) {
            case IRON_NODE_BINARY:
                if ((int)((const Iron_BinaryExpr *)n)->op == IRON_TOK_AND || (int)((const Iron_BinaryExpr *)n)->op == IRON_TOK_OR) return false;
                break;
            case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT: case IRON_NODE_VAL_DECL:
            case IRON_NODE_VAR_DECL: case IRON_NODE_INTERP_STRING: case IRON_NODE_RETURN: case IRON_NODE_FIELD_ACCESS:
                break;
            default: return false;
        }
    }
    return n != NULL;
}

/* `ch.send(a)` in a block of its own, `ch.recv()` somewhere. `*sent`: what the
 * argument is, for a function that puts something there. */
/* (`call` is a function call) */
static Does does_with(Iron_TurnOrder *o, const Iron_Node *call, const Iron_Node *arg, const Iron_Node **sent) {
    const Iron_CallExpr *c = (const Iron_CallExpr *)call;
    const Iron_FuncDecl *f;
    const Iron_MethodCallExpr *mc = only_method(o, call, arg, &f);
    if (!mc) return DOES_OTHER;
    const Iron_Block *body = (const Iron_Block *)f->body;
    const Iron_Node *p = (const Iron_Node *)mc, *s = p;
    while (s && index_in((const Iron_Node *)body, s) < 0) s = parent(o, s);
    bool once = s && surely_done(o, s, p);
    for (int i = 0; once && i < index_in((const Iron_Node *)body, s); i++) once = channel_call(body->stmts[i]) != NULL;   /* (no `return` before it) */
    if (iron_channel_receives(mc->method)) return once && strcmp(mc->method, "recv") == 0 ? TAKES_ONE : TAKES_SOME;
    if (strcmp(mc->method, "send") != 0 || !once || mc->arg_count != 1) return DOES_OTHER;
    const Iron_Node *given = named(mc->args[0]);
    if (!given || mentions_in((const Iron_Node *)body, given).count != 1) return DOES_OTHER;
    for (int i = 0; i < f->param_count; i++)
        if (f->params[i] == given && !((const Iron_Param *)given)->is_var) *sent = c->args[i];
    return *sent ? PUTS_ONE : DOES_OTHER;
}

/* `self.v = v`, and nothing else. */
static bool only_fills_fields(const Iron_Node *init) {
    const Iron_MethodDecl *m = init && init->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)init : NULL;
    const Iron_Block *b = m && m->body && m->body->kind == IRON_NODE_BLOCK ? (const Iron_Block *)m->body : NULL;
    for (int i = 0; b && i < b->stmt_count; i++) {
        const Iron_AssignStmt *a = b->stmts[i] && b->stmts[i]->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)b->stmts[i] : NULL;
        const Iron_FieldAccess *f = a && a->target && a->target->kind == IRON_NODE_FIELD_ACCESS ? (const Iron_FieldAccess *)a->target : NULL;
        if (!f || !f->object || f->object->kind != IRON_NODE_IDENT || !a->value || (a->value->kind != IRON_NODE_IDENT && a->value->kind != IRON_NODE_INT_LIT))
            return false;
    }
    return b != NULL;
}

/* `shared Acc(1)`, where it is sent: an object that leads to no other one, and
 * that nothing else has. */
static bool made_here(Iron_TurnOrder *o, const Iron_Node *e) {
    const Iron_Node *in = e && e->kind == IRON_NODE_RC ? ((const Iron_RcExpr *)e)->inner : NULL;
    if (!constructs(in)) return false;
    const Iron_Type *t = type_of(in);
    const Iron_ObjectDecl *d = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!d || iron_sync_type(t) || !iron_borrow_type_inert(t)) return false;
    Iron_Node *const *args = in->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)in)->args : ((const Iron_ConstructExpr *)in)->args;
    int argc = in->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)in)->arg_count : ((const Iron_ConstructExpr *)in)->arg_count;
    for (int i = 0; i < argc; i++)
        if (!args[i] || (args[i]->kind != IRON_NODE_INT_LIT && args[i]->kind != IRON_NODE_IDENT)) return false;
    const Iron_Node *init = iron_borrow_call_target(o->table, in);
    return !init || only_fills_fields(init);
}

/* What the mention of the channel does. */
static Does does_at(Iron_TurnOrder *o, const Iron_Node *n, const Iron_Node **call, const Iron_Node **sent) {
    const Iron_Node *p = parent(o, n);
    *call = p;
    *sent = NULL;
    if (!p) return DOES_OTHER;
    if (p->kind == IRON_NODE_CALL) return does_with(o, p, n, sent);
    const Iron_MethodCallExpr *mc = p->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)p : NULL;
    if (!mc || mc->object != n || !mc->method) return DOES_OTHER;
    if (iron_channel_receives(mc->method)) return strcmp(mc->method, "recv") == 0 ? TAKES_ONE : TAKES_SOME;
    if (strcmp(mc->method, "send") != 0 || mc->arg_count != 1) return DOES_OTHER;
    *sent = mc->args[0];
    return PUTS_ONE;
}

typedef struct { Iron_TurnOrder *o; const Iron_Node *channel; long long most; bool wrong; } Takes;

/* In the turns: nothing is put on the channel, and how often is something taken
 * out at the most? */
static bool takes_visit(Iron_Visitor *v, Iron_Node *n) {
    Takes *k = v->ctx;
    if (k->wrong || n->kind != IRON_NODE_IDENT || named(n) != k->channel) return !k->wrong;
    const Iron_Node *call, *sent;
    Does does = does_at(k->o, n, &call, &sent);
    k->wrong = does != TAKES_ONE && does != TAKES_SOME;
    long long turn;
    bool once = does == TAKES_ONE && one_turn(k->o, n, &turn);
    for (const Iron_Node *p = parent(k->o, n); once && p && p != (const Iron_Node *)k->o->loop; p = parent(k->o, p)) once = !is_loop(p);
    k->most = once && k->most < INT_MAX ? k->most + 1 : INT_MAX;
    return !k->wrong;
}

bool iron_turn_order_own_messages(Iron_TurnOrder *o, const Iron_Node *channel) {
    if (!o || !made_for_loop(o, channel)) return false;
    const Iron_Node *loop = (const Iron_Node *)o->loop, *block = parent(o, channel);
    int from = index_in(block, channel), to = index_in(block, loop);
    if (from < 0 || to < 0) return false;
    bool *own = NULL;   /* stb_ds: what is on the channel */
    ptrdiff_t taken = 0;
    bool known = true;
    for (int i = from + 1; known && i < to; i++) {
        const Iron_Node *s = ((const Iron_Block *)block)->stmts[i], *call, *sent;
        Mentions m = mentions_in(s, channel);
        if (m.count == 0) continue;
        Does does = m.count == 1 ? does_at(o, m.at[0], &call, &sent) : DOES_OTHER;
        known = (does == PUTS_ONE || does == TAKES_ONE) && surely_done(o, s, call);
        if (does == PUTS_ONE) arrput(own, made_here(o, sent));
        else if (known) known = ++taken <= arrlen(own);
    }
    Takes k = { o, channel, 0, false };
    if (known) {
        Iron_Visitor v = { &k, takes_visit, NULL };
        iron_ast_walk(o->loop->body, &v);
        known = !k.wrong;
    }
    for (ptrdiff_t i = taken; known && i < arrlen(own) && i - taken < k.most; i++) known = own[i];
    arrfree(own);
    return known;
}
