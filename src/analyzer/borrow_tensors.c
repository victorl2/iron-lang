/* borrow_tensors.c: tensors and modules that two threads use at once (#4184).
 *
 * A `Tensor` holds a handle to a number, and the numbers it stands for are
 * LibTorch's. Its type says that nothing in it is ever written, and most
 * methods only read; `t.add_(u)` writes. So the question "which object may
 * two threads write?" is asked here of the storage, not of the type:
 *
 *   who writes   a native entry says it (`//iron:summary writes-within(h)`
 *                in the library's `MlNative`), and borrow_handles.c carries
 *                it to every function that leads there (`shared_writes`);
 *   whose it is  `t.view(..)`, `t.detach()` and `m.parameters()` are other
 *                names of a storage, `t.mul(u)` is a new one. The entry says
 *                that too (`hands-part(h>result)`), and the summaries carry
 *                it (`hands`).
 *
 * A value is followed back to where its storage may have been made: a call
 * that makes one, a parameter, a global, a channel. Two uses are of one
 * storage only when they share such a place:
 *
 *   - a call that makes one is another storage than every other call, than
 *     a parameter and than a global: two tasks that each train a model of
 *     their own share nothing;
 *   - two parameters, or a parameter and a global, may be one: the function
 *     cannot tell them apart, as with two `shared` handles;
 *   - what a channel gives is what was sent on it, and a use of that by the
 *     sender counts when it comes after the send.
 *
 * The way there counts too (`Way`): two uses under one lock are ordered as
 * long as the guard is alive, a task that was awaited is over, and two
 * elements of a list are two tensors when each was made for the list. What a
 * callee does behind a lock or a channel of its parameter is in its summary
 * (`behind`, `behind_hands`; iron_tensors_behind finds it). */

#include "analyzer/borrow_tensors.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_builtins.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/channel_methods.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

typedef enum { FROM_CALL, FROM_PARAM, FROM_GLOBAL, FROM_CHANNEL, FROM_UNKNOWN } FromKind;
/* A lock by its place: `p.a` and `p.b` are two. */
typedef struct {
    const Iron_Node *root;     /* where the name of it starts; NULL: no lock */
    uint64_t         path;     /* the fields and the indices below that, or ANY_PATH */
    bool             read;     /* a read guard: others may hold it too */
} Lock;
#define ANY_PATH UINT64_MAX

/* How the value was reached from the use. */
typedef struct {
    Lock             lock;     /* under this lock, whose guard is alive at the use */
    bool             loose;    /* out of a lock whose guard is not */
    bool             kept;     /* by a name declared outside the innermost loop around the call */
    const Iron_Node *done;     /* as the result of this task */
    const Iron_Node *turn;     /* as the element this loop's turn picks, each made apart.. */
    const char      *nth;      /* ..or the element with this number.. */
    const Iron_Node *list;     /* ..of this list */
    int              side;     /* only what the value has in a lock, or only what it has beside one */
} Way;
enum { SIDE_ANY, SIDE_IN, SIDE_OPEN };
typedef struct {
    FromKind         kind;
    const Iron_Node *node;     /* the call, or the declaration */
    const char      *name;     /* of a global: a destructuring declares several */
    Way              way;
} From;

/* `kept`: it was put in the value, which is something else itself; `locked`:
 * behind a lock of it. */
typedef struct { const Iron_Node *expr; const char *name; bool kept, locked; } Given;
typedef struct { const Iron_Node *key; Given *value; } GivenMap;
typedef struct { const Iron_Node *key; const Iron_Node *value; } NodeMap;
typedef struct { const Iron_Node *key; int value; } NodeNumber;
typedef struct { const void *key; bool value; } TypeMemo;
typedef struct { const Iron_Node *channel, *value, *at; From *from; } Send;
typedef struct { const Iron_Node *key; } NodeSet;
typedef struct { const Iron_Node *key; int value; } ListMemo;
typedef struct { const Iron_Node *lambda; bool writes; } Ran;

struct Iron_Tensors {
    const Iron_Node            *decl;
    const Iron_BorrowSummaries *table;
    bool                        whole;     /* every implementation of an interface is in view */
    GivenMap                   *given;     /* stb_ds: declaration -> what it may be given, or have put in it */
    NodeMap                    *parent;    /* stb_ds */
    NodeNumber                 *order;     /* stb_ds: the place of a node in the text */
    TypeMemo                   *holds;     /* stb_ds */
    const Iron_Node           **around;    /* stb_ds, while the function is read */
    Send                       *sends;     /* stb_ds */
    bool                        sent;      /* `from` of each send is known */
    NodeSet                    *assigned;  /* stb_ds: declarations with an assignment to them or to a part */
    NodeSet                    *moved;     /* stb_ds: lists whose elements may change places */
    ListMemo                   *apart;     /* stb_ds: lists_apart */
    Ran                        *ran;       /* stb_ds: the lambdas of the use that is read */
    int                         count;
};

/* ── Types ───────────────────────────────────────────────────────────────── */

static const Iron_Type *type_of(const Iron_Node *e) {
    if (!e) return NULL;
    switch ((int)e->kind) {
        case IRON_NODE_SPAWN: case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: case IRON_NODE_PARAM:
        case IRON_NODE_PATTERN: case IRON_NODE_FOR: return NULL;
        default: return ((const Iron_ExprNode *)e)->resolved_type;
    }
}

static const Iron_Type *behind(const Iron_Type *t) {
    for (;;) {
        if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else if (t && t->kind == IRON_TYPE_WEAK_RC) t = t->weak_rc.inner;
        else return t;
    }
}

static bool is_named(const Iron_Type *t, const char *name) {
    t = behind(t);
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, name) == 0;
}

static bool is_sync(const Iron_Type *t, const char *name) {
    t = behind(t);
    return t && t->kind == IRON_TYPE_OBJECT && iron_sync_type(t) && (!name || strcmp(t->object.decl->name, name) == 0);
}

/* May a value of the type lead to a tensor? A closure and an interface value
 * may; whether they do is asked of the value. */
static bool holds_in(const Iron_Type *t, const void ***seen, int depth) {
    if (!t) return false;
    if (depth > 64) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC: case IRON_TYPE_INTERFACE: case IRON_TYPE_GENERIC_PARAM: return true;
        case IRON_TYPE_RC:       return holds_in(t->rc.inner, seen, depth + 1);
        case IRON_TYPE_WEAK_RC:  return holds_in(t->weak_rc.inner, seen, depth + 1);
        case IRON_TYPE_NULLABLE: return holds_in(t->nullable.inner, seen, depth + 1);
        case IRON_TYPE_ARRAY:    return holds_in(t->array.elem, seen, depth + 1);
        case IRON_TYPE_VIEW:     return holds_in(t->view.elem, seen, depth + 1);
        case IRON_TYPE_PTR:      return !t->ptr.is_unchecked && holds_in(t->ptr.pointee, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_in(t->tuple.elem_types[i], seen, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM: {
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            const void *key = t->enu.type_arg_count > 0 ? (const void *)t->enu.variant_payload_types
                                                        : (const void *)t->enu.decl;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == key) return false;
            arrput(*seen, key);
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (holds_in(t->enu.variant_payload_types[v][k], seen, depth + 1)) return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return false;
            if (iron_thread_native_decl(od)) return true;
            if (holds_in(t->object.elem, seen, depth + 1) || holds_in(t->object.elem2, seen, depth + 1)) return true;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return false;
            arrput(*seen, (const void *)od);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && holds_in(f->resolved_type, seen, depth + 1)) return true;
            }
            return false;
        }
        default: return false;
    }
}

static bool holds(Iron_Tensors *t, const Iron_Type *type) {
    if (!type) return false;
    ptrdiff_t at = hmgeti(t->holds, (const void *)type);
    if (at < 0) {
        const void **seen = NULL;
        bool yes = holds_in(type, &seen, 0);
        arrfree(seen);
        hmput(t->holds, (const void *)type, yes);
        return yes;
    }
    return t->holds[at].value;
}

/* Does it keep tensors behind a lock or in a channel? A closure and an
 * interface value do not say. */
static bool hides_in(const Iron_Type *t, const void ***seen, int depth, bool vague) {
    if (!t) return false;
    if (depth > 64) return vague;
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC: case IRON_TYPE_INTERFACE: case IRON_TYPE_GENERIC_PARAM: return vague;
        case IRON_TYPE_RC:       return hides_in(t->rc.inner, seen, depth + 1, vague);
        case IRON_TYPE_WEAK_RC:  return hides_in(t->weak_rc.inner, seen, depth + 1, vague);
        case IRON_TYPE_NULLABLE: return hides_in(t->nullable.inner, seen, depth + 1, vague);
        case IRON_TYPE_ARRAY:    return hides_in(t->array.elem, seen, depth + 1, vague);
        case IRON_TYPE_VIEW:     return hides_in(t->view.elem, seen, depth + 1, vague);
        case IRON_TYPE_PTR:      return !t->ptr.is_unchecked && hides_in(t->ptr.pointee, seen, depth + 1, vague);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (hides_in(t->tuple.elem_types[i], seen, depth + 1, vague)) return true;
            return false;
        case IRON_TYPE_ENUM: {
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            const void *key = t->enu.type_arg_count > 0 ? (const void *)t->enu.variant_payload_types
                                                        : (const void *)t->enu.decl;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == key) return false;
            arrput(*seen, key);
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (hides_in(t->enu.variant_payload_types[v][k], seen, depth + 1, vague)) return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return false;
            if (iron_sync_type(t)) {
                if (strcmp(od->name, "Mutex") != 0 && strcmp(od->name, "RWLock") != 0 && strcmp(od->name, "Channel") != 0)
                    return false;
                const void **in = NULL;
                bool yes = holds_in(t->object.elem, &in, 0);
                arrfree(in);
                return yes;
            }
            if (hides_in(t->object.elem, seen, depth + 1, vague) || hides_in(t->object.elem2, seen, depth + 1, vague)) return true;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return false;
            arrput(*seen, (const void *)od);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && hides_in(f->resolved_type, seen, depth + 1, vague)) return true;
            }
            return false;
        }
        default: return false;
    }
}

static bool hides(const Iron_Type *t) {
    const void **seen = NULL;
    bool yes = hides_in(t, &seen, 0, false);
    arrfree(seen);
    return yes;
}

/* The same, and true when the type does not say. */
static bool may_hide(const Iron_Type *t) {
    const void **seen = NULL;
    bool yes = !t || hides_in(t, &seen, 0, true);
    arrfree(seen);
    return yes;
}

bool iron_tensors_in(const Iron_Program *program) {
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++)
        if (program->decls[i] && program->decls[i]->kind == IRON_NODE_OBJECT_DECL &&
            iron_thread_native_decl((const Iron_ObjectDecl *)program->decls[i]))
            return true;
    return false;
}

/* ── Calls ───────────────────────────────────────────────────────────────── */

typedef struct { const Iron_Node *expr; const Iron_BorrowParamSummary *p; int slot; } Arg;
typedef struct {
    const Iron_Node          *decl;
    const Iron_BorrowSummary *s;
    /* The summary says what the call does with what it is given. */
    bool                      told;
    bool                      makes;     /* it builds a value of its arguments */
    const Iron_Node          *recv;
    Arg                      *args;      /* stb_ds, the receiver first */
    const Iron_Node          *runs;      /* a call of a function value: what it is, NULL: not in view */
    bool                      by_value;
    bool                      locks;     /* a method of a lock or its guard: it hands on what is kept there */
} Call;

static bool is_type_name(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_TYPE;
}

