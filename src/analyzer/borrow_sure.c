/* borrow_sure.c: what a function does on every call of it (#1826).
 *
 * A loop body that assigns a global is about the object from before the loop
 * in its first turn alone (borrow_stretch.c). A change it makes under a
 * condition may be one that only later turns make, and those change another
 * object. The condition can be anywhere: in the body, in a function the body
 * calls, in the callee that runs a lambda. This file says of each node of a
 * function whether it runs on every call.
 *
 * Not on every call: an arm of an `if` or a `match`, the right side of `and`
 * and `or`, the body of a loop that may have no turn, what follows a
 * statement that may leave the function (or, up to its end, the loop), a
 * lambda whose callee may not run it, a task, a `defer` after such a
 * statement. The body of a loop over a list behind a
 * handle the function was given is taken to run: that may be the list the rule
 * is about, which it takes to have an element. Another list may be filled by
 * an earlier turn. A panic leaves the
 * program and is not counted. */

#include "analyzer/borrow_sure.h"
#include "analyzer/scope.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const Iron_Node *key; char value; } SureNode;
typedef struct {
    /* `plain`: with the lambdas it gives away taken not to run. What a
     * function does with one it is given is read from this, so that no
     * answer waits for another one (iron_borrow_argument_runs_surely). */
    struct { const Iron_Node *decl; uintptr_t plain; } key;
    SureNode *value;
} SureSlot;
typedef struct {
    struct { const Iron_Node *param; } key;
    char value;   /* 1: run on every call, 2: not */
} SureParam;

static _Thread_local SureSlot  *g_sure;         /* stb_ds */
static _Thread_local SureParam *g_sure_params;  /* stb_ds */

typedef struct {
    const Iron_BorrowSummaries *table;
    bool      plain;
    SureNode *sure;     /* stb_ds */
    int       unsure;   /* the arms and bodies around, that may not run */
    bool      left;     /* the function, or the lambda, may have been left */
    bool      skipped;  /* the rest of this turn of the innermost loop may be */
} SureWalk;

void iron_borrow_sure_forget(void) {
    for (int i = 0; i < (int)hmlen(g_sure); i++) hmfree(g_sure[i].value);
    hmfree(g_sure);
    hmfree(g_sure_params);
    g_sure = NULL;
    g_sure_params = NULL;
}

bool iron_borrow_leaves_function(const Iron_Node *n) {
    if (n->kind == IRON_NODE_RETURN) return !((const Iron_ReturnStmt *)n)->match_arm_value;
    return n->kind == IRON_NODE_UNARY &&
           ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_TRY;
}

static bool int_literal(const Iron_Node *e, long long *out) {
    /* `val n = 3` */
    const Iron_Node *d = e && e->kind == IRON_NODE_IDENT && ((const Iron_Ident *)e)->resolved_sym
                             ? ((const Iron_Ident *)e)->resolved_sym->decl_node : NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0)
        e = ((const Iron_ValDecl *)d)->init;
    if (!e || e->kind != IRON_NODE_INT_LIT || !((const Iron_IntLit *)e)->value) return false;
    *out = strtoll(((const Iron_IntLit *)e)->value, NULL, 0);
    return true;
}

/* How often `within` names `decl`, and whether it declares it. */
typedef struct { const Iron_Node *decl; int uses; bool declares; } Named;

static bool named_visit(Iron_Visitor *v, Iron_Node *n) {
    Named *x = v->ctx;
    if (n == x->decl) x->declares = true;
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym &&
        ((const Iron_Ident *)n)->resolved_sym->decl_node == x->decl)
        x->uses++;
    return true;
}

static Named named_in(const Iron_Node *decl, const Iron_Node *within) {
    Named x = { decl, 0, false };
    Iron_Visitor v = { &x, named_visit, NULL };
    iron_ast_walk((Iron_Node *)within, &v);
    return x;
}

/* Is `d` a local `val` that copies `global` (`val k = h`), or such a copy? */
static bool copies(const Iron_Node *d, const Iron_Node *global) {
    for (int i = 0; global && i < 8 && d && d->kind == IRON_NODE_VAL_DECL; i++) {
        const Iron_Node *e = ((const Iron_ValDecl *)d)->init;
        if (!e || e->kind != IRON_NODE_IDENT || !((const Iron_Ident *)e)->resolved_sym) return false;
        d = ((const Iron_Ident *)e)->resolved_sym->decl_node;
        if (d == global) return true;
    }
    return false;
}

