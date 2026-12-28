/* borrow_callorder.c — when a function calls the functions it is given.
 *
 * A lambda written as an argument runs while the callee does. What it ends
 * (an arena it resets, a value it frees) is gone for the rest of the
 * callee, so the caller has to know two things of a parameter that holds a
 * function: whether the body may call it, and which other parameters the
 * body may still use once it returned. Both are read off the body and kept
 * in the summary (`calls`, `then_uses`).
 *
 * A parameter handed on to a callee whose summary says it calls that
 * parameter is called there too (`apply2(f)` that does `apply(f)`), and
 * what that callee uses after calling it, the caller's arguments for it,
 * are used after it. So the facts of a function depend on those of its
 * callees: the driver (borrow_infer.c) runs this over the call graph,
 * callees first, until nothing changes.
 *
 * The flow engine evaluates calls after their arguments and executes
 * registered defers at each exit. A nested task, and a lambda that is not
 * the argument of a callee that calls it, have a separate invocation and
 * do not contribute to this summary. */

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"

#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <string.h>

typedef struct {
    const Iron_Node    *decl;
    Iron_BorrowSummary *s;
    const Iron_BorrowSummaries *table;
    bool                changed;   /* a fact was added in the final pass */
    Iron_Node         **params;
    int                 param_count;
    int                 words;   /* of the state: one bit per summary slot */
} Order;

/* The slot a mention of `ident` is a use of, or -1. */
static int slot_of_ident(const Order *x, const Iron_Node *ident) {
    const Iron_Ident *id = (const Iron_Ident *)ident;
    const Iron_Symbol *sym = id->resolved_sym;
    if (!sym || !sym->decl_node) return -1;
    for (int i = 0; i < x->param_count; i++)
        if (sym->decl_node == x->params[i]) return iron_borrow_summary_slot(x->s, x->decl, i);
    if (sym->decl_node == x->decl && id->name && strcmp(id->name, "self") == 0)
        return iron_borrow_summary_self_slot(x->s);
    return -1;
}

/* The slot of the parameter a function-valued expression is: the
 * parameter named, or a `val` bound to it (`val g = f`; #1763). -1 for
 * anything else. */
static int slot_of_function(const Order *x, const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_IDENT) return -1;
    int slot = slot_of_ident(x, e);
    if (slot >= 0) return slot;
    const Iron_Node *d = iron_borrow_function_value(e);
    if (!d || d->kind != IRON_NODE_PARAM) return -1;
    for (int i = 0; i < x->param_count; i++)
        if (d == x->params[i]) return iron_borrow_summary_slot(x->s, x->decl, i);
    return -1;
}

/* The state is the set of function parameters that may have been called,
 * over every slot: a callback past the 64th still records the uses of the
 * first 64 that follow it. */
static void order_init(Iron_Flow *f, void *state) {
    const Order *x = iron_flow_ctx(f);
    memset(state, 0, sizeof(uint64_t) * (size_t)x->words);
}

static void order_copy(Iron_Flow *f, void *dst, const void *src) {
    const Order *x = iron_flow_ctx(f);
    memcpy(dst, src, sizeof(uint64_t) * (size_t)x->words);
}

static bool order_join(Iron_Flow *f, void *dst, const void *src) {
    const Order *x = iron_flow_ctx(f);
    uint64_t *d = dst;
    const uint64_t *s = src;
    bool changed = false;
    for (int i = 0; i < x->words; i++) {
        uint64_t next = d[i] | s[i];
        if (next != d[i]) { d[i] = next; changed = true; }
    }
    return changed;
}

static bool any_called(const Order *x, const uint64_t *called) {
    for (int i = 0; i < x->words; i++)
        if (called[i]) return true;
    return false;
}

static void set_calls(Order *x, Iron_Flow *f, uint64_t *called, int slot) {
    called[slot / 64] |= (uint64_t)1 << (slot % 64);
    if (iron_flow_final(f) && !x->s->params[slot].calls) {
        x->s->params[slot].calls = true;
        x->changed = true;
    }
}

