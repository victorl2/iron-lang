/* borrow_shared_code.c — the code that may run while a task does (#4279).
 *
 * B7 asks whether anything writes a global that a task reads. A function or
 * a method may be called at any time. Of the initializer of a global, which
 * runs once and before `main`, what may run beside a task is:
 *
 *   - the body of a lambda, which runs whenever what holds the lambda is
 *     called. Not that of one written as an argument of a call that runs it,
 *     keeps it nowhere and starts no task (`[1, 2].map(func(x: Int) -> Int
 *     { ... })`): it is over when the call is;
 *   - the body of a task;
 *   - all of it, when it, or an initializer that runs before it, may leave a
 *     task running.
 *
 * Two questions about the program stand behind this: may a call of a
 * function leave a task running (`leaves`), and may it start one at all,
 * awaited or not (`starts`)? Both go from a function to whatever calls it or
 * names it, since what is given a function may call it. So the program is a
 * graph, made once for a table of summaries and only as far as the
 * initializers reach, and each answer is one walk back from what starts a
 * task by itself. A node is
 *
 *   - a function or a method;
 *   - the value of a global: what its lambdas do when they are called;
 *   - the initializer of a global: what it does when it runs;
 *   - ANY, a function value nothing shows the function of: every function
 *     whose value is taken, every function that makes a lambda and the value
 *     of every global;
 *   - BLOCKS, every `drop` and `copy` block. Which of them an initializer
 *     runs is not asked: one that leaves a task running is rare. */

#include "analyzer/borrow.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/global_order.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

enum { NODE_ANY, NODE_BLOCKS, NODE_FIRST };

typedef enum { OF_NONE, OF_FUNCTION, OF_VALUE, OF_INIT } NodeOf;

typedef struct {
    const Iron_Node *decl;
    NodeOf of;
    int *users;        /* stb_ds: the nodes that call or name this one */
    bool leaves, starts;
} CodeNode;

typedef struct { const Iron_Node *key; int value; } NodeIndex;

struct Iron_SharedCode {
    Iron_Program *program;
    CodeNode *nodes;             /* stb_ds */
    NodeIndex *of[OF_INIT + 1];  /* declaration -> node, by NodeOf */
    int *todo;                   /* nodes whose code was not read */
    bool any_read;
    Iron_Node **order;           /* the globals in the order they are made */
};

void iron_shared_code_free(Iron_SharedCode *g) {
    if (!g) return;
    for (ptrdiff_t i = 0; i < arrlen(g->nodes); i++) arrfree(g->nodes[i].users);
    arrfree(g->nodes);
    for (int i = 0; i <= OF_INIT; i++) hmfree(g->of[i]);
    arrfree(g->todo);
    arrfree(g->order);
    free(g);
}

static Iron_Node *body_of(const Iron_Node *d) {
    return d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->body
           : d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body : NULL;
}

static bool is_function(const Iron_Node *d) {
    return d && (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL);
}

/* A function whose code is read here, or an interface method, whose
 * implementations are. (A declaration without Iron code may have an empty
 * body: a method of a list does.) */
static bool is_read(const Iron_Node *d) {
    return is_function(d) && (iron_borrow_operand_is_signature(d) || (body_of(d) && !iron_borrow_decl_is_foreign(d)));
}

static Iron_Node *initializer(const Iron_Node *d) {
    if (!d) return NULL;
    if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) return ((const Iron_ValDecl *)d)->init;
    if (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global) return ((const Iron_VarDecl *)d)->init;
    return NULL;
}

static const char *writer_name(const Iron_Node *d) {
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL:   return ((const Iron_FuncDecl *)d)->name;
        case IRON_NODE_METHOD_DECL: return ((const Iron_MethodDecl *)d)->method_name;
        case IRON_NODE_VAR_DECL:    return ((const Iron_VarDecl *)d)->name;
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *v = (const Iron_ValDecl *)d;
            return v->binding_count ? v->binding_names[0] : v->name;
        }
        default: return NULL;
    }
}

