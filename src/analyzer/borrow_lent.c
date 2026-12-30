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
#include "analyzer/borrow_receiver.h"
#include "analyzer/borrow_runs.h"
#include "analyzer/borrow_stub.h"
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
    bool             by_global; /* ROOT_SHARED: what a global leads to, for the callee that names it */
    const Iron_Node *global;   /* ROOT_SHARED: the global `name` whose handle this is */
    bool             unnamed;  /* ROOT_SHARED: whose handle it is was not followed */
    bool             by_value;  /* ROOT_ANY: a function value */
    bool             by_handle; /* ROOT_SHARED: written with a handle, not a pointer into the object */
    bool             itself;   /* ROOT_SHARED: the object of the handle, not one that it leads to */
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
    bool             by_tier;  /* a write only because nothing promises that it is none */
    bool             beyond;   /* of what an object given to a call leads to: known by the type alone */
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
typedef struct { const Iron_Node *key; Iron_Node *value; } ParentOf;
typedef struct { const Iron_Node *key; int value; } NodeSet;

/* What a local was found to hold, so it is read off the body once. */
typedef struct {
    const Iron_Symbol *sym;
    const Iron_Type   *to;
    const Iron_Node   *task, *scope;
    Place             *places;   /* stb_ds */
} Followed;

/* A write by a call of what a global shares, or, where `param` is set, of
 * what the function that parameter is (or holds) returns. */
typedef struct {
    Iron_BorrowGlobal  global;
    const Iron_Node   *param;
    bool               within;
} GivenWrite;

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
    /* What each call of it writes of what globals share, when the call is
     * given a function (#3699). */
    struct GivenWrites { const Iron_Node *key; GivenWrite *value; } *given;
    bool                        given_built;
    /* The body whose locals are followed: the function's, or that of another
     * one that stores in a global. */
    const Iron_Node            *scope;
    bool                        blocks;      /* the program has `drop` or `copy` blocks */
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
    NodeSet                    *reported;
    NodeSet                    *written;     /* globals some function writes */
    Iron_BorrowGlobal          *written_names; /* stb_ds: the same, by name */
    bool                        written_built;
    /* Globals a function or a lambda used as a value may touch: those a
     * function value nothing shows may reach (#3673). */
    struct ValueGlobal { Iron_BorrowGlobal g; bool write; } *by_values;   /* stb_ds */
    bool                        by_values_built;
    NodeSet                    *staying;     /* the local of a new object -> 1: no global leads to it, 2: one may */
    const Iron_Node            *spawn;       /* the task whose pairs are placed, or NULL */
    Iron_Node                 **window;      /* stb_ds: what runs while it may */
    NodeSet                    *deep;        /* the local -> 1: all that it leads to is its own, 2: it may not be */
    NodeSet                    *made;        /* `val a = f()`, or `f()` -> 1: `f` returns a new object, 2: it may not */
    NodeSet                    *copied;      /* globals whose handle gets another name */
    bool                        copied_built;
    NodeSet                    *shown;       /* a function -> 4, and UNSHOWN_* of what its summary may lack */
    int                         handles;     /* 1: what is written behind handles was asked of every function, 2: not */
    bool                        hidden;
    const Iron_Symbol        ***lock_lists;  /* stb_ds: every `Use.locks`, to free */
} Lent;

static bool leads_to_handle(Lent *c, const Iron_Type *t, bool functions, const void ***seen, int depth);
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
    if (a->root != b->root || a->id != b->id || a->n != b->n || a->open != b->open || a->fresh != b->fresh || a->local != b->local)
        return false;
    if (a->root == ROOT_SHARED && a->type != b->type && !same_type(a->type, b->type)) return false;
    if (a->unnamed != b->unnamed || a->by_global != b->by_global || a->itself != b->itself || global_of(a) != global_of(b))
        return false;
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
        Place q = { .root = ROOT_SHARED, .name = p.name, .type = behind(t),
                    .id = shared_decl(behind(t)),
                    .fresh = fresh_local(c, sym), .local = sym, .fresh_in = c->fn,
                    .global = p.root == ROOT_GLOBAL && p.n == 0 ? p.id : NULL,
                    .renamed = p.renamed, .base = p.base, .by_pointer = true,
                    .by_handle = true, .itself = true };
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
        through(c, (Place){ .root = ROOT_LOCAL, .name = nameless_text(c, e) }, t, depth, out);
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

static void forget_given(Lent *c) {
    for (ptrdiff_t i = 0; i < hmlen(c->given); i++) arrfree(c->given[i].value);
    hmfree(c->given);
    c->given_built = false;
}

