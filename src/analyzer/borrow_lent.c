/* borrow_lent.c: B7 for a value a task is lent and the code beside it uses
 * under another name (#3494).
 *
 * A checked pointer, a list, a `var` parameter and the variable of a loop
 * over a list of lists are lent to an awaited task: the task reads, or
 * writes, the storage of someone else. borrow_threads.c looks for uses of
 * the captured binding beside the task, and the storage may have another
 * name there:
 *
 *     val p: *Board = board
 *     val t = spawn("r") { println("{p.xs[0]}") }
 *     board.xs[0] = 1
 *     await t
 *
 * Here every use on both sides is taken to the place it reaches (`Place`:
 * a root and steps): a pointer to what it was made from, a loop variable
 * to an element of what is looped over, what lies behind a `shared` handle
 * to the object by its type. The two sides are then compared as places,
 * and the pair is E0379 when they may be one, one side writes, and no lock
 * is held on both sides.
 *
 * Two parameters, or a parameter and a global, are one place only for some
 * callers. Such a pair is a fact of the function (`Pair`), placed through
 * the arguments at each of its calls: an error there when the call makes
 * the two one, a fact of the caller when its own callers may.
 *
 * What a callee does with what it is given is its summary's (I4): a write
 * of a parameter is a write of anything under the argument, as a write of
 * a captured `var` is for the rest of the rule.
 *
 * What a callee reads through the `shared` handles in what it is given is
 * its summary's too (#3852): the way from the value to each handle, which
 * use_reads takes to the object by the types along it.
 *
 * What is not lent is no concern of this rule: an object, an optional, a
 * tuple or an enum a task captures from a `val` is a copy of its own, and
 * one a function is given by value is protected by the run time for as
 * long as the call runs. */

#include "analyzer/borrow_lent.h"

#include "analyzer/borrow_builtins.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_handles.h"
#include "analyzer/borrow_loans.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_runs.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/channel_methods.h"
#include "analyzer/concurrency.h"
#include "analyzer/intrinsics.h"
#include "analyzer/list_ownership.h"
#include "analyzer/method_index.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

/* ── Places ──────────────────────────────────────────────────────────────── */

typedef enum {
    STEP_FIELD,
    STEP_ITEM,      /* an element: `lit` when the index is a literal */
    STEP_THROUGH,   /* out of a checked pointer a parameter holds */
} StepKind;

typedef struct {
    StepKind         kind;
    bool             lit;
    long long        index;
    const char      *field;
    const Iron_Type *to;       /* STEP_THROUGH: the type pointed to */
} Step;

typedef enum {
    ROOT_LOCAL,
    ROOT_PARAM,     /* a parameter, or the receiver */
    ROOT_GLOBAL,
    ROOT_SHARED,    /* the object behind a `shared` handle, known by its type */
    ROOT_CALLS,     /* whatever the function given for a parameter writes */
    ROOT_ANY,       /* whatever a function nothing shows writes */
    ROOT_OBJECTS,   /* any object: a private global of a library, of a type its stub does not say */
    ROOT_LOST,      /* any place: the pointers were too many to follow */
} RootKind;

#define PLACE_MAX 16

typedef struct {
    RootKind         root;
    const void      *id;       /* the symbol of a local, the declaration of the others */
    const char      *name;
    const Iron_Type *type;     /* ROOT_SHARED: the object */
    const void      *fresh;    /* ROOT_SHARED: the local that was given the new object */
    const void      *local;    /* ROOT_SHARED: the local, a `var` too, that has the handle */
    Iron_BorrowFunc *fresh_in; /* ... and the function it is a local of */
    const Iron_Symbol *from;   /* ROOT_SHARED: the binding the object is reached from, through fields too */
    const Iron_Node *from_value; /* ... or the value with no name */
    bool             of_global; /* ROOT_SHARED: a global's by the names in the code: `g`, `g.f` */
    bool             by_global; /* ROOT_SHARED: what a global leads to, for the callee that names it */
    const Iron_Node *global;   /* ROOT_SHARED: the global `name` whose handle this is */
    const Iron_Node *lock;     /* ROOT_SHARED: a callee took it out of the lock global `lock_name` */
    const char      *lock_name;
    bool             under;    /* ROOT_SHARED: in a lock that `from` has */
    bool             unnamed;  /* ROOT_SHARED: whose handle it is was not followed */
    bool             by_value;  /* ROOT_ANY: a function value */
    bool             takes;     /* ROOT_CALLS: what that function takes out of a channel (#4015) */
    bool             runs;      /* among what is taken out of channels: an ordinary use (runs_too) */
    bool             by_handle; /* ROOT_SHARED: written with a handle, not a pointer into the object */
    Step             step[PLACE_MAX];
    int              n;
    bool             open;     /* anything under the steps, not the place itself */
    /* The binding the expression names is not the root: a pointer, a loop
     * variable or an argument stands between them. */
    bool             renamed;
    /* The binding named in the source, for the rule about copies. */
    const Iron_Symbol *base;
    bool             by_pointer;
} Place;

typedef struct {
    Place            at;
    bool             write;
    bool             exact;    /* reads the value alone, and nothing under it (`xs.len()`) */
    bool             lends;    /* a writable view given to a call that may write through it */
    Iron_Span        span;
    const char      *text;     /* the binding as the source names it */
    const Iron_Symbol **locks; /* stb_ds, never freed before the run ends */
} Use;

typedef struct {
    Use              task, code;
    const char      *task_name;
    const char      *origin;   /* the function that starts the task */
} Pair;

typedef struct { const Iron_Node *key; Pair *value; } PairsOf;

/* What a task that a function leaves running does to an object that it took
 * out of a channel (`received`), or that is a global's or the caller's
 * (#3968). */
typedef struct {
    Use              use;
    const Iron_Node *param;      /* of the function: what the channel, or the object, is reached from */
    bool             received;
    bool             by_result;  /* an `await` of what the function returns ends the task */
    const char      *task_name;
    const char      *origin;
} Left;
typedef struct { const Iron_Node *key; Left *value; } LeftOf;

/* An object out of a channel, and one that the function has from its caller,
 * used at the same time: the caller knows whether they may be one (#3968). */
typedef struct {
    Use              got, other;
    const Iron_Node *channel;    /* the parameter that leads to the channel, or NULL: not one of the caller's */
    const Iron_Node *param;      /* the one that leads to the object */
    bool             task_got;   /* it is the task that has it from the channel */
    bool             turns;      /* two turns of a parallel `for` */
    bool             locks_seen; /* ... which call nothing that takes a lock */
    bool             again;      /* two runs of one task (#4048) */
    const char      *task_name;
    const char      *origin;
} Meet;
typedef struct { const Iron_Node *key; Meet *value; } MeetOf;
typedef struct { const Iron_Node *key; Iron_Node *value; } ParentOf;
typedef struct { const Iron_Node *key; int value; } NodeSet;

/* What a local was found to hold, so it is read off the body once. */
typedef struct {
    const Iron_Symbol *sym;
    const Iron_Type   *to;
    const Iron_Node   *task, *scope;
    Place             *places;   /* stb_ds */
} Followed;

/* The locks around a call whose guards end after the tasks it leaves, those
 * whose handle is not its result and those whose handle is (held_to_the_end). */
typedef struct { const Iron_Symbol **locks[2]; bool asked[2]; } GuardsAt;
typedef struct { const Iron_Node *key; GuardsAt value; } HeldOf;

typedef struct {
    Iron_Program               *program;
    Iron_BorrowResult          *result;
    const Iron_BorrowSummaries *summaries;
    Iron_Arena                 *arena;
    Iron_DiagList              *diags;
    const _Atomic bool         *cancel;
    Iron_MethodIndex           *methods;
    /* The function being read, and what stands around each of its nodes. */
    Iron_BorrowFunc            *fn;
    ParentOf                   *parents;
    /* The body whose locals are followed: the function's, or that of another
     * one that stores in a global. */
    const Iron_Node            *scope;
    bool                        blocks;      /* the program has `drop` or `copy` blocks */
    bool                        ends;           /* what is asked about is read by a block that ends a value */
    Iron_BlockReads            *block_reads;
    const void                **following;   /* the bindings being followed to what they hold */
    bool                        cut;         /* a binding met itself: what was found is a part */
    int                         walks;       /* of the function's body, by follow_local */
    Followed                   *followed;
    /* The task whose uses are being read: a `var` pointer has there what it
     * was last given before the task started. */
    const Iron_Node            *task;
    PairsOf                    *pairs;       /* function or lambda -> its pairs */
    int                         pair_count;
    LeftOf                     *left;        /* ... -> what the tasks it leaves running do */
    MeetOf                     *meets;
    int                         fact_count;  /* of these two */
    bool                        takes, takes_built;   /* a function takes an object out of a channel */
    NodeSet                    *reported;
    NodeSet                    *written;     /* globals some function writes */
    Iron_BorrowGlobal          *written_names; /* stb_ds: the same, by name */
    bool                        written_built;
    /* Globals a function or a lambda used as a value may touch: those a
     * function value nothing shows may reach (#3673). */
    struct ValueGlobal { Iron_BorrowGlobal g; bool write; } *by_values;   /* stb_ds */
    bool                        by_values_built;
    enum { MAIN_UNREAD, MAIN_NAMED, MAIN_UNNAMED } entry;   /* does the program name its `main`? */
    bool                        lead, lead_built;   /* a global leads to an object */
    /* Does no global lead to the object of `sym` (`object`: to those of the
     * type that it reaches)? */
    struct Staying { const Iron_Symbol *sym; const Iron_Node *value; const void *object; bool reach, stays; } *staying;   /* stb_ds */
    const Iron_Node            *spawn;       /* the task whose pairs are placed, or NULL */
    Iron_Node                 **window;      /* stb_ds: what runs while it may */
    NodeSet                    *made;        /* `val a = f()` -> 1: `f` returns a new object, 2: it may not */
    NodeSet                    *copied;      /* globals whose handle gets another name */
    NodeSet                    *keeping;     /* lock globals -> 1: what one has is its own, 2: it may not be */
    bool                        copied_built;
    bool                        hidden;
    const Iron_Node           **lambdas_read; /* stb_ds: by read_lambda, for the one asked about */
    bool                        carried;     /* objects_in lists what channels carry */
    const Iron_Symbol        ***lock_lists;  /* stb_ds: every `Use.locks`, to free */
    /* What the tasks that callees leave do is known: a call is read for it
     * too, without the locks held around the call (#4028). */
    bool                        after;
    HeldOf                     *held;        /* ... and which of those locks last as long as the task */
} Lent;

static const Iron_Type *type_of(const Iron_Node *n) {
    return n ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
}

static const Iron_Type *bare(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t;
}

static bool is_pointer(const Iron_Type *t) {
    t = bare(t);
    return t && t->kind == IRON_TYPE_PTR;
}

static bool is_shared(const Iron_Type *t) {
    t = bare(t);
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
}

static const Iron_Type *behind(const Iron_Type *t) {
    t = bare(t);
    if (!t) return NULL;
    if (t->kind == IRON_TYPE_PTR) return bare(t->ptr.pointee);
    if (t->kind == IRON_TYPE_RC) return bare(t->rc.inner);
    if (t->kind == IRON_TYPE_WEAK_RC) return bare(t->weak_rc.inner);
    return t;
}

static bool same_type(const Iron_Type *a, const Iron_Type *b) {
    a = bare(a);
    b = bare(b);
    if (a == b) return true;
    if (!a || !b || a->kind != b->kind) return false;
    if (a->kind == IRON_TYPE_OBJECT && a->object.decl == b->object.decl && !a->object.elem &&
        !b->object.elem)
        return true;
    return iron_type_equals(a, b);
}

static void add_step(Place *p, Step st) {
    if (p->open) return;
    if (p->n == PLACE_MAX) {
        p->open = true;
        return;
    }
    p->step[p->n++] = st;
}

static bool is_global(const Iron_Node *d) {
    if (!d) return false;
    if (d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->is_global;
    return d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global;
}

/* The loop whose variable `sym` is, when the variable is the element where
 * it lies: a number, a Bool or a String is read into it. */
static const Iron_ForStmt *element_loop(const Iron_Ident *id) {
    const Iron_Symbol *sym = id->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_FOR) return NULL;
    const Iron_Type *t = bare(id->resolved_type ? id->resolved_type : sym->type);
    if (!t || iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING)
        return NULL;
    return (const Iron_ForStmt *)d;
}

static bool cancelled(const Lent *c) {
    return c->cancel && atomic_load_explicit(c->cancel, memory_order_relaxed);
}

static bool named(const Iron_Type *t, const char *name) {
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, name) == 0;
}

static const Iron_Type *field_type(const Iron_Node *field) {
    const Iron_Field *f = (const Iron_Field *)field;
    return !f ? NULL : f->resolved_type ? f->resolved_type : f->field_type_cached;
}

/* Does a value of this type hold a checked pointer? */
static bool holds_pointer(const Iron_Type *t, int depth) {
    t = bare(t);
    if (!t || depth > 8) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_PTR:   return !t->ptr.is_unchecked;
        case IRON_TYPE_ARRAY: return holds_pointer(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_pointer(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            if (t->object.elem && holds_pointer(t->object.elem, depth + 1)) return true;
            if (t->object.elem2 && holds_pointer(t->object.elem2, depth + 1)) return true;
            const Iron_ObjectDecl *od = t->object.decl;
            for (int i = 0; od && i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
                if (holds_pointer(ft, depth + 1)) return true;
            }
            return false;
        }
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            for (int v = 0; ed && t->enu.variant_payload_types && v < ed->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    if (holds_pointer(t->enu.variant_payload_types[v][k], depth + 1)) return true;
            }
            return false;
        }
        default: return false;
    }
}

/* A value of this type that a `val` capture or a plain parameter names is
 * a copy, or is protected while the call runs. A list, a map, a set and a
 * `nocopy` value are the owner's own. */
static bool own_copy(const Iron_Type *t, bool parameter) {
    t = bare(t);
    if (!t) return false;
    if (t->kind == IRON_TYPE_ARRAY) return t->array.is_bounded || (parameter && t->array.size >= 0);
    if (t->kind == IRON_TYPE_VIEW || t->kind == IRON_TYPE_PTR || is_shared(t)) return false;
    return !named(t, "Map") && !named(t, "Set") && !iron_type_lent_part(t);
}

static Iron_Node *parent_of(Lent *c, const Iron_Node *n) {
    ptrdiff_t at = hmgeti(c->parents, n);
    return at < 0 ? NULL : c->parents[at].value;
}

static bool before(Iron_Span a, Iron_Span b) {
    return a.line < b.line || (a.line == b.line && a.col < b.col);
}

/* ── From an expression to its places ────────────────────────────────────── */

static void places_of(Lent *c, const Iron_Node *e, int depth, Place **out);
static void pointed_to(Lent *c, const Iron_Node *e, bool open, int depth, Place **out);
static void follow_local(Lent *c, const Iron_Symbol *sym, const Iron_Type *to, int depth, Place **out);

/* What an expression that makes or passes a value holding pointers to
 * `to` (NULL: to anything) may put in it: every pointer to that type
 * written in it. */
typedef struct {
    Lent            *c;
    const Iron_Type *to;
    int              depth;
    Place          **out;
} Held;

/* The globals a pointer in the result of the call `e` may lead to: those
 * the callee touches, and any where the callee is not known. */
static void global_results(Lent *c, const Iron_Node *e, Place **out) {
    const Iron_Node *d = iron_borrow_call_target(c->summaries, e);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    if (!s) {
        /* (an object made without an `init` is made of its arguments) */
        const Iron_Node *held = NULL;
        const Iron_Type *on = e->kind == IRON_NODE_METHOD_CALL
                                  ? behind(type_of(((const Iron_MethodCallExpr *)e)->object)) : NULL;
        if (!iron_borrow_value_call(c->summaries, e, &held) && (!on || on->kind != IRON_TYPE_INTERFACE)) return;
        arrput(*out, ((Place){ .root = ROOT_ANY, .name = "a global", .renamed = true, .by_pointer = true }));
        return;
    }
    for (int pass = 0; pass < 2; pass++) {
        const Iron_BorrowGlobal *g = pass ? s->written_globals : s->read_globals;
        int n = pass ? s->written_global_count : s->read_global_count;
        for (int i = 0; i < n; i++)
            if (g[i].decl)
                arrput(*out, ((Place){ .root = ROOT_GLOBAL, .id = g[i].decl, .name = g[i].name, .open = true,
                                       .renamed = true, .by_pointer = true }));
    }
}

static bool held_visit(Iron_Visitor *v, Iron_Node *n) {
    Held *h = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    const Iron_Type *t;
    switch ((int)n->kind) {
        case IRON_NODE_UNARY: case IRON_NODE_IDENT: case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX:
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL:
            t = type_of(n);
            break;
        default:
            return true;
    }
    if (is_pointer(t)) {
        if (!h->to || same_type(behind(t), h->to)) {
            pointed_to(h->c, n, false, h->depth + 1, h->out);
            return false;
        }
        return true;
    }
    if ((n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) && holds_pointer(t, 0))
        global_results(h->c, n, h->out);
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || !holds_pointer(t, 0)) return true;
    if (sym->sym_kind == IRON_SYM_TYPE || sym->sym_kind == IRON_SYM_FUNCTION) return true;
    if (d->kind != IRON_NODE_PARAM && d->kind != IRON_NODE_METHOD_DECL && !is_global(d)) {
        follow_local(h->c, sym, h->to, h->depth + 1, h->out);
        return true;
    }
    /* A pointer in a value the function was given: anywhere in it. */
    Place *in = NULL;
    places_of(h->c, n, h->depth + 1, &in);
    for (ptrdiff_t i = 0; i < arrlen(in); i++) {
        add_step(&in[i], (Step){ .kind = STEP_THROUGH, .to = h->to });
        in[i].by_pointer = in[i].renamed = true;
        arrput(*h->out, in[i]);
    }
    arrfree(in);
    return true;
}

static void held_in(Lent *c, const Iron_Node *e, const Iron_Type *to, int depth, Place **out) {
    Held h = { c, to, depth, out };
    Iron_Visitor v = { &h, held_visit, NULL };
    iron_ast_walk((Iron_Node *)e, &v);
}

static const Iron_Ident *root_ident(const Iron_Node *n) {
    while (n) {
        if (n->kind == IRON_NODE_IDENT) return (const Iron_Ident *)n;
        if (n->kind == IRON_NODE_FIELD_ACCESS) n = ((const Iron_FieldAccess *)n)->object;
        else if (n->kind == IRON_NODE_INDEX) n = ((const Iron_IndexExpr *)n)->object;
        else if (iron_ast_get_lends(n)) n = ((const Iron_MethodCallExpr *)n)->object;
        else return NULL;
    }
    return NULL;
}

static const Iron_Node *root_node(const Iron_Node *n) { return (const Iron_Node *)root_ident(n); }

static bool names_symbol(const Iron_Node *e, const Iron_Symbol *sym) {
    const Iron_Ident *id = root_ident(e);
    return id && id->resolved_sym == sym;
}

static bool marked_var(const Iron_Node *n) {
    if (n->kind == IRON_NODE_IDENT) return ((const Iron_Ident *)n)->is_var_arg;
    if (n->kind == IRON_NODE_FIELD_ACCESS) return ((const Iron_FieldAccess *)n)->is_var_arg;
    return n->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)n)->is_var_arg;
}

typedef struct {
    Held               h;
    const Iron_Symbol *sym;
    bool               itself;   /* the local is a pointer, not a value that holds some */
    bool               views;    /* what the local, a view, is of */
    const Iron_Node   *since;    /* the assignment that ends what it had before */
} Stores;

static void store_found(Stores *s, const Iron_Node *value) {
    if (!value) return;
    if (s->views) {
        places_of(s->h.c, value, s->h.depth + 1, s->h.out);
        return;
    }
    if (s->itself && is_pointer(type_of(value))) pointed_to(s->h.c, value, false, s->h.depth + 1, s->h.out);
    else held_in(s->h.c, value, s->h.to, s->h.depth + 1, s->h.out);
}

/* What a view that a call was given `e` for may be of: `e`, when it is
 * something a view can be taken of. The bytes of a String are written by
 * nobody. */
static void view_sources(Lent *c, const Iron_Node *e, int depth, Place **out) {
    const Iron_Type *t = bare(type_of(e));
    if (t && (t->kind == IRON_TYPE_VIEW || t->kind == IRON_TYPE_ARRAY)) places_of(c, e, depth + 1, out);
}

static bool stores_visit(Iron_Visitor *v, Iron_Node *n) {
    Stores *s = v->ctx;
    const Iron_Node *d = s->sym->decl_node;
    Iron_Node **args = NULL;
    int argc = 0;
    if (s->since && n != s->since && (n == d || n->kind == IRON_NODE_ASSIGN) &&
        before(n->span, s->since->span))
        return true;
    if (n == d) {
        if (n->kind == IRON_NODE_VAL_DECL) store_found(s, ((const Iron_ValDecl *)n)->init);
        else if (n->kind == IRON_NODE_VAR_DECL) store_found(s, ((const Iron_VarDecl *)n)->init);
        else if (n->kind == IRON_NODE_FOR && !s->views) held_in(s->h.c, ((const Iron_ForStmt *)n)->iterable, s->h.to,
                                                   s->h.depth + 1, s->h.out);
    } else if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
        if (names_symbol(a->target, s->sym)) store_found(s, a->value);
    } else if (n->kind == IRON_NODE_CALL) {
        args = ((Iron_CallExpr *)n)->args;
        argc = ((Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        args = ((Iron_MethodCallExpr *)n)->args;
        argc = ((Iron_MethodCallExpr *)n)->arg_count;
    }
    /* A `var` view parameter is assigned a view of another argument. */
    for (int i = 0; s->views && i < argc; i++) {
        if (!names_symbol(args[i], s->sym) || !marked_var(args[i])) continue;
        for (int k = 0; k < argc; k++)
            if (k != i) view_sources(s->h.c, args[k], s->h.depth + 1, s->h.out);
    }
    /* A call that is given the local to write may store another argument in it. */
    bool given = !s->itself && !s->views && n->kind == IRON_NODE_METHOD_CALL &&
                 names_symbol(((const Iron_MethodCallExpr *)n)->object, s->sym);
    for (int i = 0; !given && i < argc; i++)
        given = names_symbol(args[i], s->sym) &&
                (marked_var(args[i]) || (!s->itself && !s->views && is_shared(type_of(root_node(args[i])))));
    for (int i = 0; given && i < argc; i++)
        if (!names_symbol(args[i], s->sym)) held_in(s->h.c, args[i], s->h.to, s->h.depth + 1, s->h.out);
    return true;
}

typedef struct { const Iron_Symbol *sym; int closures; bool found; } StoredInside;

static bool stored_inside_visit(Iron_Visitor *v, Iron_Node *n) {
    StoredInside *k = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) k->closures++;
    if (n->kind == IRON_NODE_ASSIGN && k->closures && names_symbol(((const Iron_AssignStmt *)n)->target, k->sym))
        k->found = true;
    return true;
}

static void stored_inside_post(Iron_Visitor *v, Iron_Node *n) {
    StoredInside *k = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) k->closures--;
}

/* The last assignment of `sym` that is a statement of a block around the
 * task and stands before it. Whatever way leads to the task went through
 * it after everything written above it, so only what is written from there
 * on counts. None when a closure assigns the binding, at a time of its own. */
static const Iron_Node *last_store(Lent *c, const Iron_Symbol *sym) {
    if (!c->task) return NULL;
    StoredInside k = { sym, 0, false };
    Iron_Visitor v = { &k, stored_inside_visit, stored_inside_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    if (k.found) return NULL;
    const Iron_Node *child = c->task;
    for (const Iron_Node *p = parent_of(c, child); p; child = p, p = parent_of(c, p)) {
        if (p->kind == IRON_NODE_LAMBDA) return NULL;
        if (p->kind != IRON_NODE_BLOCK) continue;
        const Iron_Block *b = (const Iron_Block *)p;
        const Iron_Node *last = NULL;
        for (int i = 0; i < b->stmt_count && b->stmts[i] != child; i++) {
            const Iron_Node *st = b->stmts[i];
            const Iron_Node *to = st && st->kind == IRON_NODE_ASSIGN ? ((const Iron_AssignStmt *)st)->target : NULL;
            if (to && to->kind == IRON_NODE_IDENT && ((const Iron_Ident *)to)->resolved_sym == sym) last = st;
        }
        if (last) return last;
    }
    return NULL;
}

/* One name of a destructuring is a global of its own. */
static const Iron_Node *global_of(const Place *p) {
    return p->global ? iron_borrow_global_key(p->global, p->name) : NULL;
}

static bool same_place(const Place *a, const Place *b) {
    if (a->root != b->root || a->id != b->id || a->n != b->n || a->open != b->open || a->fresh != b->fresh || a->local != b->local ||
        a->from != b->from || a->from_value != b->from_value)
        return false;
    if (a->root == ROOT_SHARED && a->type != b->type && !same_type(a->type, b->type)) return false;
    if (a->takes != b->takes) return false;
    if (a->unnamed != b->unnamed || a->of_global != b->of_global || a->by_global != b->by_global || global_of(a) != global_of(b)) return false;
    for (int i = 0; i < a->n; i++) {
        const Step *x = &a->step[i], *y = &b->step[i];
        if (x->kind != y->kind || x->lit != y->lit || x->index != y->index || x->to != y->to) return false;
        if (x->kind == STEP_FIELD && strcmp(x->field, y->field) != 0) return false;
    }
    return true;
}

/* Leaves each place from `first` on in `*list` once. */
static void unique(Place **list, ptrdiff_t first) {
    for (ptrdiff_t i = first; i < arrlen(*list); i++)
        for (ptrdiff_t k = first; k < i; k++)
            if (same_place(&(*list)[k], &(*list)[i]) && (*list)[k].base == (*list)[i].base &&
                (*list)[k].by_handle == (*list)[i].by_handle && (*list)[k].renamed == (*list)[i].renamed) {
                arrdelswap(*list, i);
                i--;
                break;
            }
}

#define WALKS_MAX 1000

/* What the pointers to `to` a local holds (or the local itself, a pointer)
 * may point to: whatever the function gives it, wherever it does. */
static void follow_local(Lent *c, const Iron_Symbol *sym, const Iron_Type *to, int depth, Place **out) {
    if (!sym || !sym->decl_node || !c->scope) return;
    for (ptrdiff_t i = 0; i < arrlen(c->following); i++)
        if (c->following[i] == sym) {
            c->cut = true;
            return;
        }
    for (ptrdiff_t i = 0; i < arrlen(c->followed); i++) {
        const Followed *f = &c->followed[i];
        if (f->sym != sym || f->task != c->task || f->scope != c->scope || f->to != to) continue;
        for (ptrdiff_t k = 0; k < arrlen(f->places); k++) arrput(*out, f->places[k]);
        return;
    }
    if (depth > 24 || ++c->walks > WALKS_MAX) {
        arrput(*out, ((Place){ .root = ROOT_LOST, .name = sym->name, .renamed = true, .by_pointer = true,
                               .open = true }));
        return;
    }
    ptrdiff_t first = arrlen(*out);
    bool cut = c->cut;
    c->cut = false;
    arrput(c->following, sym);
    const Iron_Node *d = sym->decl_node;
    bool one = d->kind == IRON_NODE_VAR_DECL ||
               (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0);
    const Iron_Type *own = sym->type;
    if (one && !own)
        own = d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->declared_type
                                            : ((const Iron_ValDecl *)d)->declared_type;
    Stores s = { { c, to, depth, out }, sym, one && is_pointer(own), false, NULL };
    if (s.itself && d->kind == IRON_NODE_VAR_DECL && c->scope == c->fn->decl) s.since = last_store(c, sym);
    Iron_Visitor v = { &s, stores_visit, NULL };
    iron_ast_walk((Iron_Node *)c->scope, &v);
    (void)arrpop(c->following);
    unique(out, first);
    if (!c->cut || arrlen(c->following) == 0) {
        Followed f = { sym, to, c->task, c->scope, NULL };
        for (ptrdiff_t i = first; i < arrlen(*out); i++) arrput(f.places, (*out)[i]);
        arrput(c->followed, f);
    }
    c->cut = arrlen(c->following) > 0 && (c->cut || cut);
}

/* The places a local view is of. */
static void follow_view(Lent *c, const Iron_Symbol *sym, int depth, Place **out) {
    if (depth > 24 || !c->scope) return;
    for (ptrdiff_t i = 0; i < arrlen(c->following); i++)
        if (c->following[i] == sym) return;
    arrput(c->following, sym);
    Stores s = { { c, NULL, depth, out }, sym, false, true, NULL };
    Iron_Visitor v = { &s, stores_visit, NULL };
    iron_ast_walk((Iron_Node *)c->scope, &v);
    (void)arrpop(c->following);
}

typedef struct {
    Lent            *c;
    const Iron_Node *decl;
    const Iron_Type *to;
    int              depth;
    Place          **out;
} GlobalStores;

static void global_given(GlobalStores *g, const Iron_Node *value) {
    if (value && is_pointer(type_of(value))) pointed_to(g->c, value, false, g->depth + 1, g->out);
    else if (value) held_in(g->c, value, g->to, g->depth + 1, g->out);
}

static bool global_stores_visit(Iron_Visitor *v, Iron_Node *n) {
    GlobalStores *g = v->ctx;
    if (n->kind != IRON_NODE_ASSIGN) return true;
    const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
    const Iron_Ident *id = root_ident(a->target);
    if (id && id->resolved_sym && id->resolved_sym->decl_node == g->decl) global_given(g, a->value);
    return true;
}

/* What the pointers to `to` that the global holds may point to: what it is
 * declared with, and what any function assigns to it. False when nothing
 * shows. */
static bool follow_global(Lent *c, const Iron_Node *decl, const Iron_Type *to, int depth, Place **out) {
    ptrdiff_t first = arrlen(*out);
    if (depth > 24) return false;
    for (ptrdiff_t i = 0; i < arrlen(c->following); i++)
        if (c->following[i] == decl) return true;
    arrput(c->following, decl);
    GlobalStores g = { c, decl, to, depth, out };
    const Iron_Node *scope = c->scope;
    bool var = decl->kind == IRON_NODE_VAR_DECL;
    global_given(&g, var ? ((const Iron_VarDecl *)decl)->init : ((const Iron_ValDecl *)decl)->init);
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; var && i < total; i++) {
        Iron_Node *f = c->program->decls[i];
        if (!f || (f->kind != IRON_NODE_FUNC_DECL && f->kind != IRON_NODE_METHOD_DECL)) continue;
        c->scope = f;
        Iron_Visitor v = { &g, global_stores_visit, NULL };
        iron_ast_walk(f, &v);
    }
    c->scope = scope;
    (void)arrpop(c->following);
    return arrlen(*out) > first;
}