static int node_of(Iron_SharedCode *g, NodeOf of, const Iron_Node *decl) {
    ptrdiff_t at = hmgeti(g->of[of], decl);
    if (at >= 0) return g->of[of][at].value;
    int i = (int)arrlen(g->nodes);
    CodeNode n = { .decl = decl, .of = of };
    arrput(g->nodes, n);
    hmput(g->of[of], decl, i);
    arrput(g->todo, i);
    return i;
}

static void uses(Iron_SharedCode *g, int user, int node) { arrput(g->nodes[node].users, user); }

/* ── Reading one node ────────────────────────────────────────────────────── */

typedef struct {
    const Iron_BorrowSummaries *table;
    Iron_SharedCode *g;
    int node;
    const Iron_Node **closures;  /* stb_ds: the lambdas and tasks around the place */
    const Iron_Node **parents;   /* stb_ds */
    int kept;                    /* OF_INIT: lambdas around the place the initializer does not run */
    NodeIndex *held;             /* those lambdas */
} Read;

static const Iron_Type *type_at(const Iron_Node *n) { return ((const Iron_ExprNode *)n)->resolved_type; }

static bool is_func(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_FUNC;
}

static bool is_call(const Iron_Node *n) {
    return n && (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT);
}

static const Iron_Node *callee_of(const Iron_Node *call) {
    return call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->callee : NULL;
}

/* What the summary says of the parameter the lambda is the argument of. */
static const Iron_BorrowParamSummary *param_given(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                                  const Iron_Node *target, const Iron_Node *lambda) {
    const Iron_BorrowSummary *s = target ? iron_borrow_summary_of(table, target) : NULL;
    for (int i = 0; s && !s->incomplete && i < s->param_count; i++)
        if (iron_borrow_take_arg(s, i, call) == lambda) return iron_borrow_summary_param(s, i);
    return NULL;
}

/* A function value the call runs that is not named where it is run. */
static bool runs_hidden(const Iron_Node *callee) {
    if (!callee || callee->kind == IRON_NODE_LAMBDA || iron_borrow_called_lambda(callee)) return false;
    if (callee->kind != IRON_NODE_IDENT) return true;
    const Iron_Symbol *sym = ((const Iron_Ident *)callee)->resolved_sym;
    /* A type (`Int(x)`, `P(1)`) and a built-in function are none, and one a
     * parameter holds was named by who called. */
    if (!sym || (sym->sym_kind != IRON_SYM_VARIABLE && sym->sym_kind != IRON_SYM_FIELD)) return false;
    const Iron_Node *d = sym->decl_node;
    /* A global `val` of a function type: its value is read by its name. */
    return !(d && d->kind == IRON_NODE_VAL_DECL && initializer(d) && sym->type && sym->type->kind == IRON_TYPE_FUNC);
}

/* A call of a function in a field, `b.f()`, which names no method. */
static bool runs_field(const Iron_Node *call) {
    const Iron_Node *o = call->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)call)->object : NULL;
    const Iron_Type *t = o ? type_at(o) : NULL;
    return o && !(t && t->kind == IRON_TYPE_ARRAY);
}

/* Does the call only put its arguments in a new value (`H(f)`)? */
static bool only_builds(const Iron_BorrowSummaries *table, const Iron_Node *call) {
    if (call->kind == IRON_NODE_METHOD_CALL || iron_borrow_call_target(table, call)) return false;
    if (call->kind == IRON_NODE_CONSTRUCT) return true;
    const Iron_Node *f = callee_of(call);
    const Iron_Symbol *sym = f && f->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)f)->resolved_sym : NULL;
    return sym && (sym->sym_kind == IRON_SYM_TYPE || sym->sym_kind == IRON_SYM_ENUM || sym->sym_kind == IRON_SYM_ENUM_VARIANT);
}

/* Is `n` put into a new value as it is (`[f]`, `(f, 1)`, `H(f)`)? That runs
 * nothing, and what takes it out again does not say what it took: see
 * taken_out. */
static bool put_away(const Read *r, const Iron_Node *parent) {
    return parent && (parent->kind == IRON_NODE_ARRAY_LIT || parent->kind == IRON_NODE_ENUM_CONSTRUCT ||
                      (is_call(parent) && only_builds(r->table, parent)));
}