static void enter_function(Lent *c, Iron_BorrowFunc *fn) {
    if (c->fn == fn) return;
    hmfree(c->parents);
    hmfree(c->block_reads);
    forget_followed(c);
    forget_given(c);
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

/* The objects behind every handle that can be reached from a value of the
 * type, through handles, pointers and what an interface value may be. What
 * a lock holds is reached under the lock, and a function value a task runs
 * was held to what a task may do. */
static void objects_in(Lent *c, const Iron_Type *t, Iron_TypeSeen *seen, const Iron_Type ***out, int depth) {
    t = bare(t);
    if (!t || depth > 64) return;
    switch ((int)t->kind) {
        case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC:
            object_read(t, out);
            objects_in(c, behind(t), seen, out, depth + 1);
            return;
        case IRON_TYPE_PTR:   objects_in(c, t->ptr.pointee, seen, out, depth + 1); return;
        case IRON_TYPE_VIEW:  objects_in(c, t->view.elem, seen, out, depth + 1); return;
        case IRON_TYPE_ARRAY: objects_in(c, t->array.elem, seen, out, depth + 1); return;
        /* What it returns when it is called. */
        case IRON_TYPE_FUNC:  objects_in(c, t->func.return_type, seen, out, depth + 1); return;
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
            if (!od || iron_sync_type(t) || !iron_type_enter(seen, t)) return;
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
        p.by_handle = !p.by_global;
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
                (Place){ .name = d->text, .base = id ? id->resolved_sym : NULL });
        d->text = NULL;
    }
    arrfree(reads);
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

/* A summary says what was found, and some uses of an object are not looked
 * for. Where a function, or one it runs, has such code, that nothing is said
 * is no answer: of what it writes, of what it reads. */
#define UNSHOWN_WRITES 1
#define UNSHOWN_READS  2
#define UNSHOWN_ALL    (UNSHOWN_WRITES | UNSHOWN_READS)

typedef struct {
    Lent             *c;
    const Iron_Node **run;    /* stb_ds: the function, and those it may run */
    NodeSet          *had;
    int               lacks;  /* UNSHOWN_* */
} Shown;

static void shown_add(Shown *w, const Iron_Node *d) {
    if (!d || hmgeti(w->had, d) >= 0) return;
    hmput(w->had, d, 1);
    ptrdiff_t at = hmgeti(w->c->shown, d);
    if (at >= 0) w->lacks |= w->c->shown[at].value & UNSHOWN_ALL;
    else arrput(w->run, d);
}

static bool leads(Lent *c, const Iron_Type *t) {
    const void **seen = NULL;
    bool is = t && leads_to_handle(c, t, false, &seen, 0);
    arrfree(seen);
    return is;
}


static bool shown_visit(Iron_Visitor *v, Iron_Node *n) {
    Shown *w = v->ctx;
    Lent *c = w->c;
    if (w->lacks == UNSHOWN_ALL) return false;
    const Iron_BorrowSummaries *table = c->summaries;
    bool call = n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT;
    /* (a type that names a pointer is no expression) */
    bool value = call || n->kind == IRON_NODE_IDENT || n->kind == IRON_NODE_FIELD_ACCESS || n->kind == IRON_NODE_INDEX ||
                 n->kind == IRON_NODE_UNARY || n->kind == IRON_NODE_AWAIT;
    const Iron_Type *t = value ? behind(type_of(n)) : NULL, *own = value ? bare(type_of(n)) : NULL;
    if (own && own->kind == IRON_TYPE_PTR && own->ptr.is_unchecked) w->lacks = UNSHOWN_ALL;
    /* A handle that comes out of a lock, a channel or a task is not followed
     * to what was put there. */
    if (t && t->kind == IRON_TYPE_OBJECT && iron_sync_type(t) && leads(c, t->object.elem)) w->lacks = UNSHOWN_ALL;
    if (n->kind == IRON_NODE_AWAIT && leads(c, type_of(n))) w->lacks = UNSHOWN_ALL;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION) shown_add(w, sym->decl_node);
    }
    if (call) {
        const Iron_Node *held = NULL, *target = iron_borrow_call_target(table, n);
        const Iron_Node *recv = iron_call_receiver(n, target);
        const Iron_Type *rt = recv ? iron_receiver_type(type_of(recv)) : NULL;
        if (target) {
            shown_add(w, target);
        } else if (iron_borrow_value_call(table, n, &held) && !(held && held->kind == IRON_NODE_LAMBDA)) {
            w->lacks |= UNSHOWN_WRITES;
            /* `f().v`: the object is one that `f` had. */
            if (!(held && held->kind == IRON_NODE_FUNC_DECL) && leads(c, type_of(n))) w->lacks |= UNSHOWN_READS;
        }
        /* (which method runs is not in the call) */
        if (rt && (rt->kind == IRON_TYPE_INTERFACE || rt->kind == IRON_TYPE_GENERIC_PARAM)) w->lacks |= UNSHOWN_WRITES;
    }
    const Iron_BlockRun *runs = c->blocks ? iron_borrow_runs_of(n) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) shown_add(w, iron_borrow_run_block(runs[i].run));
    return true;
}

/* The same of a function of a library: its own build verified it and all that
 * it reaches, and lists what it changes with nothing unknown in the list (an
 * unchecked pointer in what it runs is). */
static int stub_lacks(Lent *c, const Iron_Node *f) {
    Iron_BorrowStamp stamp = IRON_BORROW_STAMP_UNVERIFIED;
    bool full = false;
    if (iron_stub_borrow_version(f->span.filename) != IRON_STUB_BORROW_VERSION ||
        !iron_borrow_stub_stamp(f, &stamp, &full) || stamp != IRON_BORROW_STAMP_VERIFIED || !full)
        return UNSHOWN_ALL;
    Iron_OperandWrite *list = NULL;
    iron_borrow_operand_write_summary(c->summaries, f, &list);
    int lacks = 0;
    for (ptrdiff_t i = 0; i < arrlen(list); i++) {
        if (list[i].kind == IRON_OPW_UNKNOWN || list[i].kind == IRON_OPW_ALL) lacks = UNSHOWN_ALL;
        if (list[i].kind == IRON_OPW_CALLS || list[i].kind == IRON_OPW_BLOCKS) lacks |= UNSHOWN_WRITES;
    }
    arrfree(list);
    return lacks;
}

