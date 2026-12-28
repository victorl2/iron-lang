/* borrow_handles.c: whose object a handle under another name shares (#3664).
 *
 * A write names the global it changes when the place starts at the global
 * (`g.v = 3`), and borrow_loans.c records that. The object a `shared`
 * handle shares has other names:
 *
 *     val n = g
 *     n.v = 3          a local
 *     poke(g)          a parameter of a callee that writes `c.v`
 *     next(g).v = 3    what a callee returns
 *
 * This file follows a handle back to the globals and the parameters it may
 * have come from, for the thread rule alone: what it finds goes into facts
 * no other rule reads (`changed_globals`, and `shared_writes`, `changes`
 * and `hands` of a parameter).
 *
 * The values of a local are followed without regard to order: a local may
 * hold whatever is assigned to it anywhere in the function. Two questions
 * are asked of an expression, since a new object may hold an old handle:
 *
 *   itself   which handle is its value? `shared Node(1, head)` is a new
 *            object, so writing `n.v` through it changes nothing of `head`;
 *   within   which handles can be reached from its value? There `n.next`
 *            may be `head`.
 *
 * A place read from a value is asked `within` of the value it is in, since
 * which field a handle was stored in is not kept.
 *
 * A lock, a channel or an atomic orders its users: what comes out of one is
 * not followed, as a global that is one is not listed (I4). */

#include "analyzer/borrow_handles.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/list_ownership.h"
#include "analyzer/intrinsics.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <string.h>

/* ── What a local may hold ───────────────────────────────────────────────── */

typedef enum {
    VALUE_WHOLE,   /* the binding is given this value */
    VALUE_PART,    /* it is given a part of it: a loop variable, a payload */
    VALUE_INTO     /* it is stored somewhere under the binding */
} ValueHow;

typedef struct {
    ValueHow                 how;
    const Iron_Node         *expr;
    const Iron_BorrowGlobal *global;   /* a callee left this one there; `expr` is NULL */
    const char              *name;     /* of the names `decl` declares, the one; NULL: every one */
} Value;

typedef struct { const Iron_Node *key; Value *value; } ValueMap;
typedef struct { const Iron_Type *key; bool value; } TypeMemo;

typedef enum { ASK_ITSELF, ASK_WITHIN, ASK_STORAGE } Ask;
typedef struct { const Iron_Node *decl; const char *name; int ask; } SeenKey;
typedef struct { SeenKey key; int value; } SeenMap;

/* Where a handle came from. */
typedef struct {
    int                      slot;     /* a parameter, or -1: a global */
    uint8_t                  shared;   /* of a parameter: IRON_BORROW_SHARED_*, 0 for its own storage */
    const Iron_BorrowGlobal *global;
} Origin;

typedef struct {
    const Iron_Node            *decl;
    const Iron_BorrowSummaries *table;
    Iron_BorrowSummary         *own;     /* NULL when only the writes are asked for */
    Iron_Arena                 *arena;
    Iron_BorrowHandleWrite      write;
    void                       *write_ctx;
    ValueMap                   *values;  /* stb_ds */
    const Iron_Node           **returns; /* stb_ds */
    const Iron_Node           **bodies;  /* stb_ds: closures around the node */
    TypeMemo                   *carries; /* stb_ds */
    Iron_BorrowGlobal         **named;   /* stb_ds: globals named in the body */
    /* The question being answered. */
    const void                 *object;  /* the declaration of the object written, or NULL */
    SeenMap                    *seen;    /* stb_ds */
    Origin                     *found;   /* stb_ds */
    const Iron_Node            *at;
    bool                        changed;
} Handles;

static const Iron_Type *type_of(const Iron_Node *e) {
    return e ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
}

static const Iron_Type *bare(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t;
}

static bool is_handle(const Iron_Type *t) {
    t = bare(t);
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
}

static bool is_pointer(const Iron_Type *t) {
    t = bare(t);
    return t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW);
}

static const Iron_Type *behind(const Iron_Type *t) {
    t = bare(t);
    if (t && t->kind == IRON_TYPE_RC) return bare(t->rc.inner);
    if (t && t->kind == IRON_TYPE_WEAK_RC) return bare(t->weak_rc.inner);
    return t;
}

/* The declaration of the object a handle shares, when it is an object. */
static const void *object_behind(const Iron_Type *t) {
    if (!is_handle(t)) return NULL;
    t = behind(t);
    return t && t->kind == IRON_TYPE_OBJECT ? (const void *)t->object.decl : NULL;
}

/* Does what is behind `t` order the threads that use it? */
static bool orders(const Iron_Type *t) {
    t = behind(t);
    return t && t->kind == IRON_TYPE_OBJECT && iron_sync_type(t);
}

/* May a value of the type be, or lead to, a handle that is followed? What a
 * function value captured is not: the body of a lambda is read where it is
 * written. */