/* The `match` a payload binding is made by, NULL for any other binding. */
static const Iron_Node *matched_by(Lent *c, const Iron_Node *d) {
    if (!d || d->kind != IRON_NODE_PATTERN) return NULL;
    const Iron_Node *p = parent_of(c, d);
    while (p && p->kind != IRON_NODE_MATCH) p = parent_of(c, p);
    return p ? ((const Iron_MatchStmt *)p)->subject : NULL;
}

/* A `val` that was given a new object and nothing else holds it unless it
 * was copied: two such locals hold two objects. */
static const void *fresh_local(Lent *c, const Iron_Symbol *sym) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->is_global ||
        ((const Iron_ValDecl *)d)->binding_count)
        return NULL;
    const Iron_Node *init = ((const Iron_ValDecl *)d)->init;
    if (!init || init->kind == IRON_NODE_RC) return init ? sym : NULL;
    if (init->kind != IRON_NODE_CALL && init->kind != IRON_NODE_METHOD_CALL) return NULL;
    ptrdiff_t at = hmgeti(c->made, d);
    if (at < 0) {
        hmput(c->made, d, iron_borrow_makes_object(c->program, c->summaries, init) ? 1 : 2);
        at = hmgeti(c->made, d);
    }
    return c->made[at].value == 1 ? sym : NULL;
}

/* The declaration of what a handle to `t` shares: an object, or the
 * interface a value of which it shares. */
static const void *shared_decl(const Iron_Type *t) {
    if (!t) return NULL;
    if (t->kind == IRON_TYPE_OBJECT) return t->object.decl;
    return t->kind == IRON_TYPE_INTERFACE ? (const void *)t->interface.decl : NULL;
}

/* `p` is where a pointer or a `shared` handle of type `t` is kept: add the
 * places of what it leads to. */
static void through(Lent *c, Place p, const Iron_Type *t, int depth, Place **out) {
    if (is_shared(t)) {
        const Iron_Symbol *sym = p.root == ROOT_LOCAL && p.n == 0 ? p.id : NULL;
        for (int hops = 0; sym && hops < 16; hops++) {
            const Iron_Node *d = sym->decl_node;
            const Iron_Node *init = d && d->kind == IRON_NODE_VAL_DECL &&
                                    ((const Iron_ValDecl *)d)->binding_count == 0
                                        ? ((const Iron_ValDecl *)d)->init : NULL;
            if (!init || init->kind != IRON_NODE_IDENT) break;
            sym = ((const Iron_Ident *)init)->resolved_sym;
        }
        const Iron_Symbol *from = p.root == ROOT_LOCAL ? p.id : p.root == ROOT_SHARED ? p.from : NULL;
        Place q = { .root = ROOT_SHARED, .name = p.name, .type = behind(t), .from = from,
                    .id = shared_decl(behind(t)),
                    .fresh = fresh_local(c, sym), .local = sym, .fresh_in = c->fn,
                    .global = p.root == ROOT_GLOBAL && p.n == 0 ? p.id : NULL,
                    .renamed = p.renamed, .base = p.base, .by_pointer = true,
                    .by_handle = true, .from_value = p.from_value,
                    .of_global = p.root == ROOT_GLOBAL || p.of_global };
        arrput(*out, q);
        return;
    }
    if (p.root == ROOT_LOCAL) {
        follow_local(c, p.id, behind(t), depth + 1, out);
        return;
    }
    if (p.root == ROOT_GLOBAL && follow_global(c, p.id, behind(t), depth + 1, out)) return;
    add_step(&p, (Step){ .kind = STEP_THROUGH, .to = behind(t) });
    p.by_pointer = p.renamed = true;
    arrput(*out, p);
}

/* Is `e` a handle that no binding names: what a call returns, a part of
 * that? One made there (`shared T(..)`) is a new object. */
static bool nameless_handle(const Iron_Node *e) {
    return e && is_shared(type_of(e)) && !root_ident(e) && e->kind != IRON_NODE_RC;
}

/* What a message calls such a handle. */
static const char *nameless_text(Lent *c, const Iron_Node *e) {
    const char *name = NULL;
    if (e->kind == IRON_NODE_FIELD_ACCESS) return ((const Iron_FieldAccess *)e)->field;
    if (e->kind == IRON_NODE_METHOD_CALL) name = ((const Iron_MethodCallExpr *)e)->method;
    const Iron_Node *f = e->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)e)->callee : NULL;
    if (f && f->kind == IRON_NODE_IDENT) name = ((const Iron_Ident *)f)->name;
    if (!name) return "a `shared` handle";
    char text[160];
    snprintf(text, sizeof(text), "%s()", name);
    return iron_arena_strdup(c->arena, text, strlen(text));
}

/* The objects the handle `e` shares. One that no binding names may be any
 * of its type, as one a local was given by a call is. */
static void shared_by(Lent *c, const Iron_Node *e, int depth, Place **out) {
    const Iron_Type *t = type_of(e);
    if (nameless_handle(e)) {
        through(c, (Place){ .root = ROOT_LOCAL, .name = nameless_text(c, e), .from_value = e }, t, depth, out);
        return;
    }
    Place *kept = NULL;
    places_of(c, e, depth + 1, &kept);
    for (ptrdiff_t i = 0; i < arrlen(kept); i++) through(c, kept[i], t, depth, out);
    arrfree(kept);
}

static void step_into(Lent *c, const Iron_Node *object, Step st, int depth, Place **out) {
    Place *at = NULL;
    const Iron_Type *t = type_of(object);
    if (is_shared(t)) {
        shared_by(c, object, depth, &at);
    } else {
        places_of(c, object, depth + 1, &at);
        if (is_pointer(t)) {
            Place *from = at;
            at = NULL;
            for (ptrdiff_t i = 0; i < arrlen(from); i++) through(c, from[i], t, depth, &at);
            arrfree(from);
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(at); i++) {
        add_step(&at[i], st);
        arrput(*out, at[i]);
    }
    arrfree(at);
}

static Step item_step(const Iron_Node *object, const Iron_Node *index) {
    Step st = { .kind = STEP_ITEM };
    const Iron_Type *t = behind(type_of(object));
    if (index && index->kind == IRON_NODE_INT_LIT && t && t->kind == IRON_TYPE_ARRAY) {
        const char *x = ((const Iron_IntLit *)index)->value;
        long long v = 0;
        bool plain = x && *x;
        for (const char *p = x; plain && *p; p++) {
            plain = *p >= '0' && *p <= '9' && v < 100000000;
            if (plain) v = v * 10 + (*p - '0');
        }
        st.lit = plain;
        st.index = v;
    }
    return st;
}

/* The places from `first` on are what a view is of: anything in them. */
static void of_view(Place *list, ptrdiff_t first) {
    for (ptrdiff_t i = first; i < arrlen(list); i++) {
        list[i].open = list[i].renamed = true;
        list[i].by_handle = false;
    }
}

/* The places `e` may name, none for a value of its own. A pointer or a
 * handle is the place it is kept in, not what it leads to. */
static void places_of(Lent *c, const Iron_Node *e, int depth, Place **out) {
    if (!e || depth > 32) return;
    switch ((int)e->kind) {
        case IRON_NODE_IDENT: {
            const Iron_Ident *id = (const Iron_Ident *)e;
            const Iron_Symbol *sym = id->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (!d || sym->sym_kind == IRON_SYM_TYPE || sym->sym_kind == IRON_SYM_FUNCTION) return;
            const Iron_ForStmt *loop = element_loop(id);
            if (loop) {
                ptrdiff_t first = arrlen(*out);
                step_into(c, loop->iterable, (Step){ .kind = STEP_ITEM }, depth, out);
                for (ptrdiff_t i = first; i < arrlen(*out); i++) {
                    (*out)[i].renamed = true;
                    (*out)[i].by_handle = false;
                    (*out)[i].base = sym;
                }
                if (arrlen(*out) > first) return;
            }
            /* A payload a `match` lends, and what a view is of. */
            const Iron_Type *own = bare(id->resolved_type ? id->resolved_type : sym->type);
            const Iron_Node *subject = matched_by(c, d);
            bool lent = own && (subject ? !iron_type_is_numeric(own) && own->kind != IRON_TYPE_BOOL &&
                                              own->kind != IRON_TYPE_STRING
                                        : own->kind == IRON_TYPE_VIEW && !is_global(d) &&
                                              d->kind != IRON_NODE_PARAM);
            if (lent) {
                ptrdiff_t first = arrlen(*out);
                if (subject) step_into(c, subject, (Step){ .kind = STEP_FIELD, .field = "a payload" }, depth, out);
                else follow_view(c, sym, depth + 1, out);
                for (ptrdiff_t i = first; i < arrlen(*out); i++) {
                    (*out)[i].open = (*out)[i].renamed = true;
                    (*out)[i].by_handle = false;
                    (*out)[i].base = sym;
                }
                if (arrlen(*out) > first) return;
            }
            Place p = { .root = ROOT_LOCAL, .id = sym, .name = id->name ? id->name : "?", .base = sym };
            if (d->kind == IRON_NODE_PARAM || d->kind == IRON_NODE_METHOD_DECL) {
                p.root = ROOT_PARAM;
                p.id = d;
            } else if (is_global(d)) {
                p.root = ROOT_GLOBAL;
                p.id = d;
            }
            arrput(*out, p);
            return;
        }
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
            step_into(c, fa->object, (Step){ .kind = STEP_FIELD, .field = fa->field ? fa->field : "" }, depth,
                      out);
            return;
        }
        case IRON_NODE_INDEX: {
            const Iron_IndexExpr *ix = (const Iron_IndexExpr *)e;
            step_into(c, ix->object, item_step(ix->object, ix->index), depth, out);
            return;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            if (iron_ast_get_lends(e)) {
                step_into(c, mc->object, item_step(mc->object, mc->arg_count == 1 ? mc->args[0] : NULL), depth,
                          out);
                return;
            }
            /* A view is of the storage it was made of, at positions of its
             * own: the receiver of a built-in method, an argument of a
             * method written in Iron, as of a function. */
            const Iron_Type *t = bare(type_of(e)), *of = bare(type_of(mc->object));
            if (!t || t->kind != IRON_TYPE_VIEW) return;
            const Iron_Node *held = NULL;
            bool written = iron_borrow_call_target(c->summaries, e) || iron_borrow_value_call(c->summaries, e, &held);
            ptrdiff_t first = arrlen(*out);
            if (written) view_sources(c, mc->object, depth, out);
            else if (of && of->kind != IRON_TYPE_STRING) places_of(c, mc->object, depth + 1, out);
            for (int i = 0; written && i < mc->arg_count; i++) view_sources(c, mc->args[i], depth, out);
            of_view(*out, first);
            return;
        }
        case IRON_NODE_CALL: {
            /* A function that returns a view returns one of its argument. */
            const Iron_CallExpr *call = (const Iron_CallExpr *)e;
            const Iron_Type *t = bare(type_of(e));
            if (!t || t->kind != IRON_TYPE_VIEW) return;
            ptrdiff_t first = arrlen(*out);
            for (int i = 0; i < call->arg_count; i++) view_sources(c, call->args[i], depth, out);
            of_view(*out, first);
            return;
        }
        default:
            return;
    }
}

/* The places the pointer `e` may point to. `open`: or to a part of them. */
static void pointed_to(Lent *c, const Iron_Node *e, bool open, int depth, Place **out) {
    if (!e || depth > 32) return;
    ptrdiff_t first = arrlen(*out);
    const Iron_Type *t = type_of(e);
    bool call = e->kind == IRON_NODE_CALL || (e->kind == IRON_NODE_METHOD_CALL && !iron_ast_get_lends(e));
    if (!is_pointer(t)) {
        places_of(c, e, depth + 1, out);
    } else if (e->kind == IRON_NODE_UNARY) {
        places_of(c, ((const Iron_UnaryExpr *)e)->operand, depth + 1, out);
    } else if (call) {
        /* What the callee gives back comes from what it was given, or is a
         * global it touches. */
        const Iron_Node *d = iron_borrow_call_target(c->summaries, e);
        const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
        bool method = e->kind == IRON_NODE_METHOD_CALL;
        const Iron_Node *recv = method ? ((const Iron_MethodCallExpr *)e)->object : NULL;
        Iron_Node **args = method ? ((const Iron_MethodCallExpr *)e)->args : ((const Iron_CallExpr *)e)->args;
        int argc = method ? ((const Iron_MethodCallExpr *)e)->arg_count : ((const Iron_CallExpr *)e)->arg_count;
        int skip = d && d->kind == IRON_NODE_METHOD_DECL ? iron_method_recv_count((const Iron_MethodDecl *)d) : 0;
        if (recv) pointed_to(c, recv, true, depth + 1, out);
        for (int i = 0; i < argc; i++) {
            const Iron_BorrowParamSummary *ps =
                s ? iron_borrow_summary_param(s, iron_borrow_summary_slot(s, d, skip + i)) : NULL;
            if (ps && !method && !ps->to_result) continue;
            if (is_pointer(type_of(args[i]))) pointed_to(c, args[i], true, depth + 1, out);
            else if (holds_pointer(type_of(args[i]), 0)) held_in(c, args[i], behind(t), depth + 1, out);
            else places_of(c, args[i], depth + 1, out);
        }
        global_results(c, e, out);
        open = true;
    } else if (e->kind == IRON_NODE_IDENT || e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX ||
               e->kind == IRON_NODE_METHOD_CALL) {
        Place *kept = NULL;
        places_of(c, e, depth + 1, &kept);
        for (ptrdiff_t i = 0; i < arrlen(kept); i++) through(c, kept[i], t, depth, out);
        arrfree(kept);
    } else {
        held_in(c, e, behind(t), depth + 1, out);
    }
    for (ptrdiff_t i = first; i < arrlen(*out); i++) {
        (*out)[i].renamed = (*out)[i].by_pointer = true;
        (*out)[i].by_handle = false;
        if (open) (*out)[i].open = true;
    }
}

/* ── What a node does ────────────────────────────────────────────────────── */

typedef struct {
    ParentOf  **map;
    Iron_Node **stack;
    Lent       *c;
} Parents;

static bool parents_visit(Iron_Visitor *v, Iron_Node *n) {
    Parents *p = v->ctx;
    if (arrlen(p->stack)) hmput(*p->map, (const Iron_Node *)n, arrlast(p->stack));
    arrput(p->stack, n);
    if (p->c->blocks) iron_borrow_blocks_note(p->c->summaries, n, &p->c->block_reads);
    return true;
}

static void parents_post(Iron_Visitor *v, Iron_Node *n) {
    Parents *p = v->ctx;
    (void)n;
    (void)arrpop(p->stack);
}

static void forget_followed(Lent *c) {
    for (ptrdiff_t i = 0; i < arrlen(c->followed); i++) arrfree(c->followed[i].places);
    arrfree(c->followed);
    c->walks = 0;
}

static void enter_function(Lent *c, Iron_BorrowFunc *fn) {
    if (c->fn == fn) return;
    hmfree(c->parents);
    hmfree(c->block_reads);
    forget_followed(c);
    c->fn = fn;
    c->scope = fn->decl;
    if (c->blocks) iron_borrow_runs_read(c->summaries, fn->decl);
    Parents p = { &c->parents, NULL, c };
    Iron_Visitor v = { &p, parents_visit, parents_post };
    iron_ast_walk((Iron_Node *)fn->decl, &v);
    arrfree(p.stack);
}

typedef struct { const Iron_Node *guard; bool kept; } GuardUse;

static bool guard_use_visit(Iron_Visitor *v, Iron_Node *n) {
    GuardUse *g = v->ctx;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        if (mc->object && iron_flow_ident_binding(mc->object).decl == g->guard && mc->method &&
            (strcmp(mc->method, "get") == 0 || strcmp(mc->method, "set") == 0)) {
            for (int i = 0; i < mc->arg_count; i++) iron_ast_walk(mc->args[i], v);
            return false;
        }
    }
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == g->guard) g->kept = false;
    return g->kept;
}

/* The locks held at `at`: `val g = m.lock()` (or `write()`, or `read()`
 * for a use that only reads) stands before it in a block around it, `m` is
 * bound once, and the guard is used by `get()` and `set()` alone, so it
 * lives to the end of its block. Two uses under one lock are ordered. */
static const Iron_Symbol **locks_at(Lent *c, const Iron_Node *at, bool write) {
    const Iron_Symbol **held = NULL;
    const Iron_Node *child = at;
    for (const Iron_Node *p = parent_of(c, at); p; child = p, p = parent_of(c, p)) {
        if (p->kind == IRON_NODE_LAMBDA || p->kind == IRON_NODE_SPAWN) break;
        if (p->kind != IRON_NODE_BLOCK) continue;
        const Iron_Block *b = (const Iron_Block *)p;
        for (int i = 0; i < b->stmt_count && b->stmts[i] != child; i++) {
            const Iron_Node *st = b->stmts[i];
            const Iron_Node *init = st && st->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)st)->init : NULL;
            if (!init || init->kind != IRON_NODE_METHOD_CALL) continue;
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)init;
            if (!mc->method || mc->arg_count || !mc->object || mc->object->kind != IRON_NODE_IDENT) continue;
            if (strcmp(mc->method, "lock") != 0 && strcmp(mc->method, "write") != 0 &&
                (write || strcmp(mc->method, "read") != 0))
                continue;
            const Iron_Type *lt = behind(type_of(mc->object));
            const Iron_Symbol *m = ((const Iron_Ident *)mc->object)->resolved_sym;
            if ((!named(lt, "Mutex") && !named(lt, "RWLock")) || !m || m->is_mutable) continue;
            GuardUse g = { st, true };
            Iron_Visitor v = { &g, guard_use_visit, NULL };
            iron_ast_walk((Iron_Node *)p, &v);
            if (g.kept) arrput(held, m);
        }
    }
    if (held) arrput(c->lock_lists, held);
    return held;
}

typedef struct {
    Lent            *c;
    const Iron_Node *at;      /* the node that does it */
    Use            **out;
    const char      *text;    /* the name the source uses, NULL: the place's own */
} Doing;

static void add_use(Doing *d, Place p, bool write, bool exact) {
    const char *text = d->text ? d->text : p.base && p.base->name ? p.base->name : p.name;
    Use u = { .at = p, .write = write, .exact = exact, .span = d->at->span, .text = text };
    u.locks = locks_at(d->c, d->at, write);
    arrput(*d->out, u);
}

/* Is what the place names the owner's own storage? An object a function
 * was given by value is not (see the head of the file). */
static bool lent_place(const Place *p) {
    if (p->by_pointer || p->root != ROOT_PARAM) return true;
    const Iron_Node *d = p->id;
    if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        return !((md->is_readonly || md->is_pure) && p->base && own_copy(p->base->type, true));
    }
    const Iron_Param *pm = (const Iron_Param *)d;
    if (pm->is_var || pm->is_mut_receiver) return true;
    return !own_copy(p->base && p->base->type ? p->base->type : pm->resolved_type, true);
}

/* (frees `ps`) */
static void add_places(Doing *d, const Iron_Node *e, Place *ps, bool write, bool exact) {
    const Iron_Ident *id = root_ident(e);
    d->text = id ? id->name : NULL;
    for (ptrdiff_t i = 0; i < arrlen(ps); i++)
        if (lent_place(&ps[i])) add_use(d, ps[i], write, exact);
    arrfree(ps);
    d->text = NULL;
}

/* A use of what `e` names: through a pointer or a handle, of what it leads
 * to. */
static void use_value(Doing *d, const Iron_Node *e, bool write, bool exact) {
    Place *ps = NULL;
    const Iron_Type *t = type_of(e);
    if (is_pointer(t)) {
        pointed_to(d->c, e, false, 0, &ps);
    } else if (is_shared(t)) {
        shared_by(d->c, e, 0, &ps);
    } else {
        places_of(d->c, e, 0, &ps);
    }
    add_places(d, e, ps, write, exact);
}

/* What an interface value or a closure hides, for the questions about the
 * handles a value holds: a walk of the program, made when one is asked. */
static void hidden_on(Lent *c) {
    if (c->hidden) return;
    c->hidden = true;
    iron_borrow_hidden_table(c->program, true);
}

/* What the pointers in the value `e` lead to, for a callee that is given
 * the value and may read through them. */
static void use_held(Doing *d, const Iron_Node *e) {
    const Iron_Type *t = type_of(e);
    if (is_pointer(t) || !holds_pointer(t, 0)) return;
    Place *ps = NULL;
    held_in(d->c, e, NULL, 0, &ps);
    for (ptrdiff_t i = 0; i < arrlen(ps); i++) ps[i].open = ps[i].renamed = ps[i].by_pointer = true;
    add_places(d, e, ps, false, false);
}

/* A handle of type `t` may be read through: the object it shares. */
static void object_read(const Iron_Type *t, const Iron_Type ***out) {
    const Iron_Type *in = behind(t);
    if (!in || iron_sync_type(in)) return;
    for (ptrdiff_t i = 0; i < arrlen(*out); i++)
        if (same_type((*out)[i], in)) return;
    arrput(*out, in);
}

static void add_type(const Iron_Type *t, const Iron_Type ***out) {
    for (ptrdiff_t i = 0; t && i < arrlen(*out); i++)
        if (same_type((*out)[i], t)) return;
    if (t) arrput(*out, t);
}

/* The objects behind every handle that can be reached from a value of the
 * type, through handles, pointers and what an interface value may be
 * (`carried`: not those, but the types of what the channels there carry). What
 * a lock holds is reached under the lock, and a function value a task runs
 * was held to what a task may do. */
static void objects_in(Lent *c, const Iron_Type *t, Iron_TypeSeen *seen, const Iron_Type ***out, int depth) {
    t = bare(t);
    if (!t || depth > 64) return;
    switch ((int)t->kind) {
        case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC:
            if (!c->carried) object_read(t, out);
            objects_in(c, behind(t), seen, out, depth + 1);
            return;
        case IRON_TYPE_PTR:   objects_in(c, t->ptr.pointee, seen, out, depth + 1); return;
        case IRON_TYPE_VIEW:  objects_in(c, t->view.elem, seen, out, depth + 1); return;
        case IRON_TYPE_ARRAY: objects_in(c, t->array.elem, seen, out, depth + 1); return;
        /* What it returns when it is called. */
        case IRON_TYPE_FUNC:
            /* (Which may have come out of a channel.) */
            if (c->carried) add_type(t->func.return_type, out);
            objects_in(c, t->func.return_type, seen, out, depth + 1);
            return;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++) objects_in(c, t->tuple.elem_types[i], seen, out, depth + 1);
            return;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            if (!iron_type_enter(seen, t)) return;
            for (int v = 0; ed && t->enu.variant_payload_types && v < ed->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    objects_in(c, t->enu.variant_payload_types[v][k], seen, out, depth + 1);
            }
            return;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (od && c->carried && iron_sync_type(t)) {
                if (named(t, "Channel")) add_type(t->object.elem, out);
                else objects_in(c, t->object.elem, seen, out, depth + 1);
            }
            if (!od || (iron_sync_type(t) && !c->ends) || !iron_type_enter(seen, t)) return;
            objects_in(c, t->object.elem, seen, out, depth + 1);
            objects_in(c, t->object.elem2, seen, out, depth + 1);
            for (int i = 0; i < od->field_count; i++) objects_in(c, field_type(od->fields[i]), seen, out, depth + 1);
            return;
        }
        case IRON_TYPE_INTERFACE: {
            if (!t->interface.decl || !t->interface.decl->name || !iron_type_enter(seen, t)) return;
            if (!c->methods) c->methods = iron_method_index_new(c->program->decls, c->program->decl_count);
            int count = 0;
            Iron_ObjectDecl **impls = iron_method_index_implementors(c->methods, t->interface.decl->name, &count);
            for (int i = 0; i < count; i++) {
                if (!impls[i] || !iron_seen_enter(seen, impls[i])) continue;
                for (int k = 0; k < impls[i]->field_count; k++)
                    objects_in(c, field_type(impls[i]->fields[k]), seen, out, depth + 1);
            }
            return;
        }
        default: return;
    }
}

/* The objects read on the way `way` from a value of type `t`: the one at
 * its end, or, where the types do not show each step, any beneath the
 * last that they do. */
static void objects_on(Lent *c, const Iron_Type *t, const char *way, const Iron_Type ***out) {
    const char *star = strchr(way, '*');
    const Iron_Type *to = star ? NULL : iron_borrow_way_type(t, way);
    if (is_shared(to)) {
        object_read(to, out);
        return;
    }
    const char *name = star ? star + 1 : "";
    char steps[256];
    size_t n = star && star > way ? (size_t)(star - way - 1) : 0;
    if (n && n < sizeof(steps)) {
        memcpy(steps, way, n);
        steps[n] = '\0';
        const Iron_Type *from = iron_borrow_way_type(t, steps);
        if (from) t = from;
    }
    const Iron_Type **all = NULL;
    Iron_TypeSeen seen;
    iron_seen_init(&seen);
    objects_in(c, t, &seen, &all, 0);
    iron_seen_free(&seen);
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        const char *called = iron_borrow_object_name(all[i]);
        if (!*name || !*called || strcmp(name, called) == 0) arrput(*out, all[i]);
    }
    arrfree(all);
}

/* Reads of the objects on the way `way` from a value of type `t`. `at`: the
 * binding or the global it is the value of. */
static void read_on(Doing *d, const Iron_Type *t, const char *way, Place at) {
    const Iron_Type **objects = NULL;
    objects_on(d->c, t, way, &objects);
    for (ptrdiff_t k = 0; k < arrlen(objects); k++) {
        Place p = at;
        p.root = ROOT_SHARED;
        p.type = objects[k];
        p.id = objects[k]->kind == IRON_TYPE_OBJECT ? objects[k]->object.decl : NULL;
        p.open = p.by_pointer = true;
        /* (The rest of the rule compares handles, and has no name for one that
         * a callee gets from a global: same_binding.) */
        p.by_handle = !p.by_global;
        p.renamed |= p.by_global;
        add_use(d, p, false, false);
    }
    arrfree(objects);
}

/* What the call reads through the handles in what it is given. A handle
 * that is itself the receiver or an argument is a use of its own. */
static void use_reads(Doing *d, const Iron_Node *call) {
    Iron_BorrowCallRead *reads = NULL;
    iron_borrow_call_reads(d->c->summaries, call, d->c->arena, &reads);
    for (ptrdiff_t i = 0; i < arrlen(reads); i++) {
        if (!*reads[i].way) continue;
        const Iron_Ident *id = root_ident(reads[i].value);
        d->text = id ? id->name : "a value it is given";
        read_on(d, type_of(reads[i].value), reads[i].way,
                (Place){ .name = d->text, .base = id ? id->resolved_sym : NULL,
                         .from = id ? id->resolved_sym : NULL, .from_value = id ? NULL : reads[i].value,
                         .fresh_in = d->c->fn });
        d->text = NULL;
    }
    arrfree(reads);
}

/* The objects of that name ("": any) that come out of the channels a value of
 * type `t` is or leads to, and out of those they carry (stb_ds). */
static void objects_received(Lent *c, const Iron_Type *t, const char *name, const Iron_Type ***out) {
    const Iron_Type **carried = NULL, **all = NULL;
    for (ptrdiff_t i = -1; i < arrlen(carried); i++) {
        const Iron_Type *in = i < 0 ? t : carried[i];
        for (int pass = 0; pass < 2; pass++) {
            if (pass && i < 0) break;
            Iron_TypeSeen seen;
            iron_seen_init(&seen);
            c->carried = pass == 0;
            objects_in(c, in, &seen, pass ? &all : &carried, 0);
            c->carried = false;
            iron_seen_free(&seen);
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        const char *called = iron_borrow_object_name(all[i]);
        bool had = *name && *called && strcmp(name, called) != 0;
        for (ptrdiff_t k = 0; !had && k < arrlen(*out); k++) had = same_type((*out)[k], all[i]);
        if (!had) arrput(*out, all[i]);
    }
    arrfree(carried);
    arrfree(all);
}

/* What is on the channels that globals lead to, of the type `name`. */
static void received_of_globals(Doing *d, const char *name, bool write) {
    Lent *c = d->c;
    const Iron_Type **objects = NULL;
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int g = 0; g < total; g++) {
        const Iron_Node *decl = c->program->decls[g];
        if (!is_global(decl)) continue;
        const Iron_ValDecl *vd = decl->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)decl : NULL;
        for (int b = 0; b < (vd && vd->binding_count ? vd->binding_count : 1); b++)
            objects_received(c, iron_borrow_global_type(decl, !vd ? ((const Iron_VarDecl *)decl)->name
                                                              : vd->binding_count ? vd->binding_names[b] : vd->name),
                             name, &objects);
    }
    d->text = "a channel";
    for (ptrdiff_t k = 0; k < arrlen(objects); k++)
        add_use(d, (Place){ .root = ROOT_SHARED, .id = shared_decl(objects[k]), .type = objects[k], .name = d->text, .open = true,
                            .renamed = true, .by_pointer = true, .by_handle = true, .fresh_in = c->fn },
                write, false);
    arrfree(objects);
}

static void taken_by_param(Doing *d, const Iron_Node *param) {
    const char *name = ((const Iron_Param *)param)->name;
    add_use(d, (Place){ .root = ROOT_CALLS, .id = param, .name = name ? name : "?", .takes = true }, true, false);
}

typedef struct { const Iron_Node *var; const Iron_Node ***values; } Given;

static bool given_visit(Iron_Visitor *v, Iron_Node *n) {
    Given *g = v->ctx;
    if (n->kind != IRON_NODE_ASSIGN) return true;
    const Iron_Node *to = ((const Iron_AssignStmt *)n)->target;
    const Iron_Symbol *sym = to && to->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)to)->resolved_sym : NULL;
    if (sym && sym->decl_node == g->var) arrput(*g->values, ((const Iron_AssignStmt *)n)->value);
    return true;
}

/* What the function value `f` may be: a lambda, a function or a parameter, and
 * for a local `var` each that it is given anywhere in the function (stb_ds). One
 * that nothing here shows is left out (#4022). `*by_var`: a `var` is on the way. */
