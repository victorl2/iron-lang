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
#include "analyzer/borrow_operands.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"
#include <stdlib.h>
#include <string.h>

typedef struct { const Iron_Node *key; char value; } SeenNodes;

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node            *decl;
    const Iron_Node            *at;
    Iron_FnOrigins             *out;
    SeenNodes                 **seen;   /* what was read already */
    /* Name functions too, read the initializer of a global `val`, and read
     * what the functions called return (iron_borrow_function_readings).
     * `away`: in a function called from the one asked about, whose
     * parameters are no answer. */
    bool                        wide, away;
    const Iron_Node            *asked;     /* the function asked about */
} Origins;

static void origins_of(Origins *o, const Iron_Node *e);

static bool span_within(const Iron_Span *a, const Iron_Span *in) {
    return a->filename && in->filename && strcmp(a->filename, in->filename) == 0 &&
           (a->line > in->line || (a->line == in->line && a->col >= in->col)) &&
           (a->end_line < in->end_line || (a->end_line == in->end_line && a->end_col <= in->end_col));
}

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

static void add_param(Iron_FnOrigins *out, int index) {
    for (int k = 0; k < (int)arrlen(out->params); k++)
        if (out->params[k] == index) return;
    arrput(out->params, index);
}

static void param_origin(Origins *o, const Iron_Node *d) {
    if (o->away) { o->out->other = true; return; }
    Iron_Node **params;
    int count, recv;
    own_params(o->decl, &params, &count, &recv);
    for (int i = recv; i < count; i++) {
        if (params[i] != d || !holds_function(((const Iron_Param *)d)->resolved_type)) continue;
        add_param(o->out, i);
        return;
    }
    o->out->other = true;
}

/* -- A `var` -- */

/* What is written to one `var` of one function, and what each read of it
 * may find: one flow of the function for all its reads. */
typedef struct {
    int                   depth;      /* lambdas and tasks around what is read */
    int                   declared;   /* the same where the `var` is; -1: not in the function */
    bool                  inside;     /* a lambda or a task assigns it */
    bool                  lent;       /* given to a `var` parameter, which may assign it */
    const Iron_Node      *binding;
    const Iron_Node     **values;     /* stb_ds */
    Iron_DefinitionReads *reads;      /* stb_ds */
    enum { ALL_NOT_ASKED, ALL_ASKED, ALL_KNOWN } all;
    Iron_FnOrigins        any_of;     /* ALL_KNOWN: what all its values may be */
} VarFacts;

typedef struct { const Iron_Node *decl, *binding; } VarKey;
typedef struct { VarKey key; VarFacts *value; } VarTable;
static _Thread_local VarTable *g_vars;

static void free_reads(Iron_DefinitionReads *reads) {
    for (int i = 0; i < (int)hmlen(reads); i++) arrfree(reads[i].value);
    hmfree(reads);
}

static void readings_forget(void);

void iron_borrow_origins_forget(void) {
    readings_forget();
    for (int i = 0; i < (int)hmlen(g_vars); i++) {
        arrfree(g_vars[i].value->values);
        free_reads(g_vars[i].value->reads);
        iron_borrow_origins_free(&g_vars[i].value->any_of);
        free(g_vars[i].value);
    }
    hmfree(g_vars);
    g_vars = NULL;
}

static bool var_pre(Iron_Visitor *v, Iron_Node *n) {
    VarFacts *x = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->depth++;
    if (n == x->binding) {
        x->declared = x->depth;
    } else if (n->kind == IRON_NODE_ASSIGN) {
        if (iron_flow_ident_binding(((const Iron_AssignStmt *)n)->target).decl == x->binding &&
            x->depth > x->declared)
            x->inside = true;
    } else if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->is_var_arg &&
               iron_flow_ident_binding(n).decl == x->binding) {
        x->lent = true;
    }
    return true;
}

static void var_post(Iron_Visitor *v, Iron_Node *n) {
    VarFacts *x = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->depth--;
}

