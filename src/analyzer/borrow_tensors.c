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
 * elements of a list are two tensors when each was made for the list.
 *
 * What a callee does with tensors its caller does not see it use is in its
 * summary (iron_tensors_infer finds it): behind a lock or a channel of a
 * parameter or of a global (`behind`, `tensor_globals`), by running a function
 * value or a layer (`run_hands`, `caught_hands`), by adding to gradients. When
 * it runs two parameters at once the caller is asked whether they are one
 * (`beside`, iron_tensors_demand). docs/dev/BORROW-CHECK.md has the rule. */

#include "analyzer/borrow_tensors.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_builtins.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/channel_methods.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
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
    bool             run;      /* by a function value that changes it when it is run */
    bool             layer;    /* as a layer that changes it when it is run (`forward`) */
    bool             caught;   /* captured by a function value that is in view */
    bool             grad;     /* the gradient of it */
    bool             numbers;  /* without its graph */
    bool             seen;     /* captured by a lambda, whose body says what it does with it */
    const Iron_Node *each;     /* as the element this loop's turn picks of a list that may have one twice */
    bool             sent;     /* by the sender, after it sent it on this channel */
    bool             adds;     /* of a channel: `backward` of what comes out of it */
    unsigned         does;     /* captured by a function value that does this when it is run: DOES_* */
    const char      *field;    /* by this field of the parameter; NULL: as it is, or some other way */
    bool             gives;    /* of a channel: what a function value that comes out of it gives when it is run */
    Lock             left;     /* `loose`: the lock that it came out of, when it has a place */
} Way;
enum { SIDE_ANY, SIDE_IN, SIDE_OPEN };
enum { DOES_GIVE = 1, DOES_GIVE_GRAPH = 2, DOES_ADD = 4, DOES_TAKE = 8 };
typedef struct {
    FromKind         kind;
    const Iron_Node *node;     /* the call, or the declaration */
    const char      *name;     /* of a global: a destructuring declares several */
    Way              way;
} From;

/* `kept`: it was put in the value, which is something else itself; `locked`:
 * behind a lock of it. */
typedef struct { const Iron_Node *expr; const char *name; bool kept, locked; int how; const char *global; const Iron_Node *lock; } Given;   /* `lock`: what was locked to put it there */
/* How a call that is not in view left something in a value (Given.how). */
enum {
    GIVEN_ITSELF,
    GIVEN_RUN,          /* in a function value that changes it.. */
    GIVEN_RUN_LOCKED,   /* ..under its lock */
    GIVEN_CAUGHT,       /* in a function value that captured it.. */
    GIVEN_CAUGHT_LOCKED,  /* ..and uses it under its lock */
    GIVEN_MADE,         /* the call `expr` made something that changes when it is run */
    GIVEN_GRAPH,        /* its graph: what `backward` adds to */
    GIVEN_GIVES,        /* in a function value that gives it back when it is run.. */
    GIVEN_GIVES_GRAPH,  /* ..or something computed from it */
    GIVEN_ADDS,         /* in a function value that runs `backward` of it */
    GIVEN_TAKES,        /* a lock or a channel, in a function value that puts what it is run with in it */
    GIVEN_HOOK,         /* a function that `backward` runs */
    GIVEN_GLOBAL,       /* what the global `expr`, called `global`, has behind its lock or in its channel */
};
typedef struct { const Iron_Node *key; Given *value; } GivenMap;
typedef struct { const Iron_Node *key; const Iron_Node *value; } NodeMap;
typedef struct { const Iron_Node *key; int value; } NodeNumber;
/* The sends that what comes out of a channel may have been sent with. */
typedef struct { const Iron_Node **channels; ptrdiff_t *sends; } Feed;
typedef struct { const Iron_Node *key; Feed value; } FeedMap;
typedef struct { const Iron_Node *a, *b; uint64_t how; } TwicePair;
typedef struct { TwicePair key; bool value; } TwiceMap;
typedef struct { const Iron_Node *of; uint64_t field; uint64_t giving; } GivesKey;
typedef struct { From *from; const Iron_Node **values; bool read; } Gives;
typedef struct { GivesKey key; Gives value; } GivesMap;
typedef struct { const void *key; bool value; } TypeMemo;
typedef struct { const Iron_Node *channel, *value, *at; From *from; int how; const char *global; From *graph; bool each; const Iron_Node **hooks; From *gives; bool ran; } Send;   /* `how`: GIVEN_* */
typedef struct { const Iron_Node *key; } NodeSet;
typedef struct { const Iron_Node *by, *given, *at; } Taken;    /* `by(given)` at the call `at` */
typedef struct { const Iron_Node *key; int value; } ListMemo;
typedef struct { const Iron_Node *lambda; bool writes; } Ran;
typedef struct { const Iron_BorrowSummary *s; const Iron_Node *at; } Hidden;
typedef struct { Hidden key; } HiddenSet;

typedef struct { const Iron_Node *decl; int slot; bool hides; } Param;

struct Iron_Tensors {
    const Iron_Node            *decl;
    const Iron_BorrowSummaries *table;
    const Iron_Program         *program;
    bool                        whole;     /* every implementation of an interface is in view */
    GivenMap                   *given;     /* stb_ds: declaration -> what it may be given, or have put in it */
    NodeMap                    *parent;    /* stb_ds */
    NodeNumber                 *order;     /* stb_ds: the place of a node in the text */
    TypeMemo                   *holds;     /* stb_ds */
    const Iron_Node           **around;    /* stb_ds, while the function is read */
    Send                       *sends;     /* stb_ds */
    ptrdiff_t                   sent;      /* `from` of this many sends is known */
    FeedMap                    *feeds[2];  /* stb_ds: what comes out of a channel; its graph too */
    TwiceMap                   *twice;     /* stb_ds: sent_twice */
    const Iron_Node           **renewals;  /* stb_ds: `w = x`, of a whole name */
    NodeSet                    *asked_given; /* stb_ds: the values that one question of value_changes_given has read */
    GivesMap                   *gives;     /* stb_ds: what is behind function values, while one is asked (given_by_run) */
    ptrdiff_t                   fed;       /* how many sends `feeds` and `twice` were made of */
    Taken                      *taken;     /* stb_ds: function values that are run with something, until all is read */
    const Iron_Node          ***gave;      /* stb_ds: the parameters that a function value in gave what is read */
    NodeSet                    *rebound;   /* stb_ds: declarations that are assigned as a whole */
    NodeSet                    *grown;     /* stb_ds: declarations whose graph an in-place operator added to */
    NodeSet                    *assigned;  /* stb_ds: declarations with an assignment to them or to a part */
    NodeSet                    *moved;     /* stb_ds: lists whose elements may change places */
    NodeSet                    *keepers;   /* stb_ds: calls whose callee made a tensor that it left in two places */
    NodeSet                    *relocked;  /* stb_ds: declarations in which one lock may take the place of another */
    ListMemo                   *twin_locks; /* stb_ds: the root of locks -> LOCKS_* */
    ListMemo                   *apart;     /* stb_ds: lists_apart */
    Ran                        *ran;       /* stb_ds: the lambdas of the use that is read */
    TypeMemo                   *updating;  /* stb_ds: object -> has it a method that updates statistics? */
    NodeSet                    *read;      /* stb_ds: initial values of globals that were read too */
    HiddenSet                  *hidden;    /* stb_ds: the summaries that the use that is read went through */
    ListMemo                   *changes;   /* stb_ds: lambda -> changes_given (0 while it is asked) */
    int                         asking, nested, running;
    const Iron_Node           **no_grad;   /* stb_ds: the guards that turn gradients off to the end of their block */
    bool                        guards;    /* `no_grad` is known */
    const Iron_Node            *asked;     /* a lambda whose parameters stand for themselves */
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
    bool                      runs_known; /* `runs` is a lambda or a function */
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

static const Iron_Node *init_of(const Iron_Node *d) {
    return d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
           : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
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
    c->runs_known = c->runs && (c->runs->kind == IRON_NODE_LAMBDA || c->runs->kind == IRON_NODE_FUNC_DECL);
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

/* The next use starts: what ran in the last one runs again. */
static void used_nothing(Iron_Tensors *t) {
    arrsetlen(t->ran, 0);
    hmfree(t->hidden);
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
    arrput(t->given[i].value, ((Given){ expr, name, kept, locked, GIVEN_ITSELF, NULL, NULL }));
}

/* The same, of something that a call left there in another form. */
static const Iron_Type *type_of_decl(const Iron_Node *d) {
    switch ((int)d->kind) {
        case IRON_NODE_VAL_DECL: return ((const Iron_ValDecl *)d)->declared_type;
        case IRON_NODE_VAR_DECL: return ((const Iron_VarDecl *)d)->declared_type;
        case IRON_NODE_PARAM:    return ((const Iron_Param *)d)->resolved_type;
        case IRON_NODE_FOR: {
            const Iron_Type *of = type_of(((const Iron_ForStmt *)d)->iterable);
            return of && of->kind == IRON_TYPE_ARRAY ? of->array.elem : NULL;
        }
        default: return is_call(d) ? type_of(d) : NULL;
    }
}

static void give_how(Iron_Tensors *t, const Iron_Node *d, const Iron_Node *expr, bool locked, int how) {
    if (!d || !expr) return;
    give_as(t, d, expr, NULL, true, locked);
    arrlast(t->given[hmgeti(t->given, d)].value).how = how;
    /* (a tensor holds no function value but its hooks) */
    const Iron_Type *type = how == GIVEN_RUN || how == GIVEN_RUN_LOCKED || how == GIVEN_CAUGHT || how == GIVEN_CAUGHT_LOCKED
                                ? type_of_decl(d) : NULL;
    if (how == GIVEN_GRAPH || how == GIVEN_HOOK || (type && !may_hide(type) && !hides(type))) hmputs(t->grown, (NodeSet){ d });
}

static void give(Iron_Tensors *t, const Iron_Node *d, const Iron_Node *expr, const char *name) {
    give_as(t, d, expr, name, false, false);
}

static bool is_guard_call(const Iron_Node *n);
static bool is_global(const Iron_Node *d);

static bool is_handle(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
}

/* Something is put in the value that `place` is, or is a part of. What a
 * name got as the handle of another value, or by a guard of its lock, is put
 * in that one too: `val q = p`, then `q.a = x`. `locked`: behind a lock. */
static void put_at(Iron_Tensors *t, const Iron_Node *place, const Iron_Node *expr, bool locked, int depth) {
    const Iron_Node *e = place, *lock = locked && is_sync(type_of(place), NULL) ? place : NULL;
    while (e && depth < 8) {
        const Iron_Node *next = NULL;
        switch ((int)e->kind) {
            case IRON_NODE_FIELD_ACCESS: next = ((const Iron_FieldAccess *)e)->object; break;
            case IRON_NODE_INDEX:        next = ((const Iron_IndexExpr *)e)->object; break;
            case IRON_NODE_UNARY:        next = ((const Iron_UnaryExpr *)e)->operand; break;
            case IRON_NODE_RC:           next = ((const Iron_RcExpr *)e)->inner; break;
            case IRON_NODE_METHOD_CALL:
                if (is_guard_call(e)) {
                    locked = true;
                    lock = ((const Iron_MethodCallExpr *)e)->object;
                }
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
        arrlast(t->given[hmgeti(t->given, d)].value).lock = lock;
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

/* An object that hands tensors on by channels alone: what a method puts in it
 * was sent. */
static void kinds_in(const Iron_Type *t, const Iron_ObjectDecl **seen, int depth, bool *channel, bool *other) {
    while (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_NULLABLE))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->kind == IRON_TYPE_WEAK_RC ? t->weak_rc.inner : t->nullable.inner;
    if (!t || !may_hide(t)) return;
    if (is_sync(t, "Channel")) *channel = true;
    else if (t->kind != IRON_TYPE_OBJECT || iron_sync_type(t) || !t->object.decl) *other = true;
    else {
        for (int i = 0; i < depth; i++)
            if (seen[i] == t->object.decl) return;
        if (depth == 8) {
            *other = true;
            return;
        }
        seen[depth] = t->object.decl;
        for (int i = 0; i < t->object.decl->field_count; i++) {
            const Iron_Field *f = (const Iron_Field *)t->object.decl->fields[i];
            if (f) kinds_in(f->resolved_type, seen, depth + 1, channel, other);
        }
    }
}

static bool is_channels(const Iron_Type *t) {
    bool channel = false, other = false;
    const Iron_ObjectDecl *seen[8];
    kinds_in(t, seen, 0, &channel, &other);
    return channel && !other;
}

static bool has_channel(const Iron_Type *t) {
    bool channel = false, other = false;
    const Iron_ObjectDecl *seen[8];
    kinds_in(t, seen, 0, &channel, &other);
    return channel;
}

/* The channels that `d` is, or has: `val p = Jobs(c)` has `c`. NULL among
 * them: one that is not known. An stb_ds array. */
static void channels_of(Iron_Tensors *t, const Iron_Node *d, const Iron_Node ***out, int depth) {
    const bool local = (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count) || d->kind == IRON_NODE_VAR_DECL;
    const Iron_Node *init = local ? init_of(d) : NULL;
    if ((local && !is_global(d) && (hmgeti(t->assigned, d) >= 0 || !init)) || d->kind == IRON_NODE_FOR || d->kind == IRON_NODE_PATTERN ||
        (d->kind == IRON_NODE_VAL_DECL && !local)) {
        arrput(*out, (const Iron_Node *)NULL);
        return;
    }
    if (init && init->kind == IRON_NODE_RC) init = ((const Iron_RcExpr *)init)->inner;
    Iron_Node *const *args = NULL;
    const Iron_Node *recv = NULL;
    int count = 0;
    if (init && init->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)init)->args;
        count = ((const Iron_CallExpr *)init)->arg_count;
    } else if (init && init->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)init)->args;
        count = ((const Iron_ConstructExpr *)init)->arg_count;
    } else if (init && init->kind == IRON_NODE_METHOD_CALL) {
        args = ((const Iron_MethodCallExpr *)init)->args;
        count = ((const Iron_MethodCallExpr *)init)->arg_count;
        recv = ((const Iron_MethodCallExpr *)init)->object;
    }
    const ptrdiff_t before = arrlen(*out);
    if (init && !is_global(d) && init->kind != IRON_NODE_CALL && init->kind != IRON_NODE_CONSTRUCT && !recv &&
        init->kind != IRON_NODE_IDENT && init->kind != IRON_NODE_FIELD_ACCESS)
        arrput(*out, (const Iron_Node *)NULL);
    if (recv && !is_type_name(recv) && is_sync(type_of(recv), "Channel")) {
        arrput(*out, (const Iron_Node *)NULL);   /* (a channel that was sent on one) */
    } else if (recv && depth < 8 && !is_type_name(recv) && is_channels(type_of(recv))) {
        const Iron_Node *in = channel_of(recv);
        if (in && in != d) channels_of(t, in, out, depth + 1);
    }
    for (int i = 0; depth < 8 && i < count; i++) {
        if (!args[i] || !is_channels(type_of(args[i]))) continue;
        const Iron_Node *in = channel_of(args[i]);
        if (in && in != d) channels_of(t, in, out, depth + 1);
    }
    if (arrlen(*out) == before) arrput(*out, d);
    /* (`j.swap(c)`: another channel was put in it) */
    const ptrdiff_t at = is_global(d) ? -1 : hmgeti(t->given, d);
    for (ptrdiff_t i = 0; at >= 0 && depth < 8 && i < arrlen(t->given[at].value); i++) {
        const Given *g = &t->given[at].value[i];
        if (!g->kept || g->locked || g->how != GIVEN_ITSELF || !is_channels(type_of(g->expr))) continue;
        const Iron_Node *in = channel_of(g->expr);
        if (!in) arrput(*out, (const Iron_Node *)NULL);
        else if (in != d) channels_of(t, in, out, depth + 1);
    }
}

/* May the two be one channel? NULL: not known. */
static bool one_channel(Iron_Tensors *t, const Iron_Node *a, const Iron_Node *b) {
    if (!a || !b || a == b) return true;
    const Iron_Node **as = NULL, **bs = NULL;
    channels_of(t, a, &as, 0);
    channels_of(t, b, &bs, 0);
    bool yes = false;
    for (ptrdiff_t i = 0; !yes && i < arrlen(as); i++)
        for (ptrdiff_t k = 0; !yes && k < arrlen(bs); k++) yes = !as[i] || !bs[k] || as[i] == bs[k];
    arrfree(as);
    arrfree(bs);
    return yes;
}

static const Iron_Node *root_decl(const Iron_Node *e) {
    const Iron_Symbol *sym = root_of(e);
    return sym ? sym->decl_node : NULL;
}

/* A function of the program says what the graph of its result, and of what it
 * changes, goes back to. The library's operators are LibTorch's: of those only
 * what the name tells is known. */
static bool says_graph(const Call *c) {
    return c->told && c->decl && !(iron_origin_is_standard(c->decl->span.filename));
}

static const char *method_name_of(const Iron_Node *d) {
    return d && d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->method_name : NULL;
}

/* `t.add_tensor_(u)`, `Ml.add_out(t, a, b)`: `t` is computed from the others. */
static bool in_place(const Iron_Node *d) {
    const char *m = method_name_of(d);
    const size_t n = m ? strlen(m) : 0;
    return n && (m[n - 1] == '_' || strstr(m, "_out"));
}

static bool is_operator(const Iron_Node *d, const char *const *names) {
    const char *m = method_name_of(d);
    if (!m || !iron_origin_is_standard(d->span.filename)) return false;
    for (int i = 0; names[i]; i++) {
        const size_t n = strlen(names[i]);
        if (strncmp(m, names[i], n) == 0 && (m[n] == '\0' || m[n] == '_')) return true;
    }
    return false;
}

/* An operator whose `backward` does not read what it was given. */
static bool saves_nothing(const Iron_Node *d) {
    static const char *const names[] = { "clone", "add", "sub", "sum", "mean", "neg", "cat", "stack", NULL };
    return is_operator(d, names);
}

/* An operator whose result has no gradient. */
static bool cuts_graph(const Iron_Node *d) {
    static const char *const names[] = { "detach", "argmax", "argmin", "argsort", "gt", "ge", "lt", "le", "eq", "ne",
                                         "logical", "isnan", "isinf", "isfinite", "zeros_like", "ones_like", "full_like",
                                         "rand_like", "randn_like", "empty_like", "bernoulli", "multinomial", NULL };
    return is_operator(d, names);
}

static int list_depth(const Iron_Type *t) {
    int n = 0;
    for (; t && (t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_VIEW); n++)
        t = t->kind == IRON_TYPE_ARRAY ? t->array.elem : t->view.elem;
    return n;
}

/* The callee made a tensor that it put behind the lock of `e` (or sent on that
 * channel), and handed it on elsewhere too: the call is where it was made.
 * And what it sent more than once. */
static void read_kept(Iron_Tensors *t, const Iron_Node *n, const Iron_Node *root, const Iron_Type *type, const char *name, const Iron_Node *channel,
                      uint32_t behind_it, ptrdiff_t sent) {
    if (behind_it & (IRON_BORROW_TENSOR_KEEPS_MADE | IRON_BORROW_TENSOR_SENDS_TWICE)) hmputs(t->keepers, (NodeSet){ n });
    if (behind_it & IRON_BORROW_TENSOR_KEEPS_MADE) {
        if (channel) arrput(t->sends, ((Send){ channel, n, n, NULL, GIVEN_ITSELF, NULL, NULL, false, NULL, NULL, false }));
        else give_as(t, root, n, name, true, !type || hides(type));
    }
    bool lists = false;
    for (ptrdiff_t i = sent; channel && (behind_it & IRON_BORROW_TENSOR_SENDS_EACH) && i < arrlen(t->sends); i++)
        if (t->sends[i].channel == channel && list_depth(type_of(t->sends[i].value))) lists = t->sends[i].each = true;
    if (!channel || !((behind_it & IRON_BORROW_TENSOR_SENDS_TWICE) || (!lists && (behind_it & IRON_BORROW_TENSOR_SENDS_EACH)))) return;
    for (ptrdiff_t i = sent, end = arrlen(t->sends); i < end; i++) {
        const Send again = t->sends[i];
        if (again.channel == channel) arrput(t->sends, again);
    }
    for (int i = 0; i < 2; i++) arrput(t->sends, ((Send){ channel, n, n, NULL, GIVEN_ITSELF, NULL, NULL, false, NULL, NULL, false }));
}

/* What a function does with globals whatever it is given: it moves a tensor
 * from the lock of one to that of another, or puts another lock there. */
static void left_in_globals(Iron_Tensors *t, const Iron_Node *n, const Iron_BorrowSummary *s) {
    for (int m = 0; m < s->tensor_move_count; m++) {
        const Iron_BorrowMove *x = &s->tensor_moves[m];
        if (!x->from_decl || !x->to_decl) continue;
        if (is_sync(iron_borrow_type_of_global(x->to_decl, x->to), "Channel")) {
            arrput(t->sends, ((Send){ x->to_decl, x->from_decl, n, NULL, GIVEN_GLOBAL, x->from, NULL, false, NULL, NULL, false }));
            continue;
        }
        give_how(t, x->to_decl, x->from_decl, true, GIVEN_GLOBAL);
        arrlast(t->given[hmgeti(t->given, x->to_decl)].value).global = x->from;
    }
    for (int g = 0; g < s->tensor_global_count; g++) {
        const Iron_BorrowGlobal *to = &s->tensor_globals[g];
        if (to->decl && (to->behind & IRON_BORROW_TENSOR_RELOCKS)) hmputs(t->relocked, (NodeSet){ to->decl });
        if (to->decl && (to->behind & IRON_BORROW_TENSOR_LOCKS_TANGLED)) hmput(t->twin_locks, to->decl, 1);
    }
}

/* What the callee left in its arguments, and in globals, beside plain
 * handles: a function value that changes a tensor of another argument, a
 * layer that it made, a graph; and a tensor in the lock of a global. */
static void read_left(Iron_Tensors *t, const Iron_Node *n, const Call *c, ptrdiff_t sent) {
    const ptrdiff_t count = arrlen(c->args);
    for (ptrdiff_t from = 0; from < count; from++) {
        const Iron_BorrowParamSummary *p = c->args[from].p;
        const Iron_Node *root = root_decl(c->args[from].expr);
        if (p && (p->behind & IRON_BORROW_TENSOR_GAINS)) give_how(t, root, n, false, GIVEN_MADE);
        if (p) read_kept(t, n, root, type_of(c->args[from].expr), NULL, is_channels(type_of(c->args[from].expr)) ? channel_of(c->args[from].expr) : NULL, p->behind, sent);
        for (ptrdiff_t to = 0; to < count; to++) {
            if (from == to) continue;
            const Iron_Node *into = root_decl(c->args[to].expr);
            if (p && is_channels(type_of(c->args[to].expr))) {
                const Iron_Type *ft = type_of(c->args[from].expr);
                if (ft && ft->kind == IRON_TYPE_FUNC && (p->behind_hands & slot_bit(c->args[to].slot))) continue; /* (itself) */
                /* A function value over it was sent. */
                const uint64_t bit = slot_bit(c->args[to].slot);
                const Iron_Node *channel = channel_of(c->args[to].expr), *x = c->args[from].expr;
                /* (one function value: the most that it does) */
                const int how = p->run_hands & bit ? GIVEN_RUN : p->run_hands_locked & bit ? GIVEN_RUN_LOCKED
                                : p->caught_hands & bit ? GIVEN_CAUGHT
                                : p->caught_hands_locked & bit ? GIVEN_CAUGHT_LOCKED : GIVEN_ITSELF;
                if (how != GIVEN_ITSELF) arrput(t->sends, ((Send){ channel, x, n, NULL, how, NULL, NULL, false, NULL, NULL, false }));
                /* (..and what it gives when it is run) */
                if (p->gives_hands & bit) arrput(t->sends, ((Send){ channel, x, n, NULL, GIVEN_GIVES, NULL, NULL, false, NULL, NULL, false }));
                continue;
            }
            if (p && (p->run_hands & slot_bit(c->args[to].slot))) give_how(t, into, c->args[from].expr, false, GIVEN_RUN);
            if (p && (p->run_hands_locked & slot_bit(c->args[to].slot)))
                give_how(t, into, c->args[from].expr, false, GIVEN_RUN_LOCKED);
            if (p && (p->caught_hands & slot_bit(c->args[to].slot))) give_how(t, into, c->args[from].expr, false, GIVEN_CAUGHT);
            if (p && (p->caught_hands_locked & slot_bit(c->args[to].slot)))
                give_how(t, into, c->args[from].expr, false, GIVEN_CAUGHT_LOCKED);
            for (int m = 0; p && m < 4; m++) {
                const uint64_t more = m == 0 ? p->gives_hands : m == 1 ? p->gives_graph_hands : m == 2 ? p->adds_hands : p->takes_hands;
                if (more & slot_bit(c->args[to].slot))
                    give_how(t, into, c->args[from].expr, false,
                             m == 0 ? GIVEN_GIVES : m == 1 ? GIVEN_GIVES_GRAPH : m == 2 ? GIVEN_ADDS : GIVEN_TAKES);
            }
            if (p && c->args[to].p && holds(t, type_of(c->args[from].expr)) &&
                (says_graph(c) ? (p->graph_hands & slot_bit(c->args[to].slot)) != 0
                               : c->args[to].p->shared_writes && in_place(c->decl)))
                give_how(t, into ? into : c->args[to].expr, c->args[from].expr, false, GIVEN_GRAPH);
        }
    }
    left_in_globals(t, n, c->s);
    for (int g = 0; g < c->s->tensor_global_count; g++) {
        const Iron_BorrowGlobal *of = &c->s->tensor_globals[g];
        for (ptrdiff_t to = 0; of->decl && of->behind_hands && to < count; to++) {
            const Iron_Node *into = root_decl(c->args[to].expr);
            if (!(of->behind_hands & slot_bit(c->args[to].slot)) || into == of->decl) continue;
            /* A tensor out of its lock goes into an argument. */
            if (is_channels(type_of(c->args[to].expr)))
                arrput(t->sends, ((Send){ channel_of(c->args[to].expr), of->decl, n, NULL, GIVEN_GLOBAL, of->name, NULL, false, NULL, NULL, false }));
            else if (into) {
                give_how(t, into, of->decl, hides(type_of(c->args[to].expr)), GIVEN_GLOBAL);
                arrlast(t->given[hmgeti(t->given, into)].value).global = of->name;
            }
        }
    }
    for (int g = 0; g < c->s->tensor_global_count; g++) {
        const Iron_BorrowGlobal *to = &c->s->tensor_globals[g];
        const bool channel = to->decl && is_sync(iron_borrow_type_of_global(to->decl, to->name), "Channel");
        for (int form = 0; to->decl && form < 3; form++) {
            const uint64_t slots = form == 0 ? to->gets : form == 1 ? to->gets_run : to->gets_caught;
            const int how = form == 0 ? GIVEN_ITSELF : form == 1 ? GIVEN_RUN : GIVEN_CAUGHT;
            for (ptrdiff_t i = 0; slots && i < count; i++) {
                if (!(slots & slot_bit(c->args[i].slot))) continue;
                if (form == 2 && (to->gets_run & slot_bit(c->args[i].slot))) continue;
                if (channel) arrput(t->sends, ((Send){ to->decl, c->args[i].expr, n, NULL, how, NULL, NULL, false, NULL, NULL, false }));
                else if (form) give_how(t, to->decl, c->args[i].expr, true, how);
                else give_as(t, to->decl, c->args[i].expr, to->name, true, true);
            }
        }
        if (to->decl) read_kept(t, n, to->decl, NULL, to->name, channel ? to->decl : NULL, to->behind, sent);
    }
}

static void twin_at(Iron_Tensors *t, const Iron_Node *place) {
    for (int depth = 0; place && depth < 16; depth++) {
        const Iron_Node *d = root_decl(place);
        if (!d) return;
        hmput(t->twin_locks, d, 1);
        if (is_global(d) || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL && d->kind != IRON_NODE_FOR)) return;
        place = d->kind == IRON_NODE_FOR ? ((const Iron_ForStmt *)d)->iterable : init_of(d);
    }
}

/* Another lock takes the place of the one that `place` names, or of one in
 * it: `s.m = shared Mutex(w)`, `ms.reverse()`. The names it is copied from lead
 * to the same place. */
static void relock_at(Iron_Tensors *t, const Iron_Node *place) {
    for (int depth = 0; place && depth < 16; depth++) {
        const Iron_Node *d = root_decl(place);
        if (!d || hmgeti(t->relocked, d) >= 0) return;
        hmputs(t->relocked, (NodeSet){ d });
        if (is_global(d) || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL && d->kind != IRON_NODE_FOR)) return;
        place = d->kind == IRON_NODE_FOR ? ((const Iron_ForStmt *)d)->iterable : init_of(d);
        if (place && place->kind == IRON_NODE_RC) place = ((const Iron_RcExpr *)place)->inner;
    }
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

