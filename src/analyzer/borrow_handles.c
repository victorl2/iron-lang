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
 * A local may hold whatever is assigned to it in the function, but for what
 * the order of the statements excludes: a value given to it after the read,
 * or replaced on every way there (`holds_at`). What is stored under a local
 * is stored under every local its value came from (`spread`). Two questions
 * are asked of an expression, since a new object may hold an old handle:
 *
 *   itself   which handle is its value? `shared Node(1, head)` is a new
 *            object, so writing `n.v` through it changes nothing of `head`;
 *   within   which handles can be reached from its value? There `n.next`
 *            may be `head`.
 *
 * A place read from a value is asked `within` of the value it is in. Which
 * field a handle was stored in is kept for the first field below a local
 * and for an object made of its fields; elsewhere it is not.
 *
 * Of each handle found it is kept whether the way to it is fixed (#3788):
 * the value of a global or a parameter itself, and fields of it, with no
 * new value in between and no element that a turn may choose. An element is
 * on a fixed way when nothing that decides which one it is comes from a
 * parameter (#3794): `pages[0]`, `for h in pages { .. }`, `pages[k]` for a
 * `k` that counts. "Who decides" below says what a value depends on. A write at the
 * end of such a way is of one place, whoever makes it. The rest of this file
 * says what MAY be written; this says what surely is one place, so anything
 * the walk cannot tell apart takes it away: what was stored since
 * (`changed_since`), and a number of steps that a parameter decides
 * (`cur = cur.next` in a loop) or that is not followed (in a function that
 * calls itself).
 *
 * A lock, a channel or an atomic orders its users: what comes out of one is
 * not followed, as a global that is one is not listed (I4). */

#include "analyzer/borrow_handles.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/list_ownership.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <string.h>

/* ── What a local may hold ───────────────────────────────────────────────── */

typedef enum {
    VALUE_WHOLE,   /* the binding is given this value */
    VALUE_PART,    /* it is given a part of it: a loop variable, a payload */
    VALUE_INTO,    /* it is stored somewhere under the binding */
    VALUE_CHANGED, /* a call changes something in the binding: no value of its own */
    VALUE_DATA     /* a value with no handle in it is stored under the binding: only depends() reads it */
} ValueHow;

typedef struct {
    ValueHow                 how;
    const Iron_Node         *expr;
    const Iron_BorrowGlobal *global;   /* a callee left this one there; `expr` is NULL */
    const char              *name;     /* of the names `decl` declares, the one; NULL: every one */
    const char              *field;    /* VALUE_INTO: the first field on the way there; NULL: any */
    bool                     shared;   /* VALUE_INTO: a handle or a pointer is on the way there */
    bool                     fixed;    /* VALUE_PART: the same part each time; VALUE_INTO: it is `field` itself */
    int                      seq;      /* where it is given, in the order of the walk */
} Value;

/* A node with statements under it, as the numbers of its first node and of
 * the first one after it. */
typedef enum { SCOPE_PLAIN, SCOPE_LOOP, SCOPE_LATER } ScopeKind;   /* LATER: a closure or a `defer` */
typedef struct {
    const Iron_Node *node;
    ScopeKind        kind;
    int              start, end, up;
    bool             judged;   /* `by` is known */
    uint64_t         by;       /* what decides whether, or how often, what is in it runs (depends) */
} Scope;

typedef struct { const Iron_Node *key; Value *value; } ValueMap;
typedef struct { const Iron_Type *key; bool value; } TypeMemo;

typedef enum { ASK_ITSELF, ASK_WITHIN, ASK_STORAGE } Ask;
/* The way from the value asked about to the one being read: is it fixed, and
 * the first field below the value being read (NULL: none yet, or no field).
 * Below a list it may be one element, by its number, or each of them. What
 * decides whether the places on the way run at all is kept in two parts:
 * what may choose between the elements of a loop, and all of it. */
enum { ELEM_NONE = -1, ELEM_EACH = -2 };
typedef struct { bool fixed; const char *field; long elem; uint64_t chosen, all; } Way;
typedef struct {
    const Iron_Node *decl;
    const char      *name, *field, *below;
    uint64_t         chosen, all;
    long             elem;
    int              ask, seq, fixed;
} SeenKey;
typedef struct { SeenKey key; int value; } SeenMap;

/* Where a handle came from. */
typedef struct {
    int                      slot;     /* a parameter, or -1: a global */
    uint8_t                  shared;   /* of a parameter: IRON_BORROW_SHARED_*, 0 for its own storage */
    const Iron_BorrowGlobal *global;
    bool                     fixed;    /* the way there is */
    const char              *field;    /* of a parameter: the first field on it */
    bool                     direct;   /* the place names the parameter: only `fixed` is new */
    bool                     every;    /* `fixed`, and no other parameter decides whether it is reached */
} Origin;

/* A `return`, a `break` or a `continue`: what follows in the loop, or the
 * closure, it leaves is not run (-1: the function). After a `continue` the
 * loop goes on. */
typedef struct { int seq, loop; bool goes_on; } Leave;

typedef struct {
    const Iron_Node            *decl;
    const Iron_BorrowSummaries *table;
    Iron_BorrowSummary         *own;     /* NULL when only the writes are asked for */
    Iron_BorrowHandleWrite      write;
    void                       *write_ctx;
    Iron_Arena                 *arena;
    ValueMap                   *values;  /* stb_ds */
    const Iron_Node           **returns; /* stb_ds */
    int                        *return_seqs; /* stb_ds, beside `returns` */
    const Iron_Node           **bodies;  /* stb_ds: closures around the node */
    Leave                      *leaves;  /* stb_ds */
    const Iron_Node           **picks;   /* stb_ds: what reads an element: an index, a method, a loop */
    struct { const void *key; int value; } *met;   /* stb_ds: of the depends() being answered */
    Scope                      *scopes;  /* stb_ds, in the order they start */
    int                         scope;   /* the one around the node, or -1 */
    int                         seq;     /* the number of the node met */
    uint64_t                    steps;   /* parameters that a call of the function itself is given another value for (slot_bit) */
    TypeMemo                   *carries; /* stb_ds */
    Iron_BorrowGlobal         **named;   /* stb_ds: globals named in the body */
    /* The question being answered. */
    const void                 *object;  /* the declaration of the object written, or NULL */
    SeenMap                    *seen;    /* stb_ds */
    Origin                     *found;   /* stb_ds */
    int                         now;     /* where the question is asked; NOWHERE: order is not looked at */
    int                         asked;   /* the same, of the value being read */
    Way                         way;     /* to the value being read */
    const Iron_Node            *at;      /* the write being looked at */
    bool                        changed;
} Handles;

static int slot_of(const Handles *h, const Iron_Symbol *sym);
static void add_guards(Handles *h, int at);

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

enum { NOWHERE = -1 };

static ScopeKind scope_kind(const Iron_Node *n) {
    switch ((int)n->kind) {
        case IRON_NODE_WHILE: case IRON_NODE_FOR: return SCOPE_LOOP;
        case IRON_NODE_LAMBDA: case IRON_NODE_SPAWN: case IRON_NODE_DEFER: return SCOPE_LATER;
        default: return SCOPE_PLAIN;
    }
}

/* `a and b`: whether `b` runs is up to `a`. */
static bool is_choice(const Iron_Node *n) {
    Iron_OpKind op = ((const Iron_BinaryExpr *)n)->op;
    return op == (Iron_OpKind)IRON_TOK_AND || op == (Iron_OpKind)IRON_TOK_OR;
}

static bool opens_scope(const Iron_Node *n) {
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: case IRON_NODE_IF: case IRON_NODE_MATCH: case IRON_NODE_MATCH_CASE:
        case IRON_NODE_IN_ARENA: return true;
        case IRON_NODE_BINARY: return is_choice(n);
        default: return scope_kind(n) != SCOPE_PLAIN;
    }
}

/* The innermost scope around the node of that number, of the kind when one
 * is given (>= 0); -1: the function itself. */
static int scope_at(const Handles *h, int seq, int kind) {
    for (ptrdiff_t i = arrlen(h->scopes) - 1; i >= 0; i--)
        if (h->scopes[i].start < seq && seq < h->scopes[i].end && (kind < 0 || (int)h->scopes[i].kind == kind))
            return (int)i;
    return -1;
}

static bool in_scope(const Handles *h, int scope, int seq) {
    return scope < 0 || (h->scopes[scope].start < seq && seq < h->scopes[scope].end);
}

/* A turn of a loop around both `from` and `to`, not around `without`
 * (NOWHERE: any), leads from the first back to the second. */
static bool turns_back(const Handles *h, int from, int to, int without) {
    for (ptrdiff_t i = 0; i < arrlen(h->scopes); i++)
        if (h->scopes[i].kind == SCOPE_LOOP && in_scope(h, (int)i, from) && in_scope(h, (int)i, to) &&
            (without == NOWHERE || !in_scope(h, (int)i, without)))
            return true;
    return false;
}

/* Can what was given at `v` have been given when `at` runs? */
static bool before(const Handles *h, int v, int at) {
    if (v == NOWHERE || at == NOWHERE || v <= at) return true;
    if (scope_at(h, v, SCOPE_LATER) != scope_at(h, at, SCOPE_LATER)) return true;
    return turns_back(h, v, at, NOWHERE);
}

/* May the binding still hold at `at` what it was given at `seq`? Not when a
 * later value is given to all of it on every way there: in a block around
 * `at`, before it. `values`: those of the binding. */
static bool holds_at(const Handles *h, const Value *values, const char *name, int seq, int at) {
    if (at == NOWHERE) return true;
    if (!before(h, seq, at)) return false;
    int body = scope_at(h, at, SCOPE_LATER);
    if (seq != NOWHERE && scope_at(h, seq, SCOPE_LATER) != body) return true;
    for (ptrdiff_t i = 0; i < arrlen(values); i++) {
        const Value *w = &values[i];
        if (w->how != VALUE_WHOLE || w->seq == NOWHERE || w->seq == seq || w->seq >= at) continue;
        if (name && w->name && strcmp(name, w->name) != 0) continue;
        if (!name && w->name) continue;
        if (scope_at(h, w->seq, SCOPE_LATER) != body || !in_scope(h, scope_at(h, w->seq, -1), at)) continue;
        if (seq < w->seq || (seq > at && !turns_back(h, seq, at, w->seq))) return false;
    }
    return true;
}

static void add_value(Handles *h, const Iron_Node *decl, Value v) {
    if (!decl || (!v.expr && !v.global && v.how != VALUE_CHANGED)) return;
    v.seq = h->seq;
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

/* The first field below the local a place starts at; NULL when the first
 * step is not one. */
static const char *first_field(const Iron_Node *e) {
    const char *field = NULL;
    while (e) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            field = ((const Iron_FieldAccess *)e)->field;
            e = ((const Iron_FieldAccess *)e)->object;
        } else if (e->kind == IRON_NODE_INDEX) {
            field = NULL;
            e = ((const Iron_IndexExpr *)e)->object;
        } else if (e->kind == IRON_NODE_UNARY &&
                   ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
            e = ((const Iron_UnaryExpr *)e)->operand;
        } else {
            return e->kind == IRON_NODE_IDENT ? field : NULL;
        }
    }
    return NULL;
}