static VarFacts *var_facts(const Iron_Node *decl, const Iron_Node *d) {
    VarKey key;
    memset(&key, 0, sizeof(key));
    key.decl = decl;
    key.binding = d;
    ptrdiff_t at = hmgeti(g_vars, key);
    if (at >= 0) return g_vars[at].value;
    VarFacts *x = calloc(1, sizeof(*x));
    if (!x) iron_oom_abort("the values of a var");
    x->declared = -1;
    x->binding = d;
    /* (The lambda that is read as a function is no lambda around it.) */
    if (decl->kind == IRON_NODE_LAMBDA) x->depth = -1;
    Iron_Visitor v = { x, var_pre, var_post };
    iron_ast_walk((Iron_Node *)decl, &v);
    if (x->declared >= 0 && !x->lent)
        iron_borrow_definition_reads(decl, d, NULL, &x->values, &x->reads);
    hmput(g_vars, key, x);
    return x;
}

static void var_origins(Origins *o, const Iron_Node *e, const Iron_Node *d) {
    VarFacts *x = var_facts(o->decl, d);
    int count = (int)arrlen(x->values);
    if (count == 0) { o->out->other = true; return; }
    if (count == 1) { origins_of(o, x->values[0]); return; }
    if (!x->inside && x->declared == 0) {
        Iron_DefinitionReads *read = x->reads;
        ptrdiff_t at = hmgeti(read, e);     /* (hmgeti may write its argument) */
        if (at >= 0) {
            for (int i = 0; i < (int)arrlen(x->reads[at].value); i++)
                origins_of(o, x->values[x->reads[at].value[i]]);
            return;
        }
        /* Read in a lambda that runs during the call `at`. */
        const Iron_Node **values = NULL;
        Iron_DefinitionReads *reads = NULL;
        if (o->at) iron_borrow_definition_reads(o->decl, d, o->at, &values, &reads);
        at = o->at ? hmgeti(reads, o->at) : -1;
        for (int i = 0; at >= 0 && i < (int)arrlen(reads[at].value); i++)
            origins_of(o, values[reads[at].value[i]]);
        arrfree(values);
        free_reads(reads);
        if (at >= 0) return;
    }
    /* When it is read, or assigned, is not known: it is a parameter when
     * all it is ever given are some. */
    if (x->all == ALL_NOT_ASKED) {
        x->all = ALL_ASKED;
        SeenNodes *seen = NULL;
        Origins every = { o->table, o->decl, NULL, &x->any_of, &seen, false, false, NULL };
        for (int i = 0; i < count; i++) origins_of(&every, x->values[i]);
        hmfree(seen);
        x->all = ALL_KNOWN;
    }
    if (x->all == ALL_ASKED || x->any_of.other || arrlen(x->any_of.lambdas) > 0) o->out->other = true;
    else if (!o->away)
        for (int i = 0; i < (int)arrlen(x->any_of.params); i++) add_param(o->out, x->any_of.params[i]);
}

/* -- What a value was built with -- */

/* The expression the local `val` that `e` names was given, through others;
 * `e` itself when it names no such `val`. `wide`: through the `val`s of the
 * program as well, which hold what they were given when it started. */
static const Iron_Node *built(const Iron_Node *e, bool wide) {
    for (int depth = 0; e && e->kind == IRON_NODE_IDENT; depth++) {
        const Iron_Node *d = iron_flow_ident_binding(e).decl;
        if (!d || d->kind != IRON_NODE_VAL_DECL) return e;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->binding_count != 0) return e;
        /* (A local `val` names a declaration before it: the chain ends.) */
        if (vd->is_global && (!wide || !vd->init || depth >= 64)) return e;
        e = vd->init;
    }
    return e;
}

/* An `init` that does nothing with the field but store one value in it: it
 * is mentioned once, as the target of an assignment, and `self` is used for
 * nothing else than to name a field. (A method it calls on `self`, or a
 * function it gives `self` to, may store another.) */
typedef struct {
    const char      *field;
    const Iron_Node *value;
    int              mentions, stores, selfs, named;
} Stored;

static bool is_self(const Iron_Node *e) {
    return e && e->kind == IRON_NODE_IDENT && ((const Iron_Ident *)e)->name &&
           strcmp(((const Iron_Ident *)e)->name, "self") == 0;
}