static void add_then_uses(Order *x, int slot, uint64_t used) {
    if ((x->s->params[slot].then_uses | used) == x->s->params[slot].then_uses) return;
    x->s->params[slot].then_uses |= used;
    x->changed = true;
}

/* The declaration a call runs, whose summary says what it does with the
 * functions it is given: a function, a method, the function a `val` is
 * bound to, or the `init` of the type the call constructs, which runs what
 * it is given as a function does (#2372). `first` is the index in its
 * params[] of the parameter the first argument is given for. */
static const Iron_Node *runner_of(const Iron_BorrowSummaries *table, const Iron_Node *n,
                                  Iron_Node ***args, int *argc, int *first) {
    *first = 0;
    if (n->kind == IRON_NODE_CALL) {
        *args = ((const Iron_CallExpr *)n)->args;
        *argc = ((const Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        *args = ((const Iron_MethodCallExpr *)n)->args;
        *argc = ((const Iron_MethodCallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        *args = ((const Iron_ConstructExpr *)n)->args;
        *argc = ((const Iron_ConstructExpr *)n)->arg_count;
    } else {
        return NULL;
    }
    const Iron_Node *decl = iron_borrow_callee_of(table, n);
    if (!decl && n->kind != IRON_NODE_CONSTRUCT) decl = iron_borrow_bound_callee(n);
    if (!decl && n->kind != IRON_NODE_METHOD_CALL) {
        decl = iron_borrow_call_target(table, n);
        if (!decl || decl->kind != IRON_NODE_METHOD_DECL) return NULL;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        *first = iron_method_recv_count(md);
        return md->param_count - *first == *argc ? decl : NULL;
    }
    if (!decl) return NULL;
    if (n->kind == IRON_NODE_METHOD_CALL && decl->kind == IRON_NODE_METHOD_DECL) {
        *first = ((const Iron_MethodDecl *)decl)->param_count - *argc;
        if (*first < 0) return NULL;
    }
    return decl;
}

/* A call that hands one of the function's parameters on to a callee that
 * calls it: the parameter is called during this call, and what the callee
 * uses after calling it is used after it, through the arguments the
 * callee is given for those slots. */
static void relay(Order *x, Iron_Flow *f, uint64_t *called, const Iron_Node *n) {
    Iron_Node **args;
    int argc, first;
    const Iron_Node *decl = runner_of(x->table, n, &args, &argc, &first);
    const Iron_BorrowSummary *cs = decl ? iron_borrow_summary_of(x->table, decl) : NULL;
    if (!cs) return;
    for (int i = 0; i < argc; i++) {
        const Iron_Node *a = args[i];
        int mine = slot_of_function(x, a);
        if (mine < 0 || mine >= x->s->param_count) continue;
        const Iron_BorrowParamSummary *p =
            iron_borrow_summary_param(cs, iron_borrow_summary_slot(cs, decl, first + i));
        if (!p->calls) continue;
        set_calls(x, f, called, mine);
        if (!iron_flow_final(f)) continue;
        for (int j = 0; j < argc; j++) {
            int theirs = iron_borrow_summary_slot(cs, decl, first + j);
            if (j == i || theirs < 0 || theirs >= IRON_BORROW_SUMMARY_MAX_SLOTS ||
                !((p->then_uses >> theirs) & 1u))
                continue;
            const Iron_Node *b = args[j];
            int used = b && b->kind == IRON_NODE_IDENT ? slot_of_ident(x, b) : -1;
            if (used >= 0 && used < IRON_BORROW_SUMMARY_MAX_SLOTS && used != mine)
                add_then_uses(x, mine, (uint64_t)1 << used);
        }
    }
}

/* A lambda written as the argument of a callee that calls it runs while
 * this function does, so what it calls of the function's parameters is
 * called during this function too: `brun(func() { f(x) })` calls `f`
 * (#1725). The same holds for a lambda written inside such a lambda and
 * handed to a callee that calls it. A lambda that is stored, returned or
 * given to a callee that does not call it, and a task, run at another
 * time and are not read. What such a lambda mentions of the parameters
 * may be used after the call inside it returned. */
typedef struct {
    Order *x;
    Iron_Flow *f;
    uint64_t *called;
    uint64_t in_lambda;   /* slots called inside the lambdas */
    uint64_t mentioned;   /* slots mentioned inside them */
    const Iron_Node **run;   /* lambdas known to run during the function */
    const Iron_Node **bound; /* those bound to a `val`, read where they run: once each */
} LambdaCalls;

static bool lambda_calls_visit(Iron_Visitor *v, Iron_Node *n);

/* A lambda bound to a `val` runs where the name is called and where the
 * name is given to a callee that calls it (`val g = func(it: Int) { f(it)
 * }`, then `g(it)`): its body is read there (#1763). What a lambda calls
 * and mentions is the same wherever it runs, so each is read once for a
 * call of the function, which also keeps one from being entered from
 * inside itself. */
static void bound_lambda_run(LambdaCalls *k, const Iron_Node *lambda) {
    if (!lambda || !((const Iron_LambdaExpr *)lambda)->body) return;
    for (int i = 0; i < (int)arrlen(k->bound); i++)
        if (k->bound[i] == lambda) return;
    arrput(k->bound, lambda);
    Iron_Visitor v = { k, lambda_calls_visit, NULL };
    iron_ast_walk(((const Iron_LambdaExpr *)lambda)->body, &v);
}

/* The lambdas bound to a `val` that the call `n` runs. */
static void bound_lambdas_at(LambdaCalls *k, const Iron_Node *n) {
    if (n->kind == IRON_NODE_CALL && !((const Iron_CallExpr *)n)->desugared)
        bound_lambda_run(k, iron_borrow_called_lambda(((const Iron_CallExpr *)n)->callee));
    Iron_Node **args;
    int argc, first;
    const Iron_Node *decl = runner_of(k->x->table, n, &args, &argc, &first);
    const Iron_BorrowSummary *cs = decl ? iron_borrow_summary_of(k->x->table, decl) : NULL;
    if (!cs) return;
    for (int i = 0; i < argc; i++) {
        const Iron_Node *l = iron_borrow_bound_lambda(args[i]);
        if (l && iron_borrow_summary_param(cs, iron_borrow_summary_slot(cs, decl, first + i))->calls)
            bound_lambda_run(k, l);
    }
}

static void lambdas_run_at(LambdaCalls *k, const Iron_Node *n) {
    Iron_Node **args;
    int argc, first;
    const Iron_Node *decl = runner_of(k->x->table, n, &args, &argc, &first);
    const Iron_BorrowSummary *cs = decl ? iron_borrow_summary_of(k->x->table, decl) : NULL;
    if (!cs) return;
    for (int i = 0; i < argc; i++)
        if (args[i] && args[i]->kind == IRON_NODE_LAMBDA &&
            iron_borrow_summary_param(cs, iron_borrow_summary_slot(cs, decl, first + i))->calls)
            arrput(k->run, args[i]);
}

static void lambda_called(LambdaCalls *k, int slot) {
    if (slot < 0 || slot >= k->x->s->param_count) return;
    set_calls(k->x, k->f, k->called, slot);
    if (slot < IRON_BORROW_SUMMARY_MAX_SLOTS) k->in_lambda |= (uint64_t)1 << slot;
}

static bool lambda_calls_visit(Iron_Visitor *v, Iron_Node *n) {
    LambdaCalls *k = v->ctx;
    if (n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind == IRON_NODE_LAMBDA) {
        for (int i = 0; i < (int)arrlen(k->run); i++)
            if (k->run[i] == n) return true;
        return false;
    }
    if (n->kind == IRON_NODE_IDENT) {
        int slot = slot_of_ident(k->x, n);
        if (slot >= 0 && slot < IRON_BORROW_SUMMARY_MAX_SLOTS) k->mentioned |= (uint64_t)1 << slot;
        return true;
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return true;
    lambdas_run_at(k, n);
    bound_lambdas_at(k, n);
    if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *callee = ((const Iron_CallExpr *)n)->callee;
        if (callee && callee->kind == IRON_NODE_IDENT) lambda_called(k, slot_of_function(k->x, callee));
    }
    /* Handed on to a callee that calls it. */
    Iron_Node **args;
    int argc, first;
    const Iron_Node *decl = runner_of(k->x->table, n, &args, &argc, &first);
    const Iron_BorrowSummary *cs = decl ? iron_borrow_summary_of(k->x->table, decl) : NULL;
    if (!cs) return true;
    for (int i = 0; i < argc; i++) {
        const Iron_Node *a = args[i];
        if (a && a->kind == IRON_NODE_IDENT &&
            iron_borrow_summary_param(cs, iron_borrow_summary_slot(cs, decl, first + i))->calls)
            lambda_called(k, slot_of_function(k->x, a));
    }
    return true;
}

static void lambdas_of_call(Order *x, Iron_Flow *f, uint64_t *called, const Iron_Node *n) {
    LambdaCalls k = { .x = x, .f = f, .called = called };
    lambdas_run_at(&k, n);
    int top = (int)arrlen(k.run);
    Iron_Visitor v = { &k, lambda_calls_visit, NULL };
    for (int i = 0; i < top; i++) iron_ast_walk((Iron_Node *)k.run[i], &v);
    bound_lambdas_at(&k, n);
    arrfree(k.run);
    arrfree(k.bound);
    if (!iron_flow_final(f)) return;
    /* What the lambdas mention is used after a function called inside
     * them, and after one the function called before this call. */
    for (int i = 0; i < x->s->param_count && i < IRON_BORROW_SUMMARY_MAX_SLOTS; i++)
        if (((k.in_lambda >> i) & 1u) || ((called[i / 64] >> (i % 64)) & 1u))
            add_then_uses(x, i, k.mentioned & ~((uint64_t)1 << i));
}

static void order_event(Iron_Flow *f, void *state, Iron_Node *n) {
    Order *x = iron_flow_ctx(f);
    uint64_t *called = state;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
        n->kind == IRON_NODE_CONSTRUCT) {
        relay(x, f, called, n);
        lambdas_of_call(x, f, called, n);
        if (n->kind != IRON_NODE_CALL) goto uses;
        const Iron_Node *callee = ((const Iron_CallExpr *)n)->callee;
        int slot = slot_of_function(x, callee);
        if (slot >= 0 && slot < x->s->param_count) set_calls(x, f, called, slot);
        return;
    }
uses:
    if (!iron_flow_final(f) || !any_called(x, called)) return;
    const Iron_Node *use = n->kind == IRON_NODE_ASSIGN ? ((const Iron_AssignStmt *)n)->target : n;
    if (!use || use->kind != IRON_NODE_IDENT) return;
    /* A `val` bound to a function parameter is a use of that parameter. */
    int slot = slot_of_function(x, use);
    if (slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS) return;
    uint64_t used = (uint64_t)1 << slot;
    for (int i = 0; i < x->s->param_count; i++)
        if (i != slot && (called[i / 64] >> (i % 64) & 1u)) add_then_uses(x, i, used);
}

static bool constructs_local(const Iron_Node *init) {
    if (!init) return false;
    if (init->kind == IRON_NODE_CONSTRUCT || init->kind == IRON_NODE_INT_LIT) return true;
    if (init->kind != IRON_NODE_CALL) return false;
    const Iron_Node *callee = ((const Iron_CallExpr *)init)->callee;
    if (!callee || callee->kind != IRON_NODE_IDENT) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)callee)->resolved_sym;
    return sym && sym->sym_kind == IRON_SYM_TYPE;
}

/* A straight-line call with a loan ending here. Stop at a branch: which
 * actual callback a caller supplies may depend on that same condition.
 * Do not infer this must fact for a cell or an alias to heap storage. */
static void local_callback_args(const Order *x, const Iron_Block *body) {
    for (int i = 0; i < body->stmt_count; i++) {
        const Iron_Node *st = body->stmts[i];
        if (st->kind == IRON_NODE_VAL_DECL || st->kind == IRON_NODE_VAR_DECL) continue;
        if (st->kind == IRON_NODE_RETURN) st = ((const Iron_ReturnStmt *)st)->value;
        if (!st || st->kind != IRON_NODE_CALL) break;
        const Iron_CallExpr *call = (const Iron_CallExpr *)st;
        if (!call->callee || call->callee->kind != IRON_NODE_IDENT) break;
        int slot = slot_of_ident(x, call->callee);
        const Iron_Node *binding = iron_flow_ident_binding(call->callee).decl;
        if (slot < 0 || slot >= x->s->param_count || !binding || binding->kind != IRON_NODE_PARAM ||
            ((const Iron_Param *)binding)->is_var) break;
        const Iron_Type *fn = ((const Iron_Ident *)call->callee)->resolved_type;
        if (!fn || fn->kind != IRON_TYPE_FUNC) break;
        for (int j = 0; j < call->arg_count && j < fn->func.param_count &&
                        j < IRON_BORROW_SUMMARY_MAX_SLOTS; j++) {
            const Iron_Type *pt = fn->func.param_types[j];
            if (!pt || pt->kind != IRON_TYPE_PTR) continue;
            const Iron_Node *v = call->args[j];
            if (v->kind != IRON_NODE_UNARY || ((const Iron_UnaryExpr *)v)->op != IRON_OP_IMPLICIT_ADDRESS)
                continue;
            v = ((const Iron_UnaryExpr *)v)->operand;
            if (v->kind == IRON_NODE_INDEX) {
                const Iron_Node *obj = ((const Iron_IndexExpr *)v)->object;
                const Iron_Type *t = obj ? ((const Iron_ExprNode *)obj)->resolved_type : NULL;
                if (t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0)
                    x->s->params[slot].short_args |= UINT64_C(1) << j;
            } else {
                const Iron_Node *binding = iron_flow_ident_binding(v).decl;
                /* A value declared here, initialized in its own storage. */
                for (int k = 0; k < i; k++) {
                    if (body->stmts[k] != binding || binding->kind != IRON_NODE_VAL_DECL) continue;
                    const Iron_Node *init = ((const Iron_ValDecl *)binding)->init;
                    if (constructs_local(init))
                        x->s->params[slot].short_args |= UINT64_C(1) << j;
                }
            }
        }
        break;
    }
}

bool iron_borrow_call_order_infer(const Iron_Node *decl, Iron_BorrowSummary *s,
                                  const Iron_BorrowSummaries *table) {
    if (!decl || !s || s->declared) return false;
    Order x;
    memset(&x, 0, sizeof(x));
    x.decl = decl;
    x.s = s;
    x.table = table;
    Iron_Node *body;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        x.params = ((const Iron_FuncDecl *)decl)->params;
        x.param_count = ((const Iron_FuncDecl *)decl)->param_count;
        body = ((const Iron_FuncDecl *)decl)->body;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        x.params = ((const Iron_MethodDecl *)decl)->params;
        x.param_count = ((const Iron_MethodDecl *)decl)->param_count;
        body = ((const Iron_MethodDecl *)decl)->body;
    } else {
        return false;
    }
    bool any = false;
    for (int i = 0; i < x.param_count && !any; i++) {
        const Iron_Param *p = (const Iron_Param *)x.params[i];
        const Iron_Type *t = (p && p->kind == IRON_NODE_PARAM) ? p->resolved_type : NULL;
        if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        any = t && t->kind == IRON_TYPE_FUNC;
    }
    if (!any || !body || s->param_count <= 0) return false;
    if (body->kind == IRON_NODE_BLOCK) local_callback_args(&x, (const Iron_Block *)body);
    x.words = (s->param_count + 63) / 64;
    Iron_FlowClient client = { &x, sizeof(uint64_t) * (size_t)x.words, order_init, order_copy, order_join,
                               NULL, order_event, order_event, NULL, NULL, NULL, NULL, NULL };
    Iron_Arena scratch = iron_arena_create(32768);
    (void)iron_flow_run(&client, (Iron_Node *)decl, &scratch, NULL);
    iron_arena_free(&scratch);
    return x.changed;
}