/* What the summary of the function may lack. */
static int summary_lacks(Lent *c, const Iron_Node *d) {
    ptrdiff_t at = d ? hmgeti(c->shown, d) : -1;
    if (at >= 0) return c->shown[at].value & UNSHOWN_ALL;
    if (!d) return UNSHOWN_ALL;
    Shown w = { .c = c };
    shown_add(&w, d);
    for (ptrdiff_t i = 0; w.lacks != UNSHOWN_ALL && i < arrlen(w.run); i++) {
        Iron_Node *f = (Iron_Node *)w.run[i];
        const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, f);
        if (f->span.filename && iron_borrow_is_library_stub(f->span.filename)) {
            w.lacks |= stub_lacks(c, f);
            continue;
        }
        if (!s || s->incomplete) w.lacks = UNSHOWN_ALL;
        /* (what is declared for code that is not Iron is all there is) */
        if (!s || s->declared || iron_borrow_decl_is_foreign(f)) continue;
        if (c->blocks) iron_borrow_runs_read(c->summaries, f);
        Iron_Visitor v = { &w, shown_visit, NULL };
        iron_ast_walk(f, &v);
    }
    for (ptrdiff_t i = 0; !w.lacks && i < arrlen(w.run); i++) hmput(c->shown, w.run[i], 4);
    if (w.lacks) hmput(c->shown, d, 4 | w.lacks);
    int lacks = w.lacks;
    arrfree(w.run);
    hmfree(w.had);
    return lacks;
}

static bool writes_shown(Lent *c, const Iron_Node *d) { return !(summary_lacks(c, d) & UNSHOWN_WRITES); }

/* The global `g`, and what the handles it holds share: the callee may reach
 * the object by the global when the code beside it has it by another name
 * (#3856). */
static void use_changed_global(Doing *d, const Iron_BorrowGlobal *g, bool write, bool by_type) {
    if (g->decl) add_use(d, (Place){ .root = ROOT_GLOBAL, .id = g->decl, .name = g->name, .open = true }, write, false);
    /* A read of the global alone may only hand its handle on: what is read
     * through it is stated apart (read_through). */
    if (!write && !by_type) return;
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

/* What is read through the handles of the global `g`: the objects on the ways
 * the summary states, and no other that its type leads to. */
static void read_through(Doing *d, const Iron_BorrowGlobal *g) {
    const Iron_Type *t = g->decl ? iron_borrow_global_type(g->decl, g->name) : NULL;
    for (int at = 0; g->decl || (at = iron_borrow_stub_held(d->c->program, g->name, at, &t)) >= 0;) {
        for (int k = 0; t && k < g->reads.count; k++)
            read_on(d, t, g->reads.list[k],
                    (Place){ .name = g->name, .global = *g->reads.list[k] ? NULL : g->decl, .by_global = true,
                             .itself = g->decl && !*g->reads.list[k], .renamed = true });
        if (g->decl) return;
    }
}

/* `decl`: the function, or the lambda, of the summary. */
static void use_own_globals(Doing *d, const Iron_BorrowSummary *s, const Iron_Node *decl) {
    bool by_type = s->read_global_count > 0 && (summary_lacks(d->c, decl) & UNSHOWN_READS);
    for (int pass = 0; pass < 3; pass++) {
        const Iron_BorrowGlobal *g = pass == 0 ? s->written_globals : pass == 1 ? s->changed_globals
                                                                                : s->read_globals;
        int n = pass == 0 ? s->written_global_count : pass == 1 ? s->changed_global_count
                                                                : s->read_global_count;
        for (int i = 0; i < n; i++) use_changed_global(d, &g[i], pass < 2, by_type);
    }
    /* The object a global shares has other names. */
    for (int i = 0; i < s->through_global_count; i++) read_through(d, &s->through_globals[i]);
    if (s->writes_globals) add_use(d, (Place){ .root = ROOT_ANY, .name = "a global" }, true, false);
    if (s->runs_any) add_use(d, (Place){ .root = ROOT_ANY, .name = "a function value", .by_value = true }, true, false);
}

/* What the summary `s` says of globals, and what the functions held by the
 * globals it reads do: whoever reads such a global may call them (#3673). */
static void use_globals(Doing *d, const Iron_BorrowSummary *s, const Iron_Node *decl) {
    const Iron_Node **all = NULL;
    if (s) arrput(all, decl);
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        const Iron_BorrowSummary *own = i ? iron_borrow_summary_of(d->c->summaries, all[i]) : s;
        use_own_globals(d, own, all[i]);
        for (int k = 0; k < own->read_global_count; k++) {
            const Iron_Node *code = iron_borrow_code_of_global(d->c->summaries, own->read_globals[k].decl);
            bool had = !code || !iron_borrow_summary_of(d->c->summaries, code);
            for (ptrdiff_t j = 0; !had && j < arrlen(all); j++) had = all[j] == code;
            if (!had) arrput(all, code);
        }
    }
    arrfree(all);
}

/* The objects the function, or the functions, in the parameter return: which
 * they are is not known here, so it is the type that says. */
static void use_result(Doing *d, const Iron_Node *param, bool within, bool write) {
    const void **objects = NULL;
    const Iron_Param *p = (const Iron_Param *)param;
    hidden_on(d->c);
    iron_borrow_type_returned_objects(p->resolved_type, within, &objects);
    d->text = p->name;
    for (ptrdiff_t k = 0; k < arrlen(objects); k++)
        add_use(d, (Place){ .root = ROOT_SHARED, .id = objects[k], .name = p->name, .open = true,
                            .unnamed = true, .renamed = true, .by_pointer = true },
                write, false);
    d->text = NULL;
    arrfree(objects);
}