static bool is_call(const Iron_Node *n) {
    return n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT ||
           n->kind == IRON_NODE_ENUM_CONSTRUCT;
}

/* May the call run another body than the one in view? A method called through
 * an interface runs that of any type that implements it. */
static bool any_body(const Iron_Node *n, const Iron_Node *decl) {
    if (n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_Node *object = ((const Iron_MethodCallExpr *)n)->object;
    const Iron_Type *t = behind(type_of(object));
    return decl->kind != IRON_NODE_METHOD_DECL || !(is_type_name(object) || (t && t->kind == IRON_TYPE_OBJECT));
}

static void call_of(const Iron_Tensors *t, const Iron_Node *n, Call *c) {
    memset(c, 0, sizeof(*c));
    if (n->kind == IRON_NODE_ENUM_CONSTRUCT) {
        const Iron_EnumConstruct *ec = (const Iron_EnumConstruct *)n;
        c->makes = true;
        for (int i = 0; i < ec->arg_count; i++) arrput(c->args, ((Arg){ ec->args[i], NULL, -1 }));
        return;
    }
    c->decl = iron_borrow_call_target(t->table, n);
    if (!c->decl) c->decl = iron_borrow_bound_callee(n);
    c->s = c->decl ? iron_borrow_summary_of(t->table, c->decl) : NULL;
    bool sig = c->s && any_body(n, c->decl);
    c->told = c->s && !c->s->incomplete &&
              (sig ? t->whole
                   : !iron_borrow_decl_is_foreign(c->decl) || iron_origin_is_library_stub(c->decl->span.filename) ||
                         c->s->declared);
    if (!c->decl) c->by_value = iron_borrow_value_call(t->table, n, &c->runs);
    Iron_Node **args;
    int argc, skip = 0;
    if (n->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)n)->args;
        argc = ((const Iron_CallExpr *)n)->arg_count;
        c->makes = is_type_name(((const Iron_CallExpr *)n)->callee);
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)n)->args;
        argc = ((const Iron_ConstructExpr *)n)->arg_count;
        c->makes = true;
    } else {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        args = mc->args;
        argc = mc->arg_count;
        int self = c->s ? iron_borrow_summary_self_slot(c->s) : -1;
        if (!is_type_name(mc->object)) {
            c->recv = mc->object;
        } else if (argc > 0 && self >= 0 && c->decl->kind == IRON_NODE_METHOD_DECL &&
                   !((const Iron_MethodDecl *)c->decl)->is_static && !((const Iron_MethodDecl *)c->decl)->is_init) {
            c->recv = args[0];
            skip = 1;
        }
        c->locks = c->recv && is_sync(type_of(c->recv), NULL) && !is_sync(type_of(c->recv), "Channel");
        if (c->locks) c->told = false;
        if (c->recv) arrput(c->args, ((Arg){ c->recv, self >= 0 ? iron_borrow_summary_param(c->s, self) : NULL, self }));
    }
    bool names_type = n->kind == IRON_NODE_METHOD_CALL && is_type_name(((const Iron_MethodCallExpr *)n)->object);
    if ((c->makes || names_type) && !c->recv && is_sync(type_of(n), NULL)) {
        /* `Mutex(w)`: the lock keeps `w`. */
        c->locks = true;
        c->told = false;
    }
    int first = c->decl && c->decl->kind == IRON_NODE_METHOD_DECL
                    ? iron_method_recv_count((const Iron_MethodDecl *)c->decl) : 0;
    for (int i = skip; i < argc; i++) {
        if (!args[i]) continue;
        int slot = c->s ? iron_borrow_summary_slot(c->s, c->decl, first + i - skip) : -1;
        arrput(c->args, ((Arg){ args[i], slot >= 0 ? iron_borrow_summary_param(c->s, slot) : NULL, slot }));
    }
}

static uint64_t slot_bit(int slot) {
    return slot < 0 ? 0 : (uint64_t)1 << (slot < IRON_BORROW_HANDS_SLOTS ? slot : IRON_BORROW_HANDS_SLOTS - 1);
}

static const Iron_Node *lambda_of(const Iron_Node *e) {
    const Iron_Type *ft = type_of(e);
    if (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
    return ft && ft->kind == IRON_TYPE_FUNC ? iron_borrow_function_value(e) : NULL;
}

/* ── Reading the function ────────────────────────────────────────────────── */

static const Iron_Symbol *root_of(const Iron_Node *e) {
    while (e) {
        switch ((int)e->kind) {
            case IRON_NODE_IDENT:        return ((const Iron_Ident *)e)->resolved_sym;
            case IRON_NODE_FIELD_ACCESS: e = ((const Iron_FieldAccess *)e)->object; break;
            case IRON_NODE_INDEX:        e = ((const Iron_IndexExpr *)e)->object; break;
            case IRON_NODE_UNARY:        e = ((const Iron_UnaryExpr *)e)->operand; break;
            case IRON_NODE_METHOD_CALL:  e = is_type_name(((const Iron_MethodCallExpr *)e)->object)
                                             ? NULL : ((const Iron_MethodCallExpr *)e)->object; break;
            default:                     return NULL;
        }
    }
    return NULL;
}

static void give_as(Iron_Tensors *t, const Iron_Node *d, const Iron_Node *expr, const char *name, bool kept, bool locked) {
    if (!d || !expr) return;
    ptrdiff_t i = hmgeti(t->given, d);
    if (i < 0) {
        hmput(t->given, d, NULL);
        i = hmgeti(t->given, d);
    }
    arrput(t->given[i].value, ((Given){ expr, name, kept, locked }));
}

static void give(Iron_Tensors *t, const Iron_Node *d, const Iron_Node *expr, const char *name) {
    give_as(t, d, expr, name, false, false);
}

static bool is_guard_call(const Iron_Node *n);

static bool is_handle(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
}

/* Something is put in the value that `place` is, or is a part of. What a
 * name got as the handle of another value, or by a guard of its lock, is put
 * in that one too: `val q = p`, then `q.a = x`. `locked`: behind a lock. */
static void put_at(Iron_Tensors *t, const Iron_Node *place, const Iron_Node *expr, bool locked, int depth) {
    const Iron_Node *e = place;
    while (e && depth < 8) {
        const Iron_Node *next = NULL;
        switch ((int)e->kind) {
            case IRON_NODE_FIELD_ACCESS: next = ((const Iron_FieldAccess *)e)->object; break;
            case IRON_NODE_INDEX:        next = ((const Iron_IndexExpr *)e)->object; break;
            case IRON_NODE_UNARY:        next = ((const Iron_UnaryExpr *)e)->operand; break;
            case IRON_NODE_RC:           next = ((const Iron_RcExpr *)e)->inner; break;
            case IRON_NODE_METHOD_CALL:
                if (is_guard_call(e)) locked = true;
                next = is_type_name(((const Iron_MethodCallExpr *)e)->object) ? NULL : ((const Iron_MethodCallExpr *)e)->object;
                break;
            default: break;
        }
        /* A handle that the call was given may be in what it made. */
        Iron_Node *const *args = e->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)e)->args
                                 : e->kind == IRON_NODE_CONSTRUCT ? ((const Iron_ConstructExpr *)e)->args
                                 : e->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)e)->args : NULL;
        const int count = e->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)e)->arg_count
                          : e->kind == IRON_NODE_CONSTRUCT ? ((const Iron_ConstructExpr *)e)->arg_count
                          : e->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)e)->arg_count : 0;
        for (int i = 0; i < count; i++)
            if (args[i] && args[i] != expr && is_handle(type_of(args[i]))) put_at(t, args[i], expr, locked, depth + 1);
        if (next) {
            e = next;
            continue;
        }
        const Iron_Symbol *sym = e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d || expr == place) return;
        give_as(t, d, expr, NULL, true, locked);
        const Iron_ValDecl *val = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
        if (val && !val->is_global) e = val->init;
        else if (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global &&
                 (is_handle(type_of(((const Iron_VarDecl *)d)->init)) || is_sync(type_of(((const Iron_VarDecl *)d)->init), NULL)))
            e = ((const Iron_VarDecl *)d)->init;
        else if (d->kind == IRON_NODE_FOR) e = ((const Iron_ForStmt *)d)->iterable;
        else return;
        depth++;
    }
}

static void put_in(Iron_Tensors *t, const Iron_Node *place, const Iron_Node *expr) { put_at(t, place, expr, false, 0); }

static void give_pattern(Iron_Tensors *t, const Iron_Node *pattern, const Iron_Node *subject) {
    if (!pattern || pattern->kind != IRON_NODE_PATTERN) return;
    give(t, pattern, subject, NULL);
    const Iron_Pattern *p = (const Iron_Pattern *)pattern;
    for (int i = 0; p->nested_patterns && i < (int)arrlen(p->nested_patterns); i++)
        give_pattern(t, p->nested_patterns[i], subject);
}

/* The declaration a channel is named by, through `val`s that copy it. */
static const Iron_Node *channel_of(const Iron_Node *e) {
    const Iron_Node *d = NULL;
    for (int depth = 0; e && depth < 16; depth++) {
        const Iron_Symbol *sym = root_of(e);
        d = sym ? sym->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->is_global ||
            ((const Iron_ValDecl *)d)->binding_count)
            break;
        e = ((const Iron_ValDecl *)d)->init;
        if (!e || (e->kind != IRON_NODE_IDENT && e->kind != IRON_NODE_FIELD_ACCESS)) break;
    }
    return d;
}

static const Iron_Node *decl_of(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym ? sym->decl_node : NULL;
}

/* Does the function change one of its parameters in the caller's place? */
static bool takes_var(const Iron_Node *decl) {
    const bool method = decl->kind == IRON_NODE_METHOD_DECL;
    if (!method && decl->kind != IRON_NODE_FUNC_DECL) return true;
    Iron_Node *const *params = method ? ((const Iron_MethodDecl *)decl)->params : ((const Iron_FuncDecl *)decl)->params;
    const int count = method ? ((const Iron_MethodDecl *)decl)->param_count : ((const Iron_FuncDecl *)decl)->param_count;
    for (int i = 0; i < count; i++)
        if (params[i] && params[i]->kind == IRON_NODE_PARAM && ((const Iron_Param *)params[i])->is_var) return true;
    return false;
}

static int list_depth(const Iron_Type *t) {
    int n = 0;
    for (; t && (t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_VIEW); n++)
        t = t->kind == IRON_TYPE_ARRAY ? t->array.elem : t->view.elem;
    return n;
}

/* A list of handles to objects with a field that a tensor can be put in. */
static bool links(Iron_Tensors *t, const Iron_Type *list) {
    while (list && (list->kind == IRON_TYPE_ARRAY || list->kind == IRON_TYPE_VIEW))
        list = list->kind == IRON_TYPE_ARRAY ? list->array.elem : list->view.elem;
    const Iron_Type *o = behind(list);
    if (!is_handle(list) || !o || o->kind != IRON_TYPE_OBJECT || !o->object.decl || iron_sync_type(o)) return false;
    for (int i = 0; i < o->object.decl->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)o->object.decl->fields[i];
        if (f && f->is_var && holds(t, f->resolved_type)) return true;
    }
    return false;
}