/* Only a forwarding body proves that the field is still the entry value
 * when called and that parameter i reaches callback argument i. */
const char *iron_borrow_forwarded_field(const Iron_Node *decl, const Iron_BorrowSummaries *table) {
    if (decl->kind != IRON_NODE_METHOD_DECL) return NULL;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
    const Iron_Block *body = (const Iron_Block *)md->body;
    if (md->is_static || !body || body->kind != IRON_NODE_BLOCK || body->stmt_count != 1)
        return NULL;
    const Iron_Node *e = body->stmts[0];
    if (e->kind == IRON_NODE_RETURN) e = ((const Iron_ReturnStmt *)e)->value;
    if (!e || e->kind != IRON_NODE_METHOD_CALL || iron_borrow_callee_of(table, e)) return NULL;
    const Iron_MethodCallExpr *call = (const Iron_MethodCallExpr *)e;
    int recv = iron_method_recv_count(md);
    if (!call->object || call->object->kind != IRON_NODE_IDENT ||
        strcmp(((const Iron_Ident *)call->object)->name, "self") ||
        call->arg_count != md->param_count - recv) return NULL;
    for (int i = 0; i < call->arg_count; i++)
        if (iron_flow_ident_binding(call->args[i]).decl != md->params[i + recv]) return NULL;
    const Iron_Type *t = ((const Iron_Ident *)call->object)->resolved_type;
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    for (int i = 0; od && i < od->field_count; i++) {
        const Iron_Field *field = (const Iron_Field *)od->fields[i];
        if (field && field->resolved_type && field->resolved_type->kind == IRON_TYPE_FUNC &&
            strcmp(field->name, call->method) == 0) return field->name;
    }
    return NULL;
}