static bool carries(Handles *h, const Iron_Type *t) {
    if (!t) return false;
    ptrdiff_t at = hmgeti(h->carries, t);
    if (at < 0) {
        const Iron_Type *b = bare(t);
        bool yes = b && b->kind != IRON_TYPE_FUNC && !orders(b) && !iron_borrow_type_inert(b);
        hmput(h->carries, t, yes);
        at = hmgeti(h->carries, t);
    }
    return h->carries[at].value && (!h->object || iron_borrow_type_may_hold(t, h->object));
}

/* ── Calls ───────────────────────────────────────────────────────────────── */

typedef struct { const Iron_Node *expr; int slot; } Arg;   /* slot -1: the summary has none */

typedef struct {
    const Iron_Node          *decl;    /* NULL: a built-in operation or an unknown function value */
    const Iron_BorrowSummary *s;
    /* The summary says where the handles it is given go: its body was
     * read, here or where the library was built. */
    bool                      told;
    const Iron_Node          *recv;    /* the value a method is called on */
    Arg                      *args;    /* stb_ds, the receiver first */
} Call;

static bool is_type_name(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_TYPE;
}

static void call_of(const Handles *h, const Iron_Node *n, Call *c) {
    memset(c, 0, sizeof(*c));
    c->decl = iron_borrow_call_target(h->table, n);
    if (!c->decl) c->decl = iron_borrow_bound_callee(n);
    c->s = c->decl ? iron_borrow_summary_of(h->table, c->decl) : NULL;
    c->told = c->s && (!iron_borrow_decl_is_foreign(c->decl) ||
                       iron_origin_is_library_stub(c->decl->span.filename));
    Iron_Node **args;
    int argc, skip = 0;
    if (n->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)n)->args;
        argc = ((const Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)n)->args;
        argc = ((const Iron_ConstructExpr *)n)->arg_count;
    } else {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        args = mc->args;
        argc = mc->arg_count;
        /* `T.m(x, a)`: the first argument is the receiver, unless the
         * method is static. */
        if (!is_type_name(mc->object)) {
            c->recv = mc->object;
        } else if (argc > 0 && c->decl && c->decl->kind == IRON_NODE_METHOD_DECL &&
                   !((const Iron_MethodDecl *)c->decl)->is_static && iron_borrow_summary_self_slot(c->s) >= 0) {
            c->recv = args[0];
            skip = 1;
        }
        if (c->recv) arrput(c->args, ((Arg){ c->recv, iron_borrow_summary_self_slot(c->s) }));
    }
    int first = c->decl && c->decl->kind == IRON_NODE_METHOD_DECL
                    ? iron_method_recv_count((const Iron_MethodDecl *)c->decl) : 0;
    for (int i = skip; i < argc; i++)
        if (args[i])
            arrput(c->args, ((Arg){ args[i], c->s ? iron_borrow_summary_slot(c->s, c->decl, first + i - skip) : -1 }));
}

/* The bit of a parameter in `hands`: the last one is shared by every
 * parameter past it. */
static uint64_t slot_bit(int slot) {
    return slot < 0 ? 0 : (uint64_t)1 << (slot < IRON_BORROW_HANDS_SLOTS ? slot : IRON_BORROW_HANDS_SLOTS - 1);
}

/* ── Reading the body ────────────────────────────────────────────────────── */

static void add_value(Handles *h, const Iron_Node *decl, Value v) {
    if (!decl || (!v.expr && !v.global)) return;
    ptrdiff_t at = hmgeti(h->values, decl);
    if (at < 0) {
        hmput(h->values, decl, NULL);
        at = hmgeti(h->values, decl);
    }
    arrput(h->values[at].value, v);
}

/* The local or the parameter a place starts at; NULL for a global. */
static const Iron_Symbol *root_of(const Iron_Node *e) {
    while (e) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) e = ((const Iron_IndexExpr *)e)->object;
        else if (e->kind == IRON_NODE_UNARY) e = ((const Iron_UnaryExpr *)e)->operand;
        else if (e->kind == IRON_NODE_METHOD_CALL && iron_ast_get_lends(e))
            e = ((const Iron_MethodCallExpr *)e)->object;
        else break;
    }
    return e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
}

static bool is_global(const Iron_Node *d) {
    if (!d) return false;
    if (d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->is_global;
    return d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global;
}

static void store_into(Handles *h, const Iron_Node *place, Value v) {
    const Iron_Symbol *sym = root_of(place);
    if (!sym || is_global(sym->decl_node)) return;
    v.how = VALUE_INTO;
    v.name = sym->name;
    if (v.global || carries(h, type_of(v.expr))) add_value(h, sym->decl_node, v);
}

static void pattern_values(Handles *h, const Iron_Node *pattern, const Iron_Node *subject) {
    if (!pattern || pattern->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)pattern;
    add_value(h, pattern, (Value){ VALUE_PART, subject, NULL, NULL });
    for (int i = 0; p->nested_patterns && i < (int)arrlen(p->nested_patterns); i++)
        pattern_values(h, p->nested_patterns[i], subject);
}

/* The lambda an argument is, or is bound to. */
static const Iron_LambdaExpr *lambda_of(const Iron_Node *e) {
    const Iron_Node *f = e && bare(type_of(e)) && bare(type_of(e))->kind == IRON_TYPE_FUNC
                             ? iron_borrow_function_value(e) : NULL;
    return f && f->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)f : NULL;
}