static bool stored_visit(Iron_Visitor *v, Iron_Node *n) {
    Stored *s = v->ctx;
    if (is_self(n)) s->selfs++;
    if (n->kind == IRON_NODE_FIELD_ACCESS && is_self(((const Iron_FieldAccess *)n)->object)) {
        s->named++;
        if (strcmp(((const Iron_FieldAccess *)n)->field, s->field) == 0) s->mentions++;
    }
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        const Iron_FieldAccess *fa = as->target && as->target->kind == IRON_NODE_FIELD_ACCESS
                                         ? (const Iron_FieldAccess *)as->target : NULL;
        if (fa && is_self(fa->object) && strcmp(fa->field, s->field) == 0) {
            s->stores++;
            s->value = as->value;
        }
    }
    return true;
}

/* What the construction `whole` puts in `field`; NULL when it is none, or
 * does not show it. */
static const Iron_Node *field_built(const Iron_BorrowSummaries *table, const Iron_Node *whole,
                                    const char *field) {
    const Iron_Type *t = whole ? ((const Iron_ExprNode *)whole)->resolved_type : NULL;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !field) return NULL;
    /* A `copy` block may store another function in a second name of it. */
    if (iron_borrow_copy_block_in(t)) return NULL;
    Iron_Node **args;
    int argc;
    if (whole->kind == IRON_NODE_CONSTRUCT && !((const Iron_ConstructExpr *)whole)->desugared) {
        args = ((const Iron_ConstructExpr *)whole)->args;
        argc = ((const Iron_ConstructExpr *)whole)->arg_count;
    } else if (whole->kind == IRON_NODE_CALL && !((const Iron_CallExpr *)whole)->desugared) {
        /* `Holder(f)`, not a function that returns one. */
        const Iron_Node *of = ((const Iron_CallExpr *)whole)->callee;
        const Iron_Symbol *sym = of && of->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)of)->resolved_sym
                                                                   : NULL;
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
        Stored s = { field, NULL, 0, 0, 0, 0 };
        Iron_Visitor v = { &s, stored_visit, NULL };
        iron_ast_walk(md->body, &v);
        if (s.stores != 1 || s.mentions != 1 || s.selfs != s.named) return NULL;
        const Iron_Node *d = iron_flow_ident_binding(s.value).decl;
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

static void add_place(const Iron_Node ***out, const Iron_Node *e) {
    for (int i = 0; i < (int)arrlen(*out); i++)
        if ((*out)[i] == e) return;
    arrput(*out, e);
}

/* Elements of elements of lists: each may be asked for again in every one
 * that holds it. Past this many steps the text does not show the value. */
enum { PLACE_STEPS = 1 << 16 };
static _Thread_local int g_place_steps;

static bool places_built(const Iron_BorrowSummaries *table, const Iron_Node *e, bool wide,
                         const Iron_Node ***out);

/* The elements that the list, the array or the tuple `list` was written
 * with, or the one at `index`. */
static bool elements_built(const Iron_BorrowSummaries *table, const Iron_Node *list,
                           const Iron_Node *index, bool wide, const Iron_Node ***out) {
    const Iron_Node **wholes = NULL;
    bool shown = places_built(table, list, wide, &wholes) && arrlen(wholes) > 0;
    index = built(index, wide);
    long long at = -1;
    if (index && index->kind == IRON_NODE_INT_LIT && ((const Iron_IntLit *)index)->value) {
        char *end = NULL;
        at = strtoll(((const Iron_IntLit *)index)->value, &end, 10);
        if (*end || at < 0) shown = false;
    }
    for (int w = 0; w < (int)arrlen(wholes) && shown; w++) {
        const Iron_ArrayLit *al = (const Iron_ArrayLit *)wholes[w];
        if (al->kind != IRON_NODE_ARRAY_LIT || al->size || at >= al->element_count) shown = false;
        else if (at >= 0) shown = places_built(table, al->elements[at], wide, out);
        else
            for (int i = 0; i < al->element_count && shown; i++)
                shown = places_built(table, al->elements[i], wide, out);
    }
    arrfree(wholes);
    return shown;
}