/* Does `n` give a function that was kept in something: a field, an element,
 * the result of a built-in method, a name bound by a pattern, a loop or a
 * destructuring? Nothing shows which one it is. */
static bool taken_out(const Read *r, const Iron_Node *n) {
    switch ((int)n->kind) {
        case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX:
            return is_func(type_at(n));
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL: {
            if (!is_func(type_at(n))) return false;
            return !is_read(iron_borrow_call_target(r->table, n));
        }
        case IRON_NODE_IDENT: {
            if (!is_func(type_at(n))) return false;
            const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (!d || initializer(d) || is_function(d) || d->kind == IRON_NODE_PARAM || d->kind == IRON_NODE_VAR_DECL)
                return false;
            return d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count > 0;
        }
        default:
            return false;
    }
}

/* May `t`, what a built-in method goes over, hold functions it gives to the
 * function it runs (`[f].map(run)`)? */
static bool holds_functions(const Iron_Type *t, int depth) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    if (!t || depth > 16) return t != NULL;
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC: return true;
        case IRON_TYPE_ARRAY: return holds_functions(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_functions(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        /* (a function in an object of the program is taken out by its field) */
        case IRON_TYPE_OBJECT: return !t->object.decl || t->object.elem != NULL;
        case IRON_TYPE_VIEW: return true;
        default: return false;
    }
}

static bool runs_over_functions(const Read *r, const Iron_Node *n) {
    if (n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (!mc->object || is_read(iron_borrow_call_target(r->table, n))) return false;
    bool given = false;
    for (int i = 0; i < mc->arg_count; i++) given |= mc->args[i] && is_func(type_at(mc->args[i]));
    return given && holds_functions(type_at(mc->object), 0);
}

/* May the initializer run the function `n` is, or is the name of? Not one
 * written outside every call, nor one given to a call that only keeps it. */
static bool may_run(const Read *r, const Iron_Node *n) {
    for (ptrdiff_t i = arrlen(r->parents) - 1; i >= 0; i--) {
        const Iron_Node *call = r->parents[i];
        if (!is_call(call) || only_builds(r->table, call)) continue;
        if (i == arrlen(r->parents) - 1 && callee_of(call) != n) {
            const Iron_BorrowParamSummary *p =
                param_given(r->table, call, iron_borrow_call_target(r->table, call), n);
            if (p && !p->calls) continue;
        }
        return true;
    }
    return false;
}

static void name_function(Read *r, const Iron_Node *d) {
    if (iron_borrow_operand_is_signature(d)) {
        const Iron_Node **impls = NULL;
        iron_borrow_operand_implementations(r->table, d, &impls);
        for (ptrdiff_t i = 0; i < arrlen(impls); i++) uses(r->g, r->node, node_of(r->g, OF_FUNCTION, impls[i]));
        arrfree(impls);
        /* A library may have implementors of its own. */
        if (d->span.filename && iron_borrow_is_library_stub(d->span.filename)) uses(r->g, r->node, NODE_ANY);
        return;
    }
    uses(r->g, r->node, node_of(r->g, OF_FUNCTION, d));
}

static bool read_visit(Iron_Visitor *v, Iron_Node *n) {
    Read *r = v->ctx;
    Iron_SharedCode *g = r->g;
    const Iron_Node *parent = arrlen(r->parents) ? arrlast(r->parents) : NULL;
    const bool init = g->nodes[r->node].of == OF_INIT;
    const bool value = g->nodes[r->node].of == OF_VALUE;
    if (n->kind == IRON_NODE_LAMBDA && init && !r->kept && !may_run(r, n)) hmput(r->held, n, 1);
    if (n->kind == IRON_NODE_LAMBDA && init && hmgeti(r->held, (const Iron_Node *)n) >= 0) r->kept++;
    const bool runs = init ? !r->kept : true;
    /* The value of a global is the lambdas in it and the functions it
     * names; the rest of its initializer ran long before. */
    const bool calls = runs && !(value && !arrlen(r->closures));
    if (runs) {
        if (calls && n->kind == IRON_NODE_SPAWN) {
            g->nodes[r->node].starts = true;
            const Iron_Node *body = arrlen(r->closures) ? arrlast(r->closures) : NULL;
            /* In a function the summary says it (`detaches`). */
            if ((init || value) &&
                (!body || !iron_borrow_task_awaited((Iron_Node *)body, n, parent, NULL)))
                g->nodes[r->node].leaves = true;
        } else if (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel) {
            g->nodes[r->node].starts = true;
        } else if (calls && is_call(n)) {
            const Iron_Node *target = iron_borrow_call_target(r->table, n);
            if (is_function(target)) name_function(r, target);
            else if (runs_hidden(callee_of(n)) || runs_field(n)) uses(g, r->node, NODE_ANY);
            if (runs_over_functions(r, n)) uses(g, r->node, NODE_ANY);
        } else if (n->kind == IRON_NODE_IDENT && (value || !put_away(r, parent)) &&
                   (!init || arrlen(r->closures) || may_run(r, n))) {
            const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (is_function(d)) {
                if (callee_of(parent ? parent : n) != n) name_function(r, d);
            } else if (initializer(d) && is_func(sym->type ? sym->type : type_at(n))) {
                uses(g, r->node, d->kind == IRON_NODE_VAL_DECL ? node_of(g, OF_VALUE, d) : NODE_ANY);
            }
        }
        if ((value || !put_away(r, parent)) && (!init || arrlen(r->closures) || may_run(r, n)) && taken_out(r, n))
            uses(g, r->node, NODE_ANY);
    }
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) arrput(r->closures, n);
    arrput(r->parents, n);
    return true;
}