static void read_call(Iron_Tensors *t, const Iron_Node *n) {
    Call c;
    call_of(t, n, &c);
    const ptrdiff_t count = arrlen(c.args);
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && c.recv && is_sync(type_of(c.recv), "Channel") && mc->method && iron_channel_sends(mc->method) &&
        mc->arg_count > 0) {
        arrput(t->sends, ((Send){ channel_of(c.recv), mc->args[0], n, NULL }));
    } else if (!c.told && c.recv) {
        /* `ts.push(x)`, `g.set(x)`: a built-in method may keep what it is given. */
        for (ptrdiff_t i = 1; i < count; i++)
            if (holds(t, type_of(c.args[i].expr))) put_at(t, c.recv, c.args[i].expr, c.locks, 0);
    }
    if (mc && c.recv && mc->method && iron_list_method_changes(mc->method) && strcmp(mc->method, "push") != 0 &&
        decl_of(c.recv))
        hmputs(t->moved, (NodeSet){ decl_of(c.recv) });
    for (ptrdiff_t i = c.recv ? 1 : 0; i < count; i++) {
        /* A `var` parameter is changed in its place, and `link(ps)` may make
         * two elements that are handles share what is in them. */
        if (decl_of(c.args[i].expr) && c.args[i].p && c.args[i].p->shared_writes && list_depth(type_of(c.args[i].expr)) &&
            links(t, type_of(c.args[i].expr)))
            hmputs(t->moved, (NodeSet){ decl_of(c.args[i].expr) });
        if (decl_of(c.args[i].expr) && decl_of(c.args[i].expr)->kind == IRON_NODE_VAR_DECL && !(c.decl && !takes_var(c.decl)))
            hmputs(t->moved, (NodeSet){ decl_of(c.args[i].expr) });
    }
    for (ptrdiff_t from = 0; c.told && from < count; from++)
        for (ptrdiff_t to = 0; to < count; to++)
            if (from != to && c.args[from].p && (c.args[from].p->hands & slot_bit(c.args[to].slot)))
                put_in(t, c.args[to].expr, c.args[from].expr);
    /* Behind a lock of another argument, or on its channel. */
    for (ptrdiff_t from = 0; c.told && from < count; from++)
        for (ptrdiff_t to = 0; c.args[from].p && c.args[from].p->behind_hands && to < count; to++) {
            if (from == to || !(c.args[from].p->behind_hands & slot_bit(c.args[to].slot))) continue;
            if (is_sync(type_of(c.args[to].expr), "Channel"))
                arrput(t->sends, ((Send){ channel_of(c.args[to].expr), c.args[from].expr, n, NULL }));
            else put_at(t, c.args[to].expr, c.args[from].expr, true, 0);
        }
    /* What a lambda is run with: anything the call has. */
    for (ptrdiff_t f = 0; f < count; f++) {
        const Iron_Node *l = lambda_of(c.args[f].expr);
        if (!l || l->kind != IRON_NODE_LAMBDA) continue;
        for (int p = 0; p < ((const Iron_LambdaExpr *)l)->param_count; p++)
            for (ptrdiff_t i = 0; i < count; i++)
                if (i != f && holds(t, type_of(c.args[i].expr)))
                    give(t, ((const Iron_LambdaExpr *)l)->params[p], c.args[i].expr, NULL);
    }
    if (c.runs && c.runs->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *l = (const Iron_LambdaExpr *)c.runs;
        for (ptrdiff_t i = c.recv ? 1 : 0, p = 0; i < count && p < l->param_count; i++, p++)
            give(t, l->params[p], c.args[i].expr, NULL);
    }
    arrfree(c.args);
}

static bool read_visit(Iron_Visitor *v, Iron_Node *n) {
    Iron_Tensors *t = v->ctx;
    hmput(t->order, (const Iron_Node *)n, t->count++);
    if (arrlen(t->around)) hmput(t->parent, (const Iron_Node *)n, arrlast(t->around));
    arrput(t->around, (const Iron_Node *)n);
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *d = (const Iron_ValDecl *)n;
            const Iron_ArrayLit *parts = d->binding_count && d->init && d->init->kind == IRON_NODE_ARRAY_LIT &&
                                         ((const Iron_ArrayLit *)d->init)->element_count == d->binding_count
                                             ? (const Iron_ArrayLit *)d->init : NULL;
            if (!d->binding_count) give(t, n, d->init, NULL);
            for (int i = 0; i < d->binding_count; i++)
                if (d->binding_names[i]) give(t, n, parts ? parts->elements[i] : d->init, d->binding_names[i]);
            break;
        }
        case IRON_NODE_VAR_DECL: give(t, n, ((const Iron_VarDecl *)n)->init, NULL); break;
        case IRON_NODE_FOR:      give(t, n, ((const Iron_ForStmt *)n)->iterable, NULL); break;
        case IRON_NODE_MATCH: {
            const Iron_MatchStmt *m = (const Iron_MatchStmt *)n;
            for (int i = 0; i < m->case_count; i++)
                if (m->cases[i] && m->cases[i]->kind == IRON_NODE_MATCH_CASE)
                    give_pattern(t, ((const Iron_MatchCase *)m->cases[i])->pattern, m->subject);
            break;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_Symbol *sym = root_of(((const Iron_AssignStmt *)n)->target);
            if (sym && sym->decl_node) hmputs(t->assigned, (NodeSet){ sym->decl_node });
            if (holds(t, type_of(((const Iron_AssignStmt *)n)->value)))
                put_in(t, ((const Iron_AssignStmt *)n)->target, ((const Iron_AssignStmt *)n)->value);
            break;
        }
        case IRON_NODE_RETURN:
            /* What a task or a lambda gives back. */
            for (ptrdiff_t i = arrlen(t->around) - 1; i >= 0; i--)
                if (t->around[i]->kind == IRON_NODE_SPAWN || t->around[i]->kind == IRON_NODE_LAMBDA) {
                    give(t, t->around[i], ((const Iron_ReturnStmt *)n)->value, NULL);
                    break;
                }
            break;
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT: read_call(t, n); break;
        default: break;
    }
    return true;
}

static void read_post(Iron_Visitor *v, Iron_Node *n) {
    Iron_Tensors *t = v->ctx;
    if (arrlen(t->around) && arrlast(t->around) == n) (void)arrpop(t->around);
}

Iron_Tensors *iron_tensors_read(const Iron_Node *decl, const Iron_Program *program,
                                const Iron_BorrowSummaries *table) {
    Iron_Tensors *t = calloc(1, sizeof(*t));
    if (!t) iron_oom_abort("tensor uses");
    t->decl = decl;
    t->table = table;
    t->whole = iron_borrow_whole_program(program);
    Iron_Visitor v = { t, read_visit, read_post };
    iron_ast_walk((Iron_Node *)decl, &v);
    arrfree(t->around);
    return t;
}

void iron_tensors_free(Iron_Tensors *t) {
    if (!t) return;
    for (ptrdiff_t i = 0; i < hmlen(t->given); i++) arrfree(t->given[i].value);
    for (ptrdiff_t i = 0; i < arrlen(t->sends); i++) arrfree(t->sends[i].from);
    hmfree(t->given);
    hmfree(t->parent);
    hmfree(t->order);
    hmfree(t->holds);
    hmfree(t->assigned);
    hmfree(t->moved);
    hmfree(t->apart);
    arrfree(t->ran);
    arrfree(t->sends);
    free(t);
}

/* ── Where a storage was made ────────────────────────────────────────────── */

typedef struct { const Iron_Node *node; uint64_t name; Way way; } Met;
typedef struct { Met key; } MetSet;
typedef struct {
    Iron_Tensors    *t;
    From            *found;   /* stb_ds */
    MetSet          *met;     /* stb_ds */
    const Iron_Node *use;     /* the value that is used: is the guard alive there? NULL: elsewhere */
    Way              way;
    bool             itself;  /* not what was put in it */
} Origins;

static uint64_t text_hash(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; s && *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ull;
    return h;
}

static bool is_global(const Iron_Node *d);
static bool is_loop(const Iron_Node *n) { return n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_WHILE; }

static const Iron_Node *loop_around(Iron_Tensors *t, const Iron_Node *n) {
    for (n = hmget(t->parent, n); n; n = hmget(t->parent, n))
        if (is_loop(n)) return n;
    return NULL;
}

static bool is_within(Iron_Tensors *t, const Iron_Node *n, const Iron_Node *outer) {
    for (; n; n = hmget(t->parent, n))
        if (n == outer) return true;
    return false;
}

static bool same_way(const Way *a, const Way *b) {
    return a->lock.root == b->lock.root && a->lock.path == b->lock.path && a->lock.read == b->lock.read &&
           a->loose == b->loose && a->done == b->done && a->turn == b->turn && a->nth == b->nth && a->list == b->list && a->side == b->side;
}

static void add_from(Origins *o, FromKind kind, const Iron_Node *node, const char *name) {
    From f = { kind, node, name, o->way };
    if (kind == FROM_CHANNEL || kind == FROM_UNKNOWN) f.way.side = SIDE_ANY;
    for (ptrdiff_t i = 0; i < arrlen(o->found); i++) {
        From *g = &o->found[i];
        if (g->kind == f.kind && g->node == f.node && same_way(&g->way, &f.way) &&
            (g->name == f.name || (g->name && f.name && strcmp(g->name, f.name) == 0))) {
            g->way.kept = g->way.kept || f.way.kept;
            return;
        }
    }
    arrput(o->found, f);
}

static void origins(Origins *o, const Iron_Node *e);
static From *origins_at(Iron_Tensors *t, const Iron_Node *e, const Iron_Node *use, bool itself);

static bool first_time(Origins *o, const Iron_Node *n, const char *name) {
    MetSet m;
    memset(&m, 0, sizeof(m));
    m.key.node = n;
    m.key.name = name ? text_hash(name) : 0;
    /* (member by member: the padding of a copy is not known) */
    m.key.way.lock.root = o->way.lock.root;
    m.key.way.lock.path = o->way.lock.path;
    m.key.way.lock.read = o->way.lock.read;
    m.key.way.loose = o->way.loose;
    m.key.way.kept = o->way.kept;
    m.key.way.done = o->way.done;
    m.key.way.turn = o->way.turn;
    m.key.way.nth = o->way.nth;
    m.key.way.list = o->way.list;
    m.key.way.side = o->way.side;
    if (hmgeti(o->met, m.key) >= 0) return false;
    hmputs(o->met, m);
    return true;
}

/* ── Locks ── */

/* The place of the lock `e`: where its name starts, through `val`s that copy
 * it, and the fields below. False when an index or an assignment makes it
 * another one from time to time. */
static bool lock_place(Iron_Tensors *t, const Iron_Node *e, Lock *lock) {
    uint64_t path = 0;
    for (int depth = 0; e && depth < 32; depth++) {
        switch ((int)e->kind) {
            case IRON_NODE_FIELD_ACCESS:
                path = (path ^ text_hash(((const Iron_FieldAccess *)e)->field)) * 1099511628211ull;
                e = ((const Iron_FieldAccess *)e)->object;
                break;
            case IRON_NODE_INDEX: {
                const Iron_Node *i = ((const Iron_IndexExpr *)e)->index;
                if (!i || i->kind != IRON_NODE_INT_LIT) return false;
                path = (path ^ text_hash(((const Iron_IntLit *)i)->value)) * 1099511628213ull;
                e = ((const Iron_IndexExpr *)e)->object;
                break;
            }
            case IRON_NODE_IDENT: {
                const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
                const Iron_Node *d = sym ? sym->decl_node : NULL;
                if (!d || (hmgeti(t->assigned, d) >= 0 && (path || d->kind != IRON_NODE_VAL_DECL))) return false;
                if (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global &&
                    !((const Iron_ValDecl *)d)->binding_count) {
                    const Iron_Node *from = ((const Iron_ValDecl *)d)->init;
                    if (from && (from->kind == IRON_NODE_IDENT || from->kind == IRON_NODE_FIELD_ACCESS ||
                                 from->kind == IRON_NODE_INDEX)) {
                        e = from;
                        break;
                    }
                }
                if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count)
                    path = (path ^ text_hash(sym->name)) * 1099511628211ull;
                lock->root = d;
                lock->path = path == ANY_PATH ? 0 : path;
                return true;
            }
            default: return false;
        }
    }
    return false;
}

