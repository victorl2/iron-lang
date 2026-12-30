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
 * A read through a handle is followed the same way (#3852). With it goes
 * the way from the value asked about to the handle that is read
 * (`Handles.way`), so that a summary says which of the handles in a
 * parameter, or in a global, the function reads through and which it
 * leaves alone. Where the way is lost, the name of the object is kept.
 *
 * What a function value leads to is what it returns when it is called
 * (#3699). `k().v = 3` and `f(k())`, for a parameter `k`, are facts of that
 * parameter, `writes-shared(k)` and `hands-part(k>f)`: the caller, who knows
 * the function it gave, reads them as facts of what that one returns
 * (`ask_function`).
 *
 * Which function a value is has one answer, which every fact asks (`fns_in`,
 * #4022): the functions the code shows it to be, the parameters it came in,
 * whose caller knows, and for the rest every function of its type that the
 * program uses as a value. What a function value captured is not asked about: the
 * body of a lambda is read where it is written.
 *
 * A lock, a channel or an atomic orders its users: what comes out of one is
 * no object of the parameter or the global that leads to it (I4), so two
 * tasks that read one channel do not meet. What comes out of a channel is an
 * object of whoever sent it all the same, who may have put it in a global
 * (#3898). It is followed to the channel, and is a fact of its own there
 * (`received`, `receives`). A channel of the function gives back what the
 * function sends on it. */

#include "lexer/lexer.h"
#include "analyzer/borrow_handles.h"
#include "analyzer/borrow_runs.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/channel_methods.h"
#include "analyzer/list_ownership.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdio.h>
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
    const char              *field;    /* VALUE_INTO: the first field on the way there; NULL: any */
    bool                     shared;   /* VALUE_INTO: a handle or a pointer is on the way there */
    bool                     sent;     /* VALUE_INTO: on a channel there */
    bool                     held;     /* VALUE_INTO: in a lock there */
    bool                     channel;  /* only the channels in `expr` are */
    bool                     received; /* what came out of a channel in `expr`, not `expr` itself */
    bool                     received_global;   /* what came out of one of a global; `expr` is NULL */
    bool                     sent_global;       /* a callee sent an object of a global there; `expr` is NULL */
    bool                     kept;     /* VALUE_INTO: in a lock or a channel there (Handles.ended) */
    bool                     any_function; /* a callee may have put a function there; `expr` is NULL */
    bool                     to_value; /* VALUE_INTO: given to a function value, which may keep it: it is not that function */
    int                      seq;      /* where it is given, in the order of the walk */
} Value;

/* A node with statements under it, as the numbers of its first node and of
 * the first one after it. */
typedef enum { SCOPE_PLAIN, SCOPE_LOOP, SCOPE_LATER } ScopeKind;   /* LATER: a closure or a `defer` */
typedef struct { const Iron_Node *node; ScopeKind kind; int start, end, up; } Scope;

typedef struct { const Iron_Node *key; Value *value; } ValueMap;
typedef struct { const Iron_Type *key; bool value; } TypeMemo;

typedef enum { ASK_ITSELF, ASK_WITHIN, ASK_STORAGE } Ask;
typedef struct {
    const Iron_Node *decl;
    const char      *name, *field;
    const char      *way;
    int              ask, seq;
    const void      *object;        /* of READ_ALL: whose reads the question is for */
    const char      *object_name;
} SeenKey;
typedef struct { SeenKey key; int value; } SeenMap;

/* Where a handle came from. */
typedef struct {
    int                      slot;     /* a parameter, or -1: a global */
    uint8_t                  shared;   /* of a parameter: IRON_BORROW_SHARED_*, 0 for its own storage */
    const Iron_BorrowGlobal *global;
    const char              *way;      /* of a read: from the parameter to the handle */
    bool                     received; /* out of a channel there (`global` is NULL) */
} Origin;

typedef struct { char *key; int value; } WayMap;
typedef struct { const Iron_Node *key; int value; } DeclSet;

/* `object` leads to what is sent (NULL: an object of a global), and `channel` to
 * the channel (NULL: that of a global). */
typedef struct { const Iron_Node *object, *channel; } Sent;
typedef struct { const Iron_Node *call; int seq; } ValueCall;

typedef struct {
    const Iron_Node            *decl;
    const Iron_BorrowSummaries *table;
    Iron_BorrowSummary         *own;     /* NULL when only the writes are asked for */
    Iron_BorrowHandleWrite      write;
    const Iron_BorrowGivenUses *uses;    /* asked for what the calls use, or NULL */
    void                       *write_ctx;
    Iron_Arena                 *arena;
    ValueMap                   *values;  /* stb_ds */
    const Iron_Node           **returns; /* stb_ds */
    int                        *return_seqs; /* stb_ds, beside `returns` */
    const Iron_Node           **bodies;  /* stb_ds: closures around the node */
    Scope                      *scopes;  /* stb_ds, in the order they start */
    int                         scope;   /* the one around the node, or -1 */
    int                         seq;     /* the number of the node met */
    TypeMemo                   *carries; /* stb_ds */
    Iron_BorrowGlobal         **named;   /* stb_ds: globals named in the body */
    /* The question being answered. */
    const void                 *object;  /* the declaration of the object written, or NULL */
    SeenMap                    *seen;    /* stb_ds */
    Origin                     *found;   /* stb_ds */
    int                         now;     /* where the question is asked; NOWHERE: order is not looked at */
    int                         asked;   /* the same, of the value being read */
    const Iron_Node            *at;      /* the write being looked at */
    /* Asked is what a value held when it ended: that of a lock or a channel
     * is what the function put in it. */
    bool                        ended;
    /* Of a read: from the value being asked about to the handle that is
     * read, as in a summary (`shared_reads`). NULL: a write, or what is
     * handed on. The strings are the keys of `ways`, one of each. */
    const char                 *way;
    bool                        received;     /* asked is what came out of a channel in the value */
    bool                        only_received; /* asked is what is in a lock of the value, or what a function
                                                * value returns: nothing but what came out of a channel counts */
    WayMap                     *ways;    /* stb_ds */
    const char                 *object_name;  /* of the object read; "" when it is not known */
    /* A read is asked with the order of the statements for as long as the
     * reads of the function have not met this many bindings together. After
     * that the order is left out, which only finds more, and what one read
     * has met is not met again by the next. */
#define READ_STEPS_MAX 20000
    int                         read_steps;
    SeenMap                    *seen_all;    /* stb_ds */
    /* The locals that may hold something of a parameter or a global: what
     * is read through any other is an object made here. */
    DeclSet                    *given;   /* stb_ds */
    bool                        lambda;  /* `decl` is the code of a lambda */
    DeclSet                    *inside;  /* stb_ds: of the code of a lambda, the nodes in it */
    bool                        changed;
    Sent                       *sent;    /* stb_ds */
    /* The calls that may run a function value, and the numbers of their nodes. */
    ValueCall                  *value_calls;   /* stb_ds */
    TypeMemo                   *may_run; /* stb_ds */
} Handles;

/* A task (`val t = spawn ...`) stands among the values but is a statement:
 * it has no type. */
static const Iron_Type *type_of(const Iron_Node *e) {
    return e && e->kind != IRON_NODE_SPAWN ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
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

/* A channel, or a handle to one. */
static bool is_channel(const Iron_Type *t) {
    t = behind(t);
    return orders(t) && strcmp(t->object.decl->name, "Channel") == 0;
}

/* Is a value of the type a channel that may carry objects, or does it lead to
 * one? True for what does not show it: an interface value, a type
 * parameter. */
static bool channel_in(const Iron_Type *t, Iron_TypeSeen *seen, int depth) {
    t = bare(t);
    if (!t) return false;
    if (depth > 64) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC: return channel_in(behind(t), seen, depth + 1);
        case IRON_TYPE_PTR:   return channel_in(t->ptr.pointee, seen, depth + 1);
        case IRON_TYPE_VIEW:  return channel_in(t->view.elem, seen, depth + 1);
        case IRON_TYPE_ARRAY: return channel_in(t->array.elem, seen, depth + 1);
        case IRON_TYPE_INTERFACE: case IRON_TYPE_GENERIC_PARAM: return true;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (channel_in(t->tuple.elem_types[i], seen, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!iron_type_enter(seen, t)) return false;
            for (int v = 0; t->enu.decl && t->enu.variant_payload_types && v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    if (channel_in(t->enu.variant_payload_types[v][k], seen, depth + 1)) return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (is_channel(t)) return !t->object.elem || !iron_borrow_type_inert(t->object.elem);
            if (!od || !iron_type_enter(seen, t)) return false;
            if (channel_in(t->object.elem, seen, depth + 1) || channel_in(t->object.elem2, seen, depth + 1)) return true;
            for (int i = 0; !iron_sync_type(t) && i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && channel_in(f->resolved_type ? f->resolved_type : f->field_type_cached, seen, depth + 1)) return true;
            }
            return false;
        }
        default: return false;
    }
}

static bool leads_to_channel(const Iron_Type *t) {
    Iron_TypeSeen seen;
    iron_seen_init(&seen);
    bool yes = channel_in(t, &seen, 0);
    iron_seen_free(&seen);
    return yes;
}

bool iron_borrow_type_has_channel(const Iron_Type *t) { return leads_to_channel(t); }

/* What a call of a function value of the type gives; NULL for another type
 * and for a function that gives nothing. */
static const Iron_Type *given_back(const Iron_Type *t) {
    t = bare(t);
    t = t && t->kind == IRON_TYPE_FUNC ? t->func.return_type : NULL;
    return t && t->kind != IRON_TYPE_VOID ? t : NULL;
}

/* May a value of the type be, or lead to, a handle that is followed? A
 * function value leads to what it returns. */
static bool carries(Handles *h, const Iron_Type *t) {
    bool function = given_back(t) != NULL;
    while (given_back(t)) t = given_back(t);
    if (!t) return false;
    /* A pointer that a function gives leads to its storage, whatever that is. */
    if (function && is_pointer(t)) {
        while (is_pointer(t)) t = bare(t)->kind == IRON_TYPE_PTR ? bare(t)->ptr.pointee : bare(t)->view.elem;
        return h->received || h->only_received || h->ended ? !iron_borrow_type_inert(t) : !orders(t);
    }
    ptrdiff_t at = hmgeti(h->carries, t);
    if (at < 0) {
        const Iron_Type *b = bare(t);
        bool yes = b && !iron_borrow_type_inert(b);
        hmput(h->carries, t, yes);
        at = hmgeti(h->carries, t);
    }
    if (orders(t) && !h->received && !h->only_received && !h->ended) return false;
    return (h->carries[at].value || (h->ended && orders(t))) && (!h->object || iron_borrow_type_may_hold(t, h->object));
}

/* ── The way to a handle that is read ────────────────────────────────────── */

static const char *way_of(Handles *h, const char *text) {
    if (!h->ways) sh_new_strdup(h->ways);
    ptrdiff_t at = shgeti(h->ways, text);
    if (at < 0) {
        shput(h->ways, text, 1);
        at = shgeti(h->ways, text);
    }
    return h->ways[at].key;
}

/* What is asked about next holds the handle somewhere. */
static void way_any(Handles *h) {
    if (!h->way) return;
    char text[160];
    int n = snprintf(text, sizeof(text), "*%s", h->object_name);
    h->way = way_of(h, n < (int)sizeof(text) ? text : IRON_BORROW_ANY_FIELD);
}

/* What is asked about next is the value `step` is a part of. */
static void way_in(Handles *h, const char *step) {
    if (!h->way) return;
    char text[400];
    const char *way = h->way;
    int steps = 1;
    for (const char *p = way; *p; p++) steps += *p == '.';
    if (steps >= IRON_BORROW_READ_STEPS) {
        /* Only what the first steps say is kept. */
        const char *old = h->way;
        way_any(h);
        const char *star = h->way;
        const char *end = old;
        for (int k = 0; *end && k < IRON_BORROW_READ_STEPS - 2; k++) end += strcspn(end, ".") + 1;
        int n = snprintf(text, sizeof(text), "%s.%.*s%s", step ? step : "", (int)(end - old), old, star);
        h->way = step && *step && n < (int)sizeof(text) ? way_of(h, text) : star;
        return;
    }
    int n = snprintf(text, sizeof(text), *way ? "%s.%s" : "%s", step ? step : "", way);
    if (step && *step && n < (int)sizeof(text)) h->way = way_of(h, text);
    else way_any(h);
}

/* `h.value` is the object of the handle, not a field of it. */
static bool is_whole_object(const Iron_FieldAccess *fa) {
    const Iron_Type *t = type_of((const Iron_Node *)fa);
    return is_handle(type_of(fa->object)) && fa->field && strcmp(fa->field, "value") == 0 && t &&
           iron_type_equals(bare(t), behind(type_of(fa->object)));
}

const char *iron_borrow_object_name(const Iron_Type *t) {
    t = bare(t);
    if (t && t->kind == IRON_TYPE_ARRAY) return IRON_BORROW_READ_ITEM;
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name ? t->object.decl->name : "";
}

const Iron_Type *iron_borrow_way_type(const Iron_Type *t, const char *way) {
    while (*way) {
        size_t n = strcspn(way, ".");
        const Iron_Type *in = bare(t), *next = NULL;
        while (in && (is_handle(in) || in->kind == IRON_TYPE_PTR)) in = is_handle(in) ? behind(in) : bare(in->ptr.pointee);
        if (!in || *way == '*') return NULL;
        if (strncmp(way, IRON_BORROW_READ_ITEM, n) == 0) {
            next = in->kind == IRON_TYPE_ARRAY ? in->array.elem : in->kind == IRON_TYPE_VIEW ? in->view.elem : NULL;
        } else if (in->kind == IRON_TYPE_OBJECT && in->object.decl && !in->object.elem && !in->object.elem2) {
            const Iron_ObjectDecl *od = in->object.decl;
            for (int i = 0; i < od->field_count && !next; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && f->name && strlen(f->name) == n && strncmp(f->name, way, n) == 0)
                    next = f->resolved_type ? f->resolved_type : f->field_type_cached;
            }
        }
        if (!next || (bare(next) && bare(next)->kind == IRON_TYPE_GENERIC_PARAM)) return NULL;
        t = next;
        way += n;
        if (*way == '.') way++;
    }
    return t;
}

/* ── Calls ───────────────────────────────────────────────────────────────── */

typedef struct { const Iron_Node *expr; int slot; } Arg;   /* slot -1: the summary has none */

typedef struct {
    const Iron_Node          *decl;    /* NULL: a built-in operation or an unknown function value */
    const Iron_BorrowSummary *s;
    /* The summary says where the handles it is given go: its body was
     * read, here or where the library was built. */
    bool                      told;
    /* It is a method of an interface, and the summary is that of every
     * implementor together. */
    bool                      joined;
    /* `T(a, f)` with no `init`: the fields are filled, and nothing runs. */
    bool                      plain;
    const Iron_Node          *recv;    /* the value a method is called on */
    Arg                      *args;    /* stb_ds, the receiver first */
} Call;

static bool is_type_name(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_TYPE;
}

/* The method called is that of an interface: any implementor's may run. */
static bool is_signature(const Call *c, const Iron_Node *n) {
    if (!c->decl || !c->recv || n->kind != IRON_NODE_METHOD_CALL) return false;
    return iron_borrow_interface_signature(behind(type_of(c->recv)), ((const Iron_MethodCallExpr *)n)->method) == c->decl;
}

/* Does the summary say where an object goes that comes out of a channel? (What
 * one that is not all in view does with it, call_received has.) */
static bool says_received(const Call *c) { return c->told || c->joined; }

static bool is_init(const Iron_Node *d) {
    return d && d->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)d)->is_init;
}

/* `T(x)`, or `T.of(x)` with an `init of`: the call makes a new object. */
static bool makes_object(const Handles *h, const Iron_Node *n) {
    return n->kind == IRON_NODE_CONSTRUCT ||
           (n->kind == IRON_NODE_CALL && is_type_name(((const Iron_CallExpr *)n)->callee)) ||
           (n->kind == IRON_NODE_METHOD_CALL && is_init(iron_borrow_call_target(h->table, n)));
}

static void call_of(const Handles *h, const Iron_Node *n, Call *c) {
    memset(c, 0, sizeof(*c));
    c->decl = iron_borrow_call_target(h->table, n);
    if (!c->decl) c->decl = iron_borrow_bound_callee(n);
    /* `val f = poke` of the program, called by its name (#3673). */
    if (!c->decl && n->kind == IRON_NODE_CALL)
        c->decl = iron_borrow_global_callee(h->table, ((const Iron_CallExpr *)n)->callee);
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
         * method is static or an `init`, whose receiver is the new object. */
        if (!is_type_name(mc->object)) {
            c->recv = mc->object;
        } else if (argc > 0 && c->decl && c->decl->kind == IRON_NODE_METHOD_DECL && !is_init(c->decl) &&
                   !((const Iron_MethodDecl *)c->decl)->is_static && iron_borrow_summary_self_slot(c->s) >= 0) {
            c->recv = args[0];
            skip = 1;
        }
        if (c->recv) arrput(c->args, ((Arg){ c->recv, iron_borrow_summary_self_slot(c->s) }));
    }
    c->joined = c->s && is_signature(c, n);
    c->plain = !c->decl && makes_object(h, n);
    int first = c->decl && c->decl->kind == IRON_NODE_METHOD_DECL
                    ? iron_method_recv_count((const Iron_MethodDecl *)c->decl) : 0;
    for (int i = skip; i < argc; i++)
        if (args[i])
            arrput(c->args, ((Arg){ args[i], c->s ? iron_borrow_summary_slot(c->s, c->decl, first + i - skip) : -1 }));
}

static uint64_t slot_bit(int slot) { return iron_borrow_hands_bit(slot); }

/* Does the callee give what the function in `args[i]` returns to the function
 * in `args[f]`? Of an argument that is no function it is not asked: every
 * one is taken to be given. */