/* What running the function value `f` may do. A `threadsafe func` was held
 * to what a task may do where it was made. The body of a lambda in view
 * is read by whoever walks the code that runs it. `given`: a callee runs
 * it, so its result has no name here. */
static void use_function_value(Doing *d, const Iron_Node *f, bool given) {
    const Iron_Type *t = bare(type_of(f));
    const Iron_Node *held = iron_borrow_function_value(f);
    /* (whoever runs it reads what it returns, whatever it was held to) */
    if (given && held && held->kind == IRON_NODE_PARAM) use_result(d, held, false, false);
    if (t && t->kind == IRON_TYPE_FUNC && t->func.is_threadsafe) return;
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

static void put_given(Lent *c, const Iron_Node *at, GivenWrite w) {
    if (at->kind != IRON_NODE_CALL && at->kind != IRON_NODE_METHOD_CALL && at->kind != IRON_NODE_CONSTRUCT) return;
    ptrdiff_t i = hmgeti(c->given, at);
    if (i < 0) {
        hmput(c->given, at, NULL);
        i = hmgeti(c->given, at);
    }
    arrput(c->given[i].value, w);
}

static void add_given(void *ctx, const Iron_Node *at, const Iron_Node *global, const char *name, bool fixed) {
    (void)fixed;
    put_given(ctx, at, (GivenWrite){ .global = { .decl = global, .name = name } });
}

static void add_result(void *ctx, const Iron_Node *at, const Iron_Node *param, bool within) {
    put_given(ctx, at, (GivenWrite){ .param = param, .within = within });
}

/* `ap(poke)` and `ap(get)`: what the call does with the global whose handle
 * `ap` gives to the one, or gets from the other. No argument names it, so
 * borrow_handles.c says which it is. Asked of a call that is
 * given a function, or a value that holds one. */
static void use_given(Doing *d, const Iron_Node *n) {
    Lent *c = d->c;
    if (!c->given_built) {
        c->given_built = true;
        iron_borrow_given_writes(c->fn->decl, c->summaries, add_given, add_result, c);
    }
    ptrdiff_t i = hmgeti(c->given, n);
    for (ptrdiff_t k = 0; i >= 0 && k < arrlen(c->given[i].value); k++) {
        const GivenWrite *w = &c->given[i].value[k];
        if (w->param) use_result(d, w->param, w->within, true);
        else use_changed_global(d, &w->global, true, false);
    }
}

/* What the call writes of the object it is given for the slot: nothing, that
 * object alone, or it is not said. A method that is not `readonly` may still
 * write nothing, and its body shows it. */
typedef enum { GIVEN_READ, GIVEN_ITSELF, GIVEN_ANY } GivenUse;

/* Is what the call is given for the slot a `shared` handle, so that its object
 * is a use of the call by itself? Not that of a `weak` one, nor of the
 * variable that a `var` parameter names. */
static bool slot_is_handle(const Iron_BorrowSummary *s, const Iron_Node *target, int slot) {
    if (slot == iron_borrow_summary_self_slot(s)) return true;
    Iron_Node **params = target->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)target)->params
                                                             : ((const Iron_MethodDecl *)target)->params;
    int count = target->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)target)->param_count
                                                    : ((const Iron_MethodDecl *)target)->param_count;
    for (int i = 0; i < count; i++) {
        const Iron_Param *pm = (const Iron_Param *)params[i];
        if (iron_borrow_summary_slot(s, target, i) == slot)
            return pm && pm->kind == IRON_NODE_PARAM && !pm->is_var && bare(pm->resolved_type) &&
                   bare(pm->resolved_type)->kind == IRON_TYPE_RC;
    }
    return false;
}

static GivenUse given_use(Lent *c, const Iron_BorrowSummary *s, const Iron_Node *target, int slot) {
    const Iron_BorrowParamSummary *p = s && slot >= 0 ? iron_borrow_summary_param(s, slot) : NULL;
    const Iron_Node *body = !target ? NULL
                            : target->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)target)->body
                            : target->kind == IRON_NODE_FUNC_DECL   ? ((const Iron_FuncDecl *)target)->body : NULL;
    bool stub = target && target->span.filename && iron_borrow_is_library_stub(target->span.filename);
    if (s && (s->incomplete || s->detaches || s->runs_unknown || s->runs_any || s->unfollowed_call)) return GIVEN_ANY;
    /* (a stub has no summary for a function of which there is nothing to say) */
    if (stub && (!s || !s->declared)) return writes_shown(c, target) ? GIVEN_READ : GIVEN_ANY;
    if (!p) return GIVEN_ANY;
    if (!stub && (!body || s->declared || s->calls_foreign || iron_borrow_decl_is_foreign(target))) return GIVEN_ANY;
    if (!c->handles) c->handles = iron_borrow_handles_matter(c->program) ? 1 : 2;
    if (c->handles == 2) return GIVEN_ANY;
    if ((p->shared_writes & IRON_BORROW_SHARED_WITHIN) || p->restructures || p->resets || p->releases || p->consumes)
        return GIVEN_ANY;
    /* A handle that is put somewhere is written there by whoever has it next.
     * (`return self.p` gives the handle itself, and what it leads to.) */
    uint64_t gives = IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_OUT_OF;
    if (p->hands & gives) gives |= IRON_BORROW_HANDS_IN_RESULT;
    if ((p->hands & ~gives) || !writes_shown(c, target)) return GIVEN_ANY;
    if (p->shared_writes && !slot_is_handle(s, target, slot)) return GIVEN_ANY;
    return p->writes || p->changes || p->shared_writes ? GIVEN_ITSELF : GIVEN_READ;
}