static bool is_statement(const Iron_Node *n) {
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: case IRON_NODE_IF: case IRON_NODE_WHILE: case IRON_NODE_FOR: case IRON_NODE_MATCH:
        case IRON_NODE_MATCH_CASE: case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: case IRON_NODE_ASSIGN:
        case IRON_NODE_RETURN: case IRON_NODE_DEFER: case IRON_NODE_SPAWN: case IRON_NODE_LAMBDA: return true;
        default: return false;
    }
}

/* Is the guard that the call `guard` makes alive where `use` is? A named one
 * is until the end of its block, another until the end of its expression;
 * and a task or a closure in between does not hold it. */
static bool is_held(Iron_Tensors *t, const Iron_Node *guard, const Iron_Node *use) {
    if (!use) return false;
    const Iron_Node *until = guard, *p = hmget(t->parent, guard);
    if (p && (p->kind == IRON_NODE_VAL_DECL || p->kind == IRON_NODE_VAR_DECL)) {
        if (hmget(t->order, use) < hmget(t->order, guard) || hmgeti(t->assigned, p) >= 0) return false;
        until = hmget(t->parent, p);
    } else {
        while (p && !is_statement(p)) {
            until = p;
            p = hmget(t->parent, p);
        }
    }
    for (const Iron_Node *n = use; n; n = hmget(t->parent, n)) {
        if (n == until) return true;
        if ((n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA ||
             (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel)) && !is_within(t, guard, n))
            return false;
    }
    return false;
}

/* `m.lock()`, `r.read()`: a guard. */
static bool is_guard_call(const Iron_Node *n) {
    const Iron_Type *t = type_of(n);
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return is_sync(t, "MutexGuard") || is_sync(t, "RWReadGuard") || is_sync(t, "RWWriteGuard");
}

static bool same_lock(const Lock *a, const Lock *b) {
    return a->root && a->root == b->root && (a->path == b->path || a->path == ANY_PATH || b->path == ANY_PATH);
}

/* ── Elements ── */

/* Is each element of the list a tensor of its own? Every value it is given
 * was made for it: by a call in the turn of the loop that puts it there. */
static bool list_apart(Iron_Tensors *t, const Iron_Node *d, const Iron_Type *type) {
    if (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL) || is_global(d) ||
        hmgeti(t->moved, d) >= 0)
        return false;
    ptrdiff_t at = hmgeti(t->apart, d);
    if (at >= 0) return t->apart[at].value == 1;
    hmput(t->apart, d, 0); /* (while it is being asked: no) */
    ptrdiff_t given = hmgeti(t->given, d);
    const Iron_Node **values = NULL, **made = NULL;
    bool apart = given >= 0;
    for (ptrdiff_t i = 0; apart && i < arrlen(t->given[given].value); i++) {
        const Given *g = &t->given[given].value[i];
        if (g->expr->kind != IRON_NODE_ARRAY_LIT) {
            /* (`ts = us`: elements that nothing is known of) */
            if (g->kept && list_depth(type_of(g->expr)) < list_depth(type)) arrput(values, g->expr);
            else apart = false;
            continue;
        }
        for (int k = 0; k < ((const Iron_ArrayLit *)g->expr)->element_count; k++)
            arrput(values, ((const Iron_ArrayLit *)g->expr)->elements[k]);
    }
    for (ptrdiff_t i = 0; apart && i < arrlen(values); i++) {
        const Iron_Node *loop = loop_around(t, values[i]);
        From *from = origins_at(t, values[i], NULL, false);
        ptrdiff_t before = arrlen(made);
        apart = arrlen(from) > 0;
        for (ptrdiff_t k = 0; apart && k < arrlen(from); k++) {
            apart = from[k].kind == FROM_CALL && !from[k].way.kept && !from[k].way.list &&
                    (!loop || is_within(t, from[k].node, loop));
            for (ptrdiff_t m = 0; apart && m < before; m++) apart = made[m] != from[k].node;
            arrput(made, from[k].node);
        }
        arrfree(from);
    }
    arrfree(values);
    arrfree(made);
    hmput(t->apart, d, apart ? 1 : 0);
    return apart;
}

static bool is_range(const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_CALL) return false;
    const Iron_Node *f = ((const Iron_CallExpr *)e)->callee;
    const Iron_Ident *id = f && f->kind == IRON_NODE_IDENT ? (const Iron_Ident *)f : NULL;
    return id && id->name && strcmp(id->name, "range") == 0 && (!id->resolved_sym || !id->resolved_sym->decl_node);
}

/* `ts[i]`, where the loop counts `i`: the loop. */
static const Iron_Node *counted_by(const Iron_Node *index) {
    const Iron_Node *loop = decl_of(index);
    return loop && loop->kind == IRON_NODE_FOR && is_range(((const Iron_ForStmt *)loop)->iterable) ? loop : NULL;
}

/* `ts[2]`: the number, when it is written in the one way that two of them
 * can be compared in. */
static const char *number_of(const Iron_Node *index) {
    const char *n = index && index->kind == IRON_NODE_INT_LIT ? ((const Iron_IntLit *)index)->value : NULL;
    return n && n[strspn(n, "0123456789")] == '\0' && (n[0] != '0' || !n[1]) ? n : NULL;
}

static void pick(Origins *o, const Iron_Node *loop, const char *nth, const Iron_Node *list) {
    const Iron_Node *d = decl_of(list);
    if ((!loop && !nth) || o->way.list || !list_apart(o->t, d, type_of(list))) return;
    o->way.turn = loop;
    o->way.nth = nth;
    o->way.list = d;
}

static void given_origins(Origins *o, const Iron_Node *d, const char *name) {
    ptrdiff_t at = hmgeti(o->t->given, d);
    for (ptrdiff_t i = 0; at >= 0 && i < arrlen(o->t->given[at].value); i++) {
        const Given *g = &o->t->given[at].value[i];
        if (g->name && name && strcmp(g->name, name) != 0) continue;
        if (g->kept && o->itself) continue;
        const Way way = o->way;
        if (g->locked && way.side == SIDE_OPEN) continue;
        if (g->locked) o->way.side = SIDE_ANY;
        /* A name from outside the loop that its value was made in keeps
         * it for the next turn. */
        const Iron_Node *loop = loop_around(o->t, g->expr);
        if (loop && d != loop && !is_within(o->t, d, loop)) o->way.kept = true;
        origins(o, g->expr);
        o->way = way;
    }
}

static bool own_param(const Iron_Tensors *t, const Iron_Node *d) {
    const Iron_Node *fn = t->decl;
    bool method = fn->kind == IRON_NODE_METHOD_DECL;
    Iron_Node *const *params = method ? ((const Iron_MethodDecl *)fn)->params : ((const Iron_FuncDecl *)fn)->params;
    int count = method ? ((const Iron_MethodDecl *)fn)->param_count : ((const Iron_FuncDecl *)fn)->param_count;
    for (int i = 0; i < count; i++)
        if (params[i] == d) return true;
    return false;
}

static bool is_global(const Iron_Node *d) {
    return (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
           (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global);
}

static const Iron_Node *channel_of_symbol(const Iron_Symbol *sym) {
    const Iron_Node *d = sym->decl_node;
    const Iron_Node *from = d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count
                                ? ((const Iron_ValDecl *)d)->init : NULL;
    return from && (from->kind == IRON_NODE_IDENT || from->kind == IRON_NODE_FIELD_ACCESS) ? channel_of(from) : d;
}

static void symbol_origins(Origins *o, const Iron_Symbol *sym, const Iron_Type *type) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || sym->sym_kind == IRON_SYM_FUNCTION || sym->sym_kind == IRON_SYM_TYPE) return;
    if (is_sync(type, "Channel")) add_from(o, FROM_CHANNEL, d == o->t->decl || own_param(o->t, d) ? d : channel_of_symbol(sym), NULL);
    if (is_global(d)) {
        add_from(o, FROM_GLOBAL, d, sym->name);
        if (first_time(o, d, sym->name)) given_origins(o, d, sym->name);
        return;
    }
    if (!first_time(o, d, sym->name)) return;
    const Way way = o->way;
    if (d->kind == IRON_NODE_FOR) pick(o, d, NULL, ((const Iron_ForStmt *)d)->iterable);
    /* (`self` is declared by the method itself) */
    if (d == o->t->decl || own_param(o->t, d)) add_from(o, FROM_PARAM, d, sym->name);
    else if (hmgeti(o->t->given, d) < 0) add_from(o, FROM_UNKNOWN, d, NULL);
    given_origins(o, d, sym->name);
    o->way = way;
}

static void function_origins(Origins *o, const Iron_Node *f) {
    if (!f || f->kind == IRON_NODE_FUNC_DECL) return;
    if (f->kind != IRON_NODE_LAMBDA) {
        add_from(o, FROM_UNKNOWN, f, NULL);
        return;
    }
    const Iron_LambdaExpr *l = (const Iron_LambdaExpr *)f;
    for (int i = 0; i < l->capture_count; i++) {
        const Iron_Symbol *sym = l->captures[i].sym;
        const Iron_Type *ct = l->captures[i].type ? l->captures[i].type : sym ? sym->type : NULL;
        const Way way = o->way;
        if (sym && holds(o->t, ct)) symbol_origins(o, sym, ct);
        o->way = way;
    }
}

/* What a function value gives back of what it is given. */
static void given_back(Origins *o, const Iron_Node *f, const Call *c) {
    if (f->kind == IRON_NODE_LAMBDA) {
        if (first_time(o, f, "()")) given_origins(o, f, NULL);
        return;
    }
    if (f->kind != IRON_NODE_FUNC_DECL) {
        add_from(o, FROM_UNKNOWN, f, NULL);
        return;
    }
    const Iron_BorrowSummary *s = iron_borrow_summary_of(o->t->table, f);
    bool back = !s || s->incomplete;
    for (int i = 0; s && i < s->param_count; i++)
        back = back || ((s->params[i].hands | s->params[i].behind_hands) &
                        (IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_IN_RESULT | IRON_BORROW_HANDS_OUT_OF));
    const Way way = o->way;
    for (ptrdiff_t i = 0; back && i < arrlen(c->args); i++) {
        const Iron_Type *t = type_of(c->args[i].expr);
        if (t && t->kind != IRON_TYPE_FUNC) origins(o, c->args[i].expr);
        o->way = way;
    }
}