static void read_post(Iron_Visitor *v, Iron_Node *n) {
    Read *r = v->ctx;
    (void)arrpop(r->parents);
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) (void)arrpop(r->closures);
    if (n->kind == IRON_NODE_LAMBDA && hmgeti(r->held, (const Iron_Node *)n) >= 0) r->kept--;
}

typedef struct { bool found; } Find;
static bool lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    Find *f = v->ctx;
    f->found |= n->kind == IRON_NODE_LAMBDA;
    return !f->found;
}

typedef struct { Iron_SharedCode *g; const Iron_Node *parent_callee; } Taken;
static bool taken_visit(Iron_Visitor *v, Iron_Node *n) {
    Taken *t = v->ctx;
    if (n->kind == IRON_NODE_CALL) t->parent_callee = ((const Iron_CallExpr *)n)->callee;
    if (n->kind != IRON_NODE_IDENT || n == t->parent_callee) return true;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    if (sym && is_function(sym->decl_node)) uses(t->g, NODE_ANY, node_of(t->g, OF_FUNCTION, sym->decl_node));
    return true;
}

/* What a function value nothing shows the function of may be. */
static void read_any(Iron_SharedCode *g) {
    g->any_read = true;
    int total = g->program->decl_count + g->program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = g->program->decls[i];
        if (!d || (!is_function(d) && !initializer(d))) continue;
        Find f = { false };
        Iron_Visitor lv = { &f, lambda_visit, NULL };
        iron_ast_walk(d, &lv);
        if (f.found) uses(g, NODE_ANY, node_of(g, is_function(d) ? OF_FUNCTION : OF_VALUE, d));
        Taken t = { g, NULL };
        Iron_Visitor tv = { &t, taken_visit, NULL };
        iron_ast_walk(d, &tv);
    }
}

static void read_node(const Iron_BorrowSummaries *table, Iron_SharedCode *g, int i) {
    const Iron_Node *d = g->nodes[i].decl;
    Iron_Node *code = g->nodes[i].of == OF_FUNCTION ? body_of(d) : initializer(d);
    if (g->nodes[i].of == OF_FUNCTION) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(table, d);
        if (!s || s->detaches || s->incomplete) g->nodes[i].leaves = g->nodes[i].starts = true;
        if (s && (s->runs_unknown || s->unfollowed_call)) uses(g, i, NODE_ANY);
        /* (a stub does not say of a task that it is awaited) */
        if (!code && d->span.filename && iron_borrow_is_library_stub(d->span.filename)) g->nodes[i].starts = true;
    }
    if (!code) return;
    if (g->nodes[i].of == OF_INIT) uses(g, i, NODE_BLOCKS);
    Read r = { .table = table, .g = g, .node = i };
    Iron_Visitor v = { &r, read_visit, read_post };
    iron_ast_walk(code, &v);
    arrfree(r.closures);
    arrfree(r.parents);
    hmfree(r.held);
}