/* Resolve a runner only when every use of its local receiver is known.
 * The flow state is the one lambda definitely in the requested field.
 * Different values at a join lose identity. A repeated declaration (a
 * loop) starts empty. A deferred runner can be reached at several exits. */
typedef struct { const Iron_Node *key; Iron_Node *value; } KeptStore;
typedef struct { const Iron_Node *key; char value; } KeptUse;
typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node *local, *run;
    const char *field;
    KeptStore *stores;
    KeptUse *allowed;
    Iron_Node *result;
    Iron_Node *seed;   /* the lambda the initializer stores in the field, or NULL */
    bool saw_local, escaped, observed;
    int nested;
} Keeper;

/* The function-typed field `h.f(...)` calls, when `h` is an object that has
 * such a field and no method of that name. */
const char *iron_borrow_field_call(const Iron_BorrowSummaries *table, const Iron_Node *call) {
    if (!call || call->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    if (!mc->object || !mc->method) return NULL;
    const Iron_Type *t = ((const Iron_ExprNode *)mc->object)->resolved_type;
    /* (Also behind a handle: `k.f(...)` with `k` a `shared` object.) */
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!od || !od->name || iron_borrow_method_decl(table, od->name, mc->method)) return NULL;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *field = (const Iron_Field *)od->fields[i];
        if (field && field->kind == IRON_NODE_FIELD && field->name && field->resolved_type &&
            field->resolved_type->kind == IRON_TYPE_FUNC && strcmp(field->name, mc->method) == 0)
            return field->name;
    }
    return NULL;
}