static const Iron_Node *run_by(const Iron_Node *n, const Call *c);
static Call call_as(Iron_Tensors *t, const Iron_Node *decl, const Call *c, ptrdiff_t first, ptrdiff_t skip);

/* The function value `f`, made by a function of the program, puts what it is
 * run with in a lock or on a channel that it captured: `put(w)`. */
static void take_given(Iron_Tensors *t, const Iron_Node *f, const Iron_Node *given, const Iron_Node *at, int depth) {
    const Iron_Node *d = decl_of(f);
    if (!f || depth > 8) return;
    if (d) {
        /* (everything that it was ever given) */
        for (ptrdiff_t i = 0; i < arrlen(hmget(t->given, d)); i++) {
            const Given g = hmget(t->given, d)[i];
            if (g.how == GIVEN_ITSELF && g.expr != f && g.expr != given) take_given(t, g.expr, given, at, depth + 1);
        }
        if (is_global(d) && !iron_borrow_decl_is_foreign(d)) take_given(t, init_of(d), given, at, depth + 1);
        return;
    }
    if (f->kind == IRON_NODE_INDEX) {
        take_given(t, ((const Iron_IndexExpr *)f)->object, given, at, depth + 1);
        return;
    }
    if (f->kind == IRON_NODE_RC) {
        take_given(t, ((const Iron_RcExpr *)f)->inner, given, at, depth + 1);
        return;
    }
    if (f->kind == IRON_NODE_ARRAY_LIT) {
        for (int i = 0; i < ((const Iron_ArrayLit *)f)->element_count; i++)
            take_given(t, ((const Iron_ArrayLit *)f)->elements[i], given, at, depth + 1);
        return;
    }
    if (!is_call(f)) {
        if (f->kind == IRON_NODE_FIELD_ACCESS) take_given(t, ((const Iron_FieldAccess *)f)->object, given, at, depth + 1);
        return;
    }
    Call c;
    call_of(t, f, &c);
    const uint64_t out = c.makes && c.s ? slot_bit(iron_borrow_summary_self_slot(c.s)) : IRON_BORROW_HANDS_IN_RESULT;
    for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
        const Iron_Node *e = c.args[i].expr;
        if (c.told ? c.args[i].p && (c.args[i].p->takes_hands & out) != 0 : false) {
            /* (`both(f, g)` runs them with it) */
            if (!is_sync(type_of(e), NULL) && !hides(type_of(e))) take_given(t, e, given, at, depth + 1);
            else if (is_channels(type_of(e))) arrput(t->sends, ((Send){ channel_of(e), given, at, NULL, GIVEN_ITSELF, NULL, NULL, false, NULL, NULL, false }));
            else put_at(t, e, given, true, 0);
        } else if (!c.told || (c.args[i].p && (c.args[i].p->hands & out))) {
            take_given(t, e, given, at, depth + 1);
        }
    }
    for (int g = 0; c.told && g < c.s->tensor_global_count; g++) {
        const Iron_BorrowGlobal *to = &c.s->tensor_globals[g];
        if (!to->decl || !(to->takes_hands & out)) continue;
        if (is_sync(iron_borrow_type_of_global(to->decl, to->name), "Channel"))
            arrput(t->sends, ((Send){ to->decl, given, at, NULL, GIVEN_ITSELF, NULL, NULL, false, NULL, NULL, false }));
        else give_as(t, to->decl, given, to->name, true, true);
    }
    arrfree(c.args);
}

/* What the callee puts of one argument in another. */
static void read_args(Iron_Tensors *t, const Iron_Node *n, const Call *c, ptrdiff_t sent) {
    const ptrdiff_t count = arrlen(c->args);
    for (ptrdiff_t i = 0; i < count; i++)
        if (c->args[i].p && (c->args[i].p->behind & IRON_BORROW_TENSOR_RELOCKS)) relock_at(t, c->args[i].expr);
    for (ptrdiff_t i = 0; i < count; i++)
        if (c->args[i].p && (c->args[i].p->behind & IRON_BORROW_TENSOR_LOCKS_TANGLED)) twin_at(t, c->args[i].expr);
    for (ptrdiff_t from = 0; from < count; from++)
        for (ptrdiff_t to = 0; to < count; to++)
            if (from != to && c->args[from].p && (c->args[from].p->hands & slot_bit(c->args[to].slot)))
                put_in(t, c->args[to].expr, c->args[from].expr);
    /* Behind a lock of another argument, or on its channel. */
    for (ptrdiff_t from = 0; from < count; from++)
        for (ptrdiff_t to = 0; c->args[from].p && c->args[from].p->behind_hands && to < count; to++) {
            if (from == to || !(c->args[from].p->behind_hands & slot_bit(c->args[to].slot))) continue;
            /* (a channel that is put in the place of one of it: `j.swap(c)`) */
            if (is_channels(type_of(c->args[to].expr)) && is_channels(type_of(c->args[from].expr)))
                put_in(t, c->args[to].expr, c->args[from].expr);
            if (is_channels(type_of(c->args[to].expr)))
                arrput(t->sends, ((Send){ channel_of(c->args[to].expr), c->args[from].expr, n, NULL, GIVEN_ITSELF, NULL, NULL, false, NULL, NULL, false }));
            else put_at(t, c->args[to].expr, c->args[from].expr, true, 0);
        }
    read_left(t, n, c, sent);
}

static void read_call(Iron_Tensors *t, const Iron_Node *n) {
    Call c;
    call_of(t, n, &c);
    const ptrdiff_t count = arrlen(c.args), sent = arrlen(t->sends);
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && c.recv && is_sync(type_of(c.recv), "Channel") && mc->method && iron_channel_sends(mc->method) &&
        mc->arg_count > 0) {
        arrput(t->sends, ((Send){ channel_of(c.recv), mc->args[0], n, NULL, GIVEN_ITSELF, NULL, NULL, false, NULL, NULL, false }));
    } else if (!c.told && c.recv) {
        /* `ts.push(x)`, `g.set(x)`: a built-in method may keep what it is given. */
        for (ptrdiff_t i = 1; i < count; i++)
            if (holds(t, type_of(c.args[i].expr))) put_at(t, c.recv, c.args[i].expr, c.locks, 0);
    }
    if (mc && c.recv && mc->method && iron_list_method_changes(mc->method) && strcmp(mc->method, "push") != 0 &&
        decl_of(c.recv))
        hmputs(t->moved, (NodeSet){ decl_of(c.recv) });
    if (mc && c.recv && !c.decl && mc->method && iron_list_method_changes(mc->method) && strcmp(mc->method, "push") != 0 &&
        list_depth(behind(type_of(c.recv))) && hides(type_of(c.recv)))
        relock_at(t, c.recv);
    for (ptrdiff_t i = c.recv ? 1 : 0; i < count; i++) {
        /* A `var` parameter is changed in its place, and `link(ps)` may make
         * two elements that are handles share what is in them. */
        if (decl_of(c.args[i].expr) && c.args[i].p && c.args[i].p->shared_writes && list_depth(type_of(c.args[i].expr)) &&
            links(t, type_of(c.args[i].expr)))
            hmputs(t->moved, (NodeSet){ decl_of(c.args[i].expr) });
        if (decl_of(c.args[i].expr) && decl_of(c.args[i].expr)->kind == IRON_NODE_VAR_DECL && !(c.decl && !takes_var(c.decl)))
            hmputs(t->moved, (NodeSet){ decl_of(c.args[i].expr) });
    }
    if (c.told) read_args(t, n, &c, sent);
    /* `run(store, m, w)`: it runs `store` with the rest of what it is given. */
    for (ptrdiff_t i = 0; i < count; i++) {
        const Iron_Node *g = c.args[i].p && !c.args[i].p->calls ? NULL : lambda_of(c.args[i].expr);
        if (!g || g->kind != IRON_NODE_FUNC_DECL || (c.recv && i == 0)) continue;
        Call as = call_as(t, g, &c, c.recv ? 1 : 0, i);
        if (as.told) read_args(t, n, &as, arrlen(t->sends));
        arrfree(as.args);
    }
    if (c.by_value && !c.runs_known)
        for (ptrdiff_t i = c.recv ? 1 : 0; i < count; i++)
            if (holds(t, type_of(c.args[i].expr))) arrput(t->taken, ((Taken){ run_by(n, &c), c.args[i].expr, n }));
    for (ptrdiff_t f = 0; c.told && f < count; f++) {
        if (!c.args[f].p || !c.args[f].p->calls || lambda_of(c.args[f].expr)) continue;
        for (ptrdiff_t i = 0; i < count; i++)
            if (i != f && holds(t, type_of(c.args[i].expr))) arrput(t->taken, ((Taken){ c.args[f].expr, c.args[i].expr, n }));
    }
    /* `backward` runs the hooks of what is in its graph. */
    if (mc && c.recv && count > 1 && mc->method && strcmp(mc->method, "register_hook") == 0 && is_named(type_of(c.recv), "Tensor"))
        give_how(t, root_decl(c.recv) ? root_decl(c.recv) : c.recv, c.args[1].expr, false, GIVEN_HOOK);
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
            const Iron_Node *to = ((const Iron_AssignStmt *)n)->target;
            if (to && to->kind == IRON_NODE_IDENT && sym && sym->decl_node) {
                hmputs(t->rebound, (NodeSet){ sym->decl_node });
                arrput(t->renewals, n);
            } else if (to && hides(type_of(to))) relock_at(t, to);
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

/* All is read: what the function values that were run put where. */
static void read_taken(Iron_Tensors *t) {
    for (ptrdiff_t i = 0; i < arrlen(t->taken); i++) {
        const Taken x = t->taken[i];
        take_given(t, x.by, x.given, x.at, 0);
    }
    arrfree(t->taken);
}

Iron_Tensors *iron_tensors_read(const Iron_Node *decl, const Iron_Program *program,
                                const Iron_BorrowSummaries *table) {
    Iron_Tensors *t = calloc(1, sizeof(*t));
    if (!t) iron_oom_abort("tensor uses");
    t->decl = decl;
    t->table = table;
    t->program = program;
    t->whole = iron_borrow_whole_program(program);
    Iron_Visitor v = { t, read_visit, read_post };
    iron_ast_walk((Iron_Node *)decl, &v);
    arrfree(t->around);
    read_taken(t);
    return t;
}

static void feeds_free(Iron_Tensors *t);

void iron_tensors_free(Iron_Tensors *t) {
    if (!t) return;
    for (ptrdiff_t i = 0; i < hmlen(t->given); i++) arrfree(t->given[i].value);
    for (ptrdiff_t i = 0; i < arrlen(t->sends); i++) {
        arrfree(t->sends[i].from);
        arrfree(t->sends[i].graph);
        arrfree(t->sends[i].hooks);
        arrfree(t->sends[i].gives);
    }
    hmfree(t->given);
    hmfree(t->parent);
    hmfree(t->order);
    hmfree(t->holds);
    hmfree(t->assigned);
    hmfree(t->moved);
    hmfree(t->relocked);
    hmfree(t->keepers);
    hmfree(t->grown);
    hmfree(t->rebound);
    arrfree(t->renewals);
    hmfree(t->twin_locks);
    hmfree(t->apart);
    hmfree(t->updating);
    hmfree(t->read);
    arrfree(t->around);
    arrfree(t->ran);
    hmfree(t->hidden);
    hmfree(t->changes);
    arrfree(t->no_grad);
    feeds_free(t);
    arrfree(t->sends);
    free(t);
}

static bool lambda_param(const Iron_Node *f, const Iron_Node *d) {
    const Iron_LambdaExpr *l = f && f->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)f : NULL;
    for (int i = 0; l && i < l->param_count; i++)
        if (l->params[i] == d) return true;
    return false;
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
    bool             graph;   /* everything it was computed from, too */
    bool             unsaved; /* by an operator that keeps no number for `backward` */
    bool             numbers; /* past a cut of the graph */
    bool             layers;  /* say which layers change when they are run */
    int              in_lambda;
    const Iron_Node *init_of; /* in the initial value of this global */
    const char      *init_name;
    const Iron_Node *made;    /* the call whose result is read */
    const Iron_Node ***values; /* stb_ds: the lambdas and the functions that are met */
    const Iron_Node ***hooks; /* stb_ds: the function values that `backward` runs */
    const Iron_Node ***ran_hooks; /* stb_ds: those that it runs when a function value in the value does it */
    int              giving;  /* the function values are met for what they give: GIVES_* */
} Origins;

enum { GIVES_ITSELF = 1, GIVES_GRAPH };   /* ..as it is, or as what it is computed from too */

static uint64_t text_hash(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; s && *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ull;
    return h;
}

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
           a->loose == b->loose && a->done == b->done && a->turn == b->turn && a->nth == b->nth && a->list == b->list && a->side == b->side &&
           a->run == b->run && a->layer == b->layer && a->caught == b->caught && a->grad == b->grad && a->seen == b->seen && a->numbers == b->numbers && a->each == b->each &&
           a->sent == b->sent && a->adds == b->adds && a->does == b->does && a->gives == b->gives && a->left.root == b->left.root && a->left.path == b->left.path &&
           (a->field == b->field || (a->field && b->field && strcmp(a->field, b->field) == 0));
}

static void add_from(Origins *o, FromKind kind, const Iron_Node *node, const char *name) {
    From f = { kind, node, name, o->way };
    f.way.numbers = o->numbers;
    if (o->init_of && kind != FROM_GLOBAL && kind != FROM_CHANNEL) {
        /* (what a global was made as is the global's) */
        f.kind = FROM_GLOBAL;
        f.node = o->init_of;
        f.name = o->init_name;
    }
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

static void met_value(Origins *o, const Iron_Node *f) {
    for (ptrdiff_t i = 0; o->values && i < arrlen(*o->values); i++)
        if ((*o->values)[i] == f) return;
    if (o->values) arrput(*o->values, f);
}

static void read_taken(Iron_Tensors *t);

static void add_hook(const Iron_Node ***hooks, const Iron_Node *f) {
    for (ptrdiff_t k = 0; k < arrlen(*hooks); k++)
        if ((*hooks)[k] == f) return;
    arrput(*hooks, f);
}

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
    m.key.way.run = o->way.run;
    m.key.way.layer = o->way.layer;
    m.key.way.caught = o->way.caught;
    m.key.way.grad = o->way.grad;
    m.key.way.seen = o->way.seen;
    m.key.way.numbers = o->numbers || !o->graph;
    m.key.way.each = o->way.each;
    m.key.way.sent = o->way.sent;
    m.key.way.adds = o->way.adds;
    m.key.way.field = o->way.field;
    m.key.way.gives = o->way.gives;
    m.key.way.left.root = o->way.left.root;
    m.key.way.left.path = o->way.left.path;
    m.key.way.does = o->way.does;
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
    const Iron_Node *named = NULL;   /* a handle to the lock itself, on the way */
    for (int depth = 0; e && depth < 32; depth++) {
        switch ((int)e->kind) {
            case IRON_NODE_FIELD_ACCESS:
                path = (path ^ text_hash(((const Iron_FieldAccess *)e)->field)) * 1099511628211ull;
                e = ((const Iron_FieldAccess *)e)->object;
                break;
            case IRON_NODE_INDEX: {
                const Iron_Node *i = ((const Iron_IndexExpr *)e)->index;
                if (!i || i->kind != IRON_NODE_INT_LIT) goto other;
                path = (path ^ text_hash(((const Iron_IntLit *)i)->value)) * 1099511628213ull;
                e = ((const Iron_IndexExpr *)e)->object;
                break;
            }
            case IRON_NODE_IDENT: {
                const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
                const Iron_Node *d = sym ? sym->decl_node : NULL;
                if (!d || hmgeti(t->rebound, d) >= 0 ||
                    (path && hmgeti(t->relocked, d) >= 0))
                    goto other;
                if (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global &&
                    !((const Iron_ValDecl *)d)->binding_count) {
                    const Iron_Node *from = ((const Iron_ValDecl *)d)->init;
                    if (from && (from->kind == IRON_NODE_IDENT || from->kind == IRON_NODE_FIELD_ACCESS ||
                                 from->kind == IRON_NODE_INDEX)) {
                        if (!path && is_handle(type_of(from)) && is_sync(type_of(from), NULL)) named = d;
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
            default: goto other;
        }
    }
other:
    /* `val m = s.m` is one lock, whatever is put in `s` later. */
    if (!named) return false;
    lock->root = named;
    lock->path = 0;
    return true;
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
        if (g->how == GIVEN_GRAPH) continue;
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
    if ((!loop && !nth) || o->way.list) return;
    if (!list_apart(o->t, d, type_of(list))) {
        if (loop && d && !o->way.each) o->way.each = loop;
        return;
    }
    o->way.turn = loop;
    o->way.nth = nth;
    o->way.list = d;
}

/* The lock of the value `e`, or one somewhere in it. */
static bool lock_in(Iron_Tensors *t, const Iron_Node *e, Lock *lock) {
    if (!lock_place(t, e, lock)) {
        /* (one that is made right there) */
        const Iron_Node *made = e->kind == IRON_NODE_RC ? ((const Iron_RcExpr *)e)->inner : e;
        if (!made || !is_call(made) || !is_sync(type_of(e), NULL)) return false;
        *lock = (Lock){ e, 0, false };
        return true;
    }
    if (!is_sync(type_of(e), NULL)) lock->path = ANY_PATH;
    return true;
}

static void in_lock(Way *way, bool known, const Lock *lock) {
    way->side = SIDE_IN;
    if (way->lock.root) return;
    if (known) way->lock = *lock;
    else way->loose = true;
}

typedef struct { Iron_Tensors *t; bool collect, on; } GuardWalk;

static bool guard_visit(Iron_Visitor *v, Iron_Node *n) {
    GuardWalk *w = v->ctx;
    Iron_Tensors *t = w->t;
    if (w->collect) {
        const Iron_Node *init = n->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)n)->init : NULL;
        const Iron_Type *type = init ? type_of(init) : NULL;
        const bool plain = init && init->kind == IRON_NODE_METHOD_CALL && !((const Iron_MethodCallExpr *)init)->arg_count;
        const bool kept = init && ((const Iron_ValDecl *)n)->name && strcmp(((const Iron_ValDecl *)n)->name, "_") != 0;
        if (plain && kept && (is_named(type, "MlNoGradGuard") || is_named(type, "MlInferenceModeGuard")))
            arrput(t->no_grad, (const Iron_Node *)n);
        /* (one that may turn them on again) */
        else if (is_named(type, "MlGradModeGuard") || is_named(type, "MlInferenceModeGuard")) w->on = true;
        return true;
    }
    /* (one that is named again may end earlier) */
    const Iron_Node *d = decl_of(n);
    for (ptrdiff_t i = arrlen(t->no_grad) - 1; d && i >= 0; i--)
        if (t->no_grad[i] == d) arrdel(t->no_grad, i);
    return true;
}

/* Are gradients off where `n` runs, by a guard that stands before it in a
 * block around it? A guard counts for the thread that made it. */
static bool gradients_off(Iron_Tensors *t, const Iron_Node *n) {
    if (!t->guards) {
        t->guards = true;
        GuardWalk w = { t, true, false };
        Iron_Visitor v = { &w, guard_visit, NULL };
        iron_ast_walk((Iron_Node *)t->decl, &v);
        w.collect = false;
        if (w.on) arrsetlen(t->no_grad, 0);
        if (arrlen(t->no_grad)) iron_ast_walk((Iron_Node *)t->decl, &v);
    }
    if (!arrlen(t->no_grad)) return false;
    for (const Iron_Node *p = n; p; p = hmget(t->parent, p)) {
        if (p->kind == IRON_NODE_SPAWN || p->kind == IRON_NODE_LAMBDA) return false;
        if (p->kind != IRON_NODE_BLOCK) continue;
        for (ptrdiff_t i = 0; i < arrlen(t->no_grad); i++)
            if (hmget(t->parent, t->no_grad[i]) == p && hmget(t->order, t->no_grad[i]) < hmget(t->order, n)) return true;
    }
    return false;
}

/* `x` was captured by a function value that is not in view and changes it. */
static void run_origins(Origins *o, const Iron_Node *x, int how, const Iron_Node *maker) {
    const Way way = o->way;
    const bool locked = how == GIVEN_RUN_LOCKED || how == GIVEN_CAUGHT_LOCKED;
    Lock lock = { NULL, 0, false };
    const Iron_Type *type = type_of(x);
    if (locked && (!type || is_sync(type, NULL) || hides(type) || may_hide(type)))
        in_lock(&o->way, lock_in(o->t, x, &lock), &lock);
    else if (locked && !o->way.lock.root)
        o->way.lock = (Lock){ maker, 0, false };   /* a lock that the function made around it: one for each call */
    if (!locked) o->way.side = SIDE_ANY;           /* (it holds it, wherever it is kept itself) */
    const bool graph = o->graph;
    if (how == GIVEN_CAUGHT || how == GIVEN_CAUGHT_LOCKED) o->way.caught = true;
    else if (how == GIVEN_GIVES || how == GIVEN_GIVES_GRAPH || how == GIVEN_ADDS || how == GIVEN_TAKES) {
        o->way.caught = true;
        o->way.does |= how == GIVEN_GIVES ? DOES_GIVE : how == GIVEN_ADDS ? DOES_ADD : how == GIVEN_TAKES ? DOES_TAKE : DOES_GIVE_GRAPH;
        o->graph = how == GIVEN_GIVES_GRAPH || how == GIVEN_ADDS;
        if (how == GIVEN_ADDS && o->ran_hooks) o->hooks = o->ran_hooks;
    } else o->way.run = true;
    const Iron_Node ***const hooks = o->ran_hooks ? NULL : o->hooks;
    origins(o, x);
    o->hooks = hooks;
    o->graph = graph;
    o->way = way;
}

static void given_by_run(Origins *o, const Iron_Node *e);

/* `func later(f: func() -> Tensor) -> func() -> Int { return func() -> Int { return bump(f()) } }`:
 * a function value that is given changes what it gives, not what it holds. */
static void changed_by_run(Origins *o, const Iron_Node *x, int how, const Iron_Node *maker) {
    const Iron_Type *type = type_of(x);
    if (how != GIVEN_RUN || !type || type->kind != IRON_TYPE_FUNC) {
        run_origins(o, x, how, maker);
        return;
    }
    const Way way = o->way;
    o->way.side = SIDE_ANY;
    o->way.run = true;
    given_by_run(o, x);
    o->way = way;
}

static void hidden_global(Origins *o, const Iron_BorrowGlobal *g);
static From *values_in(Iron_Tensors *t, const Iron_Node *e, bool layers, const Iron_Node ***values);
static const Iron_Node *field_of(Iron_FieldAccess *fa, const Iron_Node *e, const char *field);
static const Iron_Node *runs_of(Iron_FieldAccess *fa, const Iron_BorrowParamSummary *p, const Iron_Node *e);
static const Iron_Node *run_by(const Iron_Node *n, const Call *c);
static void given_origins(Origins *o, const Iron_Node *d, const char *name) {
    ptrdiff_t at = hmgeti(o->t->given, d);
    for (ptrdiff_t i = 0; at >= 0 && i < arrlen(o->t->given[at].value); i++) {
        const Given *g = &o->t->given[at].value[i];
        if (g->name && name && strcmp(g->name, name) != 0) continue;
        if (g->kept && o->itself) continue;
        if (g->how == GIVEN_GRAPH && (!o->graph || gradients_off(o->t, g->expr))) continue;
        if (g->how == GIVEN_HOOK) {
            if (o->hooks) add_hook(o->hooks, g->expr);
            continue;
        }
        if (g->how == GIVEN_RUN) {
            changed_by_run(o, g->expr, g->how, hmget(o->t->parent, g->expr));
            continue;
        }
        if (g->how == GIVEN_RUN_LOCKED || g->how == GIVEN_CAUGHT ||
            g->how == GIVEN_CAUGHT_LOCKED || g->how == GIVEN_GIVES || g->how == GIVEN_GIVES_GRAPH || g->how == GIVEN_ADDS ||
            g->how == GIVEN_TAKES) {
            run_origins(o, g->expr, g->how, hmget(o->t->parent, g->expr));
            continue;
        }
        if (g->how == GIVEN_GLOBAL) {
            const Way way = o->way;
            if (way.side == SIDE_OPEN) continue;
            o->way.side = SIDE_ANY;
            hidden_global(o, &(Iron_BorrowGlobal){ .decl = g->expr, .name = g->global });
            o->way = way;
            continue;
        }
        if (g->how == GIVEN_MADE) {
            const bool run = o->way.run;
            o->way.run = true;
            add_from(o, FROM_CALL, g->expr, NULL);
            o->way.run = run;
            continue;
        }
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

/* A global, what the function put in it, and the globals that its initial
 * value was made of. */
static void global_origins(Origins *o, const Iron_Node *d, const char *name) {
    add_from(o, FROM_GLOBAL, d, name);
    if (!first_time(o, d, name)) return;
    given_origins(o, d, name);
    Iron_Node *init = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init : ((const Iron_VarDecl *)d)->init;
    if (!init || iron_borrow_decl_is_foreign(d)) return;
    if (hmgeti(o->t->read, init) < 0) {
        hmputs(o->t->read, (NodeSet){ init });
        Iron_Visitor v = { o->t, read_visit, read_post };
        iron_ast_walk(init, &v);
        read_taken(o->t);
    }
    const Iron_Node *of = o->init_of;
    const char *of_name = o->init_name;
    o->init_of = d;
    o->init_name = name;
    origins(o, init);
    o->init_of = of;
    o->init_name = of_name;
}

static void symbol_origins(Origins *o, const Iron_Symbol *sym, const Iron_Type *type) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (d && sym->sym_kind == IRON_SYM_FUNCTION) met_value(o, d);
    if (!d || sym->sym_kind == IRON_SYM_FUNCTION || sym->sym_kind == IRON_SYM_TYPE) return;
    if (o->t->asked && lambda_param(o->t->asked, d)) {
        add_from(o, FROM_UNKNOWN, d, NULL);
        return;
    }
    if (is_sync(type, "Channel")) add_from(o, FROM_CHANNEL, d == o->t->decl || own_param(o->t, d) ? d : channel_of_symbol(sym), NULL);
    if (is_global(d)) {
        if (!is_sync(type, "Channel")) global_origins(o, d, sym->name);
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
    met_value(o, f);
    const Iron_LambdaExpr *l = (const Iron_LambdaExpr *)f;
    const bool caught = o->way.caught, seen = o->way.seen;
    o->way.caught = o->way.seen = true;
    o->in_lambda++;
    for (int i = 0; i < l->capture_count; i++) {
        const Iron_Symbol *sym = l->captures[i].sym;
        const Iron_Type *ct = l->captures[i].type ? l->captures[i].type : sym ? sym->type : NULL;
        const Way way = o->way;
        if (sym && holds(o->t, ct)) symbol_origins(o, sym, ct);
        o->way = way;
    }
    o->in_lambda--;
    o->way.caught = caught;
    o->way.seen = seen;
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

/* The layers that change a tensor of their own when they are run with an
 * option set. */
static const struct { const char *type, *field; } OPTIONAL[] = {
    { "MlInstanceNorm1d", "track_running_stats" }, { "MlInstanceNorm2d", "track_running_stats" },
    { "MlInstanceNorm3d", "track_running_stats" }, { "MlEmbeddingBag", "max_norm" }, { NULL, NULL },
};

static bool is_optional_layer(const Iron_Type *type) {
    for (int i = 0; OPTIONAL[i].type; i++)
        if (is_named(type, OPTIONAL[i].type)) return true;
    return false;
}

/* Is the option `field` of a layer possibly set in the value? No when all
 * that it is given is in view: `X.of(..)`, a literal, assignments. */
static bool option_set(Iron_Tensors *t, const Iron_Node *e, const char *field, int depth);

static bool is_off(const Iron_Node *e) {
    return e && (e->kind == IRON_NODE_NULL_LIT || (e->kind == IRON_NODE_BOOL_LIT && !((const Iron_BoolLit *)e)->value));
}

typedef struct { const Iron_Node *decl; const char *field; Iron_Tensors *t; bool set; } Option;

static bool option_visit(Iron_Visitor *v, Iron_Node *n) {
    Option *o = v->ctx;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
        if (a->target && a->target->kind == IRON_NODE_FIELD_ACCESS && root_decl(a->target) == o->decl) {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)a->target;
            if (fa->field && strcmp(fa->field, o->field) == 0 && !is_off(a->value)) o->set = true;
        } else if (decl_of(a->target) == o->decl && option_set(o->t, a->value, o->field, 1)) {
            o->set = true;
        }
    }
    /* (as a `var` argument: anything may have been set) */
    if (is_call(n)) {
        Call c;
        call_of(o->t, n, &c);
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++)
            if (decl_of(c.args[i].expr) == o->decl && c.args[i].p &&
                (c.args[i].p->writes || (c.decl && !iron_borrow_decl_is_foreign(c.decl) && takes_var(c.decl))))
                o->set = true;
        arrfree(c.args);
    }
    return !o->set;
}

static bool option_set(Iron_Tensors *t, const Iron_Node *e, const char *field, int depth) {
    if (!e || depth > 8) return true;
    const Iron_Node *d = decl_of(e);
    if (d) {
        if (d->kind == IRON_NODE_VAL_DECL && !is_global(d) && !((const Iron_ValDecl *)d)->binding_count)
            return option_set(t, ((const Iron_ValDecl *)d)->init, field, depth + 1);
        if (d->kind != IRON_NODE_VAR_DECL || is_global(d)) return true;
        Option o = { d, field, t, option_set(t, ((const Iron_VarDecl *)d)->init, field, depth + 1) };
        Iron_Visitor v = { &o, option_visit, NULL };
        if (!o.set) iron_ast_walk((Iron_Node *)t->decl, &v);
        return o.set;
    }
    if (e->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
        if (mc->method && strcmp(mc->method, "copy") == 0 && !is_type_name(mc->object))
            return option_set(t, mc->object, field, depth + 1);
        return !(is_type_name(mc->object) && mc->method && strcmp(mc->method, "of") == 0);
    }
    const Iron_Type *type = behind(type_of(e));
    const Iron_ObjectDecl *od = type && type->kind == IRON_TYPE_OBJECT ? type->object.decl : NULL;
    Iron_Node *const *args = e->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)e)->args
                             : e->kind == IRON_NODE_CONSTRUCT ? ((const Iron_ConstructExpr *)e)->args : NULL;
    const int count = e->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)e)->arg_count
                      : e->kind == IRON_NODE_CONSTRUCT ? ((const Iron_ConstructExpr *)e)->arg_count : 0;
    /* (their `init` takes the fields in their order) */
    for (int i = 0; od && count == od->field_count && i < count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, field) == 0) return !is_off(args[i]);
    }
    return true;
}