static void call_origins(Origins *o, const Iron_Node *n) {
    if (!first_time(o, n, NULL)) return;
    Call c;
    call_of(o->t, n, &c);
    const ptrdiff_t count = arrlen(c.args);
    const Way way = o->way;
    const char *method = n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->method : NULL;
    const Iron_Type *of = c.recv ? behind(type_of(c.recv)) : NULL;
    const bool list = of && of->kind == IRON_TYPE_ARRAY;
    bool all = false;
    if (c.recv && is_sync(type_of(c.recv), "Channel")) {
        add_from(o, FROM_CHANNEL, channel_of(c.recv), NULL);
    } else if (c.by_value) {
        if (c.runs && c.runs->kind == IRON_NODE_LAMBDA) {
            if (first_time(o, c.runs, "()")) given_origins(o, c.runs, NULL);
        } else {
            add_from(o, FROM_UNKNOWN, n, NULL);
            all = true;
        }
    } else if (c.told && !(c.makes && c.s->declared)) {
        const uint64_t out = c.makes ? slot_bit(iron_borrow_summary_self_slot(c.s))
                                     : IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_IN_RESULT | IRON_BORROW_HANDS_OUT_OF;
        /* `ts.filter(f)`, `ts.last()`: elements, whatever the list's own
         * code shows of it; `ts.map(f)`: what `f` gives. */
        const bool maps = method && strstr(method, "map");
        add_from(o, FROM_CALL, n, NULL);
        for (ptrdiff_t i = 0; i < count; i++) {
            const Iron_Node *f = lambda_of(c.args[i].expr);
            if (f) given_back(o, f, &c);
            const Iron_BorrowParamSummary *p = c.args[i].p;
            if ((p && (p->hands & out)) || (list && i == 0 && !maps)) origins(o, c.args[i].expr);
            o->way = way;
            if (!p || !(p->behind_hands & out)) continue;
            /* A tensor went in a lock of the result. Of an argument with a
             * lock of its own it may as well have come out of that one. */
            if (way.side == SIDE_OPEN && !may_hide(type_of(c.args[i].expr))) continue;
            o->way.side = SIDE_ANY;
            o->way.loose = true;
            origins(o, c.args[i].expr);
            o->way = way;
        }
        for (int g = 0; g < c.s->handed_global_count; g++)
            if (c.s->handed_globals[g].hands & out)
                add_from(o, FROM_GLOBAL, c.s->handed_globals[g].decl, c.s->handed_globals[g].name);
        if (c.s->runs_unknown && !list) all = true;
    } else {
        /* Built in, a value made of its parts, or not in view: some of what
         * goes in. */
        all = true;
        if (!c.makes && c.decl && !c.locks) add_from(o, FROM_UNKNOWN, n, NULL);
        if (c.locks && !c.recv) {
            /* `Mutex(w)` */
            all = way.side != SIDE_OPEN;
            o->way.side = SIDE_ANY;
        }
        if (c.recv && is_guard_call(n)) {
            o->way.side = SIDE_IN;
            Lock lock = { NULL, 0, is_sync(type_of(n), "RWReadGuard") };
            if (!o->way.lock.root && lock_place(o->t, c.recv, &lock) && is_held(o->t, n, o->use)) o->way.lock = lock;
            else if (!o->way.lock.root) o->way.loose = true;
        }
    }
    const Way inner = o->way;
    for (ptrdiff_t i = 0; all && i < count; i++) {
        origins(o, c.args[i].expr);
        o->way = inner;
    }
    o->way = way;
    arrfree(c.args);
}

/* `p.a` of `val p = Pair(x, y)`: `x`, when nothing else is put in `p`. */
static const Iron_Node *part_of(Iron_Tensors *t, const Iron_FieldAccess *fa) {
    const Iron_Node *d = decl_of(fa->object);
    if (!d || d->kind != IRON_NODE_VAL_DECL || is_global(d) || ((const Iron_ValDecl *)d)->binding_count) return NULL;
    ptrdiff_t at = hmgeti(t->given, d);
    if (at < 0 || arrlen(t->given[at].value) != 1 || hmgeti(t->assigned, d) >= 0) return NULL;
    const Iron_Node *made = t->given[at].value[0].expr;
    if (made->kind == IRON_NODE_RC) made = ((const Iron_RcExpr *)made)->inner;
    const Iron_Type *type = behind(type_of(fa->object));
    const Iron_ObjectDecl *od = type && type->kind == IRON_TYPE_OBJECT ? type->object.decl : NULL;
    if (!od || !made || !fa->field) return NULL;
    Call c;
    if (!is_call(made) || made->kind == IRON_NODE_ENUM_CONSTRUCT) return NULL;
    call_of(t, made, &c);
    const Iron_Node *part = NULL;
    for (int i = 0; c.makes && !c.decl && arrlen(c.args) == od->field_count && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, fa->field) == 0) part = c.args[i].expr;
    }
    arrfree(c.args);
    return part;
}

static void origins(Origins *o, const Iron_Node *e) {
    if (!e) return;
    if (e->kind == IRON_NODE_SPAWN) {
        /* What the task gives back, once it is over. */
        const Way way = o->way;
        if (first_time(o, e, NULL)) {
            o->way.done = e;
            given_origins(o, e, NULL);
        }
        o->way = way;
        return;
    }
    const Iron_Type *t = type_of(e);
    if (t && !holds(o->t, t) && !is_sync(t, NULL)) return;
    if (t && o->way.side == SIDE_IN && !is_sync(t, NULL) && !may_hide(t)) return;
    const Way way = o->way;
    switch ((int)e->kind) {
        case IRON_NODE_NULL_LIT: break;
        case IRON_NODE_IDENT:        symbol_origins(o, ((const Iron_Ident *)e)->resolved_sym, t); break;
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_Node *part = part_of(o->t, (const Iron_FieldAccess *)e);
            if (o->way.side == SIDE_ANY && !may_hide(t) && !is_sync(t, NULL) &&
                hides(type_of(((const Iron_FieldAccess *)e)->object)))
                o->way.side = SIDE_OPEN;
            origins(o, part ? part : ((const Iron_FieldAccess *)e)->object);
            break;
        }
        case IRON_NODE_INDEX: {
            const Iron_Node *i = ((const Iron_IndexExpr *)e)->index, *list = ((const Iron_IndexExpr *)e)->object;
            pick(o, counted_by(i), number_of(i), list);
            origins(o, list);
            break;
        }
        case IRON_NODE_SLICE:        origins(o, ((const Iron_SliceExpr *)e)->object); break;
        case IRON_NODE_UNARY:        origins(o, ((const Iron_UnaryExpr *)e)->operand); break;
        case IRON_NODE_AWAIT:        origins(o, ((const Iron_AwaitExpr *)e)->handle); break;
        case IRON_NODE_RC:           origins(o, ((const Iron_RcExpr *)e)->inner); break;
        case IRON_NODE_HEAP:         origins(o, ((const Iron_HeapExpr *)e)->inner); break;
        case IRON_NODE_COMPTIME:     origins(o, ((const Iron_ComptimeExpr *)e)->inner); break;
        case IRON_NODE_LAMBDA:       function_origins(o, e); break;
        case IRON_NODE_BINARY:
            origins(o, ((const Iron_BinaryExpr *)e)->left);
            o->way = way;
            origins(o, ((const Iron_BinaryExpr *)e)->right);
            break;
        case IRON_NODE_ARRAY_LIT:
            for (int i = 0; i < ((const Iron_ArrayLit *)e)->element_count; i++) {
                origins(o, ((const Iron_ArrayLit *)e)->elements[i]);
                o->way = way;
            }
            break;
        case IRON_NODE_CALL:
            if (((const Iron_CallExpr *)e)->desugared) origins(o, ((const Iron_CallExpr *)e)->desugared);
            else call_origins(o, e);
            break;
        case IRON_NODE_CONSTRUCT:
            if (((const Iron_ConstructExpr *)e)->desugared) origins(o, ((const Iron_ConstructExpr *)e)->desugared);
            else call_origins(o, e);
            break;
        case IRON_NODE_METHOD_CALL: case IRON_NODE_ENUM_CONSTRUCT: call_origins(o, e); break;
        default: add_from(o, FROM_UNKNOWN, e, NULL); break;
    }
    o->way = way;
}

static From *origins_side(Iron_Tensors *t, const Iron_Node *e, const Iron_Node *use, bool itself, int side) {
    Origins o = { .t = t, .use = use, .itself = itself, .way = { .side = side } };
    origins(&o, e);
    hmfree(o.met);
    return o.found;
}

static From *origins_at(Iron_Tensors *t, const Iron_Node *e, const Iron_Node *use, bool itself) {
    return origins_side(t, e, use, itself, SIDE_ANY);
}

static From *origins_of(Iron_Tensors *t, const Iron_Node *e) { return origins_at(t, e, NULL, false); }

/* ── Uses ────────────────────────────────────────────────────────────────── */

static const char *name_of(const Iron_Node *e) {
    const Iron_Symbol *sym = root_of(e);
    return sym ? sym->name : NULL;
}

static void add_use(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *e, bool write, Iron_TensorUse **uses) {
    if (write && iron_thread_native_archive(behind(type_of(e)))) {
        add_use(t, at, e, false, uses);
        From *own = origins_at(t, e, e, true);
        if (arrlen(own)) arrput(*uses, ((Iron_TensorUse){ at, name_of(e), true, own }));
        else arrfree(own);
        return;
    }
    From *from = origins_at(t, e, e, false);
    if (!arrlen(from)) {
        arrfree(from);
        return;
    }
    arrput(*uses, ((Iron_TensorUse){ at, name_of(e), write, from }));
}

typedef struct { Iron_Tensors *t; Iron_TensorUse **uses; const Iron_Node *at; int depth; } Body;

static void uses_of(Iron_Tensors *t, const Iron_Node *n, const Iron_Node *at, int depth, Iron_TensorUse **uses);

static bool body_visit(Iron_Visitor *v, Iron_Node *n) {
    Body *b = v->ctx;
    /* What a lambda does it does where it is run. */
    if (n->kind == IRON_NODE_LAMBDA) return false;
    uses_of(b->t, n, b->at ? b->at : n, b->depth, b->uses);
    return true;
}

static void body_uses(Iron_Tensors *t, const Iron_Node *body, const Iron_Node *at, int depth, Iron_TensorUse **uses) {
    if (!body) return;
    Body b = { t, uses, at, depth };
    Iron_Visitor v = { &b, body_visit, NULL };
    iron_ast_walk((Iron_Node *)body, &v);
}

/* A function value that the node runs, or gives to code that may. True when
 * it is seen to write what it is run with. One that is not in view (a field,
 * a parameter) only uses what it is given: most only compute, and to count
 * them as writes refuses every loader over a dataset with a transform. */
static bool function_uses(Iron_Tensors *t, const Iron_Node *f, const Iron_Node *at, int depth, Iron_TensorUse **uses) {
    if (!f) return false;
    if (f->kind == IRON_NODE_FUNC_DECL) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(t->table, f);
        for (int i = 0; s && i < s->param_count; i++)
            if (s->params[i].shared_writes || s->params[i].updates) return true;
        return false;
    }
    if (f->kind != IRON_NODE_LAMBDA) return false;
    /* (once for each use: what it does the second time is the same) */
    for (ptrdiff_t i = 0; i < arrlen(t->ran); i++)
        if (t->ran[i].lambda == f) return t->ran[i].writes;
    ptrdiff_t mine = arrlen(t->ran);
    arrput(t->ran, ((Ran){ f, false }));
    ptrdiff_t before = arrlen(*uses);
    body_uses(t, ((const Iron_LambdaExpr *)f)->body, at, depth + 1, uses);
    bool writes = false;
    for (ptrdiff_t i = before; i < arrlen(*uses); i++) writes = writes || (*uses)[i].write;
    t->ran[mine].writes = writes;
    return writes;
}

static void global_uses(Iron_Tensors *t, const Iron_BorrowGlobal *set, int count, const Iron_Node *at, bool write,
                        Iron_TensorUse **uses) {
    for (int i = 0; i < count; i++) {
        const Iron_Type *type = set[i].decl ? iron_borrow_type_of_global(set[i].decl, set[i].name) : NULL;
        if (!type || !holds(t, type) || is_sync(type, NULL)) continue;
        From *from = NULL;
        arrput(from, ((From){ .kind = FROM_GLOBAL, .node = set[i].decl, .name = set[i].name, .way = { .kept = true } }));
        arrput(*uses, ((Iron_TensorUse){ at, set[i].name, write, from }));
    }
}

/* What the callee does with what is behind a lock of `e`, or comes out of its
 * channel (IRON_BORROW_BEHIND_*). */