static bool result_given(const Call *c, ptrdiff_t i, ptrdiff_t f) {
    const Iron_Type *t = bare(type_of(c->args[i].expr));
    if (!t || t->kind != IRON_TYPE_FUNC || !c->told) return true;
    return (iron_borrow_summary_param(c->s, c->args[i].slot)->hands & slot_bit(c->args[f].slot)) != 0;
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

static bool opens_scope(const Iron_Node *n) {
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: case IRON_NODE_IF: case IRON_NODE_MATCH: case IRON_NODE_MATCH_CASE:
        case IRON_NODE_IN_ARENA: return true;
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
    if (!decl || (!v.expr && !v.global && !v.received_global && !v.sent_global && !v.any_function)) return;
    v.seq = h->seq;
    ptrdiff_t at = hmgeti(h->values, decl);
    if (at < 0) {
        hmput(h->values, decl, NULL);
        at = hmgeti(h->values, decl);
    }
    arrput(h->values[at].value, v);
}

/* The expression a place starts at. */
static const Iron_Node *root_expr(const Iron_Node *e) {
    while (e) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) e = ((const Iron_IndexExpr *)e)->object;
        else if (e->kind == IRON_NODE_UNARY) e = ((const Iron_UnaryExpr *)e)->operand;
        else if (e->kind == IRON_NODE_METHOD_CALL && iron_ast_get_lends(e))
            e = ((const Iron_MethodCallExpr *)e)->object;
        else break;
    }
    return e;
}

/* The binding a place starts at; NULL when it starts at the result of a call. */
static const Iron_Symbol *root_of(const Iron_Node *e) {
    e = root_expr(e);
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

/* `m.lock().set(x)`: the place of the lock. */
static const Iron_Node *lock_place(const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_METHOD_CALL && orders(type_of(e)) &&
           orders(type_of(((const Iron_MethodCallExpr *)e)->object)))
        e = ((const Iron_MethodCallExpr *)e)->object;
    return e;
}

static void store_into(Handles *h, const Iron_Node *place, Value v, bool whole);
static int slot_of(const Handles *h, const Iron_Symbol *sym);

/* The function sends an object of a global on the channels of `where`. */
static void note_sent(Handles *h, const Iron_Node *object, const Iron_Node *channel) {
    if (h->own) arrput(h->sent, ((Sent){ object, channel }));
}

static void sends_a_global(Handles *h, uint64_t where) {
    if (!h->own || !(where & ~h->own->global_sends)) return;
    h->own->global_sends |= where;
    h->changed = true;
}

/* Does the value, stored somewhere, bring a handle there, or a channel or a
 * lock that has one? */
static bool may_run(Handles *h, const Iron_Type *t);
static bool storable(Handles *h, const Value *v) {
    if (v->global || v->received_global || v->sent_global || v->any_function) return true;
    if (may_run(h, type_of(v->expr))) return true;   /* (`h.g = f`: fns_in) */
    bool received = h->received, ended = h->ended;
    h->received = v->received;
    h->ended = v->kept;
    bool yes = carries(h, type_of(v->expr)) || orders(type_of(v->expr));
    h->received = received;
    h->ended = ended;
    return yes;
}

/* `same(q).h = x`, `m.get(1).put(x)`: a store into what the call `n` gives.
 * It is in the result, and in whatever the result came out of. */
static void store_into_result(Handles *h, const Iron_Node *n, Value v) {
    if (!n || (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL)) return;
    v.how = VALUE_INTO;
    v.name = v.field = NULL;
    v.shared = true;
    if (storable(h, &v)) add_value(h, n, v);
    Call c;
    call_of(h, n, &c);
    bool lock = c.recv && orders(type_of(c.recv)) && !c.told;
    /* (`hub().send(x)`, where `hub` gives the channel of a global.) */
    if (says_received(&c) && (c.s->global_receives & IRON_BORROW_HANDS_IN_RESULT)) {
        if (v.sent && v.expr) note_sent(h, v.expr, NULL);
        if (v.sent_global) sends_a_global(h, IRON_BORROW_SENDS_GLOBAL);
    }
    for (ptrdiff_t i = 0; !makes_object(h, n) && i < arrlen(c.args); i++) {
        const Iron_BorrowParamSummary *p = c.told ? iron_borrow_summary_param(c.s, c.args[i].slot) : NULL;
        if (p && !p->to_result &&
            !(p->hands & (IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_IN_RESULT | IRON_BORROW_HANDS_OUT_OF)) &&
            /* (`same(ch).send(x)`: a channel is no handle that `hands` follows.) */
            !((v.sent || v.sent_global || v.channel) && ((p->hands_channel | p->receives) & IRON_BORROW_HANDS_IN_RESULT)))
            continue;
        Value in = v;
        /* (What a channel is sent there is followed by itself.) */
        in.kept = v.kept || (lock && !v.sent && !v.held && !v.channel && !v.received && !v.received_global && !v.sent_global);
        store_into(h, c.args[i].expr, in, false);
    }
    arrfree(c.args);
}

/* `whole`: the place may be the binding itself, given to a `var` parameter. */
static void store_into(Handles *h, const Iron_Node *place, Value v, bool whole) {
    if (v.kept) place = lock_place(place);
    const Iron_Symbol *sym = root_of(place);
    if (!sym) store_into_result(h, root_expr(place), v);
    /* (`Pipe(ch).put(x)`: the channel is in a value that no name has.) */
    const Iron_Node *made = sym ? NULL : root_expr(place);
    while (made && made->kind == IRON_NODE_RC) made = ((const Iron_RcExpr *)made)->inner;
    if (made && (makes_object(h, made) || made->kind == IRON_NODE_ARRAY_LIT)) {
        if (v.sent && v.expr) note_sent(h, v.expr, place);
        else if (v.sent_global) note_sent(h, NULL, place);
    }
    if (sym && is_global(sym->decl_node) && v.sent && v.expr) note_sent(h, v.expr, NULL);
    if (sym && is_global(sym->decl_node) && v.sent_global) sends_a_global(h, IRON_BORROW_SENDS_GLOBAL);
    if (!sym || is_global(sym->decl_node)) return;
    while (whole && place->kind == IRON_NODE_UNARY) place = ((const Iron_UnaryExpr *)place)->operand;
    v.how = whole && place->kind == IRON_NODE_IDENT ? VALUE_PART : VALUE_INTO;
    v.name = sym->name;
    /* `p.set(x)`: under the field the callee names, when it is given the
     * local itself. */
    const char *field = v.field && *v.field != '*' ? v.field : NULL;
    while (place->kind == IRON_NODE_UNARY) place = ((const Iron_UnaryExpr *)place)->operand;
    v.field = place->kind == IRON_NODE_IDENT ? field : first_field(place);
    if (storable(h, &v)) add_value(h, sym->decl_node, v);
    /* (`val e = ch`, and `e.send(x)`. What a parameter is given, `handed` has.) */
    if (sym->decl_node && sym->decl_node != h->decl && (sym->decl_node->kind != IRON_NODE_PARAM || slot_of(h, sym) < 0)) {
        if (v.sent && v.expr) note_sent(h, v.expr, place);
        else if (v.sent_global) note_sent(h, NULL, place);
    }
}

/* May the callee put what it is given there in a lock or a channel that
 * outlives the call? Which one is not said. */
static bool may_keep(const Call *c, int slot) {
    return iron_borrow_summary_param(c->s, slot)->kept || iron_origin_is_library_stub(c->decl->span.filename);
}

/* Is the value a lock or a channel, or may it hold one? */
static bool holds_lock(const Iron_Type *t, int depth) {
    t = bare(t);
    if (!t || depth > 8) return t != NULL;
    if (orders(t)) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_RC:        return holds_lock(t->rc.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:   return holds_lock(t->weak_rc.inner, depth + 1);
        case IRON_TYPE_PTR:       return holds_lock(t->ptr.pointee, depth + 1);
        case IRON_TYPE_ARRAY:     return holds_lock(t->array.elem, depth + 1);
        case IRON_TYPE_INTERFACE: return true;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_lock(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (holds_lock(t->object.elem, depth + 1) || holds_lock(t->object.elem2, depth + 1)) return true;
            for (int i = 0; od && i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && holds_lock(f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1)) return true;
            }
            return false;
        }
        default: return false;
    }
}