static const Iron_Node **function_values(Lent *c, const Iron_Node *f, bool *by_var) {
    const Iron_Node **from = NULL, **out = NULL;
    *by_var = false;
    arrput(from, f);
    for (ptrdiff_t i = 0; i < arrlen(from); i++) {
        const Iron_Node *e = from[i], *held = iron_borrow_function_value(e);
        if (!held) held = iron_borrow_global_callee(c->summaries, e);
        if (held) {
            bool had = false;
            for (ptrdiff_t k = 0; !had && k < arrlen(out); k++) had = out[k] == held;
            if (had) continue;
            arrput(out, held);
            if (held->kind != IRON_NODE_PARAM || !((const Iron_Param *)held)->is_var) continue;
            /* (a `var` parameter is given others too) */
            ptrdiff_t first = arrlen(from);
            Given g = { held, &from };
            Iron_Visitor v = { &g, given_visit, NULL };
            iron_ast_walk((Iron_Node *)c->fn->decl, &v);
            *by_var |= arrlen(from) > first;
            continue;
        }
        const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d || is_global(d)) continue;
        if (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count && ((const Iron_ValDecl *)d)->init) {
            arrput(from, ((const Iron_ValDecl *)d)->init);
        } else if (d->kind == IRON_NODE_VAR_DECL) {
            bool had = false;
            for (ptrdiff_t k = 0; !had && k < i; k++)
                had = from[k] && from[k]->kind == IRON_NODE_IDENT && ((const Iron_Ident *)from[k])->resolved_sym == sym;
            if (had) continue;
            *by_var = true;
            if (((const Iron_VarDecl *)d)->init) arrput(from, ((const Iron_VarDecl *)d)->init);
            Given g = { d, &from };
            Iron_Visitor v = { &g, given_visit, NULL };
            iron_ast_walk((Iron_Node *)c->fn->decl, &v);
        }
    }
    arrfree(from);
    return out;
}

static void read_lambda(Lent *c, const Iron_Node *lambda, Use **out);
static bool leaves_no_task(Lent *c, Iron_Node *body);
static void use_globals(Doing *d, const Iron_BorrowSummary *s, const Iron_Node *decl);

static void taken_by_function(Doing *d, const Iron_Node *fn) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(d->c->summaries, fn);
    for (int k = 0; s && k < s->received_count; k++)
        if (s->received[k].slot < 0) received_of_globals(d, s->received[k].name, s->received[k].write);
}

/* What the function value `f` takes out of a channel. When it is a parameter
 * the caller knows (#4015), also of a `threadsafe func`: a channel is shared by
 * every thread. What a `val` names is read where the rest of the rule reads it. */
static void taken_by_value(Doing *d, const Iron_Node *f) {
    bool by_var = false;
    const Iron_Node **values = function_values(d->c, f, &by_var);
    for (ptrdiff_t i = 0; i < arrlen(values); i++) {
        ptrdiff_t from = arrlen(*d->out);
        if (values[i]->kind == IRON_NODE_PARAM) {
            taken_by_param(d, values[i]);
        } else if (by_var && values[i]->kind == IRON_NODE_LAMBDA && !iron_borrow_summary_of(d->c->summaries, values[i])) {
            Iron_Node *body = ((const Iron_LambdaExpr *)values[i])->body;
            /* It runs under the locks held at the call. (One that is run by
             * another is read once, whatever each call of it holds.) */
            const Iron_Symbol **held = arrlen(d->c->lambdas_read) ? NULL : locks_at(d->c, d->at, true);
            read_lambda(d->c, values[i], d->out);
            for (ptrdiff_t k = from; held && k < arrlen(*d->out) && leaves_no_task(d->c, body); k++) {
                const Iron_Symbol **both = NULL;
                for (ptrdiff_t l = 0; l < arrlen(held); l++) arrput(both, held[l]);
                for (ptrdiff_t l = 0; l < arrlen((*d->out)[k].locks); l++) arrput(both, (*d->out)[k].locks[l]);
                (*d->out)[k].locks = both;
                arrput(d->c->lock_lists, both);
            }
        } else if (by_var) {
            /* (What it uses, a `threadsafe func` too, is in no other list.) */
            use_globals(d, iron_borrow_summary_of(d->c->summaries, values[i]), values[i]);
            for (ptrdiff_t k = from; k < arrlen(*d->out); k++) (*d->out)[k].at.runs = true;
            taken_by_function(d, values[i]);
        }
    }
    arrfree(values);
}

static bool is_function(const Iron_Node *e) {
    const Iron_Type *t = e ? bare(type_of(e)) : NULL;
    return t && t->kind == IRON_TYPE_FUNC;
}

/* ... by the functions that the call runs, or gives to a callee that does. */
static void taken_by_values(Doing *d, const Iron_Node *n) {
    Lent *c = d->c;
    const Iron_Node *target = iron_borrow_call_target(c->summaries, n), *held = NULL;
    if (!target && n->kind == IRON_NODE_CALL && iron_borrow_value_call(c->summaries, n, &held))
        taken_by_value(d, ((const Iron_CallExpr *)n)->callee);
    Iron_Node **args = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->args
                     : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->args
                     : n->kind == IRON_NODE_CONSTRUCT ? ((const Iron_ConstructExpr *)n)->args : NULL;
    int argc = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->arg_count
             : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->arg_count
             : n->kind == IRON_NODE_CONSTRUCT ? ((const Iron_ConstructExpr *)n)->arg_count : 0;
    const Iron_BorrowSummary *s = target ? iron_borrow_summary_of(c->summaries, target) : NULL;
    int skip = target && target->kind == IRON_NODE_METHOD_DECL ? iron_method_recv_count((const Iron_MethodDecl *)target) : 0;
    for (int i = 0; i < argc; i++) {
        if (!is_function(args[i])) continue;
        int slot = s ? iron_borrow_summary_slot(s, target, skip + i) : -1;
        const Iron_BorrowParamSummary *ps = slot >= 0 ? iron_borrow_summary_param(s, slot) : NULL;
        if (!ps || ps->calls || s->declared || s->incomplete || iron_borrow_element_call(n)) taken_by_value(d, args[i]);
    }
}

/* What the call at `n` does to the objects it takes out of a channel it is
 * given, or out of a global one (#3898): whoever sent them may have put them
 * in a global too. */
static void received_uses(Lent *c, const Iron_Node *n, Use **out) {
    Iron_BorrowCallReceived *uses = NULL;
    iron_borrow_call_received(c->summaries, n, &uses);
    Doing d = { c, n, out, NULL };
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
        const Iron_BorrowCallReceived *u = &uses[i];
        if (!u->value) {
            received_of_globals(&d, u->name, u->write);
            continue;
        }
        const Iron_Type **objects = NULL;
        objects_received(c, type_of(u->value), u->name, &objects);
        const Iron_Ident *id = root_ident(u->value);
        /* `cur` is written while the task, which writes it as `ch.recv()`, .. */
        const Iron_Type *in = behind(type_of(u->value));
        d.text = !id ? "a channel" : id->name;
        if (id && u->value->kind == IRON_NODE_IDENT && iron_sync_type(in) && named(in, "Channel")) {
            char text[160];
            snprintf(text, sizeof(text), "%s.recv()", id->name);
            d.text = iron_arena_strdup(c->arena, text, strlen(text));
        }
        for (ptrdiff_t k = 0; k < arrlen(objects); k++)
            add_use(&d, (Place){ .root = ROOT_SHARED, .id = shared_decl(objects[k]), .type = objects[k], .name = d.text,
                                 .base = id ? id->resolved_sym : NULL, .from = id ? id->resolved_sym : NULL,
                                 .from_value = id ? NULL : u->value, .open = true, .renamed = true, .by_pointer = true,
                                 .by_handle = true, .fresh_in = c->fn },
                    u->write, false);
        arrfree(objects);
    }
    arrfree(uses);
    d.text = NULL;
    taken_by_values(&d, n);
}

/* The objects the global leads to (stb_ds). One that a stub names and does not
 * declare has the type the stub gives it (#3855). False when nothing says what
 * it holds: any object. */
static bool global_objects(Lent *c, const Iron_BorrowGlobal *g, Iron_SharedObject **objects) {
    hidden_on(c);
    if (g->decl) {
        iron_borrow_type_shared_objects(iron_borrow_global_type(g->decl, g->name), objects);
        return true;
    }
    const Iron_Type *t = NULL;
    for (int at = 0; (at = iron_borrow_stub_held(c->program, g->name, at, &t)) >= 0;) {
        if (!t) return false;
        iron_borrow_type_shared_objects(t, objects);
    }
    return !iron_borrow_stub_held_unsaid(c->program);
}

/* Does the summary of `decl` say all that is read through the globals it
 * names? One that was inferred from the whole body does, here or in a stub
 * that has the items. */
static bool reads_are_told(const Iron_BorrowSummary *s, const Iron_Node *decl) {
    if (s->incomplete || s->runs_any || s->runs_unknown || s->unfollowed_call || s->calls_field) return false;
    if (decl->span.filename && iron_borrow_is_library_stub(decl->span.filename))
        return iron_stub_borrow_version(decl->span.filename) >= IRON_STUB_READS_FORMAT;
    if (s->declared || iron_borrow_decl_is_foreign(decl)) return false;
    return decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->body != NULL
                                             : decl->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)decl)->body;
}

/* The global `g`, and what the handles it holds share: the callee may reach
 * the object by the global when the code beside it has it by another name
 * (#3856). */
static void use_changed_global(Doing *d, const Iron_BorrowGlobal *g, bool write, bool only_itself) {
    if (g->decl) add_use(d, (Place){ .root = ROOT_GLOBAL, .id = g->decl, .name = g->name, .open = true }, write, false);
    if (only_itself) return;
    Iron_SharedObject *objects = NULL;
    if (!global_objects(d->c, g, &objects))
        add_use(d, (Place){ .root = ROOT_OBJECTS, .name = g->name, .open = true, .renamed = true, .by_pointer = true },
                write, false);
    for (ptrdiff_t k = 0; k < arrlen(objects); k++)
        add_use(d, (Place){ .root = ROOT_SHARED, .id = objects[k].decl, .type = objects[k].table, .name = g->name, .open = true,
                            .global = g->decl, .by_global = true, .renamed = true, .by_pointer = true },
                write, false);
    arrfree(objects);
}

static void use_own_globals(Doing *d, const Iron_BorrowSummary *s, const Iron_Node *decl) {
    /* The summary says which objects are read through a global (#3852), and
     * a getter leaves them alone. */
    bool told = decl && reads_are_told(s, decl);
    for (int pass = 0; pass < 3; pass++) {
        const Iron_BorrowGlobal *g = pass == 0 ? s->written_globals : pass == 1 ? s->changed_globals
                                                                                : s->read_globals;
        int n = pass == 0 ? s->written_global_count : pass == 1 ? s->changed_global_count
                                                                : s->read_global_count;
        for (int i = 0; i < n; i++) {
            use_changed_global(d, &g[i], pass < 2, pass == 2 && g[i].decl && told);
        }
    }
    /* The object a global shares has other names. */
    for (int i = 0; i < s->through_global_count; i++) {
        const Iron_BorrowGlobal *g = &s->through_globals[i];
        for (int k = 0; g->decl && k < g->reads.count; k++)
            read_on(d, iron_borrow_global_type(g->decl, g->name), g->reads.list[k],
                    (Place){ .name = g->name, .global = *g->reads.list[k] ? NULL : g->decl, .by_global = true });
    }
    if (s->writes_globals) add_use(d, (Place){ .root = ROOT_ANY, .name = "a global" }, true, false);
    if (s->runs_any) add_use(d, (Place){ .root = ROOT_ANY, .name = "a function value", .by_value = true }, true, false);
}

/* What the summary `s` says of globals, and what the functions held by the
 * globals it reads do: whoever reads such a global may call them (#3673). */
static void use_globals(Doing *d, const Iron_BorrowSummary *s, const Iron_Node *decl) {
    struct { const Iron_BorrowSummary *s; const Iron_Node *decl; } *all = NULL, first = { s, decl };
    if (s) arrput(all, first);
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        use_own_globals(d, all[i].s, all[i].decl);
        for (int k = 0; k < all[i].s->read_global_count; k++) {
            const Iron_Node *code = iron_borrow_code_of_global(d->c->summaries, all[i].s->read_globals[k].decl);
            const Iron_BorrowSummary *held = code ? iron_borrow_summary_of(d->c->summaries, code) : NULL;
            bool had = !held;
            for (ptrdiff_t j = 0; !had && j < arrlen(all); j++) had = all[j].s == held;
            first.s = held;
            first.decl = code;
            if (!had) arrput(all, first);
        }
    }
    arrfree(all);
}

/* What running the function value `f` may do. The body of a lambda in view
 * is read by whoever walks the code that runs it. */
static void use_running(Doing *d, const Iron_Node *f) {
    const Iron_Node *held = iron_borrow_function_value(f);
    if (held && held->kind == IRON_NODE_LAMBDA) return;
    if (!held) held = iron_borrow_global_callee(d->c->summaries, f);
    if (held && held->kind == IRON_NODE_FUNC_DECL) {
        use_globals(d, iron_borrow_summary_of(d->c->summaries, held), held);
    } else if (held && held->kind == IRON_NODE_PARAM) {
        const char *name = ((const Iron_Param *)held)->name;
        add_use(d, (Place){ .root = ROOT_CALLS, .id = held, .name = name ? name : "?" }, true, false);
    } else {
        add_use(d, (Place){ .root = ROOT_ANY, .name = "a function value", .by_value = true }, true, false);
    }
}

/* ... which a `threadsafe func` was held to where it was made. */
static void use_function_value(Doing *d, const Iron_Node *f) {
    const Iron_Type *t = bare(type_of(f));
    if (!t || t->kind != IRON_TYPE_FUNC || !t->func.is_threadsafe) use_running(d, f);
}

static bool type_receiver(const Iron_Node *object) {
    const Iron_Symbol *sym = object && object->kind == IRON_NODE_IDENT
                                 ? ((const Iron_Ident *)object)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_TYPE;
}

/* Does the method, which the language has for a view, write its elements? */
static bool view_method_writes(const Iron_Type *t, const char *method) {
    t = bare(t);
    if (!t || t->kind != IRON_TYPE_VIEW) return false;
    const Iron_BorrowBuiltin *b = iron_borrow_builtin(IRON_BORROW_BUILTIN_VIEW, method);
    return b && strstr(b->summary, ">self") != NULL;
}

typedef struct {
    Lent             *c;
    const Iron_Node  *param;
    const Iron_Node **around;   /* stb_ds */
    int               closures, depth;
    bool              named, bad;
} ViewReads;

static bool view_param_only_read(Lent *c, const Iron_Node *decl, const Iron_Node *param, int depth);

static const Iron_Param *param_of_argument(const Iron_Node *d, int i) {
    if (d && d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *f = (const Iron_FuncDecl *)d;
        return i < f->param_count ? (const Iron_Param *)f->params[i] : NULL;
    }
    if (!d || d->kind != IRON_NODE_METHOD_DECL) return NULL;
    const Iron_MethodDecl *m = (const Iron_MethodDecl *)d;
    i += iron_method_recv_count(m);
    return i < m->param_count ? (const Iron_Param *)m->params[i] : NULL;
}

/* Is `d` the body the call runs, whatever runs it? A method called through
 * an interface may be that of any implementation, with a body in the
 * interface or without. */
static bool runs_that_body(const Iron_Node *call, const Iron_Node *d) {
    if (!d || call->kind != IRON_NODE_METHOD_CALL) return d != NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Type *t = behind(type_of(mc->object));
    return d->kind == IRON_NODE_METHOD_DECL && (type_receiver(mc->object) || (t && t->kind == IRON_TYPE_OBJECT));
}

/* Is the view at the top of `around` only read? An element that is a
 * number, a Bool or a String is, where nothing assigns it; `len()`,
 * `to_list()` and `as_view()` are; a slice of it, and what a function it is
 * given to hands back, are when they are; and a view that is returned is
 * followed by the caller. Any other use may be a write. */
static bool view_use_reads(const ViewReads *r) {
    ptrdiff_t i = arrlen(r->around) - 1;
    const Iron_Node *e = r->around[i];
    if (marked_var(e)) return false;
    for (;;) {
        const Iron_Node *p = i > 0 ? r->around[--i] : NULL;
        if (!p) return false;
        const Iron_Type *t = bare(type_of(e));
        if (!t || t->kind != IRON_TYPE_VIEW) return false;
        const Iron_Type *item = bare(t->view.elem);
        bool plain = item && (iron_type_is_numeric(item) || item->kind == IRON_TYPE_BOOL ||
                              item->kind == IRON_TYPE_STRING);
        if (p->kind == IRON_NODE_RETURN) return true;
        if (p->kind == IRON_NODE_FOR) return plain && ((const Iron_ForStmt *)p)->iterable == e;
        if (p->kind == IRON_NODE_INDEX) {
            if (!plain || marked_var(p) || ((const Iron_IndexExpr *)p)->object != e) return false;
            const Iron_Node *q = i > 0 ? r->around[i - 1] : NULL;
            return q && q->kind != IRON_NODE_UNARY &&
                   !(q->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)q)->target == p);
        }
        if (p->kind != IRON_NODE_CALL && p->kind != IRON_NODE_METHOD_CALL) return false;
        const Iron_Node *d = iron_borrow_call_target(r->c->summaries, p);
        const Iron_MethodCallExpr *mc = p->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)p : NULL;
        if (mc && mc->object == e) {
            if (d || !mc->method) return false;
            if (strcmp(mc->method, "len") == 0 || strcmp(mc->method, "to_list") == 0 ||
                strcmp(mc->method, "as_view") == 0)
                return true;
            if (strcmp(mc->method, "slice") != 0) return false;
        } else {
            if (!runs_that_body(p, d) ||
                (mc && type_receiver(mc->object) && !((const Iron_MethodDecl *)d)->is_static))
                return false;
            Iron_Node **args = mc ? mc->args : ((const Iron_CallExpr *)p)->args;
            int argc = mc ? mc->arg_count : ((const Iron_CallExpr *)p)->arg_count, k = 0;
            while (k < argc && args[k] != e) k++;
            const Iron_Param *pm = k < argc ? param_of_argument(d, k) : NULL;
            const Iron_Type *to = pm && pm->kind == IRON_NODE_PARAM ? bare(pm->resolved_type) : NULL;
            if (!to || to->kind != IRON_TYPE_VIEW || pm->is_var) return false;
            if (!to->view.is_mut) return true;
            if (!view_param_only_read(r->c, d, (const Iron_Node *)pm, r->depth + 1)) return false;
            const Iron_Type *back = bare(type_of(p));
            if (!back || back->kind != IRON_TYPE_VIEW) return true;
        }
        e = p;
    }
}

static bool view_reads_visit(Iron_Visitor *v, Iron_Node *n) {
    ViewReads *r = v->ctx;
    if (r->bad) return false;
    arrput(r->around, (const Iron_Node *)n);
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) r->closures++;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (sym && sym->decl_node == r->param) {
        r->named = true;
        r->bad = r->closures || !view_use_reads(r);
    }
    return !r->bad;
}

static void view_reads_post(Iron_Visitor *v, Iron_Node *n) {
    ViewReads *r = v->ctx;
    if (arrlen(r->around) && arrlast(r->around) == n) (void)arrpop(r->around);
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) r->closures--;
}

/* Does the body show that the function only reads through its `ViewMut`
 * parameter? A body that does not name it shows nothing: it may stand for
 * one that is written in C, or lies in a library. */
static bool view_param_only_read(Lent *c, const Iron_Node *decl, const Iron_Node *param, int depth) {
    if (!decl || depth > 4 || iron_borrow_decl_is_foreign(decl)) return false;
    if (decl->span.filename && iron_borrow_is_library_stub(decl->span.filename)) return false;
    if (((const Iron_Param *)param)->is_var) return false;
    const Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->body
                          : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->body : NULL;
    if (!body) return false;
    ViewReads r = { .c = c, .param = param, .depth = depth };
    Iron_Visitor v = { &r, view_reads_visit, view_reads_post };
    iron_ast_walk((Iron_Node *)body, &v);
    arrfree(r.around);
    return r.named && !r.bad;
}

/* Is argument `i` a view the call may write through? One given for a
 * `ViewMut` parameter is, unless the body of the callee shows that it only
 * reads; one read as a `View` is not. An operation of the language says so
 * in its signature. */
static bool view_lent(Lent *c, const Iron_Node *call, const Iron_Node *arg, int i, const Iron_Node *target,
                      const Iron_Param *pm, bool value) {
    const Iron_Type *t = bare(type_of(arg));
    if (!t || t->kind != IRON_TYPE_VIEW || !t->view.is_mut) return false;
    const Iron_Type *to = NULL;
    if (pm && pm->kind == IRON_NODE_PARAM) {
        to = bare(pm->resolved_type);
        if (runs_that_body(call, target) && view_param_only_read(c, target, (const Iron_Node *)pm, 0)) return false;
    } else if (value && call->kind == IRON_NODE_CALL) {
        const Iron_Type *f = bare(type_of(((const Iron_CallExpr *)call)->callee));
        if (f && f->kind == IRON_TYPE_FUNC && i < f->func.param_count) to = bare(f->func.param_types[i]);
    } else if (!value && !target) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        const Iron_IntrinsicInfo *info = call->kind == IRON_NODE_METHOD_CALL && mc->intrinsic
                                             ? iron_intrinsic_info((Iron_Intrinsic)mc->intrinsic) : NULL;
        return info && info->signature && strstr(info->signature, "ViewMut[") != NULL;
    }
    return !(to && to->kind == IRON_TYPE_VIEW && !to->view.is_mut);
}

static void use_call(Doing *d, const Iron_Node *n) {
    Lent *c = d->c;
    Iron_Node **args;
    int argc;
    const Iron_Node *target = iron_borrow_call_target(c->summaries, n);
    const Iron_BorrowSummary *s = target ? iron_borrow_summary_of(c->summaries, target) : NULL;
    int skip = target && target->kind == IRON_NODE_METHOD_DECL
                   ? iron_method_recv_count((const Iron_MethodDecl *)target) : 0;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        args = mc->args;
        argc = mc->arg_count;
        bool may_change = false;
        const Iron_Node *recv = iron_borrow_call_receiver(c->program, c->summaries, n, &may_change);
        const Iron_Node *place = iron_borrow_written_place(n);
        if (place) {
            use_value(d, place, true, false);
        } else if (!target && view_method_writes(type_of(mc->object), mc->method)) {
            use_value(d, mc->object, true, false);
        } else if (recv && may_change && !iron_sync_type(behind(type_of(recv)))) {
            use_value(d, recv, true, false);
        }
        if (recv && target) use_held(d, recv);
        if (type_receiver(mc->object) && recv && argc > 0 && recv == args[0]) {
            args++;
            argc--;
        }
    } else if (n->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)n)->args;
        argc = ((const Iron_CallExpr *)n)->arg_count;
    } else {
        args = ((const Iron_ConstructExpr *)n)->args;
        argc = ((const Iron_ConstructExpr *)n)->arg_count;
    }
    use_reads(d, n);
    const Iron_Node *held = NULL;
    bool value = !target && iron_borrow_value_call(c->summaries, n, &held);
    if (value && n->kind == IRON_NODE_CALL) use_function_value(d, ((const Iron_CallExpr *)n)->callee);
    else if (value) add_use(d, (Place){ .root = ROOT_ANY, .name = "a function value", .by_value = true }, true, false);
    /* (A method of an interface may be that of any type that has one.) */
    use_globals(d, s, n->kind == IRON_NODE_METHOD_CALL && target && target->kind == IRON_NODE_FUNC_DECL ? NULL : target);
    /* `s.add(k)` runs the `hash` and `equals` of the key (#3934). */
    const Iron_Node *keys[2];
    if (iron_borrow_key_methods(c->summaries, n, keys))
        for (int i = 0; i < 2; i++)
            if (keys[i]) use_globals(d, iron_borrow_summary_of(c->summaries, keys[i]), keys[i]);
    /* (a function value the code shows to be one function) */
    const Iron_Node *named = held && held->kind == IRON_NODE_FUNC_DECL && value ? held : target;
    Iron_Node **params = NULL;
    int count = 0;
    if (target && target->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)target)->params;
        count = ((const Iron_FuncDecl *)target)->param_count;
    } else if (target && target->kind == IRON_NODE_METHOD_DECL) {
        params = ((const Iron_MethodDecl *)target)->params;
        count = ((const Iron_MethodDecl *)target)->param_count;
    }
    for (int i = 0; i < argc; i++) {
        if (!args[i]) continue;
        const Iron_Param *pm = skip + i < count ? (const Iron_Param *)params[skip + i] : NULL;
        if (marked_var(args[i]) || (pm && pm->kind == IRON_NODE_PARAM && pm->is_var)) {
            Place *ps = NULL;
            places_of(c, args[i], 0, &ps);
            add_places(d, args[i], ps, true, false);
            continue;
        }
        if (view_lent(c, n, args[i], i, named, named == target ? pm : param_of_argument(named, i), value)) {
            ptrdiff_t first = arrlen(*d->out);
            use_value(d, args[i], true, false);
            for (ptrdiff_t k = first; k < arrlen(*d->out); k++) (*d->out)[k].lends = true;
            continue;
        }
        const Iron_Type *t = bare(type_of(args[i]));
        int slot = s ? iron_borrow_summary_slot(s, target, skip + i) : -1;
        use_held(d, args[i]);
        if (is_pointer(t)) use_value(d, args[i], false, false);
        else if (is_shared(t) && !iron_sync_type(behind(t)) &&
                 (value || (pm && !iron_borrow_param_only_read(c->summaries, target, (const Iron_Node *)pm))))
            use_value(d, args[i], true, false);
        else if (is_shared(t) && !iron_sync_type(behind(t))) use_value(d, args[i], false, false);
        else if (t && t->kind == IRON_TYPE_FUNC && (value || (slot >= 0 && iron_borrow_summary_param(s, slot)->calls)))
            use_function_value(d, args[i]);
        /* `xs.forEach(poke)`: the runtime runs it. */
        else if (t && t->kind == IRON_TYPE_FUNC && iron_borrow_element_call(n)) use_function_value(d, args[i]);
        /* `apply(poke)`, where `apply` gives it the handle of a global. */
        for (int g = 0; s && t && t->kind == IRON_TYPE_FUNC && g < s->handed_global_count; g++)
            if (s->handed_globals[g].decl && iron_borrow_global_given_to(&s->handed_globals[g], slot) &&
                iron_borrow_function_writes_given(c->summaries, args[i]))
                use_changed_global(d, &s->handed_globals[g], true, false);
    }
}

/* `h.weak()` and `w.shared()` make another handle and leave the object
 * alone. Every other method the language has for a list, a map or a set
 * reads what the handle shares, or changes it. */
static bool handle_method(Lent *c, const Iron_Node *call) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    return !iron_borrow_call_target(c->summaries, call) && mc->arg_count == 0 && mc->method &&
           (strcmp(mc->method, "weak") == 0 || strcmp(mc->method, "shared") == 0);
}

/* A name read: the whole place it stands at the head of. */
static void use_name(Doing *d, Iron_Node *id) {
    Lent *c = d->c;
    const Iron_Symbol *sym = ((const Iron_Ident *)id)->resolved_sym;
    if (!sym || sym->sym_kind == IRON_SYM_TYPE || sym->sym_kind == IRON_SYM_FUNCTION) return;
    const Iron_Node *top = id;
    const Iron_Node *p = parent_of(c, top);
    for (; p; top = p, p = parent_of(c, p)) {
        bool in = (p->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)p)->object == top) ||
                  (p->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)p)->object == top) ||
                  (iron_ast_get_lends(p) && ((const Iron_MethodCallExpr *)p)->object == top);
        if (!in) break;
    }
    /* An address taken is no use, a pointer copied no use of what it points
     * to: what is done with it is. */
    bool receiver = p && p->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)p)->object == top;
    if (is_pointer(type_of(top)) || is_shared(type_of(top))) {
        bool walked = p && p->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)p)->iterable == top;
        if ((walked || (receiver && !handle_method(c, p))) && !iron_sync_type(behind(type_of(top))))
            use_value(d, top, false, false);
        return;
    }
    if (p && p->kind == IRON_NODE_UNARY && is_pointer(type_of(p))) {
        const Iron_Node *q = parent_of(c, p);
        if (!q || (q->kind != IRON_NODE_CALL && q->kind != IRON_NODE_METHOD_CALL)) return;
    }
    if (p && p->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)p)->target == top) return;
    bool exact = false;
    if (receiver) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)p;
        if (iron_sync_type(behind(type_of(top)))) return;
        exact = mc->arg_count == 0 && mc->method && strcmp(mc->method, "len") == 0;
    }
    Place *ps = NULL;
    places_of(c, top, 0, &ps);
    add_places(d, top, ps, false, exact);
}

/* Which objects of a call: every one, those that locks of globals have, or the
 * others. */
typedef enum { OBJECTS_ALL, OBJECTS_LOCKED, OBJECTS_OPEN } WhichObjects;
static void shared_uses(Lent *c, const Iron_Node *n, WhichObjects which, Use **out);
static bool in_global_lock(Lent *c, const Place *p, const Iron_Node **lock, const char **name);
static bool from_lock_global(Lent *c, const Iron_Node *e, bool taken, const Iron_Node **lock, const char **name);
static bool lock_behind(Lent *c, const Iron_Node *e, bool taken, const Iron_Node **lock, const char **name);

/* What a `drop` or `copy` block that runs there does: to globals, to what
 * the value it runs on holds, and through the handles in it. */
static void run_uses(Lent *c, const Iron_Node *run, Use **out) {
    Doing d = { c, run, out, NULL };
    use_globals(&d, iron_borrow_summary_of(c->summaries, iron_borrow_run_block(run)), iron_borrow_run_block(run));
    use_held(&d, ((const Iron_MethodCallExpr *)run)->object);
    /* (What a lock or a channel holds ends with it, under no lock.) */
    c->ends = true;
    use_reads(&d, run);
    c->ends = false;
    shared_uses(c, run, OBJECTS_ALL, out);
}

/* The blocks that run at `n`, in the task written there when `in_task`. */
static void runs_uses(Lent *c, const Iron_Node *n, bool in_task, Use **out) {
    const Iron_BlockRun *runs = c->blocks ? iron_borrow_runs_of(n) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(runs); i++)
        if ((runs[i].when == IRON_RUN_TASK) == in_task) run_uses(c, runs[i].run, out);
}

/* A read through a handle that no binding names (use_name starts at one):
 * `pick().n`, `pick()[0]`, `pick().len()`, `for x in pick()`. */