static void behind_uses(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *e, uint8_t behind_it, Iron_TensorUse **uses) {
    Lock lock = { NULL, 0, false };
    const bool known = lock_place(t, e, &lock);
    if (known && !is_sync(type_of(e), NULL)) lock.path = ANY_PATH;
    for (int bit = 0; bit < 6; bit++) {
        if (!(behind_it >> bit & 1u)) continue;
        const bool held = bit < 2, open = bit >= 4, write = bit & 1;
        From *from = origins_side(t, e, NULL, false, open ? SIDE_OPEN : SIDE_IN);
        for (ptrdiff_t i = 0; i < arrlen(from); i++) {
            if (from[i].way.lock.root || open) continue;
            if (held && known) from[i].way.lock = lock;
            else from[i].way.loose = true;
        }
        if (arrlen(from)) arrput(*uses, ((Iron_TensorUse){ at, name_of(e), write, from }));
        else arrfree(from);
    }
}

static void uses_of(Iron_Tensors *t, const Iron_Node *n, const Iron_Node *at, int depth, Iron_TensorUse **uses) {
    if (!is_call(n) || n->kind == IRON_NODE_ENUM_CONSTRUCT) return;
    if (!depth) arrsetlen(t->ran, 0);
    Call c;
    call_of(t, n, &c);
    const ptrdiff_t count = arrlen(c.args);
    if (c.locks || (!c.decl && !c.by_value)) {
        arrfree(c.args);
        return;
    }
    bool writes = c.by_value ? function_uses(t, c.runs, at, depth, uses) : false;
    for (ptrdiff_t i = 0; i < count; i++) {
        const Iron_Type *ft = type_of(c.args[i].expr);
        if (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
        if (!ft || ft->kind != IRON_TYPE_FUNC || (c.recv && i == 0)) continue;
        if (function_uses(t, lambda_of(c.args[i].expr), at, depth, uses)) writes = true;
    }
    for (ptrdiff_t i = 0; i < count; i++) {
        const Iron_Type *type = type_of(c.args[i].expr);
        const Iron_Type *b = type && type->kind == IRON_TYPE_NULLABLE ? type->nullable.inner : type;
        if (c.told && c.args[i].p && c.args[i].p->behind) behind_uses(t, at, c.args[i].expr, c.args[i].p->behind, uses);
        if (!b || b->kind == IRON_TYPE_FUNC || is_sync(b, NULL) || !holds(t, type)) continue;
        /* (all of it was just said) */
        if (c.told && c.args[i].p && hides(b) &&
            (!c.s->declared || iron_origin_is_library_stub(c.decl->span.filename)))
            continue;
        /* An object that is made of tensors, or what a list is given: no
         * storage is touched. */
        if (!c.by_value && c.makes && (!c.s || !c.told)) continue;
        bool write = writes || (!c.by_value && !c.told) || (c.args[i].p && (c.args[i].p->shared_writes || c.args[i].p->updates));
        add_use(t, at, c.args[i].expr, write, uses);
    }
    /* One that is not in view uses what it holds. */
    if (c.by_value && (!c.runs || c.runs->kind != IRON_NODE_LAMBDA) && n->kind == IRON_NODE_CALL &&
        holds(t, type_of(((const Iron_CallExpr *)n)->callee)))
        add_use(t, at, ((const Iron_CallExpr *)n)->callee, false, uses);
    if (c.s) {
        global_uses(t, c.s->changed_globals, c.s->changed_global_count, at, true, uses);
        global_uses(t, c.s->written_globals, c.s->written_global_count, at, true, uses);
        global_uses(t, c.s->read_globals, c.s->read_global_count, at, false, uses);
    }
    arrfree(c.args);
}

void iron_tensors_uses(Iron_Tensors *t, const Iron_Node *n, Iron_TensorUse **uses) { uses_of(t, n, n, 0, uses); }

void iron_tensors_uses_in(Iron_Tensors *t, Iron_Node *body, Iron_TensorUse **uses) {
    body_uses(t, body, NULL, 0, uses);
}

void iron_tensors_uses_free(Iron_TensorUse *uses) {
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
        From *from = uses[i].from;
        arrfree(from);
    }
    arrfree(uses);
}

void iron_tensors_given(Iron_Tensors *t, const Iron_Node *n, bool write, Iron_TensorUse **uses) {
    if (!is_call(n)) return;
    Call c;
    call_of(t, n, &c);
    for (ptrdiff_t i = 0; i < arrlen(c.args); i++)
        if (holds(t, type_of(c.args[i].expr)) && !is_sync(type_of(c.args[i].expr), NULL))
            add_use(t, n, c.args[i].expr, write, uses);
    if (c.s && !write) global_uses(t, c.s->read_globals, c.s->read_global_count, n, false, uses);
    arrfree(c.args);
}

/* ── Two uses ────────────────────────────────────────────────────────────── */

static bool same_from(const From *a, const From *b) {
    return a->kind == b->kind && a->node == b->node &&
           (a->name == b->name || (a->name && b->name && strcmp(a->name, b->name) == 0));
}

static void read_sends(Iron_Tensors *t) {
    if (t->sent) return;
    t->sent = true;
    for (ptrdiff_t i = 0; i < arrlen(t->sends); i++) t->sends[i].from = origins_of(t, t->sends[i].value);
}

/* Was the storage made for the turn of the loop? */
static bool made_in_turn(Iron_Tensors *t, const From *f, const Iron_Node *loop) {
    return f->kind == FROM_CALL && !f->way.kept && is_within(t, f->node, loop);
}

/* Was what `made` made sent on the channel before the sender's use `at`? */
static bool after_send(Iron_Tensors *t, const From *made, const From *channel, const Iron_Node *at) {
    read_sends(t);
    for (ptrdiff_t i = 0; i < arrlen(t->sends); i++) {
        const Send *s = &t->sends[i];
        if (channel->node && s->channel && channel->node != s->channel) continue;
        for (ptrdiff_t k = 0; k < arrlen(s->from); k++) {
            if (!same_from(&s->from[k], made)) continue;
            if (hmget(t->order, at) > hmget(t->order, s->at) && !is_within(t, at, s->at)) return true;
            /* On the next turn of a loop that the storage was not made in. */
            for (const Iron_Node *loop = loop_around(t, s->at); loop; loop = loop_around(t, loop))
                if (is_within(t, at, loop) && !made_in_turn(t, made, loop)) return true;
        }
    }
    return false;
}

/* Two nodes in two arms of one `if` or `match`: one of them runs. */
static bool either_or(Iron_Tensors *t, const Iron_Node *a, const Iron_Node *b) {
    for (; a; a = hmget(t->parent, a))
        if (is_within(t, b, a)) return a->kind == IRON_NODE_IF || a->kind == IRON_NODE_MATCH;
    return false;
}

/* May two receivers have been sent one tensor? It was sent twice: at two
 * places, or at one in a loop that did not make it. */
static bool sent_twice(Iron_Tensors *t, const From *a, const From *b) {
    read_sends(t);
    for (ptrdiff_t i = 0; i < arrlen(t->sends); i++) {
        const Send *x = &t->sends[i];
        if (a->node && x->channel != a->node) continue;
        for (ptrdiff_t k = 0; k < arrlen(t->sends); k++) {
            const Send *y = &t->sends[k];
            if (b->node && y->channel != b->node) continue;
            for (ptrdiff_t p = 0; p < arrlen(x->from); p++)
                for (ptrdiff_t q = 0; q < arrlen(y->from); q++) {
                    if (!same_from(&x->from[p], &y->from[q]) || x->from[p].kind == FROM_CHANNEL) continue;
                    const Iron_Node *loop = loop_around(t, x->at);
                    while (loop && !is_within(t, y->at, loop)) loop = loop_around(t, loop);
                    bool again = false;
                    for (; loop && !again; loop = loop_around(t, loop)) again = !made_in_turn(t, &x->from[p], loop);
                    if (again || (i != k && !either_or(t, x->at, y->at))) return true;
                }
        }
    }
    return false;
}

static const Iron_Node *deferred(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *code);

/* The loop whose turns the two are on, when they are not on one turn: code
 * before the start in the text runs beside its task only on a later turn.
 * Without `code`: two tasks of the start. */
static const Iron_Node *turns_between(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *code) {
    if (!code) return is_loop(start) ? start : loop_around(t, start);
    if (deferred(t, start, code)) return NULL;
    if (hmget(t->order, code) >= hmget(t->order, start)) return NULL;
    const Iron_Node *loop = loop_around(t, start);
    while (loop && !is_within(t, code, loop)) loop = loop_around(t, loop);
    return loop;
}

static bool turns_apart(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *loop, const Iron_Node *list);

/* `loop`: turns_between. */
static bool may_be_one(Iron_Tensors *t, const From *a, const Iron_Node *a_at, const From *b, const Iron_Node *b_at,
                       const Iron_Node *start, const Iron_Node *loop) {
    /* A lock orders the two, unless both only read it or each turn has its own. */
    if (same_lock(&a->way.lock, &b->way.lock) && !(a->way.lock.read && b->way.lock.read) &&
        !(loop && is_within(t, a->way.lock.root, loop)))
        return false;
    if (a->kind == FROM_CHANNEL && b->kind == FROM_CHANNEL) return sent_twice(t, a, b);
    if (a->kind == FROM_CHANNEL) return after_send(t, b, a, b_at);
    if (b->kind == FROM_CHANNEL) return after_send(t, a, b, a_at);
    /* What an object has in its lock and what it has beside it. */
    if (a->way.side + b->way.side == SIDE_IN + SIDE_OPEN && a->way.side && b->way.side && same_from(a, b)) return false;
    if (a->kind == FROM_CALL || b->kind == FROM_CALL) {
        if (!same_from(a, b)) return false;
        /* The task made it, and `b` has it from a task that is over. */
        if (b->way.done == start && is_within(t, a->node, start)) return false;
        if (a->way.nth && b->way.nth && a->way.list == b->way.list && strcmp(a->way.nth, b->way.nth) != 0) return false;
        if (!loop) return true;
        if (a->way.turn == loop && b->way.turn == loop && a->way.list == b->way.list && turns_apart(t, start, loop, a->way.list))
            return false;
        return a->way.kept || b->way.kept || !is_within(t, a->node, loop);
    }
    if (a->kind == FROM_GLOBAL && b->kind == FROM_GLOBAL) return same_from(a, b);
    return true;
}

static bool uses_clash(Iron_Tensors *t, const Iron_TensorUse *a, const Iron_TensorUse *b, const Iron_Node *start,
                       const Iron_Node *loop) {
    if (!a->write && !b->write) return false;
    const From *fa = a->from, *fb = b->from;
    for (ptrdiff_t i = 0; i < arrlen(fa); i++)
        for (ptrdiff_t k = 0; k < arrlen(fb); k++)
            if (may_be_one(t, &fa[i], a->at, &fb[k], b->at, start, loop)) return true;
    return false;
}

bool iron_tensors_clash(Iron_Tensors *t, const Iron_TensorUse *a, const Iron_TensorUse *b, const Iron_Node *start) {
    return uses_clash(t, a, b, start, turns_between(t, start, NULL));
}

bool iron_tensors_beside(Iron_Tensors *t, const Iron_TensorUse *task, const Iron_TensorUse *code,
                         const Iron_Node *start) {
    return uses_clash(t, task, code, start, turns_between(t, start, code->at));
}

/* ── When a task is over ─────────────────────────────────────────────────── */