static void call_values(Handles *h, const Iron_Node *n) {
    Call c;
    call_of(h, n, &c);
    ptrdiff_t count = arrlen(c.args);
    /* What the callee leaves in one argument out of another, or out of a
     * global. Of a function whose body is not Iron (`list.push`, `Map.put`)
     * the receiver may keep every argument. */
    for (ptrdiff_t to = 0; to < count; to++) {
        if (c.told) {
            for (ptrdiff_t from = 0; from < count; from++)
                if (from != to && (iron_borrow_summary_param(c.s, c.args[from].slot)->hands &
                                   slot_bit(c.args[to].slot)))
                    store_into(h, c.args[to].expr, (Value){ VALUE_INTO, c.args[from].expr, NULL, NULL });
            for (int g = 0; g < c.s->handed_global_count; g++)
                if (c.s->handed_globals[g].hands & slot_bit(c.args[to].slot))
                    store_into(h, c.args[to].expr, (Value){ VALUE_INTO, NULL, &c.s->handed_globals[g], NULL });
        } else if (c.recv && c.args[to].expr == c.recv && !orders(type_of(c.recv))) {
            for (ptrdiff_t from = 0; from < count; from++)
                if (from != to)
                    store_into(h, c.recv, (Value){ VALUE_INTO, c.args[from].expr, NULL, NULL });
        }
    }
    /* A lambda is given what the call is given: `cells.each(func(c) {..})`.
     * One the call names runs with these arguments. */
    const Iron_Node *run = n->kind == IRON_NODE_CALL
                               ? iron_borrow_called_lambda(((const Iron_CallExpr *)n)->callee) : NULL;
    if (run && run->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *l = (const Iron_LambdaExpr *)run;
        for (ptrdiff_t i = 0; i < count && i < l->param_count; i++)
            add_value(h, l->params[i], (Value){ VALUE_WHOLE, c.args[i].expr, NULL, NULL });
    }
    for (ptrdiff_t f = 0; f < count; f++) {
        const Iron_LambdaExpr *l = lambda_of(c.args[f].expr);
        for (int p = 0; l && p < l->param_count; p++)
            for (ptrdiff_t i = 0; i < count; i++)
                if (i != f && !orders(type_of(c.args[i].expr)))
                    add_value(h, l->params[p], (Value){ VALUE_PART, c.args[i].expr, NULL, NULL });
    }
    arrfree(c.args);
}

static bool values_visit(Iron_Visitor *v, Iron_Node *n) {
    Handles *h = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *d = (const Iron_ValDecl *)n;
            if (d->binding_count == 0) {
                add_value(h, n, (Value){ VALUE_WHOLE, d->init, NULL, NULL });
                break;
            }
            const Iron_ArrayLit *parts = d->init && d->init->kind == IRON_NODE_ARRAY_LIT &&
                                         ((const Iron_ArrayLit *)d->init)->element_count == d->binding_count
                                             ? (const Iron_ArrayLit *)d->init : NULL;
            for (int i = 0; i < d->binding_count; i++)
                if (d->binding_names[i])
                    add_value(h, n, (Value){ parts ? VALUE_WHOLE : VALUE_PART,
                                             parts ? parts->elements[i] : d->init, NULL,
                                             d->binding_names[i] });
            break;
        }
        case IRON_NODE_VAR_DECL:
            add_value(h, n, (Value){ VALUE_WHOLE, ((const Iron_VarDecl *)n)->init, NULL, NULL });
            break;
        case IRON_NODE_FOR:
            add_value(h, n, (Value){ VALUE_PART, ((const Iron_ForStmt *)n)->iterable, NULL, NULL });
            break;
        case IRON_NODE_MATCH: {
            const Iron_MatchStmt *m = (const Iron_MatchStmt *)n;
            for (int i = 0; i < m->case_count; i++)
                if (m->cases[i] && m->cases[i]->kind == IRON_NODE_MATCH_CASE)
                    pattern_values(h, ((const Iron_MatchCase *)m->cases[i])->pattern, m->subject);
            break;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
            if (a->target && a->target->kind == IRON_NODE_IDENT) {
                const Iron_Symbol *sym = ((const Iron_Ident *)a->target)->resolved_sym;
                if (sym && !is_global(sym->decl_node))
                    add_value(h, sym->decl_node, (Value){ VALUE_WHOLE, a->value, NULL, sym->name });
            } else {
                store_into(h, a->target, (Value){ VALUE_INTO, a->value, NULL, NULL });
            }
            break;
        }
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
        case IRON_NODE_CONSTRUCT:
            call_values(h, n);
            break;
        case IRON_NODE_RETURN: {
            const Iron_Node *value = ((const Iron_ReturnStmt *)n)->value;
            if (!value) break;
            if (arrlen(h->bodies) == 0) arrput(h->returns, value);
            else add_value(h, arrlast(h->bodies), (Value){ VALUE_WHOLE, value, NULL, NULL });
            break;
        }
        default:
            break;
    }
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) arrput(h->bodies, (const Iron_Node *)n);
    return true;
}