static bool given_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = v->ctx;
    const Iron_Node *d = n->kind == IRON_NODE_IDENT ? iron_borrow_function_value(n) : NULL;
    const Iron_Type *t = d && d->kind == IRON_NODE_PARAM ? ((const Iron_Param *)d)->resolved_type : NULL;
    if (t && t->kind == IRON_TYPE_FUNC) *found = true;
    return !*found;
}

/* Does the body of `loop` name a function that its function was given? */
static bool runs_given(const Iron_Node *loop) {
    bool found = false;
    Iron_Visitor v = { &found, given_visit, NULL };
    if (loop->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)loop)->body)
        iron_ast_walk(((const Iron_ForStmt *)loop)->body, &v);
    return found;
}

bool iron_borrow_loop_turns_surely(const Iron_Node *loop, const Iron_Node *within,
                                   const Iron_Node *global) {
    if (loop->kind == IRON_NODE_WHILE) {
        const Iron_Node *c = ((const Iron_WhileStmt *)loop)->condition;
        return c && c->kind == IRON_NODE_BOOL_LIT && ((const Iron_BoolLit *)c)->value;
    }
    const Iron_Node *e = ((const Iron_ForStmt *)loop)->iterable;
    if (e && e->kind == IRON_NODE_CALL) {
        /* `range(3)`, `range(0, 3)` */
        const Iron_CallExpr *c = (const Iron_CallExpr *)e;
        const Iron_Ident *id = c->callee && c->callee->kind == IRON_NODE_IDENT
                                   ? (const Iron_Ident *)c->callee : NULL;
        long long from = 0, to = 0;
        return id && id->name && strcmp(id->name, "range") == 0 && c->arg_count >= 1 &&
               c->arg_count <= 2 && int_literal(c->args[c->arg_count - 1], &to) &&
               (c->arg_count == 1 || int_literal(c->args[0], &from)) && from < to;
    }
    /* A list behind a `shared` handle: `k.list`. */
    if (!e || e->kind != IRON_NODE_FIELD_ACCESS) return false;
    while (e && e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
    if (!e || e->kind != IRON_NODE_IDENT) return false;
    const Iron_Type *t = ((const Iron_Ident *)e)->resolved_type;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_RC) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d) return false;
    /* A global handle names one object up to its assignment, which is where
     * the first turn ends for who asks. */
    if (d == global) return true;
    /* (In a callee, which global is asked about is not known here: a loop that
     * runs what the callee was given holds the list meanwhile.) */
    if (!global && runs_given(loop)) return true;
    if (d->kind != IRON_NODE_PARAM && !copies(d, global)) return false;
    if (!within) return true;
    Named all = named_in(d, within);
    return !all.declares && all.uses == named_in(d, loop).uses;
}

static void sure_walk(SureWalk *w, Iron_Node *n);

/* `body` may not run; when `it` leaves, what follows may not either. */
static void maybe_walk(SureWalk *w, Iron_Node *body) {
    if (!body) return;
    w->unsure++;
    sure_walk(w, body);
    w->unsure--;
}

static void loop_walk(SureWalk *w, Iron_Node *loop, Iron_Node *body) {
    bool skipped = w->skipped;
    if (iron_borrow_loop_turns_surely(loop, NULL, NULL)) sure_walk(w, body);
    else maybe_walk(w, body);
    w->skipped = skipped;
}

/* A lambda that runs, for sure or not: a `return` of it leaves it alone. */
static void lambda_walk(SureWalk *w, Iron_Node *lambda, bool runs) {
    bool left = w->left, skipped = w->skipped;
    Iron_Node *body = ((Iron_LambdaExpr *)lambda)->body;
    if (!body) return;
    if (runs) sure_walk(w, body);
    else maybe_walk(w, body);
    w->left = left;
    w->skipped = skipped;
}