/* The expressions a place may have been filled with, when the text shows
 * all of them: a field of an object or an element of a list that a local
 * `val` was built with. Any other expression stands for itself. */
static bool places_built(const Iron_BorrowSummaries *table, const Iron_Node *e, bool wide,
                         const Iron_Node ***out) {
    e = built(e, wide);
    if (!e || ++g_place_steps > PLACE_STEPS) return false;
    if (e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        const Iron_Node **wholes = NULL;
        bool shown = places_built(table, fa->object, wide, &wholes) && arrlen(wholes) > 0;
        for (int i = 0; i < (int)arrlen(wholes) && shown; i++) {
            const Iron_Node *from = field_built(table, wholes[i], fa->field);
            shown = from && places_built(table, from, wide, out);
        }
        arrfree(wholes);
        return shown;
    }
    if (e->kind == IRON_NODE_INDEX)
        return elements_built(table, ((const Iron_IndexExpr *)e)->object,
                              ((const Iron_IndexExpr *)e)->index, wide, out);
    if (e->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = iron_flow_ident_binding(e).decl;
        if (d && d->kind == IRON_NODE_FOR && !((const Iron_ForStmt *)d)->var_name2)
            return elements_built(table, ((const Iron_ForStmt *)d)->iterable, NULL, wide, out);
        const char *name = iron_flow_ident_binding(e).name;
        if (d && d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count > 0 && name) {
            /* `val (g, n) = (f, 1)` */
            const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
            const Iron_Node *whole = built(vd->init, wide);
            if (!whole || whole->kind != IRON_NODE_ARRAY_LIT ||
                ((const Iron_ArrayLit *)whole)->element_count != vd->binding_count)
                return false;
            for (int i = 0; i < vd->binding_count; i++)
                if (vd->binding_names[i] && strcmp(vd->binding_names[i], name) == 0)
                    return places_built(table, ((const Iron_ArrayLit *)whole)->elements[i], wide, out);
            return false;
        }
    }
    add_place(out, e);
    return true;
}

/* -- What a call gives back -- */

typedef struct { Origins *o; } Returned;

static bool returned_visit(Iron_Visitor *v, Iron_Node *n) {
    Returned *r = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind == IRON_NODE_RETURN) origins_of(r->o, ((const Iron_ReturnStmt *)n)->value);
    return true;
}

/* The functions and the lambdas that `callee` returns by itself: what each
 * `return` of its body may be. One that is a library's has no body here. */
static void returned_origins(Origins *o, const Iron_Node *callee) {
    const Iron_Node *body = callee->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)callee)->body
                          : callee->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)callee)->body
                                                                  : NULL;
    if (!body || hmgeti(*o->seen, callee) >= 0) return;
    hmput(*o->seen, callee, 1);
    Origins theirs = *o;
    theirs.decl = callee;
    theirs.at = NULL;
    theirs.away = true;
    Returned r = { &theirs };
    Iron_Visitor v = { &r, returned_visit, NULL };
    iron_ast_walk((Iron_Node *)body, &v);
}

static void result_origins(Origins *o, const Iron_Node *call) {
    /* What else the callee may give back is its own. */
    o->out->other = true;
    const Iron_Node *callee = iron_borrow_call_target(o->table, call);
    if (o->wide && !callee) callee = iron_borrow_bound_callee(call);
    if (o->wide && callee) returned_origins(o, callee);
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
    if (hmgeti(*o->seen, e) >= 0) return;
    hmput(*o->seen, e, 1);
    const Iron_Node **from = NULL;
    if (!places_built(o->table, e, o->wide, &from) || arrlen(from) == 0) o->out->other = true;
    else if (arrlen(from) > 1 || from[0] != e)
        for (int i = 0; i < (int)arrlen(from); i++) origins_of(o, from[i]);
    else if (e->kind == IRON_NODE_LAMBDA)
{
        /* What a lambda of another call of the function asked about
         * captured are the locals of that call, and they have the names of
         * its own here. */
        const Iron_Node *in = o->asked;
        if (o->away && in && ((const Iron_LambdaExpr *)e)->capture_count > 0 &&
            span_within(&e->span, &in->span))
            o->out->other = true;
        else arrput(o->out->lambdas, e);
    }
    else if (e->kind == IRON_NODE_CALL || e->kind == IRON_NODE_METHOD_CALL)
        result_origins(o, e);
    else {
        const Iron_Node *d = iron_flow_ident_binding(e).decl;
        const Iron_Symbol *sym = o->wide && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym
                                                                       : NULL;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node &&
            sym->decl_node->kind == IRON_NODE_FUNC_DECL)
            arrput(o->out->functions, sym->decl_node);
        else if (d && d->kind == IRON_NODE_PARAM) param_origin(o, d);
        else if (d && d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global)
            var_origins(o, e, d);
        else o->out->other = true;
    }
    arrfree(from);
}