static void use_nameless(Doing *d, const Iron_Node *n) {
    const Iron_Node *of = n->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)n)->object
                        : n->kind == IRON_NODE_INDEX        ? ((const Iron_IndexExpr *)n)->object
                        : n->kind == IRON_NODE_METHOD_CALL  ? ((const Iron_MethodCallExpr *)n)->object
                        : n->kind == IRON_NODE_FOR          ? ((const Iron_ForStmt *)n)->iterable : NULL;
    if (!nameless_handle(of) || iron_sync_type(behind(type_of(of)))) return;
    if (n->kind == IRON_NODE_METHOD_CALL && handle_method(d->c, n)) return;
    if (n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_FOR) {
        Doing read = { d->c, n->kind == IRON_NODE_FOR ? of : n, d->out, NULL };
        use_value(&read, of, false, false);
        return;
    }
    Place *ps = NULL;
    places_of(d->c, n, 0, &ps);
    add_places(d, n, ps, false, false);
}

static void uses_of(Lent *c, Iron_Node *n, Use **out) {
    if (iron_borrow_run_block(n)) {
        run_uses(c, n, out);
        return;
    }
    Doing d = { c, n, out, NULL };
    use_nameless(&d, n);
    switch ((int)n->kind) {
        case IRON_NODE_ASSIGN: {
            const Iron_Node *target = ((const Iron_AssignStmt *)n)->target;
            Place *ps = NULL;
            places_of(c, target, 0, &ps);
            add_places(&d, target, ps, true, false);
            break;
        }
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT:
            use_call(&d, n);
            break;
        case IRON_NODE_IDENT:
            use_name(&d, n);
            break;
        default:
            break;
    }
    /* The `drop` and `copy` blocks the compiler runs there. */
    if (!c->blocks) return;
    const Iron_Node **blocks = NULL;
    iron_borrow_blocks_at(n, c->block_reads, &blocks);
    iron_borrow_blocks_replaced(c->fn->decl, n, &blocks);
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) use_globals(&d, iron_borrow_summary_of(c->summaries, blocks[i]), blocks[i]);
    arrfree(blocks);
}

static const Iron_Node *argument(const Iron_Node *call, const Iron_Node *callee, const void *id, bool *element);

/* What the function that the call gives for the parameter `i` of `f` does to
 * such an object: `ap(g)`. */
static uint8_t given_lock_uses(Lent *c, const Iron_Node *call, const Iron_Node *f, int i) {
    const Iron_FuncDecl *fd = f->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)f : NULL;
    bool element = false;
    const Iron_Node *arg = fd && i < fd->param_count ? argument(call, f, fd->params[i], &element) : NULL;
    const Iron_Node *g = arg && !element ? iron_borrow_function_value(arg) : NULL;
    if (arg && !element && !g) g = iron_borrow_global_callee(c->summaries, arg);
    const Iron_BorrowSummary *s = g && g->kind == IRON_NODE_FUNC_DECL ? iron_borrow_summary_of(c->summaries, g) : NULL;
    if (!s || !reads_are_told(s, g) || (s->takes_held && !s->global_in_lock)) return IRON_BORROW_IN_LOCK_WRITES;
    for (int k = 0; k < s->param_count; k++)
        if (s->params[k].calls || s->params[k].in_lock) return IRON_BORROW_IN_LOCK_WRITES;
    return s->global_in_lock;
}

/* What the call may do to an object that a lock global has (#3972): 0 nothing,
 * else IRON_BORROW_IN_LOCK_*. Known where the summary of what it runs is, and
 * no function value may run something else. */
static uint8_t global_lock_uses(Lent *c, const Iron_Node *n) {
    const Iron_Node *f = iron_borrow_run_block(n);
    if (!f) f = iron_borrow_call_target(c->summaries, n);
    const Iron_BorrowSummary *s = f ? iron_borrow_summary_of(c->summaries, f) : NULL;
    if (!s || !reads_are_told(s, f) || iron_borrow_key_methods(c->summaries, n, (const Iron_Node *[2]){ NULL, NULL }))
        return IRON_BORROW_IN_LOCK_WRITES;
    uint8_t uses = s->global_in_lock;
    for (int i = 0; i < s->param_count; i++) {
        if (s->params[i].calls) uses |= given_lock_uses(c, n, f, i);
        uses |= s->params[i].in_lock & (IRON_BORROW_IN_LOCK_READS | IRON_BORROW_IN_LOCK_WRITES);   /* (`use(GL)`) */
    }
    if (n->kind == IRON_NODE_METHOD_CALL && f->kind == IRON_NODE_FUNC_DECL) return IRON_BORROW_IN_LOCK_WRITES;   /* (an interface's) */
    return uses || !s->takes_held ? uses : IRON_BORROW_IN_LOCK_WRITES;
}

/* The objects a call may write through the handles that what it is given
 * holds, at any depth, as the rule for `shared` handles counts them. */
static void shared_uses(Lent *c, const Iron_Node *n, WhichObjects which, Use **out) {
    Iron_SharedObject *objects = NULL;
    hidden_on(c);
    iron_borrow_call_shared_writes(c->program, c->fn, c->summaries, c->arena, n, &objects);
    Doing d = { c, n, out, NULL };
    for (ptrdiff_t i = 0; i < arrlen(objects); i++) {
        const Iron_Ident *id = root_ident(objects[i].from);
        /* `use(GL)`: the lock is the global's. */
        if (objects[i].under && objects[i].from && !objects[i].lock)
            (void)from_lock_global(c, objects[i].from, true, &objects[i].lock, &objects[i].lock_name);
        if (which != OBJECTS_ALL && !objects[i].lock != (which == OBJECTS_OPEN)) continue;
        uint8_t in_lock = objects[i].lock ? global_lock_uses(c, n) : 0;
        if (objects[i].lock && !in_lock) continue;
        d.text = objects[i].lock ? objects[i].lock_name : c->task && id ? id->name : NULL;
        add_use(&d, (Place){ .root = ROOT_SHARED, .id = objects[i].decl, .type = objects[i].table,
                                 .name = "a `shared` object", .open = true, .unnamed = true, .renamed = true,
                                 .by_pointer = true, .by_handle = true, .from = id ? id->resolved_sym : NULL,
                                 .from_value = id ? NULL : objects[i].from, .fresh_in = c->fn,
                                 .lock = objects[i].lock, .lock_name = objects[i].lock_name, .under = objects[i].under },
                !objects[i].lock || (in_lock & IRON_BORROW_IN_LOCK_WRITES), false);
    }
    arrfree(objects);
}

static void left_uses(Lent *c, const Iron_Node *n, Use **out, Use **got);

typedef struct {
    Lent             *c;
    Use             **out;
    const Iron_Node **lambdas;   /* stb_ds: the bodies read */
    const Iron_Node  *root;
    Use             **shared;    /* what the calls write through the handles they are given, or NULL */
    Use             **received;  /* what they do to the objects they take out of a channel, or NULL */
} BodyUses;

static bool inside(Iron_Span in, Iron_Span out) {
    if (in.line < out.line || (in.line == out.line && in.col < out.col)) return false;
    return in.end_line < out.end_line || (in.end_line == out.end_line && in.end_col <= out.end_col);
}

/* The uses from `first` on of what a lock of a global has, by the code itself:
 * `GL.lock().get().v = 1`. As a callee's they go to `*locked` (#3972). */
static void locked_in_place(Lent *c, Use *uses, ptrdiff_t first, Use **locked) {
    for (ptrdiff_t i = first; i < arrlen(uses); i++)
        if (in_global_lock(c, &uses[i].at, &uses[i].at.lock, &uses[i].at.lock_name) && locked) arrput(*locked, uses[i]);
}

static bool body_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    BodyUses *b = v->ctx;
    ptrdiff_t first = b->received ? arrlen(*b->out) : 0;
    uses_of(b->c, n, b->out);
    if (b->received) locked_in_place(b->c, *b->out, first, b->received);
    bool call = n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT;
    if (b->shared && call && !iron_borrow_call_leaves_shared(b->c->summaries, n)) shared_uses(b->c, n, OBJECTS_OPEN, b->shared);
    if (b->received && call) received_uses(b->c, n, b->received);
    if (b->received && call) shared_uses(b->c, n, OBJECTS_LOCKED, b->received);
    if (b->received && b->shared && call) left_uses(b->c, n, b->shared, b->received);
    const Iron_BlockRun *runs = b->received && b->c->blocks ? iron_borrow_runs_of(n) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) {
        received_uses(b->c, runs[i].run, b->received);
        shared_uses(b->c, runs[i].run, OBJECTS_LOCKED, b->received);
        if (b->shared) left_uses(b->c, runs[i].run, b->shared, b->received);
    }
    runs_uses(b->c, n, false, b->out);
    if (n->kind == IRON_NODE_SPAWN) runs_uses(b->c, n, true, b->out);
    /* The body of a lambda the code names and does not hold. */
    const Iron_Node *f = n->kind == IRON_NODE_IDENT ? iron_borrow_bound_lambda(n) : NULL;
    if (f && !inside(f->span, b->root->span)) {
        for (ptrdiff_t i = 0; i < arrlen(b->lambdas); i++)
            if (b->lambdas[i] == f) return true;
        arrput(b->lambdas, f);
        iron_ast_walk(((const Iron_LambdaExpr *)f)->body, v);
    }
    return true;
}

static void body_uses(Lent *c, Iron_Node *root, Use **out, Use **shared, Use **received) {
    BodyUses b = { c, out, NULL, root, shared, received };
    Iron_Visitor v = { &b, body_uses_visit, NULL };
    iron_ast_walk(root, &v);
    arrfree(b.lambdas);
}

/* ── Two places ──────────────────────────────────────────────────────────── */

static void written_of(Lent *c, const Iron_BorrowGlobal *g, int n) {
    for (int k = 0; k < n; k++) {
        if (!g[k].decl) continue;
        hmput(c->written, g[k].decl, 1);
        bool had = false;
        for (ptrdiff_t i = 0; !had && i < arrlen(c->written_names); i++)
            had = c->written_names[i].decl == g[k].decl && strcmp(c->written_names[i].name, g[k].name) == 0;
        if (!had) arrput(c->written_names, g[k]);
    }
}

static void build_written(Lent *c) {
    if (c->written_built) return;
    c->written_built = true;
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, c->program->decls[i]);
        if (!s) continue;
        written_of(c, s->written_globals, s->written_global_count);
        written_of(c, s->changed_globals, s->changed_global_count);
    }
    int codes = 0;
    const Iron_Node *const *code = iron_borrow_global_codes(c->summaries, &codes);
    for (int i = 0; i < codes; i++) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, code[i]);
        if (!s) continue;
        written_of(c, s->written_globals, s->written_global_count);
        written_of(c, s->changed_globals, s->changed_global_count);
    }
}

static bool global_written(Lent *c, const Iron_Node *g) {
    build_written(c);
    return hmgeti(c->written, g) >= 0;
}

static bool global_written_as(Lent *c, const Iron_BorrowGlobal *g) {
    build_written(c);
    for (ptrdiff_t i = 0; i < arrlen(c->written_names); i++)
        if (c->written_names[i].decl == g->decl && strcmp(c->written_names[i].name, g->name) == 0) return true;
    return false;
}

typedef struct {
    Lent             *c;
    const Iron_Node **parents;   /* stb_ds */
} Copies;

/* Every use of a global's name but one that reaches into what it holds may
 * give its handle another name: `g.f`, a `for` over it, and `g.m()` of a method of the
 * object, written or built in, which has no handle to it. */
static bool copies_visit(Iron_Visitor *v, Iron_Node *n) {
    Copies *k = v->ctx;
    const Iron_Node *parent = arrlen(k->parents) ? arrlast(k->parents) : NULL;
    arrput(k->parents, (const Iron_Node *)n);
    if (n->kind != IRON_NODE_IDENT) return true;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    if (!sym || !is_global(sym->decl_node)) return true;
    if (parent && parent->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)parent)->object == n)
        return true;
    if (parent && parent->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)parent)->object == n) {
        const Iron_Node *target = iron_borrow_call_target(k->c->summaries, parent);
        if (target && target->kind == IRON_NODE_METHOD_DECL) return true;
        if (iron_loan_rc_table_call(parent, n)) return true;
    }
    if (parent && parent->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)parent)->iterable == n) return true;
    hmput(k->c->copied, iron_borrow_global_key(sym->decl_node, sym->name), 1);
    return true;
}

static void copies_post(Iron_Visitor *v, Iron_Node *n) {
    Copies *k = v->ctx;
    if (arrlen(k->parents) && arrlast(k->parents) == n) (void)arrpop(k->parents);
}

/* What the global `name` is declared with. */
static const Iron_Node *global_init(const Iron_ValDecl *vd, const char *name) {
    if (vd->binding_count == 0) return vd->init;
    const Iron_ArrayLit *parts = (const Iron_ArrayLit *)vd->init;
    if (!parts || parts->kind != IRON_NODE_ARRAY_LIT || parts->element_count != vd->binding_count) return NULL;
    for (int i = 0; name && i < vd->binding_count; i++)
        if (vd->binding_names[i] && strcmp(vd->binding_names[i], name) == 0) return parts->elements[i];
    return NULL;
}

static bool fields_lead_to_handle(Lent *c, const Iron_ObjectDecl *od, bool functions, const void ***seen,
                                  int depth);

/* May a value of this type lead to a handle: hold one, or a pointer to
 * something that does? What is not known counts, and so does a function
 * value unless `functions` says that its captures were asked about. */
static bool leads_to_handle(Lent *c, const Iron_Type *t, bool functions, const void ***seen, int depth) {
    t = bare(t);
    if (!t || depth > 64) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_BOOL: case IRON_TYPE_STRING: case IRON_TYPE_VOID: return false;
        case IRON_TYPE_FUNC:  return !functions;
        case IRON_TYPE_PTR:   return leads_to_handle(c, t->ptr.pointee, functions, seen, depth + 1);
        case IRON_TYPE_VIEW:  return leads_to_handle(c, t->view.elem, functions, seen, depth + 1);
        case IRON_TYPE_ARRAY: return leads_to_handle(c, t->array.elem, functions, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (leads_to_handle(c, t->tuple.elem_types[i], functions, seen, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            for (int v = 0; ed && t->enu.variant_payload_types && v < ed->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    if (leads_to_handle(c, t->enu.variant_payload_types[v][k], functions, seen, depth + 1))
                        return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return true;
            if (t->object.elem && leads_to_handle(c, t->object.elem, functions, seen, depth + 1)) return true;
            if (t->object.elem2 && leads_to_handle(c, t->object.elem2, functions, seen, depth + 1)) return true;
            if (iron_sync_type(t) || named(t, "Map") || named(t, "Set")) return false;
            return fields_lead_to_handle(c, od, functions, seen, depth);
        }
        case IRON_TYPE_INTERFACE: {
            if (!t->interface.decl || !t->interface.decl->name) return true;
            if (!c->methods) c->methods = iron_method_index_new(c->program->decls, c->program->decl_count);
            int count = 0;
            Iron_ObjectDecl **impls = iron_method_index_implementors(c->methods, t->interface.decl->name, &count);
            for (int i = 0; i < count; i++)
                if (impls[i] && fields_lead_to_handle(c, impls[i], functions, seen, depth)) return true;
            return false;
        }
        default: return !iron_type_is_numeric(t);
    }
}

static bool fields_lead_to_handle(Lent *c, const Iron_ObjectDecl *od, bool functions, const void ***seen,
                                  int depth) {
    for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
        if ((*seen)[i] == (const void *)od) return false;   /* (asked further out) */
    arrput(*seen, (const void *)od);
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
        if (f && leads_to_handle(c, ft, functions, seen, depth + 1)) return true;
    }
    return false;
}

/* Is the object of the global of `p` one that its declaration makes, and
 * the only one the global reaches? `val g = shared T(..)`, where nothing in
 * a `T` leads to a handle. */
static bool makes_its_object(Lent *c, const Place *p, bool functions) {
    const Iron_ValDecl *vd = (const Iron_ValDecl *)p->global;
    if (!vd || vd->kind != IRON_NODE_VAL_DECL) return false;
    if (vd->span.filename && iron_borrow_is_library_stub(vd->span.filename)) return false;
    const Iron_Node *init = global_init(vd, p->name);
    const Iron_Type *t = iron_borrow_global_type(p->global, p->name);
    if (!init || init->kind != IRON_NODE_RC || !is_shared(t)) return false;
    Iron_SharedObject *inner = NULL;
    hidden_on(c);
    iron_borrow_type_shared_objects(behind(t), &inner);
    const void **seen = NULL;
    bool holds = arrlen(inner) > 0 || leads_to_handle(c, behind(t), functions, &seen, 0);
    arrfree(seen);
    arrfree(inner);
    return !holds;
}

/* Is the global of `p` the only handle to its object? A `val` that makes
 * it and whose handle nothing copies. A `pub` one may be copied by a
 * program that uses the library. */
static bool sole_handle(Lent *c, const Place *p) {
    if (!makes_its_object(c, p, true) || ((const Iron_ValDecl *)p->global)->is_pub) return false;
    if (!c->copied_built) {
        c->copied_built = true;
        Copies k = { c, NULL };
        int total = c->program->decl_count + c->program->prelude_decl_count;
        for (int i = 0; i < total; i++) {
            Iron_Visitor v = { &k, copies_visit, copies_post };
            if (c->program->decls[i]) iron_ast_walk(c->program->decls[i], &v);
        }
        arrfree(k.parents);
    }
    return hmgeti(c->copied, global_of(p)) < 0;
}

/* `b` is a handle that was followed, and not to the global `a` is of:
 * another object when nothing copies that global, or when each of the two
 * was declared with an object it makes. */
static bool other_object(Lent *c, const Place *a, const Place *b) {
    if (!a->global || !b->by_handle || b->unnamed || global_of(b) == global_of(a)) return false;
    return (b->fresh && makes_its_object(c, a, false)) || sole_handle(c, a);
}

/* Two globals, each declared with an object it makes: two objects, under
 * whatever names. */
static bool two_made(Lent *c, const Place *a, const Place *b) {
    return a->global && b->global && global_of(a) != global_of(b) && makes_its_object(c, a, false) &&
           makes_its_object(c, b, false);
}

/* ── What a lock global keeps to itself ──────────────────────────────────── */

/* `val GL = Mutex(shared T(..))`: the object is the lock's own when every
 * expression that has the lock, a guard of it or a handle out of it is read
 * here and puts none of them anywhere (#3972). The names they get, a local or
 * a parameter of a function in view, are followed. */
typedef enum { KEEP_LOCK, KEEP_GUARD, KEEP_HANDLE } KeepKind;
typedef struct { const Iron_Node *decl; const char *name; KeepKind kind; } KeepName;
typedef struct {
    Lent             *c;
    KeepName         *names;     /* stb_ds */
    const Iron_Node **parents;   /* stb_ds */
    const Iron_ObjectDecl *in;   /* the lock is the field `field` of every such object, or NULL */
    const char       *field;
    bool              kept;
} Keep;

#define KEEP_NAMES_MAX 32

static void keep_name(Keep *k, const Iron_Node *decl, const char *name, KeepKind kind) {
    for (ptrdiff_t i = 0; i < arrlen(k->names); i++) {
        if (k->names[i].decl != decl || strcmp(k->names[i].name, name) != 0) continue;
        if (k->names[i].kind != kind) k->kept = false;
        return;
    }
    if (arrlen(k->names) >= KEEP_NAMES_MAX) k->kept = false;
    else arrput(k->names, ((KeepName){ decl, name, kind }));
}

/* `shared T(..)`, where nothing in a `T` leads to a handle. */
static bool new_plain_object(Lent *c, const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_RC || !is_shared(type_of(e))) return false;
    Iron_SharedObject *inner = NULL;
    const void **seen = NULL;
    hidden_on(c);
    iron_borrow_type_shared_objects(behind(type_of(e)), &inner);
    bool plain = arrlen(inner) == 0 && !leads_to_handle(c, behind(type_of(e)), false, &seen, 0);
    arrfree(seen);
    arrfree(inner);
    return plain;
}

/* The expression at the end of `parents` is a lock, a guard or a handle. */
static void keep_use(Keep *k, KeepKind kind) {
    ptrdiff_t at = arrlen(k->parents) - 1;
    for (;; at--) {
        const Iron_Node *e = k->parents[at], *p = at > 0 ? k->parents[at - 1] : NULL;
        if (!p) break;
        if (p->kind == IRON_NODE_BLOCK) return;
        if (p->kind == IRON_NODE_VAL_DECL) {
            const Iron_ValDecl *d = (const Iron_ValDecl *)p;
            if (d->is_global || d->binding_count || !d->name) break;
            keep_name(k, p, d->name, kind);
            return;
        }
        if (p->kind == IRON_NODE_FIELD_ACCESS) {
            if (kind == KEEP_HANDLE && strcmp(((const Iron_FieldAccess *)p)->field, "value") != 0) return;
            break;
        }
        const Iron_MethodCallExpr *mc = p->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)p : NULL;
        const Iron_Node *target = mc || p->kind == IRON_NODE_CALL ? iron_borrow_call_target(k->c->summaries, p) : NULL;
        if (mc && mc->object == e) {
            if (kind == KEEP_HANDLE) {
                if (iron_loan_rc_table_call(p, e) ||
                    (target && target->kind == IRON_NODE_METHOD_DECL && !iron_borrow_decl_is_foreign(target)))
                    return;
                break;
            }
            if (mc->arg_count == 1 && strcmp(mc->method, "set") == 0) {
                if (new_plain_object(k->c, mc->args[0])) return;
                break;
            }
            if (mc->arg_count) break;
            if (strcmp(mc->method, "get") == 0) kind = KEEP_HANDLE;
            else if (kind == KEEP_LOCK && (strcmp(mc->method, "lock") == 0 || strcmp(mc->method, "read") == 0 ||
                                           strcmp(mc->method, "write") == 0))
                kind = KEEP_GUARD;
            else break;
            continue;
        }
        /* An argument: one more name, where the body is in view. */
        if (p->kind != IRON_NODE_CALL || !target || target->kind != IRON_NODE_FUNC_DECL ||
            iron_borrow_decl_is_foreign(target))
            break;
        const Iron_CallExpr *ce = (const Iron_CallExpr *)p;
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)target;
        int i = 0;
        while (i < ce->arg_count && ce->args[i] != e) i++;
        const Iron_Param *pm = i < ce->arg_count && i < fd->param_count ? (const Iron_Param *)fd->params[i] : NULL;
        if (!fd->body || !pm || pm->kind != IRON_NODE_PARAM || pm->is_var || !pm->name || !pm->resolved_type ||
            bare(pm->resolved_type)->kind == IRON_TYPE_GENERIC_PARAM)
            break;
        keep_name(k, (const Iron_Node *)pm, pm->name, kind);
        return;
    }
    k->kept = false;
}

static const Iron_Node *lock_content(const Iron_Node *e);

/* `x.m`, where a lock may be the field `m` of the type asked about. */
static void keep_field(Keep *k, const Iron_FieldAccess *fa) {
    if (!fa->field || strcmp(fa->field, k->field) != 0 || type_receiver(fa->object)) return;
    const Iron_Type *t = behind(type_of(fa->object));
    if (t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl != k->in) return;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) {
        k->kept = false;   /* (through an interface) */
        return;
    }
    ptrdiff_t at = arrlen(k->parents) - 2;
    const Iron_Node *p = at >= 0 ? k->parents[at] : NULL;
    const Iron_AssignStmt *as = p && p->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)p : NULL;
    if (as && as->target == (const Iron_Node *)fa) k->kept &= new_plain_object(k->c, lock_content(as->value));
    else keep_use(k, KEEP_LOCK);
}

static bool keep_visit(Iron_Visitor *v, Iron_Node *n) {
    Keep *k = v->ctx;
    if (!k->kept) return false;
    arrput(k->parents, (const Iron_Node *)n);
    if (k->in && n->kind == IRON_NODE_FIELD_ACCESS) keep_field(k, (const Iron_FieldAccess *)n);
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (!sym || !sym->name) return true;
    for (ptrdiff_t i = 0; i < arrlen(k->names); i++)
        if (k->names[i].decl == sym->decl_node && strcmp(k->names[i].name, sym->name) == 0) {
            keep_use(k, k->names[i].kind);
            break;
        }
    return true;
}

static void keep_post(Iron_Visitor *v, Iron_Node *n) {
    Keep *k = v->ctx;
    if (arrlen(k->parents) && arrlast(k->parents) == n) (void)arrpop(k->parents);
}

/* What the lock global is made around: `Mutex(e)`, `shared RWLock(e)`. */
static const Iron_Node *lock_content(const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_RC) e = ((const Iron_RcExpr *)e)->inner;
    if (e && e->kind == IRON_NODE_CONSTRUCT && ((const Iron_ConstructExpr *)e)->desugared)
        e = ((const Iron_ConstructExpr *)e)->desugared;
    if (e && e->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)e)->desugared) e = ((const Iron_CallExpr *)e)->desugared;
    const Iron_Type *t = type_of(e);
    if (!e || (!named(t, "Mutex") && !named(t, "RWLock"))) return NULL;
    if (e->kind == IRON_NODE_CONSTRUCT)
        return ((const Iron_ConstructExpr *)e)->arg_count == 1 ? ((const Iron_ConstructExpr *)e)->args[0] : NULL;
    if (e->kind == IRON_NODE_CALL)
        return type_receiver(((const Iron_CallExpr *)e)->callee) && ((const Iron_CallExpr *)e)->arg_count == 1
                   ? ((const Iron_CallExpr *)e)->args[0] : NULL;
    if (e->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    return type_receiver(mc->object) && strcmp(mc->method, "new") == 0 && mc->arg_count == 1 ? mc->args[0] : NULL;
}

/* The field of the object type that has a lock, when it is the one way from an
 * object to a handle, and only an `init` makes such objects: all that is ever
 * put in the field is then an assignment of it. */
static const char *lock_field(Lent *c, const Iron_ObjectDecl *od) {
    if (!od || od->is_pub || od->generic_param_count || iron_borrow_decl_is_foreign((const Iron_Node *)od)) return NULL;
    const char *found = NULL;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *t = f ? behind(f->resolved_type) : NULL;
        if (!t || !f->name) return NULL;
        if ((named(t, "Mutex") || named(t, "RWLock")) && !found) {
            found = f->name;
            continue;
        }
        const void **seen = NULL;
        bool leads = is_shared(f->resolved_type) || leads_to_handle(c, f->resolved_type, true, &seen, 0);
        arrfree(seen);
        if (leads) return NULL;
        Iron_SharedObject *inner = NULL;
        iron_borrow_type_shared_objects(f->resolved_type, &inner);
        leads = arrlen(inner) > 0;
        arrfree(inner);
        if (leads) return NULL;
    }
    bool init = false;
    for (int i = 0; found && !init && i < c->program->decl_count; i++) {
        const Iron_Node *d = c->program->decls[i];
        const Iron_MethodDecl *md = d && d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
        init = md && md->is_init && md->owner_sym && md->owner_sym->decl_node == (const Iron_Node *)od;
    }
    return init ? found : NULL;
}

static bool lock_keeps(Lent *c, const Iron_Node *lock, const char *name) {
    const Iron_ValDecl *vd = (const Iron_ValDecl *)lock;
    const Iron_VarDecl *var = lock->kind == IRON_NODE_VAR_DECL ? (const Iron_VarDecl *)lock : NULL;
    if ((!var && lock->kind != IRON_NODE_VAL_DECL) || iron_borrow_decl_is_foreign(lock)) return false;
    if (var ? var->is_pub : vd->is_pub) return false;
    const Iron_Node *key = iron_borrow_global_key(lock, name);
    ptrdiff_t at = hmgeti(c->keeping, key);
    if (at >= 0) return c->keeping[at].value == 1;
    Keep k = { .c = c, .kept = new_plain_object(c, lock_content(var ? var->init : global_init(vd, name))) };
    if (k.kept) {
        keep_name(&k, lock, name, KEEP_LOCK);
    } else {
        /* `val S = shared Slot()`, whose `init` makes the lock. */
        const Iron_Type *t = behind(iron_borrow_global_type(lock, name));
        hidden_on(c);
        k.in = t && t->kind == IRON_TYPE_OBJECT && !iron_sync_type(t) ? t->object.decl : NULL;
        k.field = lock_field(c, k.in);
        k.kept = k.field != NULL;
    }
    int total = c->program->decl_count + c->program->prelude_decl_count;
    ptrdiff_t had = k.field ? -1 : 0;
    while (k.kept && had < arrlen(k.names)) {
        had = arrlen(k.names);
        for (int i = 0; k.kept && i < total; i++) {
            const Iron_Node *d = c->program->decls[i];
            if (!d) continue;
            Iron_Visitor v = { &k, keep_visit, keep_post };
            arrsetlen(k.parents, 0);
            iron_ast_walk((Iron_Node *)d, &v);
        }
    }
    arrfree(k.names);
    arrfree(k.parents);
    hmput(c->keeping, key, k.kept ? 1 : 2);
    return k.kept;
}

/* `a` came out of a lock global, and `b` is an object that another global leads
 * to. Two objects when nothing copies the handle of that global, or when the
 * lock keeps what it has to itself. */
static bool lock_apart(Lent *c, const Place *a, const Place *b) {
    if (!a->lock) return false;
    if (b->lock && iron_borrow_global_key(a->lock, a->lock_name) == iron_borrow_global_key(b->lock, b->lock_name))
        return true;   /* (one lock, which orders them) */
    return (b->global && !b->lock && sole_handle(c, b)) || lock_keeps(c, a->lock, a->lock_name);
}

typedef struct { const Iron_Node *decl; bool found; } Assigned;

static bool assigned_visit(Iron_Visitor *v, Iron_Node *n) {
    Assigned *k = v->ctx;
    const Iron_Node *to = n->kind == IRON_NODE_ASSIGN ? ((const Iron_AssignStmt *)n)->target : NULL;
    const Iron_Symbol *sym = to && to->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)to)->resolved_sym : NULL;
    k->found |= sym && sym->decl_node == k->decl;
    if (n->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
        to = ((const Iron_UnaryExpr *)n)->operand;
        sym = to && to->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)to)->resolved_sym : NULL;
        k->found |= sym && sym->decl_node == k->decl;
    }
    return !k->found;
}