static void pattern_values(Handles *h, const Iron_Node *pattern, const Iron_Node *subject) {
    if (!pattern || pattern->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)pattern;
    add_value(h, pattern, (Value){ .how = VALUE_PART, .expr = subject });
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


/* The parameter of this function that `e`, a function value, is. */
static const Iron_Node *function_param(const Handles *h, const Iron_Node *e) {
    const Iron_Type *t = bare(type_of(e));
    const Iron_Node *f = t && t->kind == IRON_TYPE_FUNC ? iron_borrow_function_value(e) : NULL;
    if (!f || f->kind != IRON_NODE_PARAM) return NULL;
    Iron_Symbol sym;
    memset(&sym, 0, sizeof(sym));
    sym.decl_node = (Iron_Node *)f;
    return slot_of(h, &sym) >= 0 ? f : NULL;
}

/* A function the caller gave is run here, or by a callee it is handed to:
 * what it is given then is stored under that parameter, as far as the
 * caller is concerned, who knows which function it is (#3673). */
static void given_to_function(Handles *h, const Iron_Node *n, const Call *c) {
    if (!h->own) return;
    ptrdiff_t count = arrlen(c->args);
    const Iron_Node *run = n->kind == IRON_NODE_CALL ? function_param(h, ((const Iron_CallExpr *)n)->callee) : NULL;
    const bool field = n->kind == IRON_NODE_METHOD_CALL && iron_borrow_value_call(h->table, n, NULL);   /* `h.k(f)`: `f` is not given `h` */
    for (ptrdiff_t f = run ? -1 : 0; f < count; f++) {
        const Iron_Node *to = f < 0 ? run : function_param(h, c->args[f].expr);
        /* (`func() -> Void` is given nothing.) */
        const Iron_Type *ft = type_of(f < 0 ? run : c->args[f].expr);
        while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
        if (ft && ft->kind == IRON_TYPE_FUNC && ft->func.param_count == 0) continue;
        if (!to || (f >= 0 && c->told && !iron_borrow_summary_param(c->s, c->args[f].slot)->calls)) continue;
        for (ptrdiff_t i = 0; i < count; i++)
            if (i != f && !(field && c->args[i].expr == c->recv) && (f < 0 || result_given(c, i, f)))
                add_value(h, to, (Value){ .how = VALUE_INTO, .shared = true, .to_value = true, .expr = c->args[i].expr });
        for (ptrdiff_t i = 0; f >= 0 && says_received(c) && i < count; i++)
            if (iron_borrow_summary_param(c->s, c->args[i].slot)->receives & slot_bit(c->args[f].slot))
                add_value(h, to, (Value){ .how = VALUE_INTO, .shared = true, .to_value = true, .expr = c->args[i].expr, .received = true });
        if (f >= 0 && says_received(c) && (c->s->global_receives & slot_bit(c->args[f].slot)))
            add_value(h, to, (Value){ .how = VALUE_INTO, .shared = true, .to_value = true, .received_global = true });
        for (int g = 0; f >= 0 && says_received(c) && g < c->s->handed_global_count; g++)
            if (iron_borrow_global_given_to(&c->s->handed_globals[g], c->args[f].slot))
                add_value(h, to, (Value){ .how = VALUE_INTO, .shared = true, .to_value = true, .global = &c->s->handed_globals[g] });
    }
}

/* `c.send(x)`, `g.set(x)`: `x` ends with the channel or the lock. (What runs no
 * block when it ends is of no interest there.) */
static void keep_ended(Handles *h, const Call *c) {
    for (ptrdiff_t from = 0; from < arrlen(c->args); from++)
        if (c->args[from].expr != c->recv && arrlen(iron_borrow_operand_blocks_of(type_of(c->args[from].expr))) > 0)
            store_into(h, c->recv, (Value){ .how = VALUE_INTO, .shared = true, .kept = true, .expr = c->args[from].expr }, false);
}

/* `h.set(f)`, `fill(h)`: the callee may leave a function in what it is given. */
static void functions_left(Handles *h, const Iron_Node *n, const Call *c) {
    bool value = iron_borrow_value_call(h->table, n, NULL);
    for (ptrdiff_t i = 0; i < arrlen(c->args); i++) {
        const Iron_Node *x = c->args[i].expr;
        if (!may_run(h, type_of(x)) || (value && x == c->recv)) continue;
        const Iron_Type *t = bare(type_of(x));
        if (t && t->kind == IRON_TYPE_FUNC && x->kind != IRON_NODE_UNARY) continue;   /* (a copy) */
        const Iron_BorrowParamSummary *p = c->told || c->joined ? iron_borrow_summary_param(c->s, c->args[i].slot) : NULL;
        bool writes = p ? p->shared_writes || p->changes || c->args[i].slot < 0 || iron_borrow_summary_writes_slot(c->s, c->args[i].slot)
                        : value || c->decl;
        bool var = c->decl && x->kind == IRON_NODE_UNARY;
        if (!writes && !var) continue;
        /* (Some code has to put one there.) */
        const bool list = t && t->kind == IRON_TYPE_ARRAY ? true : t && t->kind == IRON_TYPE_OBJECT && t->object.elem;
        if (list ? !iron_borrow_function_put(h->table, "") && !iron_borrow_functions_move(h->table, t, NULL, true)
                 : t && t->kind == IRON_TYPE_OBJECT && !iron_borrow_functions_move(h->table, t, NULL, true)) continue;
        store_into(h, x, (Value){ .how = VALUE_INTO, .shared = true, .any_function = true }, false);
    }
}

static void call_values(Handles *h, const Iron_Node *n) {
    Call c;
    call_of(h, n, &c);
    ptrdiff_t count = arrlen(c.args);
    /* What the callee leaves in one argument out of another, or out of a
     * global. Of a function whose body is not Iron (`list.push`, `Map.put`)
     * the receiver may keep every argument. */
    if (says_received(&c)) sends_a_global(h, c.s->global_sends & IRON_BORROW_SENDS_GLOBAL);
    functions_left(h, n, &c);
    int recv = c.recv ? 1 : 0;
    int first = c.decl && c.decl->kind == IRON_NODE_METHOD_DECL
                    ? iron_method_recv_count((const Iron_MethodDecl *)c.decl) : 0;
    for (ptrdiff_t to = 0; to < count; to++) {
        bool whole = c.decl && to >= recv && is_var_param(c.decl, first + (int)to - recv);
        if (says_received(&c)) {
            uint64_t there = slot_bit(c.args[to].slot);
            const Iron_Node *at = c.args[to].expr;
            for (ptrdiff_t from = 0; from < count; from++) {
                const Iron_BorrowParamSummary *p = iron_borrow_summary_param(c.s, c.args[from].slot);
                Value v = { .how = VALUE_INTO, .shared = true, .expr = c.args[from].expr };
                if (p->receives & there) {
                    v.received = true;
                    store_into(h, at, v, whole);
                    v.received = false;
                }
                if (from != to && (p->hands_channel & there)) {
                    v.channel = true;
                    store_into(h, at, v, whole);
                    v.channel = false;
                }
                if (to == 0 && (p->sends & IRON_BORROW_SENDS_GLOBAL)) note_sent(h, c.args[from].expr, NULL);
                if (from == to && (p->sends & there)) note_sent(h, c.args[from].expr, c.args[from].expr);
                if (from != to && (p->sends & there)) {
                    v.sent = true;
                    store_into(h, at, v, whole);
                }
            }
            if (c.s->global_receives & there) store_into(h, at, (Value){ .how = VALUE_INTO, .shared = true, .received_global = true }, whole);
            if (c.s->global_sends & there) store_into(h, at, (Value){ .how = VALUE_INTO, .shared = true, .sent_global = true }, whole);
        }
        if (c.told) {
            for (ptrdiff_t from = 0; from < count; from++)
                if (from != to && (iron_borrow_summary_param(c.s, c.args[from].slot)->hands &
                                   slot_bit(c.args[to].slot)))
                    store_into(h, c.args[to].expr, (Value){ .how = VALUE_INTO, .shared = true, .expr = c.args[from].expr,
                                                                 .field = c.args[to].slot == 0 && c.s->has_self ? iron_borrow_summary_param(c.s, c.args[from].slot)->hands_field : NULL }, whole);
            for (int g = 0; g < c.s->handed_global_count; g++)
                if (c.s->handed_globals[g].hands & slot_bit(c.args[to].slot))
                    store_into(h, c.args[to].expr, (Value){ .how = VALUE_INTO, .shared = true, .expr = NULL, .global = &c.s->handed_globals[g] }, whole);
            /* `fill(c, a)`, where the callee sends it: it ends with `c`. */
            for (ptrdiff_t from = 0; from < count; from++)
                if (from != to && may_keep(&c, c.args[from].slot) &&
                    holds_lock(type_of(c.args[to].expr), 0))
                    store_into(h, c.args[to].expr, (Value){ .how = VALUE_INTO, .shared = true, .kept = true, .expr = c.args[from].expr }, false);
        } else if (c.recv && c.args[to].expr == c.recv && is_channel(type_of(c.recv))) {
            if (n->kind == IRON_NODE_METHOD_CALL && iron_channel_sends(((const Iron_MethodCallExpr *)n)->method) && count > 1)
                store_into(h, c.recv, (Value){ .how = VALUE_INTO, .shared = true, .expr = c.args[1].expr, .sent = true }, false);
            keep_ended(h, &c);
        } else if (c.recv && c.args[to].expr == c.recv && orders(type_of(c.recv))) {
            /* `m.lock().set(x)`, `g.set(x)`: in the lock `m`, or that `g` is of. */
            const Iron_Node *lock = c.recv;
            while (lock->kind == IRON_NODE_METHOD_CALL && orders(type_of(((const Iron_MethodCallExpr *)lock)->object)))
                lock = ((const Iron_MethodCallExpr *)lock)->object;
            for (ptrdiff_t from = 0; from < count; from++)
                if (from != to)
                    store_into(h, lock, (Value){ .how = VALUE_INTO, .shared = true, .expr = c.args[from].expr, .held = true }, false);
            keep_ended(h, &c);
        } else if (c.recv && c.args[to].expr == c.recv && !orders(type_of(c.recv))) {
            for (ptrdiff_t from = 0; from < count; from++)
                if (from != to)
                    store_into(h, c.recv, (Value){ .how = VALUE_INTO, .shared = through_handle(c.recv), .expr = c.args[from].expr,
                                                      .to_value = iron_borrow_value_call(h->table, n, NULL) }, false);
        }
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
        for (int p = 0; l && p < l->param_count; p++) {
            for (ptrdiff_t i = 0; i < count; i++)
                if (i != f && result_given(&c, i, f))
                    add_value(h, l->params[p], (Value){ .how = VALUE_PART, .expr = c.args[i].expr });
            for (ptrdiff_t i = 0; says_received(&c) && i < count; i++)
                if (iron_borrow_summary_param(c.s, c.args[i].slot)->receives & slot_bit(c.args[f].slot))
                    add_value(h, l->params[p], (Value){ .how = VALUE_PART, .expr = c.args[i].expr, .received = true });
            if (says_received(&c) && (c.s->global_receives & slot_bit(c.args[f].slot)))
                add_value(h, l->params[p], (Value){ .how = VALUE_PART, .received_global = true });
            /* And the handles of globals the callee gives it. */
            for (int g = 0; says_received(&c) && g < c.s->handed_global_count; g++)
                if (iron_borrow_global_given_to(&c.s->handed_globals[g], c.args[f].slot))
                    add_value(h, l->params[p], (Value){ .how = VALUE_PART, .shared = true, .global = &c.s->handed_globals[g] });
        }
    }
    given_to_function(h, n, &c);
    bool runs = iron_borrow_value_call(h->table, n, NULL);
    for (ptrdiff_t i = 0; !runs && i < count; i++) runs = may_run(h, type_of(c.args[i].expr));
    if (runs) {
        arrput(h->value_calls, ((ValueCall){ n, h->seq }));
    }
    arrfree(c.args);
}

/* Every node is met in the same order by the walk that reads the values and
 * by the one that looks at the writes: its number is its place. */
static void enter(Handles *h, const Iron_Node *n) {
    h->seq++;
    if (!opens_scope(n)) return;
    arrput(h->scopes, ((Scope){ n, scope_kind(n), h->seq, INT_MAX, h->scope }));
    h->scope = (int)arrlen(h->scopes) - 1;
}

static void leave(Handles *h, const Iron_Node *n) {
    if (h->scope < 0 || h->scopes[h->scope].node != n) return;
    h->scopes[h->scope].end = h->seq + 1;
    h->scope = h->scopes[h->scope].up;
}

static bool values_visit(Iron_Visitor *v, Iron_Node *n) {
    Handles *h = v->ctx;
    enter(h, n);
    if (h->lambda) hmput(h->inside, n, 1);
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
                    add_value(h, n, (Value){ .how = parts ? VALUE_WHOLE : VALUE_PART,
                                             .expr = parts ? parts->elements[i] : d->init,
                                             .name = d->binding_names[i] });
            break;
        }
        case IRON_NODE_VAR_DECL:
            add_value(h, n, (Value){ .how = VALUE_WHOLE, .expr = ((const Iron_VarDecl *)n)->init });
            break;
        case IRON_NODE_FOR:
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
                Value v = { .how = VALUE_INTO, .expr = a->value, .shared = behind_handle(a->target) };
                store_into(h, a->target, v, false);
                v.kept = true;
                if (orders(type_of(a->value))) store_into(h, a->target, v, false);
            }
            break;
        }
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
        case IRON_NODE_CONSTRUCT:
            call_values(h, n);
            break;
        case IRON_NODE_UNARY: {
            /* `try f()`: the error is one more result. */
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)n;
            const Iron_Type *t = u->op == (Iron_OpKind)IRON_TOK_TRY ? bare(type_of(u->operand)) : NULL;
            if (!t || t->kind != IRON_TYPE_ENUM || t->enu.type_arg_count < 2 ||
                iron_borrow_type_inert(t->enu.type_args[t->enu.type_arg_count - 1]))
                break;
            if (arrlen(h->bodies) == 0) {
                arrput(h->returns, u->operand);
                arrput(h->return_seqs, h->seq);
            } else {
                add_value(h, arrlast(h->bodies), (Value){ .how = VALUE_PART, .expr = u->operand });
            }
            break;
        }
        case IRON_NODE_RETURN: {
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
        if (values[i].how == VALUE_INTO && values[i].expr == v->expr && values[i].global == v->global &&
            values[i].seq == v->seq && values[i].kept == v->kept && values[i].sent == v->sent && values[i].held == v->held && values[i].channel == v->channel && values[i].received == v->received &&
            values[i].received_global == v->received_global && values[i].any_function == v->any_function && values[i].to_value == v->to_value && values[i].sent_global == v->sent_global &&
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
            if (h->values[i].value[k].how == VALUE_INTO && h->values[i].value[k].shared)
                arrput(work, ((Item){ h->values[i].key, h->values[i].value[k] }));
    while (arrlen(work)) {
        Item it = arrpop(work);
        ptrdiff_t at = hmgeti(h->values, it.decl);
        Named s = { NULL };
        for (ptrdiff_t k = 0; at >= 0 && k < arrlen(h->values[at].value); k++) {
            const Value *from = &h->values[at].value[k];
            if (!from->expr || from->expr == it.v.expr ||
                (from->name && it.v.name && strcmp(from->name, it.v.name) != 0) ||
                !(from->expr->kind == IRON_NODE_SPAWN ||
                  (it.v.sent || it.v.held || it.v.channel || it.v.any_function || may_run(h, type_of(it.v.expr)) || orders(type_of(it.v.expr))
                             ? type_of(from->expr) && !iron_borrow_type_inert(type_of(from->expr))
                             : carries(h, type_of(from->expr))) ||
                  (it.v.kept && orders(type_of(from->expr)))))
                continue;
            bool same = from->how == VALUE_WHOLE && from->expr->kind == IRON_NODE_IDENT;
            Iron_Visitor v = { &s, named_visit, NULL };
            iron_ast_walk((Iron_Node *)from->expr, &v);
            for (ptrdiff_t i = 0; i < arrlen(s.out); i++) {
                Value to = it.v;
                to.name = s.out[i]->name;
                if (!same) to.field = NULL;
                const Iron_Node *decl = s.out[i]->decl_node;
                ptrdiff_t have = hmgeti(h->values, decl);
                if (to.any_function && decl == it.decl) continue;   /* (it has it, and says in which field) */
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

/* ── Following a handle ──────────────────────────────────────────────────── */

static void ask(Handles *h, const Iron_Node *e, Ask what);
static void ask_function(Handles *h, const Iron_Node *f, Ask what);

static void found(Handles *h, Origin o) {
    o.way = h->way;
    o.received = h->received || o.received;
    if (h->only_received && !o.received) return;
    if (o.received) o.global = NULL;
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        Origin *f = &h->found[i];
        if (f->slot != o.slot || f->received != o.received) continue;
        if (o.received) return;
        if (o.slot >= 0 ? f->shared == o.shared && f->way == o.way
                        : f->way == o.way && f->global->decl == o.global->decl &&
                              strcmp(f->global->name, o.global->name) == 0)
            return;
    }
    arrput(h->found, o);
}

/* The global an identifier names, as a summary lists it. */
static void found_global(Handles *h, const Iron_Symbol *sym) {
    if (!sym->name) return;
    if (h->received) {
        found(h, (Origin){ .slot = -1 });
        return;
    }
    if (iron_borrow_global_is_guarded(sym->decl_node, sym->name)) return;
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

static bool first_time(Handles *h, const Iron_Node *decl, const char *name, const char *field, Ask what) {
    SeenKey k;
    memset(&k, 0, sizeof(k));
    k.decl = decl;
    k.name = name;
    k.field = field;
    k.way = h->way;
    k.ask = (int)what + (h->received ? 32 : 0) + (h->only_received ? 64 : 0) + (h->ended ? 128 : 0);
    k.seq = h->asked;
    if (h->way && h->read_steps >= READ_STEPS_MAX) {
        k.object = h->object;
        k.object_name = h->object_name;
        if (hmgeti(h->seen_all, k) >= 0) return false;
        hmput(h->seen_all, k, 1);
        return true;
    }
    if (h->way) h->read_steps++;
    if (hmgeti(h->seen, k) >= 0) return false;
    hmput(h->seen, k, 1);
    return true;
}

static void ask_field(Handles *h, const Iron_Node *object, const char *field, Ask what);
static void ask_received(Handles *h, const Iron_Node *e);
static void ask_only_received(Handles *h, const Iron_Node *e);
static bool captured(const Handles *h, const Iron_Symbol *sym);

/* `field`: only what is in that field of the binding is asked about. */
static void ask_values(Handles *h, const Iron_Node *decl, const char *name, const char *field, Ask what) {
    if (!first_time(h, decl, name, field, what)) return;
    ptrdiff_t at = hmgeti(h->values, decl);
    for (ptrdiff_t i = 0; at >= 0 && i < arrlen(h->values[at].value); i++) {
        Value v = h->values[at].value[i];
        if (v.any_function || (v.name && name && strcmp(v.name, name) != 0)) continue;
        if (v.how == VALUE_INTO) {
            if (!field && what != ASK_WITHIN) continue;
            if (field && v.field && strcmp(field, v.field) != 0) continue;
            /* The object may have been given it after this name was read. */
            if (!before(h, v.seq, h->now)) continue;
            if (v.kept && !h->ended) continue;
        } else if (!holds_at(h, h->values[at].value, name, v.seq, h->asked)) {
            continue;
        }
        int asked = h->asked;
        const char *way = h->way;
        if (asked != NOWHERE) h->asked = v.seq;
        if (v.how == VALUE_PART && decl->kind == IRON_NODE_FOR) way_in(h, IRON_BORROW_READ_ITEM);
        else if (v.how != VALUE_WHOLE || v.global) way_any(h);
        /* `for m in ch`: the messages. What was sent on a channel comes out of
         * it, and is itself the object as often as something in it. */
        bool received = h->received;
        if ((v.sent || v.channel || v.sent_global) ? !received : v.held && !received && !h->only_received) {
            /* (What the channel or the lock has is not asked about.) */
        } else if (v.sent_global) {
            /* (`global_sends` of the callee has it.) */
        } else if (v.received_global) {
            found(h, (Origin){ .slot = -1, .received = true });
        } else if (v.global) {
            found(h, (Origin){ .slot = -1, .global = v.global });
        } else if (v.sent) {
            if (leads_to_channel(type_of(v.expr))) ask(h, v.expr, ASK_WITHIN);
            h->received = false;
            ask(h, v.expr, ASK_ITSELF);
            ask(h, v.expr, ASK_WITHIN);
        } else {
            h->received = received || v.received || (v.how == VALUE_PART && is_channel(type_of(v.expr)));
            if (field && v.how == VALUE_WHOLE) ask_field(h, v.expr, field, what);
            else ask(h, v.expr, v.how == VALUE_WHOLE ? what : ASK_WITHIN);
        }
        h->received = received;
        h->asked = asked;
        h->way = way;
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
            if (h->received && captured(h, sym)) found(h, (Origin){ .slot = -1, .received = true });
            ask_values(h, d, sym->name, field, what);
            return;
        }
    }
    if (e && makes_object(h, e)) {
        /* The `init` says under which field it stored what it was given. */
        Call c;
        call_of(h, e, &c);
        bool told = c.told && iron_borrow_summary_self_slot(c.s) == 0;
        const char *way = h->way;
        if (told) way_any(h);
        if (told && (c.s->global_receives & slot_bit(0))) found(h, (Origin){ .slot = -1, .received = true });
        for (ptrdiff_t i = 0; told && i < arrlen(c.args); i++) {
            const Iron_BorrowParamSummary *p = iron_borrow_summary_param(c.s, c.args[i].slot);
            if (p->receives & slot_bit(0)) ask_received(h, c.args[i].expr);
            if (h->received && (p->hands_channel & slot_bit(0))) ask(h, c.args[i].expr, ASK_WITHIN);
            if ((p->hands & slot_bit(0)) &&
                (!p->hands_field || *p->hands_field == '*' || strcmp(p->hands_field, field) == 0))
                ask(h, c.args[i].expr, ASK_WITHIN);
        }
        for (int g = 0; told && g < c.s->handed_global_count; g++)
            if (c.s->handed_globals[g].hands & slot_bit(0))
                found(h, (Origin){ .slot = -1, .global = &c.s->handed_globals[g] });
        h->way = way;
        arrfree(c.args);
        if (told) return;
    }
    ask(h, object, ASK_WITHIN);
}

/* The globals whose handles a function with the summary `s` gives back, in
 * one of the places `where`. Which handle of the global it is, is not said. */
static void handed_out(Handles *h, const Iron_BorrowSummary *s, uint64_t where) {
    const char *way = h->way;
    way_any(h);
    for (int g = 0; s && g < s->handed_global_count; g++)
        if (s->handed_globals[g].hands & where)
            found(h, (Origin){ .slot = -1, .global = &s->handed_globals[g] });
    h->way = way;
}

/* What the functions a global holds may return: which of them runs is not
 * known here, so any global one of them reads that may lead to such an
 * object. The initializer is one of those it may hold, and what is put there
 * later may be any function of the type (#4023). */
static void held_results(Handles *h, const Iron_Node *global, const char *name) {
    const Iron_Type *t = iron_borrow_type_of_global(global, name);
    if (h->received || h->only_received || !may_run(h, t)) return;
    const Iron_Node *code = iron_borrow_code_of_global(h->table, global);
    const Iron_BorrowSummary *s = code ? iron_borrow_summary_of(h->table, code) : NULL;
    for (int i = 0; s && i < s->read_global_count; i++) {
        const Iron_BorrowGlobal *g = &s->read_globals[i];
        if (!g->decl || (carries(h, iron_borrow_type_of_global(g->decl, g->name)) &&
                         !iron_borrow_global_is_guarded(g->decl, g->name)))
            found(h, (Origin){ .slot = -1, .global = g });
    }
    const Iron_Type *own = bare(t);
    if (global->kind == IRON_NODE_VAL_DECL && own && own->kind == IRON_TYPE_FUNC && code) return;
    const Iron_Node **fns = NULL;
    (void)iron_borrow_functions_of_type(h->table, t, &fns);
    for (ptrdiff_t i = 0; i < arrlen(fns); i++)
        handed_out(h, iron_borrow_summary_of(h->table, fns[i]), IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_IN_RESULT);
    arrfree(fns);
}

/* The binding `sym` names. `what` is ASK_STORAGE only for a pointer or a
 * view: the storage it points to. Of a function value the question is about
 * what it returns. */
/* The code of a lambda has the binding from the function around it: nothing in
 * its body says what it is. */
static bool captured(const Handles *h, const Iron_Symbol *sym) {
    const Iron_Node *d = sym->decl_node;
    if (!d || is_global(d) || d == h->decl || slot_of(h, sym) >= 0 || !h->lambda) return false;
    DeclSet *inside = h->inside;
    return hmgeti(inside, d) < 0;
}

static void ask_binding(Handles *h, const Iron_Symbol *sym, const Iron_Type *t, Ask what) {
    const Iron_Node *d = sym->decl_node;
    if (!d) return;
    if (is_global(d)) {
        found_global(h, sym);
        if (what == ASK_WITHIN || given_back(t)) held_results(h, d, sym->name);
        return;
    }
    if (given_back(t)) t = given_back(t);
    int slot = d->kind == IRON_NODE_PARAM || d == h->decl ? slot_of(h, sym) : -1;
    ptrdiff_t given = slot >= 0 ? hmgeti(h->values, d) : -1;
    if (slot >= 0 && (given < 0 || holds_at(h, h->values[given].value, sym->name, NOWHERE, h->asked)))
        found(h, (Origin){ .slot = slot,
                           .shared = what == ASK_STORAGE ? 0
                                   : what == ASK_ITSELF && is_handle(t) ? IRON_BORROW_SHARED_OWN
                                                                        : IRON_BORROW_SHARED_WITHIN });
    /* (A channel: whoever has the function around the lambda may have it.) */
    if (h->received && slot < 0 && captured(h, sym)) found(h, (Origin){ .slot = -1, .received = true });
    ask_values(h, d, sym->name, NULL, what);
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
                const char *way = h->way;
                if (way && *way) way_any(h);
                if (!direct || renamed) ask(h, in, is_handle(type_of(in)) ? ASK_ITSELF : ASK_STORAGE);
                h->way = way;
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
    if (given_back(type_of(e))) ask_function(h, e, ASK_STORAGE);
    else if (is_handle(type_of(e))) ask(h, e, ASK_ITSELF);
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

/* What comes out of a channel that `e` is or leads to. */
static void ask_received(Handles *h, const Iron_Node *e) {
    bool was = h->received;
    const char *way = h->way;
    h->received = true;
    way_any(h);
    ask(h, e, ASK_WITHIN);
    h->way = way;
    h->received = was;
}

/* What came out of a channel and is in a lock that `e` is or leads to. */
static void ask_only_received(Handles *h, const Iron_Node *e) {
    bool was = h->only_received;
    const char *way = h->way;
    h->only_received = true;
    way_any(h);
    ask(h, e, ASK_WITHIN);
    h->way = way;
    h->only_received = was;
}

/* `app(func() -> shared Acc { return ch.recv() })`, `chs.map(take_one)`: what
 * the call gives back may be what a function it is given returned. */
static void functions_return(Handles *h, const Call *c) {
    for (ptrdiff_t f = 0; f < arrlen(c->args); f++) {
        const Iron_Node *e = c->args[f].expr;
        const Iron_Type *t = bare(type_of(e));
        if (!t || t->kind != IRON_TYPE_FUNC || iron_borrow_type_inert(t->func.return_type)) continue;
        const Iron_Node *fn = iron_borrow_function_value(e);
        if (!fn) fn = iron_borrow_global_callee(h->table, e);
        if (!fn || fn->kind != IRON_NODE_FUNC_DECL) {
            ask_only_received(h, e);
            if (fn && fn->kind == IRON_NODE_PARAM) ask_received(h, e);
            continue;
        }
        const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, fn);
        if (s && s->global_receives) found(h, (Origin){ .slot = -1, .received = true });
        bool receives = false;
        for (int k = 0; s && k < s->param_count; k++)
            receives |= s->params[k].receives || (h->received && s->params[k].hands_channel);
        for (ptrdiff_t i = 0; receives && i < arrlen(c->args); i++)
            if (i != f) ask_received(h, c->args[i].expr);
    }
}

static void ask_part(Handles *h, const Iron_Node *e, Ask what);

static void ask_call(Handles *h, const Iron_Node *n, Ask what) {
    const Iron_Node *run = n->kind == IRON_NODE_CALL
                               ? iron_borrow_called_lambda(((const Iron_CallExpr *)n)->callee) : NULL;
    if (run && run->kind == IRON_NODE_LAMBDA) {
        ask_values(h, run, NULL, NULL, what);
        return;
    }
    Call c;
    call_of(h, n, &c);
    const char *way = h->way;
    if (c.recv && orders(type_of(c.recv))) {
        way_any(h);
        if (h->ended) ask(h, c.recv, ASK_WITHIN);
        h->way = way;
        if (is_channel(type_of(c.recv)) && n->kind == IRON_NODE_METHOD_CALL &&
            iron_channel_receives(((const Iron_MethodCallExpr *)n)->method))
            ask_received(h, c.recv);
        else if (n->kind == IRON_NODE_METHOD_CALL)
            ask_only_received(h, c.recv);   /* `m.lock().get()` */
        arrfree(c.args);
        return;
    }
    bool makes = makes_object(h, n);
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
            if (what == ASK_STORAGE && !makes && iron_borrow_summary_param(c.s, c.args[i].slot)->to_result)
                hands |= itself;
            if (hands & itself) {
                if (what == ASK_STORAGE) ask_storage(h, c.args[i].expr, true);
                else ask(h, c.args[i].expr, what);
            }
            way_any(h);
            /* (What a message holds is asked about the same way.) */
            if (iron_borrow_summary_param(c.s, c.args[i].slot)->receives & within) ask_received(h, c.args[i].expr);
            if (h->received && (iron_borrow_summary_param(c.s, c.args[i].slot)->hands_channel & within))
                ask(h, c.args[i].expr, ASK_WITHIN);
            if (!makes && (hands & IRON_BORROW_HANDS_OUT_OF)) ask(h, c.args[i].expr, ASK_WITHIN);
            if (((hands & within) ||
                 (h->ended && may_keep(&c, c.args[i].slot) && holds_lock(type_of(n), 0))) && any)
                ask(h, c.args[i].expr, ASK_WITHIN);
            h->way = way;
        }
        handed_out(h, c.s, itself | (any ? within : 0));
        if (c.s->global_receives & within) found(h, (Origin){ .slot = -1, .received = true });
        /* `run(func() -> shared Cell { return q }).n` */
        way_any(h);
        for (ptrdiff_t i = 0; h->way && i < arrlen(c.args); i++) {
            const Iron_Type *t = bare(type_of(c.args[i].expr));
            if (t && t->kind == IRON_TYPE_FUNC) ask(h, c.args[i].expr, ASK_WITHIN);
        }
    } else if (mc && c.recv && !c.decl && is_handle(type_of(c.recv)) && same_object_method(mc->method)) {
        ask(h, c.recv, what);
    } else if (what == ASK_STORAGE && c.recv) {
        /* `xs.view_mut()`: the storage of its receiver. */
        ask_storage(h, c.recv, true);
    } else {
        /* Built in, or not Iron: what comes out is some part of what goes
         * in. */
        way_any(h);
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++) ask(h, c.args[i].expr, ASK_WITHIN);
        for (ptrdiff_t i = 0; c.joined && i < arrlen(c.args); i++)
            if (iron_borrow_summary_param(c.s, c.args[i].slot)->receives & IRON_BORROW_HANDS_IN_RESULT) ask_received(h, c.args[i].expr);
        /* (Every implementation in view says which globals it hands out.) */
        if (c.joined) handed_out(h, c.s, IRON_BORROW_HANDS_RESULT | (what == ASK_WITHIN || given_back(type_of(n)) ? IRON_BORROW_HANDS_IN_RESULT : 0));
        if (c.joined && (c.s->global_receives & IRON_BORROW_HANDS_IN_RESULT)) found(h, (Origin){ .slot = -1, .received = true });
        /* (Which of what it is given a function value returns, or takes out
         * of a channel there, is not known.) */
        if (n->kind == IRON_NODE_CALL && !c.decl && iron_borrow_value_call(h->table, n, NULL)) {
            ask_received(h, ((const Iron_CallExpr *)n)->callee);
            for (ptrdiff_t i = 0; i < arrlen(c.args); i++) ask_received(h, c.args[i].expr);
        }
        /* A function value: what the function it is returns. */
        if (!c.decl && n->kind == IRON_NODE_CALL) ask_function(h, ((const Iron_CallExpr *)n)->callee, what);
    }
    h->way = way;
    if (!makes) functions_return(h, &c);
    arrfree(c.args);
}

/* What a call of the function value `f` returns (#3699). A function of the
 * program says so in its summary, a lambda of this function where it is
 * written, and a parameter is the caller's to say. */
static void function_gives(Handles *h, const Iron_Node *f, Ask what) {
    const Iron_Node *fn = iron_borrow_function_value(f);
    if (!fn) fn = iron_borrow_global_callee(h->table, f);
    if (fn && fn->kind == IRON_NODE_LAMBDA) {
        ask_values(h, fn, NULL, NULL, what);
        return;
    }
    if (fn && fn->kind == IRON_NODE_FUNC_DECL) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, fn);
        if (h->received && s && s->global_receives) found(h, (Origin){ .slot = -1, .received = true });
        if (h->received || h->only_received) return;
        uint64_t hands = IRON_BORROW_HANDS_RESULT;
        if (what == ASK_WITHIN || (what == ASK_ITSELF && returns_param_type(fn))) hands |= IRON_BORROW_HANDS_IN_RESULT;
        handed_out(h, s, hands);
        return;
    }
    while (f->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)f)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        f = ((const Iron_UnaryExpr *)f)->operand;
    if (f->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)f)->resolved_sym;
        if (sym) ask_binding(h, sym, type_of(f), what);
        return;
    }
    ask_part(h, f, f->kind == IRON_NODE_FIELD_ACCESS && what != ASK_STORAGE ? what : ASK_WITHIN);
}