/* Does a handle or a pointer stand on the way to the place, or at it? */
static bool through_handle(const Iron_Node *e) {
    while (e) {
        if (is_handle(type_of(e)) || is_pointer(type_of(e))) return true;
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) e = ((const Iron_IndexExpr *)e)->object;
        else if (e->kind == IRON_NODE_UNARY) e = ((const Iron_UnaryExpr *)e)->operand;
        else if (e->kind == IRON_NODE_METHOD_CALL) e = ((const Iron_MethodCallExpr *)e)->object;
        else return false;
    }
    return false;
}

/* The same, of the way there only: `q.b = x` changes `q`. */
static bool behind_handle(const Iron_Node *place) {
    if (!place) return false;
    if (place->kind == IRON_NODE_FIELD_ACCESS) return through_handle(((const Iron_FieldAccess *)place)->object);
    if (place->kind == IRON_NODE_INDEX) return through_handle(((const Iron_IndexExpr *)place)->object);
    return through_handle(place);
}

static bool is_binding(const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_UNARY) e = ((const Iron_UnaryExpr *)e)->operand;
    return e && e->kind == IRON_NODE_IDENT;
}

/* The place is a binding, or a field of one. */
static bool root_of_field(const Iron_Node *place) {
    while (place && place->kind == IRON_NODE_UNARY) place = ((const Iron_UnaryExpr *)place)->operand;
    if (place && place->kind == IRON_NODE_FIELD_ACCESS) place = ((const Iron_FieldAccess *)place)->object;
    return place && place->kind == IRON_NODE_IDENT;
}

/* `whole`: the place may be the binding itself, given to a `var` parameter. */
static void store_into(Handles *h, const Iron_Node *place, Value v, bool whole) {
    const Iron_Symbol *sym = root_of(place);
    if (!sym || is_global(sym->decl_node)) return;
    while (whole && place->kind == IRON_NODE_UNARY) place = ((const Iron_UnaryExpr *)place)->operand;
    v.how = whole && place->kind == IRON_NODE_IDENT ? VALUE_PART : VALUE_INTO;
    v.fixed = v.fixed && v.how == VALUE_INTO && root_of_field(place);
    v.name = sym->name;
    /* `p.set(x)`: under the field the callee names, when it is given the
     * local itself. */
    const char *field = v.field && *v.field != '*' ? v.field : NULL;
    while (place->kind == IRON_NODE_UNARY) place = ((const Iron_UnaryExpr *)place)->operand;
    v.field = place->kind == IRON_NODE_IDENT ? field : first_field(place);
    if (!v.global && !carries(h, type_of(v.expr))) v.how = VALUE_DATA;
    add_value(h, sym->decl_node, v);
}

static void pattern_values(Handles *h, const Iron_Node *pattern, const Iron_Node *subject) {
    if (!pattern || pattern->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)pattern;
    add_value(h, pattern, (Value){ .how = VALUE_PART, .expr = subject, .fixed = true });
    for (int i = 0; p->nested_patterns && i < (int)arrlen(p->nested_patterns); i++)
        pattern_values(h, p->nested_patterns[i], subject);
}

/* The lambda an argument is, or is bound to. */
static const Iron_LambdaExpr *lambda_of(const Iron_Node *e) {
    const Iron_Node *f = e && bare(type_of(e)) && bare(type_of(e))->kind == IRON_TYPE_FUNC
                             ? iron_borrow_function_value(e) : NULL;
    return f && f->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)f : NULL;
}

static bool is_var_param(const Iron_Node *decl, int i) {
    Iron_Node **params = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->params
                                                           : ((const Iron_MethodDecl *)decl)->params;
    int count = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->param_count
                                                  : ((const Iron_MethodDecl *)decl)->param_count;
    return i >= 0 && i < count && params[i] && params[i]->kind == IRON_NODE_PARAM &&
           ((const Iron_Param *)params[i])->is_var;
}

static void call_values(Handles *h, const Iron_Node *n) {
    Call c;
    call_of(h, n, &c);
    ptrdiff_t count = arrlen(c.args);
    for (ptrdiff_t i = 0; c.decl == h->decl && i < count; i++) {
        const Iron_Node *x = c.args[i].expr;
        const Iron_Symbol *sym = x->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)x)->resolved_sym : NULL;
        if (c.args[i].slot >= 0 && (!sym || slot_of(h, sym) != c.args[i].slot)) h->steps |= slot_bit(c.args[i].slot);
    }
    /* What the callee leaves in one argument out of another, or out of a
     * global. Of a function whose body is not Iron (`list.push`, `Map.put`)
     * the receiver may keep every argument. */
    int recv = c.recv ? 1 : 0;
    int first = c.decl && c.decl->kind == IRON_NODE_METHOD_DECL
                    ? iron_method_recv_count((const Iron_MethodDecl *)c.decl) : 0;
    for (ptrdiff_t to = 0; to < count; to++) {
        bool whole = c.decl && to >= recv && is_var_param(c.decl, first + (int)to - recv);
        if (c.told) {
            for (ptrdiff_t from = 0; from < count; from++)
                if (from != to && (iron_borrow_summary_param(c.s, c.args[from].slot)->hands &
                                   slot_bit(c.args[to].slot)))
                    store_into(h, c.args[to].expr, (Value){ .how = VALUE_INTO, .shared = true, .expr = c.args[from].expr,
                                                                 .fixed = c.args[to].slot == 0 && c.s->has_self && is_binding(c.args[to].expr) &&
                                                                          (iron_borrow_summary_param(c.s, c.args[from].slot)->fixed & IRON_BORROW_FIXED_SELF),
                                                                 .field = c.args[to].slot == 0 && c.s->has_self ? iron_borrow_summary_param(c.s, c.args[from].slot)->hands_field : NULL }, whole);
            for (int g = 0; g < c.s->handed_global_count; g++)
                if (c.s->handed_globals[g].hands & slot_bit(c.args[to].slot))
                    store_into(h, c.args[to].expr, (Value){ .how = VALUE_INTO, .shared = true, .expr = NULL, .global = &c.s->handed_globals[g] }, whole);
        } else if (c.recv && c.args[to].expr == c.recv && !orders(type_of(c.recv))) {
            for (ptrdiff_t from = 0; from < count; from++)
                if (from != to)
                    store_into(h, c.recv, (Value){ .how = VALUE_INTO, .shared = through_handle(c.recv), .expr = c.args[from].expr }, false);
        }
    }
    for (ptrdiff_t i = 0; i < count; i++) {
        const Iron_Symbol *sym = root_of(c.args[i].expr);
        const Iron_BorrowParamSummary *p = c.s ? iron_borrow_summary_param(c.s, c.args[i].slot) : NULL;
        bool changes = p ? iron_borrow_summary_writes_slot(c.s, c.args[i].slot) || p->changes ||
                               (p->shared_writes & IRON_BORROW_SHARED_OWN)
                         : !c.decl && c.recv == c.args[i].expr && n->kind == IRON_NODE_METHOD_CALL &&
                               iron_builtin_receiver_use(type_of(c.recv), ((const Iron_MethodCallExpr *)n)->method) == IRON_RECEIVER_CHANGED;
        if (c.decl && i >= recv && is_var_param(c.decl, first + (int)i - recv)) changes = true;
        /* (`w.page.add()` changes what the handle shares, not `w.page`) */
        if (changes && sym && !is_global(sym->decl_node) && (is_binding(c.args[i].expr) || !is_handle(type_of(c.args[i].expr))))
            add_value(h, sym->decl_node, (Value){ .how = VALUE_CHANGED, .name = sym->name, .field = first_field(c.args[i].expr),
                                                .shared = is_handle(type_of(c.args[i].expr)) });
    }
    /* A lambda is given what the call is given: `cells.each(func(c) {..})`.
     * One the call names runs with these arguments. */
    const Iron_Node *run = n->kind == IRON_NODE_CALL
                               ? iron_borrow_called_lambda(((const Iron_CallExpr *)n)->callee) : NULL;
    if (run && run->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *l = (const Iron_LambdaExpr *)run;
        for (ptrdiff_t i = 0; i < count && i < l->param_count; i++)
            add_value(h, l->params[i], (Value){ .how = VALUE_WHOLE, .expr = c.args[i].expr });
    }
    for (ptrdiff_t f = 0; f < count; f++) {
        const Iron_LambdaExpr *l = lambda_of(c.args[f].expr);
        for (int p = 0; l && p < l->param_count; p++)
            for (ptrdiff_t i = 0; i < count; i++)
                if (i != f && !orders(type_of(c.args[i].expr)))
                    add_value(h, l->params[p], (Value){ .how = VALUE_PART, .expr = c.args[i].expr });
    }
    arrfree(c.args);
}