static bool keeper_visit(Iron_Visitor *v, Iron_Node *n) {
    Keeper *k = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) k->nested++;
    if (n == k->local) k->saw_local = true;
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == k->local &&
        (k->nested || hmgeti(k->allowed, (const Iron_Node *)n) < 0)) k->escaped = true;
    /* `h.f = v`: the field is given `v`, a lambda written there or
     * something not known. Another field is not the one followed. */
    if (n->kind == IRON_NODE_ASSIGN && !k->nested) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
        const Iron_FieldAccess *fa = a->target && a->target->kind == IRON_NODE_FIELD_ACCESS
                                         ? (const Iron_FieldAccess *)a->target : NULL;
        if (fa && fa->object && fa->object->kind == IRON_NODE_IDENT && fa->field &&
            !fa->reflected_field && iron_flow_ident_binding(fa->object).decl == k->local) {
            if (strcmp(fa->field, k->field) == 0)
                hmput(k->stores, n, a->op == IRON_TOK_ASSIGN && a->value &&
                                        a->value->kind == IRON_NODE_LAMBDA ? a->value : NULL);
            hmput(k->allowed, (const Iron_Node *)fa->object, 1);
        }
        return true;
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return true;
    const Iron_MethodCallExpr *call = (const Iron_MethodCallExpr *)n;
    if (iron_flow_ident_binding(call->object).decl != k->local) return true;
    /* `h.g(...)` on a function-typed field runs what it holds and changes
     * no field of `h` itself (what that closure does to `h` is a use of
     * `h` inside a lambda, which is an escape). */
    if (iron_borrow_field_call(k->table, n)) {
        hmput(k->allowed, (const Iron_Node *)call->object, 1);
        return true;
    }
    const Iron_Node *decl = iron_borrow_callee_of(k->table, n);
    const Iron_BorrowSummary *s = iron_borrow_summary_of(k->table, decl);
    if (!s || !s->has_self) return true;
    const char *stored = iron_borrow_direct_store_field(decl);
    if (stored && call->arg_count == 1 && (iron_borrow_summary_param(s, 1)->to_param & 1u)) {
        if (strcmp(stored, k->field) == 0) {
            Iron_Node *arg = call->args[0];
            hmput(k->stores, (const Iron_Node *)n, arg->kind == IRON_NODE_LAMBDA ? arg : NULL);
        }
    } else if (!s->calls_field) return true;
    hmput(k->allowed, (const Iron_Node *)call->object, 1);
    return true;
}