void iron_borrow_function_origins(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                  const Iron_Node *e, const Iron_Node *at, Iron_FnOrigins *out) {
    memset(out, 0, sizeof(*out));
    g_place_steps = 0;
    SeenNodes *seen = NULL;
    Origins o = { table, decl, at, out, &seen, false, false, NULL };
    origins_of(&o, e);
    hmfree(seen);
}

void iron_borrow_field_call_origins(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                    const Iron_MethodCallExpr *mc, const Iron_Node *at,
                                    Iron_FnOrigins *out) {
    memset(out, 0, sizeof(*out));
    g_place_steps = 0;
    SeenNodes *seen = NULL;
    Origins o = { table, decl, at, out, &seen, false, false, NULL };
    const Iron_Node **wholes = NULL;
    if (!places_built(table, mc->object, o.wide, &wholes) || arrlen(wholes) == 0) out->other = true;
    for (int i = 0; i < (int)arrlen(wholes); i++) origins_of(&o, field_built(table, wholes[i], mc->method));
    arrfree(wholes);
    hmfree(seen);
}

/* -- Every function a value may be -- */

typedef struct { const Iron_Node *decl, *at; } ReadingKey;
typedef struct { ReadingKey key; const Iron_Node **value; } ReadingTable;
static _Thread_local ReadingTable *g_readings;
typedef struct { const Iron_Node *key; char value; } RunTable;   /* iron_borrow_param_read_runs: a parameter -> 1 no, 2 yes */
static _Thread_local RunTable *g_param_runs;
static _Thread_local RunTable *g_param_asked;    /* 1: asked already for the question that is open */
typedef struct { const Iron_Node *key; char value; } ReachedSet;
typedef struct { const Iron_Node *key; ReachedSet *value; } ReachedTable;
static _Thread_local ReachedTable *g_reached;    /* a body -> its calls that a path leads to */

static void readings_forget(void) {
    for (int i = 0; i < (int)hmlen(g_readings); i++) arrfree(g_readings[i].value);
    hmfree(g_readings);
    g_readings = NULL;
    hmfree(g_param_runs);
    g_param_runs = NULL;
    hmfree(g_param_asked);
    g_param_asked = NULL;
    for (int i = 0; i < (int)hmlen(g_reached); i++) hmfree(g_reached[i].value);
    hmfree(g_reached);
    g_reached = NULL;
}

static void add_reading(const Iron_Node ***out, const Iron_Node *fn) {
    for (int i = 0; i < (int)arrlen(*out); i++)
        if ((*out)[i] == fn) return;
    arrput(*out, fn);
}