/* A layer that changes what it keeps only with an option: does this call
 * make one with the option set? */
static bool makes_changing(Iron_Tensors *t, const Iron_Node *n, const Call *c) {
    const Iron_MethodDecl *md = c->decl && c->decl->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)c->decl : NULL;
    if (n->kind != IRON_NODE_METHOD_CALL || !md || !md->type_name || !iron_origin_is_standard(md->span.filename) ||
        !md->method_name || strcmp(md->method_name, "new_with") != 0 || arrlen(c->args) != 1)
        return false;
    for (int i = 0; OPTIONAL[i].type; i++)
        if (strcmp(OPTIONAL[i].type, md->type_name) == 0) return option_set(t, c->args[0].expr, OPTIONAL[i].field, 0);
    return false;
}

/* Has the object a method that updates statistics it keeps? */
static bool is_updating(Iron_Tensors *t, const Iron_Type *type) {
    const Iron_ObjectDecl *od = type && type->kind == IRON_TYPE_OBJECT ? type->object.decl : NULL;
    if (!od || !od->name || iron_sync_type(type)) return false;
    ptrdiff_t at = hmgeti(t->updating, (const void *)od);
    if (at >= 0) return t->updating[at].value;
    bool yes = false;
    int total = t->program ? t->program->decl_count + t->program->prelude_decl_count : 0;
    for (int i = 0; !yes && i < total; i++) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)t->program->decls[i];
        if (!md || md->kind != IRON_NODE_METHOD_DECL || !md->type_name || strcmp(md->type_name, od->name) != 0) continue;
        const Iron_BorrowSummary *s = iron_borrow_summary_of(t->table, (const Iron_Node *)md);
        const int self = s ? iron_borrow_summary_self_slot(s) : -1;
        yes = self >= 0 && s->params[self].updates;
    }
    hmput(t->updating, (const void *)od, yes);
    return yes;
}

static void hidden_global(Origins *o, const Iron_BorrowGlobal *g);
static void graph_of_args(Origins *o, const Call *c);

/* What the value was computed from: every tensor that went into the call, or
 * those that its function names. */
static void graph_origins(Origins *o, const Iron_Node *n, const Call *c) {
    const Way way = o->way;
    add_from(o, FROM_CALL, n, NULL);
    const bool off = gradients_off(o->t, n);
    if (off || (c->decl && cuts_graph(c->decl))) {
        /* What it gives back of its arguments: with the graph that has, or as
         * the numbers that a later operator keeps for `backward`. */
        const uint64_t back = c->makes && c->s ? slot_bit(iron_borrow_summary_self_slot(c->s))
                                               : IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_IN_RESULT | IRON_BORROW_HANDS_OUT_OF;
        const bool library = c->decl && iron_origin_is_standard(c->decl->span.filename);
        if (library && o->unsaved) return;
        o->graph = !library;
        const bool numbers = o->numbers;
        o->numbers = library;
        if (c->runs && c->runs->kind == IRON_NODE_LAMBDA && first_time(o, c->runs, "()")) given_origins(o, c->runs, NULL);
        for (ptrdiff_t i = 0; i < arrlen(c->args); i++) {
            if (c->told ? c->args[i].p && (c->args[i].p->hands & back) : !c->by_value) origins(o, c->args[i].expr);
            o->way = way;
        }
        o->graph = true;
        o->numbers = numbers;
        return;
    }
    const bool unsaved = o->unsaved;
    o->made = n;
    if (!says_graph(c)) o->unsaved = c->decl && saves_nothing(c->decl);
    graph_of_args(o, c);
    o->unsaved = unsaved;
}

static void graph_of_args(Origins *o, const Call *c) {
    const Way way = o->way;
    const bool unsaved = o->unsaved;
    const bool says = says_graph(c);
    const uint64_t out = c->makes && c->s ? slot_bit(iron_borrow_summary_self_slot(c->s)) : IRON_BORROW_HANDS_IN_RESULT;
    for (ptrdiff_t i = 0; i < arrlen(c->args); i++) {
        if (says && !c->args[i].p) continue;
        /* `hooked(acc)`: a hook on it changes `acc` in `backward`. */
        if (says && (c->args[i].p->run_hands & out)) changed_by_run(o, c->args[i].expr, GIVEN_RUN, o->made);
        if (says && (c->args[i].p->run_hands_locked & out)) changed_by_run(o, c->args[i].expr, GIVEN_RUN_LOCKED, o->made);
        o->way = way;
        const bool back = says && (c->args[i].p->hands & (c->makes ? out : IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_IN_RESULT |
                                                                           IRON_BORROW_HANDS_OUT_OF));
        const bool computed = !says || (c->args[i].p->graph_hands & out);
        if (!computed && !(back && !unsaved)) continue;
        /* (what it only gives back is kept by nothing in it; and without its
         * graph it is the numbers alone) */
        if (says) o->unsaved = unsaved && back;
        o->graph = computed;
        origins(o, c->args[i].expr);
        o->graph = true;
        o->unsaved = unsaved;
        o->way = way;
    }
    if (says) {
        /* `via(func(x) -> Tensor { .. }, x)`: what it runs may be what it gives. */
        for (ptrdiff_t i = 0; i < arrlen(c->args); i++) {
            const Iron_Type *ft = type_of(c->args[i].expr);
            if (ft && ft->kind == IRON_TYPE_FUNC && c->args[i].p && (c->args[i].p->graph_hands & out)) given_by_run(o, c->args[i].expr);
        }
        for (int i = 0; i < c->s->tensor_global_count; i++) {
            if (c->s->tensor_globals[i].graph_hands & out) hidden_global(o, &c->s->tensor_globals[i]);
            o->way = way;
        }
        return;
    }
    if (c->by_value && !c->runs_known && o->made) given_by_run(o, run_by(o->made, c));
    if (c->runs) function_origins(o, c->runs);
    if (c->runs && c->runs->kind == IRON_NODE_LAMBDA && first_time(o, c->runs, "()")) given_origins(o, c->runs, NULL);
    o->way = way;
    for (int i = 0; c->s && i < c->s->read_global_count; i++) {
        const Iron_BorrowGlobal *g = &c->s->read_globals[i];
        if (g->decl && holds(o->t, iron_borrow_type_of_global(g->decl, g->name))) global_origins(o, g->decl, g->name);
        o->way = way;
    }
}

/* The lock that is the global, or one in it. */
static Lock global_lock(const Iron_BorrowGlobal *g) {
    const bool own = is_sync(iron_borrow_type_of_global(g->decl, g->name), NULL) &&
                     !(g->decl->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)g->decl)->binding_count);
    return (Lock){ g->decl, own ? 0 : ANY_PATH, false };
}

/* What is behind the lock of the global, or comes out of it as a channel. */
static void hidden_global(Origins *o, const Iron_BorrowGlobal *g) {
    if (!g->decl) return;
    if (is_sync(iron_borrow_type_of_global(g->decl, g->name), "Channel")) add_from(o, FROM_CHANNEL, g->decl, NULL);
    else global_origins(o, g->decl, g->name);
}

/* What the result has of the locks of globals, and of function values that
 * change one. */
static void result_of_globals(Origins *o, const Call *c, uint64_t out) {
    const Way way = o->way;
    for (int i = 0; i < c->s->tensor_global_count; i++) {
        const Iron_BorrowGlobal *g = &c->s->tensor_globals[i];
        if (!g->decl) continue;
        if (g->behind_hands & out) {
            o->way.side = SIDE_ANY;
            o->way.loose = true;
            hidden_global(o, g);
            o->way = way;
        }
        if (g->caught_hands & out) {
            o->way.caught = true;
            hidden_global(o, g);
            o->way = way;
        }
        if (g->caught_hands_locked & out) {
            const Lock lock = global_lock(g);
            in_lock(&o->way, true, &lock);
            o->way.caught = true;
            hidden_global(o, g);
            o->way = way;
        }
        for (int m = 0; m < 4; m++) {
            if (!((m == 0 ? g->gives_hands : m == 1 ? g->gives_graph_hands : m == 2 ? g->adds_hands : g->takes_hands) & out)) continue;
            const bool graph = o->graph;
            o->way.caught = true;
            o->way.does |= m == 0 ? DOES_GIVE : m == 1 ? DOES_GIVE_GRAPH : m == 2 ? DOES_ADD : DOES_TAKE;
            o->graph = m == 1 || m == 2;
            hidden_global(o, g);
            o->graph = graph;
            o->way = way;
        }
        for (int locked = 0; locked < 2; locked++) {
            if (!((locked ? g->run_hands_locked : g->run_hands) & out)) continue;
            const Lock lock = global_lock(g);
            if (locked) in_lock(&o->way, true, &lock);
            o->way.run = true;
            hidden_global(o, g);
            o->way = way;
        }
    }
    const Iron_BorrowParamSummary *self = c->makes && iron_borrow_summary_self_slot(c->s) >= 0
                                              ? iron_borrow_summary_param(c->s, iron_borrow_summary_self_slot(c->s)) : NULL;
    if ((c->s->result_tensors | (self ? self->behind : 0)) & IRON_BORROW_TENSOR_GAINS) {
        o->way.run = true;
        o->way.layer = true;
        add_from(o, FROM_CALL, o->made, NULL);
        o->way = way;
    }
}

/* The value that the call `n` runs. */
static const Iron_Node *run_by(const Iron_Node *n, const Call *c) {
    return n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : c->recv;
}

static bool may_run(const Iron_Type *type);

/* A parameter that is a function value, or a value of an interface. */
static bool is_function(const From *from) {
    const Iron_Node *d = from->kind == FROM_PARAM ? from->node : NULL;
    return d && d->kind == IRON_NODE_PARAM && may_run(((const Iron_Param *)d)->resolved_type);
}

/* What is behind the function value `e` for what it gives. Read once while a
 * question lasts: `comp(f, f)` of a `comp(g, g)` asks twice at every level, and
 * `n = n.next()` asks itself. */
static Gives gives_of(Iron_Tensors *t, const Iron_Node *e, int giving) {
    /* (the node of a field may be made up: field_of) */
    const bool field = e->kind == IRON_NODE_FIELD_ACCESS;
    GivesKey key;
    memset(&key, 0, sizeof(key));
    const Iron_Node *of = field ? ((const Iron_FieldAccess *)e)->object : e;
    /* (a name is the same wherever it is written) */
    const Iron_Node *d = of && of->kind == IRON_NODE_IDENT ? decl_of(of) : NULL;
    key.of = d ? d : of;
    key.field = field ? text_hash(((const Iron_FieldAccess *)e)->field) : 0;
    key.giving = (uint64_t)giving;
    const ptrdiff_t at = hmgeti(t->gives, key);
    if (at >= 0) return t->gives[at].value.read ? t->gives[at].value : (Gives){ NULL, NULL, false };
    hmput(t->gives, key, ((Gives){ NULL, NULL, false }));
    Gives g = { NULL, NULL, true };
    Origins by = { .t = t, .use = e, .values = &g.values, .giving = giving };
    origins(&by, e);
    hmfree(by.met);
    g.from = by.found;
    hmput(t->gives, key, g);
    return g;
}

static void gives_free(Iron_Tensors *t) {
    for (ptrdiff_t i = 0; i < hmlen(t->gives); i++) {
        arrfree(t->gives[i].value.from);
        arrfree(t->gives[i].value.values);
    }
    hmfree(t->gives);
}

/* What the function values in `e` give back of what they captured. */
static void given_by_run(Origins *o, const Iron_Node *e) {
    if (!e || o->t->running > 200) return;
    o->t->running++;
    const Gives g = gives_of(o->t, e, o->graph ? GIVES_GRAPH : GIVES_ITSELF);
    const From *from = g.from;
    const Iron_Node *const *values = g.values;
    const Way way = o->way;
    for (ptrdiff_t i = 0; i < arrlen(values); i++) {
        if (values[i]->kind == IRON_NODE_LAMBDA && first_time(o, values[i], "()")) given_origins(o, values[i], NULL);
        o->way = way;
    }
    for (ptrdiff_t i = 0; i < arrlen(from); i++) {
        /* (a parameter stands for what the caller's function gives) */
        if (from[i].kind == FROM_PARAM && o->t->gave && !way.run && !from[i].way.run && is_function(&from[i]) &&
            ((from[i].way.does & DOES_GIVE) || !(from[i].way.does || from[i].way.caught))) {
            bool met = false;
            for (ptrdiff_t k = 0; !met && k < arrlen(*o->t->gave); k++) met = (*o->t->gave)[k] == from[i].node;
            if (!met) arrput(*o->t->gave, from[i].node);
        }
        /* (..and for what it changes of that) */
        if (way.run && is_function(&from[i]) && !from[i].way.caught && !from[i].way.does) {
            add_from(o, FROM_PARAM, from[i].node, from[i].name);
            continue;
        }
        /* (what was sent has what it captured) */
        if (!(from[i].way.does & (DOES_GIVE | (o->graph ? DOES_GIVE_GRAPH : 0))) && !(o->graph && is_function(&from[i])) &&
            from[i].kind != FROM_CHANNEL)
            continue;
        o->way.loose = o->way.loose || from[i].way.loose || from[i].way.lock.root;
        if (o->way.side == SIDE_IN) o->way.side = SIDE_ANY;
        o->way.gives = from[i].kind == FROM_CHANNEL;
        add_from(o, from[i].kind, from[i].node, from[i].name);
        o->way = way;
    }
    if (--o->t->running == 0) gives_free(o->t);
}

/* May the result of the call have what its argument gives when it is run? A
 * function of the program says so. */
static bool gives_run(const Call *c, const Iron_BorrowParamSummary *p) {
    if (!p) return false;
    return says_graph(c) && !iron_origin_is_library_stub(c->decl->span.filename) ? p->behind & IRON_BORROW_TENSOR_GIVES_RUN
                                                                                : p->calls || (p->behind & IRON_BORROW_TENSOR_GIVES_RUN);
}