static bool sure_visit(Iron_Visitor *v, Iron_Node *n) {
    SureWalk *w = v->ctx;
    if (w->unsure == 0 && !w->left && !w->skipped) hmput(w->sure, (const Iron_Node *)n, 1);
    switch ((int)n->kind) {
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)n;
            if (is->condition) sure_walk(w, is->condition);
            maybe_walk(w, is->body);
            for (int i = 0; i < is->elif_count; i++) {
                maybe_walk(w, is->elif_conds[i]);
                maybe_walk(w, is->elif_bodies[i]);
            }
            maybe_walk(w, is->else_body);
            return false;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)n;
            if (ms->subject) sure_walk(w, ms->subject);
            for (int i = 0; i < ms->case_count; i++) maybe_walk(w, ms->cases[i]);
            maybe_walk(w, ms->else_body);
            return false;
        }
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *be = (Iron_BinaryExpr *)n;
            if (be->op != (Iron_OpKind)IRON_TOK_AND && be->op != (Iron_OpKind)IRON_TOK_OR)
                return true;
            if (be->left) sure_walk(w, be->left);
            maybe_walk(w, be->right);
            return false;
        }
        case IRON_NODE_WHILE:
            if (((Iron_WhileStmt *)n)->condition) sure_walk(w, ((Iron_WhileStmt *)n)->condition);
            loop_walk(w, n, ((Iron_WhileStmt *)n)->body);
            return false;
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)n;
            if (fs->iterable) sure_walk(w, fs->iterable);
            if (fs->pool_expr) sure_walk(w, fs->pool_expr);
            if (fs->body) loop_walk(w, n, fs->body);
            return false;
        }
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL: {
            bool method = n->kind == IRON_NODE_METHOD_CALL;
            Iron_Node *first = method ? ((Iron_MethodCallExpr *)n)->object
                                      : ((Iron_CallExpr *)n)->callee;
            Iron_Node **args = method ? ((Iron_MethodCallExpr *)n)->args : ((Iron_CallExpr *)n)->args;
            int count = method ? ((Iron_MethodCallExpr *)n)->arg_count
                               : ((Iron_CallExpr *)n)->arg_count;
            if (first && first->kind == IRON_NODE_LAMBDA) lambda_walk(w, first, true);
            else if (first) sure_walk(w, first);
            for (int i = 0; i < count; i++) {
                if (!args[i]) continue;
                if (args[i]->kind == IRON_NODE_LAMBDA)
                    lambda_walk(w, args[i], !w->plain && iron_borrow_argument_runs_surely(w->table, n, i));
                else
                    sure_walk(w, args[i]);
            }
            return false;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)n;
            if (vd->binding_count > 0 || !vd->init || vd->init->kind != IRON_NODE_LAMBDA)
                return true;
            /* Read where it runs: each node by whether every run of the
             * lambda gets to it. */
            int unsure = w->unsure;
            bool left = w->left, skipped = w->skipped;
            w->unsure = 0;
            w->left = w->skipped = false;
            hmput(w->sure, (const Iron_Node *)vd->init, 1);
            lambda_walk(w, vd->init, true);
            w->unsure = unsure;
            w->left = left;
            w->skipped = skipped;
            return false;
        }
        case IRON_NODE_LAMBDA:
            lambda_walk(w, n, false);
            return false;
        case IRON_NODE_SPAWN:
            if (((Iron_SpawnStmt *)n)->pool_expr) sure_walk(w, ((Iron_SpawnStmt *)n)->pool_expr);
            maybe_walk(w, ((Iron_SpawnStmt *)n)->body);
            return false;
        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE:
            w->skipped = true;
            return false;
        default:
            return true;
    }
}

static void sure_leave(Iron_Visitor *v, Iron_Node *n) {
    if (iron_borrow_leaves_function(n)) ((SureWalk *)v->ctx)->left = true;
}

static void sure_walk(SureWalk *w, Iron_Node *n) {
    Iron_Visitor v = { w, sure_visit, sure_leave };
    iron_ast_walk(n, &v);
}