/* Every node is met in the same order by the walk that reads the values and
 * by the one that looks at the writes: its number is its place. */
static void enter(Handles *h, const Iron_Node *n) {
    h->seq++;
    if (!opens_scope(n)) return;
    arrput(h->scopes, ((Scope){ .node = n, .kind = scope_kind(n), .start = h->seq, .end = INT_MAX, .up = h->scope }));
    h->scope = (int)arrlen(h->scopes) - 1;
}

static void leave(Handles *h, const Iron_Node *n) {
    if (h->scope < 0 || h->scopes[h->scope].node != n) return;
    h->scopes[h->scope].end = h->seq + 1;
    h->scope = h->scopes[h->scope].up;
}

/* The scope that a statement here leaves: a `return` leaves every loop. */
static int leaves_loop(const Handles *h, bool returns) {
    int i = h->scope;
    while (i >= 0 && h->scopes[i].kind != SCOPE_LATER && (returns || h->scopes[i].kind != SCOPE_LOOP)) i = h->scopes[i].up;
    return i;
}

static bool values_visit(Iron_Visitor *v, Iron_Node *n) {
    Handles *h = v->ctx;
    enter(h, n);
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *d = (const Iron_ValDecl *)n;
            if (d->binding_count == 0) {
                add_value(h, n, (Value){ .how = VALUE_WHOLE, .expr = d->init });
                break;
            }
            const Iron_ArrayLit *parts = d->init && d->init->kind == IRON_NODE_ARRAY_LIT &&
                                         ((const Iron_ArrayLit *)d->init)->element_count == d->binding_count
                                             ? (const Iron_ArrayLit *)d->init : NULL;
            for (int i = 0; i < d->binding_count; i++)
                if (d->binding_names[i])
                    add_value(h, n, (Value){ .how = parts ? VALUE_WHOLE : VALUE_PART, .fixed = true,
                                             .expr = parts ? parts->elements[i] : d->init,
                                             .name = d->binding_names[i] });
            break;
        }
        case IRON_NODE_VAR_DECL:
            add_value(h, n, (Value){ .how = VALUE_WHOLE, .expr = ((const Iron_VarDecl *)n)->init });
            break;
        case IRON_NODE_INDEX:
            arrput(h->picks, (const Iron_Node *)n);
            break;
        case IRON_NODE_BREAK:
        case IRON_NODE_CONTINUE:
            arrput(h->leaves, ((Leave){ h->seq, leaves_loop(h, false), n->kind == IRON_NODE_CONTINUE }));
            break;
        case IRON_NODE_FOR:
            arrput(h->picks, (const Iron_Node *)n);
            add_value(h, n, (Value){ .how = VALUE_PART, .expr = ((const Iron_ForStmt *)n)->iterable });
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
                    add_value(h, sym->decl_node, (Value){ .how = VALUE_WHOLE, .expr = a->value, .name = sym->name });
            } else {
                store_into(h, a->target, (Value){ .how = VALUE_INTO, .expr = a->value, .fixed = true,
                                                  .shared = behind_handle(a->target) }, false);
            }
            break;
        }
        case IRON_NODE_METHOD_CALL:
            arrput(h->picks, (const Iron_Node *)n);
            call_values(h, n);
            break;
        case IRON_NODE_CALL:
        case IRON_NODE_CONSTRUCT:
            call_values(h, n);
            break;
        case IRON_NODE_RETURN: {
            arrput(h->leaves, ((Leave){ h->seq, leaves_loop(h, true), false }));
            const Iron_Node *value = ((const Iron_ReturnStmt *)n)->value;
            if (!value) break;
            if (arrlen(h->bodies) == 0) {
                arrput(h->returns, value);
                arrput(h->return_seqs, h->seq);
            }
            else add_value(h, arrlast(h->bodies), (Value){ .how = VALUE_WHOLE, .expr = value });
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
    leave(h, n);
}

typedef struct { const Iron_Symbol **out; } Named;

static bool named_visit(Iron_Visitor *v, Iron_Node *n) {
    Named *s = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind != IRON_NODE_IDENT) return true;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    if (sym && sym->decl_node && sym->name && sym->sym_kind != IRON_SYM_TYPE && !is_global(sym->decl_node) &&
        sym->decl_node->kind != IRON_NODE_FUNC_DECL)
        arrput(s->out, sym);
    return true;
}

static bool has_value(const Value *values, const Value *v) {
    for (ptrdiff_t i = 0; i < arrlen(values); i++)
        if (values[i].how == v->how && values[i].expr == v->expr && values[i].global == v->global &&
            values[i].seq == v->seq &&
            (!values[i].name || (v->name && strcmp(values[i].name, v->name) == 0)) &&
            (!values[i].field || (v->field && strcmp(values[i].field, v->field) == 0)))
            return true;
    return false;
}

/* After `val q = p`, what is stored behind a handle under `q` is under `p`
 * too: `q.next = g`. What is stored in `q` itself is not: a list or an
 * object is copied, but for what its handles share. */
static void spread(Handles *h) {
    typedef struct { const Iron_Node *decl; Value v; } Item;
    Item *work = NULL;
    for (ptrdiff_t i = 0; i < hmlen(h->values); i++)
        for (ptrdiff_t k = 0; k < arrlen(h->values[i].value); k++)
            if ((h->values[i].value[k].how == VALUE_INTO || h->values[i].value[k].how == VALUE_CHANGED ||
                 h->values[i].value[k].how == VALUE_DATA) &&
                h->values[i].value[k].shared)
                arrput(work, ((Item){ h->values[i].key, h->values[i].value[k] }));
    while (arrlen(work)) {
        Item it = arrpop(work);
        ptrdiff_t at = hmgeti(h->values, it.decl);
        Named s = { NULL };
        for (ptrdiff_t k = 0; at >= 0 && k < arrlen(h->values[at].value); k++) {
            const Value *from = &h->values[at].value[k];
            if (!from->expr || from->expr == it.v.expr ||
                (from->name && it.v.name && strcmp(from->name, it.v.name) != 0) ||
                !carries(h, type_of(from->expr)))
                continue;
            bool same = from->how == VALUE_WHOLE && from->expr->kind == IRON_NODE_IDENT;
            Iron_Visitor v = { &s, named_visit, NULL };
            iron_ast_walk((Iron_Node *)from->expr, &v);
            for (ptrdiff_t i = 0; i < arrlen(s.out); i++) {
                Value to = it.v;
                to.name = s.out[i]->name;
                to.fixed = false;
                if (!same) to.field = NULL;
                const Iron_Node *decl = s.out[i]->decl_node;
                ptrdiff_t have = hmgeti(h->values, decl);
                if (have >= 0 && has_value(h->values[have].value, &to)) continue;
                int seq = h->seq;
                h->seq = to.seq;
                add_value(h, decl, to);
                h->seq = seq;
                arrput(work, ((Item){ decl, to }));
                at = hmgeti(h->values, it.decl);
            }
            arrsetlen(s.out, 0);
        }
        arrfree(s.out);
    }
    arrfree(work);
}

/* ── Who decides ─────────────────────────────────────────────────────────── */

/* What a value depends on, as bits: the parameters it may come from
 * (slot_bit), BY_ANY for what is not followed (what a call returned, a
 * closure's parameter, the counter of a parallel `for`), and BY_COUNT when
 * it may differ from one turn of a loop in the function to the next. With no
 * bit, or BY_COUNT alone, two calls of the function find the same values in
 * the same order: a global is the same for both. The answer is never too
 * small. Without the order of the statements: every value a local is given
 * counts, and whatever decides whether it is given. */
#define BY_ANY   ((uint64_t)1 << 63)
#define BY_COUNT ((uint64_t)1 << 62)

typedef struct { uint64_t chosen, all; } Guards;

static uint64_t depends_on(Handles *h, const Iron_Node *e, bool inside);

/* The first question of the kind, or one already being answered? */
static bool meet(Handles *h, const void *what) {
    if (hmgeti(h->met, what) >= 0) return false;
    hmput(h->met, what, 1);
    return true;
}

/* As carries(), whatever object is asked about. */
static bool holds_handles(Handles *h, const Iron_Type *t) {
    const void *object = h->object;
    h->object = NULL;
    bool yes = carries(h, t);
    h->object = object;
    return yes;
}

/* The parameters whose value holds handles. Which object such a one leads
 * to is a part of the way to it: whoever asks where the way starts is told
 * the parameter. */
static uint64_t handle_params(Handles *h) {
    uint64_t bits = 0;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, h->decl);
    if (s && s->has_self) bits |= slot_bit(0);
    Iron_Node **params = h->decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)h->decl)->params
                                                              : ((const Iron_MethodDecl *)h->decl)->params;
    int count = h->decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)h->decl)->param_count
                                                     : ((const Iron_MethodDecl *)h->decl)->param_count;
    for (int i = 0; i < count; i++) {
        const Iron_Type *t = params[i] && params[i]->kind == IRON_NODE_PARAM
                                 ? ((const Iron_Param *)params[i])->resolved_type : NULL;
        int slot = t && t->kind != IRON_TYPE_GENERIC_PARAM && holds_handles(h, t) ? iron_borrow_summary_slot(s, h->decl, i) : -1;
        if (slot >= 0 && slot < IRON_BORROW_HANDS_SLOTS - 1) bits |= slot_bit(slot);
    }
    return bits;
}

/* How often a loop turns. The elements of a list of handles are on the
 * way to what is written; for those only what picks the list counts. */