static void spread(Iron_SharedCode *g, bool leaves) {
    int *queue = NULL;
    for (int i = 0; i < (int)arrlen(g->nodes); i++)
        if (leaves ? g->nodes[i].leaves : g->nodes[i].starts) arrput(queue, i);
    while (arrlen(queue)) {
        int n = arrpop(queue);
        for (ptrdiff_t k = 0; k < arrlen(g->nodes[n].users); k++) {
            CodeNode *u = &g->nodes[g->nodes[n].users[k]];
            bool *flag = leaves ? &u->leaves : &u->starts;
            if (*flag) continue;
            *flag = true;
            arrput(queue, g->nodes[n].users[k]);
        }
    }
    arrfree(queue);
}

static Iron_SharedCode *graph_of(Iron_Program *program, const Iron_BorrowSummaries *table) {
    Iron_SharedCode *g = calloc(1, sizeof(*g));
    if (!g) iron_oom_abort("borrow shared code");
    g->program = program;
    CodeNode none = { .of = OF_NONE };
    for (int i = 0; i < NODE_FIRST; i++) arrput(g->nodes, none);
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (initializer(d)) (void)node_of(g, OF_INIT, d);
        if (d && d->kind == IRON_NODE_METHOD_DECL &&
            (((const Iron_MethodDecl *)d)->is_drop || ((const Iron_MethodDecl *)d)->is_copy))
            uses(g, NODE_BLOCKS, node_of(g, OF_FUNCTION, d));
    }
    while (arrlen(g->todo)) {
        read_node(table, g, arrpop(g->todo));
        if (!arrlen(g->todo) && !g->any_read && arrlen(g->nodes[NODE_ANY].users)) read_any(g);
    }
    spread(g, true);
    spread(g, false);
    bool leaves = false;
    for (ptrdiff_t i = 0; i < hmlen(g->of[OF_INIT]); i++) leaves |= g->nodes[g->of[OF_INIT][i].value].leaves;
    if (leaves) (void)iron_global_init_order(program, NULL, NULL, &g->order);
    return g;
}

/* ── The walk ────────────────────────────────────────────────────────────── */

typedef struct {
    const Iron_BorrowSummaries *table;
    Iron_SharedCode *g;
    Iron_BorrowCodeSeen see;
    void *ctx;
    const char *writer;
    bool all;                /* a task may be running */
    int inside;              /* lambdas and tasks around the node that may run beside a task */
    NodeIndex *during_call;  /* lambdas that are over when their call is */
} Walk;

static bool all_visit(Iron_Visitor *v, Iron_Node *n) {
    Walk *k = v->ctx;
    k->see(k->ctx, n, k->writer);
    return true;
}

static bool task_visit(Iron_Visitor *v, Iron_Node *n) {
    Find *f = v->ctx;
    f->found |= n->kind == IRON_NODE_SPAWN || (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
    return !f->found;
}

/* `target` starts a task, or nothing says that it does not. An interface
 * method does when one of its implementations does. */
static bool may_start(const Walk *k, const Iron_Node *target) {
    if (iron_borrow_operand_is_signature(target)) {
        const Iron_Node **impls = NULL;
        iron_borrow_operand_implementations(k->table, target, &impls);
        bool may = !arrlen(impls) || (target->span.filename && iron_borrow_is_library_stub(target->span.filename));
        for (ptrdiff_t i = 0; i < arrlen(impls) && !may; i++) may = may_start(k, impls[i]);
        arrfree(impls);
        return may;
    }
    ptrdiff_t at = is_read(target) ? hmgeti(k->g->of[OF_FUNCTION], target) : -1;
    return at < 0 || k->g->nodes[k->g->of[OF_FUNCTION][at].value].starts;
}

static bool over_with_call(const Walk *k, const Iron_Node *call, const Iron_Node *target, const Iron_Node *lambda) {
    Find f = { false };
    Iron_Visitor v = { &f, task_visit, NULL };
    iron_ast_walk(((const Iron_LambdaExpr *)lambda)->body, &v);
    if (f.found) return false;
    if (callee_of(call) == lambda) return true;
    /* The methods of a list that run a function. (What it gives may go to
     * the result, and so their summary says of the function.) */
    if (call->kind == IRON_NODE_METHOD_CALL && (!target || iron_borrow_decl_is_foreign(target))) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        const Iron_Type *t = mc->object ? type_at(mc->object) : NULL;
        static const char *const run[] = { "map", "filter", "reduce", "forEach" };
        for (size_t i = 0; t && t->kind == IRON_TYPE_ARRAY && mc->method && i < sizeof(run) / sizeof(run[0]); i++)
            if (strcmp(mc->method, run[i]) == 0) return true;
    }
    const Iron_BorrowParamSummary *p = param_given(k->table, call, target, lambda);
    return p && p->calls && !p->to_result && !p->to_param && !p->escapes && !may_start(k, target);
}