/* The value the local always has, or has a part of. */
static const Iron_Node *only_value(Lent *c, const Iron_Symbol *sym) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d) return NULL;
    if (d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->binding_count ? NULL : ((const Iron_ValDecl *)d)->init;
    if (d->kind == IRON_NODE_FOR) return ((const Iron_ForStmt *)d)->iterable;
    if (d->kind == IRON_NODE_PATTERN) return matched_by(c, d);
    if (d->kind != IRON_NODE_VAR_DECL) return NULL;
    Assigned k = { d, false };
    Iron_Visitor v = { &k, assigned_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    return k.found ? NULL : ((const Iron_VarDecl *)d)->init;
}

/* Is the object one that the code takes out of a lock of a global: `GL.lock().get()`,
 * a part of that, or a local that is given it? */
static bool in_global_lock(Lent *c, const Place *p, const Iron_Node **lock, const char **name) {
    if (p->root != ROOT_SHARED || p->by_global || p->global || (!p->from && !p->from_value)) return false;
    return from_lock_global(c, p->from ? only_value(c, p->from) : p->from_value, false, lock, name);
}

/* Is the object one that comes out of a lock that the function has, whoever
 * made it? */
static bool in_some_lock(Lent *c, const Place *p) {
    const Iron_Node *lock = NULL;
    const char *name = NULL;
    if (p->root != ROOT_SHARED || p->by_global || p->global || p->lock) return false;
    if (p->under) return true;
    return (p->from || p->from_value) &&
           lock_behind(c, p->from ? only_value(c, p->from) : p->from_value, false, &lock, &name) && !lock;
}

/* `taken`: the value is one that a lock of `e` has. */
static bool from_lock_global(Lent *c, const Iron_Node *e, bool taken, const Iron_Node **lock, const char **name) {
    const Iron_Node *of = NULL;
    const char *called = NULL;
    if (!lock_behind(c, e, taken, &of, &called) || !of) return false;
    *lock = of;
    *name = called;
    return true;
}

/* Does the value come out of a lock (`taken`: it does)? Out of which global's, when
 * it is one's. */
static bool lock_behind(Lent *c, const Iron_Node *e, bool taken, const Iron_Node **lock, const char **name) {
    for (int step = 0; e && step < 64; step++) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            e = ((const Iron_FieldAccess *)e)->object;
        } else if (e->kind == IRON_NODE_INDEX) {
            e = ((const Iron_IndexExpr *)e)->object;
        } else if (e->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            const Iron_Type *t = behind(type_of(mc->object));
            if (iron_sync_type(t) && named(t, "Channel")) return false;
            bool sync = iron_sync_type(t);
            if (sync ? mc->arg_count > 0 : !iron_ast_get_lends(e) && iron_borrow_call_target(c->summaries, e) != NULL) return taken;
            taken |= sync;
            e = mc->object;
        } else if (e->kind == IRON_NODE_IDENT) {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            if (!sym || !sym->decl_node) return taken;
            if (is_global(sym->decl_node)) {
                *lock = sym->decl_node;
                *name = sym->name;
                return taken;
            }
            e = only_value(c, sym);
        } else {
            return taken;
        }
    }
    return taken;
}

/* May the two handles share one object? A handle to an interface value may
 * share an object of any type that implements it (#3685). */
static bool one_object(Lent *c, const Place *a, const Place *b) {
    const Iron_Node *x = a->id, *y = b->id;
    if (x && y && x != y && (x->kind == IRON_NODE_INTERFACE_DECL || y->kind == IRON_NODE_INTERFACE_DECL)) {
        hidden_on(c);
        return iron_borrow_objects_meet(x, y);
    }
    return a->type && b->type ? same_type(a->type, b->type) : a->id == b->id;
}

static void value_globals(Lent *c, const Iron_BorrowGlobal *g, int n, bool write) {
    for (int k = 0; k < n; k++) {
        bool had = false;
        for (ptrdiff_t i = 0; !had && i < arrlen(c->by_values); i++) {
            struct ValueGlobal *v = &c->by_values[i];
            had = v->g.decl == g[k].decl && strcmp(v->g.name, g[k].name) == 0;
            if (had && write) v->write = true;
        }
        if (!had) arrput(c->by_values, ((struct ValueGlobal){ g[k], write }));
    }
}

static void value_summary(Lent *c, const Iron_Node *d) {
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    if (!s) return;
    value_globals(c, s->written_globals, s->written_global_count, true);
    value_globals(c, s->changed_globals, s->changed_global_count, true);
    value_globals(c, s->read_globals, s->read_global_count, false);
}

typedef struct {
    Lent            *c;
    const Iron_Node *callee;    /* the name the call being read calls */
    int              lambdas;
} Values;

static bool values_visit(Iron_Visitor *v, Iron_Node *n) {
    Values *x = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) x->lambdas++;
    if (n->kind == IRON_NODE_CALL) x->callee = ((const Iron_CallExpr *)n)->callee;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION && n != x->callee) value_summary(x->c, sym->decl_node);
        /* (What a lambda does with a global it names is not told apart: it
         * may write one that something writes.) */
        if (sym && x->lambdas && is_global(sym->decl_node)) {
            Iron_BorrowGlobal g = { .decl = sym->decl_node, .name = sym->name };
            value_globals(x->c, &g, 1, global_written_as(x->c, &g));
        }
    }
    if (x->lambdas && (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT)) {
        const Iron_Node *target = iron_borrow_call_target(x->c->summaries, n);
        value_summary(x->c, target);
        const Iron_Node *keys[2];
        if (iron_borrow_key_methods(x->c->summaries, n, keys))
            for (int i = 0; i < 2; i++) value_summary(x->c, keys[i]);
        /* `get().v = 1`, where `get` hands out the handle of a global. */
        const Iron_BorrowSummary *s = target ? iron_borrow_summary_of(x->c->summaries, target) : NULL;
        for (int i = 0; s && i < s->handed_global_count; i++) value_globals(x->c, &s->handed_globals[i], 1, true);
    }
    const Iron_BlockRun *runs = x->lambdas && x->c->blocks ? iron_borrow_runs_of(n) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) value_summary(x->c, iron_borrow_run_block(runs[i].run));
    return true;
}

static void values_post(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA) ((Values *)v->ctx)->lambdas--;
}

/* The functions and the lambdas the program uses as values: all that a
 * function value may hold, but for those of a library, any of whose
 * functions may be one. */
static void build_values(Lent *c) {
    if (c->by_values_built) return;
    c->by_values_built = true;
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = c->program->decls[i];
        if (!d) continue;
        if (d->span.filename && iron_borrow_is_library_stub(d->span.filename)) value_summary(c, d);
        if (c->blocks) iron_borrow_runs_read(c->summaries, d);
        Values x = { .c = c };
        Iron_Visitor v = { &x, values_visit, values_post };
        iron_ast_walk(d, &v);
    }
}

/* The object of `p` is new, held by a local, and no global leads to it, or
 * none does before the task that is asked about is over. An object behind a
 * field, in a list, or with no name (`from`) is asked about with all that the
 * binding it is reached from leads to. */
static bool stays_local(Lent *c, const Place *p) {
    if (!p->fresh_in) return false;
    bool here = c->spawn && p->fresh_in == c->fn;
    for (int reach = 0; reach < 2; reach++) {
        const Iron_Symbol *sym = reach ? p->from : p->local;
        const void *object = reach ? p->id : NULL;
        const Iron_Node *value = reach && !sym ? p->from_value : NULL;
        if (!value && (!sym || !sym->decl_node)) continue;
        ptrdiff_t at = 0;
        while (at < arrlen(c->staying) && (c->staying[at].sym != sym || c->staying[at].value != value || c->staying[at].object != object ||
                                           c->staying[at].reach != (reach == 1)))
            at++;
        if (at == arrlen(c->staying)) {
            const Iron_Node *spawn = here ? c->spawn : NULL;
            Iron_Node **window = here ? c->window : NULL;
            bool stays = reach ? iron_borrow_reach_stays(p->fresh_in, c->program, c->summaries, c->arena, sym, value, object,
                                                         spawn, window)
                               : iron_borrow_object_stays(p->fresh_in, c->program, c->summaries, c->arena, sym, spawn,
                                                          window);
            arrput(c->staying, ((struct Staying){ sym, value, object, reach == 1, stays }));
        }
        if (c->staying[at].stays) return true;
    }
    return false;
}

/* May the object of `p` be one that the global leads to? */
static bool global_leads_to(Lent *c, const Iron_BorrowGlobal *g, const Place *p) {
    Iron_SharedObject *objects = NULL;
    bool met = !global_objects(c, g, &objects);
    for (ptrdiff_t k = 0; !met && k < arrlen(objects); k++) {
        Place at = { .root = ROOT_SHARED, .id = objects[k].decl, .type = objects[k].table, .name = g->name, .open = true,
                     .global = g->decl, .by_global = true, .renamed = true, .by_pointer = true };
        met = one_object(c, &at, p) && !other_object(c, &at, p) && !other_object(c, p, &at) && !lock_apart(c, p, &at);
    }
    arrfree(objects);
    return met;
}

/* May the function `any` that nothing shows write the object `p`, or read
 * it when `other` writes it? Such a function reaches it through a global:
 * one that a function used as a value touches, or, for one that writes some
 * global the stub does not name, one that the program writes. */
static bool object_written(Lent *c, const Place *any, const Place *p, bool other) {
    bool met = false;
    if (any->by_value) {
        build_values(c);
        for (ptrdiff_t i = 0; !met && i < arrlen(c->by_values); i++)
            met = (c->by_values[i].write || other) && global_leads_to(c, &c->by_values[i].g, p);
        return met && !stays_local(c, p);
    }
    build_written(c);
    for (ptrdiff_t i = 0; !met && i < arrlen(c->written_names); i++) met = global_leads_to(c, &c->written_names[i], p);
    return met && !stays_local(c, p);
}

static bool one_root(Lent *c, const Place *a, const Place *b, bool b_write, bool a_write) {
    if (a->root == ROOT_LOST || b->root == ROOT_LOST) return true;
    if (a->root == ROOT_OBJECTS || b->root == ROOT_OBJECTS) {
        const Place *p = a->root == ROOT_OBJECTS ? b : a;
        return p->root == ROOT_OBJECTS || p->root == ROOT_ANY || (p->root == ROOT_SHARED && !stays_local(c, p));
    }
    if (a->root == ROOT_ANY && b->root == ROOT_ANY) return true;
    if (a->root == ROOT_ANY)
        return b->root == ROOT_SHARED ? object_written(c, a, b, b_write) : b->root == ROOT_GLOBAL && global_written(c, b->id);
    if (b->root == ROOT_ANY) return one_root(c, b, a, a_write, b_write);
    if (a->root != b->root) return false;
    if (a->root == ROOT_SHARED)
        return one_object(c, a, b) && !(a->by_global && stays_local(c, b)) && !(b->by_global && stays_local(c, a)) &&
               !(a->fresh && b->fresh && a->fresh != b->fresh) && !other_object(c, a, b) && !other_object(c, b, a) &&
               !two_made(c, a, b) && !lock_apart(c, a, b) && !lock_apart(c, b, a);
    if (a->root == ROOT_GLOBAL && a->id == b->id) return strcmp(a->name, b->name) == 0;
    return a->root != ROOT_CALLS && a->id == b->id;
}

static bool steps_apart(const Step *a, const Step *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == STEP_FIELD) return strcmp(a->field, b->field) != 0;
    return a->kind == STEP_ITEM && a->lit && b->lit && a->index != b->index;
}

/* May the two uses touch one place, on two threads, unordered, with one of
 * them a write? */
static bool uses_meet(Lent *c, const Use *a, const Use *b) {
    if (!a->write && !b->write) return false;
    if (!one_root(c, &a->at, &b->at, b->write, a->write)) return false;
    int n = a->at.n < b->at.n ? a->at.n : b->at.n;
    for (int k = 0; k < n; k++)
        if (steps_apart(&a->at.step[k], &b->at.step[k])) return false;
    /* `xs.len()` reads the list and none of its elements. */
    if (a->exact && !a->at.open && b->at.n > a->at.n) return false;
    if (b->exact && !b->at.open && a->at.n > b->at.n) return false;
    for (ptrdiff_t i = 0; i < arrlen(a->locks); i++)
        for (ptrdiff_t k = 0; k < arrlen(b->locks); k++)
            if (a->locks[i] == b->locks[k]) return false;
    return true;
}

/* Both sides use the binding itself, or handles: the rest of the rule
 * compares them (borrow_threads.c). */
static bool same_binding(const Use *a, const Use *b) {
    if (a->at.by_handle && b->at.by_handle) return true;
    if (a->at.renamed || b->at.renamed) return false;
    if (a->at.root == ROOT_ANY || b->at.root == ROOT_ANY)
        return a->at.root != ROOT_SHARED && b->at.root != ROOT_SHARED;
    return a->at.root == b->at.root && (a->at.root == ROOT_SHARED || a->at.id == b->at.id);
}

/* ── Pairs of a function ─────────────────────────────────────────────────── */

static int param_index(const Iron_Node *owner, const void *id) {
    Iron_Node **params = NULL;
    int count = 0;
    if (!owner) return -1;
    if (owner == id) return 0;   /* the receiver of a method that does not declare it */
    if (owner->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)owner)->params;
        count = ((const Iron_FuncDecl *)owner)->param_count;
    } else if (owner->kind == IRON_NODE_METHOD_DECL) {
        params = ((const Iron_MethodDecl *)owner)->params;
        count = ((const Iron_MethodDecl *)owner)->param_count;
    } else if (owner->kind == IRON_NODE_LAMBDA) {
        params = ((const Iron_LambdaExpr *)owner)->params;
        count = ((const Iron_LambdaExpr *)owner)->param_count;
    }
    for (int i = 0; i < count; i++)
        if ((const void *)params[i] == id) return i;
    return -1;
}

static bool given_by_caller(const Iron_Node *owner, const Place *p) {
    return (p->root == ROOT_PARAM || p->root == ROOT_CALLS) && param_index(owner, p->id) >= 0;
}

/* Can the caller say what the place is? */
static bool caller_knows(const Iron_Node *owner, const Place *p) {
    if (p->root != ROOT_LOCAL) return true;
    /* a local of the function around a lambda, never one of its own */
    const Iron_Node *d = ((const Iron_Symbol *)p->id)->decl_node;
    return owner->kind == IRON_NODE_LAMBDA && d && !inside(d->span, owner->span);
}

#define PAIRS_EXACT 32

/* True when `owner` gains the pair. Past PAIRS_EXACT pairs only the roots
 * are kept, so a function that calls itself with a longer place each time
 * has a finite number of them. */
static bool add_pair(Lent *c, const Iron_Node *owner, const Pair *given) {
    ptrdiff_t at = hmgeti(c->pairs, owner);
    Pair *list = at >= 0 ? c->pairs[at].value : NULL;
    Pair p = *given;
    if (arrlen(list) >= PAIRS_EXACT) {
        p.task.at.n = p.code.at.n = 0;
        p.task.at.open = p.code.at.open = true;
        p.task.exact = p.code.exact = false;
    }
    for (ptrdiff_t i = 0; i < arrlen(list); i++)
        if (list[i].task.write == p.task.write && list[i].code.write == p.code.write &&
            list[i].task.exact == p.task.exact && list[i].code.exact == p.code.exact &&
            same_place(&list[i].task.at, &p.task.at) && same_place(&list[i].code.at, &p.code.at))
            return false;
    arrput(list, p);
    hmput(c->pairs, owner, list);
    c->pair_count++;
    return true;
}

/* A pair that is one value here is `*met`; one that its callers may make so
 * is kept for them. True when `owner` gained it. */
static bool place_pair(Lent *c, const Iron_Node *owner, const Pair *p, bool *met) {
    if (!p->task.write && !p->code.write) return false;
    if (same_binding(&p->task, &p->code)) return false;
    if (uses_meet(c, &p->task, &p->code)) {
        *met = true;
        return false;
    }
    if (!owner || (!given_by_caller(owner, &p->task.at) && !given_by_caller(owner, &p->code.at))) return false;
    if (!caller_knows(owner, &p->task.at) || !caller_knows(owner, &p->code.at)) return false;
    /* One parameter in two parts is in two parts for every caller. */
    if (p->task.at.root == p->code.at.root && p->task.at.id == p->code.at.id && p->task.at.root == ROOT_PARAM)
        return false;
    for (ptrdiff_t i = 0; i < arrlen(p->task.locks); i++)
        for (ptrdiff_t k = 0; k < arrlen(p->code.locks); k++)
            if (p->task.locks[i] == p->code.locks[k]) return false;
    return add_pair(c, owner, p);
}

/* ── Reports ─────────────────────────────────────────────────────────────── */

static const char *keep(Lent *c, const char *text) { return iron_arena_strdup(c->arena, text, strlen(text)); }

static bool reported_in(const Lent *c, Iron_Span at) {
    const Iron_BorrowFunc *fn = c->fn;
    return iron_borrow_violation_at(fn, IRON_ERR_BORROW_NOT_SENDABLE, at) ||
           iron_borrow_violation_at(fn, IRON_ERR_BORROW_GLOBAL_RACE, at) ||
           iron_borrow_violation_at(fn, IRON_ERR_BORROW_STRUCTURAL, at);
}

static bool diagnosed_in(const Lent *c, Iron_Span at) {
    for (int i = 0; i < c->diags->count; i++) {
        const Iron_Diagnostic *d = &c->diags->items[i];
        if (d->level == IRON_DIAG_ERROR && d->span.filename && at.filename &&
            strcmp(d->span.filename, at.filename) == 0 && inside(d->span, at))
            return true;
    }
    return false;
}

static const char LENT_HELP[] =
    "use it after the `await`, give the task a copy, or share it as a `Mutex` or an atomic";

static const char LENT_VIEW_HELP[] =
    "make the call after the `await`, or give the task a copy; a function that takes a `View` only reads";

static void report_here(Lent *c, const Iron_Node *spawn, const Pair *p) {
    if (hmgeti(c->reported, spawn) >= 0 || reported_in(c, p->code.span) || reported_in(c, p->task.span)) return;
    hmput(c->reported, spawn, 1);
    char msg[480], label[200], other[200];
    if (p->code.write) {
        snprintf(msg, sizeof(msg), "`%s` is written while task `%s`, which %s it as `%s`, may be running",
                 p->code.text, p->task_name, p->task.write ? "writes" : "reads", p->task.text);
        snprintf(label, sizeof(label), "written here");
    } else {
        snprintf(msg, sizeof(msg), "`%s` is read while task `%s`, which writes it as `%s`, may be running",
                 p->code.text, p->task_name, p->task.text);
        snprintf(label, sizeof(label), "read here");
    }
    snprintf(other, sizeof(other), "%s by the task here, as `%s`", p->task.write ? "written" : "read",
             p->task.text);
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, p->code.span,
                                  keep(c, msg), keep(c, label), p->task.span, keep(c, other),
                                  p->code.lends ? LENT_VIEW_HELP : LENT_HELP);
}

static void report_call(Lent *c, const Iron_Node *call, const Pair *callee, const Pair *here) {
    if (hmgeti(c->reported, call) >= 0 || reported_in(c, call->span) || diagnosed_in(c, call->span)) return;
    hmput(c->reported, call, 1);
    char msg[640], other[240];
    snprintf(msg, sizeof(msg),
             "`%s` and `%s` are one value in this call (`%s`): %s%s%s of `%s` %s the one while the code "
             "beside it %s the other",
             callee->task.text, callee->code.text, here->task.at.name ? here->task.at.name : "?",
             callee->task_name ? "task `" : "a task", callee->task_name ? callee->task_name : "",
             callee->task_name ? "`" : "", callee->origin, callee->task.write ? "writes" : "reads",
             callee->code.write ? "writes" : "reads");
    snprintf(other, sizeof(other), "`%s` is %s here while the task may run", callee->code.text,
             callee->code.write ? "written" : "read");
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, call->span,
                                  keep(c, msg), "given under two names here", callee->code.span,
                                  keep(c, other),
                                  "give the call a copy (`x.copy()`), or make the other use after the `await`");
}

/* ── The tasks of a function ─────────────────────────────────────────────── */

/* Does the task have the place, or a copy made when it started? */
static bool task_has(const Iron_SpawnStmt *sp, const Place *p) {
    if (p->by_pointer) return true;
    for (int i = 0; p->base && i < sp->capture_count; i++) {
        const Iron_CaptureEntry *cap = &sp->captures[i];
        if (cap->sym != p->base) continue;
        if (cap->is_mutable) return true;
        /* (a receiver that may be written is the caller's own object) */
        if (p->root == ROOT_PARAM && ((const Iron_Node *)p->id)->kind == IRON_NODE_METHOD_DECL) return true;
        return !own_copy(cap->type, false);
    }
    return true;
}

/* Does a global of the program lead to an object by a handle, or may one of a
 * library? */
static bool globals_lead_to_objects(Lent *c) {
    if (c->lead_built) return c->lead;
    c->lead_built = true;
    hidden_on(c);
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; !c->lead && i < total; i++) {
        const Iron_Node *d = c->program->decls[i];
        if (!d) continue;
        if (d->span.filename && iron_borrow_is_library_stub(d->span.filename)) c->lead = true;
        if (!is_global(d)) continue;
        const Iron_ValDecl *vd = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
        for (int b = 0; !c->lead && b < (vd && vd->binding_count ? vd->binding_count : 1); b++) {
            const char *name = !vd ? ((const Iron_VarDecl *)d)->name : vd->binding_count ? vd->binding_names[b] : vd->name;
            Iron_SharedObject *objects = NULL;
            iron_borrow_type_shared_objects(iron_borrow_global_type(d, name), &objects);
            c->lead = arrlen(objects) > 0;
            arrfree(objects);
        }
    }
    return c->lead;
}

/* May the local hold an object of a global, by any statement of the function:
 * what it is declared with, assigned, given to keep, or passed to a function
 * that hands one out (`val h = g`, `h = pick()`, `l.push(g.f)`, `load(h)`)? A
 * local that has something of another is one more name of it, both ways: what is
 * put in `b` is in `b2` after `val b2 = b`. */
typedef struct {
    Lent             *c;
    const Iron_Node **asked;   /* stb_ds: the declarations of the locals to follow, each once */
    const Iron_Node  *decl;
    bool              found;
    /* A call that hands none of its arguments on makes no name of another. */
    bool              handed;
    /* What is looked for: a global's object, one out of a channel (#3968), or
     * nothing, to have every name in `asked`. */
    enum { ASK_GLOBAL, ASK_RECEIVED, ASK_NAMES } what;
    bool              kept;      /* an object is not looked for in the channel it came out of */
    bool              itself;    /* one that is asked about is a global, which is no answer */
} FromGlobal;

static bool gives_global(const Iron_BorrowSummary *s) { return s && (s->handed_global_count > 0 || s->global_sends); }

/* (A number read out of it is a copy.) */
static bool is_plain_value(const Iron_Node *n) {
    return ((n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_MATCH_EXPR) || n->kind == IRON_NODE_ENUM_CONSTRUCT) && type_of(n) &&
           iron_borrow_type_inert(type_of(n));
}

static void also_ask(FromGlobal *g, const Iron_Node *decl) {
    for (ptrdiff_t i = 0; i < arrlen(g->asked); i++)
        if (g->asked[i] == decl) return;
    arrput(g->asked, decl);
}

/* May the call give out an object that it takes out of a channel? `*hands`: also
 * one that it is given. */
static bool takes_out(Lent *c, const Iron_Node *n, bool *hands) {
    *hands = false;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Type *t = behind(type_of(mc->object));
        if (iron_sync_type(t) && named(t, "Channel")) return mc->method && iron_channel_receives(mc->method);
    }
    const Iron_Node *f = iron_borrow_call_target(c->summaries, n);
    const Iron_BorrowSummary *s = f ? iron_borrow_summary_of(c->summaries, f) : NULL;
    if (!s || s->declared || s->incomplete || s->runs_any || s->runs_unknown) {
        *hands = true;
        return f || iron_borrow_value_call(c->summaries, n, &(const Iron_Node *){ NULL });
    }
    bool takes = s->global_receives != 0;
    for (int i = 0; i < s->param_count; i++) {
        takes |= s->params[i].receives != 0;
        *hands |= s->params[i].hands || s->params[i].calls;
    }
    return takes;
}

static bool mention_visit(Iron_Visitor *v, Iron_Node *n) {
    FromGlobal *g = v->ctx;
    if (g->found || is_plain_value(n)) return false;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node *f = iron_borrow_call_target(g->c->summaries, n);
        bool hands = false;
        if (g->what == ASK_GLOBAL) g->found = f && gives_global(iron_borrow_summary_of(g->c->summaries, f));
        else if (g->what == ASK_RECEIVED) g->found = takes_out(g->c, n, &hands);
        else if (g->kept && takes_out(g->c, n, &hands) && !hands) return false;
    }
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (!sym || !sym->decl_node || sym->sym_kind == IRON_SYM_TYPE) return true;
    if (sym->sym_kind == IRON_SYM_FUNCTION)
        g->found |= g->what == ASK_GLOBAL && gives_global(iron_borrow_summary_of(g->c->summaries, sym->decl_node));
    else if (is_global(sym->decl_node)) g->found |= g->what == ASK_GLOBAL && !(g->itself && sym->decl_node == g->decl);
    else also_ask(g, sym->decl_node);
    return true;
}

static void mention(FromGlobal *g, const Iron_Node *e) {
    Iron_Visitor v = { g, mention_visit, NULL };
    if (e && !g->found) iron_ast_walk((Iron_Node *)e, &v);
}

typedef struct { const Iron_Node *decl; bool found; } NamesDecl;

static bool names_decl_visit(Iron_Visitor *v, Iron_Node *n) {
    NamesDecl *k = v->ctx;
    if (k->found || is_plain_value(n)) return false;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    k->found = sym && sym->decl_node == k->decl;
    return true;
}

/* Does the value `e` have something of the local? */
static bool has_of(const Iron_Node *e, const Iron_Node *decl) {
    NamesDecl k = { decl, false };
    Iron_Visitor v = { &k, names_decl_visit, NULL };
    if (e) iron_ast_walk((Iron_Node *)e, &v);
    return k.found;
}

/* `into` is given `value`. */
static void given_value(FromGlobal *g, const Iron_Node *into, const Iron_Node *value) {
    if (!into || !value || is_global(into)) return;
    if (into == g->decl) mention(g, value);
    else if (has_of(value, g->decl)) also_ask(g, into);
}

/* Does the function keep what it is given out of its result, out of its other
 * arguments and out of every channel? */
static bool hands_nothing(const Iron_BorrowSummary *s, const Iron_Node *f) {
    if (!s || s->declared || s->incomplete || s->runs_any || s->runs_unknown || s->unfollowed_call || s->calls_field ||
        iron_borrow_decl_is_foreign(f) || gives_global(s) || s->global_receives)
        return false;
    for (int i = 0; i < s->param_count; i++) {
        const Iron_BorrowParamSummary *p = &s->params[i];
        if (p->hands || p->receives || p->hands_channel || p->sends || p->calls) return false;
    }
    return true;
}

static bool from_global_visit(Iron_Visitor *v, Iron_Node *n) {
    FromGlobal *g = v->ctx;
    if (g->found) return false;
    if (n->kind == IRON_NODE_VAL_DECL) given_value(g, n, ((const Iron_ValDecl *)n)->init);
    if (n->kind == IRON_NODE_VAR_DECL) given_value(g, n, ((const Iron_VarDecl *)n)->init);
    if (n->kind == IRON_NODE_FOR) {
        const Iron_Node *in = ((const Iron_ForStmt *)n)->iterable;
        const Iron_Type *t = in ? behind(type_of(in)) : NULL;
        bool channel = iron_sync_type(t) && named(t, "Channel");   /* `for a in ch` */
        if (channel && n == g->decl && g->what == ASK_RECEIVED) g->found = true;
        else if (!channel || n != g->decl || !g->kept) given_value(g, n, in);
    }
    if (n->kind == IRON_NODE_PATTERN) given_value(g, n, matched_by(g->c, n));
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_Ident *to = root_ident(((const Iron_AssignStmt *)n)->target);
        given_value(g, to && to->resolved_sym ? to->resolved_sym->decl_node : NULL, ((const Iron_AssignStmt *)n)->value);
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CONSTRUCT) return true;
    Iron_Node **args = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->args
                     : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->args
                                                        : ((const Iron_ConstructExpr *)n)->args;
    int argc = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->arg_count
             : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->arg_count
                                                : ((const Iron_ConstructExpr *)n)->arg_count;
    const Iron_Node *object = n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->object : NULL;
    /* (A lambda has what it names, and its parameters what the call gives it.) */
    bool given = object && has_of(object, g->decl);
    for (int i = 0; !given && i < argc; i++) {
        given = args[i] && has_of(args[i], g->decl);
        const Iron_LambdaExpr *le = args[i] && args[i]->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)args[i] : NULL;
        for (int p = 0; le && p < le->param_count; p++) given |= le->params[p] == g->decl;
    }
    if (!given) return true;
    const Iron_Node *f = iron_borrow_call_target(g->c->summaries, n);
    if (g->handed && f && hands_nothing(iron_borrow_summary_of(g->c->summaries, f), f)) return true;
    bool hands = false;
    if (g->what == ASK_GLOBAL) g->found |= f && gives_global(iron_borrow_summary_of(g->c->summaries, f));
    /* (`load(h, ch)`; `ch.recv()` puts nothing in `ch`) */
    if (g->what == ASK_RECEIVED) g->found |= f && takes_out(g->c, n, &hands);
    if (object) mention(g, object);
    for (int i = 0; i < argc; i++) mention(g, args[i]);
    return true;
}

enum { LOCALS_MAX = 256 };

/* Reads what the locals of `g->asked` are given, until a global is found. */
static bool follow_given(FromGlobal *g) {
    for (ptrdiff_t i = 0; !g->found && i < arrlen(g->asked) && i < LOCALS_MAX; i++) {
        g->decl = g->asked[i];
        Iron_Visitor v = { g, from_global_visit, NULL };
        iron_ast_walk((Iron_Node *)g->c->fn->decl, &v);
    }
    return g->found || arrlen(g->asked) > LOCALS_MAX;
}

static bool given_by_global(Lent *c, const Iron_Symbol *sym, const Iron_Node *value) {
    FromGlobal g = { .c = c };
    if (sym && sym->decl_node) arrput(g.asked, sym->decl_node);
    else if (value) mention(&g, value);
    bool found = follow_given(&g);
    arrfree(g.asked);
    return found;
}

/* Is `u` a use of a global's object, by the names in the code or by a callee?
 * (A local that has an object of its own by its declaration does not, nor one
 * of which every use shows that.) */
static bool uses_global(Lent *c, const Use *u) {
    if (u->at.root == ROOT_SHARED && !u->at.by_global && !u->at.of_global && !u->at.global)
        return !u->at.fresh && (u->at.from || u->at.from_value) && given_by_global(c, u->at.from, u->at.from_value) &&
               !stays_local(c, &u->at);
    return u->at.by_global || u->at.of_global || u->at.global || u->at.root == ROOT_OBJECTS || u->at.root == ROOT_ANY;
}