static void values_post(Iron_Visitor *v, Iron_Node *n) {
    Handles *h = v->ctx;
    if (arrlen(h->bodies) && arrlast(h->bodies) == n) (void)arrpop(h->bodies);
}

/* ── Following a handle ──────────────────────────────────────────────────── */

static void ask(Handles *h, const Iron_Node *e, Ask what);

static void found(Handles *h, Origin o) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        Origin *f = &h->found[i];
        if (f->slot != o.slot) continue;
        if (o.slot >= 0 ? f->shared == o.shared
                        : f->global->decl == o.global->decl && strcmp(f->global->name, o.global->name) == 0)
            return;
    }
    arrput(h->found, o);
}

/* The global an identifier names, as a summary lists it. */
static void found_global(Handles *h, const Iron_Symbol *sym) {
    if (!sym->name || iron_borrow_global_is_guarded(sym->decl_node, sym->name)) return;
    for (ptrdiff_t i = 0; i < arrlen(h->named); i++)
        if (h->named[i]->decl == sym->decl_node && strcmp(h->named[i]->name, sym->name) == 0) {
            found(h, (Origin){ .slot = -1, .global = h->named[i] });
            return;
        }
    Iron_BorrowGlobal *g = calloc(1, sizeof(*g));
    if (!g) return;
    g->name = sym->name;
    g->decl = sym->decl_node;
    arrput(h->named, g);
    found(h, (Origin){ .slot = -1, .global = g });
}

/* The slot of the parameter `sym` names, or -1. */
static int slot_of(const Handles *h, const Iron_Symbol *sym) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, h->decl);
    if (sym->decl_node == h->decl) return iron_borrow_summary_self_slot(s);
    Iron_Node **params = h->decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)h->decl)->params
                                                              : ((const Iron_MethodDecl *)h->decl)->params;
    int count = h->decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)h->decl)->param_count
                                                     : ((const Iron_MethodDecl *)h->decl)->param_count;
    for (int i = 0; i < count; i++)
        if (params[i] == sym->decl_node) return iron_borrow_summary_slot(s, h->decl, i);
    return -1;
}

static bool first_time(Handles *h, const Iron_Node *decl, const char *name, Ask what) {
    SeenKey k;
    memset(&k, 0, sizeof(k));
    k.decl = decl;
    k.name = name;
    k.ask = (int)what;
    if (hmgeti(h->seen, k) >= 0) return false;
    hmput(h->seen, k, 1);
    return true;
}

static void ask_values(Handles *h, const Iron_Node *decl, const char *name, Ask what) {
    if (!first_time(h, decl, name, what)) return;
    ptrdiff_t at = hmgeti(h->values, decl);
    for (ptrdiff_t i = 0; at >= 0 && i < arrlen(h->values[at].value); i++) {
        Value v = h->values[at].value[i];
        if (v.name && name && strcmp(v.name, name) != 0) continue;
        if (v.how == VALUE_INTO && what != ASK_WITHIN) continue;
        if (v.global) found(h, (Origin){ .slot = -1, .global = v.global });
        else ask(h, v.expr, v.how == VALUE_WHOLE ? what : ASK_WITHIN);
    }
}

/* The binding `sym` names. `what` is ASK_STORAGE only for a pointer or a
 * view: the storage it points to. */
static void ask_binding(Handles *h, const Iron_Symbol *sym, const Iron_Type *t, Ask what) {
    const Iron_Node *d = sym->decl_node;
    if (!d) return;
    if (is_global(d)) {
        found_global(h, sym);
        return;
    }
    int slot = d->kind == IRON_NODE_PARAM || d == h->decl ? slot_of(h, sym) : -1;
    if (slot >= 0)
        found(h, (Origin){ .slot = slot,
                           .shared = what == ASK_STORAGE ? 0
                                   : what == ASK_ITSELF && is_handle(t) ? IRON_BORROW_SHARED_OWN
                                                                        : IRON_BORROW_SHARED_WITHIN });
    ask_values(h, d, sym->name, what);
}

/* The place `e` names, or the place a pointer leads to, is written: whose
 * storage is it? `renamed`: a pointer or a view stands between the name in
 * the source and the place, so the direct record does not have it. */