static void ask_function(Handles *h, const Iron_Node *f, Ask what) {
    if (!f || !given_back(type_of(f)) || !carries(h, type_of(f))) return;
    const char *way = h->way;
    way_any(h);
    function_gives(h, f, what);
    h->way = way;
}

static void ask(Handles *h, const Iron_Node *e, Ask what) {
    if (!e) return;
    if (given_back(type_of(e))) ask_function(h, e, what);
    else ask_part(h, e, what);
}

static void ask_part(Handles *h, const Iron_Node *e, Ask what) {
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
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
            if (h->way && is_whole_object(fa)) {
                ask(h, fa->object, ASK_WITHIN);
                return;
            }
            const char *way = h->way;
            way_in(h, fa->field);
            ask_field(h, fa->object, fa->field, what);
            h->way = way;
            return;
        }
        case IRON_NODE_INDEX: {
            const char *way = h->way;
            way_in(h, IRON_BORROW_READ_ITEM);
            ask(h, ((const Iron_IndexExpr *)e)->object, ASK_WITHIN);
            h->way = way;
            return;
        }
        case IRON_NODE_SLICE:        ask(h, ((const Iron_SliceExpr *)e)->object, what); return;
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            const char *way = h->way;
            if (u->op != (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) way_any(h);
            if (u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS && what != ASK_ITSELF)
                ask_storage(h, u->operand, true);
            if (what != ASK_STORAGE)
                ask(h, u->operand, u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS ? what : ASK_WITHIN);
            h->way = way;
            return;
        }
        case IRON_NODE_BINARY:
            ask(h, ((const Iron_BinaryExpr *)e)->left, what);
            ask(h, ((const Iron_BinaryExpr *)e)->right, what);
            return;
        case IRON_NODE_CALL: {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)e;
            ask_values(h, e, NULL, NULL, what);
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
        case IRON_NODE_METHOD_CALL:
            ask_values(h, e, NULL, NULL, what);   /* what is stored into the result */
            ask_call(h, e, what);
            return;
        case IRON_NODE_AWAIT: {
            /* The value the task returned. */
            const Iron_Symbol *sym = root_of(((const Iron_AwaitExpr *)e)->handle);
            if (sym && sym->decl_node) ask_values(h, sym->decl_node, sym->name, NULL, what);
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
        case IRON_NODE_ARRAY_LIT: {
            const char *way = h->way;
            way_any(h);
            for (int i = 0; what == ASK_WITHIN && i < ((const Iron_ArrayLit *)e)->element_count; i++)
                ask(h, ((const Iron_ArrayLit *)e)->elements[i], what);
            h->way = way;
            return;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            const char *way = h->way;
            way_any(h);
            for (int i = 0; what == ASK_WITHIN && i < ((const Iron_EnumConstruct *)e)->arg_count; i++)
                ask(h, ((const Iron_EnumConstruct *)e)->args[i], what);
            h->way = way;
            return;
        }
        default:
            return;
    }
}

static void begin(Handles *h, const void *object) {
    h->object = object;
    h->now = h->asked = h->seq;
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

/* The parameter of the slot, when it is written in the declaration. */
static const Iron_Param *param_of_slot(const Handles *h, int slot) {
    Iron_Node **params = h->decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)h->decl)->params
                                                              : ((const Iron_MethodDecl *)h->decl)->params;
    int count = h->decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)h->decl)->param_count
                                                     : ((const Iron_MethodDecl *)h->decl)->param_count;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, h->decl);
    for (int i = 0; i < count; i++)
        if (params[i] && params[i]->kind == IRON_NODE_PARAM && iron_borrow_summary_slot(s, h->decl, i) == slot)
            return (const Iron_Param *)params[i];
    return NULL;
}

/* Is the parameter of the slot a function? */
static bool function_slot(const Handles *h, int slot) {
    const Iron_Param *p = param_of_slot(h, slot);
    return p && given_back(p->resolved_type);
}

/* A call that is given a function uses what that one took out of a channel. */
static void report_received(Handles *h, const Origin *o, const char *name, bool write) {
    h->uses->received(h->write_ctx, h->at, o->slot < 0 ? NULL : (const Iron_Node *)param_of_slot(h, o->slot), name, write);
}

/* What was found is written. */
static void written(Handles *h) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        if (o->received) {
            const Iron_ObjectDecl *od = h->object;
            if (h->uses) report_received(h, o, od && od->kind == IRON_NODE_OBJECT_DECL && od->name ? od->name : "", true);
            if (h->own && iron_borrow_add_received(h->own, o->slot, od && od->kind == IRON_NODE_OBJECT_DECL && od->name ? od->name : "",
                                                   true, h->arena))
                h->changed = true;
            continue;
        }
        if (o->slot < 0) {
            if (h->write && o->global->decl) h->write(h->write_ctx, h->at, o->global->decl, o->global->name);
            if (!h->own) continue;
            if (iron_borrow_summary_add_renamed_write(h->own, o->global, h->decl, h->arena))
                h->changed = true;
            continue;
        }
        const Iron_Param *given = h->uses && h->uses->result ? param_of_slot(h, o->slot) : NULL;
        if (given && may_run(h, given->resolved_type))
            h->uses->result(h->write_ctx, h->at, (const Iron_Node *)given, o->shared != IRON_BORROW_SHARED_OWN);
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

static void write_storage(Handles *h, const Iron_Node *e) {
    begin(h, object_behind(type_of(e)));
    /* `g.bump()`, `poke(g)` for a pointer: recorded where the place names
     * the global. */
    const Iron_Node *place = e;
    while (place && place->kind == IRON_NODE_UNARY &&
           ((const Iron_UnaryExpr *)place)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        place = ((const Iron_UnaryExpr *)place)->operand;
    ask_storage(h, place, false);
    written(h);
}

static void write_place(Handles *h, const Iron_Node *place) {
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
    begin(h, object);
    ask_place(h, place, false);
    written(h);
}

static void write_shared(Handles *h, const Iron_Node *e, uint8_t shared) {
    /* (of a function: the handle it returns) */
    const Iron_Type *t = given_back(type_of(e)) ? given_back(type_of(e)) : type_of(e);
    if ((shared & IRON_BORROW_SHARED_OWN) && is_handle(t)) {
        begin(h, object_behind(t));
        ask(h, e, ASK_ITSELF);
        written(h);
    }
    if ((shared & IRON_BORROW_SHARED_WITHIN) || ((shared & IRON_BORROW_SHARED_OWN) && !is_handle(t))) {
        begin(h, NULL);
        ask(h, e, ASK_WITHIN);
        written(h);
    }
}

static void hand(Handles *h, uint64_t where);
static void hand_channels(Handles *h, const Iron_Node *e, uint64_t where);

/* The type of a parameter, or of the receiver by its method. */
static const Iron_Type *param_type(const Handles *h, const Iron_Node *param) {
    if (param->kind == IRON_NODE_PARAM) return ((const Iron_Param *)param)->resolved_type;
    const Iron_Symbol *sym = param->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)param)->owner_sym : NULL;
    (void)h;
    return sym ? sym->type : NULL;
}

/* ── Which function a value is (#4022) ───────────────────────────────────── */

/* A parameter of this function whose caller knows, the receiver by its method,
 * and the field of it that is meant, NULL: any. */
typedef struct { const Iron_Node *decl; const char *field; } FnParam;

typedef struct {
    const Iron_Node **fns;      /* stb_ds: functions with a summary */
    FnParam          *params;   /* stb_ds */
    bool              open;     /* it may be one that is not in view */
} Fns;

static void fns_free(Fns *f) {
    arrfree(f->fns);
    arrfree(f->params);
}

static bool may_run(Handles *h, const Iron_Type *t) {
    if (!t) return false;
    ptrdiff_t at = hmgeti(h->may_run, t);
    if (at < 0) {
        bool yes = iron_borrow_type_may_run(h->table, t);
        hmput(h->may_run, t, yes);
        return yes;
    }
    return h->may_run[at].value;
}

static void add_once(const Iron_Node ***list, const Iron_Node *n) {
    for (ptrdiff_t i = 0; i < arrlen(*list); i++)
        if ((*list)[i] == n) return;
    arrput(*list, n);
}

static void fns_of_type(Handles *h, const Iron_Type *t, Fns *out) {
    out->open |= iron_borrow_functions_of_type(h->table, t, &out->fns);
}

typedef struct { const Iron_Node *decl; const char *name, *field; } FnKey;
typedef struct { FnKey key; int value; } FnSeen;

typedef struct { const Iron_BorrowSummaries *table; bool only; } InitGives;

/* May a callee put another function in `e`, a place of the new object or of what
 * the `init` was given? (One of a local is met where the local is named.) */
static bool may_be_put(const Iron_BorrowSummaries *table, const Iron_Node *e) {
    bool moves = false;
    for (const Iron_Node *x = e; x;) {
        if (x->kind == IRON_NODE_FIELD_ACCESS) {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)x;
            moves = moves || (iron_borrow_type_may_run(table, type_of(x)) && iron_borrow_function_field_moves(table, type_of(fa->object), fa->field));
            x = fa->object;
        } else if (x->kind == IRON_NODE_INDEX) x = ((const Iron_IndexExpr *)x)->object;
        else if (x->kind == IRON_NODE_UNARY) x = ((const Iron_UnaryExpr *)x)->operand;
        else if (x->kind == IRON_NODE_METHOD_CALL) x = ((const Iron_MethodCallExpr *)x)->object;
        else break;
    }
    return moves || iron_borrow_functions_move(table, type_of(e), NULL, true);
}

static bool init_visit(Iron_Visitor *v, Iron_Node *n) {
    InitGives *g = v->ctx;
    if (!g->only) return false;
    if (n->kind == IRON_NODE_LAMBDA) g->only = false;
    /* `self.arm()`, `self.part.arm()`, `Tool.arm(self)`: another one may be there. */
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        if (mc->object && !is_type_name(mc->object) && may_be_put(g->table, mc->object)) g->only = false;
        for (int i = 0; g->only && i < mc->arg_count; i++)
            if (mc->args[i] && may_be_put(g->table, mc->args[i])) g->only = false;
    }
    if (n->kind < IRON_NODE_INT_LIT || n->kind > IRON_NODE_AWAIT || !iron_borrow_type_may_run(g->table, type_of(n))) return g->only;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (n->kind != IRON_NODE_FIELD_ACCESS &&
        !(d && (d->kind == IRON_NODE_PARAM || d->kind == IRON_NODE_METHOD_DECL)))
        g->only = false;
    return g->only;
}

bool iron_borrow_init_keeps_given(const Iron_BorrowSummaries *table, const Iron_Node *init) {
    const Iron_Node *body = is_init(init) ? ((const Iron_MethodDecl *)init)->body : NULL;
    if (!body || iron_borrow_decl_is_foreign(init)) return false;
    InitGives g = { table, true };
    Iron_Visitor v = { &g, init_visit, NULL };
    iron_ast_walk((Iron_Node *)body, &v);
    return g.only;
}

static void fns_at(Handles *h, const Iron_Node *e, const char *field, Fns *out, FnSeen **seen);

static void fns_of_binding(Handles *h, const Iron_Symbol *sym, const Iron_Type *t, const char *field, Fns *out, FnSeen **seen) {
    const Iron_Node *d = sym->decl_node;
    FnKey k;
    memset(&k, 0, sizeof(k));
    k.decl = d;
    k.name = sym->name;
    k.field = field;
    if (hmgeti(*seen, k) >= 0) return;
    hmput(*seen, k, 1);
    bool given = h->decl && (d->kind == IRON_NODE_PARAM || d == h->decl) && slot_of(h, sym) >= 0;
    if (given) {
        const FnParam at = { d, field && *field != '*' ? field : NULL };
        bool had = false;
        for (ptrdiff_t i = 0; !had && i < arrlen(out->params); i++)
            had = out->params[i].decl == d && (!at.field ? !out->params[i].field
                                                         : out->params[i].field && strcmp(out->params[i].field, at.field) == 0);
        if (!had) arrput(out->params, at);
    }
    ptrdiff_t at = hmgeti(h->values, d);
    /* A parameter of a lambda, what a pattern takes apart elsewhere. */
    /* (And what a lambda captured, whatever the lambda gives it itself.) */
    if (!given && (at < 0 || d->kind == IRON_NODE_PARAM || captured(h, sym))) fns_of_type(h, t, out);
    for (ptrdiff_t i = 0; at >= 0 && i < arrlen(h->values[at].value); i++) {
        const Value v = h->values[at].value[i];
        if (v.name && sym->name && strcmp(v.name, sym->name) != 0) continue;
        /* (`h.g(f)`: what the function keeps is not in `h`.) */
        if (v.sent || v.sent_global || v.channel || v.kept || v.to_value) continue;
        if (v.how == VALUE_INTO && v.field && field && *v.field != '*' && strcmp(v.field, field) != 0) continue;
        if (!v.expr || v.received || v.held) fns_of_type(h, t, out);
        else fns_at(h, v.expr, v.how == VALUE_WHOLE ? field : NULL, out, seen);
    }
}

/* The functions that the value `e`, or with `field` that field of it, is or
 * holds. */
/* May the function that the value has be another one by now, put there by a
 * name of the object that is not followed: `G = a`, and `G.g = bump` in a
 * callee? (Of what this function is given the caller is asked, for all the
 * program does.) */