typedef struct {
    Iron_Tensors    *t;
    const Iron_Node *of;        /* the declaration asked about */
    const Iron_Node *start;     /* where it is the handle: the node that starts the task */
    const Iron_Node *push;      /* the one `ts.push(t.take())` */
    const Iron_Node *list;      /* and its list */
    bool             many;      /* more than one `push` fills the list */
    bool             lost;      /* it goes somewhere else */
} Handle;

static const Iron_Node *local_of(const Iron_Node *e) {
    return e && e->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(e).decl : NULL;
}

static const Iron_Node *block_around(Iron_Tensors *t, const Iron_Node *n) {
    for (n = hmget(t->parent, n); n; n = hmget(t->parent, n))
        if (n->kind == IRON_NODE_BLOCK) return n;
    return NULL;
}

/* The task or the closure the node is written in. */
static const Iron_Node *code_around(Iron_Tensors *t, const Iron_Node *n) {
    for (n = hmget(t->parent, n); n; n = hmget(t->parent, n))
        if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) return n;
    return NULL;
}

static bool is_push(const Iron_Node *p, const Iron_Node *arg) {
    const Iron_MethodCallExpr *mc = p && p->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)p : NULL;
    return mc && mc->method && strcmp(mc->method, "push") == 0 && mc->arg_count == 1 && mc->args[0] == arg;
}

static bool handle_visit(Iron_Visitor *v, Iron_Node *n) {
    Handle *h = v->ctx;
    if (h->lost || local_of(n) != h->of) return !h->lost;
    const Iron_Node *p = hmget(h->t->parent, (const Iron_Node *)n);
    if (code_around(h->t, n) != code_around(h->t, h->of)) {
        h->lost = true;
        return false;
    }
    if (p && p->kind == IRON_NODE_AWAIT) return true;
    const Iron_MethodCallExpr *mc = p && p->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)p : NULL;
    if (mc && mc->object == n && mc->method && strcmp(mc->method, "take") == 0) {
        const Iron_Node *to = hmget(h->t->parent, p);
        if (is_push(to, p) && !h->push) {
            h->push = to;
            h->list = local_of(((const Iron_MethodCallExpr *)to)->object);
            if (h->list) return true;
        }
    } else if (mc && mc->object == n) {
        return true;
    } else if (is_push(p, n) && !h->push) {
        h->push = p;
        h->list = local_of(((const Iron_MethodCallExpr *)p)->object);
        if (h->list) return true;
    }
    h->lost = true;
    return false;
}

/* The list of handles is only filled, counted and awaited. */
static bool list_visit(Iron_Visitor *v, Iron_Node *n) {
    Handle *h = v->ctx;
    if (h->lost || local_of(n) != h->of) return !h->lost;
    const Iron_Node *p = hmget(h->t->parent, (const Iron_Node *)n);
    const Iron_Node *q = p ? hmget(h->t->parent, p) : NULL;
    if (code_around(h->t, n) != code_around(h->t, h->of)) {
        h->lost = true;
        return false;
    }
    if (p && p->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)p)->object == n && q && q->kind == IRON_NODE_AWAIT)
        return true;
    if (p && p->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)p)->iterable == n && !((const Iron_ForStmt *)p)->is_parallel)
        return true;
    const Iron_MethodCallExpr *mc = p && p->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)p : NULL;
    if (mc && mc->object == n && mc->method) {
        if (strcmp(mc->method, "len") == 0 || strcmp(mc->method, "clear") == 0) return true;
        if (strcmp(mc->method, "push") == 0) {
            if (h->push && h->push != p) h->many = true;
            return true;
        }
    }
    h->lost = true;
    return false;
}

static bool is_task(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_OBJECT && is_sync(t, "Task");
}

/* Where the handle of the task ends, which waits for the task: `*block`;
 * and the list of handles it is put in, with the `push`. */
static bool handle_ends(Iron_Tensors *t, const Iron_Node *start, const Iron_Node **block, Handle *in) {
    memset(in, 0, sizeof(*in));
    in->t = t;
    in->start = start;
    *block = NULL;
    const Iron_Node *p = hmget(t->parent, start);
    if (start->kind == IRON_NODE_SPAWN) {
        const Iron_SpawnStmt *s = (const Iron_SpawnStmt *)start;
        /* A group waits for its tasks where it ends. */
        const Iron_Node *group = s->pool_expr && is_named(type_of(s->pool_expr), "TaskGroup") ? local_of(s->pool_expr) : NULL;
        if (group && group->kind == IRON_NODE_VAL_DECL && !is_global(group) && type_of(((const Iron_ValDecl *)group)->init) &&
            type_of(((const Iron_ValDecl *)group)->init)->kind == IRON_TYPE_OBJECT)
            *block = block_around(t, group);
        if (p && p->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)p)->binding_count) in->of = p;
        else if (is_push(p, start)) {
            in->push = p;
            in->list = local_of(((const Iron_MethodCallExpr *)p)->object);
        } else if (s->handle_name) in->of = start;
        else return *block != NULL;
    } else if (is_push(p, start) && is_task(type_of(start))) {
        in->push = p;
        in->list = local_of(((const Iron_MethodCallExpr *)p)->object);
    } else if (p && p->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)p)->binding_count && is_task(type_of(start))) {
        in->of = p;
    } else {
        return false;
    }
    if (in->of) {
        Iron_Visitor v = { in, handle_visit, NULL };
        iron_ast_walk((Iron_Node *)t->decl, &v);
        if (in->lost) return *block != NULL;
        if (!in->push) {
            const Iron_Node *own = block_around(t, in->of);
            if (own) *block = own;
            return *block != NULL;
        }
    }
    const Iron_Node *list = in->list;
    if (!list || (list->kind != IRON_NODE_VAL_DECL && list->kind != IRON_NODE_VAR_DECL) || is_global(list) ||
        hmgeti(t->assigned, list) >= 0 || code_around(t, list) != code_around(t, start)) {
        in->list = NULL;
        return *block != NULL;
    }
    in->of = list;
    Iron_Visitor v = { in, list_visit, NULL };
    iron_ast_walk((Iron_Node *)t->decl, &v);
    if (in->lost) return *block != NULL;
    const Iron_Node *own = block_around(t, list);
    if (own) *block = own;
    return *block != NULL;
}

/* The same count: `4` and `4`, or one `val`. */
static bool same_range(const Iron_Node *a, const Iron_Node *b) {
    if (!is_range(a) || !is_range(b)) return false;
    const Iron_CallExpr *x = (const Iron_CallExpr *)a, *y = (const Iron_CallExpr *)b;
    if (x->arg_count != 1 || y->arg_count != 1) return false;
    const Iron_Node *p = x->args[0], *q = y->args[0];
    if (p->kind == IRON_NODE_INT_LIT && q->kind == IRON_NODE_INT_LIT)
        return strcmp(((const Iron_IntLit *)p)->value, ((const Iron_IntLit *)q)->value) == 0;
    const Iron_Node *d = local_of(p);
    return d && d == local_of(q) && (d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_PARAM);
}

static bool counts(const Iron_Node *range, const Iron_Node *list) {
    const Iron_Node *n = is_range(range) && ((const Iron_CallExpr *)range)->arg_count == 1
                             ? ((const Iron_CallExpr *)range)->args[0] : NULL;
    if (n && n->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)n)->method &&
        strcmp(((const Iron_MethodCallExpr *)n)->method, "len") == 0)
        return local_of(((const Iron_MethodCallExpr *)n)->object) == list;
    return false;
}

typedef struct { const Handle *h; const Iron_ForStmt *loop; bool waits, leaves; } Waits;

static bool waits_visit(Iron_Visitor *v, Iron_Node *n) {
    Waits *w = v->ctx;
    if (n->kind == IRON_NODE_BREAK || n->kind == IRON_NODE_CONTINUE) w->leaves = true;
    if (n->kind != IRON_NODE_AWAIT) return true;
    const Iron_Node *x = ((const Iron_AwaitExpr *)n)->handle;
    const Iron_Node *loop = (const Iron_Node *)w->loop;
    bool each = local_of(w->loop->iterable) == w->h->list && local_of(x) == loop;
    if (x && x->kind == IRON_NODE_INDEX && local_of(((const Iron_IndexExpr *)x)->object) == w->h->list &&
        local_of(((const Iron_IndexExpr *)x)->index) == loop) {
        /* Every index there is: as many as the list has, or as the loop
         * that filled it, on each turn, put in it. */
        const Iron_Node *fill = loop_around(w->h->t, w->h->push);
        const Iron_Node *body = fill && fill->kind == IRON_NODE_FOR ? ((const Iron_ForStmt *)fill)->body : NULL;
        const Iron_Node *stmt = hmget(w->h->t->parent, w->h->push);
        ptrdiff_t given = hmgeti(w->h->t->given, w->h->list);
        const Iron_Node *init = w->h->list->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)w->h->list)->init
                                                                       : ((const Iron_ValDecl *)w->h->list)->init;
        (void)given;
        each = counts(w->loop->iterable, w->h->list) ||
               (body && !w->h->many && stmt == body && loop_around(w->h->t, fill) == loop_around(w->h->t, w->h->list) &&
                same_range(((const Iron_ForStmt *)fill)->iterable, w->loop->iterable) && init &&
                init->kind == IRON_NODE_ARRAY_LIT && ((const Iron_ArrayLit *)init)->element_count == 0);
    }
    if (!each) return true;
    for (const Iron_Node *p = hmget(w->h->t->parent, (const Iron_Node *)n); p && p != loop; p = hmget(w->h->t->parent, p))
        if (p->kind == IRON_NODE_IF || p->kind == IRON_NODE_MATCH || p->kind == IRON_NODE_FOR || p->kind == IRON_NODE_WHILE ||
            p->kind == IRON_NODE_LAMBDA || p->kind == IRON_NODE_SPAWN || p->kind == IRON_NODE_DEFER ||
            p->kind == IRON_NODE_BINARY || p->kind == IRON_NODE_MATCH_EXPR)
            return true;
    w->waits = true;
    return true;
}

/* Does a loop in the block, after the start and before the code (NULL: before
 * the block ends), await every handle of the list? */
static bool awaited_in(Iron_Tensors *t, const Handle *h, const Iron_Node *b, const Iron_Node *start, const Iron_Node *code) {
    const Iron_Block *block = (const Iron_Block *)b;
    const Iron_Node *from = NULL;
    for (int i = 0; b->kind == IRON_NODE_BLOCK && is_within(t, start, b) && i < block->stmt_count; i++) {
        const Iron_Node *stmt = block->stmts[i];
        if (!stmt) continue;
        if (code && is_within(t, code, stmt)) break;
        if (is_within(t, start, stmt)) from = stmt;
        if (!from || stmt == from || stmt->kind != IRON_NODE_FOR || ((const Iron_ForStmt *)stmt)->is_parallel) continue;
        Waits w = { h, (const Iron_ForStmt *)stmt, false, false };
        Iron_Visitor v = { &w, waits_visit, NULL };
        iron_ast_walk(((const Iron_ForStmt *)stmt)->body, &v);
        if (w.waits && !w.leaves) return true;
    }
    return false;
}

/* The same on every way from the start to the code. */
static bool all_awaited(Iron_Tensors *t, const Handle *h, const Iron_Node *start, const Iron_Node *code) {
    if (!h->list || !h->push) return false;
    for (const Iron_Node *b = block_around(t, code); b; b = block_around(t, b)) {
        if (awaited_in(t, h, b, start, code)) return true;
        if (b == block_around(t, h->list)) break;
    }
    return false;
}

typedef struct { const Iron_Node *start; bool leaves; } Leaves;

static bool leaves_visit(Iron_Visitor *v, Iron_Node *n) {
    Leaves *l = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind == IRON_NODE_CONTINUE) l->leaves = true;
    return true;
}