static void ask_place(Handles *h, const Iron_Node *e, bool renamed) {
    while (e) {
        const Iron_Node *in = NULL;
        if (e->kind == IRON_NODE_FIELD_ACCESS) in = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) in = ((const Iron_IndexExpr *)e)->object;
        else if (e->kind == IRON_NODE_METHOD_CALL && iron_ast_get_lends(e))
            in = ((const Iron_MethodCallExpr *)e)->object;
        if (in) {
            /* The nearest handle or pointer on the way in holds the place. */
            if (is_handle(type_of(in)) || is_pointer(type_of(in))) {
                /* `g.v`, `c.v` of a pointer `c`: the direct record has it,
                 * a parameter's handle excepted. */
                const Iron_Symbol *sym = in->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)in)->resolved_sym : NULL;
                bool direct = sym && (is_global(sym->decl_node) ||
                                      (is_pointer(type_of(in)) && slot_of(h, sym) >= 0));
                if (!direct || renamed) ask(h, in, is_handle(type_of(in)) ? ASK_ITSELF : ASK_STORAGE);
                return;
            }
            e = in;
            continue;
        }
        if (e->kind != IRON_NODE_IDENT || !renamed) return;
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        if (!sym) return;
        if (is_global(sym->decl_node)) {
            found_global(h, sym);
        } else {
            int slot = slot_of(h, sym);
            if (slot >= 0) found(h, (Origin){ .slot = slot });
        }
        return;
    }
}

/* Storage behind the value `e`, which a callee or a built-in operation
 * writes: the object of a handle, what a pointer leads to, the place. */
static void ask_storage(Handles *h, const Iron_Node *e, bool renamed) {
    if (!e) return;
    if (e->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
        ask_storage(h, ((const Iron_UnaryExpr *)e)->operand, renamed);
        return;
    }
    if (is_handle(type_of(e))) ask(h, e, ASK_ITSELF);
    else if (is_pointer(type_of(e))) ask(h, e, ASK_STORAGE);
    else ask_place(h, e, renamed);
}

static bool same_object_method(const char *m) {
    static const char *const names[] = { "weak", "shared", "copy", "take", NULL };
    for (int i = 0; m && names[i]; i++)
        if (strcmp(m, names[i]) == 0) return true;
    return false;
}

static void ask_call(Handles *h, const Iron_Node *n, Ask what) {
    const Iron_Node *run = n->kind == IRON_NODE_CALL
                               ? iron_borrow_called_lambda(((const Iron_CallExpr *)n)->callee) : NULL;
    if (run && run->kind == IRON_NODE_LAMBDA) {
        ask_values(h, run, NULL, what);
        return;
    }
    Call c;
    call_of(h, n, &c);
    if (c.recv && orders(type_of(c.recv))) {
        arrfree(c.args);
        return;
    }
    bool makes = n->kind == IRON_NODE_CONSTRUCT ||
                 (n->kind == IRON_NODE_CALL && is_type_name(((const Iron_CallExpr *)n)->callee));
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (makes && what != ASK_WITHIN) {
        /* A new object. */
    } else if (c.told) {
        /* `init` leaves in the new object what it hands to `self`. */
        uint64_t itself = makes ? 0 : IRON_BORROW_HANDS_RESULT;
        uint64_t within = makes ? slot_bit(iron_borrow_summary_self_slot(c.s)) : IRON_BORROW_HANDS_IN_RESULT;
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
            uint64_t hands = iron_borrow_summary_param(c.s, c.args[i].slot)->hands;
            if (hands & itself) {
                if (what == ASK_STORAGE) ask_storage(h, c.args[i].expr, true);
                else ask(h, c.args[i].expr, what);
            }
            if ((hands & within) && what == ASK_WITHIN) ask(h, c.args[i].expr, what);
        }
        for (int g = 0; g < c.s->handed_global_count; g++)
            if ((c.s->handed_globals[g].hands & itself) ||
                ((c.s->handed_globals[g].hands & within) && what == ASK_WITHIN))
                found(h, (Origin){ .slot = -1, .global = &c.s->handed_globals[g] });
    } else if (mc && c.recv && !c.decl && is_handle(type_of(c.recv)) && same_object_method(mc->method)) {
        ask(h, c.recv, what);
    } else if (what == ASK_STORAGE && c.recv) {
        /* `xs.view_mut()`: the storage of its receiver. */
        ask_storage(h, c.recv, true);
    } else {
        /* Built in, or not Iron: what comes out is some part of what goes
         * in. */
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++) ask(h, c.args[i].expr, ASK_WITHIN);
    }
    arrfree(c.args);
}