static bool changed_elsewhere(const Handles *h, const Iron_Node *e, const char *field) {
    if (!iron_borrow_function_put(h->table, NULL)) return false;
    bool put = field && iron_borrow_function_field_moves(h->table, type_of(e), field);
    /* A `copy` block may have, in any copy: the caller does not see it. */
    if (iron_borrow_copy_block_in(type_of(e)) && (put || iron_borrow_functions_move(h->table, type_of(e), field, true))) return true;
    bool shared = is_handle(type_of(e)) || is_pointer(type_of(e));
    const Iron_Node *x = e;
    while (x && (x->kind == IRON_NODE_FIELD_ACCESS || x->kind == IRON_NODE_INDEX || x->kind == IRON_NODE_UNARY)) {
        if (x->kind == IRON_NODE_FIELD_ACCESS) {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)x;
            bool moves = iron_borrow_function_field_moves(h->table, type_of(fa->object), fa->field);
            if (moves && iron_borrow_copy_block_in(type_of(fa->object))) return true;
            put = put || moves;
            x = fa->object;
        } else if (x->kind == IRON_NODE_INDEX) {
            put = put || iron_borrow_function_put(h->table, "");
            x = ((const Iron_IndexExpr *)x)->object;
        } else {
            x = ((const Iron_UnaryExpr *)x)->operand;
        }
        shared = shared || is_handle(type_of(x)) || is_pointer(type_of(x));
    }
    const Iron_Symbol *sym = x && x->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)x)->resolved_sym : NULL;
    if (h->decl && sym && sym->decl_node && (sym->decl_node->kind == IRON_NODE_PARAM || sym->decl_node == h->decl) && slot_of(h, sym) >= 0)
        return false;
    return (shared && put) || iron_borrow_functions_move(h->table, type_of(e), field, shared);
}

static void fns_at(Handles *h, const Iron_Node *e, const char *field, Fns *out, FnSeen **seen) {
    if (!e) return;
    const Iron_Type *t = type_of(e);
    if (e->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)e)->desugared) {
        fns_at(h, ((const Iron_CallExpr *)e)->desugared, field, out, seen);
        return;
    }
    if (e->kind == IRON_NODE_CONSTRUCT && ((const Iron_ConstructExpr *)e)->desugared) {
        fns_at(h, ((const Iron_ConstructExpr *)e)->desugared, field, out, seen);
        return;
    }
    if (!may_run(h, t)) return;
    if (changed_elsewhere(h, e, field)) fns_of_type(h, t, out);
    switch ((int)e->kind) {
        case IRON_NODE_LAMBDA: {
            const Iron_Node *code = iron_borrow_lambda_code(h->table, e);
            if (code) add_once(&out->fns, code);
            return;
        }
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (d && sym->sym_kind == IRON_SYM_FUNCTION && d->kind == IRON_NODE_FUNC_DECL) {
                add_once(&out->fns, d);
            } else if (d && !is_global(d)) {
                fns_of_binding(h, sym, t, field, out, seen);
            } else {
                const Iron_Node *f = d ? iron_borrow_global_callee(h->table, e) : NULL;
                if (f) add_once(&out->fns, f);
                else fns_of_type(h, t, out);
            }
            return;
        }
        case IRON_NODE_FIELD_ACCESS:
            fns_at(h, ((const Iron_FieldAccess *)e)->object, ((const Iron_FieldAccess *)e)->field, out, seen);
            return;
        case IRON_NODE_INDEX: fns_at(h, ((const Iron_IndexExpr *)e)->object, NULL, out, seen); return;
        case IRON_NODE_SLICE: fns_at(h, ((const Iron_SliceExpr *)e)->object, NULL, out, seen); return;
        case IRON_NODE_RC:    fns_at(h, ((const Iron_RcExpr *)e)->inner, field, out, seen); return;
        case IRON_NODE_HEAP:  fns_at(h, ((const Iron_HeapExpr *)e)->inner, field, out, seen); return;
        case IRON_NODE_UNARY:
            if (((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
                fns_at(h, ((const Iron_UnaryExpr *)e)->operand, field, out, seen);
            else fns_of_type(h, t, out);
            return;
        case IRON_NODE_BINARY:
            fns_at(h, ((const Iron_BinaryExpr *)e)->left, field, out, seen);
            fns_at(h, ((const Iron_BinaryExpr *)e)->right, field, out, seen);
            return;
        case IRON_NODE_ARRAY_LIT:
            for (int i = 0; i < ((const Iron_ArrayLit *)e)->element_count; i++)
                fns_at(h, ((const Iron_ArrayLit *)e)->elements[i], NULL, out, seen);
            return;
        case IRON_NODE_ENUM_CONSTRUCT:
            for (int i = 0; i < ((const Iron_EnumConstruct *)e)->arg_count; i++)
                fns_at(h, ((const Iron_EnumConstruct *)e)->args[i], NULL, out, seen);
            return;
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT: break;
        default:
            fns_of_type(h, t, out);
            return;
    }
    Call c;
    call_of(h, e, &c);
    const Iron_Type *made = behind(t);
    const Iron_ObjectDecl *od = made && made->kind == IRON_TYPE_OBJECT ? made->object.decl : NULL;
    if (makes_object(h, e)) {
        /* `Hook(a, b)`: one argument for each field, or an `init`. */
        bool each = !c.decl && od && od->field_count == (int)arrlen(c.args);
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
            const Iron_Field *f = each ? (const Iron_Field *)od->fields[i] : NULL;
            if (field && f && f->name && strcmp(f->name, field) != 0) continue;
            fns_at(h, c.args[i].expr, NULL, out, seen);
        }
        if (!each && (!c.decl || !iron_borrow_init_keeps_given(h->table, c.decl))) fns_of_type(h, t, out);
    } else {
        /* An element or a copy of what the receiver has; else any. */
        static const char *const same[] = { "get", "copy", "first", "last", "pop", "take", "shared", "weak", "view", "view_mut", NULL };
        const char *m = e->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)e)->method : NULL;
        bool part = false;
        for (int i = 0; m && c.recv && !c.decl && !orders(type_of(c.recv)) && !part && same[i]; i++) part = strcmp(m, same[i]) == 0;
        part = part && !iron_borrow_value_call(h->table, e, NULL);
        if (!part) fns_of_type(h, t, out);
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++)
            fns_at(h, c.args[i].expr, part && strcmp(m, "get") != 0 && strcmp(m, "first") != 0 && strcmp(m, "last") != 0 ? field : NULL, out, seen);
    }
    arrfree(c.args);
}

static Fns fns_in(Handles *h, const Iron_Node *e, const char *field) {
    Fns out = { NULL, NULL, false };
    FnSeen *seen = NULL;
    fns_at(h, e, field, &out, &seen);
    hmfree(seen);
    return out;
}

/* The functions that a call of a function value may run. */
static Fns fns_called(Handles *h, const Iron_Node *n) {
    if (n->kind == IRON_NODE_CALL) return fns_in(h, ((const Iron_CallExpr *)n)->callee, NULL);
    return fns_in(h, ((const Iron_MethodCallExpr *)n)->object, ((const Iron_MethodCallExpr *)n)->method);
}

/* A lambda that the code names is read where it is written. */
static bool read_in_place(const Iron_Node *e) {
    const Iron_Node *f = iron_borrow_function_value(e);
    return f && f->kind == IRON_NODE_LAMBDA;
}

/* What the function does with what it is given (IRON_BORROW_FN_*). */
static uint8_t fn_does(const Iron_BorrowSummaries *table, const Iron_Node *f) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, f);
    if (!s) return IRON_BORROW_FN_WRITES;
    uint8_t does = 0;
    for (int k = 0; k < s->param_count; k++) {
        const Iron_BorrowParamSummary *p = &s->params[k];
        if (p->shared_writes || p->writes || p->changes) does |= IRON_BORROW_FN_WRITES;
        if (p->sends & IRON_BORROW_SENDS_GLOBAL) does |= IRON_BORROW_FN_SENDS;
        if (p->sends & ~IRON_BORROW_SENDS_GLOBAL) does |= IRON_BORROW_FN_SENDS_ON_GIVEN;
    }
    return does;
}

#define FN_ANYTHING (IRON_BORROW_FN_WRITES | IRON_BORROW_FN_SENDS | IRON_BORROW_FN_SENDS_ON_GIVEN)

static uint8_t fns_do(const Handles *h, const Fns *f) {
    uint8_t does = f->open ? FN_ANYTHING : 0;
    for (ptrdiff_t i = 0; i < arrlen(f->fns); i++) does |= fn_does(h->table, f->fns[i]);
    return does;
}

static bool is_function(const Iron_Type *t) {
    t = bare(t);
    return t && t->kind == IRON_TYPE_FUNC;
}

/* `func() -> T` is given nothing by whoever calls it. */
static bool takes_nothing(const Iron_Type *t) {
    t = bare(t);
    return t && t->kind == IRON_TYPE_FUNC && t->func.param_count == 0;
}

/* And `func() -> Void` gives nothing to whoever is given it. */
static bool does_only(const Iron_Type *t) { return takes_nothing(t) && !given_back(t); }

/* The summary comes from a text, which has no `given`. */
static bool from_text(const Call *c) {
    return c->s && (c->s->declared || (c->decl && iron_origin_is_library_stub(c->decl->span.filename)));
}

/* Where the callee gives argument `i` to functions: `given`, and `hands` where
 * that says it. */
static uint64_t given_to(const Call *c, ptrdiff_t i, ptrdiff_t f) {
    const Iron_BorrowParamSummary *p = iron_borrow_summary_param(c->s, c->args[i].slot);
    return p->given | (is_function(type_of(c->args[f].expr)) || from_text(c) ? p->hands : 0);
}

/* Does the callee give argument `i` to a function in argument `f`? */
static bool gives(const Call *c, ptrdiff_t i, ptrdiff_t f) {
    if (c->plain || takes_nothing(type_of(c->args[f].expr)) || does_only(type_of(c->args[i].expr))) return false;
    /* `h.g(h.o)` in the callee: the function and the object are in one argument. */
    if (i == f) return says_received(c) && (iron_borrow_summary_param(c->s, c->args[i].slot)->given & slot_bit(c->args[f].slot)) != 0;
    if (says_received(c)) return (given_to(c, i, f) & slot_bit(c->args[f].slot)) != 0 || (!c->told && is_function(type_of(c->args[f].expr)));
    return is_function(type_of(c->args[f].expr));
}

static bool gives_channel(const Call *c, ptrdiff_t i, ptrdiff_t f) {
    if (!leads_to_channel(type_of(c->args[i].expr))) return false;
    if (gives(c, i, f)) return true;
    if (i == f) return false;
    if (!says_received(c) || !(is_function(type_of(c->args[f].expr)) || from_text(c))) return false;
    return (iron_borrow_summary_param(c->s, c->args[i].slot)->hands_channel & slot_bit(c->args[f].slot)) != 0;
}

static bool gives_global(const Call *c, const Iron_BorrowGlobal *g, ptrdiff_t f) {
    uint64_t to = g->given | (is_function(type_of(c->args[f].expr)) || from_text(c) ? g->hands : 0);
    return (to & slot_bit(c->args[f].slot)) != 0;
}

static bool gives_global_channel(const Call *c, ptrdiff_t f) {
    uint64_t to = c->s->global_channel_given | (is_function(type_of(c->args[f].expr)) || from_text(c) ? c->s->global_receives : 0);
    return (to & slot_bit(c->args[f].slot)) != 0;
}

/* The functions in argument `f` that the callee gives something: those of one
 * field, when it says which. */
static Fns fns_given(Handles *h, const Call *c, ptrdiff_t f) {
    const char *field = NULL;
    if (says_received(c) && !from_text(c) && !is_function(type_of(c->args[f].expr))) {
        field = iron_borrow_summary_param(c->s, c->args[f].slot)->given_field;
        if (field && *field == '*') field = NULL;
    }
    return fns_in(h, c->args[f].expr, field);
}

/* What the functions do that a call gives to a function in argument `f`, those
 * of other arguments included: `run(pass, bump)`, where `run` calls `k(g)`.
 * `run`: what the call of a function value may run, else NULL. One that is
 * itself given to a function that is not known here may be given any. */
static uint8_t given_functions_do(Handles *h, const Call *c, ptrdiff_t f, const Fns *run) {
    ptrdiff_t first = run && c->recv ? 1 : 0;
    if (run ? f < first : !says_received(c)) return 0;
    if (run && (run->open || arrlen(run->params))) return FN_ANYTHING;
    uint8_t does = 0;
    const Iron_Type *t = bare(type_of(c->args[f].expr));
    for (int i = 0; !run && from_text(c) && t && t->kind == IRON_TYPE_FUNC && i < t->func.param_count; i++)
        if (may_run(h, t->func.param_types[i])) return FN_ANYTHING;
    for (ptrdiff_t k = 0; k < (run ? arrlen(run->fns) : 1); k++) {
        const Iron_BorrowSummary *s = run ? iron_borrow_summary_of(h->table, run->fns[k]) : c->s;
        if (!s) return FN_ANYTHING;
        int slot = run ? (int)(f - first) : c->args[f].slot;
        const Iron_BorrowParamSummary *own = iron_borrow_summary_param(s, slot);
        does |= own->given_fn;
        for (ptrdiff_t i = first; i < arrlen(c->args); i++) {
            int at = run ? (int)(i - first) : c->args[i].slot;
            if (i == f ? !(own->given & slot_bit(slot)) : !may_run(h, type_of(c->args[i].expr))) continue;
            if (i != f && ((own->given | own->hands) & slot_bit(at))) return FN_ANYTHING;
            const Iron_BorrowParamSummary *p = iron_borrow_summary_param(s, at);
            if (i != f && !((p->given | (is_function(type_of(c->args[f].expr)) ? p->hands : 0)) & slot_bit(slot))) continue;
            Fns g = fns_in(h, c->args[i].expr, NULL);
            does |= fns_do(h, &g);
            fns_free(&g);
        }
    }
    return does;
}

/* May the type of a parameter of the function run something? */
static bool runs_param(Handles *h, const Iron_Node *f, int slot) {
    Iron_Node **params = f->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)f)->params : NULL;
    int count = f->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)f)->param_count : 0;
    return slot >= 0 && slot < count && params[slot] && params[slot]->kind == IRON_NODE_PARAM &&
           may_run(h, ((const Iron_Param *)params[slot])->resolved_type);
}

/* The globals whose handles `f` gives to a function that it is given. */
static bool gives_given(Handles *h, const Iron_Node *f, const Iron_BorrowSummary *s, const Iron_BorrowGlobal *g) {
    for (int j = 0; j < s->param_count; j++)
        if (((g->hands | g->given) & slot_bit(j)) && runs_param(h, f, j)) return true;
    return false;
}

/* What `f` does with what it is given when a function it is given `does` that:
 * `func pass(o, g) { g(hub, o) }` (IRON_BORROW_FN_*). */
static uint8_t does_inside(Handles *h, const Iron_Node *f, uint8_t does) {
    const Iron_BorrowSummary *s = does ? iron_borrow_summary_of(h->table, f) : NULL;
    uint8_t out = 0;
    for (int j = 0; s && j < s->param_count; j++) {
        if (!runs_param(h, f, j)) continue;
        bool object = false, channel = false;
        for (int i = 0; i < s->param_count; i++) {
            uint64_t to = s->params[i].given | (i == j ? 0 : s->params[i].hands);
            object |= (to & slot_bit(j)) != 0;
            channel |= ((to | (i == j ? 0 : s->params[i].hands_channel)) & slot_bit(j)) != 0;
        }
        if (!object) continue;
        out |= does & (IRON_BORROW_FN_WRITES | IRON_BORROW_FN_SENDS);
        if (!(does & IRON_BORROW_FN_SENDS_ON_GIVEN)) continue;
        if ((s->global_channel_given | s->global_receives) & slot_bit(j)) out |= IRON_BORROW_FN_SENDS;
        if (channel) out |= IRON_BORROW_FN_SENDS_ON_GIVEN;
    }
    return out;
}

/* This function gives what is found, or a function that `does` that, to one
 * that is in its parameter `param`. */
/* What is given goes to a function in that field of the parameter. */
static void gives_to_field(Handles *h, int slot, const FnParam *param) {
    if (is_function(param_type(h, param->decl))) return;
    if (iron_borrow_summary_give_field(&h->own->params[slot], param->field)) h->changed = true;
}

static void leave_own(Handles *h, const FnParam *param) {
    Iron_Symbol sym;
    memset(&sym, 0, sizeof(sym));
    sym.decl_node = (Iron_Node *)param->decl;
    int slot = slot_of(h, &sym);
    for (ptrdiff_t i = arrlen(h->found) - 1; i >= 0; i--)
        if (h->found[i].slot == slot && !h->found[i].received) arrdel(h->found, i);
}

static void give_found(Handles *h, const FnParam *param, bool function) {
    Iron_Symbol sym;
    memset(&sym, 0, sizeof(sym));
    sym.decl_node = (Iron_Node *)param->decl;
    int slot = slot_of(h, &sym);
    if (!h->own || slot < 0) return;
    if (function) {
        leave_own(h, param);
        hand(h, slot_bit(slot));
        return;
    }
    if (arrlen(h->found)) gives_to_field(h, slot, param);
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        if (o->received) {
            /* (an object of whoever sent it: the function may write it) */
            if (iron_borrow_add_received(h->own, o->slot, "", true, h->arena)) h->changed = true;
        } else if (o->slot < 0) {
            Iron_BorrowGlobal g = *o->global;
            g.hands = 0;
            g.given = slot_bit(slot);
            if (iron_borrow_summary_hand_global(h->own, &g, h->arena)) h->changed = true;
        } else if (o->slot < h->own->param_count && !(h->own->params[o->slot].given & slot_bit(slot))) {
            h->own->params[o->slot].given |= slot_bit(slot);
            h->changed = true;
        }
    }
    /* A stub has no other way to say it. */
    if (iron_borrow_functions_open(h->table)) hand(h, slot_bit(slot));
}

static void give_functions(Handles *h, const FnParam *param, uint8_t does) {
    Iron_Symbol sym;
    memset(&sym, 0, sizeof(sym));
    sym.decl_node = (Iron_Node *)param->decl;
    int slot = slot_of(h, &sym);
    if (!h->own || slot < 0 || slot >= h->own->param_count || !does) return;
    gives_to_field(h, slot, param);
    if (!(does & ~h->own->params[slot].given_fn)) return;
    h->own->params[slot].given_fn |= does;
    h->changed = true;
}