static void call_origins(Origins *o, const Iron_Node *n) {
    if (!first_time(o, n, NULL)) return;
    Call c;
    call_of(o->t, n, &c);
    const ptrdiff_t count = arrlen(c.args);
    if (o->graph && !c.locks && !(c.recv && is_sync(type_of(c.recv), NULL))) {
        graph_origins(o, n, &c);
        arrfree(c.args);
        return;
    }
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
            Iron_FieldAccess field;
            const Iron_Node *by = run_by(n, &c);
            if (!c.runs_known) given_by_run(o, by && by == c.recv ? field_of(&field, by, method) : by);
            all = true;
        }
    } else if (c.told && !(c.makes && c.s->declared)) {
        const uint64_t out = c.makes ? slot_bit(iron_borrow_summary_self_slot(c.s))
                                     : IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_IN_RESULT | IRON_BORROW_HANDS_OUT_OF;
        /* `ts.filter(f)`, `ts.last()`: elements, whatever the list's own
         * code shows of it; `ts.map(f)`: what `f` gives. */
        const bool maps = method && strstr(method, "map");
        if (o->layers && !o->in_lambda && makes_changing(o->t, n, &c)) o->way.layer = true;
        add_from(o, FROM_CALL, n, NULL);
        o->way = way;
        o->made = n;
        result_of_globals(o, &c, out);
        for (ptrdiff_t i = 0; i < count; i++) {
            const Iron_Node *f = lambda_of(c.args[i].expr);
            const Iron_BorrowParamSummary *p = c.args[i].p;
            const Iron_Type *ft = type_of(c.args[i].expr);
            if (f && (f->kind != IRON_NODE_LAMBDA || !p || gives_run(&c, p))) given_back(o, f, &c);
            Iron_FieldAccess field;
            if (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
            /* (a function that the result runs is not one that gives what that gives) */
            if (o->giving && p && ft && (ft->kind == IRON_TYPE_FUNC || (!may_hide(ft) && !hides(ft))) && says_graph(&c) && !iron_origin_is_library_stub(c.decl->span.filename)) {
                if (p->gives_hands & out) run_origins(o, c.args[i].expr, GIVEN_GIVES, n);
                if (o->giving == GIVES_GRAPH && (p->gives_graph_hands & out)) run_origins(o, c.args[i].expr, GIVEN_GIVES_GRAPH, n);
                continue;
            }
            if (gives_run(&c, p) && (!f || f->kind == IRON_NODE_PARAM) && ft && (ft->kind == IRON_TYPE_FUNC || may_hide(ft)))
                given_by_run(o, runs_of(&field, p, c.args[i].expr));
            if (p && (p->behind & IRON_BORROW_TENSOR_GRADIENT)) o->way.grad = true;
            if ((p && (p->hands & out)) || (list && i == 0 && !maps)) origins(o, c.args[i].expr);
            o->way = way;
            if (p && (p->run_hands & out)) changed_by_run(o, c.args[i].expr, GIVEN_RUN, n);
            if (p && (p->run_hands_locked & out)) run_origins(o, c.args[i].expr, GIVEN_RUN_LOCKED, n);
            if (p && (p->caught_hands & out)) run_origins(o, c.args[i].expr, GIVEN_CAUGHT, n);
            if (p && (p->caught_hands_locked & out)) run_origins(o, c.args[i].expr, GIVEN_CAUGHT_LOCKED, n);
            if (p && (p->gives_hands & out)) run_origins(o, c.args[i].expr, GIVEN_GIVES, n);
            if (p && (p->gives_graph_hands & out)) run_origins(o, c.args[i].expr, GIVEN_GIVES_GRAPH, n);
            if (p && (p->adds_hands & out)) run_origins(o, c.args[i].expr, GIVEN_ADDS, n);
            if (p && (p->takes_hands & out)) run_origins(o, c.args[i].expr, GIVEN_TAKES, n);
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
            else if (!o->way.lock.root) {
                o->way.loose = true;
                o->way.left = lock;    /* (no root: it has no place) */
            }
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

/* `p.a` of `val p = Pair(x, y)`: `x`, when nothing else is put in `p`. With
 * `lock`, something may be put behind a lock of it: that is the same lock. */
static const Iron_Node *part_in(Iron_Tensors *t, const Iron_FieldAccess *fa, bool graph, bool lock) {
    const Iron_Node *d = decl_of(fa->object);
    if (!d || d->kind != IRON_NODE_VAL_DECL || is_global(d) || ((const Iron_ValDecl *)d)->binding_count) return NULL;
    ptrdiff_t at = hmgeti(t->given, d);
    if (at < 0 || !arrlen(t->given[at].value) || hmgeti(t->assigned, d) >= 0) return NULL;
    /* (which part a graph went to is not known) */
    for (ptrdiff_t i = 1; i < arrlen(t->given[at].value); i++)
        if (!(lock && t->given[at].value[i].locked) && (graph || t->given[at].value[i].how != GIVEN_GRAPH)) return NULL;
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

static const Iron_Node *part_of(Iron_Tensors *t, const Iron_FieldAccess *fa, bool graph) { return part_in(t, fa, graph, false); }

static Lock lock_id(Iron_Tensors *t, const Iron_Node *e);

/* `p.a` of `val p = Two(shared Mutex(x), shared Mutex(y))` when something was put
 * behind a lock of `p` later: what this lock had, and what was put in it. */
static bool one_lock_origins(Origins *o, const Iron_FieldAccess *fa) {
    const Iron_Node *part = part_in(o->t, fa, o->graph, true), *d = decl_of(fa->object);
    if (!part || !first_time(o, (const Iron_Node *)fa, NULL)) return part != NULL;
    const Lock own = lock_id(o->t, (const Iron_Node *)fa);
    const Given *all = hmget(o->t->given, d);
    for (ptrdiff_t i = 0; i < arrlen(all); i++)
        if (all[i].locked && all[i].how != GIVEN_ITSELF) return false;
    const Way way = o->way;
    origins(o, part);
    o->way = way;
    for (ptrdiff_t i = 0; i < arrlen(hmget(o->t->given, d)); i++) {
        const Given g = hmget(o->t->given, d)[i];
        if (!g.locked || o->itself || way.side == SIDE_OPEN) continue;
        const Lock into = g.lock ? lock_id(o->t, g.lock) : (Lock){ NULL, 0, false };
        if (own.root && into.root && !same_lock(&own, &into)) continue;
        const Iron_Node *loop = loop_around(o->t, g.expr);
        if (loop && d != loop && !is_within(o->t, d, loop)) o->way.kept = true;
        o->way.side = SIDE_ANY;
        origins(o, g.expr);
        o->way = way;
    }
    return true;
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
    if (t && (t->kind == IRON_TYPE_VOID || !holds(o->t, t)) && is_call(e) && hmgeti(o->t->keepers, e) >= 0) {
        add_from(o, FROM_CALL, e, NULL);   /* (what it made and left somewhere: read_kept) */
        return;
    }
    if (t && !holds(o->t, t) && !is_sync(t, NULL)) return;
    if (t && o->way.side == SIDE_IN && !is_sync(t, NULL) && !may_hide(t)) return;
    const Way way = o->way;
    if (o->layers && !o->in_lambda && !o->way.layer && is_updating(o->t, behind(t))) o->way.layer = true;
    switch ((int)e->kind) {
        case IRON_NODE_NULL_LIT: break;
        case IRON_NODE_IDENT:        symbol_origins(o, ((const Iron_Ident *)e)->resolved_sym, t); break;
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_Node *part = part_of(o->t, (const Iron_FieldAccess *)e, o->graph);
            if (o->way.side == SIDE_ANY && !may_hide(t) && !is_sync(t, NULL) &&
                hides(type_of(((const Iron_FieldAccess *)e)->object)))
                o->way.side = SIDE_OPEN;
            if (!part && is_sync(t, NULL) && !is_sync(t, "Channel") && one_lock_origins(o, (const Iron_FieldAccess *)e)) break;
            const Iron_Node *of = part ? NULL : decl_of(((const Iron_FieldAccess *)e)->object);
            if (of && (of == o->t->decl || own_param(o->t, of))) o->way.field = ((const Iron_FieldAccess *)e)->field;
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

static void put_use(Iron_TensorUse **uses, const Iron_Node *at, const char *name, bool write, From *from) {
    if (arrlen(from)) arrput(*uses, ((Iron_TensorUse){ .at = at, .name = name, .write = write, .from = from }));
    else arrfree(from);
}

static void add_use(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *e, bool write, Iron_TensorUse **uses) {
    if (write && iron_thread_native_archive(behind(type_of(e)))) {
        add_use(t, at, e, false, uses);
        From *own = origins_at(t, e, e, true);
        put_use(uses, at, name_of(e), true, own);
        return;
    }
    const Iron_Node **gave = NULL, ***const was = t->gave;
    t->gave = &gave;
    From *from = origins_at(t, e, e, false);
    t->gave = was;
    if (arrlen(gave) && !arrlen(from)) arrput(from, ((From){ .kind = FROM_UNKNOWN, .node = e }));
    const ptrdiff_t before = arrlen(*uses);
    put_use(uses, at, name_of(e), write, from);
    if (arrlen(*uses) > before) arrlast(*uses).gave = gave;
    else arrfree(gave);
}

/* The same, for a callee that says what it runs: what a function value in
 * `e` captured is used when that is run, and not before. */
static void add_told_use(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *e, bool write, Iron_TensorUse **uses) {
    const ptrdiff_t before = arrlen(*uses);
    add_use(t, at, e, write, uses);
    for (ptrdiff_t i = before; i < arrlen(*uses); i++) {
        From *from = (*uses)[i].from;
        for (ptrdiff_t k = arrlen(from) - 1; k >= 0; k--)
            if (from[k].way.caught || from[k].way.run || from[k].way.does) arrdel(from, k);
        (*uses)[i].from = from;
    }
}

static void put_adds(Iron_TensorUse **uses, const Iron_Node *at, const char *name, From *from) {
    const ptrdiff_t before = arrlen(*uses);
    for (ptrdiff_t i = 0; i < arrlen(from); i++) from[i].way.adds = from[i].kind == FROM_CHANNEL;
    put_use(uses, at, name, false, from);
    if (arrlen(*uses) > before) arrlast(*uses).adds = true;
}

/* The tensors that the graph of `e` goes back to. */
static From *graph_from(Iron_Tensors *t, const Iron_Node *e, const Iron_Node *use, const Iron_Node ***hooks) {
    Origins o = { .t = t, .use = use, .graph = true, .hooks = hooks };
    origins(&o, e);
    /* An operator that changed another name of one of them added to it. */
    NodeSet *read = NULL;
    for (bool grew = hmlen(t->grown) > 0; grew;) {
        grew = false;
        for (ptrdiff_t i = 0; i < hmlen(t->grown); i++) {
            const Iron_Node *d = t->grown[i].key;
            if (hmgeti(read, d) >= 0) continue;
            Origins plain = { .t = t };
            if (own_param(t, d) || d == t->decl) add_from(&plain, FROM_PARAM, d, NULL);
            if (type_of(d)) origins(&plain, d);    /* (a value without a name) */
            else given_origins(&plain, d, NULL);
            hmfree(plain.met);
            bool one = false;
            for (ptrdiff_t k = 0; !one && k < arrlen(plain.found); k++)
                for (ptrdiff_t m = 0; !one && m < arrlen(o.found); m++)
                    one = plain.found[k].kind == o.found[m].kind && plain.found[k].node == o.found[m].node && o.found[m].node &&
                          o.found[m].kind != FROM_CHANNEL && !o.found[m].way.numbers;
            arrfree(plain.found);
            if (!one) continue;
            hmputs(read, (NodeSet){ d });
            grew = true;
            for (ptrdiff_t k = 0; k < arrlen(hmget(t->given, d)); k++) {
                const Given g = hmget(t->given, d)[k];
                if (g.how == GIVEN_GRAPH && !gradients_off(t, g.expr)) origins(&o, g.expr);
                if (g.how == GIVEN_HOOK && hooks) add_hook(hooks, g.expr);
                if (g.how == GIVEN_RUN || g.how == GIVEN_RUN_LOCKED || g.how == GIVEN_CAUGHT || g.how == GIVEN_CAUGHT_LOCKED)
                    changed_by_run(&o, g.expr, g.how, hmget(t->parent, g.expr));
            }
        }
    }
    hmfree(read);
    hmfree(o.met);
    return o.found;
}

static void run_uses(Iron_Tensors *t, const Iron_Node *e, const Iron_Node *at, int depth, Iron_TensorUse **uses);
static const From *sent_from(Iron_Tensors *t, ptrdiff_t i, bool graph);
static void drop_made_by_runs(Iron_Tensors *t, From **from);
static Feed feed_of(Iron_Tensors *t, const Iron_Node *on, bool graph);

/* `backward` of `e`: what it was computed from is read, and has something
 * added to its gradient. */
static void add_graph_use(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *e, int depth, Iron_TensorUse **uses) {
    const Iron_Node **hooks = NULL;
    From *found = graph_from(t, e, e, &hooks), *run = NULL;
    /* A hook that a callee left there changes what it captured. */
    for (ptrdiff_t i = arrlen(found) - 1; i >= 0; i--) {
        if (!found[i].way.run) continue;
        arrput(run, found[i]);
        arrdel(found, i);
    }
    /* ..and one in the graph of what was sent. */
    for (ptrdiff_t i = 0; i < arrlen(found); i++) {
        const Feed f = found[i].kind == FROM_CHANNEL ? feed_of(t, found[i].node, true) : (Feed){ NULL, NULL };
        for (ptrdiff_t k = 0; k < arrlen(f.sends); k++) {
            const From *in = sent_from(t, f.sends[k], true);
            for (ptrdiff_t m = 0; m < arrlen(in); m++)
                if (in[m].way.run) arrput(run, in[m]);
            const Iron_Node **more = t->sends[f.sends[k]].hooks;
            for (ptrdiff_t m = 0; m < arrlen(more); m++) add_hook(&hooks, more[m]);
        }
    }
    put_use(uses, at, name_of(e), true, run);
    put_adds(uses, at, name_of(e), found);
    for (ptrdiff_t i = 0; depth < 32 && i < arrlen(hooks); i++) run_uses(t, hooks[i], at, depth + 1, uses);
    arrfree(hooks);
}

typedef struct { Iron_Tensors *t; Iron_TensorUse **uses; const Iron_Node *at; int depth; } Body;

static void uses_of(Iron_Tensors *t, const Iron_Node *n, const Iron_Node *at, int depth, Iron_TensorUse **uses);

static bool is_send(const Iron_Node *n) {
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    return mc && mc->method && iron_channel_sends(mc->method) && is_sync(type_of(mc->object), "Channel");
}

static bool body_visit(Iron_Visitor *v, Iron_Node *n) {
    Body *b = v->ctx;
    /* What a lambda does it does where it is run. */
    if (n->kind == IRON_NODE_LAMBDA) return false;
    const ptrdiff_t before = arrlen(*b->uses);
    uses_of(b->t, n, b->at ? b->at : n, b->depth, b->uses);
    for (ptrdiff_t i = before; i < arrlen(*b->uses) && is_send(n); i++) (*b->uses)[i].sends = true;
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
    if (!f || depth > 32) return false;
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

/* Does the function value change what it is given? */
static bool changes_given(Iron_Tensors *t, const Iron_Node *f) {
    if (f->kind != IRON_NODE_LAMBDA) return function_uses(t, f, f, 1, NULL);
    const ptrdiff_t known = hmgeti(t->changes, f);
    if (known >= 0) return t->changes[known].value == 1;
    hmput(t->changes, f, 0); /* (one that calls itself: what the rest of it says) */
    t->asking++;
    const Iron_Node *asked = t->asked;
    Ran *ran = t->ran;
    HiddenSet *hidden = t->hidden;
    t->hidden = NULL;
    Iron_TensorUse *uses = NULL;
    t->asked = f;
    t->ran = NULL;
    body_uses(t, ((const Iron_LambdaExpr *)f)->body, NULL, 1, &uses);
    arrfree(t->ran);
    hmfree(t->hidden);
    t->ran = ran;
    t->hidden = hidden;
    t->asked = asked;
    bool yes = false;
    for (ptrdiff_t i = 0; !yes && i < arrlen(uses); i++) {
        const From *from = uses[i].from;
        for (ptrdiff_t k = 0; uses[i].write && !yes && k < arrlen(from); k++) yes = lambda_param(f, from[k].node);
    }
    iron_tensors_uses_free(uses);
    hmput(t->changes, f, yes ? 1 : 0);
    /* A no that was given while another was being asked may rest on it. */
    if (--t->asking == 0)
        for (ptrdiff_t i = hmlen(t->changes) - 1; i >= 0; i--)
            if (!t->changes[i].value && t->changes[i].key != f) (void)hmdel(t->changes, t->changes[i].key);
    return yes;
}

static From *values_and_hooks(Iron_Tensors *t, const Iron_Node *e, bool layers, const Iron_Node ***values, const Iron_Node ***hooks);

/* What the value `e` may be as a function: the lambdas and the functions in
 * view (stb_ds), and where the rest comes from. */
static From *values_in(Iron_Tensors *t, const Iron_Node *e, bool layers, const Iron_Node ***values) {
    return values_and_hooks(t, e, layers, values, NULL);
}

static From *values_and_hooks(Iron_Tensors *t, const Iron_Node *e, bool layers, const Iron_Node ***values, const Iron_Node ***hooks) {
    Origins o = { .t = t, .use = e, .layers = layers, .values = values, .ran_hooks = hooks };
    origins(&o, e);
    hmfree(o.met);
    return o.found;
}

/* A function value in `e` changes what it is given. `*from`: where one that
 * is not in view comes from (stb_ds). */
static bool value_changes_given(Iron_Tensors *t, const Iron_Node *e, From **from) {
    const Iron_Node **values = NULL;
    *from = values_in(t, e, false, &values);
    bool yes = false;
    for (ptrdiff_t i = 0; !yes && i < arrlen(values); i++) yes = changes_given(t, values[i]);
    for (ptrdiff_t i = 0; !yes && i < arrlen(*from); i++) {
        const Iron_Node *made = (*from)[i].kind == FROM_CALL ? (*from)[i].node : NULL;
        const Iron_Node *d = made ? iron_borrow_call_target(t->table, made) : NULL;
        const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(t->table, d) : NULL;
        yes = s && (s->result_tensors & IRON_BORROW_TENSOR_WRITES_GIVEN);
        if (yes || made || t->nested > 64) continue;
        From *inner = NULL;
        t->nested++;
        const Iron_Node *g = (*from)[i].kind == FROM_GLOBAL ? (*from)[i].node : NULL;
        const Iron_Node *init = g && !iron_borrow_decl_is_foreign(g) ? init_of(g) : NULL;
        /* (each once: an answer of one is an answer of all) */
        if (init && hmgeti(t->asked_given, init) < 0) {
            hmputs(t->asked_given, (NodeSet){ init });
            yes = value_changes_given(t, init, &inner);
        }
        arrfree(inner);
        for (ptrdiff_t k = 0; (*from)[i].kind == FROM_CHANNEL && !yes && k < arrlen(t->sends); k++) {
            const Iron_Node *value = t->sends[k].value;
            if (!value || hmgeti(t->asked_given, value) >= 0 || !one_channel(t, (*from)[i].node, t->sends[k].channel)) continue;
            hmputs(t->asked_given, (NodeSet){ value });
            yes = value_changes_given(t, value, &inner);
            arrfree(inner);
        }
        if (--t->nested == 0) hmfree(t->asked_given);
    }
    arrfree(values);
    return yes;
}

static void hidden_uses(Iron_Tensors *t, const Iron_BorrowSummary *s, const Iron_Node *at, int depth, Iron_TensorUse **uses);

/* The field of `e` by this name, as an expression. */
static const Iron_Node *field_of(Iron_FieldAccess *fa, const Iron_Node *e, const char *field) {
    const Iron_Type *type = behind(type_of(e));
    if (!field || !type || type->kind != IRON_TYPE_OBJECT || !type->object.decl) return e;
    for (int i = 0; i < type->object.decl->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)type->object.decl->fields[i];
        if (!f || !f->name || strcmp(f->name, field) != 0) continue;
        memset(fa, 0, sizeof(*fa));
        fa->span = e->span;
        fa->kind = IRON_NODE_FIELD_ACCESS;
        fa->object = (Iron_Node *)e;
        fa->field = f->name;
        fa->resolved_type = f->resolved_type;
        return (const Iron_Node *)fa;
    }
    return e;
}

/* What the callee runs of its argument `e`: one field of it, when it says so. */
static const Iron_Node *runs_of(Iron_FieldAccess *fa, const Iron_BorrowParamSummary *p, const Iron_Node *e) {
    return p && p->runs_field && *p->runs_field != '*' ? field_of(fa, e, p->runs_field) : e;
}

/* What the function values and the layers in `e` do when they are run. */
static void run_uses(Iron_Tensors *t, const Iron_Node *e, const Iron_Node *at, int depth, Iron_TensorUse **uses) {
    const Iron_Type *type = type_of(e);
    if (type && type->kind == IRON_TYPE_NULLABLE) type = type->nullable.inner;
    const bool layers = !type || type->kind != IRON_TYPE_FUNC;
    const Iron_Node **values = NULL;
    const Iron_Node **hooks = NULL;
    From *from = values_and_hooks(t, e, layers, &values, &hooks);
    for (ptrdiff_t i = 0; depth < 32 && i < arrlen(hooks); i++) run_uses(t, hooks[i], at, depth + 1, uses);
    arrfree(hooks);
    if (is_channels(type_of(e))) arrput(from, ((From){ .kind = FROM_CHANNEL, .node = channel_of(e) }));
    for (ptrdiff_t i = 0; depth < 32 && i < arrlen(values); i++) {
        const ptrdiff_t before = arrlen(*uses);
        if (values[i]->kind == IRON_NODE_LAMBDA) (void)function_uses(t, values[i], at, depth, uses);
        else hidden_uses(t, iron_borrow_summary_of(t->table, values[i]), at, depth, uses);
        /* (what it is given is said of the arguments) */
        for (ptrdiff_t k = before; k < arrlen(*uses); k++) {
            From *of = (*uses)[k].from;
            for (ptrdiff_t m = arrlen(of) - 1; m >= 0; m--)
                if (of[m].kind == FROM_UNKNOWN && lambda_param(values[i], of[m].node)) arrdel(of, m);
            (*uses)[k].from = of;
        }
    }
    arrfree(values);
    From *changed = NULL;
    for (ptrdiff_t i = 0; i < arrlen(from); i++)
        if (from[i].way.run || (layers && from[i].way.layer) || from[i].kind == FROM_CHANNEL) {
            arrput(changed, from[i]);
            /* (what was sent says what it changes: changes_it) */
            if (from[i].kind == FROM_CHANNEL) arrlast(changed).way.run = true;
        }
    put_use(uses, at, name_of(e), true, changed);
    From *added = NULL;
    for (ptrdiff_t i = 0; i < arrlen(from); i++) {
        if (!(from[i].way.does & DOES_ADD)) continue;
        arrput(added, from[i]);
        arrlast(added).way.does = 0;
    }
    put_adds(uses, at, name_of(e), added);
    for (ptrdiff_t i = arrlen(from) - 1; i >= 0; i--)
        if (from[i].way.seen || from[i].way.does) arrdel(from, i);
    const ptrdiff_t before = arrlen(*uses);
    put_use(uses, at, name_of(e), false, from);
    if (arrlen(*uses) > before) {
        arrlast(*uses).runs = true;
        for (ptrdiff_t i = 0; i < arrlen(from); i++)
            if (from[i].kind == FROM_CHANNEL) from[i].way.caught = true;   /* (it runs what was sent) */
    }
}

static void global_uses(Iron_Tensors *t, const Iron_BorrowGlobal *set, int count, const Iron_Node *at, bool write,
                        Iron_TensorUse **uses) {
    for (int i = 0; i < count; i++) {
        const Iron_Type *type = set[i].decl ? iron_borrow_type_of_global(set[i].decl, set[i].name) : NULL;
        if (!type || !holds(t, type) || is_sync(type, NULL)) continue;
        /* (with a lock in it: `tensor_globals` says which part is read) */
        if (!write && hides(type)) continue;
        From *from = NULL;
        arrput(from, ((From){ .kind = FROM_GLOBAL, .node = set[i].decl, .name = set[i].name, .way = { .kept = true } }));
        put_use(uses, at, set[i].name, write, from);
    }
}

/* The callee uses a tensor that it sent on the channel. */
static void sent_use(const Iron_Node *at, const Iron_Node *channel, const char *name, bool write, Iron_TensorUse **uses) {
    From *from = NULL;
    arrput(from, ((From){ .kind = FROM_CHANNEL, .node = channel, .way = { .sent = true } }));
    put_use(uses, at, name, write, from);
}

/* What a function does with the tensors that a global hides: behind its lock,
 * in its channel, in a function value (Iron_BorrowSummary.tensor_globals). */
static void hidden_uses(Iron_Tensors *t, const Iron_BorrowSummary *s, const Iron_Node *at, int depth, Iron_TensorUse **uses) {
    if (!s) return;
    const Hidden seen = { s, at };
    if (hmgeti(t->hidden, seen) >= 0) return;
    hmputs(t->hidden, (HiddenSet){ seen });
    for (int i = 0; i < s->tensor_global_count; i++) {
        const Iron_BorrowGlobal *g = &s->tensor_globals[i];
        if (!g->decl) continue;
        const Iron_Type *type = iron_borrow_type_of_global(g->decl, g->name);
        for (int bit = 0; bit < 32; bit++) {
            const uint32_t does = (uint32_t)1 << bit;
            if (!(g->behind & does)) continue;
            const bool runs = does & (IRON_BORROW_TENSOR_RUNS | IRON_BORROW_TENSOR_RUNS_LOCKED);
            const bool adds = does & (IRON_BORROW_TENSOR_ADDS | IRON_BORROW_TENSOR_ADDS_LOCKED);
            const bool grad = does & (IRON_BORROW_TENSOR_GRADIENT | IRON_BORROW_TENSOR_GRADIENT_LOCKED);
            const bool open = does & (IRON_BORROW_BEHIND_OPEN_READS | IRON_BORROW_BEHIND_OPEN_WRITES);
            const bool held = does & (IRON_BORROW_BEHIND_LOCKED_READS | IRON_BORROW_BEHIND_LOCKED_WRITES |
                                      IRON_BORROW_TENSOR_RUNS_LOCKED | IRON_BORROW_TENSOR_ADDS_LOCKED |
                                      IRON_BORROW_TENSOR_GRADIENT_LOCKED);
            if (does & (IRON_BORROW_TENSOR_USES_SENT | IRON_BORROW_TENSOR_WRITES_SENT))
                sent_use(at, g->decl, g->name, does & IRON_BORROW_TENSOR_WRITES_SENT, uses);
            if ((does & (IRON_BORROW_TENSOR_USES_RUN | IRON_BORROW_TENSOR_WRITES_RUN)) && is_sync(type, "Channel")) {
                From *from = NULL;
                arrput(from, ((From){ .kind = FROM_CHANNEL, .node = g->decl, .way = { .gives = true } }));
                put_use(uses, at, g->name, (does & IRON_BORROW_TENSOR_WRITES_RUN) != 0, from);
            }
            if (bit > 5 && !(runs || adds || grad)) continue;
            const Iron_Node **values = NULL;
            Origins o = { .t = t, .graph = adds, .layers = runs, .values = runs ? &values : NULL };
            if (held) {
                const Lock lock = global_lock(g);
                in_lock(&o.way, true, &lock);
            } else if (bit < 4) {
                in_lock(&o.way, false, NULL);
            } else if (open && hides(type)) {
                o.way.side = SIDE_OPEN;
            }
            o.way.grad = grad;
            hidden_global(&o, g);
            hmfree(o.met);
            for (ptrdiff_t k = 0; depth < 32 && k < arrlen(values); k++) {
                if (values[k]->kind == IRON_NODE_LAMBDA) (void)function_uses(t, values[k], at, depth, uses);
                else hidden_uses(t, iron_borrow_summary_of(t->table, values[k]), at, depth + 1, uses);
            }
            arrfree(values);
            if (runs) {
                /* (what it runs may be put there elsewhere: the caller asks) */
                From *all = NULL;
                for (ptrdiff_t k = 0; k < arrlen(o.found); k++) arrput(all, o.found[k]);
                const ptrdiff_t before = arrlen(*uses);
                put_use(uses, at, g->name, false, all);
                if (arrlen(*uses) > before) arrlast(*uses).runs = true;
            }
            for (ptrdiff_t k = arrlen(o.found) - 1; runs && k >= 0; k--)
                if (o.found[k].kind == FROM_CHANNEL) o.found[k].way.run = true;
                else if (!o.found[k].way.run && !o.found[k].way.layer) arrdel(o.found, k);
            const ptrdiff_t before = arrlen(*uses);
            put_use(uses, at, g->name, runs || (bit < 6 && (bit & 1)), o.found);
            if (adds && arrlen(*uses) > before) {
                arrlast(*uses).adds = true;
                for (ptrdiff_t k = 0; k < arrlen(o.found); k++) o.found[k].way.adds = o.found[k].kind == FROM_CHANNEL;
            }
        }
    }
    global_uses(t, s->changed_globals, s->changed_global_count, at, true, uses);
    global_uses(t, s->written_globals, s->written_global_count, at, true, uses);
    global_uses(t, s->read_globals, s->read_global_count, at, false, uses);
}

/* What the callee does with what is behind a lock of `e`, or comes out of its
 * channel (IRON_BORROW_BEHIND_*). */
static void behind_uses(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *e, uint32_t behind_it, Iron_TensorUse **uses) {
    Lock lock = { NULL, 0, false };
    const bool known = lock_place(t, e, &lock);
    if (known && !is_sync(type_of(e), NULL)) lock.path = ANY_PATH;
    for (int bit = 0; bit < 6; bit++) {
        if (!(behind_it >> bit & 1u)) continue;
        const bool held = bit < 2, open = bit >= 4, write = bit & 1;
        From *from = origins_side(t, e, NULL, false, open ? SIDE_OPEN : SIDE_IN);
        if (!open && !held && has_channel(type_of(e)))
            arrput(from, ((From){ .kind = FROM_CHANNEL, .node = channel_of(e) }));
        for (ptrdiff_t i = 0; i < arrlen(from); i++) {
            if (from[i].way.lock.root || open) continue;
            if (held && known) from[i].way.lock = lock;
            else from[i].way.loose = true;
        }
        put_use(uses, at, name_of(e), write, from);
    }
}

/* The uses from `first` on are made under the lock that `e` has in it. */
static void under_lock(Iron_Tensors *t, const Iron_Node *e, Iron_TensorUse *uses, ptrdiff_t first) {
    Lock lock = { NULL, 0, false };
    const bool known = lock_place(t, e, &lock);
    if (known && !is_sync(type_of(e), NULL)) lock.path = ANY_PATH;
    for (ptrdiff_t i = first; i < arrlen(uses); i++) {
        From *from = uses[i].from;
        for (ptrdiff_t k = 0; k < arrlen(from); k++) {
            if (from[k].way.lock.root || from[k].kind == FROM_CHANNEL) continue;
            if (known) from[k].way.lock = lock;
            else from[k].way.loose = true;
        }
    }
}

/* What a callee does with `e` beside the plain uses of it: `does` is
 * IRON_BORROW_BEHIND_* and IRON_BORROW_TENSOR_*. */
static void told_uses(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *e, uint32_t does, const Iron_BorrowParamSummary *p,
                      int depth, Iron_TensorUse **uses) {
    Iron_FieldAccess field;
    const Iron_Type *type = type_of(e);
    if (type && type->kind == IRON_TYPE_NULLABLE) type = type->nullable.inner;
    behind_uses(t, at, e, does, uses);
    if ((does & (IRON_BORROW_TENSOR_USES_SENT | IRON_BORROW_TENSOR_WRITES_SENT)) && has_channel(type_of(e)))
        sent_use(at, channel_of(e), name_of(e), does & IRON_BORROW_TENSOR_WRITES_SENT, uses);
    /* `func peek(f: func() -> Tensor) { total(f()) }` */
    if (does & (IRON_BORROW_TENSOR_USES_RUN | IRON_BORROW_TENSOR_WRITES_RUN)) {
        const Iron_Node **gave = NULL, ***const was = t->gave;
        t->gave = &gave;
        Origins o = { .t = t, .use = e };
        given_by_run(&o, runs_of(&field, p, e));
        hmfree(o.met);
        t->gave = was;
        /* (what it makes each time it is run is another tensor each time) */
        drop_made_by_runs(t, &o.found);
        if (arrlen(gave) && !arrlen(o.found)) arrput(o.found, ((From){ .kind = FROM_UNKNOWN, .node = e }));
        const ptrdiff_t before = arrlen(*uses);
        put_use(uses, at, name_of(e), (does & IRON_BORROW_TENSOR_WRITES_RUN) != 0, o.found);
        if (arrlen(*uses) > before) arrlast(*uses).gave = gave;
        else arrfree(gave);
    }
    for (int locked = 0; locked < 2; locked++) {
        const ptrdiff_t first = arrlen(*uses);
        if ((does & (locked ? IRON_BORROW_TENSOR_RUNS_LOCKED : IRON_BORROW_TENSOR_RUNS)) && type && type->kind != IRON_TYPE_FUNC)
            run_uses(t, runs_of(&field, p, e), at, depth, uses);
        if (does & (locked ? IRON_BORROW_TENSOR_ADDS_LOCKED : IRON_BORROW_TENSOR_ADDS)) add_graph_use(t, at, e, depth, uses);
        if (does & (locked ? IRON_BORROW_TENSOR_GRADIENT_LOCKED : IRON_BORROW_TENSOR_GRADIENT)) {
            From *from = origins_at(t, e, e, false);
            for (ptrdiff_t k = 0; k < arrlen(from); k++) from[k].way.grad = true;
            put_use(uses, at, name_of(e), false, from);
        }
        if (locked) under_lock(t, e, *uses, first);
    }
}

/* What a function that is given as a value does with any of its parameters:
 * which of them it is run with is not in view. */
static uint32_t does_with_any(Iron_Tensors *t, const Iron_Node *f) {
    const Iron_BorrowSummary *s = f && f->kind == IRON_NODE_FUNC_DECL ? iron_borrow_summary_of(t->table, f) : NULL;
    uint32_t does = 0;
    for (int i = 0; s && i < s->param_count; i++) does |= s->params[i].behind;
    return does;
}

static const Iron_Type *result_type(const Iron_Node *decl);
static bool may_run(const Iron_Type *type);

/* Does the function return a function value, and so say apart what it does
 * itself (`writes-now(a)`, `uses-now(a)`) and what running the value does? */
static bool says_now(const Iron_Node *decl) {
    return decl && !iron_origin_is_standard(decl->span.filename) && may_run(result_type(decl));
}

/* Does the call change what it gives the parameter `p`? A function that
 * returns a function value says apart what it does before that is run. */
static bool changes_param(const Call *c, const Iron_BorrowParamSummary *p) {
    if (!p) return false;
    if (c->told && says_now(c->decl)) return p->behind & IRON_BORROW_TENSOR_WRITES_NOW;
    return p->shared_writes || p->updates;
}

static void uses_of(Iron_Tensors *t, const Iron_Node *n, const Iron_Node *at, int depth, Iron_TensorUse **uses) {
    if (!is_call(n) || n->kind == IRON_NODE_ENUM_CONSTRUCT) return;
    if (!depth) used_nothing(t);
    if (n->kind == IRON_NODE_METHOD_CALL) {
        /* The length of a list touches none of its tensors. */
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Type *of = mc->object ? behind(type_of(mc->object)) : NULL;
        if (of && of->kind == IRON_TYPE_ARRAY && mc->method &&
            (strcmp(mc->method, "len") == 0 || strcmp(mc->method, "is_empty") == 0))
            return;
    }
    Call c;
    call_of(t, n, &c);
    const ptrdiff_t count = arrlen(c.args);
    if (c.locks || (!c.decl && !c.by_value)) {
        arrfree(c.args);
        return;
    }
    bool writes = c.by_value ? function_uses(t, c.runs, at, depth, uses) : false;
    const Iron_Node *given_to = NULL;    /* a function that is not in view and runs with the arguments */
    if (c.by_value && !c.runs_known) {
        const Iron_Node *callee = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : c.recv;
        Iron_FieldAccess field;
        if (n->kind == IRON_NODE_METHOD_CALL && callee) {
            /* `h.f()`: the field alone, when `h` was made in view. */
            memset(&field, 0, sizeof(field));
            field.kind = IRON_NODE_FIELD_ACCESS;
            field.object = (Iron_Node *)callee;
            field.field = ((const Iron_MethodCallExpr *)n)->method;
            const Iron_Node *part = part_of(t, &field, false);
            if (part) callee = part;
        }
        if (callee) {
            /* (`h.f()`: of `h` the field alone) */
            const Iron_Node *ran = callee == c.recv ? field_of(&field, callee, ((const Iron_MethodCallExpr *)n)->method) : callee;
            run_uses(t, ran, at, depth, uses);
            From *from = NULL;
            if (count > (c.recv ? 1 : 0) && value_changes_given(t, ran, &from)) writes = true;
            arrfree(from);
            given_to = callee;
        }
    }
    uint32_t does_any = c.by_value ? does_with_any(t, c.runs) : 0;
    for (ptrdiff_t i = 0; i < count; i++) {
        const Iron_Type *ft = type_of(c.args[i].expr);
        if (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
        if (!ft || ft->kind != IRON_TYPE_FUNC || (c.recv && i == 0)) continue;
        const Iron_Node *f = lambda_of(c.args[i].expr);
        if (function_uses(t, f, at, depth, uses)) writes = true;
        does_any |= does_with_any(t, f);
        if (f && f->kind != IRON_NODE_PARAM) continue;
        /* One that is made or kept somewhere. */
        const Iron_BorrowParamSummary *p = c.args[i].p;
        if (c.told && p && !p->calls && !(p->behind & (IRON_BORROW_TENSOR_RUNS | IRON_BORROW_TENSOR_RUNS_LOCKED))) continue;
        run_uses(t, c.args[i].expr, at, depth, uses);
        From *from = NULL;
        if (count > 1 && value_changes_given(t, c.args[i].expr, &from)) writes = true;
        arrfree(from);
        given_to = c.args[i].expr;
    }
    /* `wk(c, w)`: it runs a function that it finds in `c`, with what it has. */
    for (ptrdiff_t i = 0; c.told && !writes && count > 1 && i < count; i++) {
        const Iron_Type *ft = type_of(c.args[i].expr);
        const uint32_t does = c.args[i].p ? c.args[i].p->behind : 0;
        if ((ft && ft->kind == IRON_TYPE_FUNC) || !(does & (IRON_BORROW_TENSOR_RUNS | IRON_BORROW_TENSOR_RUNS_LOCKED))) continue;
        From *from = NULL;
        Iron_FieldAccess field;
        writes = value_changes_given(t, runs_of(&field, c.args[i].p, c.args[i].expr), &from);
        arrfree(from);
    }
    for (ptrdiff_t i = 0; i < count; i++) {
        const Iron_Type *type = type_of(c.args[i].expr);
        const Iron_Type *b = type && type->kind == IRON_TYPE_NULLABLE ? type->nullable.inner : type;
        const uint32_t does = (c.told && c.args[i].p ? c.args[i].p->behind : 0) |
                              (b && b->kind != IRON_TYPE_FUNC && (holds(t, type) || is_sync(b, NULL)) ? does_any : 0);
        if (does) told_uses(t, at, c.args[i].expr, does, c.told ? c.args[i].p : NULL, depth, uses);
        if (!b || b->kind == IRON_TYPE_FUNC || is_sync(b, NULL) || !holds(t, type)) continue;
        /* (all of it was just said) */
        if (c.told && c.args[i].p && hides(b) &&
            (!c.s->declared || iron_origin_is_library_stub(c.decl->span.filename)))
            continue;
        /* An object that is made of tensors, or what a list is given: no
         * storage is touched. */
        if (!c.by_value && c.makes && (!c.s || !c.told)) continue;
        bool write = writes || (!c.by_value && !c.told) || changes_param(&c, c.args[i].p);
        if (c.by_value && c.recv && i == 0) continue;
        if (c.told && c.args[i].p && says_now(c.decl) && !(c.args[i].p->behind & IRON_BORROW_TENSOR_USES_NOW))
            continue;
        const ptrdiff_t before = arrlen(*uses);
        if (c.told) add_told_use(t, at, c.args[i].expr, write, uses);
        else add_use(t, at, c.args[i].expr, write, uses);
        for (ptrdiff_t k = before; k < arrlen(*uses); k++) (*uses)[k].given_to = given_to;
    }
    if (c.by_value && c.runs && c.runs->kind == IRON_NODE_FUNC_DECL)
        hidden_uses(t, iron_borrow_summary_of(t->table, c.runs), at, depth, uses);
    hidden_uses(t, c.s, at, depth, uses);
    arrfree(c.args);
}

void iron_tensors_uses(Iron_Tensors *t, const Iron_Node *n, Iron_TensorUse **uses) { uses_of(t, n, n, 0, uses); }

void iron_tensors_uses_in(Iron_Tensors *t, Iron_Node *body, Iron_TensorUse **uses) {
    body_uses(t, body, NULL, 0, uses);
}

void iron_tensors_uses_free(Iron_TensorUse *uses) {
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
        From *from = uses[i].from;
        const Iron_Node **gave = (const Iron_Node **)uses[i].gave;
        arrfree(from);
        arrfree(gave);
    }
    arrfree(uses);
}

void iron_tensors_given(Iron_Tensors *t, const Iron_Node *n, bool write, Iron_TensorUse **uses) {
    if (!is_call(n)) return;
    Call c;
    call_of(t, n, &c);
    const Iron_Node *runs = NULL;    /* (the task may run it with the others) */
    for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
        const Iron_Type *ft = type_of(c.args[i].expr);
        if (c.told && ft && ft->kind == IRON_TYPE_FUNC && c.args[i].p && (c.args[i].p->calls || c.args[i].p->behind || c.args[i].p->task.line))
            runs = c.args[i].expr;
    }
    From *of = NULL;
    const bool changes = runs && value_changes_given(t, runs, &of);
    arrfree(of);
    for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
        const Iron_Type *ft = type_of(c.args[i].expr);
        if (!holds(t, ft) || is_sync(ft, NULL)) continue;
        const ptrdiff_t before = arrlen(*uses);
        add_use(t, n, c.args[i].expr, write || (changes && ft && ft->kind != IRON_TYPE_FUNC), uses);
        for (ptrdiff_t k = before; ft && ft->kind != IRON_TYPE_FUNC && k < arrlen(*uses); k++) (*uses)[k].given_to = runs;
    }
    if (c.s && !write) global_uses(t, c.s->read_globals, c.s->read_global_count, n, false, uses);
    arrfree(c.args);
}

static bool same_from(const From *a, const From *b);
static void read_sends(Iron_Tensors *t);
static bool is_param_list(Iron_Tensors *t, const Iron_Node *e);
static bool elements_apart(Iron_Tensors *t, const Iron_Node *e, int depth);
static bool comes_after(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *handed, const From *made);
static const Iron_Node *own_name(const Iron_Node *e);
static const Iron_Node *code_around(Iron_Tensors *t, const Iron_Node *n);
static bool follows(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *handed);
static bool changes_it(Iron_Tensors *t, const Send *s, const From *made, bool write);

static bool has_from(const From *all, const From *one) {
    for (ptrdiff_t i = 0; i < arrlen(all); i++)
        if (same_from(&all[i], one)) return true;
    return false;
}

/* Was a tensor that the use is of, and that was made here, put in the lock or
 * on the channel of a global (`global`), or of a parameter? */
static bool is_kept(Iron_Tensors *t, const Iron_TensorUse *u, bool global) {
    const From *from = u->from;
    for (ptrdiff_t i = 0; i < hmlen(t->given); i++) {
        const Iron_Node *d = t->given[i].key;
        if (global ? !is_global(d) : d != t->decl && !own_param(t, d)) continue;
        for (ptrdiff_t k = 0; k < arrlen(hmget(t->given, d)); k++) {
            const Given g = hmget(t->given, d)[k];
            if (!g.locked || g.how != GIVEN_ITSELF) continue;
            From *in = origins_of(t, g.expr);
            bool yes = false;
            for (ptrdiff_t m = 0; !yes && m < arrlen(from); m++)
                yes = from[m].kind == FROM_CALL && from[m].way.lock.root != d && has_from(in, &from[m]);
            arrfree(in);
            if (yes) return true;
        }
    }
    read_sends(t);
    for (ptrdiff_t i = 0; i < arrlen(t->sends); i++) {
        const Send *s = &t->sends[i];
        if (!s->channel || (global ? !is_global(s->channel) : s->channel != t->decl && !own_param(t, s->channel))) continue;
        for (ptrdiff_t m = 0; m < arrlen(from); m++)
            if (from[m].kind != FROM_CHANNEL && has_from(s->from, &from[m])) return true;
    }
    return false;
}

bool iron_tensors_behind_param(Iron_Tensors *t, const Iron_TensorUse *u, bool *locked) {
    const From *from = u->from;
    bool any = is_kept(t, u, false);
    *locked = !any;
    for (ptrdiff_t i = 0; i < arrlen(from); i++) {
        const Lock *lock = &from[i].way.lock;
        if (lock->root ? lock->root->kind != IRON_NODE_PARAM && lock->root->kind != IRON_NODE_METHOD_DECL
                       : !(from[i].node && from[i].node->kind == IRON_NODE_PARAM &&
                           (from[i].kind == FROM_CHANNEL || (from[i].kind == FROM_PARAM && from[i].way.loose))))
            continue;
        any = true;
        if (!lock->root || (lock->read && u->write)) *locked = false;
    }
    return any;
}

void iron_tensors_left(Iron_Tensors *t, const Iron_Node *n, int what, bool write, Iron_TensorUse **uses) {
    if (!is_call(n)) return;
    Call c;
    call_of(t, n, &c);
    used_nothing(t);
    if (what == IRON_TENSORS_LOCKED || what == IRON_TENSORS_UNLOCKED) {
        const uint32_t does = what == IRON_TENSORS_LOCKED ? IRON_BORROW_BEHIND_LOCKED_READS : IRON_BORROW_BEHIND_READS;
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++)
            if (hides(type_of(c.args[i].expr))) {
                behind_uses(t, n, c.args[i].expr, write ? does << 1 : does, uses);
                const uint32_t sent = write ? IRON_BORROW_TENSOR_WRITES_SENT : IRON_BORROW_TENSOR_USES_SENT;
                if (what == IRON_TENSORS_UNLOCKED && has_channel(type_of(c.args[i].expr)) && c.args[i].p && (c.args[i].p->behind & sent))
                    sent_use(n, channel_of(c.args[i].expr), name_of(c.args[i].expr), write, uses);
            }
        arrfree(c.args);
        return;
    }
    for (ptrdiff_t i = 0; what != IRON_TENSORS_GLOBALS && i < arrlen(c.args); i++) {
        const uint32_t bit = what == IRON_TENSORS_RUN ? IRON_BORROW_TENSOR_RUNS | IRON_BORROW_TENSOR_RUNS_LOCKED
                                                      : IRON_BORROW_TENSOR_ADDS | IRON_BORROW_TENSOR_ADDS_LOCKED;
        if (!holds(t, type_of(c.args[i].expr)) || (c.told && !(c.args[i].p && (c.args[i].p->behind & bit)))) continue;
        const ptrdiff_t first = arrlen(*uses);
        Iron_FieldAccess field;
        if (what == IRON_TENSORS_RUN) run_uses(t, runs_of(&field, c.told ? c.args[i].p : NULL, c.args[i].expr), n, 1, uses);
        else add_graph_use(t, n, c.args[i].expr, 1, uses);
        if (c.told && !(c.args[i].p->behind & bit & (IRON_BORROW_TENSOR_RUNS | IRON_BORROW_TENSOR_ADDS)))
            under_lock(t, c.args[i].expr, *uses, first);
    }
    if (what != IRON_TENSORS_RUN) hidden_uses(t, c.s, n, 1, uses);
    arrfree(c.args);
}

/* ── Two uses ────────────────────────────────────────────────────────────── */

static bool same_from(const From *a, const From *b) {
    return a->kind == b->kind && a->node == b->node &&
           (a->name == b->name || (a->name && b->name && strcmp(a->name, b->name) == 0));
}

/* `ws[0]` and `ws[1]` of a list whose elements were each made for it. */
static bool picked_apart(const From *a, const From *b) {
    return a->way.nth && b->way.nth && a->way.list == b->way.list && strcmp(a->way.nth, b->way.nth) != 0;
}

static void read_sends(Iron_Tensors *t) {
    /* (to follow a value may read the initial value of a global, with sends in
     * it: the array moves and grows) */
    while (t->sent < arrlen(t->sends)) {
        const ptrdiff_t i = t->sent++;
        const Send s = t->sends[i];
        Origins o = { .t = t };
        if (s.how == GIVEN_ITSELF) origins(&o, s.value);
        else if (s.how == GIVEN_GLOBAL) hidden_global(&o, &(Iron_BorrowGlobal){ .decl = s.value, .name = s.global });
        else run_origins(&o, s.value, s.how, s.at);
        hmfree(o.met);
        t->sends[i].from = o.found;
    }
}

/* Was the storage made for the turn of the loop? */
static bool made_in_turn(Iron_Tensors *t, const From *f, const Iron_Node *loop) {
    return f->kind == FROM_CALL && !f->way.kept && is_within(t, f->node, loop);
}

static void run_uses(Iron_Tensors *t, const Iron_Node *e, const Iron_Node *at, int depth, Iron_TensorUse **uses);

static bool made_in_turn(Iron_Tensors *t, const From *f, const Iron_Node *loop);
static From *values_in(Iron_Tensors *t, const Iron_Node *e, bool layers, const Iron_Node ***values);

/* Made in the lambda that `value` is: two runs of it make two. */
static bool made_by_run(Iron_Tensors *t, const From *f, const Iron_Node *value) {
    if (f->kind != FROM_CALL || f->way.kept) return false;
    const Iron_Node *lambda = f->node;
    while (lambda && lambda->kind != IRON_NODE_LAMBDA) lambda = hmget(t->parent, lambda);
    if (!lambda) return false;
    const Iron_Node **values = NULL;
    From *from = values_in(t, value, true, &values);
    bool yes = false;
    for (ptrdiff_t i = 0; !yes && i < arrlen(values); i++) yes = values[i] == lambda;
    arrfree(from);
    arrfree(values);
    return yes;
}

/* Has each turn of the loop another one? It made it, or picks it from a list. */
static bool turn_has_own(Iron_Tensors *t, const From *f, const Iron_Node *loop) {
    return made_in_turn(t, f, loop) || (f->way.turn && f->way.turn == loop);
}

static const Iron_Node *part_of(Iron_Tensors *t, const Iron_FieldAccess *fa, bool graph);
static const Iron_Node *part_in(Iron_Tensors *t, const Iron_FieldAccess *fa, bool graph, bool lock);

/* A callee says that it uses a lock of the object, not which one. */
static bool some_lock(const From *a, const From *b) {
    return a->way.lock.root && (a->way.lock.path == ANY_PATH || b->way.lock.path == ANY_PATH);
}

/* One lock that is made or put in a value, and what is put behind it. */
typedef struct { Lock lock; const Iron_Node *at; From *from; bool many, before; } Filled;
typedef struct { Iron_Tensors *t; Filled *all; const Iron_Node *asked; int depth; bool twins; } Fill;

static void fill_of(Fill *f, const Iron_Node *e, bool many);
static bool has_sides(Iron_Tensors *t, const From *f);
static bool has_many_locks(const Iron_Type *t, int depth);
static const char *name_of_global(const Iron_Node *d);

static void fill_with(Fill *f, Lock lock, const Iron_Node *e, bool many) {
    From *from = origins_at(f->t, e, e, false);
    if (arrlen(from)) arrput(f->all, ((Filled){ lock, e, from, many, false }));
    else arrfree(from);
}

/* The lock `e` by where it was made, when that is in view, or by its place. */
static Lock lock_id(Iron_Tensors *t, const Iron_Node *e) {
    Lock id = { NULL, 0, false };
    for (int depth = 0; e && depth < 8; depth++) {
        if (e->kind == IRON_NODE_RC) e = ((const Iron_RcExpr *)e)->inner;
        if (is_call(e)) return (Lock){ e, 0, false };
        const Iron_Node *part = e->kind == IRON_NODE_FIELD_ACCESS ? part_in(t, (const Iron_FieldAccess *)e, false, true) : NULL;
        const Iron_Node *d = decl_of(e);
        if (!part && d && d->kind == IRON_NODE_VAL_DECL && !is_global(d) && !((const Iron_ValDecl *)d)->binding_count &&
            hmgeti(t->relocked, d) < 0)
            part = init_of(d);
        if (!part) break;
        e = part;
    }
    return e && lock_place(t, e, &id) ? id : (Lock){ NULL, 0, false };
}

/* The value that `a.get()`, or `a.set(x)`, is asked of: a guard with a name. NULL. */
static const Iron_Node *guard_asked(const Iron_Node *n, const char *method, const Iron_Node **given) {
    const Iron_MethodCallExpr *mc = n && n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (!mc || !mc->method || strcmp(mc->method, method) != 0 || mc->arg_count != (given ? 1 : 0)) return NULL;
    if (given) *given = mc->args[0];
    const Iron_Node *d = mc->object && mc->object->kind == IRON_NODE_IDENT ? decl_of(mc->object) : NULL;
    return d && d->kind == IRON_NODE_VAL_DECL && is_guard_call(init_of(d)) ? d : NULL;
}

/* `val x = a.get()`, `a.set(b.get())`, `b.set(x)`, one after the other: the two
 * locks have what they had, the other way round. Is `put` what one is set to? */
static bool in_swap(Iron_Tensors *t, const Iron_Node *put) {
    const Iron_Node *call = hmget(t->parent, put), *in = call ? hmget(t->parent, call) : NULL;
    if (!in || in->kind != IRON_NODE_BLOCK) return false;
    const Iron_Block *block = (const Iron_Block *)in;
    for (int i = 1; i + 1 < block->stmt_count; i++) {
        if (block->stmts[i] != call && block->stmts[i + 1] != call) continue;
        const Iron_Node *x = block->stmts[i - 1], *to_a = NULL, *to_b = NULL;
        const Iron_Node *a = guard_asked(block->stmts[i], "set", &to_a), *b = guard_asked(block->stmts[i + 1], "set", &to_b);
        if (!a || !b || a == b || x->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)x)->binding_count) continue;
        if (guard_asked(init_of(x), "get", NULL) == a && guard_asked(to_a, "get", NULL) == b && to_b->kind == IRON_NODE_IDENT &&
            decl_of(to_b) == x)
            return true;
    }
    return false;
}

static void fill_named(Fill *f, const Iron_Node *d) {
    if (is_global(d) && !iron_borrow_decl_is_foreign(d)) fill_of(f, init_of(d), false);
    ptrdiff_t at = hmgeti(f->t->given, d);
    /* (where something else is put in them, a swap moves that, too) */
    bool swaps = true;
    for (ptrdiff_t i = 0; at >= 0 && swaps && i < arrlen(hmget(f->t->given, d)); i++)
        swaps = !hmget(f->t->given, d)[i].locked || in_swap(f->t, hmget(f->t->given, d)[i].expr);
    for (ptrdiff_t i = 0; at >= 0 && i < arrlen(hmget(f->t->given, d)); i++) {
        const Given g = hmget(f->t->given, d)[i];
        if (g.how != GIVEN_ITSELF || (g.locked && swaps)) continue;
        /* (put there again and again: more than one lock, when it is a list) */
        const Iron_Node *loop = loop_around(f->t, g.expr);
        const bool many = g.kept && loop && !is_within(f->t, d, loop);
        if (g.locked) fill_with(f, g.lock ? lock_id(f->t, g.lock) : (Lock){ NULL, 0, false }, g.expr, false);
        else if (hides(type_of(g.expr))) fill_of(f, g.expr, many);
    }
}

/* The locks with tensors that `e` has in it. */
static void fill_of(Fill *f, const Iron_Node *e, bool many) {
    if (!e || f->depth > 12) return;
    f->depth++;
    if (e->kind == IRON_NODE_RC) e = ((const Iron_RcExpr *)e)->inner;
    const Iron_Type *type = type_of(e);
    if (e->kind == IRON_NODE_IDENT || e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX) {
        const Iron_Node *d = root_decl(e);
        const Iron_Node *part = e->kind == IRON_NODE_FIELD_ACCESS ? part_of(f->t, (const Iron_FieldAccess *)e, false) : NULL;
        if (part) fill_of(f, part, many);
        else if (d) fill_named(f, d);
        /* (a callee put one in two of them) */
        const ptrdiff_t twin = d && !part ? hmgeti(f->t->twin_locks, d) : -1;
        if (twin >= 0 && f->t->twin_locks[twin].value && has_many_locks(type, 0)) f->twins = true;
    } else if (e->kind == IRON_NODE_ARRAY_LIT) {
        for (int i = 0; i < ((const Iron_ArrayLit *)e)->element_count; i++) fill_of(f, ((const Iron_ArrayLit *)e)->elements[i], many);
    } else if (is_call(e)) {
        Call c;
        call_of(f->t, e, &c);
        const uint64_t out = c.makes && c.s ? slot_bit(iron_borrow_summary_self_slot(c.s))
                                            : IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_IN_RESULT | IRON_BORROW_HANDS_OUT_OF;
        if (c.told && (c.s->result_tensors & IRON_BORROW_TENSOR_LOCKS_TANGLED)) f->twins = true;
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
            const Iron_BorrowParamSummary *p = c.args[i].p;
            const Iron_Type *at = type_of(c.args[i].expr);
            if (c.locks && !c.recv && is_sync(type, NULL)) fill_with(f, (Lock){ e, 0, false }, c.args[i].expr, many);
            else if (c.told ? p && (p->hands & out) && hides(at) : hides(at)) fill_of(f, c.args[i].expr, many);
            else if (c.told && p && (p->behind_hands & out)) fill_with(f, (Lock){ NULL, 0, false }, c.args[i].expr, many);
        }
        arrfree(c.args);
    }
    f->depth--;
}

