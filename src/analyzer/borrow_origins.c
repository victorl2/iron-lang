/* Which of its own parameters a function value of a function may be (#2148).
 *
 * A function tells its callers what it does while a function they give it
 * runs. For that it must see that the function value it runs is the
 * parameter, also after it was put in a `var` or in a value it was built
 * into, or came back from a call. Only what the text shows is followed: a
 * function value read out of storage that anything else could have written
 * stays unknown (`other`), because taking every such value for the
 * parameter refuses callers whose function runs at another time. */
#include "analyzer/borrow_origins.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node            *decl;
    const Iron_Node            *at;
    Iron_FnOrigins             *out;
    const Iron_Node           **seen;   /* stb_ds: what was read already */
} Origins;

static void origins_of(Origins *o, const Iron_Node *e);

static bool holds_function(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_FUNC;
}

static void own_params(const Iron_Node *decl, Iron_Node ***params, int *count, int *recv) {
    *params = NULL;
    *count = *recv = 0;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        *params = ((const Iron_FuncDecl *)decl)->params;
        *count = ((const Iron_FuncDecl *)decl)->param_count;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        *params = ((const Iron_MethodDecl *)decl)->params;
        *count = ((const Iron_MethodDecl *)decl)->param_count;
        *recv = iron_method_recv_count((const Iron_MethodDecl *)decl);
    } else if (decl->kind == IRON_NODE_LAMBDA) {
        *params = ((const Iron_LambdaExpr *)decl)->params;
        *count = ((const Iron_LambdaExpr *)decl)->param_count;
    }
}

static void param_origin(Origins *o, const Iron_Node *d) {
    Iron_Node **params;
    int count, recv;
    own_params(o->decl, &params, &count, &recv);
    for (int i = recv; i < count; i++) {
        if (params[i] != d || !holds_function(((const Iron_Param *)d)->resolved_type)) continue;
        for (int k = 0; k < (int)arrlen(o->out->params); k++)
            if (o->out->params[k] == i) return;
        arrput(o->out->params, i);
        return;
    }
    o->out->other = true;
}

/* -- A `var` -- */

typedef struct {
    const Iron_Node  *binding;
    int               depth;      /* lambdas and tasks around what is read */
    int               declared;   /* the same where the `var` is; -1: not in the function */
    const Iron_Node **values;     /* stb_ds: all it is given */
    const Iron_Node **inside;     /* those given in a lambda or a task */
    bool              lent;       /* given to a `var` parameter, which may assign it */
} VarValues;

static bool var_values_pre(Iron_Visitor *v, Iron_Node *n) {
    VarValues *x = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->depth++;
    if (n == x->binding) {
        x->declared = x->depth;
        if (((const Iron_VarDecl *)n)->init) arrput(x->values, ((const Iron_VarDecl *)n)->init);
    } else if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        if (as->value && iron_flow_ident_binding(as->target).decl == x->binding) {
            arrput(x->values, as->value);
            if (x->depth > x->declared) arrput(x->inside, as->value);
        }
    } else if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->is_var_arg &&
               iron_flow_ident_binding(n).decl == x->binding) {
        x->lent = true;
    }
    return true;
}

static void var_values_post(Iron_Visitor *v, Iron_Node *n) {
    VarValues *x = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->depth--;
}

static void var_origins(Origins *o, const Iron_Node *e, const Iron_Node *d) {
    VarValues x = { d, 0, -1, NULL, NULL, false };
    /* (The lambda that is read as a function is no lambda around it.) */
    if (o->decl->kind == IRON_NODE_LAMBDA) x.depth = -1;
    Iron_Visitor v = { &x, var_values_pre, var_values_post };
    iron_ast_walk((Iron_Node *)o->decl, &v);
    if (x.declared < 0 || x.lent || arrlen(x.values) == 0) o->out->other = true;
    const Iron_Node **reach = NULL;
    bool found = false;
    if (x.declared == 0 && arrlen(x.values) > 1) {
        reach = iron_borrow_reaching_values(o->decl, d, e, &found);
        if (!found && o->at) {
            arrfree(reach);
            reach = iron_borrow_reaching_values(o->decl, d, o->at, &found);
        }
    }
    if (found) {
        for (int i = 0; i < (int)arrlen(reach); i++) origins_of(o, reach[i]);
        for (int i = 0; i < (int)arrlen(x.inside); i++) origins_of(o, x.inside[i]);
    } else {
        /* Read in a lambda or a task: when is not known. */
        for (int i = 0; i < (int)arrlen(x.values); i++) origins_of(o, x.values[i]);
    }
    arrfree(reach);
    arrfree(x.values);
    arrfree(x.inside);
}