static uint64_t depends_on_loop(Handles *h, const Iron_ForStmt *f) {
    if (f->is_parallel) return BY_ANY;
    const Iron_Node *e = f->iterable;
    if (e && e->kind == IRON_NODE_ARRAY_LIT) return 0;
    if (!holds_handles(h, type_of(e))) return depends_on(h, e, true);
    if (e->kind != IRON_NODE_CALL && e->kind != IRON_NODE_METHOD_CALL) return depends_on(h, e, true) & ~handle_params(h);
    Call c;
    call_of(h, e, &c);
    uint64_t by = 0;
    for (ptrdiff_t i = 0; i < arrlen(c.args); i++) by |= depends_on(h, c.args[i].expr, true);
    arrfree(c.args);
    return by & ~handle_params(h);
}

/* What decides whether the statements in the scope run. */
static uint64_t depends_on_scope(Handles *h, int scope) {
    if (h->scopes[scope].judged) return h->scopes[scope].by;
    const Iron_Node *n = h->scopes[scope].node;
    if (!meet(h, n)) return 0;
    switch ((int)n->kind) {
        case IRON_NODE_IF: {
            const Iron_IfStmt *f = (const Iron_IfStmt *)n;
            uint64_t by = depends_on(h, f->condition, false);
            for (int i = 0; i < f->elif_count; i++) by |= depends_on(h, f->elif_conds[i], false);
            return by;
        }
        case IRON_NODE_WHILE:  return depends_on(h, ((const Iron_WhileStmt *)n)->condition, false);
        case IRON_NODE_FOR:    return depends_on_loop(h, (const Iron_ForStmt *)n);
        case IRON_NODE_MATCH:  return depends_on(h, ((const Iron_MatchStmt *)n)->subject, true);
        case IRON_NODE_MATCH_CASE: {
            const Iron_Node *p = ((const Iron_MatchCase *)n)->pattern;
            return !p || p->kind == IRON_NODE_PATTERN || p->kind == IRON_NODE_TYPE_ANNOTATION ? 0 : depends_on(h, p, true);
        }
        case IRON_NODE_BINARY: return depends_on(h, ((const Iron_BinaryExpr *)n)->left, false);
        default:               return 0;
    }
}

/* The outermost loop, or closure, around the node of that number, or -1. A
 * closure may be called from a loop. */
static int outer_loop(const Handles *h, int at) {
    int outer = -1;
    for (int i = scope_at(h, at, -1); i >= 0; i = h->scopes[i].up)
        if (h->scopes[i].kind != SCOPE_PLAIN) outer = i;
    return outer;
}

/* It is in the loop, and leaves more than that. */
static bool returns_from(const Handles *h, const Leave *l, int loop) {
    return loop >= 0 && in_scope(h, loop, l->seq) && (l->loop < 0 || h->scopes[l->loop].start < h->scopes[loop].start);
}

/* What decides whether a local is given the value of that number, as a part
 * of the question being answered: each loop is looked at once. */
static uint64_t depends_on_way_to(Handles *h, int at) {
    uint64_t by = 0;
    int outer = outer_loop(h, at);
    for (int i = scope_at(h, at, -1); i >= 0; i = h->scopes[i].up) {
        by |= depends_on_scope(h, i);
        if (h->scopes[i].kind == SCOPE_PLAIN || !meet(h, &h->scopes[i].node->kind)) continue;
        for (ptrdiff_t k = 0; k < arrlen(h->leaves); k++) {
            const Leave *l = &h->leaves[k];
            if (l->loop != i && (i != outer || !returns_from(h, l, outer))) continue;
            for (int j = scope_at(h, l->seq, -1); j != i; j = h->scopes[j].up) by |= depends_on_scope(h, j);
        }
    }
    return by;
}

/* The same as a question of its own. */
static uint64_t judge_scope(Handles *h, int scope) {
    if (!h->scopes[scope].judged) {
        hmfree(h->met);
        h->met = NULL;
        uint64_t by = depends_on_scope(h, scope);
        h->scopes[scope].by = by;
        h->scopes[scope].judged = true;
    }
    return h->scopes[scope].by;
}

/* What decides whether the node of that number runs: the conditions around
 * it, and those of a `return`, a `break` or a `continue` that would have
 * passed it by. `chosen`: of these, what may differ between the turns of a
 * loop around it, so that one turn has it and another has not. */
static Guards guards_at(Handles *h, int at) {
    Guards g = { 0, 0 };
    if (at == NOWHERE) return g;
    int outer = outer_loop(h, at);
    for (ptrdiff_t k = -1; k < arrlen(h->leaves); k++) {
        const Leave *l = k < 0 ? NULL : &h->leaves[k];
        int seq = l ? l->seq : at;
        bool same = outer >= 0 && (!l || returns_from(h, l, outer) || (l->loop >= 0 && in_scope(h, l->loop, at)));
        if (l && ((!same && l->loop >= 0) || (seq > at && (!same || l->goes_on)))) continue;
        for (int i = scope_at(h, seq, -1); i >= 0; i = h->scopes[i].up) {
            uint64_t by = judge_scope(h, i);
            g.all |= by & ~BY_COUNT;
            if (same && (by & (BY_COUNT | BY_ANY))) g.chosen |= by & ~BY_COUNT;
            if (i == outer) same = false;
        }
    }
    return g;
}

/* The way goes by the node of that number. */
static void add_guards(Handles *h, int at) {
    if (!h->way.fixed) return;
    Guards g = guards_at(h, at);
    h->way.chosen |= g.chosen;
    h->way.all |= g.all;
}

/* The way goes through a function whose other arguments decide. */
static void by_callee(Handles *h) {
    h->way.chosen |= BY_ANY;
    h->way.all |= BY_ANY;
}

/* A local, or a parameter. `inside`: what is read is behind the handle the
 * local is, when it is one. */
static uint64_t depends_on_binding(Handles *h, const Iron_Symbol *sym, bool handle, bool inside) {
    const Iron_Node *d = sym->decl_node;
    int slot = d->kind == IRON_NODE_PARAM || d == h->decl ? slot_of(h, sym) : -1;
    uint64_t by = slot_bit(slot);
    ptrdiff_t at = hmgeti(h->values, d);
    if (at < 0) return slot < 0 ? BY_ANY : by;
    if (!inside && !handle) inside = true;
    if (!meet(h, inside ? (const void *)sym : (const void *)((const char *)sym + 1))) return by;
    const Value *values = h->values[at].value;
    int given = 0;
    for (ptrdiff_t i = 0; i < arrlen(values); i++) {
        const Value *v = &values[i];
        if (v->name && sym->name && strcmp(v->name, sym->name) != 0) continue;
        bool behind = v->how != VALUE_WHOLE && v->how != VALUE_PART;
        if (behind && !inside && v->shared) continue;
        if (v->how == VALUE_CHANGED || v->global || !v->expr) return BY_ANY;
        given += !behind;
        by |= d->kind != IRON_NODE_FOR ? depends_on(h, v->expr, inside)
            : ((const Iron_ForStmt *)d)->is_parallel ? BY_ANY : depends_on(h, v->expr, true) | BY_COUNT;
        by |= depends_on_way_to(h, v->seq);
        if (behind) by |= BY_COUNT;
    }
    return given > 1 || (slot >= 0 && given) ? by | BY_COUNT : by;
}

/* Reads of a built-in value that give the same for the same arguments. */
static bool plain_read(const Iron_Node *recv, const char *m) {
    static const char *const names[] = { "len", "get", "get_unchecked", "get_or", "find", "contains", "has", "is_empty",
                                         "weak", "shared", "copy", "keys", "values", NULL };
    const Iron_Type *t = behind(type_of(recv));
    bool built_in = t && (t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_VIEW ||
                          iron_builtin_receiver_use(t, m) != IRON_RECEIVER_UNKNOWN || is_handle(type_of(recv)));
    if (is_handle(type_of(recv)) && t && t->kind != IRON_TYPE_ARRAY &&
        iron_builtin_receiver_use(t, m) == IRON_RECEIVER_UNKNOWN)
        built_in = strcmp(m, "weak") == 0 || strcmp(m, "shared") == 0;
    for (int i = 0; built_in && names[i]; i++)
        if (strcmp(names[i], m) == 0) return true;
    return false;
}

static bool is_null(const Iron_Node *e) { return e && e->kind == IRON_NODE_NULL_LIT; }