static void keeper_leave(Iron_Visitor *v, Iron_Node *n) {
    Keeper *k = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) k->nested--;
}
static void keeper_init(Iron_Flow *f, void *state) {
    (void)f;
    *(Iron_Node **)state = NULL;
}
static void keeper_copy(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    memcpy(dst, src, sizeof(Iron_Node *));
}
static bool keeper_join(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    Iron_Node **value = dst;
    if (!*value || *value == *(Iron_Node *const *)src) return false;
    *value = NULL;
    return true;
}
static void keeper_declare(Iron_Flow *f, void *state, Iron_FlowBinding b, const Iron_Node *init) {
    (void)init;
    Keeper *k = iron_flow_ctx(f);
    if (b.decl == k->local) *(Iron_Node **)state = k->seed;
}
static void keeper_event(Iron_Flow *f, void *state, Iron_Node *n) {
    Keeper *k = iron_flow_ctx(f);
    if (n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_ASSIGN) return;
    Iron_Node **value = state;
    ptrdiff_t at = hmgeti(k->stores, (const Iron_Node *)n);
    if (at >= 0) *value = k->stores[at].value;
    if (n == k->run && iron_flow_final(f)) {
        if (!k->observed || k->result != *value) k->result = k->observed ? NULL : *value;
        k->observed = true;
    }
}