/* Does what is put in the lock come out of that one? */
static bool back_in_lock(const Lock *into, const From *from) {
    return same_lock(into, from->way.lock.root ? &from->way.lock : &from->way.left);
}

/* Two calls of one function that give it the same but for what it puts in the
 * lock: they fill the same one. */
static bool same_filling(Iron_Tensors *t, const Iron_Node *a, const Iron_Node *b) {
    const Iron_Node *const pa = hmget(t->parent, a), *const pb = hmget(t->parent, b);
    if (!pa || !pb || !is_call(pa) || !is_call(pb)) return false;
    Call x, y;
    call_of(t, pa, &x);
    call_of(t, pb, &y);
    bool same = x.decl && x.decl == y.decl && arrlen(x.args) == arrlen(y.args);
    for (ptrdiff_t i = 0; same && i < arrlen(x.args); i++) {
        const Iron_Node *e = x.args[i].expr, *g = y.args[i].expr;
        if (e == a || g == b) same = e == a && g == b;
        else same = (decl_of(e) && decl_of(e) == decl_of(g) && decl_of(e)->kind != IRON_NODE_VAR_DECL && decl_of(e)->kind != IRON_NODE_FOR) ||
                    (number_of(e) && number_of(g) && strcmp(number_of(e), number_of(g)) == 0);
    }
    arrfree(x.args);
    arrfree(y.args);
    return same;
}

/* Has one tensor two locks in the value? */
static bool twins_in(Fill *f) {
    bool yes = f->twins;
    for (ptrdiff_t i = 0; !yes && i < arrlen(f->all); i++)
        for (ptrdiff_t k = i; !yes && k < arrlen(f->all); k++) {
            const Filled *a = &f->all[i], *b = &f->all[k];
            if (i != k && !a->before && !b->before && (same_lock(&a->lock, &b->lock) || (!a->lock.root && !b->lock.root && same_filling(f->t, a->at, b->at))))
                continue;    /* (one lock, met twice) */
            const Iron_Node *loop = loop_around(f->t, a->at);
            for (ptrdiff_t p = 0; !yes && p < arrlen(a->from); p++)
                for (ptrdiff_t q = 0; !yes && q < arrlen(b->from); q++)
                    yes = same_from(&a->from[p], &b->from[q]) && !picked_apart(&a->from[p], &b->from[q]) && !(b->before && back_in_lock(&a->lock, &a->from[p])) && a->from[p].kind != FROM_CHANNEL && a->from[p].kind != FROM_UNKNOWN &&
                          (i != k || (a->many && loop && !turn_has_own(f->t, &a->from[p], loop)));
        }
    for (ptrdiff_t i = 0; i < arrlen(f->all); i++) arrfree(f->all[i].from);
    arrfree(f->all);
    return yes;
}

/* Has the value of the declaration one tensor behind two of its locks? */
static bool has_twin_locks(Iron_Tensors *t, const Iron_Node *root) {
    if (!root) return false;
    const ptrdiff_t at = hmgeti(t->twin_locks, root);
    if (at >= 0) return t->twin_locks[at].value == 1;
    hmput(t->twin_locks, root, 0);
    Fill f = { .t = t };
    if (is_call(root) || root->kind == IRON_NODE_RC) fill_of(&f, root, false);
    else fill_named(&f, root);
    /* (what the locks held before: of a parameter, of a global, of what a callee made) */
    const ptrdiff_t fills = arrlen(f.all);
    if (fills) {
        From *held = NULL;
        if (root == t->decl || own_param(t, root))
            arrput(held, ((From){ .kind = FROM_PARAM, .node = root,
                                  .name = root->kind == IRON_NODE_PARAM ? ((const Iron_Param *)root)->name : "self" }));
        else if (is_global(root))
            arrput(held, ((From){ .kind = FROM_GLOBAL, .node = root, .name = name_of_global(root) }));
        else if (init_of(root))
            held = origins_of(t, init_of(root));
        for (ptrdiff_t i = arrlen(held) - 1; i >= 0; i--)
            if (held[i].kind == FROM_CHANNEL || !has_sides(t, &held[i])) arrdel(held, i);
        if (arrlen(held)) arrput(f.all, ((Filled){ { NULL, 0, false }, root, held, false, true }));
        else arrfree(held);
    }
    const bool yes = twins_in(&f);
    hmput(t->twin_locks, root, yes ? 1 : 0);
    return yes;
}

/* Does a lock order the two? `loop`: they are on two turns of it. */
static bool orders(Iron_Tensors *t, const From *a, const From *b, const Iron_Node *loop) {
    return same_lock(&a->way.lock, &b->way.lock) && !(a->way.lock.read && b->way.lock.read) &&
           !(loop && is_within(t, a->way.lock.root, loop)) && !(some_lock(a, b) && has_twin_locks(t, a->way.lock.root));
}

/* What the function value or the layer that was sent does when it is run. */
static Iron_TensorUse *sent_uses(Iron_Tensors *t, const Send *s) {
    Iron_TensorUse *uses = NULL;
    used_nothing(t);
    if (s->how == GIVEN_GLOBAL) return NULL;
    if (s->how == GIVEN_ITSELF) {
        run_uses(t, s->value, s->at, 1, &uses);
        return uses;
    }
    Origins o = { .t = t };
    run_origins(&o, s->value, s->how, s->at);
    hmfree(o.met);
    put_use(&uses, s->at, NULL, s->how == GIVEN_RUN || s->how == GIVEN_RUN_LOCKED, o.found);
    return uses;
}

/* Does the function value or the layer that was sent change `made` when the
 * receiver runs it (`write`), or use it? */
static bool changes_it(Iron_Tensors *t, const Send *s, const From *made, bool write) {
    Iron_TensorUse *uses = sent_uses(t, s);
    bool yes = false;
    for (ptrdiff_t i = 0; !yes && i < arrlen(uses); i++) {
        const From *from = uses[i].from;
        for (ptrdiff_t k = 0; (uses[i].write || !write) && !yes && k < arrlen(from); k++)
            yes = same_from(&from[k], made) && !orders(t, &from[k], made, NULL);
    }
    iron_tensors_uses_free(uses);
    return yes;
}

/* `c.send(m())` and `c.send(m())`: what the lambda `m` made is made anew for
 * each of the two. */
static bool made_by_each(Iron_Tensors *t, const From *f, const Send *x, const Send *y) {
    if (x->at == y->at || f->kind != FROM_CALL || f->way.kept || !x->value || x->value->kind != IRON_NODE_CALL) return false;
    const Iron_Node *lambda = lambda_of(((const Iron_CallExpr *)x->value)->callee);
    return lambda && lambda->kind == IRON_NODE_LAMBDA && is_within(t, f->node, lambda);
}

/* Two receivers run what was sent at `x` and at `y`: may one change what the
 * other uses? `loop`: they are two turns of it. */
static bool run_clash(Iron_Tensors *t, const Send *x, const Send *y, const Iron_Node *loop) {
    Iron_TensorUse *a = sent_uses(t, x), *b = sent_uses(t, y);
    bool yes = false;
    for (ptrdiff_t i = 0; i < arrlen(a); i++)
        for (ptrdiff_t k = 0; k < arrlen(b); k++) {
            const From *fa = a[i].from, *fb = b[k].from;
            for (ptrdiff_t p = 0; (a[i].write || b[k].write) && !yes && p < arrlen(fa); p++)
                for (ptrdiff_t q = 0; !yes && q < arrlen(fb); q++)
                    yes = same_from(&fa[p], &fb[q]) && fa[p].kind != FROM_CHANNEL && !made_by_run(t, &fa[p], x->value) &&
                          !made_by_each(t, &fa[p], x, y) && !orders(t, &fa[p], &fb[q], loop) &&
                          !(loop && turn_has_own(t, &fa[p], loop));
        }
    iron_tensors_uses_free(a);
    iron_tensors_uses_free(b);
    return yes;
}

/* Two nodes in two arms of one `if` or `match`: one of them runs. */
static bool either_or(Iron_Tensors *t, const Iron_Node *a, const Iron_Node *b) {
    const Iron_Node *arm = NULL;
    for (; a; arm = a, a = hmget(t->parent, a)) {
        if (!is_within(t, b, a)) continue;
        if (!arm || (a->kind != IRON_NODE_IF && a->kind != IRON_NODE_MATCH)) return false;
        /* (a condition runs, and then an arm) */
        const Iron_Node *other = b;
        while (hmget(t->parent, other) != a) other = hmget(t->parent, other);
        const Iron_Node *const two[2] = { arm, other };
        for (int i = 0; i < 2; i++) {
            if (a->kind == IRON_NODE_MATCH) {
                if (two[i] == ((const Iron_MatchStmt *)a)->subject) return false;
                continue;
            }
            const Iron_IfStmt *f = (const Iron_IfStmt *)a;
            if (two[i] == f->condition) return false;
            for (int k = 0; k < f->elif_count; k++)
                if (two[i] == f->elif_conds[k]) return false;
        }
        return true;
    }
    return false;
}

static bool jumps_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_BREAK || n->kind == IRON_NODE_CONTINUE) *(bool *)v->ctx = true;
    return n->kind != IRON_NODE_LAMBDA && n->kind != IRON_NODE_SPAWN;
}

/* Does the function return, or the task end, once `n` has run, before it can
 * get to `to`? */
static bool returns_before(Iron_Tensors *t, const Iron_Node *n, const Iron_Node *to) {
    for (const Iron_Node *b = hmget(t->parent, n); b && !is_within(t, to, b); b = hmget(t->parent, b)) {
        if (b->kind == IRON_NODE_LAMBDA || b->kind == IRON_NODE_SPAWN || b->kind == IRON_NODE_DEFER) return false;
        /* (the code goes on after a lambda, or beside a task, that returns) */
        const Iron_Node *of = hmget(t->parent, b);
        if (of && (of->kind == IRON_NODE_LAMBDA || of->kind == IRON_NODE_SPAWN)) return false;
        const Iron_Block *block = b->kind == IRON_NODE_BLOCK ? (const Iron_Block *)b : NULL;
        if (!block || !block->stmt_count || !block->stmts[block->stmt_count - 1] ||
            block->stmts[block->stmt_count - 1]->kind != IRON_NODE_RETURN)
            continue;
        bool jumps = false;
        Iron_Visitor v = { &jumps, jumps_visit, NULL };
        iron_ast_walk((Iron_Node *)b, &v);
        if (!jumps) return true;
    }
    return false;
}

/* Does `at` run after `handed`, in one run of the code around them? */
static bool follows(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *handed) {
    /* (what is deferred runs when its block is left) */
    const Iron_Node *late = at;
    while (late && late->kind != IRON_NODE_DEFER) late = hmget(t->parent, late);
    if (late && !is_within(t, handed, late)) {
        const Iron_Node *block = hmget(t->parent, late);
        if (block && is_within(t, handed, block)) return true;
    }
    return hmget(t->order, at) > hmget(t->order, handed) && !is_within(t, at, handed) && !either_or(t, at, handed) &&
           !returns_before(t, handed, at);
}

/* Does every turn of the loop that the three are in go from `handed` on to `n`? */
static bool ends_every_turn(Iron_Tensors *t, const Iron_Node *n, const Iron_Node *handed, const Iron_Node *at) {
    const Iron_Node *loop = loop_around(t, n), *block = hmget(t->parent, n);
    if (!loop || loop_around(t, handed) != loop || loop_around(t, at) != loop || hmget(t->parent, block) != loop) return false;
    /* (a `break` may leave it for the next turn of the loop around) */
    for (ptrdiff_t i = 0; i < hmlen(t->order); i++)
        if ((t->order[i].key->kind == IRON_NODE_CONTINUE || (t->order[i].key->kind == IRON_NODE_BREAK && loop_around(t, loop))) &&
            is_within(t, t->order[i].key, loop))
            return false;
    return true;
}

/* `c.send(w)`, `w = zeros()`, `bump(w)`: between the send of the name `d` and the
 * use the name was given a tensor that is made there. */