/* The same of the value `e`. */
static void give(Handles *h, const FnParam *param, const Iron_Node *e) {
    if (!h->own || takes_nothing(param_type(h, param->decl)) || does_only(type_of(e))) return;
    bool function = is_function(param_type(h, param->decl));
    begin(h, NULL);
    ask(h, e, ASK_ITSELF);
    ask(h, e, ASK_WITHIN);
    /* (A part of the parameter that threads may share as it is: an example of a
     * data set, given to the function of that set.) */
    Iron_ThreadPart part;
    if (!function && type_of(e) && !may_run(h, type_of(e)) && !iron_thread_unsafe_type(type_of(e), false, false, &part)) leave_own(h, param);
    give_found(h, param, function);
    Iron_Symbol sym;
    memset(&sym, 0, sizeof(sym));
    sym.decl_node = (Iron_Node *)param->decl;
    int slot = slot_of(h, &sym);
    if (slot < 0 || slot >= h->own->param_count) return;
    if (!iron_borrow_type_inert(type_of(e)) || may_run(h, type_of(e))) gives_to_field(h, slot, param);
    uint64_t bit = slot_bit(slot);
    if (function) {
        hand_channels(h, e, bit);
    } else if (leads_to_channel(type_of(e))) {
        begin(h, NULL);
        ask_received(h, e);
        for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
            int from = h->found[i].slot;
            uint64_t *to = from < 0 ? &h->own->global_channel_given : from < h->own->param_count ? &h->own->params[from].given : NULL;
            if (!to || (*to & bit)) continue;
            *to |= bit;
            h->changed = true;
        }
    }
    if (!may_run(h, type_of(e))) return;
    Fns f = fns_in(h, e, NULL);
    give_functions(h, param, fns_do(h, &f));
    for (ptrdiff_t i = 0; i < arrlen(f.params); i++) {
        memset(&sym, 0, sizeof(sym));
        sym.decl_node = (Iron_Node *)f.params[i].decl;
        int from = slot_of(h, &sym);
        if (from < 0 || from >= h->own->param_count || (h->own->params[from].given & bit)) continue;
        h->own->params[from].given |= bit;
        h->changed = true;
    }
    fns_free(&f);
}

static void write_global(Handles *h, const Iron_BorrowGlobal *g) {
    begin(h, NULL);
    found(h, (Origin){ .slot = -1, .global = g });
    written(h);
}

/* What a call writes by the function values it runs, or that its callee runs
 * for it. What a parameter does, the caller knows: it is told what goes there. */
static void value_writes(Handles *h, const Iron_Node *n, const Call *c) {
    ptrdiff_t count = arrlen(c->args);
    bool valued = !c->decl && iron_borrow_value_call(h->table, n, NULL) &&
                  !(n->kind == IRON_NODE_CALL && read_in_place(((const Iron_CallExpr *)n)->callee));
    Fns run = valued ? fns_called(h, n) : (Fns){ NULL, NULL, false };
    if (valued) {
        ptrdiff_t first = c->recv ? 1 : 0;
        for (ptrdiff_t i = first; i < count; i++) {
            const Iron_Node *x = c->args[i].expr;
            bool writes = run.open;
            for (ptrdiff_t k = 0; !writes && k < arrlen(run.fns); k++) {
                const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, run.fns[k]);
                const Iron_BorrowParamSummary *p = s ? iron_borrow_summary_param(s, (int)(i - first)) : NULL;
                writes = !p || p->shared_writes || p->writes || p->changes;
                for (ptrdiff_t j = first; !writes && j < count; j++) {
                    if (!((p->given | (j == i ? 0 : p->hands)) & slot_bit((int)(j - first))) || !may_run(h, type_of(c->args[j].expr))) continue;
                    Fns g = fns_in(h, c->args[j].expr, NULL);
                    writes = (fns_do(h, &g) & IRON_BORROW_FN_WRITES) != 0;
                    fns_free(&g);
                }
            }
            if (writes && !orders(type_of(x))) write_shared(h, x, IRON_BORROW_SHARED_WITHIN);
            /* `k(bump)`: what `k` gives to it. */
            if (may_run(h, type_of(x)) && !read_in_place(x)) {
                Fns g = fns_in(h, x, NULL);
                bool writer = (fns_do(h, &g) & IRON_BORROW_FN_WRITES) != 0;
                for (ptrdiff_t k = 0; k < arrlen(run.fns); k++) {
                    const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, run.fns[k]);
                    for (int w = 0; s && w < s->handed_global_count; w++) {
                        const Iron_BorrowGlobal *from = &s->handed_globals[w];
                        if (!((from->hands | from->given) & slot_bit((int)(i - first)))) continue;
                        if (writer) write_global(h, from);
                        for (ptrdiff_t p = 0; p < arrlen(g.params); p++) {
                            begin(h, NULL);
                            found(h, (Origin){ .slot = -1, .global = from });
                            give_found(h, &g.params[p], is_function(param_type(h, g.params[p].decl)));
                        }
                    }
                }
                fns_free(&g);
            }
            for (ptrdiff_t p = 0; p < arrlen(run.params); p++) give(h, &run.params[p], x);
        }
    }
    for (ptrdiff_t f = 0; f < count; f++) {
        const Iron_Node *e = c->args[f].expr;
        if (!may_run(h, type_of(e)) || read_in_place(e) || (!says_received(c) && !is_function(type_of(e)))) continue;
        Fns g = fns_given(h, c, f);
        uint8_t does = given_functions_do(h, c, f, valued ? &run : NULL);
        bool writes = (fns_do(h, &g) & IRON_BORROW_FN_WRITES) != 0;
        for (ptrdiff_t k = 0; !writes && k < arrlen(g.fns); k++) writes = (does_inside(h, g.fns[k], does) & IRON_BORROW_FN_WRITES) != 0;
        for (ptrdiff_t i = 0; i < count; i++) {
            if (!(gives(c, i, f) || (says_received(c) && gives_channel(c, i, f))) || (c->recv == c->args[i].expr && !c->decl && iron_borrow_value_call(h->table, n, NULL))) continue;
            if (writes && !orders(type_of(c->args[i].expr))) write_shared(h, c->args[i].expr, IRON_BORROW_SHARED_WITHIN);
            for (ptrdiff_t p = 0; says_received(c) && p < arrlen(g.params); p++) give(h, &g.params[p], c->args[i].expr);
        }
        /* And with the handles of globals the callee gives it. */
        for (int w = 0; says_received(c) && w < c->s->handed_global_count; w++) {
            const Iron_BorrowGlobal *from = &c->s->handed_globals[w];
            if (!gives_global(c, from, f)) continue;
            if (writes) write_global(h, from);
            for (ptrdiff_t p = 0; p < arrlen(g.params); p++) {
                begin(h, NULL);
                found(h, (Origin){ .slot = -1, .global = from });
                give_found(h, &g.params[p], is_function(param_type(h, g.params[p].decl)));
            }
        }
        /* `run(pass)`, where `run` calls `k(bump)`, and `pass` calls `g(cur)`. */
        for (ptrdiff_t p = 0; p < arrlen(g.params); p++) give_functions(h, &g.params[p], does);
        for (ptrdiff_t k = 0; (does & IRON_BORROW_FN_WRITES) && k < arrlen(g.fns); k++) {
            const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, g.fns[k]);
            for (int w = 0; s && w < s->handed_global_count; w++)
                if (gives_given(h, g.fns[k], s, &s->handed_globals[w])) write_global(h, &s->handed_globals[w]);
        }
        fns_free(&g);
    }
    fns_free(&run);
}

/* ── Sends by a function value ───────────────────────────────────────────── */

static void add_send(Iron_BorrowValueSend **out, const Iron_Node *value, const Iron_Node *channel, const Iron_Node *callee) {
    for (ptrdiff_t i = 0; i < arrlen(*out); i++)
        if ((*out)[i].value == value && (*out)[i].channel == channel) return;
    arrput(*out, ((Iron_BorrowValueSend){ value, channel, callee }));
}

static void value_sends(Handles *h, const Iron_Node *n, Iron_BorrowValueSend **out) {
    Call c;
    call_of(h, n, &c);
    ptrdiff_t count = arrlen(c.args);
    bool value = iron_borrow_value_call(h->table, n, NULL);
    ptrdiff_t first = value && c.recv ? 1 : 0;
    bool valued = value && !c.decl && !(n->kind == IRON_NODE_CALL && read_in_place(((const Iron_CallExpr *)n)->callee));
    Fns run = valued ? fns_called(h, n) : (Fns){ NULL, NULL, false };
    if (valued) {
        for (ptrdiff_t k = 0; k < arrlen(run.fns); k++) {
            const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, run.fns[k]);
            for (ptrdiff_t i = first; s && i < count; i++) {
                const Iron_Node *x = c.args[i].expr;
                uint64_t sends = iron_borrow_summary_param(s, (int)(i - first))->sends;
                if (sends & IRON_BORROW_SENDS_GLOBAL) add_send(out, x, NULL, run.fns[k]);
                for (ptrdiff_t at = first; at < count; at++) {
                    if (!leads_to_channel(type_of(c.args[at].expr))) continue;
                    if (sends & slot_bit((int)(at - first))) add_send(out, x, c.args[at].expr, run.fns[k]);
                    if (i == first && (s->global_sends & slot_bit((int)(at - first)))) add_send(out, NULL, c.args[at].expr, run.fns[k]);
                }
            }
            if (s && (s->global_sends & IRON_BORROW_SENDS_GLOBAL)) add_send(out, NULL, NULL, run.fns[k]);
        }
        for (ptrdiff_t i = first; run.open && i < count; i++) {
            const Iron_Node *x = c.args[i].expr;
            if (iron_borrow_type_inert(type_of(x))) continue;
            if (!orders(type_of(x))) add_send(out, x, NULL, NULL);
            for (ptrdiff_t at = first; at < count; at++)
                if (at != i && leads_to_channel(type_of(c.args[at].expr))) add_send(out, x, c.args[at].expr, NULL);
        }
        /* `h.k(o, put)`, where the function gives it a channel of a global. */
        for (ptrdiff_t j = first; j < count; j++) {
            if (!may_run(h, type_of(c.args[j].expr))) continue;
            Fns g = fns_in(h, c.args[j].expr, NULL);
            uint8_t does = fns_do(h, &g);
            fns_free(&g);
            for (ptrdiff_t k = 0; k < arrlen(run.fns); k++) {
                const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, run.fns[k]);
                uint64_t bit = slot_bit((int)(j - first));
                bool sends = (does & IRON_BORROW_FN_SENDS) ||
                             ((does & IRON_BORROW_FN_SENDS_ON_GIVEN) && s && ((s->global_channel_given | s->global_receives) & bit));
                for (ptrdiff_t i = first; s && sends && i < count; i++) {
                    const Iron_BorrowParamSummary *p = iron_borrow_summary_param(s, (int)(i - first));
                    if (((p->given | (i == j ? 0 : p->hands)) & bit) && !iron_borrow_type_inert(type_of(c.args[i].expr)))
                        add_send(out, c.args[i].expr, NULL, run.fns[k]);
                }
            }
        }
    }
    for (ptrdiff_t f = 0; f < count; f++) {
        const Iron_Node *e = c.args[f].expr;
        if ((value && f < first) || !may_run(h, type_of(e)) || read_in_place(e) || (!says_received(&c) && !is_function(type_of(e)))) continue;
        /* (A declaration whose body is not Iron says nothing of what it gives.) */
        Fns g = fns_given(h, &c, f);
        const Iron_Node *by[2] = { NULL, NULL };   /* who sends on the channel of a global, and on one that is given */
        bool may[2] = { g.open, g.open };
        uint8_t given = given_functions_do(h, &c, f, valued ? &run : NULL);
        for (ptrdiff_t k = 0; k < arrlen(g.fns); k++) {
            uint8_t does = fn_does(h->table, g.fns[k]) | does_inside(h, g.fns[k], given);
            if (does & IRON_BORROW_FN_SENDS) { may[0] = true; by[0] = g.fns[k]; }
            if (does & IRON_BORROW_FN_SENDS_ON_GIVEN) { may[1] = true; by[1] = g.fns[k]; }
        }
        /* (Any of them may be called, and send an object of a global.) */
        Fns all = fns_in(h, e, NULL);
        for (ptrdiff_t k = 0; k < arrlen(all.fns); k++) {
            const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, all.fns[k]);
            if (!s) continue;
            if (s->global_sends & IRON_BORROW_SENDS_GLOBAL) add_send(out, NULL, NULL, all.fns[k]);
            for (ptrdiff_t at = first; (s->global_sends & ~IRON_BORROW_SENDS_GLOBAL) && at < count; at++)
                if (at != f && leads_to_channel(type_of(c.args[at].expr))) add_send(out, NULL, c.args[at].expr, all.fns[k]);
        }
        fns_free(&all);
        bool on_global = says_received(&c) && gives_global_channel(&c, f);
        for (ptrdiff_t i = first; (may[0] || may[1]) && i < count; i++) {
            const Iron_Node *x = c.args[i].expr;
            if (!gives(&c, i, f) || iron_borrow_type_inert(type_of(x))) continue;
            if (may[0]) add_send(out, x, NULL, by[0]);
            else if (may[1] && on_global) add_send(out, x, NULL, by[1]);
            for (ptrdiff_t at = first; may[1] && at < count; at++)
                if (gives_channel(&c, at, f)) add_send(out, x, c.args[at].expr, by[1]);
        }
        /* An object of a global that the callee gives it. */
        for (int w = 0; says_received(&c) && w < c.s->handed_global_count; w++) {
            if (!gives_global(&c, &c.s->handed_globals[w], f)) continue;
            if (may[0]) add_send(out, NULL, NULL, by[0]);
            else if (may[1] && on_global) add_send(out, NULL, NULL, by[1]);
            for (ptrdiff_t at = first; may[1] && at < count; at++)
                if (gives_channel(&c, at, f)) add_send(out, NULL, c.args[at].expr, by[1]);
        }
        /* `run(pass)`, where `run` calls `k(put)`. */
        for (ptrdiff_t k = 0; (given & ~IRON_BORROW_FN_WRITES) && k < arrlen(g.fns); k++) {
            const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, g.fns[k]);
            bool any = false;
            for (int w = 0; s && !any && w < s->handed_global_count; w++) any = gives_given(h, g.fns[k], s, &s->handed_globals[w]);
            if (any) add_send(out, NULL, NULL, g.fns[k]);
        }
        fns_free(&g);
    }
    /* `k(put)` in place. */
    if (value) {
        if (!valued && c.decl) arrput(run.fns, c.decl);
        for (ptrdiff_t i = first; i < count; i++) {
            const Iron_Node *x = c.args[i].expr;
            if (!may_run(h, type_of(x)) || read_in_place(x)) continue;
            Fns g = fns_in(h, x, NULL);
            bool sends = (fns_do(h, &g) & ~IRON_BORROW_FN_WRITES) != 0;
            for (ptrdiff_t k = 0; sends && k < arrlen(run.fns); k++) {
                const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, run.fns[k]);
                for (int w = 0; s && w < s->handed_global_count; w++)
                    if ((s->handed_globals[w].hands | s->handed_globals[w].given) & slot_bit((int)(i - first))) add_send(out, NULL, NULL, run.fns[k]);
            }
            fns_free(&g);
        }
    }
    fns_free(&run);
    arrfree(c.args);
}

/* The same for the summary of the function: what it sends itself. */
static void sent_by_values(Handles *h) {
    Iron_BorrowValueSend *sends = NULL;
    int seq = h->seq;
    bool any = false;
    for (ptrdiff_t k = 0; k < arrlen(h->value_calls); k++) {
        arrsetlen(sends, 0);
        h->seq = h->value_calls[k].seq;
        value_sends(h, h->value_calls[k].call, &sends);
        for (ptrdiff_t i = 0; i < arrlen(sends); i++) {
            const Iron_Node *x = sends[i].value, *ch = sends[i].channel;
            any = true;
            if (!x && !ch) sends_a_global(h, IRON_BORROW_SENDS_GLOBAL);
            else if (!ch) note_sent(h, x, NULL);
            else if (!x) store_into(h, ch, (Value){ .how = VALUE_INTO, .shared = true, .sent_global = true }, false);
            else if (x == ch) note_sent(h, x, x);
            else if (carries(h, type_of(x)) || leads_to_channel(type_of(x)))
                store_into(h, ch, (Value){ .how = VALUE_INTO, .shared = true, .expr = x, .sent = true }, false);
        }
    }
    arrfree(sends);
    h->seq = seq;
    if (any) spread(h);
}

bool iron_borrow_global_given_to(const Iron_BorrowGlobal *g, int slot) { return (g->hands & slot_bit(slot)) != 0; }

static void call_writes(Handles *h, const Iron_Node *n) {
    Call c;
    call_of(h, n, &c);
    ptrdiff_t count = arrlen(c.args);
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && c.recv && !orders(type_of(c.recv))) {
        /* (a declared method is a callee: its summary is read below) */
        if (iron_builtin_receiver_use(type_of(c.recv), mc->method) == IRON_RECEIVER_CHANGED)
            write_storage(h, c.recv);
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
        if (i >= recv && is_var_param(c.decl, first + (int)i - recv)) write_place(h, x);
        else if ((iron_borrow_summary_writes_slot(c.s, slot) || p->changes) && !orders(type_of(x)))
            write_storage(h, x);
        if (p->shared_writes) write_shared(h, x, p->shared_writes);
    }
    value_writes(h, n, &c);
    arrfree(c.args);
}

/* ── Reads ───────────────────────────────────────────────────────────────── */

/* May the value of `e` hold something of a parameter or a global? What a
 * closure or a task gives is not looked at. */
typedef struct { const Handles *h; bool given; } Given;

static bool given_visit(Iron_Visitor *v, Iron_Node *n) {
    Given *g = v->ctx;
    if (g->given) return false;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) g->given = true;
    const Iron_Node *d = NULL;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        d = sym && sym->sym_kind != IRON_SYM_TYPE && sym->sym_kind != IRON_SYM_FUNCTION ? sym->decl_node : NULL;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node) {
            /* `xs.map(pick)`, where `pick` gives back a handle of a global. */
            const Iron_BorrowSummary *s = iron_borrow_summary_of(g->h->table, sym->decl_node);
            g->given = g->given || (s && s->handed_global_count);
        }
        g->given = g->given || (d && (is_global(d) || d == g->h->decl || d->kind == IRON_NODE_PARAM ||
                                      hmgeti(((Handles *)g->h)->given, d) >= 0));
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node *f = iron_borrow_call_target(g->h->table, n);
        const Iron_BorrowSummary *s = f ? iron_borrow_summary_of(g->h->table, f) : NULL;
        g->given = g->given || (s && (s->handed_global_count || s->global_receives)) || iron_borrow_value_call(g->h->table, n, NULL);
    }
    return !g->given;
}

static bool is_given(const Handles *h, const Iron_Node *e) {
    Given g = { h, false };
    Iron_Visitor v = { &g, given_visit, NULL };
    if (e) iron_ast_walk((Iron_Node *)e, &v);
    return g.given;
}