/* -- What a value was built with -- */

/* The expression the local `val` that `e` names was given, through others;
 * `e` itself when it names no such `val`. */
static const Iron_Node *built(const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = iron_flow_ident_binding(e).decl;
        if (!d || d->kind != IRON_NODE_VAL_DECL) return e;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count != 0) return e;
        e = vd->init;   /* a `val` names a declaration before it: the chain ends */
    }
    return e;
}

/* The one parameter an `init` of one assignment to `self.field` stores
 * there, as the index of the argument; -1 when that is not all it does. */
typedef struct { const char *field; const Iron_Node *value; int count; } Stored;

static bool stored_visit(Iron_Visitor *v, Iron_Node *n) {
    Stored *s = v->ctx;
    if (n->kind != IRON_NODE_ASSIGN) return true;
    const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
    if (!as->target || as->target->kind != IRON_NODE_FIELD_ACCESS) return true;
    const Iron_FieldAccess *fa = (const Iron_FieldAccess *)as->target;
    if (strcmp(fa->field, s->field) != 0) return true;
    s->count++;
    s->value = as->value;
    return true;
}

static const Iron_Node *field_built(const Iron_BorrowSummaries *table, const Iron_Node *whole,
                                    const char *field) {
    const Iron_Type *t = whole ? ((const Iron_ExprNode *)whole)->resolved_type : NULL;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !field) return NULL;
    Iron_Node **args;
    int argc;
    if (whole->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)whole)->args;
        argc = ((const Iron_ConstructExpr *)whole)->arg_count;
        if (((const Iron_ConstructExpr *)whole)->desugared) return NULL;
    } else if (whole->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)whole)->callee &&
               ((const Iron_CallExpr *)whole)->callee->kind == IRON_NODE_IDENT &&
               !((const Iron_CallExpr *)whole)->desugared) {
        /* `Holder(f)`, not a function that returns one. */
        const Iron_Symbol *sym =
            ((const Iron_Ident *)((const Iron_CallExpr *)whole)->callee)->resolved_sym;
        if (!sym || sym->sym_kind != IRON_SYM_TYPE) return NULL;
        args = ((const Iron_CallExpr *)whole)->args;
        argc = ((const Iron_CallExpr *)whole)->arg_count;
    } else {
        return NULL;
    }
    const Iron_Node *target = iron_borrow_call_target(table, whole);
    if (target) {
        if (target->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)target)->is_init ||
            !((const Iron_MethodDecl *)target)->body)
            return NULL;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)target;
        Stored s = { field, NULL, 0 };
        Iron_Visitor v = { &s, stored_visit, NULL };
        iron_ast_walk(md->body, &v);
        const Iron_Node *d = s.count == 1 ? iron_flow_ident_binding(s.value).decl : NULL;
        int recv = iron_method_recv_count(md);
        for (int i = recv; d && i < md->param_count; i++)
            if (md->params[i] == d && !((const Iron_Param *)d)->is_var && md->param_count - recv == argc)
                return args[i - recv];
        return NULL;
    }
    const Iron_ObjectDecl *od = t->object.decl;
    if (od->field_count != argc) return NULL;
    for (int i = 0; i < argc; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->kind == IRON_NODE_FIELD && f->name && strcmp(f->name, field) == 0) return args[i];
    }
    return NULL;
}

/* The expression a place was filled with, when the text shows it: a field
 * of an object or an element of a list that a local `val` was built with.
 * NULL: not shown. */
static const Iron_Node *place_built(const Iron_BorrowSummaries *table, const Iron_Node *e) {
    e = built(e);
    if (!e) return NULL;
    if (e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        return built(field_built(table, place_built(table, fa->object), fa->field));
    }
    if (e->kind == IRON_NODE_INDEX) {
        const Iron_IndexExpr *ix = (const Iron_IndexExpr *)e;
        const Iron_Node *whole = place_built(table, ix->object);
        if (!whole || whole->kind != IRON_NODE_ARRAY_LIT || !ix->index ||
            ix->index->kind != IRON_NODE_INT_LIT)
            return NULL;
        char *end = NULL;
        const char *text = ((const Iron_IntLit *)ix->index)->value;
        long long at = text ? strtoll(text, &end, 10) : -1;
        const Iron_ArrayLit *al = (const Iron_ArrayLit *)whole;
        if (!end || *end || at < 0 || at >= al->element_count) return NULL;
        return built(al->elements[at]);
    }
    return e;
}