static void ask(Handles *h, const Iron_Node *e, Ask what) {
    if (!e) return;
    if (e->kind == IRON_NODE_SPAWN) {
        /* `val t = spawn ...`: what the task returned. */
        ask_values(h, e, NULL, what);
        return;
    }
    if (what == ASK_STORAGE && !is_pointer(type_of(e))) {
        ask_storage(h, e, true);
        return;
    }
    if (what != ASK_STORAGE && e->kind != IRON_NODE_UNARY && !carries(h, type_of(e))) return;
    switch ((int)e->kind) {
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            if (sym) ask_binding(h, sym, type_of(e), what);
            return;
        }
        case IRON_NODE_FIELD_ACCESS: ask(h, ((const Iron_FieldAccess *)e)->object, ASK_WITHIN); return;
        case IRON_NODE_INDEX:        ask(h, ((const Iron_IndexExpr *)e)->object, ASK_WITHIN); return;
        case IRON_NODE_SLICE:        ask(h, ((const Iron_SliceExpr *)e)->object, what); return;
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            if (u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS && what != ASK_ITSELF)
                ask_storage(h, u->operand, true);
            if (what != ASK_STORAGE)
                ask(h, u->operand, u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS ? what : ASK_WITHIN);
            return;
        }
        case IRON_NODE_BINARY:
            ask(h, ((const Iron_BinaryExpr *)e)->left, what);
            ask(h, ((const Iron_BinaryExpr *)e)->right, what);
            return;
        case IRON_NODE_CALL: {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)e;
            if (ce->desugared) ask(h, ce->desugared, what);
            else ask_call(h, e, what);
            return;
        }
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)e;
            if (ce->desugared) ask(h, ce->desugared, what);
            else ask_call(h, e, what);
            return;
        }
        case IRON_NODE_METHOD_CALL: ask_call(h, e, what); return;
        case IRON_NODE_AWAIT: {
            /* The value the task returned. */
            const Iron_Symbol *sym = root_of(((const Iron_AwaitExpr *)e)->handle);
            if (sym && sym->decl_node) ask_values(h, sym->decl_node, sym->name, what);
            return;
        }
        case IRON_NODE_COMPTIME: ask(h, ((const Iron_ComptimeExpr *)e)->inner, what); return;
        /* A new object: only what it is made of is old. */
        case IRON_NODE_RC:
            if (what == ASK_WITHIN) ask(h, ((const Iron_RcExpr *)e)->inner, what);
            return;
        case IRON_NODE_HEAP:
            if (what == ASK_WITHIN) ask(h, ((const Iron_HeapExpr *)e)->inner, what);
            return;
        case IRON_NODE_ARRAY_LIT:
            for (int i = 0; what == ASK_WITHIN && i < ((const Iron_ArrayLit *)e)->element_count; i++)
                ask(h, ((const Iron_ArrayLit *)e)->elements[i], what);
            return;
        case IRON_NODE_ENUM_CONSTRUCT:
            for (int i = 0; what == ASK_WITHIN && i < ((const Iron_EnumConstruct *)e)->arg_count; i++)
                ask(h, ((const Iron_EnumConstruct *)e)->args[i], what);
            return;
        default:
            return;
    }
}

static void begin(Handles *h, const Iron_Node *at, const void *object) {
    h->at = at;
    h->object = object;
    hmfree(h->seen);
    h->seen = NULL;
    arrsetlen(h->found, 0);
}

/* ── Writes ──────────────────────────────────────────────────────────────── */

static void grow(Handles *h, bool *flag) {
    if (*flag) return;
    *flag = true;
    h->changed = true;
}

/* What was found is written at `h->at`. */
static void written(Handles *h) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        if (o->slot < 0) {
            if (h->write && o->global->decl) h->write(h->write_ctx, h->at, o->global->decl, o->global->name);
            if (!h->own) continue;
            if (o->global->decl ? iron_borrow_summary_add_changed_global(h->own, o->global->decl, o->global->name,
                                                                         h->decl, h->arena)
                                : iron_borrow_summary_add_far_global(h->own, o->global, h->arena))
                h->changed = true;
            continue;
        }
        if (!h->own || o->slot >= h->own->param_count) continue;
        Iron_BorrowParamSummary *p = &h->own->params[o->slot];
        /* The object an `init` builds is new. */
        if (o->shared == 0 && !(o->slot == 0 && h->own->has_self && h->decl->kind == IRON_NODE_METHOD_DECL &&
                                ((const Iron_MethodDecl *)h->decl)->is_init))
            grow(h, &p->changes);
        if (o->shared & ~p->shared_writes) {
            p->shared_writes |= o->shared;
            h->changed = true;
        }
    }
}