static bool is_renewed(Iron_Tensors *t, const Iron_Node *d, const Iron_Node *handed, const Iron_Node *at, const From *made) {
    if (!d || d->kind != IRON_NODE_VAR_DECL || made->kind != FROM_CALL || !at || !is_call(at) ||
        at->kind == IRON_NODE_ENUM_CONSTRUCT || hmgeti(t->rebound, d) < 0)
        return false;
    /* The use has it by that name, and in no other way: a function value may
     * have captured it, and a callee may find it behind a global. */
    Call c;
    call_of(t, at, &c);
    bool named = false, other = c.by_value || c.runs || (c.s && (c.s->tensor_global_count || c.s->runs_unknown));
    for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
        if (root_decl(c.args[i].expr) == d) named = true;
        else if (holds(t, type_of(c.args[i].expr))) {
            From *from = origins_of(t, c.args[i].expr);
            other = other || has_from(from, made);
            arrfree(from);
        }
    }
    arrfree(c.args);
    for (const Iron_Node *p = at; p; p = hmget(t->parent, p)) other = other || p->kind == IRON_NODE_DEFER;
    if (!named || other) return false;
    bool between = false;
    for (ptrdiff_t i = 0; i < arrlen(t->renewals); i++) {
        const Iron_Node *n = t->renewals[i], *block = hmget(t->parent, n);
        const Iron_AssignStmt *set = (const Iron_AssignStmt *)n;
        if (root_decl(set->target) != d) continue;
        /* (each of them makes it another one: `w = k` may give it back) */
        From *from = set->op == IRON_TOK_ASSIGN ? origins_of(t, set->value) : NULL;
        bool fresh = arrlen(from) > 0;
        for (ptrdiff_t k = 0; k < arrlen(from); k++)
            fresh = fresh && from[k].kind == FROM_CALL && !from[k].way.kept && is_within(t, from[k].node, n);
        arrfree(from);
        if (!fresh) return false;
        if (hmget(t->order, n) < hmget(t->order, handed) || is_within(t, at, n)) continue;
        if (!block || block->kind != IRON_NODE_BLOCK || !is_within(t, at, block)) continue;
        /* (the use stands before the send: it is of the next turn) */
        if (hmget(t->order, at) < hmget(t->order, n) &&
            (hmget(t->order, at) > hmget(t->order, handed) || !ends_every_turn(t, n, handed, at))) continue;
        if (code_around(t, n) != code_around(t, at) || code_around(t, n) != code_around(t, handed)) continue;
        between = true;
    }
    /* (nor was it put in a part of it, or given to it by a callee) */
    for (ptrdiff_t i = 0; between && i < arrlen(hmget(t->given, d)); i++) {
        const Given g = hmget(t->given, d)[i];
        bool whole = g.how == GIVEN_ITSELF && g.expr == init_of(d);
        for (ptrdiff_t k = 0; !whole && k < arrlen(t->renewals); k++)
            whole = g.how == GIVEN_ITSELF && g.expr == ((const Iron_AssignStmt *)t->renewals[k])->value;
        if (!whole) return false;
    }
    return between;
}

/* Does the use `at` of what `made` made come after the node that handed it on? */
static bool comes_after(Iron_Tensors *t, const Iron_Node *at, const Iron_Node *handed, const From *made) {
    if (follows(t, at, handed)) return true;
    /* On the next turn of a loop that the storage was not made in. */
    for (const Iron_Node *loop = loop_around(t, handed); loop; loop = loop_around(t, loop))
        if (is_within(t, at, loop) && !made_in_turn(t, made, loop)) return true;
    return false;
}

/* What was sent; with `graph`, all that it was computed from. */
static const From *sent_from(Iron_Tensors *t, ptrdiff_t i, bool graph) {
    const Send s = t->sends[i];
    if (!graph || s.how != GIVEN_ITSELF) return s.from;
    if (!s.graph) {
        const Iron_Node **hooks = NULL;
        From *all = graph_from(t, s.value, NULL, &hooks);
        t->sends[i].graph = all;
        t->sends[i].hooks = hooks;
    }
    return t->sends[i].graph;
}

/* What a function value makes each time it is run is another tensor each time. */
static void drop_made_by_runs(Iron_Tensors *t, From **from) {
    for (ptrdiff_t i = arrlen(*from) - 1; i >= 0; i--) {
        const Iron_Node *in = (*from)[i].kind == FROM_CALL && !(*from)[i].way.kept ? (*from)[i].node : NULL;
        while (in && in->kind != IRON_NODE_LAMBDA) in = hmget(t->parent, in);
        if (in) arrdel(*from, i);
    }
}

/* What was sent, as the receiver has it: itself, with its graph, or what it
 * gives when it is run. */
static const From *sent_as(Iron_Tensors *t, ptrdiff_t i, const Way *way) {
    /* (a tensor that comes out of a channel of functions, by way of another
     * channel, is what one of them gave: not what it holds) */
    const Send *sent = &t->sends[i];
    /* (`f = make(c)` is where `make` sent something, too: read_kept) */
    const Iron_Type *type = sent->how == GIVEN_ITSELF && sent->value != sent->at ? type_of(sent->value) : NULL;
    const bool gave = type && type->kind == IRON_TYPE_FUNC && !way->run && !way->caught && !way->adds;
    if (!way->gives && !gave) return sent_from(t, i, way->adds);
    if (!t->sends[i].ran) {
        t->sends[i].ran = true;
        const Send s = t->sends[i];
        Origins o = { .t = t };
        if (s.how == GIVEN_GIVES) origins(&o, s.value);
        else if (s.how == GIVEN_ITSELF) given_by_run(&o, s.value);
        hmfree(o.met);
        drop_made_by_runs(t, &o.found);
        t->sends[i].gives = o.found;
    }
    return t->sends[i].gives;
}

static void feeds_free(Iron_Tensors *t) {
    for (int graph = 0; graph < 2; graph++) {
        for (ptrdiff_t i = 0; i < hmlen(t->feeds[graph]); i++) {
            arrfree(t->feeds[graph][i].value.channels);
            arrfree(t->feeds[graph][i].value.sends);
        }
        hmfree(t->feeds[graph]);
    }
    hmfree(t->twice);
}

/* The sends on the channel `on`, and those on every channel that a tensor was
 * taken out of to be sent on, in the end, on this one. */
static Feed feed_of(Iron_Tensors *t, const Iron_Node *on, bool graph) {
    for (;;) {
        read_sends(t);
        if (t->fed != arrlen(t->sends)) {
            feeds_free(t);
            t->fed = arrlen(t->sends);
        }
        const ptrdiff_t at = hmgeti(t->feeds[graph], on);
        if (at >= 0) return t->feeds[graph][at].value;
        Feed f = { NULL, NULL };
        bool *in = calloc((size_t)arrlen(t->sends) + 1, sizeof(*in));
        if (!in) iron_oom_abort("tensor uses");
        arrput(f.channels, on);
        for (ptrdiff_t c = 0; c < arrlen(f.channels); c++)
            for (ptrdiff_t i = 0; i < t->fed; i++) {
                if (in[i] || !one_channel(t, f.channels[c], t->sends[i].channel)) continue;
                in[i] = true;
                arrput(f.sends, i);
                const From *from = sent_from(t, i, graph);
                for (ptrdiff_t k = 0; k < arrlen(from); k++) {
                    if (from[k].kind != FROM_CHANNEL || one_channel(t, from[k].node, f.channels[c])) continue;
                    bool met = false;
                    for (ptrdiff_t m = 0; !met && m < arrlen(f.channels); m++) met = f.channels[m] == from[k].node;
                    if (!met) arrput(f.channels, from[k].node);
                }
            }
        free(in);
        if (t->fed == arrlen(t->sends)) {
            hmput(t->feeds[graph], on, f);
            return f;
        }
        arrfree(f.channels);
        arrfree(f.sends);
    }
}

/* May what was sent on the channel `on` have come out of the channel `of`? */
static bool passes_on(Iron_Tensors *t, const Iron_Node *of, const Iron_Node *on) {
    if (one_channel(t, of, on)) return true;
    const Feed f = feed_of(t, on, false);
    for (ptrdiff_t i = 0; i < arrlen(f.channels); i++)
        if (one_channel(t, of, f.channels[i])) return true;
    return false;
}

/* The name of what is sent or kept: `x`, `x.a`, `x.detach()`. NULL for
 * what has none of its own: taken out of a channel or a lock where it is sent,
 * or by the callee that sends it. */
static const Iron_Node *own_name(const Iron_Node *e) {
    const Iron_Type *type = type_of(e);
    if (type && type->kind != IRON_TYPE_FUNC && (is_sync(type, NULL) || hides(type))) return NULL;
    while (e) {
        switch ((int)e->kind) {
            case IRON_NODE_IDENT:        return decl_of(e);
            case IRON_NODE_FIELD_ACCESS: e = ((const Iron_FieldAccess *)e)->object; break;
            case IRON_NODE_INDEX:        e = ((const Iron_IndexExpr *)e)->object; break;
            case IRON_NODE_UNARY:        e = ((const Iron_UnaryExpr *)e)->operand; break;
            case IRON_NODE_METHOD_CALL:
                e = ((const Iron_MethodCallExpr *)e)->object;
                if (is_type_name(e) || is_sync(type_of(e), NULL) || hides(type_of(e))) return NULL;
                break;
            default: return NULL;
        }
    }
    return NULL;
}

/* Is the call `at` given the name `d`, after `handed` handed it on? */
static bool names_after(Iron_Tensors *t, const Iron_Node *d, const Iron_Node *handed, const Iron_Node *at) {
    if (!d || !at || !is_call(at) || at->kind == IRON_NODE_ENUM_CONSTRUCT || !follows(t, at, handed)) return false;
    Call c;
    call_of(t, at, &c);
    bool yes = false;
    for (ptrdiff_t i = 0; !yes && i < arrlen(c.args); i++) yes = root_decl(c.args[i].expr) == d;
    arrfree(c.args);
    return yes;
}

/* A task received a tensor, sent it on to another channel, and uses it at `at`. */
static bool after_passing(Iron_Tensors *t, const From *got, const Iron_Node *at, const From *channel) {
    const Feed f = feed_of(t, channel->node, false);
    for (ptrdiff_t i = 0; i < arrlen(f.sends); i++) {
        const Send s = t->sends[f.sends[i]];
        if (s.how == GIVEN_ITSELF && has_from(s.from, got) && names_after(t, own_name(s.value), s.at, at)) return true;
    }
    return false;
}

/* Was what `made` made sent on the channel before the sender's use `at`, or on
 * one that a task takes it out of, to send it on this one? */
static bool after_send(Iron_Tensors *t, const From *made, const From *channel, const Iron_Node *at) {
    const Feed f = feed_of(t, channel->node, channel->way.adds);
    for (ptrdiff_t i = 0; i < arrlen(f.sends); i++) {
        if (channel->way.run || channel->way.caught) {
            /* (what it runs `backward` of is not what it holds) */
            const Send s = t->sends[f.sends[i]];
            if (comes_after(t, at, s.at, made) && changes_it(t, &s, made, channel->way.run)) return true;
            continue;
        }
        const From *from = sent_as(t, f.sends[i], &channel->way);
        const Send s = t->sends[f.sends[i]];
        for (ptrdiff_t k = 0; k < arrlen(from); k++) {
            if (!same_from(&from[k], made) || !comes_after(t, at, s.at, made)) continue;
            if (!channel->way.adds && is_renewed(t, own_name(s.value), s.at, at, made)) continue;
            return true;
        }
    }
    return false;
}

/* Does one send give the loop's turns one tensor: `c.send(w)` in a loop that
 * did not make `w`? `each`: also when only a list that the function was given may
 * have it twice. */
static bool sent_again(Iron_Tensors *t, const From *x, const Iron_Node *loop, bool each) {
    for (; loop; loop = loop_around(t, loop)) {
        if (turn_has_own(t, x, loop)) continue;
        if (each || x->kind != FROM_PARAM || x->way.each != loop) return true;
    }
    return false;
}

static bool sent_twice_of(Iron_Tensors *t, const From *a, const From *b, bool each) {
    read_sends(t);
    const Feed fa = a->node ? feed_of(t, a->node, a->way.adds) : (Feed){ NULL, NULL };
    const Feed fb = b->node ? feed_of(t, b->node, b->way.adds) : (Feed){ NULL, NULL };
    const ptrdiff_t as = a->node ? arrlen(fa.sends) : arrlen(t->sends), bs = b->node ? arrlen(fb.sends) : arrlen(t->sends);
    for (ptrdiff_t m = 0; m < as; m++) {
        const ptrdiff_t i = a->node ? fa.sends[m] : m;
        for (ptrdiff_t n = 0; n < bs; n++) {
            const ptrdiff_t k = b->node ? fb.sends[n] : n;
            const Send x = t->sends[i], y = t->sends[k];
            if ((a->way.run || a->way.caught) && (b->way.run || b->way.caught)) {
                /* Both run it. */
                if (i != k) {
                    if (x.at == y.at && x.value == y.value) continue;   /* (said twice of one) */
                    if (!either_or(t, x.at, y.at) && run_clash(t, &x, &y, NULL)) return true;
                    continue;
                }
                for (const Iron_Node *loop = loop_around(t, x.at); loop; loop = loop_around(t, loop))
                    if (run_clash(t, &x, &x, loop)) return true;
                continue;
            }
            const From *xs = sent_as(t, i, &a->way), *ys = sent_as(t, k, &b->way);
            const Iron_Node *loop = loop_around(t, x.at);
            while (loop && !is_within(t, y.at, loop)) loop = loop_around(t, loop);
            for (ptrdiff_t p = 0; p < arrlen(xs); p++)
                for (ptrdiff_t q = 0; q < arrlen(ys); q++) {
                    if (!same_from(&xs[p], &ys[q]) || xs[p].kind == FROM_CHANNEL) continue;
                    if (!each && xs[p].kind == FROM_UNKNOWN) continue;    /* (not to be told of) */
                    /* One runs what was sent, and the other has a tensor: what
                     * the function only holds it does not change. */
                    if ((a->way.run || a->way.caught) && !changes_it(t, &x, &xs[p], a->way.run)) continue;
                    if ((b->way.run || b->way.caught) && !changes_it(t, &y, &ys[q], b->way.run)) continue;
                    if (sent_again(t, &xs[p], loop, each)) return true;
                    if (i != k && x.at == y.at && x.value == y.value && x.how != y.how) continue;   /* (said twice of one) */
                    if (i == k) {
                        /* (the callee sends each element of it) */
                        if (x.each && (each || !is_param_list(t, x.value)) && !elements_apart(t, x.value, 0)) return true;
                        continue;
                    }
                    if (picked_apart(&xs[p], &ys[q]) || either_or(t, x.at, y.at)) continue;
                    return true;
                }
        }
    }
    return false;
}

/* May two receivers have been sent one tensor? It was sent twice: at two
 * places, or at one in a loop that did not make it. */
static bool sent_twice(Iron_Tensors *t, const From *a, const From *b) {
    read_sends(t);
    TwicePair pair;
    memset(&pair, 0, sizeof(pair));
    pair.a = a->node;
    pair.b = b->node;
    const Way *const ways[2] = { &a->way, &b->way };
    for (int i = 0; i < 2; i++)
        pair.how = pair.how << 4 | (uint64_t)ways[i]->run << 3 | (uint64_t)ways[i]->caught << 2 | (uint64_t)ways[i]->adds << 1 |
                   (uint64_t)ways[i]->gives;
    if (t->fed == arrlen(t->sends)) {
        const ptrdiff_t at = hmgeti(t->twice, pair);
        if (at >= 0) return t->twice[at].value;
    }
    const bool yes = sent_twice_of(t, a, b, true);
    if (t->fed == arrlen(t->sends)) hmput(t->twice, pair, yes);
    return yes;
}

static const Iron_Node *deferred(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *code);

/* Does `code` come before the start on one turn? What a call that starts tasks
 * is given is computed before it runs. */
static bool before_start(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *code) {
    if (hmget(t->order, code) < hmget(t->order, start)) return true;
    return code != start && is_call(start) && is_within(t, code, start);
}

/* The loop whose turns the two are on, when they are not on one turn: code
 * before the start in the text runs beside its task only on a later turn.
 * Without `code`: two tasks of the start. */
static const Iron_Node *turns_between(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *code) {
    if (!code) return is_loop(start) ? start : loop_around(t, start);
    if (deferred(t, start, code)) return NULL;
    if (!before_start(t, start, code)) return NULL;
    const Iron_Node *loop = loop_around(t, start);
    while (loop && !is_within(t, code, loop)) loop = loop_around(t, loop);
    return loop;
}

static bool turns_apart(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *loop, const Iron_Node *list);

static bool two_sides(const From *a, const From *b) {
    return a->way.side && b->way.side && a->way.side + b->way.side == SIDE_IN + SIDE_OPEN;
}

/* Does what is there have a lock with tensors in it itself? */
static bool has_sides(Iron_Tensors *t, const From *f) {
    if (!f->node) return false;
    if (f->kind == FROM_CALL) return hides(type_of(f->node));
    if (f->kind == FROM_GLOBAL) return hides(iron_borrow_type_of_global(f->node, f->name));
    if (f->kind != FROM_PARAM) return false;
    if (f->node->kind == IRON_NODE_PARAM) return hides(((const Iron_Param *)f->node)->resolved_type);
    const Iron_MethodDecl *md = f->node == t->decl && f->node->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)f->node : NULL;
    return !md || !md->owner_sym || hides(md->owner_sym->type);
}

static bool tangled(Iron_Tensors *t, const Iron_Node *e, const Param *params, int *own);

/* A call that gives back an object with one tensor in its lock and beside it,
 * or a global that was made as one. */
static bool is_tangled(Iron_Tensors *t, const From *f) {
    if (f->kind == FROM_GLOBAL && f->node && !iron_borrow_decl_is_foreign(f->node)) {
        const Iron_Node *init = init_of(f->node);
        int own = -1;
        return init && tangled(t, init, NULL, &own);
    }
    const Iron_Node *d = f->kind == FROM_CALL ? iron_borrow_call_target(t->table, f->node) : NULL;
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(t->table, d) : NULL;
    return s && (s->result_tensors & IRON_BORROW_TENSOR_TANGLED);
}

/* `loop`: turns_between. */
static bool may_be_one(Iron_Tensors *t, const From *a, const Iron_Node *a_at, const From *b, const Iron_Node *b_at,
                       const Iron_Node *start, const Iron_Node *loop) {
    /* A lock orders the two, unless both only read it or each turn has its own. */
    if (orders(t, a, b, loop)) return false;
    /* (what a callee sent, and still uses, was received by the other) */
    if (a->way.sent || b->way.sent)
        return a->kind == b->kind && a->way.sent != b->way.sent &&
               passes_on(t, a->way.sent ? a->node : b->node, a->way.sent ? b->node : a->node);
    if (a->kind == FROM_CHANNEL && b->kind == FROM_CHANNEL)
        return sent_twice(t, a, b) || after_passing(t, a, a_at, b) || after_passing(t, b, b_at, a);
    if (a->kind == FROM_CHANNEL) return after_send(t, b, a, b_at);
    if (b->kind == FROM_CHANNEL) return after_send(t, a, b, a_at);
    /* What an object has in its lock and what it has beside it. */
    if (two_sides(a, b) && same_from(a, b) && has_sides(t, a) && !is_tangled(t, a)) return false;
    if (a->kind == FROM_CALL || b->kind == FROM_CALL) {
        if (!same_from(a, b)) return false;
        /* The task made it, and `b` has it from a task that is over. */
        if (b->way.done == start && is_within(t, a->node, start)) return false;
        /* ..or the turn that started it did, and the task of `b` was another. */
        if (start && b->way.done == start && loop_around(t, start) && is_within(t, a->node, loop_around(t, start)) && !a->way.kept)
            return false;
        if (picked_apart(a, b)) return false;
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
    if (!a->write && !b->write && !a->adds && !b->adds) return false;
    const From *fa = a->from, *fb = b->from;
    for (ptrdiff_t i = 0; i < arrlen(fa); i++)
        for (ptrdiff_t k = 0; k < arrlen(fb); k++)
            if ((a->write || b->write || (a->adds && fb[k].way.grad) || (b->adds && fa[i].way.grad)) &&
                may_be_one(t, &fa[i], a->at, &fb[k], b->at, start, loop)) return true;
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
    if (before_start(t, start, code)) return !loop;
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
        if (t->given[own].value[i].how == GIVEN_GRAPH) continue;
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

bool iron_tensors_of_global(Iron_Tensors *t, const Iron_TensorUse *u) {
    if (is_kept(t, u, true)) return true;
    const From *from = u->from;
    for (ptrdiff_t i = 0; i < arrlen(from); i++)
        if ((from[i].kind == FROM_GLOBAL || from[i].kind == FROM_CHANNEL) && from[i].node && is_global(from[i].node)) return true;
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
    put_use(uses, n, NULL, write, from);
}


static int slot_of_decl(const Param *params, const Iron_Node *d) {
    for (ptrdiff_t i = 0; d && i < arrlen(params); i++)
        if (params[i].decl == d) return (int)i;
    return -1;
}

static int slot_from(const Param *params, const From *f) {
    if (f->kind != FROM_PARAM && f->kind != FROM_CHANNEL) return -1;
    for (ptrdiff_t i = 0; i < arrlen(params); i++)
        if (params[i].decl == f->node) return (int)i;
    return -1;
}

static bool grown32(uint32_t *to, uint32_t bits) {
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

static const Iron_Type *result_type(const Iron_Node *decl) {
    return decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->resolved_return_type
           : decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->resolved_return_type : NULL;
}

/* May it be, or keep, a function value or a value of an interface? */
static bool may_run(const Iron_Type *type) { return type && type->kind != IRON_TYPE_VOID && !hides(type) && may_hide(type); }

/* Is it a function of the program that is given tensors? It says what the graph
 * of what it returns goes back to. */
static bool is_given_tensors(const Iron_Node *decl, const Iron_BorrowSummary *own) {
    if (iron_origin_is_standard(decl->span.filename)) return false;
    /* (a graph goes to the result, or to an argument that is changed) */
    const void **in = NULL;
    bool to = holds_in(result_type(decl), &in, 0);
    arrfree(in);
    for (int i = 0; own && !to && i < own->param_count; i++) to = own->params[i].shared_writes || own->params[i].hands;
    if (!to) return false;
    const bool method = decl->kind == IRON_NODE_METHOD_DECL;
    const Iron_MethodDecl *md = method ? (const Iron_MethodDecl *)decl : NULL;
    Iron_Node *const *params = method ? md->params : ((const Iron_FuncDecl *)decl)->params;
    const int count = method ? md->param_count : ((const Iron_FuncDecl *)decl)->param_count;
    const void **seen = NULL;
    bool yes = method && md->owner_sym && holds_in(md->owner_sym->type, &seen, 0);
    for (int i = 0; !yes && i < count; i++) {
        arrfree(seen);
        yes = params[i] && params[i]->kind == IRON_NODE_PARAM && ((const Iron_Param *)params[i])->resolved_type &&
              holds_in(((const Iron_Param *)params[i])->resolved_type, &seen, 0);
    }
    arrfree(seen);
    return yes;
}

bool iron_tensors_runs_given(const Iron_Node *decl, const Iron_BorrowSummary *own) {
    const bool method = decl->kind == IRON_NODE_METHOD_DECL;
    if (!method && decl->kind != IRON_NODE_FUNC_DECL) return false;
    if (is_given_tensors(decl, own)) return true;
    const Iron_MethodDecl *md = method ? (const Iron_MethodDecl *)decl : NULL;
    if (method && md->owner_sym && may_run(md->owner_sym->type)) return true;
    Iron_Node *const *params = method ? md->params : ((const Iron_FuncDecl *)decl)->params;
    const int count = method ? md->param_count : ((const Iron_FuncDecl *)decl)->param_count;
    for (int i = 0; i < count; i++)
        if (params[i] && params[i]->kind == IRON_NODE_PARAM && may_run(((const Iron_Param *)params[i])->resolved_type)) return true;
    const void **seen = NULL;
    const Iron_Type *result = result_type(decl);
    const bool yes = result && result->kind != IRON_TYPE_VOID && hides_in(result, &seen, 0, true);
    arrfree(seen);
    return yes;
}

/* Does the call, or the name of a global, bring what iron_tensors_infer says
 * of a function? */
bool iron_tensors_tells(const Iron_BorrowSummary *s, const Iron_Node *n) {
    /* (`MlEmbeddingBag.new_with(o)`: what it returns may change when it is run) */
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Node *of = mc->object;
        const char *type = of && of->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)of)->name : NULL;
        for (int i = 0; type && mc->method && strcmp(mc->method, "new_with") == 0 && OPTIONAL[i].type; i++)
            if (strcmp(OPTIONAL[i].type, type) == 0) return true;
    }
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        return d && is_global(d) && (hides(((const Iron_Ident *)n)->resolved_type) || may_run(((const Iron_Ident *)n)->resolved_type));
    }
    if (!s) return false;
    if (s->tensor_global_count || s->tensor_move_count || s->result_tensors) return true;
    for (int i = 0; i < s->param_count; i++) {
        const Iron_BorrowParamSummary *p = &s->params[i];
        if (p->behind > IRON_BORROW_BEHIND_OPEN_WRITES || p->run_hands || p->run_hands_locked ||
            p->caught_hands || p->caught_hands_locked || p->beside || p->updates || p->gives_hands || p->gives_graph_hands ||
            p->adds_hands || p->takes_hands)
            return true;
    }
    return false;
}

/* What is found of a function, on the way into its summary. */
typedef struct {
    Iron_Tensors       *t;
    Iron_BorrowSummary *own;
    Iron_Arena         *arena;
    Param              *params;
    bool                changed;
    struct Kept        *kept;      /* stb_ds */
} Found;

static void tell_global(Found *f, const Iron_Node *d, const char *name, Iron_BorrowGlobal more) {
    if (!name && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count) name = ((const Iron_ValDecl *)d)->name;
    if (!name && d->kind == IRON_NODE_VAR_DECL) name = ((const Iron_VarDecl *)d)->name;
    if (!name) return;
    more.name = name;
    more.decl = d;
    f->changed |= iron_borrow_summary_tensor_global(f->own, &more, f->arena);
}

static bool of_global(const From *from) {
    return (from->kind == FROM_GLOBAL || from->kind == FROM_CHANNEL) && from->node && is_global(from->node);
}

static void tell_behind(Found *f, const Iron_Node *to, uint32_t bits) {
    const int q = slot_of_decl(f->params, to);
    if (q >= 0) f->changed |= grown32(&f->own->params[f->params[q].slot].behind, bits);
    else if (is_global(to)) tell_global(f, to, NULL, (Iron_BorrowGlobal){ .behind = bits });
}

static void tell_use(Found *f, const Iron_TensorUse *u, const From *from) {
    /* (`runs` says it, and the caller sees what was sent) */
    if (from->kind == FROM_CHANNEL && from->way.run && u->write) return;
    if (from->way.sent) {
        tell_behind(f, from->node, u->write ? IRON_BORROW_TENSOR_WRITES_SENT : IRON_BORROW_TENSOR_USES_SENT);
        return;
    }
    if (from->kind == FROM_CHANNEL && from->way.gives) {
        if (from->node) tell_behind(f, from->node, u->write ? IRON_BORROW_TENSOR_WRITES_RUN : IRON_BORROW_TENSOR_USES_RUN);
        return;
    }
    const bool locked = from->way.lock.root != NULL && !(u->write && from->way.lock.read);
    const bool open = from->way.lock.root == NULL && from->kind != FROM_CHANNEL && !from->way.loose;
    uint32_t bits = 0;
    /* (a function value may change what it reaches: a read guard orders nothing) */
    const bool safe = locked && !from->way.lock.read;
    if (u->runs) bits = safe ? IRON_BORROW_TENSOR_RUNS_LOCKED : IRON_BORROW_TENSOR_RUNS;
    else if (u->adds) bits = safe ? IRON_BORROW_TENSOR_ADDS_LOCKED : IRON_BORROW_TENSOR_ADDS;
    else bits = (uint32_t)(open ? IRON_BORROW_BEHIND_OPEN_READS : locked ? IRON_BORROW_BEHIND_LOCKED_READS : IRON_BORROW_BEHIND_READS)
                << (u->write ? 1 : 0);
    if (from->way.grad && !u->runs) bits |= safe ? IRON_BORROW_TENSOR_GRADIENT_LOCKED : IRON_BORROW_TENSOR_GRADIENT;
    const bool plain = bits & (IRON_BORROW_BEHIND_OPEN_READS | IRON_BORROW_BEHIND_OPEN_WRITES);
    const int at = slot_from(f->params, from);
    if (at >= 0) {
        Iron_BorrowParamSummary *p = &f->own->params[f->params[at].slot];
        if (!f->params[at].hides) {
            /* (that it writes is `writes-within`, unless something that it
             * was put in does) */
            if (u->write && (from->way.run || from->way.layer || from->way.caught) && !p->shared_writes && !p->updates)
                p->updates = f->changed = true;
            bits &= ~(uint32_t)(2 * IRON_BORROW_BEHIND_OPEN_WRITES - 1);
            /* (asked of a function that returns a function value: changes_param) */
            if (says_now(f->t->decl))
                bits |= u->write ? IRON_BORROW_TENSOR_WRITES_NOW | IRON_BORROW_TENSOR_USES_NOW : IRON_BORROW_TENSOR_USES_NOW;
        }
        f->changed |= grown32(&p->behind, bits);
        if (u->runs) f->changed |= iron_borrow_summary_join_field(&p->runs_field, from->way.field);
    } else if (of_global(from)) {
        /* (what is read of one without a lock is in `read_globals`) */
        if (plain && !u->write && !hides(iron_borrow_type_of_global(from->node, from->name)))
            bits &= ~IRON_BORROW_BEHIND_OPEN_READS;
        if (bits) tell_global(f, from->node, from->name, (Iron_BorrowGlobal){ .behind = bits });
    }
}