/* `inside`: also on what the handle it is leads to. */
static uint64_t depends_on(Handles *h, const Iron_Node *e, bool inside) {
    if (!e) return 0;
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT: case IRON_NODE_BOOL_LIT:
        case IRON_NODE_NULL_LIT: case IRON_NODE_COMPTIME:
            return 0;
        case IRON_NODE_INTERP_STRING: {
            uint64_t by = 0;
            for (int i = 0; i < ((const Iron_InterpString *)e)->part_count; i++)
                by |= depends_on(h, ((const Iron_InterpString *)e)->parts[i], true);
            return by;
        }
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            if (is_type_name(e)) return 0;
            if (!sym || !sym->decl_node) return BY_ANY;
            if (is_global(sym->decl_node)) return orders(type_of(e)) ? BY_ANY : 0;
            return depends_on_binding(h, sym, is_handle(type_of(e)), inside);
        }
        case IRON_NODE_FIELD_ACCESS: return depends_on(h, ((const Iron_FieldAccess *)e)->object, true);
        case IRON_NODE_INDEX:
            return depends_on(h, ((const Iron_IndexExpr *)e)->object, true) |
                   depends_on(h, ((const Iron_IndexExpr *)e)->index, true);
        case IRON_NODE_SLICE:
            return depends_on(h, ((const Iron_SliceExpr *)e)->object, true) |
                   depends_on(h, ((const Iron_SliceExpr *)e)->start, true) |
                   depends_on(h, ((const Iron_SliceExpr *)e)->end, true);
        case IRON_NODE_UNARY: return depends_on(h, ((const Iron_UnaryExpr *)e)->operand, inside);
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            if (is_null(b->left) || is_null(b->right)) {
                /* Whether a handle is there is a part of the way to it. */
                const Iron_Node *x = is_null(b->left) ? b->right : b->left;
                uint64_t by = depends_on(h, x, false);
                return is_handle(type_of(x)) ? by & ~handle_params(h) : by;
            }
            return depends_on(h, b->left, true) | depends_on(h, b->right, true);
        }
        case IRON_NODE_IS: return depends_on(h, ((const Iron_IsExpr *)e)->expr, true);
        case IRON_NODE_ARRAY_LIT: {
            uint64_t by = 0;
            for (int i = 0; i < ((const Iron_ArrayLit *)e)->element_count; i++)
                by |= depends_on(h, ((const Iron_ArrayLit *)e)->elements[i], true);
            return by;
        }
        case IRON_NODE_CALL: {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)e;
            const Iron_Ident *f = ce->callee && ce->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)ce->callee : NULL;
            if (!f || !f->name || !f->resolved_sym || f->resolved_sym->decl_node ||
                (strcmp(f->name, "range") != 0 && strcmp(f->name, "len") != 0 && strcmp(f->name, "min") != 0 &&
                 strcmp(f->name, "max") != 0))
                return BY_ANY;
            uint64_t by = 0;
            for (int i = 0; i < ce->arg_count; i++) by |= depends_on(h, ce->args[i], true);
            return by;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            if (is_type_name(mc->object) || orders(type_of(mc->object)) || !mc->method || !plain_read(mc->object, mc->method))
                return BY_ANY;
            uint64_t by = depends_on(h, mc->object, true);
            /* How many handles a list has is a part of the way to them. */
            if (strcmp(mc->method, "len") == 0 && holds_handles(h, type_of(mc->object))) by &= ~handle_params(h);
            for (int i = 0; i < mc->arg_count; i++) by |= depends_on(h, mc->args[i], true);
            return by;
        }
        default: return BY_ANY;
    }
}

/* ── Elements ────────────────────────────────────────────────────────────── */

/* A built-in method that gives an element of what it is called on, or all
 * of them, as they are. */
static bool gives_element(const Iron_Node *recv, const Iron_MethodCallExpr *mc) {
    static const char *const names[] = { "get", "get_unchecked", "get_or", "find", "copy", "values", NULL };
    if (!mc || !mc->method || iron_builtin_receiver_use(type_of(recv), mc->method) == IRON_RECEIVER_UNKNOWN) return false;
    for (int i = 0; names[i]; i++)
        if (strcmp(mc->method, names[i]) == 0) return true;
    return false;
}

static const Iron_Node *picked_from(const Iron_Node *pick) {
    if (pick->kind == IRON_NODE_INDEX) return ((const Iron_IndexExpr *)pick)->object;
    if (pick->kind == IRON_NODE_FOR) return ((const Iron_ForStmt *)pick)->iterable;
    return ((const Iron_MethodCallExpr *)pick)->object;
}

/* Does the function also reach an element of the same list in another way?
 * Which one it is may then be up to the turn: `if i == 0 { a[0] } else
 * { a[1] }`, `for x in a { if x.id == i { return x } }; return a[0]`. */
static bool picks_another(const Handles *h, const Iron_Node *list, const Iron_Node *index) {
    const Iron_Symbol *root = root_of(list);
    for (ptrdiff_t i = 0; i < arrlen(h->picks); i++) {
        const Iron_Node *p = h->picks[i];
        const Iron_Node *from = picked_from(p);
        const Iron_Symbol *other = root_of(from);
        if (root ? other != root : other != NULL) continue;
        const Iron_Node *at = NULL;
        if (p->kind == IRON_NODE_INDEX) {
            at = ((const Iron_IndexExpr *)p)->index;
        } else if (p->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)p;
            if (!gives_element(from, mc)) continue;
            at = mc->arg_count > 0 ? mc->args[0] : NULL;
        }
        if (at == index) continue;
        if (at && index && at->kind == IRON_NODE_INT_LIT && index->kind == IRON_NODE_INT_LIT &&
            strcmp(((const Iron_IntLit *)at)->value, ((const Iron_IntLit *)index)->value) == 0)
            continue;
        if (at && index && at->kind == IRON_NODE_IDENT && index->kind == IRON_NODE_IDENT &&
            ((const Iron_Ident *)at)->resolved_sym == ((const Iron_Ident *)index)->resolved_sym)
            continue;
        return true;
    }
    return false;
}

/* `e` reads or names an element, by an index or a built-in method, on a way
 * that is fixed so far: is it still? The way below it is then that of the
 * list. */
static bool element_on_way(Handles *h, const Iron_Node *e) {
    const Iron_Node *index = NULL, *list;
    h->way.elem = ELEM_NONE;
    if (e->kind == IRON_NODE_INDEX) {
        index = ((const Iron_IndexExpr *)e)->index;
        list = ((const Iron_IndexExpr *)e)->object;
    } else if (e->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
        list = mc->object;
        if (is_type_name(list) || !mc->method) return false;
        if (mc->arg_count == 0) {
            if (!gives_element(list, mc)) return false;
            h->way.elem = ELEM_EACH;
            return true;
        }
        index = mc->args[0];
    } else {
        return false;
    }
    if (!h->way.fixed) return false;
    hmfree(h->met);
    h->met = NULL;
    uint64_t by = depends_on(h, index, true);
    if (by & ~BY_COUNT) return false;
    add_guards(h, h->asked);
    if (by & BY_COUNT) return h->way.chosen == 0;
    if (h->way.all && picks_another(h, list, index)) return false;
    if (index->kind == IRON_NODE_INT_LIT) h->way.elem = strtol(((const Iron_IntLit *)index)->value, NULL, 0);
    return true;
}

/* ── Following a handle ──────────────────────────────────────────────────── */

static void ask(Handles *h, const Iron_Node *e, Ask what);

static void found(Handles *h, Origin o) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        Origin *f = &h->found[i];
        if (f->slot != o.slot || f->direct != o.direct) continue;
        if (o.slot >= 0) {
            if (f->shared == o.shared && f->fixed == o.fixed &&
                (f->field == o.field || (f->field && o.field && strcmp(f->field, o.field) == 0))) {
                f->every |= o.every;
                return;
            }
        } else if (f->global->decl == o.global->decl && strcmp(f->global->name, o.global->name) == 0) {
            f->fixed |= o.fixed;
            return;
        }
    }
    arrput(h->found, o);
}

/* Does no other parameter decide whether the way to the parameter is taken?
 * What the object of a handle holds is the same for all who have it. */
static bool on_every_call(Handles *h, int slot, bool own) {
    add_guards(h, h->asked);
    return h->way.fixed && (h->way.all & ~(own && slot < IRON_BORROW_HANDS_SLOTS - 1 ? slot_bit(slot) : 0)) == 0;
}