static bool init_visit(Iron_Visitor *v, Iron_Node *n) {
    Walk *k = v->ctx;
    if (k->inside || k->all) k->see(k->ctx, n, k->writer);
    if (n->kind == IRON_NODE_SPAWN || (n->kind == IRON_NODE_LAMBDA && hmgeti(k->during_call, (const Iron_Node *)n) < 0))
        k->inside++;
    if (!is_call(n) || k->inside || k->all) return true;
    const Iron_Node *target = iron_borrow_call_target(k->table, n);
    Iron_Node *const *args = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->args
                             : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->args
                                                                : ((const Iron_ConstructExpr *)n)->args;
    int argc = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->arg_count
               : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->arg_count
                                                  : ((const Iron_ConstructExpr *)n)->arg_count;
    for (int i = -1; i < argc; i++) {
        const Iron_Node *a = i < 0 ? callee_of(n) : args[i];
        if (a && a->kind == IRON_NODE_LAMBDA && over_with_call(k, n, target, a)) hmput(k->during_call, a, 1);
    }
    return true;
}

static void init_post(Iron_Visitor *v, Iron_Node *n) {
    Walk *k = v->ctx;
    if (n->kind == IRON_NODE_SPAWN || (n->kind == IRON_NODE_LAMBDA && hmgeti(k->during_call, (const Iron_Node *)n) < 0))
        k->inside--;
}

static void init_code(Walk *k, const Iron_Node *d, bool *running) {
    ptrdiff_t at = hmgeti(k->g->of[OF_INIT], d);
    if (at >= 0 && k->g->nodes[k->g->of[OF_INIT][at].value].leaves) *running = true;
    k->all = *running;
    k->writer = writer_name(d);
    Iron_Visitor v = { k, init_visit, init_post };
    iron_ast_walk(initializer(d), &v);
}

void iron_borrow_each_shared_code(Iron_Program *program, const Iron_BorrowSummaries *summaries,
                                  Iron_BorrowCodeSeen see, void *ctx) {
    if (!program) return;
    Iron_SharedCode **kept = iron_borrow_summaries_shared_code(summaries);
    Iron_SharedCode *g = kept && *kept && (*kept)->program == program ? *kept : graph_of(program, summaries);
    Walk k = { .table = summaries, .g = g, .see = see, .ctx = ctx };
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = program->decls[i];
        bool running = false;
        if (is_function(d)) {
            k.writer = writer_name(d);
            Iron_Visitor v = { &k, all_visit, NULL };
            iron_ast_walk(d, &v);
        } else if (initializer(d) && (!g->order || i >= program->decl_count)) {
            init_code(&k, d, &running);
        }
    }
    bool running = false;
    for (ptrdiff_t i = 0; i < arrlen(g->order); i++)
        if (initializer(g->order[i])) init_code(&k, g->order[i], &running);
    hmfree(k.during_call);
    if (!kept) {
        iron_shared_code_free(g);
    } else if (*kept != g) {
        iron_shared_code_free(*kept);
        *kept = g;
    }
}