const Iron_Node *const *iron_borrow_function_readings(const Iron_BorrowSummaries *table,
                                                      const Iron_Node *decl, const Iron_Node *e,
                                                      int *count) {
    *count = 0;
    if (!e || !decl || !table || e->kind == IRON_NODE_LAMBDA || iron_borrow_function_value(e)) return NULL;
    bool field = e->kind == IRON_NODE_METHOD_CALL && iron_borrow_field_call(table, e) != NULL;
    if (!field && !holds_function(((const Iron_ExprNode *)e)->resolved_type)) return NULL;
    ReadingKey key;
    memset(&key, 0, sizeof(key));
    key.decl = decl;
    key.at = e;
    ptrdiff_t at = hmgeti(g_readings, key);
    if (at < 0) {
        Iron_FnOrigins from;
        memset(&from, 0, sizeof(from));
        SeenNodes *seen = NULL;
        Origins o = { table, decl, NULL, &from, &seen, true, false, decl };
        g_place_steps = 0;
        if (field) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            const Iron_Node **wholes = NULL;
            if (places_built(table, mc->object, true, &wholes))
                for (int i = 0; i < (int)arrlen(wholes); i++) {
                    const Iron_Node *held = field_built(table, wholes[i], mc->method);
                    if (held) origins_of(&o, held);
                }
            arrfree(wholes);
        } else {
            origins_of(&o, e);
        }
        hmfree(seen);
        const Iron_Node **out = NULL;
        Iron_Node **params;
        int param_count, recv;
        own_params(decl, &params, &param_count, &recv);
        for (int i = 0; i < (int)arrlen(from.params); i++) add_reading(&out, params[from.params[i]]);
        for (int i = 0; i < (int)arrlen(from.functions); i++) add_reading(&out, from.functions[i]);
        for (int i = 0; i < (int)arrlen(from.lambdas); i++) add_reading(&out, from.lambdas[i]);
        iron_borrow_origins_free(&from);
        hmput(g_readings, key, out);
        at = hmgeti(g_readings, key);
    }
    *count = (int)arrlen(g_readings[at].value);
    return g_readings[at].value;
}

/* -- Does a function run what it is given? -- */


/* `shown`: a reading was needed on the way, which the summaries do not
 * know. Without one they answer: they follow the flow, and a loop that has
 * no turn runs nothing. */
typedef struct { const Iron_Node *decl, *param; bool shown; } RunNode;
typedef struct { const Iron_Node *lambda; bool shown; } RunLambda;

static void reached_init(Iron_Flow *f, void *state) { (void)f; *(char *)state = 0; }
static void reached_copy(Iron_Flow *f, void *dst, const void *src) { (void)f; *(char *)dst = *(const char *)src; }
static bool reached_join(Iron_Flow *f, void *dst, const void *src) { (void)f; (void)dst; (void)src; return false; }
static void reached_expr(Iron_Flow *f, void *state, Iron_Node *e) {
    (void)state;
    ReachedSet **set = iron_flow_ctx(f);
    if (e->kind == IRON_NODE_CALL || e->kind == IRON_NODE_METHOD_CALL || e->kind == IRON_NODE_CONSTRUCT)
        hmput(*set, (const Iron_Node *)e, 1);
}

/* Does a path of `body`, a function, a method or a lambda, lead to `call`?
 * The flow knows that `if false` and a loop over `range(0)` have none, as it
 * does for the `calls` of a summary. */
static bool reached(const Iron_Node *body, const Iron_Node *call) {
    ptrdiff_t at = hmgeti(g_reached, body);
    if (at < 0) {
        ReachedSet *set = NULL;
        Iron_FlowClient client;
        memset(&client, 0, sizeof(client));
        client.ctx = &set;
        client.state_size = 1;
        client.init = reached_init;
        client.copy = reached_copy;
        client.join = reached_join;
        client.expr = reached_expr;
        Iron_Arena scratch = iron_arena_create(4096);
        /* (A flow that did not end says nothing: every call is read.) */
        if (!iron_flow_run(&client, (Iron_Node *)body, &scratch, NULL)) {
            hmfree(set);
            set = NULL;
            hmput(set, body, 1);
        }
        iron_arena_free(&scratch);
        hmput(g_reached, body, set);
        at = hmgeti(g_reached, body);
    }
    ReachedSet *set = g_reached[at].value;
    return hmgeti(set, call) >= 0 || hmgeti(set, body) >= 0;
}

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node            *decl;      /* whose body is read */
    const Iron_Node            *param;
    const Iron_Node            *in;        /* the lambda read, or `decl` */
    RunLambda                  *lambdas;   /* read already, for this parameter */
    RunNode                   **todo;      /* what the parameter is handed to */
    int                         depth;
    bool                        shown;
    bool                        found;
} RunScan;