/* The global an identifier names, as a summary lists it. */
static void found_global(Handles *h, const Iron_Symbol *sym) {
    if (!sym->name || iron_borrow_global_is_guarded(sym->decl_node, sym->name)) return;
    for (ptrdiff_t i = 0; i < arrlen(h->named); i++)
        if (h->named[i]->decl == sym->decl_node && strcmp(h->named[i]->name, sym->name) == 0) {
            found(h, (Origin){ .slot = -1, .global = h->named[i], .fixed = h->way.fixed });
            return;
        }
    Iron_BorrowGlobal *g = calloc(1, sizeof(*g));
    if (!g) return;
    g->name = sym->name;
    g->decl = sym->decl_node;
    arrput(h->named, g);
    found(h, (Origin){ .slot = -1, .global = g, .fixed = h->way.fixed });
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

static bool first_time(Handles *h, const Iron_Node *decl, const char *name, const char *field, Ask what) {
    SeenKey k;
    memset(&k, 0, sizeof(k));
    k.decl = decl;
    k.name = name;
    k.field = field;
    k.ask = (int)what;
    k.seq = h->asked;
    k.fixed = h->way.fixed;
    k.below = h->way.fixed ? h->way.field : NULL;
    k.elem = h->way.fixed ? h->way.elem : ELEM_NONE;
    k.chosen = h->way.fixed ? h->way.chosen : 0;
    k.all = h->way.fixed ? h->way.all : 0;
    if (hmgeti(h->seen, k) >= 0) return false;
    hmput(h->seen, k, 1);
    return true;
}

static void ask_field(Handles *h, const Iron_Node *object, const char *field, Ask what);

/* The same question of a value that is not on a fixed way when `fixed` is
 * false; the way is as it was afterwards. */
static void ask_along(Handles *h, const Iron_Node *e, Ask what, bool fixed) {
    Way way = h->way;
    h->way.fixed = way.fixed && fixed;
    ask(h, e, what);
    h->way = way;
}

static void found_handed(Handles *h, const Iron_BorrowGlobal *g, bool fixed) {
    found(h, (Origin){ .slot = -1, .global = g, .fixed = h->way.fixed && fixed });
}

/* How many of the values say that what is in `field` (NULL: somewhere) of
 * the binding may not be what the binding was given: something was stored
 * there, or a call changed it. */
static int changed_since(const Handles *h, const Value *values, const char *name, const char *field) {
    int n = 0;
    for (ptrdiff_t i = 0; i < arrlen(values); i++) {
        const Value *v = &values[i];
        if (v->how != VALUE_INTO && v->how != VALUE_CHANGED) continue;
        if (v->name && name && strcmp(v->name, name) != 0) continue;
        if (field && v->field && strcmp(field, v->field) != 0) continue;
        /* The call that surely leaves a value in the field says so itself. */
        bool told = false;
        for (ptrdiff_t k = 0; field && v->how == VALUE_CHANGED && k < arrlen(values); k++)
            told = told || (values[k].how == VALUE_INTO && values[k].fixed && values[k].seq == v->seq &&
                            values[k].field && strcmp(values[k].field, field) == 0);
        n += !told && before(h, v->seq, h->now);
    }
    return n;
}

typedef struct { const Iron_Node *decl; const char *name; bool found; } Mention;

static bool mention_visit(Iron_Visitor *v, Iron_Node *n) {
    Mention *m = v->ctx;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (sym && sym->decl_node == m->decl && (!m->name || !sym->name || strcmp(m->name, sym->name) == 0))
        m->found = true;
    return !m->found;
}

/* `cur = cur.next` in a loop, also by way of another local (`val n =
 * cur.next`, `cur = n`): how far the binding has gone is not in the way, and
 * is up to a parameter. */
static bool walks(Handles *h, const Value *values, const Iron_Node *decl, const char *name) {
    for (ptrdiff_t i = 0; i < arrlen(values); i++) {
        const Value *v = &values[i];
        if (v->how != VALUE_WHOLE || !v->expr || scope_at(h, v->seq, SCOPE_LOOP) < 0) continue;
        if (v->name && name && strcmp(v->name, name) != 0) continue;
        Mention m = { decl, name, false };
        Iron_Visitor see = { &m, mention_visit, NULL };
        iron_ast_walk((Iron_Node *)v->expr, &see);
        const Iron_Symbol *by = root_of(v->expr);
        ptrdiff_t at = !m.found && by && by->decl_node != decl ? hmgeti(h->values, by->decl_node) : -1;
        for (ptrdiff_t k = 0; at >= 0 && !m.found && k < arrlen(h->values[at].value); k++)
            if (h->values[at].value[k].expr) iron_ast_walk((Iron_Node *)h->values[at].value[k].expr, &see);
        if (m.found && (guards_at(h, v->seq).chosen || h->way.chosen)) return true;
    }
    return false;
}

/* The binding still holds what it was given at `seq` unless a later value
 * took its place: what decides that is a guard of the way too. */
static void add_replaced(Handles *h, const Value *values, const char *name, int seq) {
    for (ptrdiff_t i = 0; h->way.fixed && i < arrlen(values); i++) {
        const Value *w = &values[i];
        if (w->how != VALUE_WHOLE || w->seq == seq || (name && w->name && strcmp(name, w->name) != 0)) continue;
        if (before(h, w->seq, h->asked) && (w->seq > seq || turns_back(h, w->seq, h->asked, seq))) add_guards(h, w->seq);
    }
}

/* `field`: only what is in that field of the binding is asked about. */
static void ask_values(Handles *h, const Iron_Node *decl, const char *name, const char *field, Ask what) {
    add_guards(h, h->asked);
    if (!first_time(h, decl, name, field, what)) return;
    ptrdiff_t at = hmgeti(h->values, decl);
    /* Whatever is stored in what a handle shares, the handle is the same. */
    int changed = at >= 0 && (field || what == ASK_WITHIN) ? changed_since(h, h->values[at].value, name, field) : 0;
    Way way = h->way;
    if (at >= 0 && way.fixed && walks(h, h->values[at].value, decl, name)) way.fixed = h->way.fixed = false;
    for (ptrdiff_t i = 0; at >= 0 && i < arrlen(h->values[at].value); i++, h->way = way) {
        Value v = h->values[at].value[i];
        if (v.how == VALUE_CHANGED || v.how == VALUE_DATA) continue;
        if (v.name && name && strcmp(v.name, name) != 0) continue;
        if (v.how == VALUE_INTO) {
            if (!field && what != ASK_WITHIN) continue;
            if (field && v.field && strcmp(field, v.field) != 0) continue;
            /* The object may have been given it after this name was read. */
            if (!before(h, v.seq, h->now)) continue;
            if (!field || !v.field || !v.fixed || changed != 1 ||
                !holds_at(h, h->values[at].value, name, v.seq, h->asked))
                h->way.fixed = false;
        } else if (!holds_at(h, h->values[at].value, name, v.seq, h->asked)) {
            continue;
        } else {
            add_replaced(h, h->values[at].value, name, v.seq);
            bool each = v.how == VALUE_PART && decl->kind == IRON_NODE_FOR && !((const Iron_ForStmt *)decl)->is_parallel &&
                        !h->way.chosen;
            if (changed || (v.how == VALUE_PART && !v.fixed && !each)) h->way.fixed = false;
            if (v.how == VALUE_PART) h->way.field = NULL;
            if (v.how == VALUE_PART) h->way.elem = each ? ELEM_EACH : ELEM_NONE;
        }
        int asked = h->asked;
        if (asked != NOWHERE) h->asked = v.seq;
        if (v.global) found_handed(h, v.global, false);
        else if (field && v.how == VALUE_WHOLE) ask_field(h, v.expr, field, what);
        else ask(h, v.expr, v.how == VALUE_WHOLE ? what : ASK_WITHIN);
        h->asked = asked;
    }
}

/* The field `field` of the value `object`. */
static void ask_field(Handles *h, const Iron_Node *object, const char *field, Ask what) {
    const Iron_Node *e = object;
    while (e && (e->kind == IRON_NODE_RC || e->kind == IRON_NODE_HEAP))
        e = e->kind == IRON_NODE_RC ? ((const Iron_RcExpr *)e)->inner : ((const Iron_HeapExpr *)e)->inner;
    if (e && e->kind == IRON_NODE_CONSTRUCT && ((const Iron_ConstructExpr *)e)->desugared)
        e = ((const Iron_ConstructExpr *)e)->desugared;
    else if (e && e->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)e)->desugared)
        e = ((const Iron_CallExpr *)e)->desugared;
    if (e && e->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (d && !is_global(d) && d != h->decl && !(d->kind == IRON_NODE_PARAM && slot_of(h, sym) >= 0)) {
            ask_values(h, d, sym->name, field, what);
            return;
        }
    }
    bool makes = e && (e->kind == IRON_NODE_CONSTRUCT ||
                       (e->kind == IRON_NODE_CALL && is_type_name(((const Iron_CallExpr *)e)->callee)));
    if (makes) {
        /* The `init` says under which field it stored what it was given. */
        Call c;
        call_of(h, e, &c);
        bool told = c.told && iron_borrow_summary_self_slot(c.s) == 0;
        for (ptrdiff_t i = 0; told && i < arrlen(c.args); i++) {
            const Iron_BorrowParamSummary *p = iron_borrow_summary_param(c.s, c.args[i].slot);
            if ((p->hands & slot_bit(0)) &&
                (!p->hands_field || *p->hands_field == '*' || strcmp(p->hands_field, field) == 0)) {
                Way way = h->way;
                h->way.field = NULL;
                h->way.elem = ELEM_NONE;
                if (!(p->fixed & IRON_BORROW_FIXED_EVERY(IRON_BORROW_FIXED_SELF))) by_callee(h);
                ask_along(h, c.args[i].expr, ASK_WITHIN,
                          (p->fixed & IRON_BORROW_FIXED_SELF) && p->hands_field && *p->hands_field != '*');
                h->way = way;
            }
        }
        for (int g = 0; told && g < c.s->handed_global_count; g++)
            if (c.s->handed_globals[g].hands & slot_bit(0)) {
                const Iron_BorrowGlobal *left = &c.s->handed_globals[g];
                found_handed(h, left, (left->fixed & IRON_BORROW_FIXED_SELF) && left->field &&
                                          strcmp(left->field, field) == 0);
            }
        arrfree(c.args);
        if (told) return;
    }
    Way way = h->way;
    h->way.field = field;
    h->way.elem = ELEM_NONE;
    ask(h, object, ASK_WITHIN);
    h->way = way;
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
    ptrdiff_t given = slot >= 0 ? hmgeti(h->values, d) : -1;
    if (slot >= 0 && (given < 0 || holds_at(h, h->values[given].value, sym->name, NOWHERE, h->asked)))
        found(h, (Origin){ .slot = slot, .field = h->way.field,
                           .every = on_every_call(h, slot, what == ASK_ITSELF && is_handle(t)),
                           .fixed = h->way.fixed && !(h->steps & slot_bit(slot)) && (given < 0 || what == ASK_ITSELF ||
                                                     !changed_since(h, h->values[given].value, sym->name, h->way.field)),
                           .shared = what == ASK_STORAGE ? 0
                                   : what == ASK_ITSELF && is_handle(t) ? IRON_BORROW_SHARED_OWN
                                                                        : IRON_BORROW_SHARED_WITHIN });
    ask_values(h, d, sym->name, NULL, what);
}

/* A write whose place names the parameter: the direct record has it, but
 * not that it is of one place. */