static void given_locals(Handles *h) {
    for (bool grew = true; grew;) {
        grew = false;
        for (ptrdiff_t i = 0; i < hmlen(h->values); i++) {
            if (hmgeti(h->given, h->values[i].key) >= 0) continue;
            bool yes = false;
            for (ptrdiff_t k = 0; !yes && k < arrlen(h->values[i].value); k++) {
                const Value *v = &h->values[i].value[k];
                yes = v->global || v->received_global || is_given(h, v->expr);
            }
            if (yes) {
                hmput(h->given, h->values[i].key, 1);
                grew = true;
            }
        }
    }
}

/* What `e` holds on the way `way` is read, for the parameters and the
 * globals it came from. */
static void read_way(Handles *h, const Iron_Node *e, const char *way) {
    const Iron_Type *t = type_of(e);
    bool own = *way == '\0';
    if ((own && !is_handle(t) && !is_pointer(t)) || !is_given(h, e)) return;
    const char *star = strchr(way, '*');
    const Iron_Type *to = star ? NULL : iron_borrow_way_type(t, way);
    begin(h, object_behind(to));
    h->object_name = way_of(h, star ? star + 1 : is_handle(to) ? iron_borrow_object_name(behind(to)) : "");
    if (h->read_steps >= READ_STEPS_MAX) h->now = h->asked = NOWHERE;
    h->way = way_of(h, way);
    /* `m.n` of a local: what is in its field `m`. */
    size_t n = strcspn(way, ".");
    if (own) {
        ask(h, e, is_handle(t) ? ASK_ITSELF : ASK_STORAGE);
    } else if (*way == '*' || *way == '[' || n >= 128) {
        ask(h, e, ASK_WITHIN);
    } else {
        char field[128];
        memcpy(field, way, n);
        field[n] = '\0';
        ask_field(h, e, way_of(h, field), way[n] ? ASK_WITHIN : ASK_ITSELF);
    }
    h->way = NULL;
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        if (!h->own) {
            if (o->received) report_received(h, o, h->object_name, false);
            else if (o->slot < 0 && o->global->decl)
                h->uses->read(h->write_ctx, h->at, o->global->decl, o->global->name, o->way);
            continue;
        }
        if (o->received) {
            if (iron_borrow_add_received(h->own, o->slot, h->object_name, false, h->arena)) h->changed = true;
            continue;
        }
        if (o->slot < 0) {
            if (iron_borrow_summary_read_through(h->own, o->global, o->way, h->arena)) h->changed = true;
            continue;
        }
        /* (its own storage is not behind a handle; a type parameter may
         * be a handle and not look like one) */
        if (o->slot >= h->own->param_count || !o->shared) continue;
        const char *from = *o->way || o->shared == IRON_BORROW_SHARED_OWN ? o->way : IRON_BORROW_ANY_FIELD;
        if (iron_borrow_ways_add(&h->own->params[o->slot].reads, from, h->arena)) h->changed = true;
    }
}

static void reads_of(const Iron_Node *value, const Iron_BorrowWays *ways, Iron_BorrowCallRead **out) {
    for (int k = 0; k < ways->count; k++) arrput(*out, ((Iron_BorrowCallRead){ value, ways->list[k] }));
}

/* The ways `ways` from a value of type `t`, seen from a value that has one
 * somewhere in it: the names of the objects at their ends are left. */
static void ways_beneath(const Iron_Type *t, const Iron_BorrowWays *ways, Iron_BorrowWays *out, Iron_Arena *arena) {
    for (int i = 0; i < ways->count; i++) {
        const char *star = strchr(ways->list[i], '*');
        const Iron_Type *to = star ? NULL : iron_borrow_way_type(t, ways->list[i]);
        char text[160];
        int n = snprintf(text, sizeof(text), "*%s",
                         star ? star + 1 : is_handle(to) ? iron_borrow_object_name(behind(to)) : "");
        iron_borrow_ways_add(out, n < (int)sizeof(text) ? text : IRON_BORROW_ANY_FIELD, arena);
    }
}

/* The type a method is of. */
static const Iron_Type *owner_type(const Iron_Node *decl) {
    const Iron_Symbol *sym = decl && decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->owner_sym : NULL;
    return sym ? sym->type : NULL;
}

/* `s.add(k)`: the table runs `hash` and `equals` on the key it is given, and
 * on those it holds (#3934). One that is not in view may read anything. */
static void key_reads(const Iron_BorrowSummaries *table, const Iron_Node *n, Iron_Arena *arena,
                      Iron_BorrowCallRead **out) {
    const Iron_Node *keys[2];
    if (!iron_borrow_key_methods(table, n, keys)) return;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    Iron_BorrowWays key = { NULL, 0 }, held = { NULL, 0 };
    for (int i = 0; i < 2; i++) {
        const Iron_BorrowSummary *s = keys[i] ? iron_borrow_summary_of(table, keys[i]) : NULL;
        if (!s) iron_borrow_ways_add(&key, IRON_BORROW_ANY_FIELD, arena);
        for (int p = 0; s && p < s->param_count; p++)
            for (int w = 0; w < s->params[p].reads.count; w++)
                iron_borrow_ways_add(&key, s->params[p].reads.list[w], arena);
    }
    ways_beneath(owner_type(keys[0]), &key, &held, arena);
    if (mc->arg_count > 0) reads_of(mc->args[0], &key, out);
    reads_of(mc->object, &held, out);
}

/* What a `drop` or `copy` block reads through the value it is run on, which
 * is of the type of the block or holds a value of it. */
static void block_reads(const Iron_BorrowSummaries *table, const Iron_Node *run, Iron_Arena *arena,
                        Iron_BorrowCallRead **out) {
    const Iron_Node *block = iron_borrow_run_block(run), *value = ((const Iron_MethodCallExpr *)run)->object;
    Iron_BorrowWays ways = { NULL, 0 };
    if (iron_borrow_decl_is_foreign(block)) {
        if (iron_borrow_block_touches(table, block)) iron_borrow_ways_add(&ways, IRON_BORROW_ANY_FIELD, arena);
        reads_of(value, &ways, out);
        return;
    }
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, block);
    const Iron_BorrowWays *reads = &iron_borrow_summary_param(s, iron_borrow_summary_self_slot(s))->reads;
    const Iron_Type *own = owner_type(block), *t = bare(type_of(value));
    if (own && t && own->kind == IRON_TYPE_OBJECT && t->kind == IRON_TYPE_OBJECT && own->object.decl == t->object.decl) {
        reads_of(value, reads, out);
        return;
    }
    ways_beneath(own, reads, &ways, arena);
    reads_of(value, &ways, out);
}

/* `cells.map(look)`: a built-in operation gives the function what it is
 * called on and with. Which part the function is given is not known; which
 * objects it reads is. The body of a lambda is read by itself. */
static void given_function_reads(const Iron_BorrowSummaries *table, Iron_Arena *arena, const Call *c,
                                 Iron_BorrowCallRead **out) {
    for (ptrdiff_t f = 0; f < arrlen(c->args); f++) {
        const Iron_Type *ft = bare(type_of(c->args[f].expr));
        if (!ft || ft->kind != IRON_TYPE_FUNC) continue;
        const Iron_Node *fn = iron_borrow_function_value(c->args[f].expr);
        if (fn && fn->kind == IRON_NODE_LAMBDA) continue;
        const Iron_BorrowSummary *s = fn && fn->kind == IRON_NODE_FUNC_DECL ? iron_borrow_summary_of(table, fn) : NULL;
        Iron_BorrowWays any = { NULL, 0 };
        if (!s) iron_borrow_ways_add(&any, IRON_BORROW_ANY_FIELD, arena);
        for (int k = 0; s && k < ((const Iron_FuncDecl *)fn)->param_count; k++) {
            const Iron_BorrowWays *w = &iron_borrow_summary_param(s, iron_borrow_summary_slot(s, fn, k))->reads;
            const Iron_Type *t = ((const Iron_Param *)((const Iron_FuncDecl *)fn)->params[k])->resolved_type;
            ways_beneath(t, w, &any, arena);
        }
        for (ptrdiff_t i = 0; i < arrlen(c->args); i++)
            if (i != f) reads_of(c->args[i].expr, &any, out);
    }
}

void iron_borrow_call_reads(const Iron_BorrowSummaries *table, const Iron_Node *n, Iron_Arena *arena,
                            Iron_BorrowCallRead **out) {
    static const char *const ITSELF[] = { "" }, *const ANYTHING[] = { IRON_BORROW_ANY_FIELD };
    const Iron_BorrowWays itself = { ITSELF, 1 }, anything = { ANYTHING, 1 };
    if (iron_borrow_run_block(n)) {
        block_reads(table, n, arena, out);
        return;
    }
    key_reads(table, n, arena, out);
    Handles h;
    memset(&h, 0, sizeof(h));
    h.table = table;
    Call c;
    call_of(&h, n, &c);
    const Iron_Node *held = NULL;
    bool value = !c.decl && iron_borrow_value_call(table, n, &held);
    bool signature = is_signature(&c, n);
    /* What the summary does not say: a type that implements the interface
     * may not be in view; a declared summary was not compared with the
     * body (that of a stub was inferred); a body that is not Iron reads the
     * handle it is given, and calls the functions. */
    bool open = signature ? !c.s || !c.s->all_in_view
                          : c.told && c.s->declared && !iron_origin_is_library_stub(c.decl->span.filename);
    for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
        const Iron_Node *x = c.args[i].expr;
        if (c.s && c.args[i].slot >= 0) reads_of(x, &iron_borrow_summary_param(c.s, c.args[i].slot)->reads, out);
        if (open) {
            reads_of(x, &anything, out);
        } else if (c.decl && !c.told && !signature) {
            reads_of(x, &itself, out);
        } else if (value && x != c.recv) {
            if (held && held->kind == IRON_NODE_LAMBDA) continue;
            const Iron_BorrowSummary *s = held && held->kind == IRON_NODE_FUNC_DECL ? iron_borrow_summary_of(table, held) : NULL;
            int slot = s ? iron_borrow_summary_slot(s, held, (int)i - (c.recv ? 1 : 0)) : -1;
            reads_of(x, s && slot >= 0 ? &iron_borrow_summary_param(s, slot)->reads : &anything, out);
        }
    }
    if (!value && !c.told && !signature) given_function_reads(table, arena, &c, out);
    arrfree(c.args);
}

static void received_of(const Iron_Node *value, const Iron_BorrowSummary *s, int slot, Iron_BorrowCallReceived **out) {
    for (int k = 0; s && k < s->received_count; k++)
        if (s->received[k].slot == slot)
            arrput(*out, ((Iron_BorrowCallReceived){ slot < 0 ? NULL : value, s->received[k].name, s->received[k].write, false }));
}

/* A function given by its name captured nothing: what it returns came out of a
 * channel only when that is one of a global. */
static void named_functions(const Iron_BorrowSummaries *table, Iron_BorrowCallReceived **out) {
    for (ptrdiff_t i = arrlen(*out) - 1; i >= 0; i--) {
        const Iron_Node *x = (*out)[i].value;
        const Iron_Type *t = x ? bare(type_of(x)) : NULL;
        if (!t || t->kind != IRON_TYPE_FUNC) continue;
        const Iron_Node *fn = iron_borrow_function_value(x);
        if (!fn) fn = iron_borrow_global_callee(table, x);
        if (!fn || fn->kind != IRON_NODE_FUNC_DECL) continue;
        const Iron_BorrowSummary *s = iron_borrow_summary_of(table, fn);
        if (!s || s->global_receives) (*out)[i].value = NULL;
        else arrdel(*out, i);
    }
}

void iron_borrow_call_received(const Iron_BorrowSummaries *table, const Iron_Node *n, Iron_BorrowCallReceived **out) {
    Handles h;
    memset(&h, 0, sizeof(h));
    h.table = table;
    Call c;
    call_of(&h, n, &c);
    const Iron_Node *held = NULL;
    bool value = !c.decl && iron_borrow_value_call(table, n, &held);
    bool signature = is_signature(&c, n);
    if (c.recv && orders(type_of(c.recv)) && !signature && !value) {
        /* (`ch.recv()` and the like do nothing with what they give.) */
        arrfree(c.args);
        return;
    }
    /* What the summary does not say: a type that implements the interface may
     * not be in view, a stub has no such item, a declared summary was not
     * compared with the body, a function value is not known. */
    bool open = signature ? !c.s || !c.s->all_in_view : value ? true : c.told && c.s->declared;
    const Iron_BorrowSummary *s = c.s;
    const Iron_Node *run = c.decl;
    if (value && held && held->kind == IRON_NODE_FUNC_DECL) {
        s = iron_borrow_summary_of(table, held);
        run = held;
        open = !s || s->declared;
    } else if (value && held && held->kind == IRON_NODE_LAMBDA) {
        open = false;   /* its body is read where it is written */
    }
    bool of_param = value && held && held->kind == IRON_NODE_PARAM;
    if (s) received_of(NULL, s, -1, out);
    for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
        const Iron_Node *x = c.args[i].expr;
        int slot = run != c.decl ? iron_borrow_summary_slot(s, run, (int)i - (c.recv ? 1 : 0)) : c.args[i].slot;
        if (slot >= 0) received_of(x, s, slot, out);
        if (open && x != (value ? c.recv : NULL)) {
            if (leads_to_channel(type_of(x))) arrput(*out, ((Iron_BorrowCallReceived){ x, "", true, of_param }));
        }
    }
    /* A function the call is given, by name: it has what the callee takes out
     * of a channel, and what a built-in operation gives it. */
    for (ptrdiff_t f = 0; f < arrlen(c.args); f++) {
        const Iron_Type *ft = bare(type_of(c.args[f].expr));
        if (!ft || ft->kind != IRON_TYPE_FUNC) continue;
        const Iron_Node *fn = iron_borrow_function_value(c.args[f].expr);
        if (!fn) fn = iron_borrow_global_callee(table, c.args[f].expr);
        if (fn && fn->kind == IRON_NODE_LAMBDA) continue;
        const Iron_BorrowSummary *fs = fn && fn->kind == IRON_NODE_FUNC_DECL ? iron_borrow_summary_of(table, fn) : NULL;
        if (fs) received_of(NULL, fs, -1, out);
        /* What it returns, out of a channel of a global, is used there. */
        if (fs && fs->global_receives) arrput(*out, ((Iron_BorrowCallReceived){ NULL, "", true, false }));
        bool given = fn && fn->kind == IRON_NODE_PARAM;
        bool writes = !fs || (fn_does(table, fn) & IRON_BORROW_FN_WRITES);
        if (says_received(&c) && c.args[f].slot >= 0 && (s->global_receives & slot_bit(c.args[f].slot)))
            arrput(*out, ((Iron_BorrowCallReceived){ NULL, "", writes, given }));
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
            const Iron_Node *x = c.args[i].expr;
            if (i == f) continue;
            if (says_received(&c) && c.args[f].slot >= 0 &&
                (iron_borrow_summary_param(s, c.args[i].slot)->receives & slot_bit(c.args[f].slot)))
                arrput(*out, ((Iron_BorrowCallReceived){ x, "", writes, given }));
            if (!leads_to_channel(type_of(x))) continue;
            /* `run(work, ch)` */
            if (!fs) arrput(*out, ((Iron_BorrowCallReceived){ x, "", true, given }));
            for (int k = 0; fs && k < fs->received_count; k++)
                if (fs->received[k].slot >= 0)
                    arrput(*out, ((Iron_BorrowCallReceived){ x, fs->received[k].name, fs->received[k].write, false }));
        }
    }
    named_functions(table, out);
    arrfree(c.args);
}

bool iron_borrow_function_leaves_shared(const Iron_BorrowSummaries *table, const Iron_Node *f) {
    const Iron_BorrowSummary *s = iron_borrow_decl_is_foreign(f) ? NULL : iron_borrow_summary_of(table, f);
    bool leaves = s && !s->declared && !s->incomplete && !s->runs_any && !s->runs_unknown && !s->unfollowed_call &&
                  !s->calls_field && !s->takes_held;
    for (int k = 0; leaves && k < s->param_count; k++) leaves = !s->params[k].shared_writes && !s->params[k].calls;
    return leaves;
}

bool iron_borrow_call_leaves_shared(const Iron_BorrowSummaries *table, const Iron_Node *n) {
    Handles h;
    memset(&h, 0, sizeof(h));
    h.table = table;
    Call c;
    call_of(&h, n, &c);
    bool stub = c.decl && iron_origin_is_library_stub(c.decl->span.filename);
    bool leaves = c.s && !c.s->incomplete && !c.s->runs_any && !c.s->runs_unknown && !c.s->unfollowed_call &&
                  !c.s->calls_field &&
                  (is_signature(&c, n) ? c.s->all_in_view : c.told && (stub || !c.s->declared)) &&
                  (!stub || iron_stub_borrow_version(c.decl->span.filename) >= IRON_STUB_SHARED_WRITES_FORMAT);
    for (int k = 0; leaves && k < c.s->param_count; k++) leaves = !c.s->params[k].shared_writes && !c.s->params[k].calls;
    for (ptrdiff_t i = 0; leaves && i < arrlen(c.args); i++) {
        const Iron_Type *t = bare(type_of(c.args[i].expr));
        /* (An object in a lock it is given has no name among these writes.) */
        leaves = t && t->kind != IRON_TYPE_FUNC && !(c.s->takes_held && !iron_borrow_type_inert(t));
    }
    arrfree(c.args);
    return leaves;
}

/* `h.weak()` and `w.shared()` make another handle and leave the object. */
static bool makes_handle(const Handles *h, const Iron_Node *n) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    return mc->arg_count == 0 && mc->method && !iron_borrow_call_target(h->table, n) &&
           (strcmp(mc->method, "weak") == 0 || strcmp(mc->method, "shared") == 0);
}

/* What the callee does with what it takes out of the channels it is given
 * (#3898), as something done here. */