static void write_storage(Handles *h, const Iron_Node *at, const Iron_Node *e) {
    begin(h, at, object_behind(type_of(e)));
    /* `g.bump()`, `poke(g)` for a pointer: recorded where the place names
     * the global. */
    const Iron_Node *place = e;
    while (place && place->kind == IRON_NODE_UNARY &&
           ((const Iron_UnaryExpr *)place)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        place = ((const Iron_UnaryExpr *)place)->operand;
    ask_storage(h, place, false);
    written(h);
}

static void write_place(Handles *h, const Iron_Node *at, const Iron_Node *place) {
    const void *object = NULL;
    for (const Iron_Node *x = place; x && !object;) {
        if (x->kind == IRON_NODE_FIELD_ACCESS) x = ((const Iron_FieldAccess *)x)->object;
        else if (x->kind == IRON_NODE_INDEX) x = ((const Iron_IndexExpr *)x)->object;
        else if (x->kind == IRON_NODE_METHOD_CALL && iron_ast_get_lends(x))
            x = ((const Iron_MethodCallExpr *)x)->object;
        else break;
        if (is_pointer(type_of(x))) break;
        object = object_behind(type_of(x));
        if (is_handle(type_of(x))) break;
    }
    begin(h, at, object);
    ask_place(h, place, false);
    written(h);
}

static void write_shared(Handles *h, const Iron_Node *at, const Iron_Node *e, uint8_t shared) {
    if ((shared & IRON_BORROW_SHARED_OWN) && is_handle(type_of(e))) {
        begin(h, at, object_behind(type_of(e)));
        ask(h, e, ASK_ITSELF);
        written(h);
    }
    if ((shared & IRON_BORROW_SHARED_WITHIN) || ((shared & IRON_BORROW_SHARED_OWN) && !is_handle(type_of(e)))) {
        begin(h, at, NULL);
        ask(h, e, ASK_WITHIN);
        written(h);
    }
}

static bool is_var_param(const Iron_Node *decl, int i) {
    Iron_Node **params = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->params
                                                           : ((const Iron_MethodDecl *)decl)->params;
    int count = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->param_count
                                                  : ((const Iron_MethodDecl *)decl)->param_count;
    return i >= 0 && i < count && params[i] && params[i]->kind == IRON_NODE_PARAM &&
           ((const Iron_Param *)params[i])->is_var;
}

static void call_writes(Handles *h, const Iron_Node *n) {
    Call c;
    call_of(h, n, &c);
    ptrdiff_t count = arrlen(c.args);
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && c.recv && !orders(type_of(c.recv))) {
        const Iron_IntrinsicInfo *info =
            mc->intrinsic ? iron_intrinsic_info((Iron_Intrinsic)mc->intrinsic) : NULL;
        bool builder = info && (info->recv & IRON_INTR_RECV_SB) && !(info->recv & IRON_INTR_RECV_STATIC) &&
                       info->id != IRON_INTR_SB_LEN && info->id != IRON_INTR_SB_BYTES;
        const Iron_Type *t = behind(type_of(c.recv));
        if (t && t->kind == IRON_TYPE_PTR) t = bare(t->ptr.pointee);
        if (builder || iron_borrow_collection_method_changes(t, mc->method)) write_storage(h, n, c.recv);
    }
    int recv = c.recv ? 1 : 0;
    int first = c.decl && c.decl->kind == IRON_NODE_METHOD_DECL
                    ? iron_method_recv_count((const Iron_MethodDecl *)c.decl) : 0;
    for (ptrdiff_t i = 0; c.s && i < count; i++) {
        const Iron_Node *x = c.args[i].expr;
        int slot = c.args[i].slot;
        if (slot < 0) continue;
        const Iron_BorrowParamSummary *p = iron_borrow_summary_param(c.s, slot);
        /* A `var` parameter writes the place it was given back, whatever
         * the place holds. */
        if (i >= recv && is_var_param(c.decl, first + (int)i - recv)) write_place(h, n, x);
        else if ((iron_borrow_summary_writes_slot(c.s, slot) || p->changes) && !orders(type_of(x)))
            write_storage(h, n, x);
        if (p->shared_writes) write_shared(h, n, x, p->shared_writes);
    }
    /* A function given by name is called with what the call is given. */
    for (ptrdiff_t f = 0; f < count; f++) {
        const Iron_Type *ft = bare(type_of(c.args[f].expr));
        if (!ft || ft->kind != IRON_TYPE_FUNC) continue;
        const Iron_Node *fn = iron_borrow_function_value(c.args[f].expr);
        const Iron_BorrowSummary *s = fn && fn->kind == IRON_NODE_FUNC_DECL
                                          ? iron_borrow_summary_of(h->table, fn) : NULL;
        bool writes = false;
        for (int k = 0; s && k < s->param_count; k++)
            writes = writes || s->params[k].shared_writes || s->params[k].writes || s->params[k].changes;
        for (ptrdiff_t i = 0; writes && i < count; i++)
            if (i != f && !orders(type_of(c.args[i].expr)))
                write_shared(h, n, c.args[i].expr, IRON_BORROW_SHARED_WITHIN);
    }
    arrfree(c.args);
}

static bool writes_visit(Iron_Visitor *v, Iron_Node *n) {
    Handles *h = v->ctx;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *target = ((const Iron_AssignStmt *)n)->target;
        if (target && target->kind != IRON_NODE_IDENT) write_place(h, n, target);
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        call_writes(h, n);
    }
    return true;
}

/* ── What is handed on ───────────────────────────────────────────────────── */