static void found_direct(Handles *h, const Iron_Symbol *sym) {
    int slot = h->way.fixed && !is_global(sym->decl_node) ? slot_of(h, sym) : -1;
    if (slot >= 0) found(h, (Origin){ .slot = slot, .fixed = true, .direct = true,
                                       .every = on_every_call(h, slot, false) });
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
            if (e->kind != IRON_NODE_FIELD_ACCESS) {
                h->way.fixed = h->way.fixed && element_on_way(h, e);
                h->way.field = NULL;
            }
            /* The nearest handle or pointer on the way in holds the place. */
            if (is_handle(type_of(in)) || is_pointer(type_of(in))) {
                /* `g.v`, `c.v` of a pointer `c`: the direct record has it,
                 * a parameter's handle excepted. */
                const Iron_Symbol *sym = in->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)in)->resolved_sym : NULL;
                bool direct = sym && (is_global(sym->decl_node) ||
                                      (is_pointer(type_of(in)) && slot_of(h, sym) >= 0));
                if (!direct || renamed) ask(h, in, is_handle(type_of(in)) ? ASK_ITSELF : ASK_STORAGE);
                else found_direct(h, sym);
                return;
            }
            e = in;
            continue;
        }
        if (e->kind != IRON_NODE_IDENT) return;
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        if (!sym) return;
        if (!renamed) {
            found_direct(h, sym);
            return;
        }
        if (is_global(sym->decl_node)) {
            found_global(h, sym);
        } else {
            int slot = slot_of(h, sym);
            if (slot >= 0) found(h, (Origin){ .slot = slot, .fixed = h->way.fixed, .every = on_every_call(h, slot, false) });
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

/* `func get() -> T`: its body does not know that what it returns is a
 * handle, so its summary has it as a part of the result. */
static bool returns_param_type(const Iron_Node *decl) {
    const Iron_Type *t = !decl ? NULL
                       : decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->resolved_return_type
                       : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->resolved_return_type
                                                             : NULL;
    t = bare(t);
    return t && t->kind == IRON_TYPE_GENERIC_PARAM;
}

static void ask_call(Handles *h, const Iron_Node *n, Ask what) {
    const Iron_Node *run = n->kind == IRON_NODE_CALL
                               ? iron_borrow_called_lambda(((const Iron_CallExpr *)n)->callee) : NULL;
    if (run && run->kind == IRON_NODE_LAMBDA) {
        ask_values(h, run, NULL, NULL, what);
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
        bool any = what == ASK_WITHIN || (what == ASK_ITSELF && returns_param_type(c.decl));
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
            uint64_t hands = iron_borrow_summary_param(c.s, c.args[i].slot)->hands;
            bool fixed = !makes && (iron_borrow_summary_param(c.s, c.args[i].slot)->fixed & IRON_BORROW_FIXED_RESULT);
            if (what == ASK_STORAGE && !makes && iron_borrow_summary_param(c.s, c.args[i].slot)->to_result)
                hands |= itself;
            Way before = h->way;
            if (i == 0 && c.recv && gives_element(c.recv, mc)) fixed = element_on_way(h, n);
            else if (!(iron_borrow_summary_param(c.s, c.args[i].slot)->fixed & IRON_BORROW_FIXED_EVERY(IRON_BORROW_FIXED_RESULT)))
                by_callee(h);
            if (hands & itself) {
                Way way = h->way;
                h->way.fixed = way.fixed && fixed && what != ASK_STORAGE;
                if (what == ASK_STORAGE) ask_storage(h, c.args[i].expr, true);
                else ask(h, c.args[i].expr, what);
                h->way = way;
            }
            h->way.field = NULL;   /* the callee's fields come before those of here */
            if (!makes && (hands & IRON_BORROW_HANDS_OUT_OF)) ask_along(h, c.args[i].expr, ASK_WITHIN, fixed);
            if ((hands & within) && any) ask_along(h, c.args[i].expr, ASK_WITHIN, fixed);
            h->way = before;
        }
        for (int g = 0; g < c.s->handed_global_count; g++)
            if ((c.s->handed_globals[g].hands & itself) ||
                ((c.s->handed_globals[g].hands & within) && any))
                found_handed(h, &c.s->handed_globals[g],
                             !makes && (c.s->handed_globals[g].fixed & IRON_BORROW_FIXED_RESULT));
    } else if (mc && c.recv && !c.decl && is_handle(type_of(c.recv)) && same_object_method(mc->method)) {
        ask(h, c.recv, what);
    } else if (what == ASK_STORAGE && c.recv) {
        /* `xs.view_mut()`: the storage of its receiver. */
        Way way = h->way;
        h->way.fixed = false;
        ask_storage(h, c.recv, true);
        h->way = way;
    } else {
        /* Built in, or not Iron: what comes out is some part of what goes
         * in. */
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
            Way way = h->way;
            bool fixed = i == 0 && c.recv && gives_element(c.recv, mc) && way.fixed && element_on_way(h, n);
            if (fixed) h->way.field = NULL;
            ask_along(h, c.args[i].expr, ASK_WITHIN, fixed);
            h->way = way;
        }
    }
    arrfree(c.args);
}

static void ask(Handles *h, const Iron_Node *e, Ask what) {
    if (!e) return;
    if (e->kind == IRON_NODE_SPAWN) {
        /* `val t = spawn ...`: what the task returned. */
        ask_values(h, e, NULL, NULL, what);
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
        case IRON_NODE_FIELD_ACCESS:
            ask_field(h, ((const Iron_FieldAccess *)e)->object, ((const Iron_FieldAccess *)e)->field, what);
            return;
        case IRON_NODE_INDEX: {
            Way way = h->way;
            bool fixed = way.fixed && element_on_way(h, e);
            h->way.field = NULL;
            ask_along(h, ((const Iron_IndexExpr *)e)->object, ASK_WITHIN, fixed);
            h->way = way;
            return;
        }
        case IRON_NODE_SLICE:        ask_along(h, ((const Iron_SliceExpr *)e)->object, what, false); return;
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            if (u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS && what != ASK_ITSELF)
                ask_storage(h, u->operand, true);
            bool address = u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS;
            if (what != ASK_STORAGE) ask_along(h, u->operand, address ? what : ASK_WITHIN, address);
            return;
        }
        case IRON_NODE_BINARY:
            ask_along(h, ((const Iron_BinaryExpr *)e)->left, what, true);
            ask_along(h, ((const Iron_BinaryExpr *)e)->right, what, true);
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
            if (sym && sym->decl_node) ask_values(h, sym->decl_node, sym->name, NULL, what);
            return;
        }
        case IRON_NODE_COMPTIME: ask(h, ((const Iron_ComptimeExpr *)e)->inner, what); return;
        /* A new object: only what it is made of is old. */
        case IRON_NODE_RC:
            if (what == ASK_WITHIN) ask_along(h, ((const Iron_RcExpr *)e)->inner, what, false);
            return;
        case IRON_NODE_HEAP:
            if (what == ASK_WITHIN) ask_along(h, ((const Iron_HeapExpr *)e)->inner, what, false);
            return;
        case IRON_NODE_ARRAY_LIT:
            for (int i = 0; what == ASK_WITHIN && i < ((const Iron_ArrayLit *)e)->element_count; i++) {
                Way way = h->way;
                h->way.elem = ELEM_NONE;
                ask_along(h, ((const Iron_ArrayLit *)e)->elements[i], what, way.elem == ELEM_EACH || way.elem == i);
                h->way = way;
            }
            return;
        case IRON_NODE_ENUM_CONSTRUCT:
            for (int i = 0; what == ASK_WITHIN && i < ((const Iron_EnumConstruct *)e)->arg_count; i++)
                ask_along(h, ((const Iron_EnumConstruct *)e)->args[i], what, false);
            return;
        default:
            return;
    }
}