/* The lambda the initializer `init` of a local stores in its field
 * `field`: an argument written as a lambda, given to an `init` whose body
 * is `self.field = p` for that parameter, or to a positional construction
 * at the field's place. NULL when not known. */
static Iron_Node *seeded_lambda(const Iron_Node *init, const Iron_Node *ctor, const Iron_Type *t,
                                const char *field) {
    Iron_Node **args = init->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)init)->args
                                                     : ((const Iron_ConstructExpr *)init)->args;
    int argc = init->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)init)->arg_count
                                             : ((const Iron_ConstructExpr *)init)->arg_count;
    int at = -1;
    if (ctor) {
        const char *stored = iron_borrow_direct_store_field(ctor);
        if (!stored || strcmp(stored, field) != 0) return NULL;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)ctor;
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)((const Iron_Block *)md->body)->stmts[0];
        const Iron_Node *param = iron_flow_ident_binding(a->value).decl;
        int recv = iron_method_recv_count(md);
        if (md->param_count - recv != argc) return NULL;
        for (int i = recv; i < md->param_count; i++)
            if (md->params[i] == param) at = i - recv;
    } else {
        /* Positional: a construction, or a call that names the type. */
        if (init->kind == IRON_NODE_CALL) {
            const Iron_Node *callee = ((const Iron_CallExpr *)init)->callee;
            const Iron_Symbol *sym = callee && callee->kind == IRON_NODE_IDENT
                                         ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
            if (!sym || sym->sym_kind != IRON_SYM_TYPE) return NULL;
        }
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od || od->field_count != argc) return NULL;
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Field *fd = (const Iron_Field *)od->fields[i];
            if (fd && fd->kind == IRON_NODE_FIELD && fd->name && strcmp(fd->name, field) == 0) at = i;
        }
    }
    return at >= 0 && at < argc && args[at] && args[at]->kind == IRON_NODE_LAMBDA ? args[at] : NULL;
}