static void hand(Handles *h, uint64_t bit) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        if (o->slot < 0) {
            Iron_BorrowGlobal g = *o->global;
            g.hands = bit;
            if (iron_borrow_summary_hand_global(h->own, &g, h->arena)) h->changed = true;
        } else if (o->slot < h->own->param_count && !(h->own->params[o->slot].hands & bit)) {
            h->own->params[o->slot].hands |= bit;
            h->changed = true;
        }
    }
}

static void handed(Handles *h) {
    for (ptrdiff_t i = 0; i < arrlen(h->returns); i++) {
        const Iron_Node *e = h->returns[i];
        const Iron_Type *t = type_of(e);
        /* A pointer is the way to its storage, a handle to its object. */
        if (is_pointer(t) || is_handle(t)) {
            begin(h, e, object_behind(t));
            ask(h, e, is_pointer(t) ? ASK_STORAGE : ASK_ITSELF);
            hand(h, IRON_BORROW_HANDS_RESULT);
        }
        begin(h, e, NULL);
        ask(h, e, ASK_WITHIN);
        hand(h, IRON_BORROW_HANDS_IN_RESULT);
    }
    /* What is stored under a parameter. */
    for (ptrdiff_t i = 0; i < hmlen(h->values); i++) {
        const Iron_Node *d = h->values[i].key;
        if (d->kind != IRON_NODE_PARAM && d != h->decl) continue;
        Iron_Symbol sym;
        memset(&sym, 0, sizeof(sym));
        sym.decl_node = (Iron_Node *)d;
        int slot = slot_of(h, &sym);
        if (slot < 0) continue;
        begin(h, d, NULL);
        ask_values(h, d, NULL, ASK_WITHIN);
        for (ptrdiff_t k = arrlen(h->found) - 1; k >= 0; k--)
            if (h->found[k].slot == slot) arrdel(h->found, k);
        hand(h, slot_bit(slot));
    }
}

/* ── Entry ───────────────────────────────────────────────────────────────── */

static Iron_Node *body_of(const Iron_Node *decl) {
    if (decl->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)decl)->body;
    return decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->body : NULL;
}

static void run(Handles *h) {
    Iron_Node *body = body_of(h->decl);
    if (!body) return;
    Iron_Visitor values = { h, values_visit, values_post };
    iron_ast_walk(body, &values);
    Iron_Visitor writes = { h, writes_visit, NULL };
    iron_ast_walk(body, &writes);
    if (h->own) handed(h);
    for (ptrdiff_t i = 0; i < hmlen(h->values); i++) arrfree(h->values[i].value);
    hmfree(h->values);
    arrfree(h->returns);
    arrfree(h->bodies);
    hmfree(h->carries);
    for (ptrdiff_t i = 0; i < arrlen(h->named); i++) free(h->named[i]);
    arrfree(h->named);
    hmfree(h->seen);
    arrfree(h->found);
}

bool iron_borrow_handles_infer(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                               Iron_BorrowSummary *own, Iron_Arena *arena) {
    if (!decl || !own || own->declared) return false;
    Handles h;
    memset(&h, 0, sizeof(h));
    h.decl = decl;
    h.table = table;
    h.own = own;
    h.arena = arena;
    run(&h);
    return h.changed;
}

void iron_borrow_handle_writes(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                               Iron_BorrowHandleWrite write, void *ctx) {
    if (!decl || !write) return;
    Handles h;
    memset(&h, 0, sizeof(h));
    h.decl = decl;
    h.table = table;
    h.write = write;
    h.write_ctx = ctx;
    run(&h);
}

static bool global_matters(const Iron_Node *d, const char *name, bool is_var) {
    if (!name || iron_borrow_global_is_guarded(d, name)) return false;
    const Iron_Type *t = bare(iron_borrow_type_of_global(d, name));
    if (!t) return true;
    if (!iron_borrow_type_inert(t)) return t->kind != IRON_TYPE_FUNC;
    /* A pointer to it is another name for it. */
    return is_var && (t->kind == IRON_TYPE_OBJECT || t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_TUPLE ||
                      t->kind == IRON_TYPE_ENUM);
}

bool iron_borrow_handles_matter(const Iron_Program *program) {
    bool has_main = false;
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_FUNC_DECL) {
            const char *name = ((const Iron_FuncDecl *)d)->name;
            has_main = has_main || (name && strcmp(name, "main") == 0);
        } else if (d->kind == IRON_NODE_VAR_DECL) {
            if (global_matters(d, ((const Iron_VarDecl *)d)->name, true)) return true;
        } else if (d->kind == IRON_NODE_VAL_DECL) {
            const Iron_ValDecl *v = (const Iron_ValDecl *)d;
            for (int k = 0; k < (v->binding_count ? v->binding_count : 1); k++)
                if (global_matters(d, v->binding_count ? v->binding_names[k] : v->name, false)) return true;
        }
    }
    return !has_main;
}