/* A function value that captured it goes to `to`. */
static void tell_caught(Found *f, const From *from, uint64_t to) {
    const bool locked = from->way.lock.root != NULL;
    const int at = slot_from(f->params, from);
    if (at >= 0 && to != slot_bit(f->params[at].slot)) {
        Iron_BorrowParamSummary *p = &f->own->params[f->params[at].slot];
        f->changed |= grown64(locked ? &p->caught_hands_locked : &p->caught_hands, to);
    } else if (at < 0 && of_global(from)) {
        Iron_BorrowGlobal g = { 0 };
        *(locked ? &g.caught_hands_locked : &g.caught_hands) = to;
        tell_global(f, from->node, from->name, g);
    }
}

static const char *name_of_global(const Iron_Node *d) {
    return d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->name
           : ((const Iron_ValDecl *)d)->binding_count ? NULL : ((const Iron_ValDecl *)d)->name;
}

/* What the function put behind a lock of the caller or of a global, or sent
 * on a channel of one. */
typedef struct Kept { const Iron_Node *to, *at, *value; From *from; bool channel; } Kept;

static Kept *kept_of(Found *f) {
    Iron_Tensors *t = f->t;
    Kept *all = NULL;
    for (ptrdiff_t i = 0; i < hmlen(t->given); i++) {
        const Iron_Node *d = t->given[i].key;
        if (!is_global(d) && slot_of_decl(f->params, d) < 0) continue;
        for (ptrdiff_t k = 0; k < arrlen(hmget(t->given, d)); k++) {
            const Given g = hmget(t->given, d)[k];
            if (g.locked && g.how == GIVEN_ITSELF) arrput(all, ((Kept){ d, g.expr, g.expr, origins_of(t, g.expr), false }));
        }
    }
    read_sends(t);
    for (ptrdiff_t i = 0; i < arrlen(t->sends); i++) {
        const Send *s = &t->sends[i];
        if (!s->channel || s->how != GIVEN_ITSELF || (!is_global(s->channel) && slot_of_decl(f->params, s->channel) < 0)) continue;
        From *from = NULL;
        for (ptrdiff_t k = 0; k < arrlen(s->from); k++) arrput(from, s->from[k]);
        arrput(all, ((Kept){ s->channel, s->at, s->value, from, true }));
    }
    return all;
}

static uint64_t *does_route(Iron_BorrowParamSummary *p, Iron_BorrowGlobal *g, int does) {
    switch (does) {
        case DOES_GIVE:       return p ? &p->gives_hands : &g->gives_hands;
        case DOES_GIVE_GRAPH: return p ? &p->gives_graph_hands : &g->gives_graph_hands;
        case DOES_ADD:        return p ? &p->adds_hands : &g->adds_hands;
        default:              return p ? &p->takes_hands : &g->takes_hands;
    }
}

/* A function value that does this (DOES_*) with what it has of `from` goes to `to`. */
static void tell_does(Found *f, const From *from, unsigned does, uint64_t to) {
    const int at = slot_from(f->params, from);
    for (int one = DOES_GIVE; one <= DOES_TAKE; one <<= 1) {
        if (!(does & (unsigned)one)) continue;
        if (at >= 0 && to != slot_bit(f->params[at].slot)) {
            f->changed |= grown64(does_route(&f->own->params[f->params[at].slot], NULL, one), to);
        } else if (at < 0 && of_global(from)) {
            Iron_BorrowGlobal g = { 0 };
            *does_route(NULL, &g, one) = to;
            tell_global(f, from->node, from->name, g);
        }
    }
}

/* What the lambda gives back, runs `backward` of, and puts what it is run with in. */
static void tell_lambda(Found *f, const Iron_Node *lambda, uint64_t to) {
    Iron_Tensors *t = f->t;
    for (int graph = 0; graph < 2; graph++) {
        const Iron_Node **gave = NULL;
        t->gave = &gave;
        Origins o = { .t = t, .graph = graph != 0 };
        given_origins(&o, lambda, NULL);
        hmfree(o.met);
        t->gave = NULL;
        for (ptrdiff_t i = 0; i < arrlen(gave); i++)
            tell_does(f, &(From){ .kind = FROM_PARAM, .node = gave[i] }, graph ? DOES_GIVE_GRAPH : DOES_GIVE, to);
        arrfree(gave);
        for (ptrdiff_t i = 0; i < arrlen(o.found); i++)
            if (!o.found[i].way.numbers || !graph) tell_does(f, &o.found[i], graph ? DOES_GIVE_GRAPH : DOES_GIVE, to);
        arrfree(o.found);
    }
    Iron_TensorUse *uses = NULL;
    arrsetlen(t->ran, 0);
    body_uses(t, ((const Iron_LambdaExpr *)lambda)->body, NULL, 1, &uses);
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
        const From *from = uses[i].from;
        for (ptrdiff_t k = 0; uses[i].adds && k < arrlen(from); k++) tell_does(f, &from[k], DOES_ADD, to);
    }
    iron_tensors_uses_free(uses);
    for (ptrdiff_t i = 0; i < arrlen(f->kept); i++) {
        const Kept *k = &f->kept[i];
        bool takes = false;
        for (ptrdiff_t m = 0; is_within(t, k->at, lambda) && m < arrlen(k->from); m++) takes = takes || lambda_param(lambda, k->from[m].node);
        const From into = { .kind = is_global(k->to) ? FROM_GLOBAL : FROM_PARAM, .node = k->to, .name = is_global(k->to) ? name_of_global(k->to) : NULL };
        if (takes) tell_does(f, &into, DOES_TAKE, to);
    }
}

/* A function value that changes `from` goes to `to`. False: that is made here. */
static bool tell_run(Found *f, const From *from, uint64_t to) {
    const bool locked = from->way.lock.root != NULL;
    const int at = slot_from(f->params, from);
    if (at >= 0) {
        Iron_BorrowParamSummary *p = &f->own->params[f->params[at].slot];
        if (to != slot_bit(f->params[at].slot)) f->changed |= grown64(locked ? &p->run_hands_locked : &p->run_hands, to);
        return true;
    }
    if (!of_global(from)) return false;
    Iron_BorrowGlobal g = { 0 };
    *(locked ? &g.run_hands_locked : &g.run_hands) = to;
    tell_global(f, from->node, from->name, g);
    return true;
}

/* A function value or a layer in `e` goes to `to` (IRON_BORROW_HANDS_*, and
 * `gains` is where it is said that it changes something made here). */
static void tell_values(Found *f, const Iron_Node *e, uint64_t to, uint32_t *gains) {
    const Iron_Node **values = NULL;
    From *all = values_in(f->t, e, true, &values);
    for (ptrdiff_t i = 0; i < arrlen(all); i++) tell_does(f, &all[i], all[i].way.does, to);
    for (ptrdiff_t v = 0; v < arrlen(values); v++)
        if (values[v]->kind == IRON_NODE_LAMBDA) tell_lambda(f, values[v], to);
    for (ptrdiff_t i = arrlen(all) - 1; i >= 0; i--)
        if (all[i].way.does) arrdel(all, i);
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        if ((all[i].way.caught && !all[i].way.seen && (all[i].way.lock.root || !has_sides(f->t, &all[i]))) || is_function(&all[i]))
            tell_caught(f, &all[i], to);
        /* (the function value itself: it gives what it gives) */
        if (is_function(&all[i]) && !all[i].way.caught && !all[i].way.run) tell_does(f, &all[i], DOES_GIVE | DOES_GIVE_GRAPH, to);
    }
    for (ptrdiff_t i = arrlen(all) - 1; i >= 0; i--)
        if (!all[i].way.run && !(all[i].way.layer && all[i].kind == FROM_CALL)) arrdel(all, i);
    for (ptrdiff_t v = 0; v < arrlen(values); v++) {
        if (values[v]->kind != IRON_NODE_LAMBDA) continue;
        Iron_TensorUse *uses = NULL;
        arrsetlen(f->t->ran, 0);
        body_uses(f->t, ((const Iron_LambdaExpr *)values[v])->body, NULL, 1, &uses);
        for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
            const From *from = uses[i].from;
            for (ptrdiff_t k = 0; !uses[i].write && !uses[i].runs && k < arrlen(from); k++) tell_caught(f, &from[k], to);
            /* (what a function that was given gives) */
            const Iron_Node **gave = (const Iron_Node **)uses[i].gave;
            for (ptrdiff_t k = 0; k < arrlen(gave); k++) {
                const From by = { .kind = FROM_PARAM, .node = gave[k] };
                if (uses[i].write) arrput(all, by);
                else tell_caught(f, &by, to);
            }
            for (ptrdiff_t k = 0; uses[i].write && k < arrlen(from); k++)
                if (from[k].kind != FROM_CALL || from[k].way.kept || !is_within(f->t, from[k].node, values[v])) arrput(all, from[k]);
        }
        iron_tensors_uses_free(uses);
    }
    for (ptrdiff_t i = 0; i < arrlen(all); i++)
        if (!tell_run(f, &all[i], to) && all[i].kind == FROM_CALL && !all[i].way.lock.root) f->changed |= grown32(gains, IRON_BORROW_TENSOR_GAINS);
    arrfree(all);
    arrfree(values);
}

/* Has the object `e` one tensor in its lock and beside it? `*own`: when the
 * one it is made of has, of that slot of `params` (-1). */
static bool tangled(Iron_Tensors *t, const Iron_Node *e, const Param *params, int *own) {
    From *in = origins_side(t, e, NULL, false, SIDE_IN), *open = origins_side(t, e, NULL, false, SIDE_OPEN);
    bool yes = false;
    for (ptrdiff_t i = 0; i < arrlen(in); i++)
        for (ptrdiff_t k = 0; k < arrlen(open); k++) {
            if (!same_from(&in[i], &open[k]) || in[i].kind == FROM_CHANNEL || in[i].kind == FROM_UNKNOWN) continue;
            if (!has_sides(t, &in[i]) || is_tangled(t, &in[i])) yes = true;
            else if (slot_from(params, &in[i]) >= 0) *own = slot_from(params, &in[i]);
        }
    arrfree(in);
    arrfree(open);
    return yes;
}

static void tell_result(Found *f) {
    const Iron_Type *type = result_type(f->t->decl);
    if (!type || type->kind == IRON_TYPE_VOID) return;
    /* What it hands out of a lock or a channel.. */
    for (int in = 0; in < (hides(type) ? 2 : 1); in++) {
        From *out = handed_out(f->t, in ? SIDE_IN : SIDE_ANY);
        for (ptrdiff_t i = 0; i < arrlen(out); i++) {
            if (!in && out[i].kind != FROM_CHANNEL && !out[i].way.loose && !out[i].way.lock.root) continue;
            if (out[i].way.run && !may_hide(type)) continue;   /* (a hook on it has that) */
            const int at = slot_from(f->params, &out[i]);
            if (at >= 0) f->changed |= grown64(&f->own->params[f->params[at].slot].behind_hands, IRON_BORROW_HANDS_IN_RESULT);
            else if (of_global(&out[i]) && (!in || hides(iron_borrow_type_of_global(out[i].node, out[i].name))))
                tell_global(f, out[i].node, out[i].name, (Iron_BorrowGlobal){ .behind_hands = IRON_BORROW_HANDS_IN_RESULT });
        }
        arrfree(out);
    }
    /* ..and what in it changes something when it is run. */
    Returns r = { f->t, NULL };
    Iron_Visitor v = { &r, returns_visit, NULL };
    if (holds(f->t, type)) iron_ast_walk((Iron_Node *)f->t->decl, &v);
    for (ptrdiff_t i = 0; i < arrlen(r.values); i++) {
        int own = -1;
        const Iron_Node **gave = NULL;
        f->t->gave = &gave;
        const Iron_Node **hooks = NULL;
        From *plain = origins_of(f->t, r.values[i]);
        /* (what it only computes of that is a graph, which `graph_hands` says) */
        f->t->gave = NULL;
        From *graph = graph_from(f->t, r.values[i], NULL, &hooks);
        for (ptrdiff_t k = 0; k < arrlen(hooks); k++) tell_values(f, hooks[k], IRON_BORROW_HANDS_IN_RESULT, &f->own->result_tensors);
        arrfree(hooks);
        arrfree(plain);
        /* (a hook that a callee left on what it is, or is computed from) */
        for (ptrdiff_t k = 0; k < arrlen(graph); k++)
            if (graph[k].way.run && !graph[k].way.caught) tell_run(f, &graph[k], IRON_BORROW_HANDS_IN_RESULT);
        arrfree(graph);
        for (ptrdiff_t k = 0; k < arrlen(gave); k++) tell_behind(f, gave[k], IRON_BORROW_TENSOR_GIVES_RUN);
        arrfree(gave);
        if (may_hide(type) || is_optional_layer(type)) {
            From *from = NULL;
            tell_values(f, r.values[i], IRON_BORROW_HANDS_IN_RESULT, &f->own->result_tensors);
            if (value_changes_given(f->t, r.values[i], &from))
                f->changed |= grown32(&f->own->result_tensors, IRON_BORROW_TENSOR_WRITES_GIVEN);
            arrfree(from);
        }
        if (hides(type) && tangled(f->t, r.values[i], f->params, &own))
            f->changed |= grown32(&f->own->result_tensors, IRON_BORROW_TENSOR_TANGLED);
        Fill fill = { .t = f->t };
        if (hides(type)) fill_of(&fill, r.values[i], false);
        const Iron_Node *named = hides(type) && has_many_locks(type, 0) ? decl_of(r.values[i]) : NULL;
        if (twins_in(&fill) || (named && has_twin_locks(f->t, named)))
            f->changed |= grown32(&f->own->result_tensors, IRON_BORROW_TENSOR_LOCKS_TANGLED);
    }
    arrfree(r.values);
}

/* Does the object that an `init` makes have one tensor in its lock and beside it? */
static void tell_made(Found *f) {
    const ptrdiff_t own = hmgeti(f->t->given, self_of(f->t->decl));
    From *in = NULL, *open = NULL;
    for (ptrdiff_t i = 0; own >= 0 && i < arrlen(f->t->given[own].value); i++) {
        const Given g = f->t->given[own].value[i];
        if (g.how != GIVEN_ITSELF) continue;
        for (int side = SIDE_IN; side <= SIDE_OPEN; side++) {
            if (side == SIDE_OPEN && g.locked) continue;
            From *from = origins_side(f->t, g.expr, NULL, false, g.locked ? SIDE_ANY : side);
            for (ptrdiff_t k = 0; k < arrlen(from); k++)
                if (side == SIDE_IN) arrput(in, from[k]);
                else arrput(open, from[k]);
            arrfree(from);
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(in); i++)
        for (ptrdiff_t k = 0; k < arrlen(open); k++)
            if (same_from(&in[i], &open[k]) && in[i].kind != FROM_CHANNEL && in[i].kind != FROM_UNKNOWN &&
                (!has_sides(f->t, &in[i]) || is_tangled(f->t, &in[i])))
                f->changed |= grown32(&f->own->result_tensors, IRON_BORROW_TENSOR_TANGLED);
    arrfree(in);
    arrfree(open);
    if (has_twin_locks(f->t, self_of(f->t->decl))) f->changed |= grown32(&f->own->result_tensors, IRON_BORROW_TENSOR_LOCKS_TANGLED);
}

/* What the graph of `e`, which goes to `to`, goes back to. */
static void tell_graph_of(Found *f, const Iron_Node *e, uint64_t to) {
    struct { From *found; } o = { graph_from(f->t, e, NULL, NULL) };
    for (ptrdiff_t i = 0; i < arrlen(o.found); i++) {
        const int at = slot_from(f->params, &o.found[i]);
        if (o.found[i].way.run && !may_hide(type_of(e))) continue;   /* (a hook changes it) */
        /* (`hands` says what is given back without its graph) */
        if (at >= 0 && o.found[i].way.numbers && f->own->params[f->params[at].slot].hands) continue;
        if (at >= 0) {
            if (to != slot_bit(f->params[at].slot))
                f->changed |= grown64(&f->own->params[f->params[at].slot].graph_hands, to);
        } else if (of_global(&o.found[i])) {
            tell_global(f, o.found[i].node, o.found[i].name, (Iron_BorrowGlobal){ .graph_hands = to });
        }
    }
    arrfree(o.found);
}

static void tell_graph(Found *f) {
    /* (of the library the names of the operators say it: cuts_graph) */
    if (iron_origin_is_standard(f->t->decl->span.filename)) return;
    Returns r = { f->t, NULL };
    Iron_Visitor v = { &r, returns_visit, NULL };
    if (holds(f->t, result_type(f->t->decl))) iron_ast_walk((Iron_Node *)f->t->decl, &v);
    for (ptrdiff_t i = 0; i < arrlen(r.values); i++) tell_graph_of(f, r.values[i], IRON_BORROW_HANDS_IN_RESULT);
    arrfree(r.values);
    for (ptrdiff_t q = 0; q < arrlen(f->params); q++) {
        const ptrdiff_t given = hmgeti(f->t->given, f->params[q].decl);
        for (ptrdiff_t i = 0; given >= 0 && i < arrlen(f->t->given[given].value); i++) {
            const Given g = f->t->given[given].value[i];
            if ((g.how == GIVEN_ITSELF || g.how == GIVEN_GRAPH) && !(g.how == GIVEN_GRAPH && gradients_off(f->t, g.expr)))
                tell_graph_of(f, g.expr, slot_bit(f->params[q].slot));
        }
    }
}

/* What it leaves in the parameter `q`. */
static void tell_stores(Found *f, const Param *q) {
    const ptrdiff_t given = hmgeti(f->t->given, q->decl);
    for (ptrdiff_t i = 0; given >= 0 && i < arrlen(f->t->given[given].value); i++) {
        const Given g = f->t->given[given].value[i];
        const uint64_t to = slot_bit(q->slot);
        if (g.how == GIVEN_MADE) f->changed |= grown32(&f->own->params[q->slot].behind, IRON_BORROW_TENSOR_GAINS);
        if (g.how == GIVEN_RUN || g.how == GIVEN_RUN_LOCKED || g.how == GIVEN_CAUGHT || g.how == GIVEN_CAUGHT_LOCKED) {
            From *from = origins_of(f->t, g.expr);
            for (ptrdiff_t k = 0; k < arrlen(from); k++) {
                const int at = slot_from(f->params, &from[k]);
                Iron_BorrowParamSummary *p = at >= 0 ? &f->own->params[f->params[at].slot] : NULL;
                if (p && f->params[at].slot != q->slot)
                    f->changed |= grown64(g.how == GIVEN_RUN ? &p->run_hands : g.how == GIVEN_CAUGHT ? &p->caught_hands
                                          : g.how == GIVEN_CAUGHT_LOCKED ? &p->caught_hands_locked : &p->run_hands_locked, to);
                else if (!p && from[k].kind == FROM_CALL && g.how == GIVEN_RUN)
                    f->changed |= grown32(&f->own->params[q->slot].behind, IRON_BORROW_TENSOR_GAINS);
            }
            arrfree(from);
        }
        if (g.how == GIVEN_HOOK) tell_values(f, g.expr, to, &f->own->params[q->slot].behind);
        if (g.how == GIVEN_GIVES || g.how == GIVEN_GIVES_GRAPH || g.how == GIVEN_ADDS || g.how == GIVEN_TAKES) {
            From *from = g.how == GIVEN_GIVES || g.how == GIVEN_TAKES ? origins_of(f->t, g.expr) : graph_from(f->t, g.expr, NULL, NULL);
            for (ptrdiff_t k = 0; k < arrlen(from); k++)
                tell_does(f, &from[k], g.how == GIVEN_GIVES ? DOES_GIVE : g.how == GIVEN_ADDS ? DOES_ADD
                                         : g.how == GIVEN_TAKES ? DOES_TAKE : DOES_GIVE_GRAPH, to);
            arrfree(from);
        }
        if (g.how != GIVEN_ITSELF) continue;
        if (may_hide(type_of(g.expr))) tell_values(f, g.expr, to, &f->own->params[q->slot].behind);
        else if (g.locked || q->hides) {
            From *graph = graph_from(f->t, g.expr, NULL, NULL);
            for (ptrdiff_t k = 0; k < arrlen(graph); k++)
                if (graph[k].way.run && !graph[k].way.caught) (void)tell_run(f, &graph[k], to);
            arrfree(graph);
        }
        if (!q->hides) continue;
        From *from = origins_side(f->t, g.expr, NULL, false, g.locked ? SIDE_ANY : SIDE_IN);
        for (ptrdiff_t k = 0; k < arrlen(from); k++) {
            const int at = slot_from(f->params, &from[k]);
            if (at >= 0 && f->params[at].slot != q->slot)
                f->changed |= grown64(&f->own->params[f->params[at].slot].behind_hands, to);
            else if (of_global(&from[k]))
                tell_global(f, from[k].node, from[k].name, (Iron_BorrowGlobal){ .behind_hands = to });
        }
        arrfree(from);
    }
}

/* The function value `s` that it puts there: over what of its parameters? */
static void tell_gets_run(Found *f, const Iron_Node *global, const Send *s) {
    if (!may_hide(type_of(s->value))) return;
    Iron_TensorUse *uses = sent_uses(f->t, s);
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
        const From *from = uses[i].from;
        for (ptrdiff_t k = 0; k < arrlen(from); k++) {
            const int at = from[k].way.lock.root ? -1 : slot_from(f->params, &from[k]);
            if (at < 0 || f->params[at].hides || is_function(&from[k])) continue;
            Iron_BorrowGlobal g = { 0 };
            *(uses[i].write ? &g.gets_run : &g.gets_caught) = slot_bit(f->params[at].slot);
            tell_global(f, global, NULL, g);
        }
    }
    iron_tensors_uses_free(uses);
}

/* What it puts in the lock of a global, or sends on its channel. */
static void tell_move(Found *f, const Iron_Node *from, const char *name, const Iron_Node *to) {
    const Iron_BorrowMove m = { name ? name : name_of_global(from), name_of_global(to), from, to };
    if (m.from && m.to && from != to) f->changed |= iron_borrow_summary_tensor_move(f->own, &m, f->arena);
}

static void tell_gets(Found *f, const Iron_Node *global, const From *from) {
    for (ptrdiff_t k = 0; k < arrlen(from); k++) {
        if (of_global(&from[k]) && !from[k].way.run && !from[k].way.caught) tell_move(f, from[k].node, from[k].name, global);
        const int at = from[k].way.run || from[k].way.caught ? -1 : slot_from(f->params, &from[k]);
        if (at >= 0) tell_global(f, global, NULL, (Iron_BorrowGlobal){ .gets = slot_bit(f->params[at].slot) });
    }
}

static const Iron_Type *type_of_param(Iron_Tensors *t, const Iron_Node *d) {
    if (d->kind == IRON_NODE_PARAM) return ((const Iron_Param *)d)->resolved_type;
    const Iron_MethodDecl *md = d == t->decl && d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    return md && md->owner_sym ? md->owner_sym->type : NULL;
}

/* Has the type room for two locks with tensors? */
static int count_locks(const Iron_Type *t, int depth) {
    t = behind(t);
    if (!t || depth > 6 || !hides(t)) return 0;
    if (iron_sync_type(t)) return 1;
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl) return 2;
    int n = 0;
    for (int i = 0; n < 2 && i < t->object.decl->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)t->object.decl->fields[i];
        if (f) n += count_locks(f->resolved_type, depth + 1);
    }
    return n;
}

static bool has_many_locks(const Iron_Type *t, int depth) { return count_locks(t, depth) > 1; }

static void demands_of(Found *f);

/* A tensor made here that others can reach after it was put in a lock or sent,
 * and that the function uses without that lock: for the caller that is a use
 * of what is behind the lock, or was sent. */
static void tell_kept_use(Found *f, const Iron_TensorUse *u, const From *from) {
    if (u->sends) return;
    if (from->way.caught || (from->kind != FROM_CALL && from->kind != FROM_PARAM && from->kind != FROM_CHANNEL)) return;
    for (ptrdiff_t i = 0; i < arrlen(f->kept); i++) {
        const Kept *k = &f->kept[i];
        if ((!k->channel && (from->kind == FROM_PARAM || from->way.lock.root == k->to)) || !has_from(k->from, from)) continue;
        /* (two tensors that come out of one channel are told apart by their names) */
        if (from->kind == FROM_CHANNEL ? !names_after(f->t, own_name(k->value), k->at, u->at) : !comes_after(f->t, u->at, k->at, from))
            continue;
        if (!u->adds && is_renewed(f->t, own_name(k->value), k->at, u->at, from)) continue;
        const bool write = u->write || from->way.run;
        tell_behind(f, k->to, k->channel ? (write ? IRON_BORROW_TENSOR_WRITES_SENT : IRON_BORROW_TENSOR_USES_SENT)
                                         : (write ? IRON_BORROW_BEHIND_WRITES : IRON_BORROW_BEHIND_READS));
    }
}

/* Is what `k` keeps at the origin `x` the tensor that `e` is, too? */
static bool is_same_kept(Found *f, const Kept *k, const From *x, const Iron_Node *e, const From *of) {
    if (!has_from(of, x)) return false;
    if (x->kind == FROM_CALL) return true;
    const Iron_Node *d = x->kind == FROM_CHANNEL ? own_name(k->value) : NULL;
    return d && hmgeti(f->t->rebound, d) < 0 && own_name(e) == d;
}

/* A tensor made here, or received, that goes to two places. */
static void tell_kept(Found *f) {
    Iron_Tensors *t = f->t;
    Returns r = { t, NULL };
    Iron_Visitor v = { &r, returns_visit, NULL };
    if (arrlen(f->kept) && holds(t, result_type(t->decl))) iron_ast_walk((Iron_Node *)t->decl, &v);
    From **out = NULL;
    for (ptrdiff_t i = 0; i < arrlen(r.values); i++) arrput(out, origins_of(t, r.values[i]));
    for (ptrdiff_t i = 0; i < arrlen(f->kept); i++) {
        const Kept *a = &f->kept[i];
        for (ptrdiff_t k = 0; k < arrlen(a->from); k++) {
            const From *x = &a->from[k];
            if (x->kind != FROM_CALL && x->kind != FROM_CHANNEL) continue;
            bool two = false;
            for (ptrdiff_t m = 0; !two && m < arrlen(out); m++)
                two = is_same_kept(f, a, x, r.values[m], out[m]) &&
                      (is_within(t, a->at, r.values[m]) || follows(t, r.values[m], a->at));
            for (ptrdiff_t j = 0; !two && j < arrlen(f->kept); j++) {
                const Kept *b = &f->kept[j];
                two = b->to != a->to && is_same_kept(f, a, x, b->value, b->from) && !either_or(t, a->at, b->at) &&
                      !returns_before(t, a->at, b->at) && !returns_before(t, b->at, a->at);
            }
            /* (beside a lock, in what the caller gave: a list, a field) */
            for (ptrdiff_t q = 0; q < arrlen(f->params); q++) {
                const Iron_Node *d = f->params[q].decl;
                for (ptrdiff_t g = 0; d != a->to && g < arrlen(hmget(t->given, d)); g++) {
                    const Given in = hmget(t->given, d)[g];
                    if (!in.kept || in.locked || in.how != GIVEN_ITSELF || either_or(t, a->at, in.expr)) continue;
                    From *from = origins_of(t, in.expr);
                    if (is_same_kept(f, a, x, in.expr, from)) {
                        two = true;
                        tell_behind(f, d, IRON_BORROW_TENSOR_KEEPS_MADE);
                    }
                    arrfree(from);
                }
            }
            if (two) tell_behind(f, a->to, IRON_BORROW_TENSOR_KEEPS_MADE);
        }
        const From to = { .kind = FROM_CHANNEL, .node = a->to };
        if (a->channel && sent_twice(t, &to, &to))
            tell_behind(f, a->to, sent_twice_of(t, &to, &to, false) ? IRON_BORROW_TENSOR_SENDS_TWICE : IRON_BORROW_TENSOR_SENDS_EACH);
    }
    for (ptrdiff_t i = 0; i < arrlen(out); i++) arrfree(out[i]);
    arrfree(out);
    arrfree(r.values);
}