/* May the object that one side takes out of a channel be the one that the
 * other uses as a global's? Not when it is the function's own, whose every use
 * is in view. (The locks of the two were not compared: a callee's are not
 * known.) */
static bool received_meets(Lent *c, const Use *received, const Use *other) {
    if (received->at.lock) {
        Use by = *other;
        if (!by.at.lock) (void)in_global_lock(c, &by.at, &by.at.lock, &by.at.lock_name);
        return uses_meet(c, received, &by) && (by.at.lock || uses_global(c, &by));
    }
    return uses_meet(c, received, other) && uses_global(c, other) &&
           !(other->at.root == ROOT_SHARED && stays_local(c, &received->at));
}

typedef struct {
    Lent       *c;
    Iron_Node **around;    /* stb_ds: the function, the lambdas and the tasks around the node */
} Tasks;

static const char *owner_name(Lent *c, const Iron_Node *owner) {
    if (owner->kind == IRON_NODE_LAMBDA) return "a lambda";
    return c->fn->name ? c->fn->name : "?";
}

/* ── Objects out of a channel: tasks, turns and calls (#3968) ───────────────
 *
 * Such an object is compared with a use of a global's object (received_meets),
 * and with one of an object that the function has from its caller, who alone
 * knows whether the channel carries it (`Meet`, placed at the calls as a `Pair`
 * is). The two may stand in a task and beside it, in two turns of a parallel
 * `for`, or in a task that a callee left running (`Left`) and beside its
 * call. */

typedef struct { Lent *c; int lambdas; bool found; } LambdaTakes;

static bool lambda_takes_visit(Iron_Visitor *v, Iron_Node *n) {
    LambdaTakes *k = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) k->lambdas++;
    bool hands = false;
    if (k->lambdas && (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL)) k->found |= takes_out(k->c, n, &hands);
    const Iron_Type *t = k->lambdas && n->kind == IRON_NODE_FOR ? behind(type_of(((const Iron_ForStmt *)n)->iterable)) : NULL;
    k->found |= t && iron_sync_type(t) && named(t, "Channel");
    return !k->found;
}

static void lambda_takes_post(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA) ((LambdaTakes *)v->ctx)->lambdas--;
}

/* Does a function or a lambda of the program take an object out of a channel
 * that it did not make, or out of a lock of a global? One of a library may. */
static bool some_receives(Lent *c) {
    if (c->takes_built) return c->takes;
    c->takes_built = true;
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; !c->takes && i < total; i++) {
        const Iron_Node *d = c->program->decls[i];
        const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
        c->takes = (s && (s->received_count || s->global_receives || s->global_in_lock || s->handle_lock)) ||
                   (d && d->span.filename && iron_borrow_is_library_stub(d->span.filename));
        for (int k = 0; s && !c->takes && k < s->param_count; k++) c->takes = s->params[k].receives != 0 || s->params[k].in_lock != 0;
    }
    LambdaTakes k = { .c = c };
    Iron_Visitor v = { &k, lambda_takes_visit, lambda_takes_post };
    for (int u = 0; !c->takes && u < c->result->count; u++) {
        const Iron_BorrowFunc *fn = &c->result->funcs[u];
        if (fn->stamp == IRON_BORROW_STAMP_FOREIGN || fn->library) continue;
        iron_ast_walk((Iron_Node *)fn->decl, &v);
        c->takes = k.found;
    }
    return c->takes;
}

/* The function being read, or the lambda around `owner` in it, that declares
 * the parameter; NULL when none does. */
static const Iron_Node *declares(Lent *c, const Iron_Node *owner, const void *param) {
    for (const Iron_Node *p = owner; p; p = parent_of(c, p))
        if (p->kind == IRON_NODE_LAMBDA && param_index(p, param) >= 0) return p;
    return param_index(c->fn->decl, param) >= 0 ? c->fn->decl : NULL;
}

/* Those parameters that the binding `sym`, or the value with no name, may have
 * something of (stb_ds): `m` has of `g` too after `m.a = g`. `kept`: not what it
 * took out of a channel of one. */
static const Iron_Node **params_behind(Lent *c, const Iron_Node *owner, const Iron_Symbol *sym, const Iron_Node *value,
                                       bool kept) {
    const Iron_Node **params = NULL;
    FromGlobal g = { .c = c, .handed = true, .what = ASK_NAMES, .kept = kept };
    if (sym && sym->decl_node) arrput(g.asked, sym->decl_node);
    else if (value) mention(&g, value);
    (void)follow_given(&g);
    for (ptrdiff_t i = 0; i < arrlen(g.asked); i++)
        if (declares(c, owner, g.asked[i])) arrput(params, g.asked[i]);
    arrfree(g.asked);
    return params;
}

/* May the object that the code uses by a name have come out of a channel? */
static bool is_received(Lent *c, const Use *u) {
    const Place *p = &u->at;
    if (p->root != ROOT_SHARED || p->by_global || p->of_global || p->global || p->fresh || (!p->from && !p->from_value)) return false;
    FromGlobal g = { .c = c, .handed = true, .what = ASK_RECEIVED };
    if (p->from && p->from->decl_node) arrput(g.asked, p->from->decl_node);
    else if (p->from_value) mention(&g, p->from_value);
    bool found = follow_given(&g);
    arrfree(g.asked);
    return found;
}

/* A function that a side runs may take from a channel and may use an object:
 * `*out` gains the second for each of the first in `*got`. (A `threadsafe func`
 * is in no other list.) */
static void runs_too(Use **got, Use **out) {
    for (ptrdiff_t i = arrlen(*got) - 1; i >= 0; i--) {
        Use u = (*got)[i];
        if (!u.at.runs && u.at.root != ROOT_CALLS) continue;
        if (u.at.runs) arrdel(*got, i);
        u.at.takes = u.at.runs = false;
        arrput(*out, u);
    }
}

/* What the body of the lambda takes out of a channel, by a callee or by a name,
 * and what else it uses (`Place.runs`), with the lambdas it runs. Each is read
 * once for the one that is asked about, so that lambdas which run one another
 * are read in the time it takes to read them. */
static void read_lambda(Lent *c, const Iron_Node *lambda, Use **out) {
    for (ptrdiff_t i = 0; i < arrlen(c->lambdas_read); i++)
        if (c->lambdas_read[i] == lambda) return;
    bool first = !arrlen(c->lambdas_read);
    arrput(c->lambdas_read, lambda);
    Use *does = NULL, *got = NULL;
    body_uses(c, ((const Iron_LambdaExpr *)lambda)->body, &does, &does, &got);
    for (ptrdiff_t i = 0; i < arrlen(does); i++) {
        if (is_received(c, &does[i])) arrput(got, does[i]);
        does[i].at.runs = true;
        arrput(got, does[i]);
    }
    for (ptrdiff_t i = 0; i < arrlen(got); i++) arrput(*out, got[i]);
    if (first) arrsetlen(c->lambdas_read, 0);
    arrfree(does);
    arrfree(got);
}

static const Iron_Symbol *reached_from(const Use *u) { return u->at.from ? u->at.from : u->at.base; }

/* Whose is the object of a use that is none of a global's? A parameter's, of
 * those in `*params` (stb_ds, added to). */
static void given_params(Lent *c, const Iron_Node *owner, const Use *u, const Iron_Node ***params) {
    if (u->at.root == ROOT_PARAM || u->at.root == ROOT_CALLS) {
        if (declares(c, owner, u->at.id)) arrput(*params, u->at.id);
        return;
    }
    if (u->at.root != ROOT_SHARED || u->at.by_global || u->at.of_global || u->at.global || u->at.fresh) return;
    const Iron_Node **found = params_behind(c, owner, reached_from(u), u->at.from_value, true);
    bool own = arrlen(found) > 0 && stays_local(c, &u->at);
    for (ptrdiff_t i = 0; !own && i < arrlen(found); i++) arrput(*params, found[i]);
    arrfree(found);
}

/* The object that the parameter at the root of the place is, when it is given
 * as the object itself (`self`, a `var` parameter), as a handle to it would
 * show it: `*as`. */
static bool object_given(const Place *p, Place *as) {
    if (p->root != ROOT_PARAM) return false;
    for (int i = 0; i < p->n; i++)
        if (p->step[i].kind == STEP_THROUGH) return false;
    const Iron_Node *d = p->id;
    const Iron_Type *t = d->kind == IRON_NODE_PARAM ? bare(((const Iron_Param *)d)->resolved_type) : NULL;
    const Iron_Symbol *owner = d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->owner_sym : NULL;
    *as = (Place){ .root = ROOT_SHARED, .id = owner ? (const void *)owner->decl_node : shared_decl(t), .type = t,
                   .name = p->name, .open = true };
    return as->id != NULL;
}

static bool same_locks(const Use *a, const Use *b) {
    ptrdiff_t n = arrlen(a->locks);
    bool same = n == arrlen(b->locks);
    for (ptrdiff_t i = 0; same && i < n; i++) {
        same = false;
        for (ptrdiff_t k = 0; !same && k < n; k++) same = a->locks[i] == b->locks[k];
    }
    return same;
}

/* May the object out of the channel be the one the caller gave? */
static bool may_be_given(Lent *c, const Use *got, const Use *other) {
    if (other->at.root == ROOT_CALLS || got->at.root == ROOT_CALLS) {
        /* (What the function given does is known where it is given.) */
        for (ptrdiff_t i = 0; i < arrlen(got->locks); i++)
            for (ptrdiff_t k = 0; k < arrlen(other->locks); k++)
                if (got->locks[i] == other->locks[k]) return false;
        return true;
    }
    if (other->at.root != ROOT_PARAM) return uses_meet(c, got, other);
    Use as = *other;
    return object_given(&other->at, &as.at) && uses_meet(c, got, &as);
}

static void add_meet(Lent *c, const Iron_Node *owner, const Meet *m) {
    ptrdiff_t at = hmgeti(c->meets, owner);
    Meet *list = at >= 0 ? c->meets[at].value : NULL;
    for (ptrdiff_t i = 0; i < arrlen(list); i++)
        if (list[i].channel == m->channel && list[i].param == m->param && list[i].got.write == m->got.write &&
            list[i].other.write == m->other.write && list[i].turns == m->turns && list[i].again == m->again && list[i].other.at.root == m->other.at.root &&
            same_locks(&list[i].got, &m->got) && same_locks(&list[i].other, &m->other) &&
            same_type(list[i].got.at.type, m->got.at.type) &&
            (m->other.at.root != ROOT_SHARED || same_type(list[i].other.at.type, m->other.at.type)))
            return;
    arrput(list, *m);
    hmput(c->meets, owner, list);
    c->fact_count++;
}

static void add_left(Lent *c, const Iron_Node *owner, const Left *l) {
    ptrdiff_t at = hmgeti(c->left, owner);
    Left *list = at >= 0 ? c->left[at].value : NULL;
    for (ptrdiff_t i = 0; i < arrlen(list); i++) {
        const Place *a = &list[i].use.at, *b = &l->use.at;
        if (list[i].param == l->param && list[i].received == l->received && list[i].by_result == l->by_result &&
            list[i].use.write == l->use.write && same_locks(&list[i].use, &l->use) && a->root == b->root && a->id == b->id && global_of(a) == global_of(b) &&
            (l->param || (a->from == b->from && a->from_value == b->from_value)) &&
            (a->root != ROOT_SHARED || same_type(a->type, b->type)))
            return;
    }
    arrput(list, *l);
    hmput(c->left, owner, list);
    c->fact_count++;
}

/* Where the two sides that are compared stand. */
typedef struct {
    const Iron_Node *start;      /* the `spawn`, the call that leaves the task, or the loop */
    const Iron_Node *owner;      /* the function or the lambda around it */
    const char      *task_name;
    const char      *origin;
    bool             turns;
    bool             locks_seen;
    const Iron_Node *each;       /* the start is `cs.forEach(each)`, which runs it again beside its tasks */
    bool             again;      /* two runs of the task */
} Meeting;

/* Is something of a global put on the channel that `got` came out of, by the
 * code of this function? */
static bool carries_global(Lent *c, const Use *got) {
    FromGlobal g = { .c = c, .handed = true, .itself = true };
    const Iron_Symbol *sym = reached_from(got);
    if (sym && sym->decl_node) arrput(g.asked, sym->decl_node);
    else if (got->at.from_value) mention(&g, got->at.from_value);
    bool found = follow_given(&g);
    arrfree(g.asked);
    return found;
}

/* Two turns that race are an error of every build (#2216), and there is no
 * way around one that is refused by mistake: so only where the global's object
 * is seen to be put on the channel, and every lock is seen (locks_are_seen).
 * The checked modes refuse the others. */
static bool in_every_build(Lent *c, bool locks_seen, const Use *got) { return locks_seen && carries_global(c, got); }

typedef struct { Lent *c; NodeSet *seen; bool callee, found; } TakesLock;

static bool takes_lock_visit(Iron_Visitor *v, Iron_Node *n) {
    TakesLock *k = v->ctx;
    if (k->found) return false;
    if (n->kind == IRON_NODE_METHOD_CALL && k->callee) {
        const Iron_Type *t = behind(type_of(((const Iron_MethodCallExpr *)n)->object));
        if (iron_sync_type(t) && (named(t, "Mutex") || named(t, "RWLock"))) k->found = true;
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CONSTRUCT) return !k->found;
    const Iron_Node *d = iron_borrow_call_target(k->c->summaries, n), *held = NULL;
    if (!d && iron_borrow_value_call(k->c->summaries, n, &held)) {
        d = held;
        if (!d || d->kind == IRON_NODE_PARAM) k->found = true;
    }
    Iron_Node *body = !d ? NULL
                    : d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->body
                    : d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body
                    : d->kind == IRON_NODE_LAMBDA ? ((const Iron_LambdaExpr *)d)->body : NULL;
    /* (A method of an interface has one for each type.) */
    if (d && !body && !iron_borrow_decl_is_foreign(d)) k->found = true;
    if (k->found || !body || hmgeti(k->seen, d) >= 0) return !k->found;
    hmput(k->seen, d, 1);
    bool callee = k->callee;
    k->callee = true;
    iron_ast_walk(body, v);
    k->callee = callee;
    return !k->found;
}

static bool callee_takes_lock(Lent *c, Iron_Node *body) {
    TakesLock k = { .c = c };
    Iron_Visitor v = { &k, takes_lock_visit, NULL };
    iron_ast_walk(body, &v);
    hmfree(k.seen);
    return k.found;
}

typedef struct { bool lock, unnamed, apart; } BodyLocks;

/* `val g = m.lock()` is in `Use.locks` when `m` is a name that keeps its
 * value, but not for a lambda or a task that stands under it. */
static bool body_locks_visit(Iron_Visitor *v, Iron_Node *n) {
    BodyLocks *k = v->ctx;
    k->apart |= n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN;
    if (n->kind != IRON_NODE_METHOD_CALL) return true;
    const Iron_Node *of = ((const Iron_MethodCallExpr *)n)->object;
    const Iron_Type *t = of ? behind(type_of(of)) : NULL;
    if (!iron_sync_type(t) || (!named(t, "Mutex") && !named(t, "RWLock"))) return true;
    const Iron_Symbol *sym = of->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)of)->resolved_sym : NULL;
    k->lock = true;
    k->unnamed |= !sym || sym->is_mutable;
    return true;
}

/* Is every lock that a turn may hold known for each use in it? One that a
 * callee takes, or that no name shows (`b.m.lock()`), is not. */
static bool locks_are_seen(Lent *c, Iron_Node *body) {
    BodyLocks k = { false, false, false };
    Iron_Visitor v = { &k, body_locks_visit, NULL };
    iron_ast_walk(body, &v);
    return !k.unnamed && !(k.lock && k.apart) && !callee_takes_lock(c, body);
}

static void report_turns(Lent *c, const Iron_Node *loop, const Use *got, const Use *other, bool every) {
    if (hmgeti(c->reported, loop) >= 0) return;
    /* (Two turns that race are an error on every build, #2216: also where a
     * rule of the checked modes has found something.) */
    const Iron_Span at[2] = { other->span, got->span };
    for (int i = 0; i < 2; i++) {
        if (!reported_in(c, at[i])) continue;
        hmput(c->reported, loop, 1);
        if (!every) return;
        (void)(iron_borrow_violation_promote(c->fn, IRON_ERR_BORROW_NOT_SENDABLE, at[i]) ||
               iron_borrow_violation_promote(c->fn, IRON_ERR_BORROW_GLOBAL_RACE, at[i]));
        return;
    }
    hmput(c->reported, loop, 1);
    char msg[480], label[80], there[200];
    snprintf(msg, sizeof(msg),
             "a turn of the parallel `for` %s `%s`, and what another turn takes out of a %s and %s, as `%s`, may be "
             "the same object",
             other->write ? "writes" : "reads", other->text, got->at.lock || in_some_lock(c, &got->at) ? "lock" : "channel", got->write ? "writes" : "reads", got->text);
    snprintf(label, sizeof(label), "%s here, by any turn", other->write ? "written" : "read");
    snprintf(there, sizeof(there), "%s by another turn here, as `%s`", got->write ? "written" : "read", got->text);
    (every ? iron_borrow_violation_always : iron_borrow_violation_labeled)(
        c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, other->span, keep(c, msg), keep(c, label), got->span,
        keep(c, there), "send the turns objects of their own, or share the object as a `Mutex` or an atomic");
}

/* Two runs of one task: what each of them does to the object. */
static void report_runs(Lent *c, const Meeting *m, const Use *one, const Use *other) {
    if (hmgeti(c->reported, m->start) >= 0 || reported_in(c, one->span) || reported_in(c, other->span)) return;
    hmput(c->reported, m->start, 1);
    char msg[480], label[80], there[200];
    snprintf(msg, sizeof(msg), "task `%s` is started again while an earlier run of it may be running: one run %s `%s`, and "
             "another %s the same object as `%s`", m->task_name ? m->task_name : "task", other->write ? "writes" : "reads",
             other->text, one->write ? "writes" : "reads", one->text);
    snprintf(label, sizeof(label), "%s here", other->write ? "written" : "read");
    snprintf(there, sizeof(there), "%s by another run here, as `%s`", one->write ? "written" : "read", one->text);
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, other->span, keep(c, msg),
                                  keep(c, label), one->span, keep(c, there),
                                  "await each run before the next one starts, give the runs objects of their own, or share the "
                                  "object as a `Mutex` or an atomic");
}

/* A use of a global's object, for a caller that does not know the names here. */
static Use as_global(const Use *u) {
    Use v = *u;
    v.at.by_global |= v.at.root == ROOT_SHARED && !v.at.of_global && !v.at.global;
    return v;
}

/* A channel that is the caller's, and is given nothing here, carries what the
 * caller knows: it is judged where the caller gives it. (Beside a `spawn` of the
 * function it is taken to carry the global's object, #3873, but not in a second
 * run of it: a pool of tasks that take their work from the channel.) */
static bool channel_of_caller(Lent *c, const Meeting *m, const Use *got, const Use *other, bool task_got) {
    if (m->start->kind == IRON_NODE_SPAWN && !m->again) return false;
    if (carries_global(c, got)) return false;
    const Iron_Node **channels = params_behind(c, m->owner, reached_from(got), got->at.from_value, false);
    for (ptrdiff_t i = 0; i < arrlen(channels); i++) {
        Meet at = { .got = *got, .other = as_global(other), .channel = channels[i], .task_got = task_got, .turns = m->turns,
                    .locks_seen = m->locks_seen, .again = m->again, .task_name = m->task_name, .origin = m->origin };
        add_meet(c, declares(c, m->owner, channels[i]), &at);
    }
    bool any = arrlen(channels) > 0;
    arrfree(channels);
    return any;
}

/* `got` is what a function that the caller gives takes out of a channel
 * (#4015): the caller knows which one, and which `other` is a global's or one
 * that it gives too. */
static void meet_function(Lent *c, const Meeting *m, const Use *got, const Use *other, bool task_got) {
    const Iron_Node *in = declares(c, m->owner, got->at.id);
    if (!in) return;
    Meet at = { .got = *got, .other = as_global(other), .channel = got->at.id, .task_got = task_got, .turns = m->turns,
                .locks_seen = m->locks_seen, .task_name = m->task_name, .origin = m->origin };
    if (other->at.root != ROOT_CALLS && uses_global(c, other)) {
        add_meet(c, in, &at);
        return;
    }
    const Iron_Node **params = NULL;
    given_params(c, m->owner, other, &params);
    at.other = *other;
    for (ptrdiff_t i = 0; i < arrlen(params); i++) {
        const Iron_Node *of = declares(c, m->owner, params[i]);
        at.param = params[i];
        at.channel = param_index(of, got->at.id) >= 0 ? got->at.id : NULL;
        add_meet(c, of, &at);
    }
    arrfree(params);
}

static const Iron_Node *in_one_lock(Lent *c, const Iron_Node *start, const Place *a, const Place *b);
static bool one_lock(Lent *c, const Iron_Node *d);

/* `got` came out of a channel on one side, `other` is used on the other. */
static void meet(Lent *c, const Meeting *m, const Use *got, const Use *other, bool task_got) {
    if (!may_be_given(c, got, other)) return;
    if (got->at.root == ROOT_CALLS) {
        meet_function(c, m, got, other, task_got);
        return;
    }
    if (other->at.root != ROOT_CALLS && received_meets(c, got, other)) {
        if (channel_of_caller(c, m, got, other, task_got)) return;
        /* (Neither came out of a channel: both out of the one lock.) */
        const Iron_Node *lock = m->turns ? NULL : in_one_lock(c, m->start, &got->at, &other->at);
        if (lock && one_lock(c, lock)) return;
        Pair p = { task_got ? *got : *other, task_got ? *other : *got, m->task_name, m->origin };
        if (m->turns) report_turns(c, m->start, got, other, in_every_build(c, m->locks_seen, got));
        else if (m->again) report_runs(c, m, got, other);
        else report_here(c, m->start, &p);
        return;
    }
    const Iron_Node **params = NULL, **channels = NULL;
    given_params(c, m->owner, other, &params);
    if (arrlen(params) && !stays_local(c, &got->at)) {
        channels = params_behind(c, m->owner, reached_from(got), got->at.from_value, false);
        for (ptrdiff_t i = 0; i < arrlen(params); i++) {
            const Iron_Node *of = declares(c, m->owner, params[i]);
            Meet at = { .got = *got, .other = *other, .param = params[i], .task_got = task_got, .turns = m->turns,
                        .locks_seen = m->locks_seen, .again = m->again, .task_name = m->task_name, .origin = m->origin };
            bool any = false;
            for (ptrdiff_t k = 0; k < arrlen(channels); k++) {
                if (param_index(of, channels[k]) < 0) continue;
                at.channel = channels[k];
                any = true;
                add_meet(c, of, &at);
            }
            if (!any) add_meet(c, of, &at);
        }
    }
    arrfree(channels);
    arrfree(params);
}

static void meet_all(Lent *c, const Meeting *m, const Use *got, const Use *others, bool task_got) {
    for (ptrdiff_t i = 0; i < arrlen(got); i++)
        for (ptrdiff_t k = 0; k < arrlen(others); k++) meet(c, m, &got[i], &others[k], task_got);
}

/* Both sides take the object out of a lock of a global: not of the same one. */
static void two_locks(Lent *c, const Meeting *m, const Use *a, const Use *b) {
    for (ptrdiff_t i = 0; i < arrlen(a); i++)
        for (ptrdiff_t k = 0; k < arrlen(b); k++)
            if (a[i].at.lock && b[k].at.lock) meet(c, m, &a[i], &b[k], true);
}

static bool is_call(const Iron_Node *n) {
    return n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT;
}

/* Is every call of the lambda the one of the list method that it is written in? */
static bool only_for_elements(Lent *c, const Iron_Node *lambda) {
    const Iron_Node *call = parent_of(c, lambda);
    return lambda->kind == IRON_NODE_LAMBDA && call && iron_borrow_element_call(call) == lambda;
}

/* A task that is left running uses `u`, which it took out of a channel
 * (`received`) or has otherwise: a fact of `to`, or of the lambda whose
 * parameter leads there. A lambda that returns the handle has the fact too when
 * the parameter is of a function around it: the task is started where the lambda
 * is called, and what stands beside that call is beside the task (#4127). */
static void leave(Lent *c, const Meeting *m, const Iron_Node *to, bool handed, const Use *u, bool received) {
    Left l = { .use = *u, .received = received, .by_result = handed, .task_name = m->task_name, .origin = m->origin };
    const Iron_Node **params = NULL;
    if (u->at.root == ROOT_CALLS) {
        given_params(c, m->owner, u, &params);
        if (!arrlen(params)) return;
    } else if (received) {
        if (stays_local(c, &u->at)) return;
        params = params_behind(c, m->owner, reached_from(u), u->at.from_value, false);
    } else if (uses_global(c, u)) {
        l.use = as_global(u);
    } else {
        given_params(c, m->owner, u, &params);
        if (!arrlen(params)) return;
    }
    for (ptrdiff_t k = 0; k < arrlen(params); k++) {
        const Iron_Node *of = declares(c, m->owner, params[k]);
        l.param = params[k];
        l.by_result = handed && of == to;
        if (!handed || of == to || !only_for_elements(c, to)) add_left(c, of, &l);
        l.by_result = handed;
        if (handed && of != to) add_left(c, to, &l);
    }
    if (!arrlen(params)) add_left(c, to, &l);
    arrfree(params);
}

static void given_as(Lent *c, const Use *u, const Iron_Node *param, const Iron_Node *callee, const Iron_Node *call,
                     Use **out);

/* `fs.map(run)`, where `run` calls its parameter: what an element of the list
 * does, a function of its own for each. */
static void use_elements(Lent *c, const Iron_Node *run, const Iron_Node *call, Use **uses) {
    Use *does = NULL;
    for (ptrdiff_t i = arrlen(*uses) - 1; i >= 0; i--) {
        if ((*uses)[i].at.root != ROOT_CALLS || param_index(run, (*uses)[i].at.id) < 0) continue;
        arrput(does, (*uses)[i]);
        arrdel(*uses, i);
    }
    const Iron_BorrowSummary *s = run->kind == IRON_NODE_LAMBDA ? NULL : iron_borrow_summary_of(c->summaries, run);
    const Iron_FuncDecl *fd = run->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)run : NULL;
    for (int i = 0; s && fd && i < fd->param_count && i < s->param_count; i++) {
        const char *name = ((const Iron_Param *)fd->params[i])->name;
        if (s->params[i].calls)
            arrput(does, ((Use){ .at = { .root = ROOT_CALLS, .id = fd->params[i], .name = name }, .write = true, .span = call->span, .text = name }));
    }
    for (ptrdiff_t i = 0; i < arrlen(does); i++) given_as(c, &does[i], does[i].at.id, run, call, uses);
    arrfree(does);
}

typedef struct { const Iron_Node *decl; int inside, mentions, awaits; bool kept; } HandleUses;

static bool handle_visit(Iron_Visitor *v, Iron_Node *n) {
    HandleUses *h = v->ctx;
    const Iron_Node *of = n->kind == IRON_NODE_AWAIT ? ((const Iron_AwaitExpr *)n)->handle : n;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) h->inside++;
    if (!of || of->kind != IRON_NODE_IDENT) return true;
    const Iron_Symbol *sym = ((const Iron_Ident *)of)->resolved_sym;
    if (!sym || sym->decl_node != h->decl) return true;
    if (h->inside) h->kept = true;
    if (n == of) h->mentions++;
    else h->awaits++;
    return true;
}

static void handle_post(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) ((HandleUses *)v->ctx)->inside--;
}

/* `val h = spawn(..)`, or a call that hands the handle back, or a `var`, where the code does nothing with `h` but await it: the
 * task is over where `h` ends, since that waits (7.1). */
static bool handle_ends_here(Lent *c, const Iron_Node *spawn, Iron_Node *in) {
    const Iron_Node *d = parent_of(c, spawn);
    const Iron_VarDecl *var = d && d->kind == IRON_NODE_VAR_DECL ? (const Iron_VarDecl *)d : NULL;
    const Iron_ValDecl *val = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    if (var ? var->init != spawn : !val || val->init != spawn) return false;
    const char *name = var ? var->name : val->name;
    if (!name || strcmp(name, "_") == 0) return false;
    Iron_Node *body = in->kind == IRON_NODE_LAMBDA ? ((Iron_LambdaExpr *)in)->body
                    : in->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)in)->body
                    : in->kind == IRON_NODE_SPAWN ? ((Iron_SpawnStmt *)in)->body
                    : in->kind == IRON_NODE_METHOD_DECL ? ((Iron_MethodDecl *)in)->body : NULL;
    if (!body) return false;
    HandleUses h = { .decl = d };
    Iron_Visitor v = { &h, handle_visit, handle_post };
    iron_ast_walk(body, &v);
    return !h.kept && h.mentions == h.awaits;
}

/* The locks of the uses that are the function's own (stb_ds, added to). */
static void own_locks_of(const Use *uses, const Iron_Symbol ***locks) {
    for (ptrdiff_t i = 0; i < arrlen(uses); i++)
        for (ptrdiff_t k = 0; k < arrlen(uses[i].locks); k++) {
            const Iron_Symbol *lock = uses[i].locks[k];
            bool had = !lock->decl_node || is_global(lock->decl_node);
            for (ptrdiff_t j = 0; !had && j < arrlen(*locks); j++) had = (*locks)[j] == lock;
            if (!had) arrput(*locks, lock);
        }
}

/* The uses from `first` on are made at `n`: a lock that is another one there
 * than when the task started orders nothing (#4028). */
static void drop_renewed(Lent *c, const Iron_LockRenewed *renewed, const Iron_Node *n, Use *uses, ptrdiff_t first) {
    for (ptrdiff_t r = 0; first < arrlen(uses) && r < arrlen(renewed); r++) {
        if (renewed[r].at != n) continue;
        for (ptrdiff_t i = first; i < arrlen(uses); i++) {
            const Iron_Symbol **kept = NULL;
            for (ptrdiff_t k = 0; k < arrlen(uses[i].locks); k++) {
                const Iron_Symbol *lock = uses[i].locks[k];
                if (lock->decl_node != renewed[r].decl || strcmp(lock->name, renewed[r].name) != 0) arrput(kept, lock);
            }
            uses[i].locks = kept;
            if (kept) arrput(c->lock_lists, kept);
        }
    }
}

/* What a second run of the task of `start` does, which starts while the first
 * may run (stb_ds, added to): the same. A lock that the task makes, or that is
 * made anew before each start, is another one in it (#4048). */