/* Does the call write nothing that the handles in what it is given lead to?
 * (The object a handle itself is given for is a use of its own.) */
static bool writes_nothing_beyond(Lent *c, const Iron_Node *call) {
    const Iron_Node *target = iron_borrow_call_target(c->summaries, call);
    const Iron_BorrowSummary *s = target ? iron_borrow_summary_of(c->summaries, target) : NULL;
    const Iron_Node *recv = target ? iron_call_receiver(call, target) : NULL;
    const Iron_Type *rt = recv ? iron_receiver_type(type_of(recv)) : NULL;
    if (!target || (recv && (!rt || rt->kind != IRON_TYPE_OBJECT))) return false;
    if (!s || !s->param_count) return given_use(c, s, target, -1) == GIVEN_READ;
    for (int i = 0; i < s->param_count; i++)
        if (given_use(c, s, target, i) == GIVEN_ANY) return false;
    return true;
}

/* Is `e` a local, or a part of one, whose objects have no other name? */
static bool all_its_own(Lent *c, const Iron_Node *e) {
    const Iron_Ident *id = root_ident(e);
    const Iron_Symbol *sym = id ? id->resolved_sym : NULL;
    if (!sym || !sym->decl_node) return false;
    ptrdiff_t at = hmgeti(c->deep, sym->decl_node);
    if (at < 0) {
        hmput(c->deep, sym->decl_node,
              iron_borrow_object_deep(c->fn, c->program, c->summaries, c->arena, sym) ? 1 : 2);
        at = hmgeti(c->deep, sym->decl_node);
    }
    return c->deep[at].value == 1;
}

/* `put(c.b)` may write `c.b.p.v`, which a global may lead to by another way. */
static void use_beyond(Doing *d, const Iron_Node *e) {
    if (all_its_own(d->c, e)) return;
    Iron_SharedObject *objects = NULL;
    hidden_on(d->c);
    iron_borrow_type_shared_objects(behind(type_of(e)), &objects);
    const Iron_Ident *id = root_ident(e);
    for (ptrdiff_t i = 0; i < arrlen(objects); i++) {
        add_use(d, (Place){ .root = ROOT_SHARED, .id = objects[i].decl, .type = objects[i].table,
                            .name = id ? id->name : "a `shared` object", .open = true, .renamed = true,
                            .by_pointer = true, .by_handle = true }, true, false);
        arrlast(*d->out).beyond = true;
    }
    arrfree(objects);
}

/* A write of the object `e` by a call that is given it. */
static void use_given_object(Doing *d, const Iron_Node *e, GivenUse use) {
    ptrdiff_t first = arrlen(*d->out);
    use_value(d, e, true, false);
    for (ptrdiff_t i = first; i < arrlen(*d->out); i++) {
        Use *u = &(*d->out)[i];
        u->by_tier = use == GIVEN_READ;
        if (use == GIVEN_ANY) u->at.itself = false;
    }
    if (use == GIVEN_ANY) use_beyond(d, e);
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
            const Iron_Type *rt = iron_receiver_type(type_of(recv));
            bool own = target && target->kind == IRON_NODE_METHOD_DECL && rt && rt->kind == IRON_TYPE_OBJECT;
            use_given_object(d, recv, own ? given_use(c, s, target, s ? iron_borrow_summary_self_slot(s) : -1) : GIVEN_ANY);
        }
        /* (`readonly` is said of the receiver, not of what it leads to) */
        const Iron_BorrowParamSummary *self = recv && !may_change && s && iron_borrow_summary_self_slot(s) >= 0
                                                  ? iron_borrow_summary_param(s, iron_borrow_summary_self_slot(s)) : NULL;
        if (self && (self->shared_writes & IRON_BORROW_SHARED_WITHIN)) use_beyond(d, recv);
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
    if (value && n->kind == IRON_NODE_CALL) use_function_value(d, ((const Iron_CallExpr *)n)->callee, false);
    else if (value) add_use(d, (Place){ .root = ROOT_ANY, .name = "a function value", .by_value = true }, true, false);
    use_globals(d, s, target);
    bool functions = n->kind == IRON_NODE_METHOD_CALL &&
                     iron_borrow_type_holds_function(type_of(((const Iron_MethodCallExpr *)n)->object));
    for (int i = 0; !functions && i < argc; i++)
        functions = args[i] && iron_borrow_type_holds_function(type_of(args[i]));
    if (functions) use_given(d, n);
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
            /* The object of the handle in the variable. */
            const Iron_Node *var = args[i]->kind == IRON_NODE_UNARY ? ((const Iron_UnaryExpr *)args[i])->operand : args[i];
            int at = s ? iron_borrow_summary_slot(s, target, skip + i) : -1;
            const Iron_BorrowParamSummary *p = at >= 0 ? iron_borrow_summary_param(s, at) : NULL;
            if (p && is_shared(type_of(var)) && p->shared_writes)
                use_given_object(d, var, p->shared_writes == IRON_BORROW_SHARED_OWN && !p->writes ? GIVEN_ITSELF : GIVEN_ANY);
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
            use_given_object(d, args[i], value ? GIVEN_ANY : given_use(c, s, target, slot));
        else if (is_shared(t) && !iron_sync_type(behind(t))) use_value(d, args[i], false, false);
        else if (t && t->kind == IRON_TYPE_FUNC && (value || (slot >= 0 && iron_borrow_summary_param(s, slot)->calls)))
            use_function_value(d, args[i], true);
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

static void shared_uses(Lent *c, const Iron_Node *n, Use **out);