/* Two turns of the loop pick two elements. Is that so of all turns that run
 * at once? A loop around it goes over the list again, unless the list is made
 * in it or the tasks are over by its next turn. */
static bool turns_apart(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *loop, const Iron_Node *list) {
    if (start->kind == IRON_NODE_FOR) return true;
    const Iron_Node *block = NULL;
    Handle h;
    const bool ends = handle_ends(t, start, &block, &h);
    for (const Iron_Node *outer = loop_around(t, loop); outer; outer = loop_around(t, outer)) {
        if (is_within(t, list, outer)) return true;
        if (ends && block != outer && is_within(t, block, outer)) return true;
        const Iron_Node *body = outer->kind == IRON_NODE_FOR ? ((const Iron_ForStmt *)outer)->body
                                                             : ((const Iron_WhileStmt *)outer)->body;
        Leaves l = { start, false };
        Iron_Visitor v = { &l, leaves_visit, NULL };
        iron_ast_walk((Iron_Node *)body, &v);
        if (!ends || !h.list || !h.push || l.leaves || !awaited_in(t, &h, body, start, NULL)) return false;
    }
    return true;
}

/* A `defer` runs where its block ends, before the values of the block do.
 * The block, when the start is in it: the code runs after the start. */
static const Iron_Node *deferred(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *code) {
    for (const Iron_Node *p = code; p; p = hmget(t->parent, p)) {
        if (p->kind == IRON_NODE_LAMBDA || p->kind == IRON_NODE_SPAWN) return NULL;
        const Iron_Node *b = p->kind == IRON_NODE_DEFER ? block_around(t, p) : NULL;
        if (b && is_within(t, start, b) && !is_within(t, start, p)) return b;
    }
    return NULL;
}

bool iron_tensors_over(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *code) {
    const Iron_Node *block = NULL;
    Handle h;
    if (!handle_ends(t, start, &block, &h)) return false;
    const Iron_Node *end = code ? deferred(t, start, code) : NULL;
    if (end) return (end != block && is_within(t, block, end)) || (h.list && h.push && awaited_in(t, &h, end, start, NULL));
    const Iron_Node *loop = turns_between(t, start, code);
    if (loop && !(is_within(t, loop, block) && loop != block)) return true;
    if (!code) return !loop;
    if (!is_within(t, code, block)) return true;
    if (hmget(t->order, code) < hmget(t->order, start) && !loop) return true;
    return hmget(t->order, code) > hmget(t->order, start) && all_awaited(t, &h, start, code);
}

bool iron_tensors_ends_here(Iron_Tensors *t, const Iron_Node *start) {
    const Iron_Node *block = NULL;
    Handle h;
    return handle_ends(t, start, &block, &h);
}

/* ── What the caller is told ─────────────────────────────────────────────── */

typedef struct { Iron_Tensors *t; const Iron_Node **values; } Returns;

static bool returns_visit(Iron_Visitor *v, Iron_Node *n) {
    Returns *r = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind == IRON_NODE_RETURN && ((const Iron_ReturnStmt *)n)->value) arrput(r->values, ((const Iron_ReturnStmt *)n)->value);
    return true;
}

/* What declares the receiver: the first parameter, or the method itself. */
static const Iron_Node *self_of(const Iron_Node *decl) {
    const Iron_MethodDecl *md = decl->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)decl : NULL;
    return md && iron_method_recv_count(md) && md->param_count ? md->params[0] : decl;
}

/* What the function returns, and what it stores in its receiver. An stb_ds array. */
static From *handed_out(Iron_Tensors *t, int side) {
    Returns r = { t, NULL };
    Iron_Visitor v = { &r, returns_visit, NULL };
    iron_ast_walk((Iron_Node *)t->decl, &v);
    From *all = NULL;
    for (ptrdiff_t i = 0; i < arrlen(r.values); i++) {
        From *from = origins_side(t, r.values[i], NULL, false, side);
        for (ptrdiff_t k = 0; k < arrlen(from); k++) arrput(all, from[k]);
        arrfree(from);
    }
    arrfree(r.values);
    ptrdiff_t own = hmgeti(t->given, self_of(t->decl));
    for (ptrdiff_t i = 0; own >= 0 && i < arrlen(t->given[own].value); i++) {
        From *from = origins_of(t, t->given[own].value[i].expr);
        for (ptrdiff_t k = 0; k < arrlen(from); k++) arrput(all, from[k]);
        arrfree(from);
    }
    return all;
}

bool iron_tensors_from_outside(const Iron_TensorUse *u) {
    const From *from = u->from;
    for (ptrdiff_t i = 0; i < arrlen(from); i++)
        if (from[i].kind == FROM_PARAM || from[i].kind == FROM_GLOBAL || from[i].kind == FROM_UNKNOWN) return true;
    return false;
}

bool iron_tensors_handed_out(Iron_Tensors *t, const Iron_TensorUse *u) {
    const From *from = u->from;
    bool made = false;
    for (ptrdiff_t i = 0; i < arrlen(from); i++) made = made || from[i].kind == FROM_CALL;
    if (!made) return false;
    From *out = handed_out(t, SIDE_ANY);
    bool yes = false;
    for (ptrdiff_t i = 0; !yes && i < arrlen(from); i++)
        for (ptrdiff_t k = 0; !yes && k < arrlen(out); k++)
            yes = from[i].kind == FROM_CALL && same_from(&from[i], &out[k]) && !out[k].way.done;
    arrfree(out);
    return yes;
}

void iron_tensors_result(const Iron_Node *n, bool write, Iron_TensorUse **uses) {
    From *from = NULL;
    arrput(from, ((From){ .kind = FROM_CALL, .node = n }));
    arrput(*uses, ((Iron_TensorUse){ n, NULL, write, from }));
}

typedef struct { const Iron_Node *decl; int slot; bool hides; } Param;

static int slot_from(const Param *params, const From *f) {
    if (f->kind != FROM_PARAM && f->kind != FROM_CHANNEL) return -1;
    for (ptrdiff_t i = 0; i < arrlen(params); i++)
        if (params[i].decl == f->node) return (int)i;
    return -1;
}

static bool grown8(uint8_t *to, uint8_t bits) {
    if (!(bits & ~*to)) return false;
    *to |= bits;
    return true;
}

static bool grown64(uint64_t *to, uint64_t bits) {
    if (!(bits & ~*to)) return false;
    *to |= bits;
    return true;
}

/* The parameters of a function, and whether one of them, or the result, keeps
 * tensors behind a lock or in a channel. */
static Param *params_of(const Iron_Node *decl, const Iron_BorrowSummary *own, bool *any) {
    Param *params = NULL;
    *any = false;
    const bool method = decl->kind == IRON_NODE_METHOD_DECL;
    if (!method && decl->kind != IRON_NODE_FUNC_DECL) return NULL;
    const Iron_MethodDecl *md = method ? (const Iron_MethodDecl *)decl : NULL;
    int self = iron_borrow_summary_self_slot(own);
    /* (a receiver that is declared is the first of `params`) */
    if (method && self >= 0 && !iron_method_recv_count(md)) {
        const Iron_Type *t = md->owner_sym ? md->owner_sym->type : NULL;
        arrput(params, ((Param){ decl, self, hides(t) }));
    }
    Iron_Node *const *given = method ? md->params : ((const Iron_FuncDecl *)decl)->params;
    int count = method ? md->param_count : ((const Iron_FuncDecl *)decl)->param_count;
    for (int i = 0; i < count; i++) {
        const Iron_Param *p = (const Iron_Param *)given[i];
        int slot = iron_borrow_summary_slot(own, decl, i);
        if (p && slot >= 0) arrput(params, ((Param){ given[i], slot, hides(p->resolved_type) }));
    }
    const Iron_Type *result = method ? md->resolved_return_type : ((const Iron_FuncDecl *)decl)->resolved_return_type;
    *any = hides(result);
    for (ptrdiff_t i = 0; i < arrlen(params); i++) *any = *any || params[i].hides;
    return params;
}

bool iron_tensors_hidden(const Iron_Node *decl, const Iron_BorrowSummary *own) {
    bool any = false;
    Param *params = params_of(decl, own, &any);
    arrfree(params);
    return any;
}

bool iron_tensors_behind(Iron_Tensors *t, Iron_BorrowSummary *own) {
    bool any = false, changed = false;
    Param *params = params_of(t->decl, own, &any);
    const bool init = t->decl->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)t->decl)->is_init;
    const Iron_Type *result = t->decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)t->decl)->resolved_return_type
                                                                     : ((const Iron_FuncDecl *)t->decl)->resolved_return_type;
    if (!any) {
        arrfree(params);
        return false;
    }
    /* What it does with what is behind the lock of a parameter. */
    Iron_TensorUse *uses = NULL;
    body_uses(t, t->decl, NULL, 0, &uses);
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
        const From *from = uses[i].from;
        for (ptrdiff_t k = 0; k < arrlen(from); k++) {
            int at = slot_from(params, &from[k]);
            if (at < 0 || !params[at].hides) continue;
            const bool open = from[k].kind == FROM_PARAM && !from[k].way.lock.root && !from[k].way.loose;
            uint8_t bit = open ? IRON_BORROW_BEHIND_OPEN_READS
                               : from[k].way.lock.root ? IRON_BORROW_BEHIND_LOCKED_READS : IRON_BORROW_BEHIND_READS;
            if (uses[i].write) bit = (uint8_t)(bit << 1);
            changed |= grown8(&own->params[params[at].slot].behind, bit);
        }
    }
    iron_tensors_uses_free(uses);
    /* What it hands out of there.. */
    for (int in = 0; !init && in < (hides(result) ? 2 : 1); in++) {
        From *out = handed_out(t, in ? SIDE_IN : SIDE_ANY);
        for (ptrdiff_t i = 0; i < arrlen(out); i++) {
            int at = slot_from(params, &out[i]);
            if (at >= 0 && (in || out[i].kind == FROM_CHANNEL || out[i].way.loose || out[i].way.lock.root))
                changed |= grown64(&own->params[params[at].slot].behind_hands, IRON_BORROW_HANDS_IN_RESULT);
        }
        arrfree(out);
    }
    /* ..and what it puts there. */
    for (ptrdiff_t q = 0; q < arrlen(params); q++) {
        ptrdiff_t given = params[q].hides ? hmgeti(t->given, params[q].decl) : -1;
        for (ptrdiff_t i = 0; given >= 0 && i < arrlen(t->given[given].value); i++) {
            const Given *g = &t->given[given].value[i];
            From *from = origins_side(t, g->expr, NULL, false, g->locked ? SIDE_ANY : SIDE_IN);
            for (ptrdiff_t k = 0; k < arrlen(from); k++) {
                int at = slot_from(params, &from[k]);
                if (at >= 0 && at != q)
                    changed |= grown64(&own->params[params[at].slot].behind_hands, slot_bit(params[q].slot));
            }
            arrfree(from);
        }
    }
    read_sends(t);
    for (ptrdiff_t i = 0; i < arrlen(t->sends); i++) {
        From channel = { .kind = FROM_CHANNEL, .node = t->sends[i].channel };
        int q = t->sends[i].channel ? slot_from(params, &channel) : -1;
        for (ptrdiff_t k = 0; q >= 0 && k < arrlen(t->sends[i].from); k++) {
            int at = slot_from(params, &t->sends[i].from[k]);
            if (at >= 0 && at != q)
                changed |= grown64(&own->params[params[at].slot].behind_hands, slot_bit(params[q].slot));
        }
    }
    arrfree(params);
    return changed;
}