static void begin(Handles *h, const void *object) {
    h->object = object;
    h->now = h->asked = h->seq;
    h->way = (Way){ .fixed = true, .elem = ELEM_NONE };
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

/* What was found is written. */
static void written(Handles *h) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        if (o->slot < 0) {
            if (h->write && o->global->decl)
                h->write(h->write_ctx, h->at, o->global->decl, o->global->name, o->fixed);
            if (!h->own) continue;
            if (iron_borrow_summary_add_renamed_write(h->own, o->global, o->fixed, h->decl, h->arena))
                h->changed = true;
            continue;
        }
        if (!h->own || o->slot >= h->own->param_count) continue;
        Iron_BorrowParamSummary *p = &h->own->params[o->slot];
        if (o->fixed) {
            uint8_t fixed = o->shared == 0 ? IRON_BORROW_FIXED_STORAGE
                          : o->shared == IRON_BORROW_SHARED_OWN ? IRON_BORROW_FIXED_OWN : IRON_BORROW_FIXED_WITHIN;
            uint16_t facts = o->every ? fixed | IRON_BORROW_FIXED_EVERY(fixed) : fixed;
            if (facts & ~p->fixed) {
                p->fixed |= facts;
                h->changed = true;
            }
            if (fixed == IRON_BORROW_FIXED_WITHIN && iron_borrow_summary_join_field(&p->fixed_field, o->field))
                h->changed = true;
        }
        if (o->direct) continue;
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

/* A built-in method that writes the element it is told, or hands out a view
 * to write any: two turns may each have their own. */
static bool writes_an_element(const char *m) {
    static const char *const names[] = { "set", "set_unchecked", "view_mut", "spare", NULL };
    for (int i = 0; m && names[i]; i++)
        if (strcmp(m, names[i]) == 0) return true;
    return false;
}

/* What a write says of the place it is given: nothing, that it is of the
 * same part of it each time, or that no other argument decides whether
 * there is one, either. */
typedef enum { WRITES_SOME, WRITES_ONE, WRITES_ONE_ALWAYS } Part;

static Part part_of(uint16_t facts, uint8_t fixed) {
    return !(facts & fixed) ? WRITES_SOME
         : facts & IRON_BORROW_FIXED_EVERY(fixed) ? WRITES_ONE_ALWAYS : WRITES_ONE;
}

static void begin_write(Handles *h, const void *object, Part part) {
    begin(h, object);
    h->way.fixed = part != WRITES_SOME;
    if (part == WRITES_ONE) by_callee(h);
}

static void write_storage(Handles *h, const Iron_Node *e, Part part) {
    begin_write(h, object_behind(type_of(e)), part);
    /* `g.bump()`, `poke(g)` for a pointer: recorded where the place names
     * the global. */
    const Iron_Node *place = e;
    while (place && place->kind == IRON_NODE_UNARY &&
           ((const Iron_UnaryExpr *)place)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        place = ((const Iron_UnaryExpr *)place)->operand;
    ask_storage(h, place, false);
    written(h);
}

static void write_place(Handles *h, const Iron_Node *place, Part part) {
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
    begin_write(h, object, part);
    ask_place(h, place, false);
    written(h);
}

static void write_given(Handles *h, const Iron_Node *e, uint8_t shared, const Iron_BorrowParamSummary *p);

/* By code that is not known. */
static void write_shared(Handles *h, const Iron_Node *e, uint8_t shared) { write_given(h, e, shared, NULL); }

/* `p`: the parameter it is given to, or NULL for one that is not known. */
static void write_given(Handles *h, const Iron_Node *e, uint8_t shared, const Iron_BorrowParamSummary *p) {
    if ((shared & IRON_BORROW_SHARED_OWN) && is_handle(type_of(e))) {
        begin_write(h, object_behind(type_of(e)), p ? part_of(p->fixed, IRON_BORROW_FIXED_OWN) : WRITES_SOME);
        ask(h, e, ASK_ITSELF);
        written(h);
    }
    if ((shared & IRON_BORROW_SHARED_WITHIN) || ((shared & IRON_BORROW_SHARED_OWN) && !is_handle(type_of(e)))) {
        Part part = p ? part_of(p->fixed, IRON_BORROW_FIXED_WITHIN) : WRITES_SOME;
        bool one = part != WRITES_SOME && p->fixed_field && *p->fixed_field != '*';
        begin_write(h, NULL, one ? WRITES_SOME : part);
        ask(h, e, ASK_WITHIN);
        written(h);
        if (!one) return;
        /* What is in that field, which the rest of the value is not. */
        begin_write(h, NULL, part);
        ask_field(h, e, p->fixed_field, ASK_WITHIN);
        for (ptrdiff_t i = arrlen(h->found) - 1; i >= 0; i--)
            if (!h->found[i].fixed) arrdel(h->found, i);
        written(h);
    }
}

/* A built-in method that writes the same part of what it is called on each
 * time: all of it, or an element that no parameter chooses. */
static bool writes_one(Handles *h, const Iron_Node *n) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (!writes_an_element(mc->method)) return true;
    begin(h, NULL);
    return strncmp(mc->method, "set", 3) == 0 && element_on_way(h, n);
}

static void call_writes(Handles *h, const Iron_Node *n) {
    Call c;
    call_of(h, n, &c);
    ptrdiff_t count = arrlen(c.args);
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && c.recv && !orders(type_of(c.recv))) {
        /* (a declared method is a callee: its summary is read below) */
        if (iron_builtin_receiver_use(type_of(c.recv), mc->method) == IRON_RECEIVER_CHANGED)
            write_storage(h, c.recv, writes_one(h, n) ? WRITES_ONE_ALWAYS : WRITES_SOME);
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
        if (i >= recv && is_var_param(c.decl, first + (int)i - recv)) write_place(h, x, part_of(p->fixed, IRON_BORROW_FIXED_STORAGE));
        else if ((iron_borrow_summary_writes_slot(c.s, slot) || p->changes) && !orders(type_of(x)))
            write_storage(h, x, i < recv && iron_native_method_changes_self(c.decl)
                                    ? WRITES_ONE_ALWAYS : part_of(p->fixed, IRON_BORROW_FIXED_STORAGE));
        if (p->shared_writes) write_given(h, x, p->shared_writes, p);
    }
    /* State that native code keeps for `self` is one place (#2446). The
     * change itself is recorded with the loans. */
    for (ptrdiff_t i = 0; iron_native_call_changes_self(h->table, h->decl, c.decl) && i < count; i++) {
        begin(h, NULL);
        ask_place(h, c.args[i].expr, false);
        for (ptrdiff_t k = arrlen(h->found) - 1; k >= 0; k--)
            if (!h->found[k].direct) arrdel(h->found, k);
        written(h);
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
                write_shared(h, c.args[i].expr, IRON_BORROW_SHARED_WITHIN);
    }
    arrfree(c.args);
}

static bool writes_visit(Iron_Visitor *v, Iron_Node *n) {
    Handles *h = v->ctx;
    h->seq++;
    h->at = n;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *target = ((const Iron_AssignStmt *)n)->target;
        if (target && target->kind != IRON_NODE_IDENT) {
            write_place(h, target, WRITES_ONE_ALWAYS);
        } else if (target && ((const Iron_Ident *)target)->resolved_sym) {
            begin(h, NULL);
            found_direct(h, ((const Iron_Ident *)target)->resolved_sym);
            written(h);
        }
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        call_writes(h, n);
    }
    return true;
}

/* ── What is handed on ───────────────────────────────────────────────────── */

/* `fixed`: what is said of a handle whose way here is fixed (0: nothing), and
 * for IRON_BORROW_FIXED_SELF the field it is left in. */
static void hand(Handles *h, uint64_t where, uint8_t fixed, const char *field) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        uint64_t bit = where == IRON_BORROW_HANDS_RESULT && o->slot >= 0 && o->shared == IRON_BORROW_SHARED_WITHIN
                           ? IRON_BORROW_HANDS_OUT_OF : where;
        if (o->slot < 0) {
            Iron_BorrowGlobal g = *o->global;
            g.hands = bit;
            g.fixed = 0;
            g.field = NULL;
            if (o->fixed && fixed) {
                g.fixed = fixed;
                g.field = fixed == IRON_BORROW_FIXED_SELF ? field : NULL;
            }
            if (iron_borrow_summary_hand_global(h->own, &g, h->arena)) h->changed = true;
        } else if (o->slot < h->own->param_count && !(h->own->params[o->slot].hands & bit)) {
            h->own->params[o->slot].hands |= bit;
            h->changed = true;
        }
        uint16_t facts = o->every ? fixed | IRON_BORROW_FIXED_EVERY(fixed) : fixed;
        if (o->fixed && o->slot >= 0 && o->slot < h->own->param_count && (facts & ~h->own->params[o->slot].fixed)) {
            h->own->params[o->slot].fixed |= facts;
            h->changed = true;
        }
    }
}

/* Can what `e` leads to hold a handle? Where a pointer that is handed on
 * leads is a fact of its own (`a>result`). */
static bool hands_on(Handles *h, const Iron_Type *t) {
    t = bare(t);
    if (t && t->kind == IRON_TYPE_PTR) return hands_on(h, t->ptr.pointee);
    if (t && t->kind == IRON_TYPE_VIEW) return hands_on(h, t->view.elem);
    return carries(h, t);
}

static void handed(Handles *h) {
    for (ptrdiff_t i = 0; i < arrlen(h->returns); i++) {
        const Iron_Node *e = h->returns[i];
        const Iron_Type *t = type_of(e);
        h->seq = h->return_seqs[i];
        /* A pointer is the way to its storage, a handle to its object. */
        if (is_pointer(t) || is_handle(t)) {
            begin(h, object_behind(t));
            ask(h, e, is_pointer(t) ? ASK_STORAGE : ASK_ITSELF);
            for (ptrdiff_t k = arrlen(h->found) - 1; is_pointer(t) && k >= 0; k--)
                if (h->found[k].slot >= 0) arrdel(h->found, k);
            hand(h, IRON_BORROW_HANDS_RESULT, IRON_BORROW_FIXED_RESULT, NULL);
        }
        begin(h, NULL);
        if (!hands_on(h, t)) continue;
        ask(h, e, ASK_WITHIN);
        hand(h, IRON_BORROW_HANDS_IN_RESULT, IRON_BORROW_FIXED_RESULT, NULL);
    }
    /* What is stored under a parameter. */
    h->seq = NOWHERE;
    for (ptrdiff_t i = 0; i < hmlen(h->values); i++) {
        const Iron_Node *d = h->values[i].key;
        if (d->kind != IRON_NODE_PARAM && d != h->decl) continue;
        Iron_Symbol sym;
        memset(&sym, 0, sizeof(sym));
        sym.decl_node = (Iron_Node *)d;
        int slot = slot_of(h, &sym);
        if (slot < 0) continue;
        bool self = slot == 0 && h->own->has_self;
        for (ptrdiff_t k = 0; k < arrlen(h->values[i].value); k++) {
            Value v = h->values[i].value[k];
            if (v.how == VALUE_CHANGED || v.how == VALUE_DATA) continue;
            begin(h, NULL);
            add_guards(h, v.seq);
            if (v.expr && !hands_on(h, type_of(v.expr))) continue;
            if (v.global) found(h, (Origin){ .slot = -1, .global = v.global });
            else ask(h, v.expr, ASK_WITHIN);
            for (ptrdiff_t f = arrlen(h->found) - 1; f >= 0; f--)
                if (h->found[f].slot == slot) arrdel(h->found, f);
            for (ptrdiff_t f = 0; self && f < arrlen(h->found); f++)
                if (h->found[f].slot >= 0 && h->found[f].slot < h->own->param_count &&
                    iron_borrow_summary_hand_field(&h->own->params[h->found[f].slot],
                                                   v.how == VALUE_INTO ? v.field : NULL))
                    h->changed = true;
            bool one = self && v.how == VALUE_INTO && v.fixed && v.field &&
                       changed_since(h, h->values[i].value, NULL, v.field) == 1;
            hand(h, slot_bit(slot), one ? IRON_BORROW_FIXED_SELF : 0, v.field);
        }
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
    h->seq = 0;
    h->scope = -1;
    h->object = NULL;
    iron_ast_walk(body, &values);
    spread(h);
    h->seq = 0;
    Iron_Visitor writes = { h, writes_visit, NULL };
    iron_ast_walk(body, &writes);
    if (h->own) handed(h);
    for (ptrdiff_t i = 0; i < hmlen(h->values); i++) arrfree(h->values[i].value);
    hmfree(h->values);
    arrfree(h->returns);
    arrfree(h->return_seqs);
    arrfree(h->scopes);
    arrfree(h->bodies);
    arrfree(h->leaves);
    arrfree(h->picks);
    hmfree(h->met);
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