static void second_run(Lent *c, const Iron_Node *start, const Iron_LockRenewed *renewed, const Use *uses, Use **out) {
    ptrdiff_t first = arrlen(*out);
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
        Use u = uses[i];
        const Iron_Symbol **kept = NULL;
        for (ptrdiff_t k = 0; k < arrlen(u.locks); k++) {
            const Iron_Node *d = u.locks[k]->decl_node;
            if (d && (is_global(d) || !inside(d->span, start->span))) arrput(kept, u.locks[k]);
        }
        u.locks = kept;
        if (kept) arrput(c->lock_lists, kept);
        arrput(*out, u);
    }
    drop_renewed(c, renewed, start, *out, first);
}

/* Is the place one that every run of the task has for itself: a local of its own
 * body, or of the innermost loop or lambda around the start, which makes another
 * one before the next start? */
static bool of_one_run(Lent *c, const Iron_Node *start, const Place *p) {
    const Iron_Node *d = p->root == ROOT_PARAM ? p->id
                       : p->root == ROOT_LOCAL ? ((const Iron_Symbol *)p->id)->decl_node : NULL;
    if (!d) return false;
    const Iron_Node *in = parent_of(c, start);
    while (in && in->kind != IRON_NODE_FOR && in->kind != IRON_NODE_WHILE && in->kind != IRON_NODE_LAMBDA &&
           in->kind != IRON_NODE_SPAWN)
        in = parent_of(c, in);
    return inside(d->span, start->span) || (in && inside(d->span, in->span));
}

/* Is `d` of this function, with every loop, lambda and task around it around
 * `start` too? Another run of one of them would declare another. */
static bool around_too(Lent *c, const Iron_Node *d, const Iron_Node *start) {
    const Iron_Node *p = parent_of(c, d);
    if (!p) return false;
    for (; p; p = parent_of(c, p)) {
        bool repeats = p->kind == IRON_NODE_FOR || p->kind == IRON_NODE_WHILE || p->kind == IRON_NODE_LAMBDA || p->kind == IRON_NODE_SPAWN;
        if (repeats && !inside(start->span, p->span)) return false;
    }
    return true;
}

/* The expression that makes the lock of the function that the object of `p` is
 * in, where the names on the way to it show one that every run of the task of
 * `start` has; else NULL. */
static const Iron_Node *lock_of_runs(Lent *c, const Iron_Node *start, const Place *p) {
    /* (`by_global` with a name: what a lambda of this function leaves, as_global.) */
    if (p->root != ROOT_SHARED || p->global || p->of_global || p->lock || (!p->from && !p->from_value)) return NULL;
    const Iron_Symbol *sym = p->from;
    const Iron_Node *e = p->from_value;
    bool taken = false;
    for (int step = 0; (sym || e) && step < 64; step++) {
        if (!sym && e->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            const Iron_Type *t = behind(type_of(mc->object));
            /* (The guard is taken here, for writing, and gives what it has.) */
            bool lock = (named(t, "Mutex") || named(t, "RWLock")) && mc->method &&
                        (strcmp(mc->method, "lock") == 0 || strcmp(mc->method, "write") == 0);
            if (mc->arg_count > 0 || !iron_sync_type(t) || named(t, "Channel") ||
                (!lock && (named(t, "Mutex") || named(t, "RWLock"))))
                return NULL;
            taken |= lock;
            e = mc->object;
        } else if (sym || e->kind == IRON_NODE_IDENT) {
            if (!sym) sym = ((const Iron_Ident *)e)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (!d || is_global(d) || !around_too(c, d, start)) return NULL;
            const Place at = { .root = ROOT_LOCAL, .id = sym };
            const Iron_Node *made = only_value(c, sym);
            const Iron_Type *t = made ? behind(type_of(made)) : NULL;
            if (named(t, "Mutex") || named(t, "RWLock"))
                /* (By which guard a callee takes an RWLock is not told.) */
                return (taken || (p->under && named(t, "Mutex"))) && !sym->is_mutable && !of_one_run(c, start, &at) ? made : NULL;
            e = made;
            sym = NULL;
        } else {
            return NULL;
        }
    }
    return NULL;
}

/* Is the lock that `d` names one for the whole run of the function? */
static bool one_lock(Lent *c, const Iron_Node *d) {
    if (!d || is_global(d)) return d != NULL;
    for (const Iron_Node *p = d; p; p = parent_of(c, p))
        if (p->kind == IRON_NODE_FOR || p->kind == IRON_NODE_WHILE || p->kind == IRON_NODE_LAMBDA) return false;
    return true;
}

/* What makes the one lock that both runs have the object out of, which orders
 * them; NULL when they have it out of two, or of none. */
static const Iron_Node *in_one_lock(Lent *c, const Iron_Node *start, const Place *a, const Place *b) {
    const Iron_Node *lock = lock_of_runs(c, start, a);
    return lock && lock == lock_of_runs(c, start, b) ? lock : NULL;
}

/* What the task of `m->start` takes out of channels (`takes`) and does to other
 * objects (`own`), with what stands beside it, and what is left of that for
 * the caller. `around` (stb_ds): the function, and the lambdas and the tasks
 * around the start; `by_result`: the task's handle is the result of the
 * call. */
static void received_beside(Lent *c, const Meeting *m, Iron_Node *const *around, bool by_result, const Use *takes,
                            const Use *own) {
    if (!arrlen(takes) && !arrlen(own)) return;
    Use *mine = NULL, *got = NULL;
    for (ptrdiff_t i = 0; i < arrlen(own); i++) arrput(mine, own[i]);
    for (ptrdiff_t i = 0; i < arrlen(takes); i++) arrput(got, takes[i]);
    runs_too(&got, &mine);
    Iron_Node **nodes = NULL;
    NodeSet *seen = NULL;
    Use *beside = NULL, *got_beside = NULL;
    bool handed = false;
    /* (What the code beside a `spawn` takes out of a channel by a name is
     * compared by its type, borrow_threads.c.) */
    bool named_too = m->start->kind != IRON_NODE_SPAWN;
    const Iron_Symbol **locks = NULL;
    Iron_LockRenewed *renewed = NULL;
    bool again = false;
    own_locks_of(got, &locks);
    own_locks_of(mine, &locks);
    bool left = iron_borrow_start_window(c->fn, c->program, c->summaries, c->arena, c->cancel, around, m->start, by_result,
                                         &handed, &nodes, locks, &renewed, &again);
    arrfree(locks);
    /* `cs.forEach(run)`: what `run` does with one element is beside the task
     * that it left for the one before. */
    ptrdiff_t of_each = 0;
    if (m->each) {
        Doing d = { c, m->start, &beside, NULL };
        if (m->each->kind == IRON_NODE_LAMBDA) body_uses(c, ((const Iron_LambdaExpr *)m->each)->body, &beside, &beside, &got_beside);
        else use_globals(&d, iron_borrow_summary_of(c->summaries, m->each), m->each);
        use_elements(c, m->each, m->start, &beside);
        of_each = arrlen(beside);
        /* (The body of a lambda has shown what it does, and out of which lock.) */
        if (m->each->kind != IRON_NODE_LAMBDA) shared_uses(c, m->start, OBJECTS_OPEN, &beside);
        shared_uses(c, m->start, OBJECTS_LOCKED, &got_beside);
        received_uses(c, m->start, &got_beside);
        /* (a function that is a parameter: taken to be `each`) */
        for (ptrdiff_t i = arrlen(got_beside) - 1; i >= 0; i--)
            if (got_beside[i].at.root == ROOT_CALLS) arrdel(got_beside, i);
    }
    for (ptrdiff_t i = 0; i < arrlen(nodes); i++) {
        if (hmgeti(seen, (const Iron_Node *)nodes[i]) >= 0) continue;
        hmput(seen, (const Iron_Node *)nodes[i], 1);
        bool call = is_call(nodes[i]);
        ptrdiff_t others = arrlen(beside), taken = arrlen(got_beside);
        if (arrlen(got) || (named_too && arrlen(mine))) {
            ptrdiff_t first = arrlen(beside);
            uses_of(c, nodes[i], &beside);
            locked_in_place(c, beside, first, &got_beside);
            if (call && !iron_borrow_call_leaves_shared(c->summaries, nodes[i])) shared_uses(c, nodes[i], OBJECTS_OPEN, &beside);
        }
        if (call) received_uses(c, nodes[i], &got_beside);
        if (call) shared_uses(c, nodes[i], OBJECTS_LOCKED, &got_beside);
        if (call) left_uses(c, nodes[i], &beside, &got_beside);
        drop_renewed(c, renewed, nodes[i], beside, others);
        drop_renewed(c, renewed, nodes[i], got_beside, taken);
    }
    hmfree(seen);
    runs_too(&got_beside, &beside);
    Use *got_again = NULL, *mine_again = NULL;
    if (again) {
        second_run(c, m->start, renewed, got, &got_again);
        second_run(c, m->start, renewed, mine, &mine_again);
    }
    arrfree(renewed);
    for (ptrdiff_t i = 0; named_too && arrlen(mine) && i < arrlen(beside); i++)
        if (is_received(c, &beside[i])) arrput(got_beside, beside[i]);
    arrfree(c->staying);
    c->spawn = m->start;
    c->window = nodes;
    meet_all(c, m, got, beside, true);
    meet_all(c, m, got_beside, mine, false);
    two_locks(c, m, got, got_beside);
    /* (Either of the two may be the one that takes the object out.) */
    Meeting runs = *m;
    runs.again = true;
    meet_all(c, &runs, got, mine_again, true);
    two_locks(c, &runs, got, got_again);
    /* Two uses of an object that globals lead to, the task's and the one here: a
     * callee's task is started by no `spawn` that the rest of the rule reads. */
    for (ptrdiff_t i = 0; named_too && i < arrlen(mine); i++)
        for (ptrdiff_t k = 0; k < arrlen(beside); k++) {
            if (!uses_meet(c, &mine[i], &beside[k]) || !uses_global(c, &mine[i]) || !uses_global(c, &beside[k])) continue;
            /* (Beside the call too, when the function has that lock once.) */
            const Iron_Node *lock = in_one_lock(c, m->start, &mine[i].at, &beside[k].at);
            if (lock && (k < of_each || one_lock(c, lock))) continue;
            Pair p = { mine[i], beside[k], m->task_name, m->origin };
            report_here(c, m->start, &p);
        }
    for (ptrdiff_t i = 0; named_too && i < arrlen(mine); i++) {
        if (!arrlen(mine_again) || !uses_global(c, &mine[i])) continue;
        for (ptrdiff_t k = 0; k < arrlen(mine_again); k++)
            if (uses_meet(c, &mine[i], &mine_again[k]) && uses_global(c, &mine_again[k]) &&
                !in_one_lock(c, m->start, &mine[i].at, &mine_again[k].at))
                report_runs(c, &runs, &mine[i], &mine_again[k]);
    }
    /* (What a task starts and leaves runs on past the `await` of that task.) */
    bool in_task = false;
    for (ptrdiff_t i = 1; i < arrlen(around); i++) in_task |= around[i]->kind == IRON_NODE_SPAWN;
    handed = handed && !in_task;
    if (left && !((m->start->kind == IRON_NODE_SPAWN || by_result) && handle_ends_here(c, m->start, arrlast(around)))) {
        const Iron_Node *to = handed ? arrlast(around) : c->fn->decl;
        /* (Not over when the function is.) */
        arrfree(c->staying);
        c->spawn = NULL;
        for (ptrdiff_t i = 0; i < arrlen(got); i++) leave(c, m, to, handed, &got[i], true);
        for (ptrdiff_t i = 0; i < arrlen(mine); i++) {
            if (!named_too && is_received(c, &mine[i])) leave(c, m, to, handed, &mine[i], true);
            leave(c, m, to, handed, &mine[i], false);
        }
    }
    arrfree(c->staying);
    c->spawn = NULL;
    c->window = NULL;
    arrfree(nodes);
    arrfree(got);
    arrfree(mine);
    arrfree(beside);
    arrfree(got_beside);
    arrfree(got_again);
    arrfree(mine_again);
}

typedef struct { Lent *c; bool found; } LeavesTask;

/* May a task that a turn starts, or a call in it, still run after the loop? */
static bool leaves_visit(Iron_Visitor *v, Iron_Node *n) {
    LeavesTask *k = v->ctx;
    if (n->kind == IRON_NODE_SPAWN) k->found = true;
    if (is_call(n)) {
        const Iron_Node *d = iron_borrow_call_target(k->c->summaries, n);
        const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(k->c->summaries, d) : NULL;
        k->found |= s ? s->detaches : iron_borrow_value_call(k->c->summaries, n, &(const Iron_Node *){ NULL });
    }
    return !k->found;
}

static bool leaves_no_task(Lent *c, Iron_Node *body) {
    LeavesTask k = { c, false };
    Iron_Visitor v = { &k, leaves_visit, NULL };
    iron_ast_walk(body, &v);
    return !k.found;
}

/* A lock that each turn makes for itself orders no two of them. */
static bool turns_share(Lent *c, const Iron_Node *loop, const Iron_Node *d) {
    if (!d || is_global(d)) return d != NULL;
    if (inside(d->span, loop->span)) return false;   /* (`for m in locks`: the loop declares `m`) */
    /* A lambda that the turns call has locals and parameters for each call. */
    const Iron_Node *in = parent_of(c, d);
    while (in && in->kind != IRON_NODE_LAMBDA) in = parent_of(c, in);
    return !in || inside(loop->span, in->span);
}

static void locks_of_every_turn(Lent *c, const Iron_Node *loop, Use *uses) {
    for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
        const Iron_Symbol **kept = NULL;
        for (ptrdiff_t k = 0; k < arrlen(uses[i].locks); k++) {
            if (turns_share(c, loop, uses[i].locks[k]->decl_node)) arrput(kept, uses[i].locks[k]);
        }
        uses[i].locks = kept;
        if (kept) arrput(c->lock_lists, kept);
    }
}

/* Two turns of a parallel `for`: what one takes out of a channel and what
 * another uses. */
static void check_turns(Tasks *t, Iron_ForStmt *loop) {
    Lent *c = t->c;
    if (!globals_lead_to_objects(c) || !some_receives(c) || !loop->body) return;
    Use *uses = NULL, *far = NULL, *got = NULL;
    body_uses(c, loop->body, &uses, &far, &got);
    runs_too(&got, &uses);
    if ((arrlen(got) || arrlen(uses)) && !iron_parallel_for_writes_outer(c->program, (Iron_Node *)loop, &c->methods, c->arena) &&
        !iron_parallel_for_one_turn_at_a_time((const Iron_Node *)loop)) {
        const Iron_Node *owner = c->fn->decl;
        for (ptrdiff_t i = 0; i < arrlen(t->around); i++)
            if (t->around[i]->kind == IRON_NODE_LAMBDA) owner = t->around[i];
        locks_of_every_turn(c, (const Iron_Node *)loop, uses);
        locks_of_every_turn(c, (const Iron_Node *)loop, far);
        locks_of_every_turn(c, (const Iron_Node *)loop, got);
        Meeting m = { (const Iron_Node *)loop, owner, NULL, owner_name(c, owner), true, locks_are_seen(c, loop->body), NULL, false };
        arrfree(c->staying);
        c->spawn = leaves_no_task(c, loop->body) ? (const Iron_Node *)loop : NULL;
        meet_all(c, &m, got, uses, true);
        meet_all(c, &m, got, far, true);
        two_locks(c, &m, got, got);
        /* ... and out of a lock that the function made around a global's object (#3972). */
        ptrdiff_t named = arrlen(uses);
        for (ptrdiff_t i = 0; i < arrlen(far); i++) arrput(uses, far[i]);
        for (ptrdiff_t i = 0; i < arrlen(uses); i++) {
            if (!in_some_lock(c, &uses[i].at) || !uses_global(c, &uses[i])) continue;
            for (ptrdiff_t k = 0; k < arrlen(uses); k++)
                if ((i < named || k < named) && uses_meet(c, &uses[i], &uses[k]) && uses_global(c, &uses[k]))
                    report_turns(c, m.start, &uses[i], &uses[k], false);
        }
        arrfree(c->staying);
        c->spawn = NULL;
    }
    arrfree(uses);
    arrfree(far);
    arrfree(got);
}

/* What a call reaches through a global. */
static bool named_by_global(const Place *p) { return p->by_global || p->root == ROOT_OBJECTS || p->root == ROOT_ANY; }

/* What two runs of the task do to one place that they reach by two names (#4048),
 * as check_task compares it with the code beside the task. An object behind a
 * handle that no global leads to may be another one in each run, and is compared
 * by its type in borrow_threads.c. */
static void check_runs(Lent *c, const Meeting *m, const Use *mine, const Use *far, const Use *again) {
    for (ptrdiff_t i = 0; i < arrlen(far); i++)
        for (ptrdiff_t k = 0; k < arrlen(again); k++)
            if (named_by_global(&again[k].at) && uses_meet(c, &far[i], &again[k])) report_runs(c, m, &far[i], &again[k]);
    for (ptrdiff_t i = 0; i < arrlen(mine); i++) {
        if (of_one_run(c, m->start, &mine[i].at)) continue;
        for (ptrdiff_t k = 0; k < arrlen(again); k++) {
            if (of_one_run(c, m->start, &again[k].at)) continue;
            if (mine[i].at.root == ROOT_SHARED && again[k].at.root == ROOT_SHARED && !uses_global(c, &mine[i]) &&
                !uses_global(c, &again[k]))
                continue;
            Pair p = { mine[i], again[k], m->task_name, m->origin };
            bool met = false;
            (void)place_pair(c, m->owner, &p, &met);
            if (met && !in_one_lock(c, m->start, &mine[i].at, &again[k].at)) report_runs(c, m, &mine[i], &again[k]);
        }
    }
}

static void check_task(Tasks *t, Iron_SpawnStmt *sp) {
    Lent *c = t->c;
    Iron_Node *root = arrlast(t->around);
    const Iron_Node *owner = c->fn->decl;
    for (ptrdiff_t i = arrlen(t->around) - 1; i >= 0; i--)
        if (t->around[i]->kind == IRON_NODE_LAMBDA) { owner = t->around[i]; break; }
    /* (a function value a task calls is a `threadsafe func`, or E0380) */
    Use *mine = NULL, *beside = NULL;
    /* What a callee of the task writes through a handle it is given: compared
     * with what a call beside the task reaches through a global (#3872). The
     * rest of the rule compares it with what the code names. */
    Use *far = NULL;
    /* And what it does to what it takes out of a channel (#3898). */
    Use *got = NULL;
    bool lead = globals_lead_to_objects(c);
    c->task = (const Iron_Node *)sp;
    body_uses(c, sp->body, &mine, lead ? &far : NULL, lead ? &got : NULL);
    runs_uses(c, (const Iron_Node *)sp, true, &mine);
    c->task = NULL;
    for (ptrdiff_t i = arrlen(mine) - 1; i >= 0; i--)
        if (!task_has(sp, &mine[i].at) || (mine[i].write && mine[i].at.root == ROOT_ANY) ||
            mine[i].at.root == ROOT_CALLS)
            arrdel(mine, i);
    Use *mine_again = NULL;
    bool shared = false;
    for (ptrdiff_t i = 0; i < arrlen(mine); i++) shared |= mine[i].at.root == ROOT_SHARED && mine[i].at.renamed;
    if (arrlen(mine) || arrlen(far)) {
        Iron_Node **nodes = NULL;
        NodeSet *seen = NULL;
        const Iron_Symbol **locks = NULL;
        Iron_LockRenewed *renewed = NULL;
        own_locks_of(mine, &locks);
        own_locks_of(far, &locks);
        bool again = false;
        iron_borrow_spawn_window(c->fn, c->program, c->summaries, c->arena, c->cancel, root, (Iron_Node *)sp,
                                 &nodes, locks, &renewed, &again);
        if (again) second_run(c, (const Iron_Node *)sp, renewed, mine, &mine_again);
        arrfree(locks);
        for (ptrdiff_t i = 0; i < arrlen(nodes); i++) {
            if (hmgeti(seen, (const Iron_Node *)nodes[i]) >= 0) continue;
            hmput(seen, (const Iron_Node *)nodes[i], 1);
            ptrdiff_t first = arrlen(beside);
            uses_of(c, nodes[i], &beside);
            locked_in_place(c, beside, first, NULL);
            if (shared) shared_uses(c, nodes[i], OBJECTS_ALL, &beside);
            drop_renewed(c, renewed, nodes[i], beside, first);
        }
        hmfree(seen);
        arrfree(renewed);
        c->window = nodes;
    }
    /* (An answer about a local is for this task.) */
    arrfree(c->staying);
    c->spawn = (const Iron_Node *)sp;
    for (ptrdiff_t i = 0; i < arrlen(beside); i++) {
        for (ptrdiff_t k = 0; k < arrlen(mine); k++) {
            Pair p = { mine[k], beside[i], sp->name ? sp->name : "task", owner_name(c, owner) };
            bool met = false;
            (void)place_pair(c, owner, &p, &met);
            if (met) report_here(c, (const Iron_Node *)sp, &p);
        }
        bool global = named_by_global(&beside[i].at);
        for (ptrdiff_t k = 0; global && k < arrlen(far); k++) {
            Pair p = { far[k], beside[i], sp->name ? sp->name : "task", owner_name(c, owner) };
            if (uses_meet(c, &p.task, &p.code)) report_here(c, (const Iron_Node *)sp, &p);
        }
    }
    const Meeting runs = { (const Iron_Node *)sp, owner, sp->name ? sp->name : "task", owner_name(c, owner), false, false, NULL, true };
    check_runs(c, &runs, mine, far, mine_again);
    arrfree(mine_again);
    arrfree(c->staying);
    c->spawn = NULL;
    arrfree(c->window);
    if (lead) {
        Meeting m = { (const Iron_Node *)sp, owner, sp->name ? sp->name : "task", owner_name(c, owner), false, false, NULL, false };
        for (ptrdiff_t i = 0; i < arrlen(far); i++) arrput(mine, far[i]);
        received_beside(c, &m, t->around, false, got, mine);
    }
    arrfree(mine);
    arrfree(far);
    arrfree(got);
    arrfree(beside);
}

static bool tasks_visit(Iron_Visitor *v, Iron_Node *n) {
    Tasks *t = v->ctx;
    if (n->kind == IRON_NODE_SPAWN) check_task(t, (Iron_SpawnStmt *)n);
    if (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel) check_turns(t, (Iron_ForStmt *)n);
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) arrput(t->around, n);
    return true;
}

static void tasks_post(Iron_Visitor *v, Iron_Node *n) {
    Tasks *t = v->ctx;
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) (void)arrpop(t->around);
}

/* ── The calls of a function that has pairs ──────────────────────────────── */

typedef struct {
    Iron_BorrowFunc *fn;
    const Iron_Node *owner;    /* the function, or the lambda in it that makes the call */
    Iron_Node       *call;
    const Iron_Node *host;     /* where it is written: `call`, or what makes a block run (borrow_runs.h) */
    ptrdiff_t        placed;   /* the facts of what it runs that were placed there */
} CallSite;

typedef struct {
    Lent             *c;
    CallSite         *sites;   /* stb_ds */
    const Iron_Node **around;
    bool              runs;    /* the blocks that run count as calls */
} Calls;

static bool calls_visit(Iron_Visitor *v, Iron_Node *n) {
    Calls *k = v->ctx;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT)
        arrput(k->sites, ((CallSite){ k->c->fn, arrlast(k->around), n, n, 0 }));
    const Iron_BlockRun *runs = k->runs && k->c->blocks ? iron_borrow_runs_of(n) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(runs); i++)
        arrput(k->sites, ((CallSite){ k->c->fn, arrlast(k->around), (Iron_Node *)runs[i].run, n, 0 }));
    if (n->kind == IRON_NODE_LAMBDA) arrput(k->around, (const Iron_Node *)n);
    return true;
}

static void calls_post(Iron_Visitor *v, Iron_Node *n) {
    Calls *k = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) (void)arrpop(k->around);
}

static bool same_signature(const Iron_Node *f, const Iron_Type *t) {
    int count = f->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)f)->param_count
              : f->kind == IRON_NODE_LAMBDA    ? ((const Iron_LambdaExpr *)f)->param_count : -1;
    return count == t->func.param_count;
}

static bool names_main_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *named_there = v->ctx;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_FUNC_DECL && strcmp(sym->name, "main") == 0) *named_there = true;
    return !*named_there;
}

/* `main`, when nothing in the program names it: no function value is it. */
static bool runs_once(Lent *c, const Iron_Node *f) {
    if (f->kind != IRON_NODE_FUNC_DECL || strcmp(((const Iron_FuncDecl *)f)->name, "main") != 0) return false;
    if (c->entry == MAIN_UNREAD) {
        bool named_there = false;
        Iron_Visitor v = { &named_there, names_main_visit, NULL };
        for (int i = 0; !named_there && i < c->program->decl_count + c->program->prelude_decl_count; i++)
            if (c->program->decls[i]) iron_ast_walk(c->program->decls[i], &v);
        c->entry = named_there ? MAIN_NAMED : MAIN_UNNAMED;
    }
    return c->entry == MAIN_UNNAMED;
}

static bool has_facts(Lent *c, const Iron_Node *d) {
    return hmgeti(c->pairs, d) >= 0 || hmgeti(c->left, d) >= 0 || hmgeti(c->meets, d) >= 0;
}

/* The functions with pairs, or with tasks they leave, that the call may run
 * (stb_ds). */
static const Iron_Node **callees_of(Lent *c, const Iron_Node *call) {
    const Iron_Node **out = NULL;
    const Iron_Node *d = iron_borrow_run_block(call);
    if (!d) d = iron_borrow_call_target(c->summaries, call);
    if (d && has_facts(c, d)) {
        arrput(out, d);
        return out;
    }
    if (call->kind == IRON_NODE_METHOD_CALL) {
        /* Every method that may be the one called through an interface. */
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        const Iron_Type *t = behind(type_of(mc->object));
        if (t && t->kind == IRON_TYPE_INTERFACE && t->interface.decl && t->interface.decl->name && mc->method) {
            if (!c->methods)
                c->methods = iron_method_index_new(c->program->decls, c->program->decl_count);
            int count = 0;
            Iron_ObjectDecl **impls =
                iron_method_index_implementors(c->methods, t->interface.decl->name, &count);
            for (int i = 0; i < count; i++) {
                int n = 0;
                Iron_MethodDecl **mds = impls[i] && impls[i]->name
                    ? iron_method_index_methods(c->methods, impls[i]->name, mc->method, &n) : NULL;
                for (int k = 0; k < n; k++)
                    if (mds[k] && has_facts(c, (const Iron_Node *)mds[k]))
                        arrput(out, (const Iron_Node *)mds[k]);
            }
            return out;
        }
    }
    const Iron_Node *held = NULL;
    const Iron_Node *each = iron_borrow_element_call(call);
    if (each) {
        held = iron_borrow_function_value(each);
        if (!held) held = iron_borrow_global_callee(c->summaries, each);
    } else if (d || !iron_borrow_value_call(c->summaries, call, &held)) {
        return out;
    }
    if (held && held->kind != IRON_NODE_PARAM) {
        if (has_facts(c, held)) arrput(out, held);
        return out;
    }
    /* A function value nothing shows: any that takes as many parameters. */
    const Iron_Type *ft = each ? bare(type_of(each)) : call->kind == IRON_NODE_CALL ? bare(type_of(((const Iron_CallExpr *)call)->callee))
                                                       : iron_borrow_field_call_type(c->summaries, call);
    if (!ft || ft->kind != IRON_TYPE_FUNC) return out;
    for (ptrdiff_t i = 0; i < hmlen(c->pairs); i++)
        if (same_signature(c->pairs[i].key, ft) && !runs_once(c, c->pairs[i].key)) arrput(out, c->pairs[i].key);
    for (ptrdiff_t i = 0; i < hmlen(c->left); i++)
        if (same_signature(c->left[i].key, ft) && !runs_once(c, c->left[i].key) && hmgeti(c->pairs, c->left[i].key) < 0) arrput(out, c->left[i].key);
    for (ptrdiff_t i = 0; i < hmlen(c->meets); i++)
        if (same_signature(c->meets[i].key, ft) && !runs_once(c, c->meets[i].key) && hmgeti(c->pairs, c->meets[i].key) < 0 && hmgeti(c->left, c->meets[i].key) < 0)
            arrput(out, c->meets[i].key);
    return out;
}

/* Does the function that a method of a list runs, `each`, have the parameter
 * from the list? `reduce` gives it first what it returned for the element
 * before, or what the call starts with. */
static bool from_element(const Iron_Node *call, const Iron_Node *each, int i) {
    return each && (i > 0 || ((const Iron_MethodCallExpr *)call)->arg_count == 1);
}

/* The argument given for parameter `i` of `callee`; the receiver counts
 * when the callee declares it. For `cs.forEach(callee)` it is `cs`, of which the
 * parameter is an element (from_element). */
static const Iron_Node *argument(const Iron_Node *call, const Iron_Node *callee, const void *id, bool *element) {
    Iron_Node **args = NULL;
    int argc = 0, i = param_index(callee, id);
    const Iron_Node *each = iron_borrow_run_block(call) ? NULL : iron_borrow_element_call(call);
    *element = from_element(call, each, i);
    if (each) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        return i < 0 ? NULL : *element ? mc->object : mc->args[0];
    }
    const Iron_Node *recv = NULL;
    if (call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        args = mc->args;
        argc = mc->arg_count;
        recv = mc->object;
        if (type_receiver(recv)) {
            const Iron_MethodDecl *md = callee->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)callee : NULL;
            recv = NULL;
            if (md && !md->is_static && !md->is_init && argc > 0) {
                recv = args[0];
                args++;
                argc--;
            }
        }
    } else if (call->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)call)->args;
        argc = ((const Iron_CallExpr *)call)->arg_count;
    } else {
        args = ((const Iron_ConstructExpr *)call)->args;
        argc = ((const Iron_ConstructExpr *)call)->arg_count;
    }
    if ((const void *)callee == id) return recv;
    if (callee->kind == IRON_NODE_METHOD_DECL) {
        int first = iron_method_recv_count((const Iron_MethodDecl *)callee);
        if (i < first) return recv;
        i -= first;
    }
    return i >= 0 && i < argc ? args[i] : NULL;
}

/* What a `for` over the list `e`, or over a view of it, gives. */
static const Iron_Type *element_type(const Iron_Node *e) {
    const Iron_Type *t = behind(type_of(e));
    return t && t->kind == IRON_TYPE_ARRAY ? t->array.elem : t && t->kind == IRON_TYPE_VIEW ? t->view.elem : NULL;
}