static Iron_Node *kept_lambda(Iron_Node *root, Iron_Node *call, const Iron_BorrowSummaries *table,
                              const char *field) {
    if (!field || call->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_Node *recv = ((const Iron_MethodCallExpr *)call)->object;
    const Iron_Node *d = iron_flow_ident_binding(recv).decl;
    if (!d || (d->kind != IRON_NODE_VAR_DECL && d->kind != IRON_NODE_VAL_DECL)) return NULL;
    const Iron_Type *t = ((const Iron_Ident *)recv)->resolved_type;
    const Iron_Node *init = d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init
                                                          : ((const Iron_ValDecl *)d)->init;
    if (!t || t->kind != IRON_TYPE_OBJECT || !init ||
        (init->kind != IRON_NODE_CALL && init->kind != IRON_NODE_CONSTRUCT)) return NULL;
    const Iron_Node *ctor = iron_borrow_call_target(table, init);
    if (ctor) {
        if (ctor->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)ctor)->is_init)
            return NULL;
        const Iron_BorrowSummary *s = iron_borrow_summary_of(table, ctor);
        const Iron_BorrowParamSummary *self = iron_borrow_summary_param(s, 0);
        if (!s || s->incomplete || self->escapes || self->to_param) return NULL;
    }
    Keeper k = { .table = table, .local = d, .run = call, .field = field,
                 .seed = seeded_lambda(init, ctor, t, field) };
    Iron_Visitor v = { &k, keeper_visit, keeper_leave };
    iron_ast_walk(root, &v);
    if (k.saw_local && !k.escaped && (hmlen(k.stores) || k.seed)) {
        Iron_FlowClient client = { .ctx = &k, .state_size = sizeof(Iron_Node *), .init = keeper_init,
            .copy = keeper_copy, .join = keeper_join, .declare = keeper_declare, .expr = keeper_event,
            .stmt = keeper_event };
        Iron_Arena scratch = iron_arena_create(16384);
        if (!iron_flow_run(&client, root, &scratch, NULL)) k.result = NULL;
        iron_arena_free(&scratch);
    }
    hmfree(k.allowed);
    hmfree(k.stores);
    return k.result;
}

Iron_Node *iron_borrow_kept_lambda(Iron_Node *root, Iron_Node *call, const Iron_BorrowSummaries *table,
                                   const Iron_BorrowSummary *runner) {
    if (!runner || !runner->calls_field) return NULL;
    return kept_lambda(root, call, table, runner->calls_field);
}

Iron_Node *iron_borrow_field_call_lambda(Iron_Node *root, Iron_Node *call,
                                         const Iron_BorrowSummaries *table) {
    return kept_lambda(root, call, table, iron_borrow_field_call(table, call));
}