static bool sure_in(const Iron_BorrowSummaries *table, const Iron_Node *decl, const Iron_Node *n,
                    bool plain) {
    if (!decl || !n) return false;
    SureSlot slot;
    memset(&slot, 0, sizeof(slot));
    slot.key.decl = decl;
    slot.key.plain = plain ? 1 : 0;
    ptrdiff_t at = hmgeti(g_sure, slot.key);
    if (at < 0) {
        SureWalk w = { table, plain, NULL, 0, false, false };
        Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL
                              ? ((const Iron_FuncDecl *)decl)->body
                          : decl->kind == IRON_NODE_METHOD_DECL
                              ? ((const Iron_MethodDecl *)decl)->body
                          : decl->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)decl)->init
                          : decl->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)decl)->init
                                                             : NULL;
        if (body) sure_walk(&w, body);
        slot.value = w.sure;
        hmputs(g_sure, slot);
        at = hmgeti(g_sure, slot.key);
    }
    return hmgeti(g_sure[at].value, n) >= 0;
}

bool iron_borrow_runs_surely(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                             const Iron_Node *n) {
    return sure_in(table, decl, n, false);
}

/* ── A function that is given ────────────────────────────────────────────── */

/* A parameter of a function with a body. */
typedef struct { const Iron_Node *decl, *param; } GivenParam;

typedef struct {
    const Iron_BorrowSummaries *table;
    GivenParam  now;
    GivenParam *todo;   /* stb_ds: those whose callee runs what it is given if one of these does */
    bool        found;
} ParamCall;

static bool given_param(const Iron_BorrowSummaries *table, const Iron_Node *call, int index,
                        GivenParam *out) {
    const Iron_Node *callee = iron_borrow_call_target(table, call);
    if (!callee) callee = iron_borrow_bound_callee(call);
    Iron_Node **params = NULL, *body = NULL;
    int count = 0;
    if (callee && callee->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)callee)->params;
        count = ((const Iron_FuncDecl *)callee)->param_count;
        body = ((const Iron_FuncDecl *)callee)->body;
    } else if (callee && callee->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)callee;
        params = md->params;
        count = md->param_count;
        index += iron_method_recv_count(md);
        body = md->body;
    }
    if (!body || index >= count || !params[index]) return false;
    out->decl = callee;
    out->param = params[index];
    return true;
}

static bool is_param(const Iron_Node *e, const Iron_Node *param) {
    return e && e->kind == IRON_NODE_IDENT && iron_borrow_function_value(e) == param;
}

static bool param_call_visit(Iron_Visitor *v, Iron_Node *n) {
    ParamCall *x = v->ctx;
    if (x->found) return false;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL) return true;
    bool runs = n->kind == IRON_NODE_CALL &&
                is_param(((const Iron_CallExpr *)n)->callee, x->now.param);
    Iron_Node **args = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->args
                                                 : ((const Iron_MethodCallExpr *)n)->args;
    int count = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->arg_count
                                          : ((const Iron_MethodCallExpr *)n)->arg_count;
    for (int i = -1; i < count; i++) {
        if (i < 0 ? !runs : !is_param(args[i], x->now.param)) continue;
        if (!sure_in(x->table, x->now.decl, n, true)) return true;
        if (i < 0) { x->found = true; return false; }
        GivenParam p;
        if (!given_param(x->table, n, i, &p)) continue;
        bool known = false;
        for (int k = 0; !known && k < (int)arrlen(x->todo); k++) known = x->todo[k].param == p.param;
        if (!known) arrput(x->todo, p);
    }
    return true;
}

/* It does when one of the parameters that the function is surely handed on
 * to is surely called: each is read once, also when they form a ring. */
bool iron_borrow_argument_runs_surely(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                      int index) {
    GivenParam first;
    if (!given_param(table, call, index, &first)) return false;
    SureParam slot;
    memset(&slot, 0, sizeof(slot));
    slot.key.param = first.param;
    ptrdiff_t at = hmgeti(g_sure_params, slot.key);
    if (at >= 0) return g_sure_params[at].value == 1;
    ParamCall x = { table, first, NULL, false };
    arrput(x.todo, first);
    for (int i = 0; !x.found && i < (int)arrlen(x.todo); i++) {
        x.now = x.todo[i];
        Iron_Node *body = x.now.decl->kind == IRON_NODE_FUNC_DECL
                              ? ((const Iron_FuncDecl *)x.now.decl)->body
                              : ((const Iron_MethodDecl *)x.now.decl)->body;
        Iron_Visitor v = { &x, param_call_visit, NULL };
        iron_ast_walk(body, &v);
    }
    arrfree(x.todo);
    slot.value = x.found ? 1 : 2;
    hmputs(g_sure_params, slot);
    return x.found;
}