/* A use of the callee, in the function that calls it. */
static void use_at_call(Lent *c, const Use *u, const Iron_Node *callee, const Iron_Node *call, Use **out) {
    if (!given_by_caller(callee, &u->at)) {
        arrput(*out, *u);
        return;
    }
    bool element = false;
    const Iron_Node *arg = argument(call, callee, u->at.id, &element);
    if (!arg) return;
    if (u->at.root == ROOT_CALLS && !element) {
        const Iron_Node *f = iron_borrow_function_value(arg);
        Use *does = NULL;
        if (f && f->kind == IRON_NODE_LAMBDA) {
            body_uses(c, ((const Iron_LambdaExpr *)f)->body, &does, NULL, NULL);
        } else {
            Doing d = { c, arg, &does, NULL };
            use_function_value(&d, arg);
        }
        for (ptrdiff_t i = 0; i < arrlen(does); i++) {
            does[i].span = u->span;
            does[i].text = u->text;
            does[i].at.renamed = true;
            does[i].at.by_handle = false;
            arrput(*out, does[i]);
        }
        arrfree(does);
        return;
    }
    Place *at = NULL;
    const Iron_Type *t = type_of(arg);
    int from = 0;
    if (element) {
        /* (what the list gives the function, as `for x in cs` names it) */
        t = element_type(arg);
        step_into(c, arg, (Step){ .kind = STEP_ITEM }, 0, &at);
        from = is_pointer(t) && (u->at.n ? u->at.step[0].kind == STEP_THROUGH : u->at.open);
        if (from || is_shared(t)) {
            Place *obj = NULL;
            for (ptrdiff_t i = 0; i < arrlen(at); i++) through(c, at[i], t, 0, &obj);
            arrfree(at);
            at = obj;
        }
    } else if (is_pointer(t) && (u->at.n ? u->at.step[0].kind == STEP_THROUGH : u->at.open)) {
        pointed_to(c, arg, false, 0, &at);
        from = 1;
    } else {
        places_of(c, arg, 0, &at);
        if (is_shared(t)) {
            /* a handle given where the function has the object */
            Place *obj = NULL;
            for (ptrdiff_t i = 0; i < arrlen(at); i++) through(c, at[i], t, 0, &obj);
            arrfree(at);
            at = obj;
        }
    }
    for (int k = from; k < u->at.n; k++) {
        const Step *st = &u->at.step[k];
        Place *next = NULL;
        for (ptrdiff_t i = 0; i < arrlen(at); i++) {
            if (st->kind == STEP_THROUGH && at[i].root == ROOT_LOCAL) {
                follow_local(c, at[i].id, st->to, 0, &next);
            } else if (st->kind == STEP_THROUGH && at[i].root == ROOT_GLOBAL &&
                       follow_global(c, at[i].id, st->to, 0, &next)) {
            } else {
                add_step(&at[i], *st);
                if (st->kind == STEP_THROUGH) at[i].by_pointer = true;
                arrput(next, at[i]);
            }
        }
        arrfree(at);
        at = next;
    }
    for (ptrdiff_t i = 0; i < arrlen(at); i++) {
        if (!lent_place(&at[i])) continue;
        Use v = *u;
        v.at = at[i];
        v.at.renamed = true;
        v.at.by_handle = false;
        if (u->at.open) v.at.open = true;
        arrput(*out, v);
    }
    arrfree(at);
}

/* May the argument be what the parameter is declared to take? Asked of a
 * function that is known by the number of its parameters alone. */
static bool takes_kind(const Iron_Type *given, const Iron_Node *param) {
    const Iron_Type *a = bare(given), *p = param->kind == IRON_NODE_PARAM ? bare(((const Iron_Param *)param)->resolved_type) : NULL;
    return !a || !p || a->kind == p->kind;
}

/* What the function given as `arg` does, for a use `u` of the callee that says
 * it does something: what it takes out of a channel (`takes`), or what it uses.
 * With the locks that it takes itself. */
static void given_function(Lent *c, const Use *u, const Iron_Node *arg, Use **out) {
    ptrdiff_t from = arrlen(*out);
    Doing d = { c, arg, out, NULL };
    const Iron_Node *f = iron_borrow_function_value(arg);
    if (u->at.takes) {
        bool by_var = false;
        const Iron_Node **values = function_values(c, arg, &by_var);
        for (ptrdiff_t k = 0; k < arrlen(values); k++) {
            /* (a lambda that a global holds has a summary) */
            if (values[k]->kind == IRON_NODE_LAMBDA && !iron_borrow_summary_of(c->summaries, values[k])) {
                ptrdiff_t first = arrlen(*out);
                read_lambda(c, values[k], out);
                for (ptrdiff_t i = arrlen(*out) - 1; i >= first; i--)
                    if ((*out)[i].at.runs) arrdel(*out, i);
                continue;
            }
            ptrdiff_t first = arrlen(*out);
            if (values[k]->kind == IRON_NODE_PARAM) taken_by_param(&d, values[k]);
            else taken_by_function(&d, values[k]);
            /* (the locks around the call are held by no task of the callee) */
            for (ptrdiff_t i = first; i < arrlen(*out); i++) (*out)[i].locks = NULL;
        }
        arrfree(values);
    } else if (f && f->kind == IRON_NODE_LAMBDA) {
        Use *does = NULL, *far = NULL, *got = NULL;
        body_uses(c, ((const Iron_LambdaExpr *)f)->body, &does, &far, &got);
        runs_too(&got, &does);
        for (ptrdiff_t i = 0; i < arrlen(does); i++) {
            does[i].at.renamed = true;
            does[i].at.by_handle = false;
            arrput(*out, does[i]);
        }
        for (ptrdiff_t i = 0; i < arrlen(far); i++) arrput(*out, far[i]);
        arrfree(does);
        arrfree(far);
        arrfree(got);
    } else {
        use_running(&d, arg);
        for (ptrdiff_t i = from; i < arrlen(*out); i++) {
            (*out)[i].at.renamed = true;
            (*out)[i].at.by_handle = false;
            (*out)[i].locks = NULL;
        }
    }
    for (ptrdiff_t i = from; i < arrlen(*out); i++) {
        (*out)[i].span = u->span;
        (*out)[i].text = u->text;
    }
}

/* A use of the callee that is reached from its parameter `param` (NULL: from
 * none), where the call gives it `arg`. */
static void given_as(Lent *c, const Use *u, const Iron_Node *param, const Iron_Node *callee, const Iron_Node *call,
                     Use **out) {
    if (!param || param_index(callee, param) < 0) {
        arrput(*out, *u);
        return;
    }
    bool element = false;
    const Iron_Node *arg = argument(call, callee, param, &element);
    if (!arg || (!iron_borrow_run_block(call) && !iron_borrow_call_target(c->summaries, call) &&
                 !takes_kind(element ? element_type(arg) : type_of(arg), param)))
        return;
    if (u->at.root == ROOT_CALLS && !element) {
        given_function(c, u, arg, out);
        return;
    }
    if (u->at.root != ROOT_SHARED) {
        if (u->at.root != ROOT_CALLS) use_at_call(c, u, callee, call, out);
        /* (one of a list of functions: nothing shows which) */
        else if (!u->at.takes)
            arrput(*out, ((Use){ .at = { .root = ROOT_ANY, .name = "a function value", .by_value = true }, .write = true,
                                 .span = u->span, .text = u->text }));
        return;
    }
    const Iron_Ident *id = root_ident(arg);
    const Iron_Symbol *sym = id ? id->resolved_sym : NULL;
    if (sym && sym->sym_kind == IRON_SYM_FUNCTION) return;   /* (its name holds no object) */
    const Iron_Node *global = sym && is_global(sym->decl_node) ? sym->decl_node : NULL;
    Use v = *u;
    v.at = (Place){ .root = ROOT_SHARED, .id = u->at.id, .type = u->at.type, .name = id ? id->name : u->at.name,
                    .base = sym, .from = sym, .from_value = id ? NULL : arg, .open = true, .renamed = true,
                    .by_pointer = true, .by_handle = true, .of_global = global != NULL, .fresh_in = c->fn,
                    .under = u->at.under };
    arrput(*out, v);
}

/* ... with the locks that are the same ones there: one that the callee was
 * given is the caller's, and another run of the callee has other locals. What a
 * function that is given does is also under the locks it takes. `one_run`: both
 * sides are of this call, where a local around a lambda is one lock. */
static void given_at_call(Lent *c, const Use *u, const Iron_Node *param, const Iron_Node *callee, const Iron_Node *call,
                          bool one_run, Use **out) {
    ptrdiff_t from = arrlen(*out);
    given_as(c, u, param, callee, call, out);
    const Iron_Symbol **there = NULL;
    for (ptrdiff_t k = 0; k < arrlen(u->locks); k++) {
        const Iron_Symbol *lock = u->locks[k];
        const Iron_Node *d = lock->decl_node;
        if (d && param_index(callee, d) >= 0) {
            bool element = false;
            const Iron_Node *arg = argument(call, callee, d, &element);
            lock = arg && !element && arg->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)arg)->resolved_sym : NULL;
            if (!lock || lock->is_mutable || !one_lock(c, lock->decl_node)) continue;
        } else if (!is_global(d) && (callee->kind != IRON_NODE_LAMBDA || !d || inside(d->span, callee->span) || !one_lock(c, d))) {
            continue;
        }
        arrput(there, lock);
    }
    bool own = u->at.root == ROOT_CALLS && param && param_index(callee, param) >= 0, element = false;
    const Iron_Node *f = own ? argument(call, callee, param, &element) : NULL;
    f = f && !element ? iron_borrow_function_value(f) : NULL;
    for (ptrdiff_t i = from; i < arrlen(*out); i++) {
        const Iron_Symbol **kept = NULL;
        for (ptrdiff_t k = 0; k < arrlen(there); k++) arrput(kept, there[k]);
        for (ptrdiff_t k = 0; own && k < arrlen((*out)[i].locks); k++) {
            const Iron_Node *d = (*out)[i].locks[k]->decl_node;
            if (one_lock(c, d) || (one_run && d && f && !inside(d->span, f->span))) arrput(kept, (*out)[i].locks[k]);
        }
        (*out)[i].locks = kept;
        if (kept) arrput(c->lock_lists, kept);
    }
    arrfree(there);
}

static void report_meet(Lent *c, const CallSite *site, const Meet *m, const char *given, bool every) {
    const Iron_Node *call = site->call;
    if (hmgeti(c->reported, call) >= 0 || reported_in(c, site->host->span) || diagnosed_in(c, site->host->span)) return;
    hmput(c->reported, call, 1);
    const Use *task = m->task_got ? &m->got : &m->other, *code = m->task_got ? &m->other : &m->got;
    char msg[640], who[240], other[240];
    if (m->turns) snprintf(who, sizeof(who), "a turn of the parallel `for` in `%s`", m->origin);
    else snprintf(who, sizeof(who), "task `%s` of `%s`", m->task_name, m->origin);
    snprintf(msg, sizeof(msg), "`%s` is given here as `%s`, and `%s` may take the same object out of a channel: %s %s it while "
             "%s %s it", given, m->other.text, m->got.text, who, task->write ? "writes" : "reads",
             m->turns ? "another turn" : m->again ? "another run of it" : "the code beside it", code->write ? "writes" : "reads");
    if (!m->param)
        snprintf(msg, sizeof(msg), "`%s` is given here, and `%s` may take an object out of it that is also `%s`: %s %s it while "
                 "%s %s it", given, m->got.text, m->other.text, who, task->write ? "writes" : "reads",
                 m->turns ? "another turn" : m->again ? "another run of it" : "the code beside it", code->write ? "writes" : "reads");
    if (!m->param && m->got.at.takes)
        snprintf(msg, sizeof(msg), "the function given here as `%s` may take an object out of `%s` that is also `%s`: %s %s it "
                 "while %s %s it", m->got.text, given, m->other.text, who, task->write ? "writes" : "reads",
                 m->turns ? "another turn" : m->again ? "another run of it" : "the code beside it", code->write ? "writes" : "reads");
    snprintf(other, sizeof(other), "`%s` is %s here at the same time", m->other.text, m->other.write ? "written" : "read");
    (every ? iron_borrow_violation_always : iron_borrow_violation_labeled)(
        c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, site->host->span, keep(c, msg), "given here",
        m->other.span, keep(c, other),
        "give the call an object that is not on the channel, or share the object as a `Mutex` or an atomic");
}

/* Is every task the function starts over when it returns? */
static bool ends_its_tasks(Lent *c, const Iron_Node *callee) {
    const Iron_BorrowSummary *s = callee->kind == IRON_NODE_LAMBDA ? NULL : iron_borrow_summary_of(c->summaries, callee);
    return s && !s->detaches && !s->declared;
}

/* What the callee compares an object of its caller with. */
static void place_meets(Lent *c, const CallSite *site, const Iron_Node *callee) {
    ptrdiff_t at = hmgeti(c->meets, callee);
    ptrdiff_t count = at < 0 ? 0 : arrlen(c->meets[at].value);
    arrfree(c->staying);
    c->spawn = ends_its_tasks(c, callee) && site->host == site->call ? site->call : NULL;
    for (ptrdiff_t i = 0; i < count; i++) {
        /* (the table may move when the caller gains one) */
        Meet m = c->meets[hmgeti(c->meets, callee)].value[i];
        Use *got = NULL, *other = NULL;
        given_at_call(c, &m.got, m.channel, callee, site->call, true, &got);
        given_at_call(c, &m.other, m.param, callee, site->call, true, &other);
        for (ptrdiff_t x = 0; x < arrlen(got); x++)
            for (ptrdiff_t y = 0; y < arrlen(other); y++) {
                if (!may_be_given(c, &got[x], &other[y])) continue;
                Meeting in = { site->call, site->owner, m.task_name, m.origin, m.turns, m.locks_seen, NULL, m.again };
                if (got[x].at.root != ROOT_CALLS && other[y].at.root != ROOT_CALLS && received_meets(c, &got[x], &other[y])) {
                    const Place *given = m.param ? &other[y].at : &got[x].at;
                    if (!channel_of_caller(c, &in, &got[x], &other[y], m.task_got))
                        report_meet(c, site, &m, given->name ? given->name : "a value",
                                    m.turns && in_every_build(c, m.locks_seen, &got[x]));
                    continue;
                }
                meet(c, &in, &got[x], &other[y], m.task_got);
            }
        arrfree(got);
        arrfree(other);
    }
    arrfree(c->staying);
    c->spawn = NULL;
}

/* The function, and the lambdas and the tasks between it and `n` (stb_ds). */
static Iron_Node **around_of(Lent *c, const Iron_Node *n) {
    Iron_Node **in = NULL, **out = NULL;
    for (Iron_Node *p = parent_of(c, n); p; p = parent_of(c, p))
        if (p->kind == IRON_NODE_LAMBDA || p->kind == IRON_NODE_SPAWN) arrput(in, p);
    arrput(out, (Iron_Node *)c->fn->decl);
    for (ptrdiff_t i = arrlen(in) - 1; i >= 0; i--) arrput(out, in[i]);
    arrfree(in);
    return out;
}

/* The tasks that the callee leaves running are, for the caller, started by the
 * call. */
static void place_left(Lent *c, const CallSite *site, const Iron_Node *callee) {
    ptrdiff_t at = hmgeti(c->left, callee);
    if (at < 0) return;
    ptrdiff_t count = arrlen(c->left[at].value);
    Iron_Node **around = around_of(c, site->host);
    for (int by_result = 0; by_result < 2; by_result++) {
        Use *got = NULL, *mine = NULL;
        Meeting m = { site->call, site->owner, NULL, NULL, false, false,
                      site->host == site->call && iron_borrow_element_call(site->call) ? callee : NULL, false };
        for (ptrdiff_t i = 0; i < count; i++) {
            Left l = c->left[hmgeti(c->left, callee)].value[i];
            if (l.by_result != (by_result == 1)) continue;
            given_at_call(c, &l.use, l.param, callee, site->call, false, l.received ? &got : &mine);
            m.task_name = l.task_name;
            m.origin = l.origin;
        }
        received_beside(c, &m, around, by_result == 1, got, mine);
        arrfree(got);
        arrfree(mine);
    }
    arrfree(around);
}

/* The block of the guard that holds `lock` around `at`, and the call that takes
 * it: see locks_at. */
static const Iron_Node *guard_block(Lent *c, const Iron_Node *at, const Iron_Symbol *lock, const Iron_Node **takes) {
    const Iron_Node *child = at;
    for (const Iron_Node *p = parent_of(c, at); p; child = p, p = parent_of(c, p)) {
        if (p->kind == IRON_NODE_LAMBDA || p->kind == IRON_NODE_SPAWN) break;
        const Iron_Block *b = p->kind == IRON_NODE_BLOCK ? (const Iron_Block *)p : NULL;
        for (int i = 0; b && i < b->stmt_count && b->stmts[i] != child; i++) {
            const Iron_Node *st = b->stmts[i];
            const Iron_Node *init = st && st->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)st)->init : NULL;
            const Iron_Node *of = init && init->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)init)->object : NULL;
            if (!of || of->kind != IRON_NODE_IDENT || ((const Iron_Ident *)of)->resolved_sym != lock) continue;
            *takes = init;
            return p;
        }
    }
    return NULL;
}

/* Those of `held`, the locks held around the call `n`, whose guards end after
 * the tasks that it leaves (stb_ds): `val w = bg(c)  await w` under one guard. */
static const Iron_Symbol **held_to_the_end(Lent *c, const Iron_Node *n, const Iron_Symbol *const *held, bool by_result) {
    const Iron_Symbol **kept = NULL;
    Iron_Node **around = around_of(c, n), **nodes = NULL;
    bool handed = false;
    /* (The handle was made under the guards, and ends before them, in a local or as
     * what a statement leaves. Its end waits for the task, 7.1.) */
    const Iron_Node *in = parent_of(c, n);
    if (by_result && ((in && in->kind == IRON_NODE_BLOCK) || handle_ends_here(c, n, arrlast(around)))) {
        for (ptrdiff_t k = 0; k < arrlen(held); k++) arrput(kept, held[k]);
        arrfree(around);
        if (kept) arrput(c->lock_lists, kept);
        return kept;
    }
    bool left = iron_borrow_start_window(c->fn, c->program, c->summaries, c->arena, c->cancel, around, n, by_result, &handed,
                                         &nodes, NULL, NULL, NULL);
    for (ptrdiff_t k = 0; !left && k < arrlen(held); k++) {
        const Iron_Node *takes = NULL, *block = guard_block(c, n, held[k], &takes);
        bool over = block != NULL;
        for (ptrdiff_t i = 0; over && i < arrlen(nodes); i++) {
            const Iron_Node *p = nodes[i];
            if (p == takes) over = false;   /* (the next round of a loop) */
            else if (!parent_of(c, p)) over = inside(p->span, block->span);
            else while (p && p != block) p = parent_of(c, p);
            over = over && p;
        }
        if (over) arrput(kept, held[k]);
    }
    arrfree(nodes);
    arrfree(around);
    if (kept) arrput(c->lock_lists, kept);
    return kept;
}

/* What the tasks do that the call `n` leaves running, when a lock is held
 * around the call: its guard ends and they run on, so the lock is not theirs
 * (#4028). With no lock there the summary of the callee says as much. */
static void left_uses(Lent *c, const Iron_Node *n, Use **out, Use **got) {
    const Iron_Symbol **around = c->after ? locks_at(c, n, false) : NULL;
    if (!around) return;
    /* (A guard of `read()` orders what only reads.) */
    const Iron_Symbol **written = locks_at(c, n, true);
    const Iron_Node **run = callees_of(c, n);
    for (ptrdiff_t r = 0; r < arrlen(run); r++) {
        ptrdiff_t at = hmgeti(c->left, run[r]);
        for (ptrdiff_t i = 0; at >= 0 && i < arrlen(c->left[at].value); i++) {
            const Left l = c->left[at].value[i];
            Use **to = l.received ? got : out;
            ptrdiff_t first = arrlen(*to);
            given_at_call(c, &l.use, l.param, run[r], n, false, to);
            ptrdiff_t known = hmgeti(c->held, n);
            GuardsAt held = known >= 0 ? c->held[known].value : (GuardsAt){ 0 };
            if (!held.asked[l.by_result]) {
                held.locks[l.by_result] = held_to_the_end(c, n, around, l.by_result);
                held.asked[l.by_result] = true;
                hmput(c->held, n, held);
            }
            const Iron_Symbol **more = held.locks[l.by_result];
            for (ptrdiff_t k = first; k < arrlen(*to); k++) {
                Use *u = &(*to)[k];
                u->span = n->span;
                const Iron_Symbol **both = NULL;
                for (ptrdiff_t j = 0; j < arrlen(u->locks); j++) arrput(both, u->locks[j]);
                for (ptrdiff_t j = 0; j < arrlen(more); j++) {
                    bool orders = !u->write;
                    for (ptrdiff_t w = 0; !orders && w < arrlen(written); w++) orders = written[w] == more[j];
                    if (orders) arrput(both, more[j]);
                }
                u->locks = both;
                if (both) arrput(c->lock_lists, both);
            }
        }
    }
    arrfree(run);
}

static ptrdiff_t facts_of(Lent *c, const Iron_Node *d) {
    ptrdiff_t l = hmgeti(c->left, d), m = hmgeti(c->meets, d);
    return (l < 0 ? 0 : arrlen(c->left[l].value)) + (m < 0 ? 0 : arrlen(c->meets[m].value));
}

static bool tasks_visit(Iron_Visitor *v, Iron_Node *n);
static void tasks_post(Iron_Visitor *v, Iron_Node *n);

static void check_tasks(Lent *c, Iron_BorrowFunc *fn) {
    enter_function(c, fn);
    Tasks t = { c, NULL };
    arrput(t.around, (Iron_Node *)fn->decl);
    Iron_Visitor v = { &t, tasks_visit, tasks_post };
    iron_ast_walk((Iron_Node *)fn->decl, &v);
    arrfree(t.around);
}

/* The functions that hold a lock around a call that leaves a task are read
 * again, now that it is known what the task does. */
static void check_after(Lent *c, const CallSite *sites) {
    c->after = true;
    for (ptrdiff_t s = 0, next; s < arrlen(sites) && !cancelled(c); s = next) {
        bool held = false;
        for (next = s; next < arrlen(sites) && sites[next].fn == sites[s].fn; next++) {
            if (held) continue;
            const Iron_Node **run = callees_of(c, sites[next].call);
            bool leaves = false;
            for (ptrdiff_t r = 0; !leaves && r < arrlen(run); r++) leaves = hmgeti(c->left, run[r]) >= 0;
            arrfree(run);
            if (!leaves) continue;
            if (c->fn != sites[s].fn) enter_function(c, sites[s].fn);
            held = locks_at(c, sites[next].call, false) != NULL;
        }
        if (!held) continue;
        check_tasks(c, sites[s].fn);
        for (ptrdiff_t i = s; i < next; i++) {
            const Iron_Node **run = callees_of(c, sites[i].call);
            for (ptrdiff_t r = 0; r < arrlen(run); r++) place_left(c, &sites[i], run[r]);
            arrfree(run);
        }
    }
    c->after = false;
}

/* Places the pairs of what each call runs, until no function gains one. */
static void check_calls(Lent *c) {
    Calls k = { c, NULL, NULL, c->fact_count > 0 };
    for (int u = 0; u < c->result->count; u++) {
        Iron_BorrowFunc *fn = &c->result->funcs[u];
        if (fn->stamp == IRON_BORROW_STAMP_FOREIGN || fn->library) continue;
        if (k.runs && c->blocks) enter_function(c, fn);   /* (reads the blocks that run in it) */
        c->fn = fn;
        arrput(k.around, fn->decl);
        Iron_Visitor v = { &k, calls_visit, calls_post };
        iron_ast_walk((Iron_Node *)fn->decl, &v);
        (void)arrpop(k.around);
    }
    c->fn = NULL;
    arrfree(k.around);
    int before = -1;
    while (before != c->pair_count + c->fact_count && !cancelled(c)) {
        before = c->pair_count + c->fact_count;
        for (ptrdiff_t s = 0; s < arrlen(k.sites); s++) {
            CallSite *site = &k.sites[s];
            const Iron_Node **run = callees_of(c, site->call);
            if (arrlen(run)) enter_function(c, site->fn);
            ptrdiff_t facts = 0;
            for (ptrdiff_t r = 0; r < arrlen(run); r++) facts += facts_of(c, run[r]);
            for (ptrdiff_t r = 0; facts != site->placed && r < arrlen(run); r++) {
                place_meets(c, site, run[r]);
                place_left(c, site, run[r]);
            }
            site->placed = facts;
            for (ptrdiff_t r = 0; r < arrlen(run); r++) {
                /* (the list may grow, and move, when the caller is the callee) */
                if (hmgeti(c->pairs, run[r]) < 0) continue;
                ptrdiff_t count = arrlen(c->pairs[hmgeti(c->pairs, run[r])].value);
                for (ptrdiff_t i = 0; i < count; i++) {
                    Pair p = c->pairs[hmgeti(c->pairs, run[r])].value[i];
                    Use *a = NULL, *b = NULL;
                    use_at_call(c, &p.task, run[r], site->call, &a);
                    use_at_call(c, &p.code, run[r], site->call, &b);
                    for (ptrdiff_t x = 0; x < arrlen(a); x++) {
                        for (ptrdiff_t y = 0; y < arrlen(b); y++) {
                            Pair q = { a[x], b[y], p.task_name, p.origin };
                            bool met = false;
                            (void)place_pair(c, site->owner, &q, &met);
                            if (met) report_call(c, site->call, &p, &q);
                        }
                    }
                    arrfree(a);
                    arrfree(b);
                }
            }
            arrfree(run);
        }
        /* (What that finds may be for the callers.) */
        if (before == c->pair_count + c->fact_count && hmlen(c->left)) check_after(c, k.sites);
    }
    arrfree(k.sites);
}

static bool has_task_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = v->ctx;
    if (n->kind == IRON_NODE_SPAWN || (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel)) *found = true;
    return !*found;
}

/* A function of a library has no body here. Its stub says which parameters
 * it gives to a task and which it writes, not in what order: any of the
 * one may be beside any of the other (`task(q), writes(b)`). */
static void library_pairs(Lent *c, const Iron_BorrowFunc *fn) {
    const Iron_Node *d = fn->decl;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, d);
    Iron_Node **params = d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->params
                                                       : ((const Iron_MethodDecl *)d)->params;
    int count = d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->param_count
                                               : ((const Iron_MethodDecl *)d)->param_count;
    Use *given = NULL;   /* one of each parameter that is lent, `exact` for one a task has */
    for (int i = 0; s && i < count; i++) {
        const Iron_Param *pm = (const Iron_Param *)params[i];
        const Iron_BorrowParamSummary *ps = iron_borrow_summary_param(s, iron_borrow_summary_slot(s, d, i));
        const Iron_Type *t = pm->resolved_type;
        bool write = pm->is_var || pm->is_mut_receiver || (is_shared(t) && ps && ps->writes) ||
                     (bare(t) && bare(t)->kind == IRON_TYPE_VIEW && bare(t)->view.is_mut);
        if (!ps || !t || t->kind == IRON_TYPE_FUNC || iron_sync_type(behind(t)) || (!write && own_copy(t, true)))
            continue;
        Place at = { .root = ROOT_PARAM, .id = pm, .name = pm->name, .open = true };
        arrput(given, ((Use){ .at = at, .write = write, .exact = ps->task.line != 0, .span = pm->span,
                              .text = pm->name }));
    }
    for (ptrdiff_t i = 0; i < arrlen(given); i++) {
        if (!given[i].exact) continue;
        Pair p = { .task = given[i], .origin = fn->name };
        p.task.exact = false;
        for (ptrdiff_t k = 0; k < arrlen(given); k++) {
            p.code = given[k];
            p.code.exact = false;
            if (k != i && (p.task.write || p.code.write)) (void)add_pair(c, d, &p);
        }
        for (int g = 0; g < s->written_global_count; g++) {
            const Iron_BorrowGlobal *w = &s->written_globals[g];
            if (!w->decl) continue;
            p.code = (Use){ .at = { .root = ROOT_GLOBAL, .id = w->decl, .name = w->name, .open = true },
                            .write = true, .span = w->decl->span, .text = w->name };
            (void)add_pair(c, d, &p);
        }
    }
    arrfree(given);
}

void iron_borrow_lent_check(Iron_Program *program, Iron_BorrowResult *result, Iron_Arena *arena,
                            Iron_DiagList *diags, const _Atomic bool *cancel_flag) {
    if (!program || !result || !result->summaries) return;
    Lent c = { .program = program, .result = result, .summaries = result->summaries, .arena = arena,
               .diags = diags, .cancel = cancel_flag, .blocks = iron_borrow_operand_any_blocks() };
    for (int u = 0; u < result->count && !cancelled(&c); u++) {
        Iron_BorrowFunc *fn = &result->funcs[u];
        if (fn->library && (fn->decl->kind == IRON_NODE_FUNC_DECL || fn->decl->kind == IRON_NODE_METHOD_DECL))
            library_pairs(&c, fn);
        if (fn->stamp == IRON_BORROW_STAMP_FOREIGN || fn->library) continue;
        bool found = false;
        Iron_Visitor pre = { &found, has_task_visit, NULL };
        iron_ast_walk((Iron_Node *)fn->decl, &pre);
        if (!found) continue;
        check_tasks(&c, fn);
    }
    if ((c.pair_count || c.fact_count) && !cancelled(&c)) check_calls(&c);
    if (c.hidden) iron_borrow_hidden_table(program, false);
    hmfree(c.parents);
    hmfree(c.block_reads);
    hmfree(c.reported);
    hmfree(c.written);
    arrfree(c.by_values);
    arrfree(c.staying);
    hmfree(c.made);
    arrfree(c.written_names);
    hmfree(c.copied);
    hmfree(c.keeping);
    arrfree(c.following);
    arrfree(c.lambdas_read);
    forget_followed(&c);
    iron_method_index_free(c.methods);
    for (ptrdiff_t i = 0; i < hmlen(c.pairs); i++) arrfree(c.pairs[i].value);
    hmfree(c.pairs);
    for (ptrdiff_t i = 0; i < hmlen(c.left); i++) arrfree(c.left[i].value);
    hmfree(c.left);
    for (ptrdiff_t i = 0; i < hmlen(c.meets); i++) arrfree(c.meets[i].value);
    hmfree(c.meets);
    for (ptrdiff_t i = 0; i < arrlen(c.lock_lists); i++) arrfree(c.lock_lists[i]);
    arrfree(c.lock_lists);
    hmfree(c.held);
}