/* The elements a list, or an array, was written with. */
static bool elements_origins(Origins *o, const Iron_Node *list) {
    const Iron_Node *whole = place_built(o->table, list);
    if (!whole || whole->kind != IRON_NODE_ARRAY_LIT || ((const Iron_ArrayLit *)whole)->size) return false;
    const Iron_ArrayLit *al = (const Iron_ArrayLit *)whole;
    for (int i = 0; i < al->element_count; i++) origins_of(o, al->elements[i]);
    return true;
}

/* -- What a call gives back -- */

static void result_origins(Origins *o, const Iron_Node *call) {
    /* What else the callee may give back is its own. */
    o->out->other = true;
    const Iron_Node *callee = iron_borrow_call_target(o->table, call);
    const Iron_BorrowSummary *s = callee ? iron_borrow_summary_of(o->table, callee) : NULL;
    if (!s) return;
    Iron_Node **args = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->args
                                                    : ((const Iron_MethodCallExpr *)call)->args;
    int argc = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->arg_count
                                            : ((const Iron_MethodCallExpr *)call)->arg_count;
    Iron_Node **params;
    int count, recv;
    own_params(callee, &params, &count, &recv);
    if (count - recv != argc) return;
    for (int i = 0; i < argc; i++) {
        const Iron_Param *pm = (const Iron_Param *)params[recv + i];
        if (!args[i] || !pm || pm->kind != IRON_NODE_PARAM || !holds_function(pm->resolved_type)) continue;
        if (iron_borrow_summary_param(s, iron_borrow_summary_slot(s, callee, recv + i))->to_result)
            origins_of(o, args[i]);
    }
}

static void origins_of(Origins *o, const Iron_Node *e) {
    if (!e) { o->out->other = true; return; }
    for (int i = 0; i < (int)arrlen(o->seen); i++)
        if (o->seen[i] == e) return;
    arrput(o->seen, e);
    switch ((int)e->kind) {
        case IRON_NODE_LAMBDA:
            arrput(o->out->lambdas, e);
            return;
        case IRON_NODE_IDENT: {
            const Iron_Node *d = iron_flow_ident_binding(e).decl;
            if (d && d->kind == IRON_NODE_PARAM) { param_origin(o, d); return; }
            if (d && d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global) {
                var_origins(o, e, d);
                return;
            }
            if (d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) {
                const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
                if (vd->binding_count == 0) { origins_of(o, vd->init); return; }
                /* `val (g, n) = (f, 1)` */
                const Iron_Node *whole = place_built(o->table, vd->init);
                const char *name = iron_flow_ident_binding(e).name;
                if (whole && whole->kind == IRON_NODE_ARRAY_LIT && name &&
                    ((const Iron_ArrayLit *)whole)->element_count == vd->binding_count) {
                    for (int i = 0; i < vd->binding_count; i++)
                        if (vd->binding_names[i] && strcmp(vd->binding_names[i], name) == 0) {
                            origins_of(o, ((const Iron_ArrayLit *)whole)->elements[i]);
                            return;
                        }
                }
            }
            if (d && d->kind == IRON_NODE_FOR && elements_origins(o, ((const Iron_ForStmt *)d)->iterable))
                return;
            break;
        }
        case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX: {
            const Iron_Node *from = place_built(o->table, e);
            if (from) { origins_of(o, from); return; }
            /* Which element is not known: each of them. */
            if (e->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)e)->index &&
                ((const Iron_IndexExpr *)e)->index->kind != IRON_NODE_INT_LIT &&
                elements_origins(o, ((const Iron_IndexExpr *)e)->object))
                return;
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            if (mc->moves_binding && mc->arg_count == 0) { origins_of(o, mc->object); return; }
            result_origins(o, e);
            return;
        }
        case IRON_NODE_CALL:
            result_origins(o, e);
            return;
        default:
            break;
    }
    o->out->other = true;
}

void iron_borrow_function_origins(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                  const Iron_Node *e, const Iron_Node *at, Iron_FnOrigins *out) {
    memset(out, 0, sizeof(*out));
    Origins o = { table, decl, at, out, NULL };
    origins_of(&o, e);
    arrfree(o.seen);
}

void iron_borrow_field_call_origins(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                    const Iron_MethodCallExpr *mc, const Iron_Node *at,
                                    Iron_FnOrigins *out) {
    memset(out, 0, sizeof(*out));
    Origins o = { table, decl, at, out, NULL };
    origins_of(&o, field_built(table, place_built(table, mc->object), mc->method));
    arrfree(o.seen);
}

void iron_borrow_origins_free(Iron_FnOrigins *o) {
    arrfree(o->params);
    arrfree(o->lambdas);
    memset(o, 0, sizeof(*o));
}