/* What a `drop` or `copy` block that runs there does: to globals, to what
 * the value it runs on holds, and through the handles in it. */
static void run_uses(Lent *c, const Iron_Node *run, Use **out) {
    Doing d = { c, run, out, NULL };
    use_globals(&d, iron_borrow_summary_of(c->summaries, iron_borrow_run_block(run)), iron_borrow_run_block(run));
    use_held(&d, ((const Iron_MethodCallExpr *)run)->object);
    shared_uses(c, run, out);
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

/* The objects a call may write through the handles that what it is given
 * holds, at any depth, as the rule for `shared` handles counts them. */
static void shared_uses(Lent *c, const Iron_Node *n, Use **out) {
    Iron_SharedObject *objects = NULL;
    hidden_on(c);
    iron_borrow_call_shared_writes(c->program, c->fn, c->summaries, c->arena, n, &objects);
    Doing d = { c, n, out, NULL };
    if (arrlen(objects) && writes_nothing_beyond(c, n)) arrsetlen(objects, 0);
    for (ptrdiff_t i = 0; i < arrlen(objects); i++)
        add_use(&d, (Place){ .root = ROOT_SHARED, .id = objects[i].decl, .type = objects[i].table,
                                 .name = "a `shared` object", .open = true, .unnamed = true, .renamed = true,
                                 .by_pointer = true, .by_handle = true },
                true, false);
    arrfree(objects);
}

typedef struct {
    Lent             *c;
    Use             **out;
    const Iron_Node **lambdas;   /* stb_ds: the bodies read */
    const Iron_Node  *root;
} BodyUses;

static bool inside(Iron_Span in, Iron_Span out) {
    if (in.line < out.line || (in.line == out.line && in.col < out.col)) return false;
    return in.end_line < out.end_line || (in.end_line == out.end_line && in.end_col <= out.end_col);
}

static bool body_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    BodyUses *b = v->ctx;
    uses_of(b->c, n, b->out);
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

static void body_uses(Lent *c, Iron_Node *root, Use **out) {
    BodyUses b = { c, out, NULL, root };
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

/* Is the expression a new object, that nothing else has yet: `shared T(..)`,
 * or a call of a function that returns one it made? */
static bool makes_object(Lent *c, const Iron_Node *init) {
    if (init->kind == IRON_NODE_RC) return true;
    if (init->kind != IRON_NODE_CALL && init->kind != IRON_NODE_METHOD_CALL) return false;
    ptrdiff_t at = hmgeti(c->made, init);
    if (at < 0) {
        hmput(c->made, init, iron_borrow_makes_object(c->program, c->summaries, init) ? 1 : 2);
        at = hmgeti(c->made, init);
    }
    return c->made[at].value == 1;
}

/* Is the handle of the global of `p`, for good, that of an object which its
 * declaration makes? */
static bool made_global(Lent *c, const Place *p) {
    const Iron_ValDecl *vd = (const Iron_ValDecl *)p->global;
    if (!vd || vd->kind != IRON_NODE_VAL_DECL) return false;
    if (vd->span.filename && iron_borrow_is_library_stub(vd->span.filename)) return false;
    const Iron_Node *init = global_init(vd, p->name);
    return init && is_shared(iron_borrow_global_type(p->global, p->name)) && makes_object(c, init);
}

/* ... and the only one the global reaches: nothing in a `T` leads to a
 * handle. */
static bool makes_its_object(Lent *c, const Place *p, bool functions) {
    if (!made_global(c, p)) return false;
    const Iron_Type *t = iron_borrow_global_type(p->global, p->name);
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
 * was declared with an object it makes (and is not one the other leads to). */
static bool other_object(Lent *c, const Place *a, const Place *b) {
    if (!a->global || !b->by_handle || b->unnamed || global_of(b) == global_of(a)) return false;
    if (b->fresh && a->itself && b->itself && made_global(c, a)) return true;
    return (b->fresh && makes_its_object(c, a, false)) || sole_handle(c, a);
}

/* Two globals, each declared with an object it makes: two objects, under
 * whatever names. Where one may lead on to the other's, the two are told apart
 * only as the objects themselves (`G.next` may be `H`, and `G` is not). */
static bool two_made(Lent *c, const Place *a, const Place *b) {
    if (!a->global || !b->global || global_of(a) == global_of(b)) return false;
    return ((a->itself && b->itself) || (makes_its_object(c, a, false) && makes_its_object(c, b, false))) &&
           made_global(c, a) && made_global(c, b);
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
 * none does before the task that is asked about is over. */
static bool stays_local(Lent *c, const Place *p) {
    const Iron_Symbol *sym = p->local;
    if (!sym || !sym->decl_node || !p->fresh_in) return false;
    ptrdiff_t at = hmgeti(c->staying, sym->decl_node);
    if (at < 0) {
        bool here = c->spawn && p->fresh_in == c->fn;
        bool stays = iron_borrow_object_stays(p->fresh_in, c->program, c->summaries, c->arena, sym,
                                              here ? c->spawn : NULL, here ? c->window : NULL);
        hmput(c->staying, sym->decl_node, stays ? 1 : 2);
        at = hmgeti(c->staying, sym->decl_node);
    }
    return c->staying[at].value == 1;
}

/* May the object of `p` be one that the global leads to? */
static bool global_leads_to(Lent *c, const Iron_BorrowGlobal *g, const Place *p) {
    Iron_SharedObject *objects = NULL;
    bool met = !global_objects(c, g, &objects);
    for (ptrdiff_t k = 0; !met && k < arrlen(objects); k++) {
        Place at = { .root = ROOT_SHARED, .id = objects[k].decl, .type = objects[k].table, .name = g->name, .open = true,
                     .global = g->decl, .by_global = true, .renamed = true, .by_pointer = true };
        met = one_object(c, &at, p) && !other_object(c, &at, p) && !other_object(c, p, &at);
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
               !two_made(c, a, b);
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
    /* What a callee reads through a global is compared with what is written,
     * not with what may be for all a declaration says. */
    if ((a->by_tier && b->at.by_global && !b->write) || (b->by_tier && a->at.by_global && !a->write)) return false;
    if ((a->beyond && !b->at.by_global) || (b->beyond && !a->at.by_global)) return false;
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
            list[i].task.by_tier == p.task.by_tier && list[i].code.by_tier == p.code.by_tier &&
            list[i].task.beyond == p.task.beyond && list[i].code.beyond == p.code.beyond &&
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

typedef struct {
    Lent       *c;
    Iron_Node **around;    /* stb_ds: the function, the lambdas and the tasks around the node */
} Tasks;

static const char *owner_name(Lent *c, const Iron_Node *owner) {
    if (owner->kind == IRON_NODE_LAMBDA) return "a lambda";
    return c->fn->name ? c->fn->name : "?";
}

static void check_task(Tasks *t, Iron_SpawnStmt *sp) {
    Lent *c = t->c;
    Iron_Node *root = arrlast(t->around);
    const Iron_Node *owner = c->fn->decl;
    for (ptrdiff_t i = arrlen(t->around) - 1; i >= 0; i--)
        if (t->around[i]->kind == IRON_NODE_LAMBDA) { owner = t->around[i]; break; }
    /* (a function value a task calls is a `threadsafe func`, or E0380) */
    Use *mine = NULL, *beside = NULL;
    c->task = (const Iron_Node *)sp;
    body_uses(c, sp->body, &mine);
    runs_uses(c, (const Iron_Node *)sp, true, &mine);
    c->task = NULL;
    for (ptrdiff_t i = arrlen(mine) - 1; i >= 0; i--)
        if (!task_has(sp, &mine[i].at) || (mine[i].write && mine[i].at.root == ROOT_ANY) ||
            mine[i].at.root == ROOT_CALLS)
            arrdel(mine, i);
    bool shared = false;
    for (ptrdiff_t i = 0; i < arrlen(mine); i++) shared |= mine[i].at.root == ROOT_SHARED && mine[i].at.renamed;
    if (arrlen(mine)) {
        Iron_Node **nodes = NULL;
        NodeSet *seen = NULL;
        iron_borrow_spawn_window(c->fn, c->program, c->summaries, c->arena, c->cancel, root, (Iron_Node *)sp,
                                 &nodes);
        for (ptrdiff_t i = 0; i < arrlen(nodes); i++) {
            if (hmgeti(seen, (const Iron_Node *)nodes[i]) >= 0) continue;
            hmput(seen, (const Iron_Node *)nodes[i], 1);
            uses_of(c, nodes[i], &beside);
            if (shared) shared_uses(c, nodes[i], &beside);
        }
        hmfree(seen);
        c->window = nodes;
    }
    /* (An answer about a local is for this task.) */
    hmfree(c->staying);
    c->spawn = (const Iron_Node *)sp;
    for (ptrdiff_t i = 0; i < arrlen(beside); i++) {
        for (ptrdiff_t k = 0; k < arrlen(mine); k++) {
            Pair p = { mine[k], beside[i], sp->name ? sp->name : "task", owner_name(c, owner) };
            bool met = false;
            (void)place_pair(c, owner, &p, &met);
            if (met) report_here(c, (const Iron_Node *)sp, &p);
        }
    }
    hmfree(c->staying);
    c->spawn = NULL;
    arrfree(c->window);
    arrfree(mine);
    arrfree(beside);
}

static bool tasks_visit(Iron_Visitor *v, Iron_Node *n) {
    Tasks *t = v->ctx;
    if (n->kind == IRON_NODE_SPAWN) check_task(t, (Iron_SpawnStmt *)n);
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
} CallSite;

typedef struct {
    Lent             *c;
    CallSite         *sites;   /* stb_ds */
    const Iron_Node **around;
} Calls;

static bool calls_visit(Iron_Visitor *v, Iron_Node *n) {
    Calls *k = v->ctx;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT)
        arrput(k->sites, ((CallSite){ k->c->fn, arrlast(k->around), n }));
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

/* The functions with pairs that the call may run (stb_ds). */
static const Iron_Node **callees_of(Lent *c, const Iron_Node *call) {
    const Iron_Node **out = NULL;
    const Iron_Node *d = iron_borrow_call_target(c->summaries, call);
    if (d && hmgeti(c->pairs, d) >= 0) {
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
                    if (mds[k] && hmgeti(c->pairs, (const Iron_Node *)mds[k]) >= 0)
                        arrput(out, (const Iron_Node *)mds[k]);
            }
            return out;
        }
    }
    const Iron_Node *held = NULL;
    if (d || !iron_borrow_value_call(c->summaries, call, &held)) return out;
    if (held && held->kind != IRON_NODE_PARAM) {
        if (hmgeti(c->pairs, held) >= 0) arrput(out, held);
        return out;
    }
    /* A function value nothing shows: any that takes as many parameters. */
    const Iron_Type *ft = call->kind == IRON_NODE_CALL ? bare(type_of(((const Iron_CallExpr *)call)->callee)) : NULL;
    if (!ft || ft->kind != IRON_TYPE_FUNC) return out;
    for (ptrdiff_t i = 0; i < hmlen(c->pairs); i++)
        if (same_signature(c->pairs[i].key, ft)) arrput(out, c->pairs[i].key);
    return out;
}

/* The argument given for parameter `i` of `callee`; the receiver counts
 * when the callee declares it. */
static const Iron_Node *argument(const Iron_Node *call, const Iron_Node *callee, const void *id) {
    Iron_Node **args = NULL;
    int argc = 0, i = param_index(callee, id);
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

/* A use of the callee, in the function that calls it. */
static void use_at_call(Lent *c, const Use *u, const Iron_Node *callee, const Iron_Node *call, Use **out) {
    if (!given_by_caller(callee, &u->at)) {
        arrput(*out, *u);
        return;
    }
    const Iron_Node *arg = argument(call, callee, u->at.id);
    if (!arg) return;
    if (u->at.root == ROOT_CALLS) {
        const Iron_Node *f = iron_borrow_function_value(arg);
        Use *does = NULL;
        if (f && f->kind == IRON_NODE_LAMBDA) {
            body_uses(c, ((const Iron_LambdaExpr *)f)->body, &does);
        } else {
            Doing d = { c, arg, &does, NULL };
            use_function_value(&d, arg, false);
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
    if (is_pointer(t) && (u->at.n ? u->at.step[0].kind == STEP_THROUGH : u->at.open)) {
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
        v.at.by_handle = v.at.itself = false;
        if (u->at.open) v.at.open = true;
        arrput(*out, v);
    }
    arrfree(at);
}

/* Places the pairs of what each call runs, until no function gains one. */
static void check_calls(Lent *c) {
    Calls k = { c, NULL, NULL };
    for (int u = 0; u < c->result->count; u++) {
        Iron_BorrowFunc *fn = &c->result->funcs[u];
        if (fn->stamp == IRON_BORROW_STAMP_FOREIGN || fn->library) continue;
        c->fn = fn;
        arrput(k.around, fn->decl);
        Iron_Visitor v = { &k, calls_visit, calls_post };
        iron_ast_walk((Iron_Node *)fn->decl, &v);
        (void)arrpop(k.around);
    }
    c->fn = NULL;
    arrfree(k.around);
    int before = -1;
    while (before != c->pair_count && !cancelled(c)) {
        before = c->pair_count;
        for (ptrdiff_t s = 0; s < arrlen(k.sites); s++) {
            const CallSite *site = &k.sites[s];
            const Iron_Node **run = callees_of(c, site->call);
            if (arrlen(run)) enter_function(c, site->fn);
            for (ptrdiff_t r = 0; r < arrlen(run); r++) {
                /* (the list may grow, and move, when the caller is the callee) */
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
    }
    arrfree(k.sites);
}

static bool has_task_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = v->ctx;
    if (n->kind == IRON_NODE_SPAWN) *found = true;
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

struct Iron_BorrowReads { Lent c; };

Iron_BorrowReads *iron_borrow_reads_open(const Iron_Program *program, const Iron_BorrowSummaries *summaries, Iron_Arena *arena) {
    Iron_BorrowReads *r = calloc(1, sizeof(*r));
    if (r) r->c = (Lent){ .program = (Iron_Program *)program, .summaries = summaries, .arena = arena,
                          .blocks = iron_borrow_operand_any_blocks() };
    return r;
}

bool iron_borrow_reads_unshown(Iron_BorrowReads *r, const Iron_Node *decl, const Iron_BorrowGlobal *g) {
    if (!r) return true;
    Iron_SharedObject *objects = NULL;
    bool leads_on = !global_objects(&r->c, g, &objects) || arrlen(objects) > 0;
    arrfree(objects);
    return leads_on && (summary_lacks(&r->c, decl) & UNSHOWN_READS);
}

void iron_borrow_reads_close(Iron_BorrowReads *r) {
    if (!r) return;
    if (r->c.hidden) iron_borrow_hidden_table(r->c.program, false);
    hmfree(r->c.shown);
    free(r);
}

bool iron_borrow_call_keeps_beyond(const Iron_Program *program, const Iron_BorrowSummaries *summaries,
                                   Iron_Arena *arena, const Iron_Node *call) {
    Iron_BorrowReads *r = iron_borrow_reads_open(program, summaries, arena);
    bool keeps = r && writes_nothing_beyond(&r->c, call);
    iron_borrow_reads_close(r);
    return keeps;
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
        enter_function(&c, fn);
        Tasks t = { &c, NULL };
        arrput(t.around, (Iron_Node *)fn->decl);
        Iron_Visitor v = { &t, tasks_visit, tasks_post };
        iron_ast_walk((Iron_Node *)fn->decl, &v);
        arrfree(t.around);
    }
    if (c.pair_count && !cancelled(&c)) check_calls(&c);
    if (c.hidden) iron_borrow_hidden_table(program, false);
    hmfree(c.parents);
    hmfree(c.block_reads);
    hmfree(c.reported);
    hmfree(c.written);
    arrfree(c.by_values);
    hmfree(c.staying);
    hmfree(c.deep);
    hmfree(c.made);
    hmfree(c.shown);
    arrfree(c.written_names);
    hmfree(c.copied);
    arrfree(c.following);
    forget_followed(&c);
    forget_given(&c);
    iron_method_index_free(c.methods);
    for (ptrdiff_t i = 0; i < hmlen(c.pairs); i++) arrfree(c.pairs[i].value);
    hmfree(c.pairs);
    for (ptrdiff_t i = 0; i < arrlen(c.lock_lists); i++) arrfree(c.lock_lists[i]);
    arrfree(c.lock_lists);
}