static bool run_scan_visit(Iron_Visitor *v, Iron_Node *n);

static void run_scan_lambda(RunScan *s, const Iron_Node *lambda, bool shown) {
    const Iron_Node *body = ((const Iron_LambdaExpr *)lambda)->body;
    RunLambda one = { lambda, s->shown || shown };
    for (int i = 0; i < (int)arrlen(s->lambdas); i++)
        if (s->lambdas[i].lambda == lambda && (s->lambdas[i].shown || !one.shown)) return;
    arrput(s->lambdas, one);
    bool was = s->shown;
    const Iron_Node *in = s->in;
    s->shown = one.shown;
    s->in = lambda;
    Iron_Visitor v = { s, run_scan_visit, NULL };
    if (body) iron_ast_walk((Iron_Node *)body, &v);
    s->shown = was;
    s->in = in;
}

/* What `e` may be: what its name shows, or each of its readings. */
static const Iron_Node *const *values_of(const RunScan *s, const Iron_Node *e,
                                         const Iron_Node **one, int *count) {
    *one = e ? iron_borrow_function_value(e) : NULL;
    if (*one) { *count = 1; return one; }
    return iron_borrow_function_readings(s->table, s->decl, e, count);
}

#define RUN_DEPTH_MAX 64

static bool param_runs(const Iron_BorrowSummaries *table, const Iron_Node *decl, int index, int depth);

/* `to`, a function, a method or a lambda that runs here, is given `args`. */
static void run_scan_given(RunScan *s, const Iron_Node *to, bool to_shown, Iron_Node *const *args,
                           int argc) {
    Iron_Node **params;
    int count, recv;
    own_params(to, &params, &count, &recv);
    const Iron_BorrowSummary *theirs = to->kind == IRON_NODE_LAMBDA ? NULL : iron_borrow_summary_of(s->table, to);
    if (count - recv != argc) return;
    for (int i = 0; i < argc && !s->found; i++) {
        if (!args[i] || !params[recv + i]) continue;
        const Iron_Node *one;
        int known;
        const Iron_Node *const *may = values_of(s, args[i], &one, &known);
        bool shown = s->shown || to_shown || may != &one;
        for (int k = 0; k < known && !s->found; k++) {
            bool runs = theirs && iron_borrow_summary_param(
                                      theirs, iron_borrow_summary_slot(theirs, to, recv + i))->calls;
            if (may[k] == s->param) {
                if (runs && shown) { s->found = true; break; }
                RunNode next = { to, params[recv + i], shown };
                arrput(*s->todo, next);
            } else if (may[k]->kind == IRON_NODE_LAMBDA) {
                if (runs) run_scan_lambda(s, may[k], shown);
                else if (param_runs(s->table, to, recv + i, s->depth + 1)) run_scan_lambda(s, may[k], true);
            }
        }
    }
}

static bool run_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    RunScan *s = v->ctx;
    if (s->found) return false;
    /* (A lambda is read where it runs; a task runs beside the function.) */
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CONSTRUCT)
        return true;
    if (!reached(s->in, n)) return true;
    Iron_Node **args;
    int argc;
    const Iron_Node *by = n;
    if (n->kind == IRON_NODE_CALL) {
        args = ((Iron_CallExpr *)n)->args;
        argc = ((Iron_CallExpr *)n)->arg_count;
        by = ((Iron_CallExpr *)n)->desugared ? NULL : ((Iron_CallExpr *)n)->callee;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        args = ((Iron_MethodCallExpr *)n)->args;
        argc = ((Iron_MethodCallExpr *)n)->arg_count;
    } else {
        args = ((Iron_ConstructExpr *)n)->args;
        argc = ((Iron_ConstructExpr *)n)->arg_count;
        by = NULL;
    }
    const Iron_Node *to = iron_borrow_call_target(s->table, n);
    if (to) {
        if (to->kind == IRON_NODE_FUNC_DECL || to->kind == IRON_NODE_METHOD_DECL)
            run_scan_given(s, to, false, args, argc);
        return true;
    }
    const Iron_Node *one;
    int known = 0;
    const Iron_Node *const *may = by ? values_of(s, by, &one, &known) : NULL;
    for (int k = 0; k < known && !s->found; k++) {
        bool shown = may != &one;
        if (may[k] == s->param) s->found = s->shown || shown;
        else if (may[k]->kind == IRON_NODE_LAMBDA) {
            run_scan_lambda(s, may[k], shown);
            run_scan_given(s, may[k], shown, args, argc);
        } else if (may[k]->kind == IRON_NODE_FUNC_DECL) {
            run_scan_given(s, may[k], shown, args, argc);
        }
    }
    return true;
}