static void call_received(Handles *h, const Iron_Node *n) {
    Iron_BorrowCallReceived *uses = NULL;
    iron_borrow_call_received(h->table, n, &uses);
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
        const Iron_BorrowCallReceived *u = &uses[i];
        if (!u->value) {
            if (u->given) continue;   /* (`global_receives` has it) */
            if (iron_borrow_add_received(h->own, -1, u->name, u->write, h->arena)) h->changed = true;
            continue;
        }
        begin(h, NULL);
        ask_received(h, u->value);
        for (ptrdiff_t k = 0; k < arrlen(h->found); k++) {
            const Origin *o = &h->found[k];
            /* (A caller that gives the function and the channel knows both.) */
            if (u->given && o->slot >= 0) continue;
            if (o->received) {
                if (iron_borrow_add_received(h->own, o->slot, u->name, u->write, h->arena)) h->changed = true;
            } else if (!u->write) {
                char way[160];
                int len = snprintf(way, sizeof(way), "*%s", u->name);
                const char *any = len < (int)sizeof(way) ? way : IRON_BORROW_ANY_FIELD;
                if (o->slot < 0 ? iron_borrow_summary_read_through(h->own, o->global, any, h->arena)
                                : o->slot < h->own->param_count && o->shared &&
                                      iron_borrow_ways_add(&h->own->params[o->slot].reads, any, h->arena))
                    h->changed = true;
            }
        }
        if (u->write) {
            for (ptrdiff_t k = arrlen(h->found) - 1; k >= 0; k--)
                if (h->found[k].received || (u->given && h->found[k].slot >= 0)) arrdel(h->found, k);
            written(h);
        }
    }
    arrfree(uses);
}

/* What a call, or the run of a block, reads through what it is given. */
static void call_reads(Handles *h, const Iron_Node *n) {
    Iron_BorrowCallRead *reads = NULL;
    iron_borrow_call_reads(h->table, n, h->arena, &reads);
    for (ptrdiff_t i = 0; i < arrlen(reads); i++)
        if (h->own || may_run(h, type_of(reads[i].value))) read_way(h, reads[i].value, reads[i].way);
    arrfree(reads);
}

static void node_reads(Handles *h, const Iron_Node *n) {
    const Iron_Node *of = n->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)n)->object
                        : n->kind == IRON_NODE_INDEX        ? ((const Iron_IndexExpr *)n)->object
                        : n->kind == IRON_NODE_SLICE        ? ((const Iron_SliceExpr *)n)->object
                        : n->kind == IRON_NODE_METHOD_CALL  ? ((const Iron_MethodCallExpr *)n)->object
                        : n->kind == IRON_NODE_FOR          ? ((const Iron_ForStmt *)n)->iterable : NULL;
    if (of && !is_type_name(of) && !orders(type_of(of)) &&
        !(n->kind == IRON_NODE_METHOD_CALL && makes_handle(h, n))) {
        const Iron_Type *t = bare(type_of(of));
        read_way(h, of, "");
        /* `x.len()` of a type parameter: what it is, and what its method
         * reads, are not known here. */
        if (n->kind == IRON_NODE_METHOD_CALL && t && t->kind == IRON_TYPE_GENERIC_PARAM)
            read_way(h, of, IRON_BORROW_ANY_FIELD);
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CONSTRUCT) return;
    call_reads(h, n);
    /* A pointer given to a call is read through there. */
    Iron_Node *const *args = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->args
                           : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->args
                                                              : ((const Iron_ConstructExpr *)n)->args;
    int argc = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->arg_count
             : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->arg_count
                                                : ((const Iron_ConstructExpr *)n)->arg_count;
    for (int i = 0; i < argc; i++)
        if (args[i] && is_pointer(type_of(args[i]))) read_way(h, args[i], "");
}

/* What a `drop` or `copy` block sends of the value it runs on, and on which
 * channel. */
static void block_sends(Handles *h, const Iron_Node *run) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, iron_borrow_run_block(run));
    int self = s ? iron_borrow_summary_self_slot(s) : -1;
    if (self < 0) return;
    const Iron_Node *value = ((const Iron_MethodCallExpr *)run)->object;
    uint64_t sends = iron_borrow_summary_param(s, self)->sends;
    if (sends & IRON_BORROW_SENDS_GLOBAL) note_sent(h, value, NULL);
    if (sends & slot_bit(self)) note_sent(h, value, value);
    if (s->global_sends & slot_bit(self)) note_sent(h, NULL, value);
    sends_a_global(h, s->global_sends & IRON_BORROW_SENDS_GLOBAL);
}

static bool writes_visit(Iron_Visitor *v, Iron_Node *n) {
    Handles *h = v->ctx;
    h->seq++;
    h->at = n;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *target = ((const Iron_AssignStmt *)n)->target;
        if (target && target->kind != IRON_NODE_IDENT) write_place(h, target);
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        call_writes(h, n);
    }
    /* The blocks that run there. One that runs later finds whatever the value
     * was given by then: what was replaced before that was ended there. */
    const Iron_BlockRun *runs = iron_borrow_runs_of(n);
    int seq = h->seq;
    h->ended = true;
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) {
        const Iron_Node *block = iron_borrow_run_block(runs[i].run);
        h->seq = runs[i].when == IRON_RUN_AT ? seq : NOWHERE;
        call_writes(h, runs[i].run);
        if (iron_borrow_decl_is_foreign(block) && iron_borrow_block_touches(h->table, block) == IRON_BORROW_BLOCK_WRITES)
            write_shared(h, ((const Iron_MethodCallExpr *)runs[i].run)->object, IRON_BORROW_SHARED_WITHIN);
        if (h->own) call_reads(h, runs[i].run);
        if (h->own) call_received(h, runs[i].run);
        if (h->own) block_sends(h, runs[i].run);
    }
    h->ended = false;
    h->seq = seq;
    if (h->own) node_reads(h, n);
    else if (h->uses && (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT))
        call_reads(h, n);
    if (h->own && (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT))
        call_received(h, n);
    return true;
}

/* ── What is handed on ───────────────────────────────────────────────────── */

/* The channels in `e` go to `where`: whoever receives from what is there does
 * so from a channel of whom `e` is of. */
static void hand_channels(Handles *h, const Iron_Node *e, uint64_t where) {
    if (!leads_to_channel(type_of(e))) return;
    begin(h, NULL);
    ask_received(h, e);
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        int slot = h->found[i].slot;
        uint64_t *to = slot < 0 ? &h->own->global_receives : slot < h->own->param_count ? &h->own->params[slot].hands_channel : NULL;
        if (!to || (*to & where) || (slot >= 0 && slot_bit(slot) == where)) continue;
        *to |= where;
        h->changed = true;
    }
}

static void hand(Handles *h, uint64_t where) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        if (o->received) {
            uint64_t *to = o->slot < 0 ? &h->own->global_receives
                         : o->slot < h->own->param_count ? &h->own->params[o->slot].receives : NULL;
            uint64_t at = where == IRON_BORROW_HANDS_RESULT ? IRON_BORROW_HANDS_IN_RESULT : where;
            if (to && !(*to & at)) {
                *to |= at;
                h->changed = true;
            }
            continue;
        }
        uint64_t bit = where == IRON_BORROW_HANDS_RESULT && o->slot >= 0 && o->shared == IRON_BORROW_SHARED_WITHIN
                           ? IRON_BORROW_HANDS_OUT_OF : where;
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

/* What the function sends on a channel of the parameter `slot`. */
static void hand_sent(Handles *h, const Value *v, int slot) {
    uint64_t there = slot_bit(slot);
    if (v->expr) hand_channels(h, v->expr, there);
    begin(h, NULL);
    if (v->expr) {
        ask(h, v->expr, ASK_ITSELF);
        ask(h, v->expr, ASK_WITHIN);
    }
    if (v->sent_global) found(h, (Origin){ .slot = -1 });
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        if (o->slot >= h->own->param_count) continue;
        uint64_t *to = o->received ? (o->slot < 0 ? &h->own->global_receives : &h->own->params[o->slot].receives)
                                   : (o->slot < 0 ? &h->own->global_sends : &h->own->params[o->slot].sends);
        if (*to & there) continue;
        *to |= there;
        h->changed = true;
    }
}

/* Whose channels does the value lead to? */
static uint64_t channels_of(Handles *h, const Iron_Node *e) {
    uint64_t of = 0;
    if (!leads_to_channel(type_of(e))) return 0;
    begin(h, NULL);
    ask_received(h, e);
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++)
        of |= !h->found[i].received ? 0 : h->found[i].slot < 0 ? IRON_BORROW_SENDS_GLOBAL : slot_bit(h->found[i].slot);
    return of;
}

/* What is sent on a channel that no parameter names: that of a global, one in
 * the value a callee or a block is given, or one a local leads to. */
static void hand_sent_out(Handles *h) {
    int seq = h->seq;
    for (ptrdiff_t i = 0; i < arrlen(h->sent); i++) {
        const Sent *x = &h->sent[i];
        h->seq = NOWHERE;
        uint64_t where = x->channel ? channels_of(h, x->channel) : IRON_BORROW_SENDS_GLOBAL;
        if (!where) continue;
        if (!x->object) {
            sends_a_global(h, where);
            continue;
        }
        begin(h, NULL);
        ask(h, x->object, ASK_ITSELF);
        ask(h, x->object, ASK_WITHIN);
        for (ptrdiff_t k = 0; k < arrlen(h->found); k++) {
            const Origin *o = &h->found[k];
            if (o->received || o->slot >= h->own->param_count) continue;
            if (o->slot < 0) {
                sends_a_global(h, where);
            } else if (where & ~h->own->params[o->slot].sends) {
                h->own->params[o->slot].sends |= where;
                h->changed = true;
            }
        }
    }
    h->seq = seq;
}

/* Can what `e` leads to hold a handle? Where a pointer that is handed on
 * leads is a fact of its own (`a>result`). */
static bool hands_on(Handles *h, const Iron_Type *t) {
    t = bare(t);
    if (t && t->kind == IRON_TYPE_PTR) return hands_on(h, t->ptr.pointee);
    if (t && t->kind == IRON_TYPE_VIEW) return hands_on(h, t->view.elem);
    return carries(h, t);
}

/* What was found ends with a lock or a channel that the caller has. */
static void keep(Handles *h, int slot, uint64_t where) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        if (o->received) continue;   /* (`receives` has it) */
        if (o->slot < 0) {
            Iron_BorrowGlobal g = *o->global;
            g.hands = where;
            if (iron_borrow_summary_hand_global(h->own, &g, h->arena)) h->changed = true;
        } else if (o->slot != slot && o->slot < h->own->param_count) {
            grow(h, &h->own->params[o->slot].kept);
        }
    }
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
                if (h->found[k].slot >= 0 && !h->found[k].received && !function_slot(h, h->found[k].slot))
                    arrdel(h->found, k);
            hand(h, IRON_BORROW_HANDS_RESULT);
        }
        hand_channels(h, e, IRON_BORROW_HANDS_IN_RESULT);
        if (arrlen(iron_borrow_operand_blocks_of(t)) > 0 && holds_lock(t, 0)) {
            h->ended = true;
            begin(h, NULL);
            ask(h, e, ASK_WITHIN);
            keep(h, -1, IRON_BORROW_HANDS_IN_RESULT);
            h->ended = false;
        }
        begin(h, NULL);
        if (!hands_on(h, t)) continue;
        ask(h, e, ASK_WITHIN);
        hand(h, IRON_BORROW_HANDS_IN_RESULT);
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
            begin(h, NULL);
            if (v.kept) {
                h->ended = true;
                ask(h, v.expr, ASK_WITHIN);
                keep(h, slot, slot_bit(slot));
                h->ended = false;
                continue;
            }
            /* What a caller's channel is given, the caller receives from it. */
            if (v.sent || v.sent_global) {
                hand_sent(h, &v, slot);
                continue;
            }
            if (v.expr && !v.received) hand_channels(h, v.expr, slot_bit(slot));
            if (v.channel) continue;
            begin(h, NULL);
            if (v.received) ask_received(h, v.expr);
            if (v.received_global) found(h, (Origin){ .slot = -1, .received = true });
            if (v.expr && !hands_on(h, type_of(v.expr))) {
                hand(h, slot_bit(slot));
                continue;
            }
            if (v.received || v.received_global) (void)0;
            else if (v.held) ask_only_received(h, v.expr);
            else if (v.global) found(h, (Origin){ .slot = -1, .global = v.global });
            else ask(h, v.expr, ASK_WITHIN);
            for (ptrdiff_t f = arrlen(h->found) - 1; f >= 0; f--)
                if (h->found[f].slot == slot && !h->found[f].received) arrdel(h->found, f);
            for (ptrdiff_t f = 0; self && f < arrlen(h->found); f++)
                if (!h->found[f].received && h->found[f].slot >= 0 && h->found[f].slot < h->own->param_count &&
                    iron_borrow_summary_hand_field(&h->own->params[h->found[f].slot],
                                                   v.how == VALUE_INTO ? v.field : NULL))
                    h->changed = true;
            hand(h, slot_bit(slot));
        }
    }
}

/* ── Entry ───────────────────────────────────────────────────────────────── */

static Iron_Node *body_of(const Iron_Node *decl) {
    if (decl->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)decl)->body;
    return decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->body : NULL;
}

/* What was read of the body is let go. */
static void release(Handles *h) {
    for (ptrdiff_t i = 0; i < hmlen(h->values); i++) arrfree(h->values[i].value);
    hmfree(h->values);
    arrfree(h->returns);
    arrfree(h->sent);
    arrfree(h->return_seqs);
    arrfree(h->scopes);
    arrfree(h->bodies);
    hmfree(h->carries);
    for (ptrdiff_t i = 0; i < arrlen(h->named); i++) free(h->named[i]);
    arrfree(h->named);
    hmfree(h->seen);
    hmfree(h->seen_all);
    shfree(h->ways);
    hmfree(h->given);
    hmfree(h->inside);
    arrfree(h->found);
    arrfree(h->value_calls);
    hmfree(h->may_run);
}

static bool read_values(Handles *h) {
    Iron_Node *body = body_of(h->decl);
    if (!body) return false;
    Iron_Visitor values = { h, values_visit, values_post };
    h->seq = 0;
    h->scope = -1;
    h->object = NULL;
    h->lambda = iron_borrow_is_lambda_code(h->table, h->decl);
    iron_ast_walk(body, &values);
    spread(h);
    return true;
}

static void run(Handles *h) {
    Iron_Node *body = body_of(h->decl);
    if (!read_values(h)) return;
    if (h->own) sent_by_values(h);
    h->seq = 0;
    Iron_Visitor writes = { h, writes_visit, NULL };
    if (h->own || h->uses) given_locals(h);
    iron_ast_walk(body, &writes);
    if (h->own) handed(h);
    if (h->own) hand_sent_out(h);
    release(h);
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
    iron_borrow_runs_read(table, decl);
    run(&h);
    return h.changed;
}

static void run_uses(const Iron_Node *decl, const Iron_BorrowSummaries *table, Iron_Arena *arena,
                     Iron_BorrowHandleWrite write, const Iron_BorrowGivenUses *uses, void *ctx) {
    Handles h;
    memset(&h, 0, sizeof(h));
    h.decl = decl;
    h.table = table;
    h.arena = arena;
    h.write = write;
    h.uses = uses;
    h.write_ctx = ctx;
    iron_borrow_runs_read(table, decl);
    run(&h);
}

void iron_borrow_handle_writes(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                               Iron_BorrowHandleWrite write, void *ctx) {
    if (decl && write) run_uses(decl, table, NULL, write, NULL, ctx);
}

void iron_borrow_given_uses(const Iron_Node *decl, const Iron_BorrowSummaries *table, Iron_Arena *arena,
                            const Iron_BorrowGivenUses *uses) {
    if (decl) run_uses(decl, table, arena, uses->write, uses, uses->ctx);
}

static bool global_matters(const Iron_Node *d, const char *name, bool is_var) {
    if (!name || iron_borrow_global_is_guarded(d, name)) return false;
    const Iron_Type *t = bare(iron_borrow_type_of_global(d, name));
    if (!t) return true;
    if (t->kind == IRON_TYPE_FUNC) return given_back(t) && !iron_borrow_type_inert(given_back(t));
    if (!iron_borrow_type_inert(t)) return true;
    /* A pointer to it is another name for it. */
    return is_var && (t->kind == IRON_TYPE_OBJECT || t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_TUPLE ||
                      t->kind == IRON_TYPE_ENUM);
}

typedef struct { bool *sends, main; int lambdas; } SendsMatter;

static void sends_post(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA) ((SendsMatter *)v->ctx)->lambdas--;
}

static bool sends_visit(Iron_Visitor *v, Iron_Node *n) {
    SendsMatter *k = v->ctx;
    bool *sends = k->sends;
    if (n->kind == IRON_NODE_LAMBDA) k->lambdas++;
    if (k->main && !k->lambdas) return !*sends;
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && mc->object && mc->method && iron_channel_sends(mc->method) && is_channel(type_of(mc->object)) &&
        leads_to_channel(type_of(mc->object)))
        *sends = true;
    return !*sends;
}

bool iron_borrow_channel_sends_matter(const Iron_Program *program) {
    bool sends = false;
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total && !sends; i++) {
        const Iron_Node *d = program->decls[i];
        const char *name = d && d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->name : NULL;
        /* (Nothing calls `main`, but for the lambdas in it.) */
        if (!d) continue;
        SendsMatter k = { &sends, name && strcmp(name, "main") == 0, 0 };
        Iron_Visitor v = { &k, sends_visit, sends_post };
        iron_ast_walk(program->decls[i], &v);
    }
    return sends;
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

struct Iron_BorrowFnValues { Handles h; };

Iron_BorrowFnValues *iron_borrow_fn_values_read(const Iron_Node *decl, const Iron_BorrowSummaries *table) {
    Iron_BorrowFnValues *held = decl && table ? calloc(1, sizeof(*held)) : NULL;
    if (!held) return NULL;
    held->h.decl = decl;
    held->h.table = table;
    (void)read_values(&held->h);
    return held;
}

void iron_borrow_fn_values_free(Iron_BorrowFnValues *held) {
    if (!held) return;
    release(&held->h);
    free(held);
}

void iron_borrow_value_sends(Iron_BorrowFnValues *held, const Iron_BorrowSummaries *table,
                             const Iron_Node *call, Iron_BorrowValueSend **out) {
    Handles none;
    memset(&none, 0, sizeof(none));
    none.table = table;
    Handles *h = held ? &held->h : &none;
    h->seq = NOWHERE;
    value_sends(h, call, out);
    if (!held) release(h);
}

bool iron_borrow_may_send_by_value(const Iron_BorrowSummaries *table, const Iron_Node *call) {
    bool runs = iron_borrow_value_call(table, call, NULL);
    Handles h;
    memset(&h, 0, sizeof(h));
    h.table = table;
    Call c;
    call_of(&h, call, &c);
    for (ptrdiff_t i = 0; !runs && i < arrlen(c.args); i++) runs = iron_borrow_type_may_run(table, type_of(c.args[i].expr));
    arrfree(c.args);
    return runs;
}