bool iron_tensors_infer(Iron_Tensors *t, Iron_BorrowSummary *own, Iron_Arena *arena) {
    bool any = false;
    Found f = { t, own, arena, params_of(t->decl, own, &any), false, NULL };
    const bool init = t->decl->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)t->decl)->is_init;
    f.kept = kept_of(&f);
    Iron_TensorUse *uses = NULL;
    body_uses(t, t->decl, NULL, 0, &uses);
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
        const From *from = uses[i].from;
        for (ptrdiff_t k = 0; k < arrlen(from); k++) {
            tell_use(&f, &uses[i], &from[k]);
            tell_kept_use(&f, &uses[i], &from[k]);
        }
        const Iron_Node **gave = (const Iron_Node **)uses[i].gave;
        for (ptrdiff_t k = 0; k < arrlen(gave); k++)
            tell_behind(&f, gave[k], uses[i].write ? IRON_BORROW_TENSOR_WRITES_RUN : IRON_BORROW_TENSOR_USES_RUN);
    }
    iron_tensors_uses_free(uses);
    for (ptrdiff_t q = 0; q < arrlen(f.params); q++)
        if (!init && f.params[q].hides && has_many_locks(type_of_param(t, f.params[q].decl), 0) && has_twin_locks(t, f.params[q].decl))
            f.changed |= grown32(&own->params[f.params[q].slot].behind, IRON_BORROW_TENSOR_LOCKS_TANGLED);
    for (ptrdiff_t i = 0; i < hmlen(t->given); i++)
        if (is_global(t->given[i].key)) (void)has_twin_locks(t, t->given[i].key);
    for (ptrdiff_t i = 0; i < hmlen(t->twin_locks); i++)
        if (t->twin_locks[i].value && is_global(t->twin_locks[i].key))
            tell_global(&f, t->twin_locks[i].key, NULL, (Iron_BorrowGlobal){ .behind = IRON_BORROW_TENSOR_LOCKS_TANGLED });
    tell_kept(&f);
    if (!init) tell_result(&f);
    else tell_made(&f);
    tell_graph(&f);
    for (ptrdiff_t q = 0; q < arrlen(f.params); q++) tell_stores(&f, &f.params[q]);
    for (ptrdiff_t i = 0; i < hmlen(t->relocked); i++) {
        const Iron_Node *d = t->relocked[i].key;
        const int q = slot_of_decl(f.params, d);
        if (q >= 0) f.changed |= grown32(&own->params[f.params[q].slot].behind, IRON_BORROW_TENSOR_RELOCKS);
        else if (is_global(d)) tell_global(&f, d, NULL, (Iron_BorrowGlobal){ .behind = IRON_BORROW_TENSOR_RELOCKS });
    }
    for (ptrdiff_t i = 0; i < hmlen(t->given); i++) {
        const Iron_Node *d = t->given[i].key;
        if (!is_global(d)) continue;
        for (ptrdiff_t k = 0; k < arrlen(hmget(t->given, d)); k++) {
            const Given g = hmget(t->given, d)[k];
            if (g.how == GIVEN_GLOBAL) tell_move(&f, g.expr, g.global, d);
            /* (a callee put a function value over it there) */
            if (g.how == GIVEN_RUN || g.how == GIVEN_RUN_LOCKED || g.how == GIVEN_CAUGHT || g.how == GIVEN_CAUGHT_LOCKED) {
                From *of = origins_of(t, g.expr);
                for (ptrdiff_t j = 0; j < arrlen(of); j++) {
                    const int at = slot_from(f.params, &of[j]);
                    Iron_BorrowGlobal x = { 0 };
                    if (at < 0) continue;
                    *(g.how == GIVEN_RUN || g.how == GIVEN_RUN_LOCKED ? &x.gets_run : &x.gets_caught) = slot_bit(f.params[at].slot);
                    tell_global(&f, d, NULL, x);
                }
                arrfree(of);
            }
            if (!g.locked || g.how != GIVEN_ITSELF) continue;
            From *from = origins_of(t, g.expr);
            tell_gets(&f, d, from);
            arrfree(from);
            tell_gets_run(&f, d, &(Send){ .value = g.expr, .at = g.expr, .how = GIVEN_ITSELF });
        }
    }
    read_sends(t);
    for (ptrdiff_t i = 0; i < arrlen(t->sends); i++) {
        const Iron_Node *channel = t->sends[i].channel;
        if (channel && is_global(channel)) {
            if (t->sends[i].how == GIVEN_ITSELF) tell_gets(&f, channel, t->sends[i].from);
            tell_gets_run(&f, channel, &t->sends[i]);
        }
        From to = { .kind = FROM_CHANNEL, .node = channel };
        const int q = channel ? slot_from(f.params, &to) : -1;
        if (q >= 0 && t->sends[i].how == GIVEN_ITSELF && may_hide(type_of(t->sends[i].value))) {
            uint32_t gains = 0;
            tell_values(&f, t->sends[i].value, slot_bit(f.params[q].slot), &gains);
        }
        /* (a hook that a callee left on what the loss was computed from) */
        if (q >= 0 && t->sends[i].how == GIVEN_ITSELF && !may_hide(type_of(t->sends[i].value))) {
            const From *graph = sent_from(t, i, true);
            for (ptrdiff_t k = 0; k < arrlen(graph); k++)
                if (graph[k].way.run && !graph[k].way.caught) (void)tell_run(&f, &graph[k], slot_bit(f.params[q].slot));
        }
        const bool itself = t->sends[i].how == GIVEN_ITSELF || t->sends[i].how == GIVEN_GLOBAL;
        for (ptrdiff_t k = 0; q >= 0 && itself && k < arrlen(t->sends[i].from); k++) {
            const From *x = &t->sends[i].from[k];
            if (of_global(x) && !x->way.run && !x->way.caught)
                tell_global(&f, x->node, x->name, (Iron_BorrowGlobal){ .behind_hands = slot_bit(f.params[q].slot) });
            const int at = (x->way.run || x->way.caught) && !is_function(x) ? -1 : slot_from(f.params, x);
            if (at >= 0 && at != q)
                f.changed |= grown64(&own->params[f.params[at].slot].behind_hands, slot_bit(f.params[q].slot));
        }
    }
    demands_of(&f);
    for (ptrdiff_t i = 0; i < arrlen(f.kept); i++) arrfree(f.kept[i].from);
    arrfree(f.kept);
    arrfree(f.params);
    return f.changed;
}

/* ── What the caller must see to ─────────────────────────────────────────── */

/* Would the two be of one storage if the caller gave the function one that
 * makes them so? Then its summary asks the caller for another. */
static bool turns_end(Iron_Tensors *t, const Iron_Node *start, const Iron_Node *loop) {
    /* (the tasks of one run of `loop` are over before the next run of it) */
    const Iron_Node *outer = loop_around(t, loop), *block = NULL;
    Handle h;
    if (!outer || start == loop) return true;
    return start->kind == IRON_NODE_SPAWN && handle_ends(t, start, &block, &h) && block && is_within(t, block, outer);
}

static void assume(Found *f, const Iron_TensorUse *a, const Iron_TensorUse *b, const Iron_Node *start, const Iron_Node *loop) {
    const From *fa = a->from, *fb = b->from;
    for (ptrdiff_t i = 0; i < arrlen(fa); i++) {
        const int at = slot_from(f->params, &fa[i]);
        Iron_BorrowParamSummary *p = at >= 0 ? &f->own->params[f->params[at].slot] : NULL;
        for (ptrdiff_t k = 0; p && k < arrlen(fb); k++) {
            if ((a->write || b->write) && two_sides(&fa[i], &fb[k]) && same_from(&fa[i], &fb[k]) && has_sides(f->t, &fa[i]))
                f->changed |= grown32(&p->behind, IRON_BORROW_TENSOR_APART);
            /* (which of its locks it was is not said) */
            const int locks = (a->write || b->write || a->adds || b->adds) && same_lock(&fa[i].way.lock, &fb[k].way.lock) &&
                              some_lock(&fa[i], &fb[k]) ? slot_of_decl(f->params, fa[i].way.lock.root) : -1;
            if (locks >= 0 && has_many_locks(type_of_param(f->t, f->params[locks].decl), 0))
                f->changed |= grown32(&f->own->params[f->params[locks].slot].behind, IRON_BORROW_TENSOR_LOCKS_APART);
            if (!a->runs || !may_be_one(f->t, &fa[i], a->at, &fb[k], b->at, start, loop)) continue;
            const int other = slot_from(f->params, &fb[k]);
            if (other >= 0) f->changed |= grown64(&p->beside, slot_bit(f->params[other].slot));
            else if (of_global(&fb[k]))
                tell_global(f, fb[k].node, fb[k].name, (Iron_BorrowGlobal){ .beside = slot_bit(f->params[at].slot) });
        }
    }
    if (!a->given_to || a->write || b->runs) return;   /* (`beside` is for what it runs) */
    Iron_TensorUse w = *a;
    w.write = true;
    if (!uses_clash(f->t, &w, b, start, loop)) return;
    /* Two parameters, or two elements of a list, are one only for some callers. */
    const bool turns = loop && turns_end(f->t, start, loop);
    bool each = true;
    for (ptrdiff_t i = 0; each && i < arrlen(fa); i++)
        for (ptrdiff_t k = 0; each && k < arrlen(fb); k++) {
            if (!may_be_one(f->t, &fa[i], a->at, &fb[k], b->at, start, loop)) continue;
            each = fa[i].kind == FROM_PARAM && fb[k].kind == FROM_PARAM &&
                   (fa[i].node != fb[k].node || (turns && fa[i].way.each == loop && fb[k].way.each == loop));
        }
    From *from = NULL;
    (void)value_changes_given(f->t, a->given_to, &from);
    for (ptrdiff_t i = 0; i < arrlen(from); i++) {
        const int at = slot_from(f->params, &from[i]);
        if (at >= 0)
            f->changed |= grown32(&f->own->params[f->params[at].slot].behind,
                                  each ? IRON_BORROW_TENSOR_READS_EACH : IRON_BORROW_TENSOR_READS_GIVEN);
    }
    arrfree(from);
}

bool iron_tensors_assume(Iron_Tensors *t, const Iron_TensorUse *a, const Iron_TensorUse *b, const Iron_Node *start,
                         const Iron_Node *code, Iron_BorrowSummary *own, Iron_Arena *arena) {
    if (uses_clash(t, a, b, start, turns_between(t, start, code))) return false; /* (it is refused where it is) */
    bool any = false;
    Found f = { t, own, arena, params_of(t->decl, own, &any), false, NULL };
    assume(&f, a, b, start, turns_between(t, start, code));
    assume(&f, b, a, start, turns_between(t, start, code));
    arrfree(f.params);
    return f.changed;
}

/* What the function does with `e` where it is used as it is. */
static Iron_TensorUse *plain_uses(Iron_Tensors *t, const Iron_Node *n, const Iron_Node *e) {
    Iron_TensorUse *uses = NULL;
    add_told_use(t, n, e, false, &uses);
    return uses;
}

/* Do two uses of the call clash, whose callee makes them at once? */
static bool at_once(Iron_Tensors *t, const Iron_TensorUse *a, const Iron_TensorUse *b, const Iron_TensorUse **hit) {
    for (ptrdiff_t i = 0; i < arrlen(a); i++)
        for (ptrdiff_t k = 0; k < arrlen(b); k++)
            if (uses_clash(t, &a[i], &b[k], NULL, NULL)) {
                *hit = a[i].write ? &a[i] : &b[k];
                return true;
            }
    return false;
}

/* Is each element of the list `e` a tensor of its own? */
static bool elements_apart(Iron_Tensors *t, const Iron_Node *e, int depth) {
    if (!e || depth > 8) return false;
    if (e->kind == IRON_NODE_IDENT) return list_apart(t, decl_of(e), type_of(e));
    if (e->kind == IRON_NODE_FIELD_ACCESS) return elements_apart(t, part_of(t, (const Iron_FieldAccess *)e, false), depth + 1);
    if (e->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
        return mc->method && strcmp(mc->method, "copy") == 0 && elements_apart(t, mc->object, depth + 1);
    }
    if (e->kind != IRON_NODE_ARRAY_LIT) return false;
    const Iron_ArrayLit *l = (const Iron_ArrayLit *)e;
    const Iron_Node **made = NULL;
    bool apart = true;
    for (int i = 0; apart && i < l->element_count; i++) {
        From *from = origins_of(t, l->elements[i]);
        const ptrdiff_t before = arrlen(made);
        for (ptrdiff_t k = 0; apart && k < arrlen(from); k++) {
            apart = from[k].kind == FROM_CALL && !from[k].way.list && !from[k].way.turn;
            for (ptrdiff_t m = 0; apart && m < before; m++) apart = made[m] != from[k].node;
            arrput(made, from[k].node);
        }
        arrfree(from);
    }
    arrfree(made);
    return apart;
}

/* A list, or an object with one, that this function was given as it is. */
static bool is_param_list(Iron_Tensors *t, const Iron_Node *e) {
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_METHOD_CALL)) {
        const Iron_MethodCallExpr *mc = e->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)e : NULL;
        if (mc && !(mc->method && strcmp(mc->method, "copy") == 0)) return false;
        e = mc ? mc->object : ((const Iron_FieldAccess *)e)->object;
    }
    const Iron_Node *d = decl_of(e);
    if (!d || hmgeti(t->assigned, d) >= 0) return false;
    if (d == t->decl || own_param(t, d)) return true;
    /* (`val us = ws.copy()`) */
    return d->kind == IRON_NODE_VAL_DECL && !is_global(d) && init_of(d) && is_param_list(t, init_of(d));
}

/* Has an object of the type a list of tensors? */
static bool lists_in(Iron_Tensors *t, const Iron_Type *type, int depth) {
    if (type && type->kind == IRON_TYPE_NULLABLE) type = type->nullable.inner;
    type = behind(type);
    if (!type || depth > 4 || type->kind != IRON_TYPE_OBJECT || !type->object.decl || iron_sync_type(type) ||
        iron_origin_is_standard(type->object.decl->span.filename))
        return false;
    for (int i = 0; i < type->object.decl->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)type->object.decl->fields[i];
        if (f && holds(t, f->resolved_type) && (list_depth(f->resolved_type) || lists_in(t, f->resolved_type, depth + 1))) return true;
    }
    return false;
}

/* `val b = Batch([w, x])`: is each element of the lists in `b` another tensor? */
static bool parts_apart(Iron_Tensors *t, const Iron_Node *e) {
    const Iron_Node *d = decl_of(e);
    if (d) e = d->kind == IRON_NODE_VAL_DECL && hmgeti(t->assigned, d) < 0 && !is_global(d) ? init_of(d) : NULL;
    if (e && e->kind == IRON_NODE_RC) e = ((const Iron_RcExpr *)e)->inner;
    if (!e || !is_call(e)) return false;
    Call c;
    call_of(t, e, &c);
    bool apart = c.makes;
    for (ptrdiff_t i = 0; apart && i < arrlen(c.args); i++) {
        const Iron_Type *type = type_of(c.args[i].expr);
        if (!holds(t, type)) continue;
        if (list_depth(type)) apart = elements_apart(t, c.args[i].expr, 0);
        else if (lists_in(t, type, 0)) apart = false;
    }
    arrfree(c.args);
    return apart;
}

/* Is every tensor that the call is given another one? `*given`: when not,
 * only because parameters of this function may be one. */
static bool args_apart(Iron_Tensors *t, const Call *c, bool up, bool *given) {
    bool apart = true, certain = false;
    for (ptrdiff_t k = 0; k < arrlen(c->args); k++) {
        const Iron_Type *type = type_of(c->args[k].expr);
        if (!holds(t, type) || (type && type->kind == IRON_TYPE_FUNC)) continue;
        From *a = origins_of(t, c->args[k].expr);
        if (list_depth(type) && !elements_apart(t, c->args[k].expr, 0)) {
            bool ours = up && arrlen(a);
            for (ptrdiff_t i = 0; ours && i < arrlen(a); i++) ours = a[i].kind == FROM_PARAM && !a[i].way.nth;
            if (!ours || !is_param_list(t, c->args[k].expr)) certain = true;
            apart = false;
        } else if (!list_depth(type) && lists_in(t, type, 0) && !parts_apart(t, c->args[k].expr)) {
            if (!up || !is_param_list(t, c->args[k].expr)) certain = true;
            apart = false;
        }
        for (ptrdiff_t m = k + 1; m < arrlen(c->args); m++) {
            const Iron_Type *other = type_of(c->args[m].expr);
            if (!holds(t, other) || (other && other->kind == IRON_TYPE_FUNC)) continue;
            From *b = origins_of(t, c->args[m].expr);
            for (ptrdiff_t i = 0; i < arrlen(a); i++)
                for (ptrdiff_t j = 0; j < arrlen(b); j++) {
                    if (same_from(&a[i], &b[j])) certain = true;
                    else if (a[i].kind == FROM_CALL || b[j].kind == FROM_CALL) continue;
                    apart = false;
                }
            arrfree(b);
        }
        arrfree(a);
    }
    *given = !apart && !certain;
    return apart;
}

/* Two parameters are put in two locks that the callee uses at once: whoever
 * calls this function sees whether they are one tensor. */
static void tell_put_apart(Found *f, const Fill *fill) {
    for (ptrdiff_t i = 0; i < arrlen(fill->all); i++)
        for (ptrdiff_t k = i + 1; k < arrlen(fill->all); k++) {
            const Filled *a = &fill->all[i], *b = &fill->all[k];
            if (same_lock(&a->lock, &b->lock)) continue;
            for (ptrdiff_t p = 0; p < arrlen(a->from); p++)
                for (ptrdiff_t q = 0; q < arrlen(b->from); q++) {
                    if (a->from[p].kind != FROM_PARAM || b->from[q].kind != FROM_PARAM || a->from[p].node == b->from[q].node ||
                        has_sides(f->t, &a->from[p]) || has_sides(f->t, &b->from[q]))
                        continue;
                    tell_behind(f, a->from[p].node, IRON_BORROW_TENSOR_PUT_APART);
                    tell_behind(f, b->from[q].node, IRON_BORROW_TENSOR_PUT_APART);
                }
        }
}

#define DEMANDS (IRON_BORROW_TENSOR_APART | IRON_BORROW_TENSOR_READS_GIVEN | IRON_BORROW_TENSOR_READS_EACH | \
                 IRON_BORROW_TENSOR_LOCKS_APART | IRON_BORROW_TENSOR_PUT_APART)

/* What the call `n` needs of its arguments: does one of them break it
 * (`d`)? And what of it is up to the caller of this function (`f`)? */
static bool demand_of(Iron_Tensors *t, const Iron_Node *n, Call c, Found *f, Iron_TensorDemand *d) {
    bool broken = false;
    for (ptrdiff_t i = 0; c.told && !broken && i < arrlen(c.args); i++) {
        const Iron_BorrowParamSummary *p = c.args[i].p;
        const Iron_Node *e = c.args[i].expr;
        uint64_t globals = 0;
        for (int g = 0; g < c.s->tensor_global_count; g++) globals |= c.s->tensor_globals[g].beside & slot_bit(c.args[i].slot);
        if (!p || !(globals || p->beside || (p->behind & DEMANDS))) continue;
        d->at = e;
        d->callee = c.decl;
        if (p->behind & IRON_BORROW_TENSOR_APART) {
            int own = -1;
            const Param *params = f ? f->params : NULL;
            if (tangled(t, e, params, &own)) {
                d->what = IRON_DEMAND_APART;
                broken = true;
            } else if (own >= 0) {
                f->changed |= grown32(&f->own->params[params[own].slot].behind, IRON_BORROW_TENSOR_APART);
            }
        }
        if (!broken && (p->behind & IRON_BORROW_TENSOR_LOCKS_APART)) {
            Fill fill = { .t = t };
            fill_of(&fill, e, false);
            const int own = f ? slot_of_decl(f->params, root_decl(e)) : -1;
            if (f) tell_put_apart(f, &fill);
            broken = twins_in(&fill) || (root_decl(e) && has_many_locks(type_of(e), 0) && has_twin_locks(t, root_decl(e)));
            if (broken) d->what = IRON_DEMAND_LOCKS_APART;
            else if (own >= 0) f->changed |= grown32(&f->own->params[f->params[own].slot].behind, IRON_BORROW_TENSOR_LOCKS_APART);
        }
        for (ptrdiff_t k = i + 1; !broken && (p->behind & IRON_BORROW_TENSOR_PUT_APART) && k < arrlen(c.args); k++) {
            if (!c.args[k].p || !(c.args[k].p->behind & IRON_BORROW_TENSOR_PUT_APART)) continue;
            From *a = origins_of(t, e), *b = origins_of(t, c.args[k].expr);
            for (ptrdiff_t x = 0; x < arrlen(a); x++)
                for (ptrdiff_t y = 0; y < arrlen(b); y++) {
                    const int pa = f ? slot_from(f->params, &a[x]) : -1, pb = f ? slot_from(f->params, &b[y]) : -1;
                    if (same_from(&a[x], &b[y]) && a[x].kind != FROM_CHANNEL && a[x].kind != FROM_UNKNOWN && !picked_apart(&a[x], &b[y]))
                        broken = true;
                    else if (pa >= 0 && pb >= 0 && pa != pb) {
                        tell_behind(f, a[x].node, IRON_BORROW_TENSOR_PUT_APART);
                        tell_behind(f, b[y].node, IRON_BORROW_TENSOR_PUT_APART);
                    }
                }
            arrfree(a);
            arrfree(b);
            if (broken) d->what = IRON_DEMAND_PUT_APART;
        }
        if (!broken && (p->behind & IRON_BORROW_TENSOR_READS_GIVEN)) {
            From *from = NULL;
            broken = value_changes_given(t, e, &from);
            if (broken) d->what = IRON_DEMAND_READS_GIVEN;
            for (ptrdiff_t k = 0; f && k < arrlen(from); k++) {
                const int at = slot_from(f->params, &from[k]);
                if (at >= 0) f->changed |= grown32(&f->own->params[f->params[at].slot].behind, IRON_BORROW_TENSOR_READS_GIVEN);
            }
            arrfree(from);
        }
        if (!broken && (p->behind & IRON_BORROW_TENSOR_READS_EACH)) {
            bool given = false;    /* (it is up to the caller of this function) */
            const bool apart = args_apart(t, &c, f != NULL, &given);
            From *from = NULL;
            broken = !apart && value_changes_given(t, e, &from) && !(f && given);
            if (broken) d->what = IRON_DEMAND_READS_GIVEN;
            for (ptrdiff_t k = 0; !apart && f && k < arrlen(from); k++) {
                const int at = slot_from(f->params, &from[k]);
                if (at >= 0)
                    f->changed |= grown32(&f->own->params[f->params[at].slot].behind,
                                          given ? IRON_BORROW_TENSOR_READS_EACH : IRON_BORROW_TENSOR_READS_GIVEN);
            }
            arrfree(from);
        }
        if (broken || !(p->beside || globals)) continue;
        Iron_TensorUse *run = NULL;
        used_nothing(t);
        /* (what it does with what it is given: READS_GIVEN) */
        const Iron_Node *asked = t->asked, *lambda = lambda_of(e);
        if (lambda && lambda->kind == IRON_NODE_LAMBDA) t->asked = lambda;
        Iron_FieldAccess field;
        run_uses(t, runs_of(&field, p, e), n, 1, &run);
        t->asked = asked;
        Iron_TensorUse *runs = NULL;    /* two runs of it */
        for (ptrdiff_t k = 0; k < arrlen(run); k++) {
            From *from = NULL;
            for (ptrdiff_t m = 0; m < arrlen(run[k].from); m++)
                if (!made_by_run(t, &((const From *)run[k].from)[m], e)) arrput(from, ((const From *)run[k].from)[m]);
            Iron_TensorUse u = run[k];
            u.from = from;
            u.gave = NULL;
            if (arrlen(from)) arrput(runs, u);
            else arrfree(from);
        }
        for (ptrdiff_t k = 0; !broken && k < arrlen(c.args) + (globals ? c.s->tensor_global_count : 0); k++) {
            Iron_TensorUse *other = NULL;
            const bool self = k == i;
            if (k < arrlen(c.args)) {
                if (!(p->beside & slot_bit(c.args[k].slot))) continue;
                other = plain_uses(t, n, c.args[k].expr);
                if (!self && c.args[k].p && (c.args[k].p->behind & (IRON_BORROW_TENSOR_RUNS | IRON_BORROW_TENSOR_RUNS_LOCKED)))
                    run_uses(t, c.args[k].expr, n, 1, &other);
            } else {
                const Iron_BorrowGlobal *g = &c.s->tensor_globals[k - arrlen(c.args)];
                if (!g->decl || !(g->beside & slot_bit(c.args[i].slot))) continue;
                Origins o = { .t = t };
                hidden_global(&o, g);
                hmfree(o.met);
                put_use(&other, n, g->name, false, o.found);
            }
            const Iron_TensorUse *hit = NULL;
            broken = at_once(t, run, other, &hit) || (self && at_once(t, runs, runs, &hit));
            if (broken) {
                d->what = IRON_DEMAND_BESIDE;
                d->name = hit->name;
            } else if (f) {
                for (ptrdiff_t x = 0; x < arrlen(run); x++)
                    for (ptrdiff_t y = 0; y < arrlen(self ? run : other); y++)
                        assume(f, &run[x], self ? &run[y] : &other[y], n, NULL);
            }
            iron_tensors_uses_free(other);
        }
        iron_tensors_uses_free(run);
        iron_tensors_uses_free(runs);
    }
    return broken;
}

/* The call as one of `decl`, which it runs as a value with the arguments from `first` on, but `skip`. */
static Call call_as(Iron_Tensors *t, const Iron_Node *decl, const Call *c, ptrdiff_t first, ptrdiff_t skip) {
    Call as = { .decl = decl, .s = iron_borrow_summary_of(t->table, decl) };
    as.told = as.s && !as.s->incomplete;
    for (ptrdiff_t i = first, p = 0; as.told && i < arrlen(c->args) && p < as.s->param_count; i++) {
        if (i == skip) continue;
        const int slot = iron_borrow_summary_slot(as.s, decl, (int)p++);
        arrput(as.args, ((Arg){ c->args[i].expr, slot >= 0 ? iron_borrow_summary_param(as.s, slot) : NULL, slot }));
    }
    return as;
}

static bool demand(Iron_Tensors *t, const Iron_Node *n, Found *f, Iron_TensorDemand *d) {
    if (!is_call(n)) return false;
    Call c;
    call_of(t, n, &c);
    bool broken = demand_of(t, n, c, f, d);
    if (!broken && c.by_value && c.runs && c.runs->kind == IRON_NODE_FUNC_DECL) {
        Call as = call_as(t, c.runs, &c, c.recv ? 1 : 0, -1);
        broken = demand_of(t, n, as, f, d);
        arrfree(as.args);
    }
    /* `call(both, f)`: it runs `both` with the rest of what it is given. */
    for (ptrdiff_t i = 0; !broken && i < arrlen(c.args); i++) {
        const Iron_Node *g = lambda_of(c.args[i].expr);
        if (!g || g->kind != IRON_NODE_FUNC_DECL || arrlen(c.args) < 2) continue;
        Call as = call_as(t, g, &c, 0, i);
        broken = demand_of(t, n, as, f, d);
        arrfree(as.args);
    }
    arrfree(c.args);
    return broken;
}

typedef struct { Found *f; } Demands;

static bool demands_visit(Iron_Visitor *v, Iron_Node *n) {
    Demands *d = v->ctx;
    Iron_TensorDemand ignored = { 0 };
    (void)demand(d->f->t, n, d->f, &ignored);
    return true;
}

static void demands_of(Found *f) {
    Demands d = { f };
    Iron_Visitor v = { &d, demands_visit, NULL };
    iron_ast_walk((Iron_Node *)f->t->decl, &v);
}

bool iron_tensors_demand(Iron_Tensors *t, const Iron_Node *n, Iron_TensorDemand *d) {
    memset(d, 0, sizeof(*d));
    return demand(t, n, NULL, d);
}

bool iron_tensors_demands(const Iron_BorrowSummary *s) {
    for (int i = 0; s && i < s->param_count; i++)
        if (s->params[i].beside || (s->params[i].behind & DEMANDS)) return true;
    for (int i = 0; s && i < s->tensor_global_count; i++)
        if (s->tensor_globals[i].beside) return true;
    return false;
}