/* Is there a way from the parameter to a call of it, from function to
 * function? Each is read once for a question: one that is asked again inside
 * is answered by "no" so far (iron_borrow_param_read_runs). */
static bool param_runs(const Iron_BorrowSummaries *table, const Iron_Node *decl, int index, int depth) {
    Iron_Node **params;
    int count, recv;
    own_params(decl, &params, &count, &recv);
    const Iron_Node *param = index >= 0 && index < count ? params[index] : NULL;
    if (!param || param->kind != IRON_NODE_PARAM || depth > RUN_DEPTH_MAX ||
        !holds_function(((const Iron_Param *)param)->resolved_type))
        return false;
    ptrdiff_t at = hmgeti(g_param_runs, param);
    if (at >= 0) return g_param_runs[at].value == 2;
    if (hmgeti(g_param_asked, param) >= 0) return false;
    hmput(g_param_asked, param, 1);
    RunNode *todo = NULL;
    RunNode first = { decl, param, false };
    arrput(todo, first);
    bool found = false;
    for (int i = 0; i < (int)arrlen(todo) && !found; i++) {
        RunNode w = todo[i];
        bool read = false;
        for (int k = 0; !read && k < i; k++)
            read = todo[k].param == w.param && (todo[k].shown || !w.shown);
        if (read) continue;
        const Iron_Node *body = w.decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)w.decl)->body
                              : w.decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)w.decl)->body
                              : ((const Iron_LambdaExpr *)w.decl)->body;
        at = hmgeti(g_param_runs, w.param);
        if (at >= 0 && (g_param_runs[at].value == 2 || !w.shown)) {
            found = g_param_runs[at].value == 2;
            continue;
        }
        if (!body) continue;
        RunScan s = { table, w.decl, w.param, w.decl, NULL, &todo, depth, w.shown, false };
        Iron_Visitor v = { &s, run_scan_visit, NULL };
        iron_ast_walk((Iron_Node *)body, &v);
        arrfree(s.lambdas);
        found = s.found;
    }
    if (found) hmput(g_param_runs, param, 2);
    arrfree(todo);
    return found;
}

bool iron_borrow_param_read_runs(const Iron_BorrowSummaries *table, const Iron_Node *decl, int index) {
    if (!table || !decl || (decl->kind != IRON_NODE_FUNC_DECL && decl->kind != IRON_NODE_METHOD_DECL &&
                            decl->kind != IRON_NODE_LAMBDA))
        return false;
    /* Functions that hand lambdas to each other wait for each other's answer.
     * A "no" stands once a round has found nothing new. */
    Iron_Node **params;
    int count, recv;
    own_params(decl, &params, &count, &recv);
    const Iron_Node *param = index >= 0 && index < count ? params[index] : NULL;
    for (;;) {
        int known = (int)hmlen(g_param_runs);
        bool runs = param_runs(table, decl, index, 0);
        if (!runs && (int)hmlen(g_param_runs) > known) {
            hmfree(g_param_asked);
            g_param_asked = NULL;
            continue;
        }
        if (!runs && param)
            for (int i = 0; i < (int)hmlen(g_param_asked); i++) hmput(g_param_runs, g_param_asked[i].key, 1);
        hmfree(g_param_asked);
        g_param_asked = NULL;
        return runs;
    }
}

void iron_borrow_origins_free(Iron_FnOrigins *o) {
    arrfree(o->functions);
    arrfree(o->params);
    arrfree(o->lambdas);
    memset(o, 0, sizeof(*o));
}
