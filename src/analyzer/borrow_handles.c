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
 * What a function value leads to is what it returns when it is called
 * (#3699). `k().v = 3` and `f(k())`, for a parameter `k`, are facts of that
 * parameter, `writes-shared(k)` and `hands-part(k>f)`: the caller, who knows
 * the function it gave, reads them as facts of what that one returns
 * (`ask_function`). What a function value captured is not asked about: the
 * body of a lambda is read where it is written.
 *
 * A read through a handle is followed the same way (#3852). With it goes
 * the way from the value asked about to the handle that is read
 * (`Handles.path`), so that a summary says which of the handles in a
 * parameter, or in a global, the function reads through and which it
 * leaves alone. Where the way is lost, the name of the object is kept.
 *
 * Of each handle found it is kept whether the way to it is fixed (#3788):
 * the value of a global or a parameter itself, and fields of it, with no
 * new value in between and no element that a turn may choose. A write at the
 * end of such a way is of one place, whoever makes it. What says which place
 * it is may be given by the caller, so it is kept with the fact (#3794,
 * #3806), and each call answers it for its own arguments:
 *
 *   by     the parameters that decide which place it is: `k` of
 *          `return xs[k]`. With none, it is one place on every call;
 *   when   the parameters that decide whether it happens at all: `if k == i`
 *          tells apart the elements a loop gives, as an index does;
 *   at     the part of a result, or the field of `self`, that has it: "0" of
 *          `return (h, shared Page())`;
 *   steady the function does the same when it is given the same, so what it
 *          changes or gives depends on its arguments alone.
 *
 * "Who decides" below says what a value depends on. The rest of this file
 * says what MAY be written; this says what surely is one place, so anything
 * the walk cannot tell apart takes it away: what was stored since
 * (`changed_since`), and a number of steps that is not followed (in a
 * function that calls itself, unless nothing it is given decides it).
 *
 * A lock, a channel or an atomic orders its users: what comes out of one is
 * not followed, as a global that is one is not listed (I4). */

#include "analyzer/borrow_handles.h"
#include "analyzer/borrow_runs.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/list_ownership.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

/* ── What a local may hold ───────────────────────────────────────────────── */

typedef enum {
    VALUE_WHOLE,   /* the binding is given this value */
    VALUE_PART,    /* it is given a part of it: a loop variable, a payload */
    VALUE_INTO,    /* it is stored somewhere under the binding */
    VALUE_CHANGED, /* a call changes something in the binding: no value of its own */
    VALUE_DATA     /* the same, or something is stored there, but no handle: only depends_on() reads it */
} ValueHow;

typedef struct {
    ValueHow                 how;
    const Iron_Node         *expr;
    const Iron_BorrowGlobal *global;   /* a callee left this one there; `expr` is NULL */
    const char              *name;     /* of the names `decl` declares, the one; NULL: every one */
    const char              *field;    /* VALUE_INTO: the first field on the way there; NULL: any */
    bool                     shared;   /* VALUE_INTO: a handle or a pointer is on the way there */
    int                      inside;   /* how many handles stand on the way there, at least: what is before the last is as it was */
    bool                     fixed;    /* VALUE_PART: the same part each time; VALUE_INTO: it is `field` itself */
    int                      seq;      /* where it is given, in the order of the walk */
    const char              *part;     /* VALUE_PART: which one (part_name, a variant); NULL: some */
    const Iron_Node         *place;    /* what is assigned to: its indices say where it is stored */
    const Iron_Node         *call;     /* the call that does it */
    const Iron_BorrowFixed  *fact;     /* `fixed`, by a call: how its summary says so */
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
enum { ELEM_NONE = -1, ELEM_EACH = -2, ANY_DEPTH = 3 };
typedef struct {
    bool        fixed;
    const char *field;
    long        elem;
    bool        below;     /* it goes on below the value being read, `field` or not */
    int         inside;    /* into what how many handles share it goes, before its end (ANY_DEPTH: so many or more, or not known) */
    bool        counted;   /* a loop of the function counts which place it is */
    bool        element;   /* it goes by one element, which says itself which it is */
    bool        skips;     /* a turn of a loop may pass it by, whatever the parameters are */
    uint64_t    chosen, all;
    uint64_t    needs;     /* the parameters that say which place it is (way_by) */
} Way;
typedef struct {
    const Iron_Node *decl;
    const char      *name, *field, *below;
    uint64_t         chosen, all, needs;
    long             elem;
    int              ask, seq, read, fixed, on;
    const char      *path;
    const void      *object;        /* of a read, when the order is left out: whose reads the question is for */
    const char      *object_name;
} SeenKey;
typedef struct { SeenKey key; int value; } SeenMap;

/* Where a handle came from. */
typedef struct {
    int                      slot;     /* a parameter, or -1: a global */
    uint8_t                  shared;   /* of a parameter: IRON_BORROW_SHARED_*, 0 for its own storage */
    const Iron_BorrowGlobal *global;
    bool                     fixed;    /* the way there is */
    const char              *field;    /* `fixed`, of a parameter: as in Iron_BorrowFixed */
    bool                     direct;   /* the place names the parameter: only `fixed` is new */
    uint64_t                 by, when; /* `fixed`: as in Iron_BorrowFixed */
    bool                     element;
    uint8_t                  inside;
    const char              *path;     /* of a read: from the parameter to the handle */
} Origin;

/* A `return`, a `break` or a `continue`: what follows in the loop, or the
 * closure, it leaves is not run (-1: the function). After a `continue` the
 * loop goes on. */
typedef struct { int seq, loop; bool goes_on; } Leave;

typedef struct { char *key; int value; } WayMap;
typedef struct { const Iron_Node *key; int value; } DeclSet;

typedef struct {
    const Iron_Node            *decl;
    const Iron_BorrowSummaries *table;
    Iron_BorrowSummary         *own;     /* NULL when only the writes are asked for */
    Iron_BorrowHandleWrite      write;
    Iron_BorrowResultWrite      result;  /* of what a function that was given returns, or NULL */
    void                       *write_ctx;
    Iron_Arena                 *arena;
    ValueMap                   *values;  /* stb_ds */
    bool                        none_yet; /* a block is asked about that ends nothing (replaces_some) */
    const Iron_Node           **returns; /* stb_ds */
    int                        *return_seqs; /* stb_ds, beside `returns` */
    const Iron_Node           **bodies;  /* stb_ds: closures around the node */
    Leave                      *leaves;  /* stb_ds */
    const Iron_Node           **picks;   /* stb_ds: what reads an element: an index, a method, a loop */
    struct { const void *key; int value; } *met;   /* stb_ds: of the depends() being answered */
    struct { const Iron_Node *node; int seq; } *starts;   /* stb_ds: of those around the node */
    struct { int key, value; } *ends;    /* stb_ds: of a declaration and an assignment, the number of its last node */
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
    int                         read;    /* when the way so far was gone: what changes afterwards is no matter */
    int                         asked;   /* the same, of the value being read */
    Way                         way;     /* to the value being read */
    const Iron_Node            *at;      /* the write being looked at */
    /* Of a read: from the value being asked about to the handle that is
     * read, as in a summary (`shared_reads`). NULL: a write, or what is
     * handed on. The strings are the keys of `ways`, one of each. */
    const char                 *path;
    bool                        of_function;  /* asked is what a function value returns */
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
    int                         judging; /* the scope whose condition is asked about, or -1 */
    bool                        turns;   /* depends_on(): it says how often a loop turns */
    bool                        odd;     /* what the body does may be up to more than what it is given (`steady`) */
    bool                        moves;   /* the write being looked at may put another handle there */
    bool                        changed;
} Handles;

static int slot_of(const Handles *h, const Iron_Symbol *sym);
static void add_guards(Handles *h, int at);

static void grow(Handles *h, bool *flag) {
    if (*flag) return;
    *flag = true;
    h->changed = true;
}

/* (a `spawn` that a name is bound to is no expression) */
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

static bool is_scalar(const Iron_Type *t) {
    t = bare(t);
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING);
}

/* The way goes on in what the value `e` shares, when it is a handle. */
static void enters(Handles *h, const Iron_Node *e) {
    if (is_handle(type_of(e)) && h->way.inside < ANY_DEPTH) h->way.inside++;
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

/* What a call of a function value of the type gives; NULL for another type
 * and for a function that gives nothing. */
static const Iron_Type *given_back(const Iron_Type *t) {
    t = bare(t);
    t = t && t->kind == IRON_TYPE_FUNC ? t->func.return_type : NULL;
    return t && t->kind != IRON_TYPE_VOID ? t : NULL;
}

/* May a value of the type be, or lead to, a handle that is followed? What a
 * function value captured is not: the body of a lambda is read where it is
 * written. */
static bool carries(Handles *h, const Iron_Type *t) {
    /* Of a read: a function value leads to what it returns. */
    while (h->path && bare(t) && bare(t)->kind == IRON_TYPE_FUNC) t = bare(t)->func.return_type;
    if (!t) return false;
    ptrdiff_t at = hmgeti(h->carries, t);
    if (at < 0) {
        const Iron_Type *b = bare(t);
        bool yes;
        if (b && b->kind == IRON_TYPE_FUNC) {
            const Iron_Type *r = bare(given_back(b));
            while (is_pointer(r)) r = bare(r->kind == IRON_TYPE_PTR ? r->ptr.pointee : r->view.elem);
            yes = r && !orders(r) && (is_pointer(given_back(b)) || !iron_borrow_type_inert(r));
        } else {
            yes = b && !orders(b) && !iron_borrow_type_inert(b);
        }
        hmput(h->carries, t, yes);
        at = hmgeti(h->carries, t);
    }
    return h->carries[at].value && (!h->object || iron_borrow_type_may_hold(t, h->object));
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
    if (!h->path) return;
    char text[160];
    int n = snprintf(text, sizeof(text), "*%s", h->object_name);
    h->path = way_of(h, n < (int)sizeof(text) ? text : IRON_BORROW_ANY_FIELD);
}

/* What is asked about next is the value `step` is a part of. */
static void way_in(Handles *h, const char *step) {
    if (!h->path) return;
    char text[400];
    const char *path = h->path;
    int steps = 1;
    for (const char *p = path; *p; p++) steps += *p == '.';
    if (steps >= IRON_BORROW_READ_STEPS) {
        /* Only what the first steps say is kept. */
        const char *old = h->path;
        way_any(h);
        const char *star = h->path;
        const char *end = old;
        for (int k = 0; *end && k < IRON_BORROW_READ_STEPS - 2; k++) end += strcspn(end, ".") + 1;
        int n = snprintf(text, sizeof(text), "%s.%.*s%s", step ? step : "", (int)(end - old), old, star);
        h->path = step && *step && n < (int)sizeof(text) ? way_of(h, text) : star;
        return;
    }
    int n = snprintf(text, sizeof(text), *path ? "%s.%s" : "%s", step ? step : "", path);
    if (step && *step && n < (int)sizeof(text)) h->path = way_of(h, text);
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

/* As carries(), whatever object is asked about. */
static bool holds_handles(Handles *h, const Iron_Type *t) {
    const void *object = h->object;
    h->object = NULL;
    bool yes = carries(h, t);
    h->object = object;
    return yes;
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
    const Iron_Node          *node;
} Call;

static bool is_type_name(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_TYPE;
}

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
    c->node = n;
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

/* The name of a part of a tuple, or of an element of a list, by its number;
 * NULL for one that is not told apart. No field has such a name. */
static const char *part_name(long i) {
    static const char *const names[] = { "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11" };
    return i >= 0 && i < (long)(sizeof(names) / sizeof(names[0])) ? names[i] : NULL;
}

/* Does the callee give what the function in `args[i]` returns to the function
 * in `args[f]`? Of an argument that is no function it is not asked: every
 * one is taken to be given. */
static bool result_given(const Call *c, ptrdiff_t i, ptrdiff_t f) {
    const Iron_Type *t = bare(type_of(c->args[i].expr));
    if (!t || t->kind != IRON_TYPE_FUNC || !c->told) return true;
    return (iron_borrow_summary_param(c->s, c->args[i].slot)->hands & slot_bit(c->args[f].slot)) != 0;
}

static bool same_name(const char *a, const char *b) { return a == b || (a && b && strcmp(a, b) == 0); }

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
    if (!decl || (!v.expr && !v.global && !v.call)) return;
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

/* The handles on the way to the place, and at it; with `any` pointers too. */
static int count_handles(const Iron_Node *e, bool any) {
    int n = 0;
    while (e) {
        n += is_handle(type_of(e)) || (any && is_pointer(type_of(e)));
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) e = ((const Iron_IndexExpr *)e)->object;
        else if (e->kind == IRON_NODE_UNARY) e = ((const Iron_UnaryExpr *)e)->operand;
        else if (e->kind == IRON_NODE_METHOD_CALL) e = ((const Iron_MethodCallExpr *)e)->object;
        else break;
    }
    return n < ANY_DEPTH ? n : ANY_DEPTH;
}

static bool through_handle(const Iron_Node *e) { return count_handles(e, true) > 0; }

/* The same, of the way there only: `q.b = x` changes `q`. */
static int handles_before(const Iron_Node *place, bool any) {
    if (!place) return 0;
    if (place->kind == IRON_NODE_FIELD_ACCESS) return count_handles(((const Iron_FieldAccess *)place)->object, any);
    if (place->kind == IRON_NODE_INDEX) return count_handles(((const Iron_IndexExpr *)place)->object, any);
    return count_handles(place, any);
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

/* The locals and the parameters an expression names, but for numbers and
 * the like. */
typedef struct { const Iron_Symbol **out; } Named;

static bool named_visit(Iron_Visitor *v, Iron_Node *n) {
    Named *s = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind != IRON_NODE_IDENT) return true;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    if (is_scalar(type_of(n))) return true;
    if (sym && sym->decl_node && sym->name && sym->sym_kind != IRON_SYM_TYPE && !is_global(sym->decl_node) &&
        sym->decl_node->kind != IRON_NODE_FUNC_DECL)
        arrput(s->out, sym);
    return true;
}

/* Something is stored in, or changed in, what a value leads to that has no
 * name: `same(h).n = 3`, `poke(same(h))`, `fill(xs.view_mut())`. It is in
 * whatever the value is made of. */
static void store_beyond(Handles *h, const Iron_Node *e, Value v) {
    Named s = { NULL };
    Iron_Visitor see = { &s, named_visit, NULL };
    iron_ast_walk((Iron_Node *)e, &see);
    v.shared = true;
    v.field = NULL;
    v.fixed = false;
    v.inside = v.inside > 0;
    if (v.how != VALUE_CHANGED) v.how = v.expr && carries(h, type_of(v.expr)) ? VALUE_INTO : VALUE_DATA;
    for (ptrdiff_t k = 0; k < arrlen(s.out); k++) {
        v.name = s.out[k]->name;
        add_value(h, s.out[k]->decl_node, v);
    }
    arrfree(s.out);
}

/* `whole`: the place may be the binding itself, given to a `var` parameter. */
static void store_into(Handles *h, const Iron_Node *place, Value v, bool whole) {
    const Iron_Symbol *sym = root_of(place);
    if (!sym) store_beyond(h, place, v);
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

/* `top`: the pattern is that of the subject, not of a part of it. A payload
 * is known by the variant when it is the only one. */
static void pattern_values(Handles *h, const Iron_Node *pattern, const Iron_Node *subject, bool top) {
    if (!pattern || pattern->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)pattern;
    add_value(h, pattern, (Value){ .how = VALUE_PART, .expr = subject, .fixed = true,
                                   .part = top && p->binding_count == 1 ? p->variant_name : NULL });
    for (int i = 0; p->nested_patterns && i < (int)arrlen(p->nested_patterns); i++)
        pattern_values(h, p->nested_patterns[i], subject, false);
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

static int slot_of(const Handles *h, const Iron_Symbol *sym);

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
    for (ptrdiff_t f = run ? -1 : 0; f < count; f++) {
        const Iron_Node *to = f < 0 ? run : function_param(h, c->args[f].expr);
        /* (`func() -> Void` is given nothing.) */
        const Iron_Type *ft = type_of(f < 0 ? run : c->args[f].expr);
        while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
        if (ft && ft->kind == IRON_TYPE_FUNC && ft->func.param_count == 0) continue;
        if (!to || (f >= 0 && c->told && !iron_borrow_summary_param(c->s, c->args[f].slot)->calls)) continue;
        for (ptrdiff_t i = 0; i < count; i++)
            if (i != f && !orders(type_of(c->args[i].expr)) && (f < 0 || result_given(c, i, f)))
                add_value(h, to, (Value){ .how = VALUE_INTO, .shared = true, .expr = c->args[i].expr });
        for (int g = 0; f >= 0 && c->told && g < c->s->handed_global_count; g++)
            if (iron_borrow_global_given_to(&c->s->handed_globals[g], c->args[f].slot))
                add_value(h, to, (Value){ .how = VALUE_INTO, .shared = true, .global = &c->s->handed_globals[g] });
    }
}

/* May the callee put another handle in what it is given for `p`? A function
 * that is not in view may, and one that calls itself is taken for one: what
 * is known of it so far may be too little. */
static bool moves_handles(const Call *c, const Iron_BorrowParamSummary *p) {
    return iron_borrow_decl_is_foreign(c->decl) || !c->s->steady || p->moves;
}

/* What the call does to what it is given, beside what the summary of the
 * callee says: a function given by name runs with it (`app(inc, b)`), and a
 * value that the call makes may have a `drop` block, which runs later. */
typedef struct { bool changes, odd; } Hidden;

static Hidden hidden_by(const Handles *h, const Call *c) {
    Hidden by = { false, false };
    const Iron_Node **run = NULL;
    if (iron_borrow_operand_any_blocks()) iron_borrow_blocks_at(c->node, NULL, &run);
    for (ptrdiff_t i = 0; i < arrlen(run); i++) {
        /* A block that is not Iron ends what is its own. */
        const Iron_BorrowSummary *s = iron_borrow_decl_is_foreign(run[i]) ? NULL : iron_borrow_summary_of(h->table, run[i]);
        by.odd = by.odd || (s && !s->steady);
        /* (`moves`: a value that the block makes has a block of its own) */
        for (int k = 0; s && k < s->param_count; k++) by.changes = by.changes || s->params[k].shared_writes || s->params[k].moves;
    }
    arrsetlen(run, 0);
    for (ptrdiff_t i = 0; i < arrlen(c->args); i++) {
        const Iron_Type *t = bare(type_of(c->args[i].expr));
        const Iron_Node *f = t && t->kind == IRON_TYPE_FUNC ? iron_borrow_function_value(c->args[i].expr) : NULL;
        if (f && f->kind == IRON_NODE_FUNC_DECL) arrput(run, f);
    }
    for (ptrdiff_t i = 0; i < arrlen(run); i++) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, run[i]);
        by.odd = by.odd || !s || !s->steady;
        for (int k = 0; s && k < s->param_count; k++)
            by.changes = by.changes || s->params[k].shared_writes || s->params[k].writes || s->params[k].changes || s->params[k].moves;
    }
    arrfree(run);
    return by;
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
            bool self = c.args[to].slot == 0 && c.s->has_self;
            for (ptrdiff_t from = 0; from < count; from++) {
                const Iron_BorrowParamSummary *p = iron_borrow_summary_param(c.s, c.args[from].slot);
                if (from == to || !(p->hands & slot_bit(c.args[to].slot))) continue;
                Value v = { .how = VALUE_INTO, .shared = true, .expr = c.args[from].expr, .call = n };
                bool all = false;   /* what follows says all of it */
                for (int k = 0; self && is_binding(c.args[to].expr) && k < p->fixed.count; k++) {
                    const Iron_BorrowFixed *f = &p->fixed.items[k];
                    if (f->what != IRON_BORROW_FIXED_SELF) continue;
                    v.fixed = true;
                    v.fact = f;
                    v.field = f->at;
                    store_into(h, c.args[to].expr, v, whole);
                    all = all || (!f->field && same_name(p->hands_field, f->at));
                }
                v.fixed = false;
                v.fact = NULL;
                v.field = self ? p->hands_field : NULL;
                if (!all) store_into(h, c.args[to].expr, v, whole);
            }
            for (int g = 0; g < c.s->handed_global_count; g++)
                if (c.s->handed_globals[g].hands & slot_bit(c.args[to].slot))
                    store_into(h, c.args[to].expr, (Value){ .how = VALUE_INTO, .shared = true, .expr = NULL, .global = &c.s->handed_globals[g], .call = n }, whole);
        } else if (c.recv && c.args[to].expr == c.recv && !orders(type_of(c.recv))) {
            for (ptrdiff_t from = 0; from < count; from++)
                if (from != to)
                    store_into(h, c.recv, (Value){ .how = VALUE_INTO, .shared = through_handle(c.recv), .inside = count_handles(c.recv, false),
                                                        .expr = c.args[from].expr, .call = n }, false);
        }
    }
    bool hidden = hidden_by(h, &c).changes;
    for (ptrdiff_t i = 0; i < count; i++) {
        const Iron_Symbol *sym = root_of(c.args[i].expr);
        const Iron_BorrowParamSummary *p = c.s ? iron_borrow_summary_param(c.s, c.args[i].slot) : NULL;
        bool changes = p ? iron_borrow_summary_writes_slot(c.s, c.args[i].slot) || p->changes ||
                               (p->shared_writes & IRON_BORROW_SHARED_OWN)
                         : !c.decl && c.recv == c.args[i].expr && n->kind == IRON_NODE_METHOD_CALL &&
                               iron_builtin_receiver_use(type_of(c.recv), ((const Iron_MethodCallExpr *)n)->method) == IRON_RECEIVER_CHANGED;
        const Iron_Node *x = c.args[i].expr;
        bool var = c.decl && i >= recv && is_var_param(c.decl, first + (int)i - recv);
        bool within = (p && ((p->shared_writes & IRON_BORROW_SHARED_WITHIN) || p->moves)) || (hidden && holds_handles(h, type_of(x)));
        bool moves = hidden || p ? hidden || moves_handles(&c, p) : holds_handles(h, type_of(x));
        Value v = { .how = moves ? VALUE_CHANGED : VALUE_DATA, .shared = is_handle(type_of(x)) || is_pointer(type_of(x)), .call = n };
        if (sym && !is_global(sym->decl_node)) {
            v.name = sym->name;
            v.field = first_field(x);
            v.inside = count_handles(x, false);
            if (changes) add_value(h, sym->decl_node, v);
            if (var) {
                /* The place itself is given back, a handle too. */
                Value to = v;
                to.shared = !is_binding(x) && handles_before(x, true) > 0;
                to.inside = is_binding(x) ? 0 : handles_before(x, false);
                add_value(h, sym->decl_node, to);
            }
            /* What a handle in it shares is changed: `c.inc()` for a counter
             * that has a handle. */
            v.shared = true;
            v.inside += v.inside < ANY_DEPTH;
            if (within) add_value(h, sym->decl_node, v);
        } else if (!sym && (changes || within)) {
            v.inside = is_handle(type_of(x));
            store_beyond(h, x, v);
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
                if (i != f && !orders(type_of(c.args[i].expr)) && result_given(&c, i, f))
                    add_value(h, l->params[p], (Value){ .how = VALUE_PART, .expr = c.args[i].expr });
            /* And the handles of globals the callee gives it. */
            for (int g = 0; c.told && g < c.s->handed_global_count; g++)
                if (iron_borrow_global_given_to(&c.s->handed_globals[g], c.args[f].slot))
                    add_value(h, l->params[p], (Value){ .how = VALUE_PART, .shared = true, .global = &c.s->handed_globals[g] });
        }
    }
    given_to_function(h, n, &c);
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

/* A method of a list, a map and the like, whose effect is known, or what
 * makes a new one (`StringBuilder.new()`). */
static bool is_built_in(const Iron_Node *n, const Call *c) {
    if (n->kind == IRON_NODE_METHOD_CALL && !c->decl && is_type_name(((const Iron_MethodCallExpr *)n)->object))
        return !orders(type_of(n));
    return n->kind == IRON_NODE_METHOD_CALL && c->recv && !orders(type_of(c->recv)) &&
           iron_builtin_receiver_use(type_of(c->recv), ((const Iron_MethodCallExpr *)n)->method) != IRON_RECEIVER_UNKNOWN;
}

/* Does the call the same whenever it is given the same? */
static bool is_steady_call(const Handles *h, const Iron_Node *n) {
    Call c;
    call_of(h, n, &c);
    bool odd = hidden_by(h, &c).odd;
    arrfree(c.args);
    if (odd) return false;
    if (is_built_in(n, &c)) return true;
    if (c.recv && orders(type_of(c.recv))) return false;
    if (c.decl) return c.s && c.s->steady;
    if (n->kind == IRON_NODE_CONSTRUCT) return true;
    if (n->kind == IRON_NODE_METHOD_CALL) return false;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
    if (is_type_name(ce->callee)) return true;
    const Iron_Node *run = iron_borrow_called_lambda(ce->callee);
    const Iron_Symbol *f = ce->callee && ce->callee->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
    return (run && run->kind == IRON_NODE_LAMBDA) || (f && !f->decl_node);
}

static bool values_visit(Iron_Visitor *v, Iron_Node *n) {
    Handles *h = v->ctx;
    enter(h, n);
    if (n->kind == IRON_NODE_VAL_DECL || n->kind == IRON_NODE_VAR_DECL || n->kind == IRON_NODE_ASSIGN) {
        ptrdiff_t at = arraddnptr(h->starts, 1) - h->starts;
        h->starts[at].node = n;
        h->starts[at].seq = h->seq;
    }
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_AWAIT ||
        (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel) ||
        ((n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) &&
         !h->odd && !is_steady_call(h, n)))
        h->odd = true;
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
                                             .part = parts ? NULL : part_name(i),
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
                    pattern_values(h, ((const Iron_MatchCase *)m->cases[i])->pattern, m->subject, true);
            break;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
            if (a->target && a->target->kind == IRON_NODE_IDENT) {
                const Iron_Symbol *sym = ((const Iron_Ident *)a->target)->resolved_sym;
                if (sym && !is_global(sym->decl_node))
                    add_value(h, sym->decl_node, (Value){ .how = VALUE_WHOLE, .expr = a->value, .name = sym->name });
            } else {
                store_into(h, a->target, (Value){ .how = VALUE_INTO, .expr = a->value, .fixed = true, .place = a->target,
                                                  .shared = handles_before(a->target, true) > 0,
                                                  .inside = handles_before(a->target, false) }, false);
            }
            break;
        }
        case IRON_NODE_METHOD_CALL:
            arrput(h->picks, (const Iron_Node *)n);
            call_values(h, n);
            break;
        case IRON_NODE_CALL:
        case IRON_NODE_CONSTRUCT:
            arrput(h->picks, (const Iron_Node *)n);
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
    if (arrlen(h->starts) && arrlast(h->starts).node == n) {
        int start = arrpop(h->starts).seq;
        hmput(h->ends, start, h->seq);
    }
    if (arrlen(h->bodies) && arrlast(h->bodies) == n) (void)arrpop(h->bodies);
    leave(h, n);
}

static bool has_value(const Value *values, const Value *v) {
    for (ptrdiff_t i = 0; i < arrlen(values); i++)
        if (values[i].how == v->how && values[i].expr == v->expr && values[i].global == v->global &&
            values[i].seq == v->seq && values[i].fact == v->fact && values[i].inside <= v->inside &&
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
                !(carries(h, type_of(from->expr)) || is_pointer(type_of(from->expr))))
                continue;
            bool same = from->how == VALUE_WHOLE && from->expr->kind == IRON_NODE_IDENT;
            Iron_Visitor v = { &s, named_visit, NULL };
            iron_ast_walk((Iron_Node *)from->expr, &v);
            for (ptrdiff_t i = 0; i < arrlen(s.out); i++) {
                Value to = it.v;
                to.name = s.out[i]->name;
                to.fixed = false;
                if (!same) to.field = NULL;
                /* What the value was made of is less deep than the value. */
                if (!root_of(from->expr) && to.inside > 1) to.inside = 1;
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
 * (slot_bit), BY_ANY for what is not followed (what foreign code or a
 * function value returned, a closure's parameter, the counter of a parallel
 * `for`), and BY_COUNT when
 * it may differ from one turn of a loop in the function to the next. With no
 * bit, or BY_COUNT alone, two calls of the function find the same values in
 * the same order: a global is the same for both. The answer is never too
 * small. Without the order of the statements: every value a local is given
 * counts, and whatever decides whether it is given. What a function in view
 * gives, or changes, is up to its arguments when it is `steady`. */
#define BY_ANY   IRON_BORROW_BY_OTHER
#define BY_COUNT ((uint64_t)1 << 62)

typedef struct { uint64_t chosen, all; bool skips; } Guards;

static uint64_t depends_on(Handles *h, const Iron_Node *e, bool inside);

/* The first question of the kind, or one already being answered? */
static bool meet(Handles *h, const void *what) {
    if (hmgeti(h->met, what) >= 0) return false;
    hmput(h->met, what, 1);
    return true;
}

/* The body of a parallel `for` whose turns are asked about, when only the
 * writes are (iron_borrow_handle_writes): what is around it is the same for
 * all of them. */
static bool around_turns(const Handles *h, int scope) {
    const Iron_Node *n = h->scopes[scope].node;
    return !h->own && n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel;
}

/* The parameters whose value holds handles. How many a list of them has, and
 * whether one is there, is a part of the way to them where that says how
 * often a loop turns: two lists that share an element have it in both
 * loops. */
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

/* What a loop goes over. The elements of a list of handles are on the way to
 * what is written; for those only what picks the list counts. */
static uint64_t depends_on_turns(Handles *h, const Iron_Node *e) {
    bool before = h->turns;
    h->turns = true;
    uint64_t by = depends_on(h, e, true);
    h->turns = before;
    return e && holds_handles(h, type_of(e)) ? by & ~handle_params(h) : by;
}

/* How often a loop turns. */
static uint64_t depends_on_loop(Handles *h, const Iron_ForStmt *f) {
    if (f->is_parallel) return BY_ANY;
    if (f->iterable && f->iterable->kind == IRON_NODE_ARRAY_LIT) return 0;
    return depends_on_turns(h, f->iterable);
}

static uint64_t depends_on_condition(Handles *h, const Iron_Node *n);

/* What decides whether the statements in the scope run. */
static uint64_t depends_on_scope(Handles *h, int scope) {
    if (h->scopes[scope].judged) return h->scopes[scope].by;
    if (!meet(h, h->scopes[scope].node)) return 0;
    bool before = h->turns;
    h->turns = true;
    uint64_t by = depends_on_condition(h, h->scopes[scope].node);
    h->turns = before;
    return by;
}

static uint64_t depends_on_condition(Handles *h, const Iron_Node *n) {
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
    for (int i = scope_at(h, at, -1); i >= 0 && !around_turns(h, i); i = h->scopes[i].up)
        if (h->scopes[i].kind != SCOPE_PLAIN) outer = i;
    return outer;
}

/* It is in the loop, and leaves more than that. */
static bool returns_from(const Handles *h, const Leave *l, int loop) {
    return loop >= 0 && in_scope(h, loop, l->seq) && (l->loop < 0 || h->scopes[l->loop].start < h->scopes[loop].start);
}

/* Where the value asked about is read. */
static int reader_of(const Handles *h) { return h->judging >= 0 ? h->scopes[h->judging].start : h->asked; }

/* What decides whether a local is given the value of that number, as a part
 * of the question being answered: each loop is looked at once. A condition
 * around the reader as well, and in no loop or around the declaration of the
 * local (`born`), has been met by
 * whoever asks: in `if i < 9 { for h in xs { poke(h) } }` it does not say
 * which `h` it is. */
static uint64_t depends_on_way_to(Handles *h, int at, int born) {
    uint64_t by = 0;
    int outer = outer_loop(h, at);
    int reader = reader_of(h);
    for (int i = scope_at(h, at, -1); i >= 0 && !around_turns(h, i); i = h->scopes[i].up) {
        if (h->scopes[i].kind == SCOPE_PLAIN && reader != NOWHERE && in_scope(h, i, reader) &&
            (outer_loop(h, h->scopes[i].start) < 0 || (born != NOWHERE && in_scope(h, i, born))))
            continue;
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
        int before = h->judging;
        h->judging = scope;
        uint64_t by = depends_on_scope(h, scope);
        h->judging = before;
        h->scopes[scope].by = by;
        h->scopes[scope].judged = true;
    }
    return h->scopes[scope].by;
}

/* What decides whether the node of that number runs: the conditions around
 * it, and those of a `return`, a `break` or a `continue` that would have
 * passed it by. `chosen`: of these, what may differ between the turns of a
 * loop around it, so that one turn has it and another has not; `skips`: some
 * of it may, whatever the parameters are. */
static Guards guards_at(Handles *h, int at) {
    Guards g = { 0, 0, false };
    if (at == NOWHERE) return g;
    int outer = outer_loop(h, at);
    for (ptrdiff_t k = -1; k < arrlen(h->leaves); k++) {
        const Leave *l = k < 0 ? NULL : &h->leaves[k];
        int seq = l ? l->seq : at;
        bool same = outer >= 0 && (!l || returns_from(h, l, outer) || (l->loop >= 0 && in_scope(h, l->loop, at)));
        if (l && ((!same && l->loop >= 0) || (seq > at && (!same || l->goes_on)))) continue;
        for (int i = scope_at(h, seq, -1); i >= 0 && !around_turns(h, i); i = h->scopes[i].up) {
            uint64_t by = judge_scope(h, i);
            g.all |= by & ~BY_COUNT;
            if (same && (by & (BY_COUNT | BY_ANY))) g.chosen |= by & ~BY_COUNT;
            if (same && (by & BY_COUNT) && h->scopes[i].kind == SCOPE_PLAIN) g.skips = true;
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
    h->way.skips = h->way.skips || g.skips;
}

/* What says which place is at the end of the way: with a loop that counts it
 * also what tells one turn of the loop from another. */
static uint64_t way_by(const Handles *h) { return h->way.needs | (h->way.counted ? h->way.chosen : 0); }

/* Something on the way is chosen by what `by` says: is the way still fixed? */
static bool decided_by(Handles *h, uint64_t by) {
    if (!h->way.fixed) return false;
    add_guards(h, h->asked);
    h->way.needs |= by & ~BY_COUNT;
    if (by & BY_COUNT) h->way.counted = true;
    if (way_by(h) & BY_ANY) h->way.fixed = false;
    return h->way.fixed;
}

/* What the parameters in `bits` depend on, where the call gives them. */
static uint64_t depends_on_given(Handles *h, const Call *c, uint64_t bits) {
    uint64_t by = bits & BY_ANY;
    bits &= ~BY_ANY;
    if (!bits) return by;
    hmfree(h->met);
    h->met = NULL;
    for (ptrdiff_t i = 0; i < arrlen(c->args); i++) {
        if (!(slot_bit(c->args[i].slot) & bits)) continue;
        by |= depends_on(h, c->args[i].expr, true);
    }
    for (ptrdiff_t i = 0; i < arrlen(c->args); i++) bits &= ~slot_bit(c->args[i].slot);
    return bits ? by | BY_ANY : by;
}

/* Does the callee go by one element (1), or by two for two parts of what it
 * returns (2)? */
static int elements_in(const Iron_BorrowFixedSet *set) {
    const Iron_BorrowFixed *one = NULL;
    for (int i = 0; i < set->count; i++) {
        const Iron_BorrowFixed *f = &set->items[i];
        if (!f->element) continue;
        if (one && one->what == f->what && one->at && f->at && !same_name(one->at, f->at)) return 2;
        if (!one || !one->at) one = f;
    }
    return one != NULL;
}

static int elements_of_call(const Handles *h, const Iron_Node *n) {
    Call c;
    call_of(h, n, &c);
    int most = 0;
    for (int i = 0; c.told && i < c.s->param_count; i++) {
        int k = elements_in(&c.s->params[i].fixed);
        most = k > most ? k : most;
    }
    for (int i = 0; c.told && i < c.s->changed_global_count; i++) most |= elements_in(&c.s->changed_globals[i].fixed) > 0;
    for (int i = 0; c.told && i < c.s->handed_global_count; i++) {
        int k = elements_in(&c.s->handed_globals[i].fixed);
        most = k > most ? k : most;
    }
    arrfree(c.args);
    return most;
}

/* Does the function reach an element by a call that is not `but`, or by a
 * loop, or two of them by that one? With no `but` a loop is not looked at. */
static bool calls_pick(Handles *h, const Iron_Node *but) {
    for (ptrdiff_t i = 0; i < arrlen(h->picks); i++) {
        const Iron_Node *p = h->picks[i];
        if (p->kind == IRON_NODE_INDEX) continue;
        if (p->kind == IRON_NODE_FOR) {
            if (but && holds_handles(h, type_of(((const Iron_ForStmt *)p)->iterable))) return true;
            continue;
        }
        if (elements_of_call(h, p) > (p == but)) return true;
    }
    return false;
}

/* A loop says which it is, so that every turn has each of them. Outside of
 * one a name that is given several values has one of them at a time. */
static bool counts(const Handles *h, uint64_t by) { return (by & BY_COUNT) && outer_loop(h, h->asked) >= 0; }

/* The way goes through a callee that says `f`: is it fixed from here on? An
 * element the callee goes by may be one of several the turns choose from
 * here, as for an index (element_on_way). */
static bool by_callee(Handles *h, const Call *c, const Iron_BorrowFixed *f) {
    if (!h->way.fixed) return false;
    uint64_t when = depends_on_given(h, c, f->when);
    h->way.all |= when & ~BY_COUNT;
    if (when & (BY_COUNT | BY_ANY)) h->way.chosen |= when & ~BY_COUNT;
    if (when & BY_COUNT) h->way.skips = true;
    uint64_t by = depends_on_given(h, c, f->by);
    if (!decided_by(h, by)) return false;
    if (!f->element) return true;
    h->way.element = true;
    if (counts(h, by) || !h->way.all) return true;
    bool more = calls_pick(h, c->node);
    for (ptrdiff_t i = 0; !more && i < arrlen(h->picks); i++) more = h->picks[i]->kind == IRON_NODE_INDEX;
    return !more || decided_by(h, h->way.all);
}

/* What a call gives, or changes, depends on. */
static uint64_t depends_on_call(Handles *h, const Iron_Node *n) {
    Call c;
    call_of(h, n, &c);
    uint64_t by = (is_built_in(n, &c) || (c.told && c.s->steady)) && !hidden_by(h, &c).odd ? 0 : BY_ANY;
    for (ptrdiff_t i = 0; !(by & BY_ANY) && i < arrlen(c.args); i++) by |= depends_on(h, c.args[i].expr, true);
    arrfree(c.args);
    return by;
}

/* The indices of a place. */
static uint64_t depends_on_place(Handles *h, const Iron_Node *e) {
    uint64_t by = 0;
    while (e) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            e = ((const Iron_FieldAccess *)e)->object;
        } else if (e->kind == IRON_NODE_UNARY) {
            e = ((const Iron_UnaryExpr *)e)->operand;
        } else if (e->kind == IRON_NODE_INDEX) {
            by |= depends_on(h, ((const Iron_IndexExpr *)e)->index, true);
            e = ((const Iron_IndexExpr *)e)->object;
        } else if (e->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            for (int i = 0; i < mc->arg_count; i++) by |= depends_on(h, mc->args[i], true);
            e = mc->object;
        } else {
            break;
        }
    }
    return by;
}

/* A local, or a parameter. `inside`: what is read is behind the handle the
 * local is, when it is one. */
static uint64_t depends_on_binding(Handles *h, const Iron_Symbol *sym, bool inside) {
    const Iron_Node *d = sym->decl_node;
    int slot = d->kind == IRON_NODE_PARAM || d == h->decl ? slot_of(h, sym) : -1;
    uint64_t by = slot_bit(slot);
    ptrdiff_t at = hmgeti(h->values, d);
    if (at < 0) return slot < 0 ? BY_ANY : by;
    if (!meet(h, inside ? (const void *)sym : (const void *)((const char *)sym + 1))) return by;
    const Value *values = h->values[at].value;
    int given = 0;
    /* A declaration that gives a value is the first to do so. */
    bool gives = d->kind == IRON_NODE_FOR || (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->init) ||
                 (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->init);
    int born = gives && arrlen(values) ? values[0].seq : NOWHERE;
    for (ptrdiff_t i = 0; i < arrlen(values); i++) {
        const Value *v = &values[i];
        if (v->name && sym->name && strcmp(v->name, sym->name) != 0) continue;
        bool behind = v->how != VALUE_WHOLE && v->how != VALUE_PART;
        if (behind && !inside && v->shared) continue;
        /* What a call changes is changed after its arguments are read. */
        if (behind && v->call && v->seq == reader_of(h) && !turns_back(h, v->seq, v->seq, NOWHERE)) continue;
        if (!v->expr && !v->call) return BY_ANY;
        given += !behind;
        if (v->call) by |= depends_on_call(h, v->call);
        if (v->place) {
            /* (stored by another name: which object that is, is said too) */
            const Iron_Symbol *root = root_of(v->place);
            by |= depends_on_place(h, v->place);
            if (root && root->decl_node && root->decl_node != d && !is_global(root->decl_node))
                by |= depends_on_binding(h, root, false);
        }
        if (v->expr) by |= d->kind != IRON_NODE_FOR ? depends_on(h, v->expr, inside)
            : ((const Iron_ForStmt *)d)->is_parallel ? BY_ANY
            : holds_handles(h, type_of(v->expr)) ? depends_on(h, v->expr, true) | BY_COUNT
                                                 : depends_on_turns(h, v->expr) | BY_COUNT;
        by |= depends_on_way_to(h, v->seq, born);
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
            return depends_on_binding(h, sym, inside);
        }
        case IRON_NODE_FIELD_ACCESS: {
            /* A number in an object that is no handle is in the object itself. */
            const Iron_Node *in = ((const Iron_FieldAccess *)e)->object;
            return depends_on(h, in, is_handle(type_of(in)) || is_pointer(type_of(in)) || (inside && !is_scalar(type_of(e))));
        }
        case IRON_NODE_INDEX:
            return depends_on(h, ((const Iron_IndexExpr *)e)->object, true) |
                   depends_on(h, ((const Iron_IndexExpr *)e)->index, true);
        case IRON_NODE_SLICE:
            return depends_on(h, ((const Iron_SliceExpr *)e)->object, true) |
                   depends_on(h, ((const Iron_SliceExpr *)e)->start, true) |
                   depends_on(h, ((const Iron_SliceExpr *)e)->end, true);
        case IRON_NODE_UNARY: {
            const Iron_Node *of = ((const Iron_UnaryExpr *)e)->operand;
            return depends_on(h, of, inside || is_pointer(type_of(of)));
        }
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            if (is_null(b->left) || is_null(b->right)) {
                const Iron_Node *x = is_null(b->left) ? b->right : b->left;
                uint64_t by = depends_on(h, x, false);
                return h->turns && is_handle(type_of(x)) ? by & ~handle_params(h) : by;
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
            if (ce->desugared) return depends_on(h, ce->desugared, inside);
            const Iron_Ident *f = ce->callee && ce->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)ce->callee : NULL;
            if (!f || !f->name || !f->resolved_sym || f->resolved_sym->decl_node ||
                (strcmp(f->name, "range") != 0 && strcmp(f->name, "len") != 0 && strcmp(f->name, "min") != 0 &&
                 strcmp(f->name, "max") != 0))
                return depends_on_call(h, e);
            uint64_t by = 0;
            for (int i = 0; i < ce->arg_count; i++) by |= depends_on(h, ce->args[i], true);
            return by;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            if (is_type_name(mc->object) || orders(type_of(mc->object)) || !mc->method || !plain_read(mc->object, mc->method))
                return depends_on_call(h, e);
            uint64_t by = depends_on(h, mc->object, true);
            if (h->turns && strcmp(mc->method, "len") == 0 && holds_handles(h, type_of(mc->object))) by &= ~handle_params(h);
            for (int i = 0; i < mc->arg_count; i++) by |= depends_on(h, mc->args[i], true);
            return by;
        }
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)e;
            return ce->desugared ? depends_on(h, ce->desugared, inside) : depends_on_call(h, e);
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            uint64_t by = 0;
            for (int i = 0; i < ((const Iron_EnumConstruct *)e)->arg_count; i++)
                by |= depends_on(h, ((const Iron_EnumConstruct *)e)->args[i], true);
            return by;
        }
        case IRON_NODE_RC:   return depends_on(h, ((const Iron_RcExpr *)e)->inner, true);
        case IRON_NODE_HEAP: return depends_on(h, ((const Iron_HeapExpr *)e)->inner, true);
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

/* The name stands for one value from its declaration on. */
static bool given_once(Handles *h, const Iron_Symbol *sym) {
    ptrdiff_t at = sym && sym->decl_node ? hmgeti(h->values, sym->decl_node) : -1;
    return at < 0 || arrlen(h->values[at].value) < 2;
}

/* Does the function also reach an element of the same list in another way?
 * Which one it is may then be up to the turn: `if i == 0 { a[0] } else
 * { a[1] }`, `for x in a { if x.id == i { return x } }; return a[0]`. */
static bool picks_another(Handles *h, const Iron_Node *list, const Iron_Node *index) {
    const Iron_Symbol *root = root_of(list);
    for (ptrdiff_t i = 0; i < arrlen(h->picks); i++) {
        const Iron_Node *p = h->picks[i];
        if (p->kind == IRON_NODE_CALL || p->kind == IRON_NODE_CONSTRUCT) continue;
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
            ((const Iron_Ident *)at)->resolved_sym == ((const Iron_Ident *)index)->resolved_sym &&
            given_once(h, ((const Iron_Ident *)at)->resolved_sym))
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
    h->way.field = NULL;
    h->way.elem = ELEM_NONE;
    h->way.below = true;
    enters(h, e->kind == IRON_NODE_INDEX         ? ((const Iron_IndexExpr *)e)->object
              : e->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)e)->object : NULL);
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
    if (!decided_by(h, by)) return false;
    if (counts(h, by)) return true;
    h->way.element = true;
    if (h->way.all && (picks_another(h, list, index) || calls_pick(h, NULL)) && !decided_by(h, h->way.all)) return false;
    if (index->kind == IRON_NODE_INT_LIT) h->way.elem = strtol(((const Iron_IntLit *)index)->value, NULL, 0);
    return true;
}

/* ── Following a handle ──────────────────────────────────────────────────── */

static void ask(Handles *h, const Iron_Node *e, Ask what);
static void ask_function(Handles *h, const Iron_Node *f, Ask what);

/* Asked is what is read: a function value is followed on a way of its own
 * there (`of_function`). */
static bool reads_only(const Handles *h) { return h->path != NULL; }

static void found(Handles *h, Origin o) {
    o.path = h->path;
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        Origin *f = &h->found[i];
        if (f->slot != o.slot || f->direct != o.direct) continue;
        if (f->shared != o.shared || f->fixed != o.fixed || f->by != o.by || f->when != o.when || f->element != o.element || f->inside != o.inside || f->path != o.path ||
            !same_name(f->field, o.field))
            continue;
        if (o.slot >= 0 || (f->global->decl == o.global->decl && strcmp(f->global->name, o.global->name) == 0)) return;
    }
    arrput(h->found, o);
}

/* A handle that came from the parameter `slot`, or from `g`, by the way so
 * far. */
static Origin origin(Handles *h, int slot, const Iron_BorrowGlobal *g, bool fixed) {
    Origin o = { .slot = slot, .global = g };
    if (!fixed || !h->way.fixed) return o;
    add_guards(h, h->asked);
    uint64_t by = way_by(h);
    /* In a function that calls itself, what decides how often it does says
     * what it is given in the end: `if k == 0 { poke(xs[j]) } else
     * { f(xs, k - 1, j + 1) }`. */
    if (by && h->own && !h->own->steady) by |= h->way.all;
    if (by & BY_ANY) return o;
    o.fixed = true;
    o.by = by;
    o.when = h->way.all;
    o.element = h->way.element || (h->way.counted && h->way.chosen);
    o.inside = (uint8_t)h->way.inside;
    o.field = slot < 0 ? NULL : h->way.field ? h->way.field : h->way.below ? IRON_BORROW_ANY_FIELD : NULL;
    return o;
}

/* The global an identifier names, as a summary lists it. */
static void found_global(Handles *h, const Iron_Symbol *sym) {
    if (!sym->name || iron_borrow_global_is_guarded(sym->decl_node, sym->name)) return;
    for (ptrdiff_t i = 0; i < arrlen(h->named); i++)
        if (h->named[i]->decl == sym->decl_node && strcmp(h->named[i]->name, sym->name) == 0) {
            found(h, origin(h, -1, h->named[i], true));
            return;
        }
    Iron_BorrowGlobal *g = calloc(1, sizeof(*g));
    if (!g) return;
    g->name = sym->name;
    g->decl = sym->decl_node;
    arrput(h->named, g);
    found(h, origin(h, -1, g, true));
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

/* More fixed ways than this are not told apart in one question: the rest is
 * only what may be. */
#define WAYS_MAX 400

static bool first_time(Handles *h, const Iron_Node *decl, const char *name, const char *field, Ask what) {
    if (hmlen(h->seen) > WAYS_MAX) h->way.fixed = false;
    SeenKey k;
    memset(&k, 0, sizeof(k));
    k.decl = decl;
    k.name = name;
    k.field = field;
    k.path = h->path;
    k.ask = (int)what + (h->of_function ? 16 : 0);
    k.seq = h->asked;
    k.read = h->way.fixed ? h->read : 0;
    k.fixed = h->way.fixed;
    k.below = h->way.fixed ? h->way.field : NULL;
    k.elem = h->way.fixed ? h->way.elem : ELEM_NONE;
    k.chosen = h->way.fixed ? h->way.chosen : 0;
    k.all = h->way.fixed ? h->way.all : 0;
    k.needs = h->way.fixed ? h->way.needs : 0;
    k.on = h->way.fixed ? (h->way.below ? 1 : 0) | (h->way.counted ? 2 : 0) |
                             (h->way.element ? 4 : 0) | (h->way.skips ? 8 : 0) | 16 * h->way.inside : 0;
    if (h->path && h->read_steps >= READ_STEPS_MAX) {
        k.object = h->object;
        k.object_name = h->object_name;
        if (hmgeti(h->seen_all, k) >= 0) return false;
        hmput(h->seen_all, k, 1);
        return true;
    }
    if (h->path) h->read_steps++;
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

/* The value being read has the way `w` below it: is it by what is at `at`? */
static bool goes_by(const Way *w, const char *at) {
    if (!at) return true;
    if (w->field) return strcmp(w->field, at) == 0;
    return w->elem == ELEM_EACH ? !w->skips && *at >= '0' && *at <= '9' : same_name(part_name(w->elem), at);
}

/* What the call was given for `a` is on the way as `f` says, with the way
 * `below` from there on. */
static void ask_fact(Handles *h, const Call *c, const Iron_Node *a, const Iron_BorrowFixed *f, Way below, Ask what) {
    Way before = h->way;
    if (by_callee(h, c, f)) {
        const char *field = f->field ? f->field : below.field;
        bool named = field && *field != '*';
        bool whole = !f->field && !below.field;
        h->way.field = NULL;
        h->way.elem = whole ? below.elem : ELEM_NONE;
        h->way.below = !whole || below.below;
        h->way.inside = below.inside + f->inside < ANY_DEPTH ? below.inside + f->inside : ANY_DEPTH;
        if (named) ask_field(h, a, field, what);
        else ask(h, a, what);
    }
    h->way = before;
}

/* The callee surely hands on what it is given for `a`: as `what`, at a place
 * the way goes by. */
static void ask_facts(Handles *h, const Call *c, const Arg *a, Iron_BorrowFixedKind kind, Ask what) {
    const Iron_BorrowFixedSet *set = &iron_borrow_summary_param(c->s, a->slot)->fixed;
    for (int i = 0; h->way.fixed && i < set->count; i++) {
        const Iron_BorrowFixed *f = &set->items[i];
        if (f->what != kind || !goes_by(&h->way, f->at)) continue;
        Way below = h->way;
        if (f->at) {
            below.field = NULL;
            below.elem = ELEM_NONE;
            below.below = true;
        }
        ask_fact(h, c, a->expr, f, below, what);
    }
}

/* The callee hands on what `g` holds. */
static void found_handed(Handles *h, const Call *c, const Iron_BorrowGlobal *g, Iron_BorrowFixedKind kind) {
    bool fixed = false;
    for (int i = 0; c && h->way.fixed && i < g->fixed.count; i++) {
        const Iron_BorrowFixed *f = &g->fixed.items[i];
        if (f->what != kind || !goes_by(&h->way, f->at)) continue;
        Way before = h->way;
        if (by_callee(h, c, f)) {
            Origin o = origin(h, -1, g, true);
            fixed = fixed || o.fixed;
            found(h, o);
        }
        h->way = before;
    }
    if (!fixed) found(h, (Origin){ .slot = -1, .global = g });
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
        if (v->inside > h->way.inside) continue;
        /* The call that surely leaves a value in the field says so itself. */
        bool told = false;
        for (ptrdiff_t k = 0; field && (v->how == VALUE_CHANGED || v->call) && k < arrlen(values); k++)
            told = told || (k != i && values[k].how == VALUE_INTO && values[k].fixed && values[k].seq == v->seq &&
                            (!v->fixed || k < i) && values[k].field && strcmp(values[k].field, field) == 0);
        n += !told && before(h, v->seq, h->read);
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
 * cur.next`, `cur = n`): how far the binding has gone is not in the way.
 * What says so. */
static uint64_t walks(Handles *h, const Value *values, const Iron_Node *decl, const char *name) {
    uint64_t by = 0;
    for (ptrdiff_t i = 0; i < arrlen(values); i++) {
        const Value *v = &values[i];
        if (v->how != VALUE_WHOLE || !v->expr || scope_at(h, v->seq, SCOPE_LOOP) < 0) continue;
        if (v->name && name && strcmp(v->name, name) != 0) continue;
        Mention m = { decl, name, false };
        Iron_Visitor see = { &m, mention_visit, NULL };
        iron_ast_walk((Iron_Node *)v->expr, &see);
        const Iron_Symbol *from = root_of(v->expr);
        ptrdiff_t at = !m.found && from && from->decl_node != decl ? hmgeti(h->values, from->decl_node) : -1;
        for (ptrdiff_t k = 0; at >= 0 && !m.found && k < arrlen(h->values[at].value); k++)
            if (h->values[at].value[k].expr) iron_ast_walk((Iron_Node *)h->values[at].value[k].expr, &see);
        if (!m.found) continue;
        by |= guards_at(h, v->seq).chosen | h->way.chosen;
        for (int k = scope_at(h, v->seq, -1); k >= 0; k = h->scopes[k].up)
            if (h->scopes[k].kind == SCOPE_LOOP) by |= judge_scope(h, k) & ~BY_COUNT;
    }
    return by;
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

/* May the loop end before its last round? */
static bool left_early(const Handles *h, const Iron_Node *loop) {
    for (ptrdiff_t i = 0; i < arrlen(h->scopes); i++)
        for (ptrdiff_t k = 0; h->scopes[i].node == loop && k < arrlen(h->leaves); k++)
            if (in_scope(h, (int)i, h->leaves[k].seq) && !h->leaves[k].goes_on &&
                (h->leaves[k].loop < 0 || h->scopes[h->leaves[k].loop].start <= h->scopes[i].start))
                return true;
    return false;
}

/* `field`: only what is in that field of the binding is asked about. */
static void ask_values(Handles *h, const Iron_Node *decl, const char *name, const char *field, Ask what) {
    add_guards(h, h->asked);
    if (!first_time(h, decl, name, field, what)) return;
    ptrdiff_t at = hmgeti(h->values, decl);
    /* Whatever is stored in what a handle shares, the handle is the same. */
    int changed = at >= 0 && (field || what == ASK_WITHIN) ? changed_since(h, h->values[at].value, name, field) : 0;
    Way way = h->way;
    if (at >= 0 && way.fixed) {
        decided_by(h, walks(h, h->values[at].value, decl, name));
        way = h->way;
    }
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
                        decided_by(h, BY_COUNT);
            if (changed || (v.how == VALUE_PART && !v.fixed && !each)) h->way.fixed = false;
            /* Not each round has its turn: the loop is left, or a later round
             * gives the name another value. */
            if (each) h->way.skips = h->way.skips || left_early(h, decl);
            int loop = scope_at(h, v.seq, SCOPE_LOOP);
            if (h->asked != NOWHERE && loop >= 0 && !around_turns(h, loop) && (!in_scope(h, loop, h->asked) || v.seq > h->asked))
                h->way.skips = true;
            if (v.how == VALUE_PART) {
                h->way.field = NULL;
                h->way.elem = each ? ELEM_EACH : ELEM_NONE;
                h->way.below = true;
                enters(h, v.expr);
            }
        }
        int asked = h->asked, read = h->read;
        const char *path = h->path;
        if (asked != NOWHERE) h->asked = v.seq;
        if (v.how == VALUE_PART && decl->kind == IRON_NODE_FOR) way_in(h, IRON_BORROW_READ_ITEM);
        else if (v.how != VALUE_WHOLE || v.global) way_any(h);
        /* `val p = h.page`: the handle is what it was then, after all of the
         * statement has run. */
        if (asked != NOWHERE && what == ASK_ITSELF && !field && v.how == VALUE_WHOLE && v.expr && is_handle(type_of(v.expr))) {
            ptrdiff_t end = hmgeti(h->ends, v.seq);
            if (end >= 0) h->read = h->ends[end].value;
        }
        if (v.global) found_handed(h, NULL, v.global, IRON_BORROW_FIXED_SELF);
        else if (v.how == VALUE_INTO && v.fact && h->way.fixed) {
            Call c;
            call_of(h, v.call, &c);
            ask_fact(h, &c, v.expr, v.fact, h->way, ASK_WITHIN);
            arrfree(c.args);
        } else if (v.how == VALUE_PART && v.part) ask_field(h, v.expr, v.part, ASK_WITHIN);
        else if (field && v.how == VALUE_WHOLE) ask_field(h, v.expr, field, what);
        else ask(h, v.expr, v.how == VALUE_WHOLE ? what : ASK_WITHIN);
        h->asked = asked;
        h->path = path;
        h->read = read;
    }
}

static void ask_field_of(Handles *h, const Iron_Node *object, const char *field, Ask what);

/* The field `field` of the value `object`. */
static void ask_field(Handles *h, const Iron_Node *object, const char *field, Ask what) {
    int inside = h->way.inside;
    enters(h, object);
    ask_field_of(h, object, field, what);
    h->way.inside = inside;
}

static void ask_field_of(Handles *h, const Iron_Node *object, const char *field, Ask what) {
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
    if (e && makes_object(h, e)) {
        /* The `init` says under which field it stored what it was given. */
        Call c;
        call_of(h, e, &c);
        bool told = c.told && iron_borrow_summary_self_slot(c.s) == 0;
        const char *path = h->path;
        if (told) way_any(h);
        for (ptrdiff_t i = 0; told && i < arrlen(c.args); i++) {
            const Iron_BorrowParamSummary *p = iron_borrow_summary_param(c.s, c.args[i].slot);
            if (!(p->hands & slot_bit(0)) ||
                (p->hands_field && *p->hands_field != '*' && strcmp(p->hands_field, field) != 0))
                continue;
            ask_along(h, c.args[i].expr, ASK_WITHIN, false);
            for (int k = 0; h->way.fixed && k < p->fixed.count; k++)
                if (p->fixed.items[k].what == IRON_BORROW_FIXED_SELF && same_name(p->fixed.items[k].at, field))
                    ask_fact(h, &c, c.args[i].expr, &p->fixed.items[k], h->way, ASK_WITHIN);
        }
        Way below = h->way;
        h->way.field = field;
        for (int g = 0; told && g < c.s->handed_global_count; g++)
            if (c.s->handed_globals[g].hands & slot_bit(0))
                found_handed(h, &c, &c.s->handed_globals[g], IRON_BORROW_FIXED_SELF);
        h->way = below;
        h->path = path;
        arrfree(c.args);
        if (told) return;
    }
    Way way = h->way;
    h->way.field = field;
    h->way.elem = ELEM_NONE;
    ask(h, object, ASK_WITHIN);
    h->way = way;
}

/* The globals whose handles a function with the summary `s` gives back, in
 * one of the places `where`. Which handle of the global it is, is not said. */
static void handed_out(Handles *h, const Iron_BorrowSummary *s, uint64_t where) {
    const char *path = h->path;
    way_any(h);
    for (int g = 0; s && g < s->handed_global_count; g++)
        if (s->handed_globals[g].hands & where)
            found(h, (Origin){ .slot = -1, .global = &s->handed_globals[g] });
    h->path = path;
}

/* What the functions a global holds may return: which of them runs is not
 * known here, so any global one of them reads that may lead to such an
 * object. */
static void held_results(Handles *h, const Iron_Node *global, const char *name) {
    if (!iron_borrow_type_holds_function(iron_borrow_type_of_global(global, name))) return;
    const Iron_Node *code = iron_borrow_code_of_global(h->table, global);
    const Iron_BorrowSummary *s = code ? iron_borrow_summary_of(h->table, code) : NULL;
    for (int i = 0; s && i < s->read_global_count; i++) {
        const Iron_BorrowGlobal *g = &s->read_globals[i];
        if (!g->decl || (carries(h, iron_borrow_type_of_global(g->decl, g->name)) &&
                         !iron_borrow_global_is_guarded(g->decl, g->name)))
            found(h, (Origin){ .slot = -1, .global = g });
    }
}

/* The binding `sym` names. `what` is ASK_STORAGE only for a pointer or a
 * view: the storage it points to. Of a function value the question is about
 * what it returns. */
static void ask_binding(Handles *h, const Iron_Symbol *sym, const Iron_Type *t, Ask what) {
    const Iron_Node *d = sym->decl_node;
    if (!d) return;
    if (d->kind == IRON_NODE_FUNC_DECL) {
        if (h->path) handed_out(h, iron_borrow_summary_of(h->table, d), IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_IN_RESULT);
        return;
    }
    if (is_global(d)) {
        found_global(h, sym);
        if (what == ASK_WITHIN || given_back(t)) held_results(h, d, sym->name);
        return;
    }
    if (given_back(t)) t = given_back(t);
    int slot = d->kind == IRON_NODE_PARAM || d == h->decl ? slot_of(h, sym) : -1;
    /* What a function that was given returns is the caller's to say. */
    if (slot >= 0 && h->of_function) return;
    ptrdiff_t given = slot >= 0 ? hmgeti(h->values, d) : -1;
    if (slot >= 0 && (given < 0 || holds_at(h, h->values[given].value, sym->name, NOWHERE, h->asked)))
    {
        bool own = what == ASK_ITSELF && is_handle(t);
        Origin o = origin(h, slot, NULL,
                          !(h->steps & slot_bit(slot)) &&
                              (given < 0 || what == ASK_ITSELF ||
                               !changed_since(h, h->values[given].value, sym->name, h->way.field)));
        o.shared = what == ASK_STORAGE ? 0 : own ? IRON_BORROW_SHARED_OWN : IRON_BORROW_SHARED_WITHIN;
        found(h, o);
    }
    ask_values(h, d, sym->name, NULL, what);
}

/* A write whose place names the parameter: the direct record has it, but
 * not that it is of one place. */
static void found_direct(Handles *h, const Iron_Symbol *sym) {
    int slot = h->way.fixed && !is_global(sym->decl_node) ? slot_of(h, sym) : -1;
    if (slot < 0) return;
    Origin o = origin(h, slot, NULL, true);
    o.direct = true;
    if (o.fixed) found(h, o);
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
            if (e->kind != IRON_NODE_FIELD_ACCESS) h->way.fixed = h->way.fixed && element_on_way(h, e);
            h->way.below = true;
            /* The nearest handle or pointer on the way in holds the place. */
            if (is_handle(type_of(in)) || is_pointer(type_of(in))) {
                /* `g.v`, `c.v` of a pointer `c`: the direct record has it,
                 * a parameter's handle excepted. */
                const Iron_Symbol *sym = in->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)in)->resolved_sym : NULL;
                bool direct = sym && (is_global(sym->decl_node) ||
                                      (is_pointer(type_of(in)) && slot_of(h, sym) >= 0));
                const char *path = h->path;
                if (path && *path) way_any(h);
                if (!direct || renamed) ask(h, in, is_handle(type_of(in)) ? ASK_ITSELF : ASK_STORAGE);
                else found_direct(h, sym);
                h->path = path;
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
            if (slot >= 0) found(h, origin(h, slot, NULL, true));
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

static void ask_call(Handles *h, const Iron_Node *n, Ask what) {
    const Iron_Node *run = n->kind == IRON_NODE_CALL
                               ? iron_borrow_called_lambda(((const Iron_CallExpr *)n)->callee) : NULL;
    if (run && run->kind == IRON_NODE_LAMBDA) {
        ask_values(h, run, NULL, NULL, what);
        return;
    }
    if (!first_time(h, n, NULL, NULL, what)) return;
    Call c;
    call_of(h, n, &c);
    const char *path = h->path;
    if (c.recv && orders(type_of(c.recv))) {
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
            bool fixed = false;
            if (what == ASK_STORAGE && !makes && iron_borrow_summary_param(c.s, c.args[i].slot)->to_result)
                hands |= itself;
            Way before = h->way;
            if (i == 0 && c.recv && gives_element(c.recv, mc)) {
                fixed = element_on_way(h, n);
            } else if (!makes && what == ASK_ITSELF) {
                ask_facts(h, &c, &c.args[i], IRON_BORROW_FIXED_RESULT, ASK_ITSELF);
                ask_facts(h, &c, &c.args[i], IRON_BORROW_FIXED_OUT_OF, ASK_WITHIN);
                if (any) ask_facts(h, &c, &c.args[i], IRON_BORROW_FIXED_IN_RESULT, ASK_WITHIN);
            } else if (!makes && what == ASK_WITHIN) {
                ask_facts(h, &c, &c.args[i], IRON_BORROW_FIXED_IN_RESULT, ASK_WITHIN);
            }
            if (hands & itself) {
                Way way = h->way;
                h->way.fixed = way.fixed && fixed && what != ASK_STORAGE;
                if (what == ASK_STORAGE) ask_storage(h, c.args[i].expr, true);
                else ask(h, c.args[i].expr, what);
                h->way = way;
            }
            way_any(h);
            h->way.field = NULL;   /* the callee's fields come before those of here */
            h->way.below = true;
            if (!makes && (hands & IRON_BORROW_HANDS_OUT_OF)) ask_along(h, c.args[i].expr, ASK_WITHIN, fixed);
            if ((hands & within) && any) ask_along(h, c.args[i].expr, ASK_WITHIN, fixed);
            h->way = before;
            h->path = path;
        }
        way_any(h);
        for (int g = 0; g < c.s->handed_global_count; g++)
            if ((c.s->handed_globals[g].hands & itself) ||
                ((c.s->handed_globals[g].hands & within) && any))
                found_handed(h, &c, &c.s->handed_globals[g],
                             makes ? IRON_BORROW_FIXED_SELF
                             : what == ASK_ITSELF && (c.s->handed_globals[g].hands & itself)
                                 ? IRON_BORROW_FIXED_RESULT : IRON_BORROW_FIXED_IN_RESULT);
        /* `run(func() -> shared Cell { return q }).n` */
        for (ptrdiff_t i = 0; h->path && i < arrlen(c.args); i++) {
            const Iron_Type *t = bare(type_of(c.args[i].expr));
            if (t && t->kind == IRON_TYPE_FUNC) ask(h, c.args[i].expr, ASK_WITHIN);
        }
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
        way_any(h);
        for (ptrdiff_t i = 0; i < arrlen(c.args); i++) {
            Way way = h->way;
            bool fixed = i == 0 && c.recv && gives_element(c.recv, mc) && way.fixed && element_on_way(h, n);
            ask_along(h, c.args[i].expr, ASK_WITHIN, fixed);
            h->way = way;
        }
        /* `F()` of a function value: what that returns. */
        if (h->path && n->kind == IRON_NODE_CALL && !c.decl) ask(h, ((const Iron_CallExpr *)n)->callee, ASK_WITHIN);
        /* A function value: what the function it is returns (#3699). */
        if (!reads_only(h) && !c.decl && n->kind == IRON_NODE_CALL) ask_function(h, ((const Iron_CallExpr *)n)->callee, what);
    }
    h->path = path;
    arrfree(c.args);
}

static void ask_value(Handles *h, const Iron_Node *e, Ask what);

/* `[g, k]`: whichever of them it is, a global has it. */
static bool all_global(const Iron_ArrayLit *a) {
    for (int i = 0; i < a->element_count; i++) {
        const Iron_Symbol *sym = root_of(a->elements[i]);
        if (!sym || !is_global(sym->decl_node)) return false;
    }
    return true;
}

/* What a call of the function value `f` returns (#3699). A function of the
 * program says so in its summary, a lambda of this function where it is
 * written, and a parameter is the caller's to say. */
static void ask_function(Handles *h, const Iron_Node *f, Ask what) {
    if (!f || !given_back(type_of(f)) || !carries(h, type_of(f))) return;
    h->way.fixed = false;   /* which object it returns is not known to be the same each time */
    const Iron_Node *fn = iron_borrow_function_value(f);
    if (!fn) fn = iron_borrow_global_callee(h->table, f);
    if (fn && fn->kind == IRON_NODE_LAMBDA) {
        ask_values(h, fn, NULL, NULL, what);
        return;
    }
    if (fn && fn->kind == IRON_NODE_FUNC_DECL) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(h->table, fn);
        uint64_t hands = IRON_BORROW_HANDS_RESULT;
        if (what == ASK_WITHIN || (what == ASK_ITSELF && returns_param_type(fn))) hands |= IRON_BORROW_HANDS_IN_RESULT;
        for (int g = 0; s && g < s->handed_global_count; g++)
            if (s->handed_globals[g].hands & hands)
                found(h, (Origin){ .slot = -1, .global = &s->handed_globals[g] });
        return;
    }
    while (f->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)f)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        f = ((const Iron_UnaryExpr *)f)->operand;
    if (f->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)f)->resolved_sym;
        if (sym) ask_binding(h, sym, type_of(f), what);
        return;
    }
    ask_value(h, f, f->kind == IRON_NODE_FIELD_ACCESS && what != ASK_STORAGE ? what : ASK_WITHIN);
}

static void ask(Handles *h, const Iron_Node *e, Ask what) {
    if (!e) return;
    if (!reads_only(h) && given_back(type_of(e))) {
        Way way = h->way;
        ask_function(h, e, what);
        h->way = way;
        return;
    }
    bool of_function = h->of_function;
    if (e->kind == IRON_NODE_LAMBDA) {
        /* Of a function value: what it returns. */
        if (!h->path || !carries(h, type_of(e))) return;
        h->of_function = false;
        ask_values(h, e, NULL, NULL, ASK_WITHIN);
    } else {
        if (h->path && e->kind != IRON_NODE_SPAWN && bare(type_of(e)) && bare(type_of(e))->kind == IRON_TYPE_FUNC)
            h->of_function = true;
        ask_value(h, e, what);
    }
    h->of_function = of_function;
}

static void ask_value(Handles *h, const Iron_Node *e, Ask what) {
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
            if (h->path && is_whole_object(fa)) {
                ask(h, fa->object, ASK_WITHIN);
                return;
            }
            const char *path = h->path;
            way_in(h, fa->field);
            ask_field(h, fa->object, fa->field, what);
            h->path = path;
            return;
        }
        case IRON_NODE_INDEX: {
            Way way = h->way;
            const char *path = h->path;
            bool fixed = way.fixed && element_on_way(h, e);
            way_in(h, IRON_BORROW_READ_ITEM);
            ask_along(h, ((const Iron_IndexExpr *)e)->object, ASK_WITHIN, fixed);
            h->way = way;
            h->path = path;
            return;
        }
        case IRON_NODE_SLICE:        ask_along(h, ((const Iron_SliceExpr *)e)->object, what, false); return;
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            const char *path = h->path;
            if (u->op != (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) way_any(h);
            if (u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS && what != ASK_ITSELF)
                ask_storage(h, u->operand, true);
            bool address = u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS;
            if (what != ASK_STORAGE) ask_along(h, u->operand, address ? what : ASK_WITHIN, address);
            h->path = path;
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
        case IRON_NODE_ARRAY_LIT: {
            const char *path = h->path;
            way_any(h);
            for (int i = 0; what == ASK_WITHIN && i < ((const Iron_ArrayLit *)e)->element_count; i++) {
                Way way = h->way;
                if (way.skips && all_global((const Iron_ArrayLit *)e)) way.skips = false;
                bool on = way.field ? same_name(way.field, part_name(i)) : (way.elem == ELEM_EACH && !way.skips) || way.elem == i;
                h->way.field = NULL;
                h->way.elem = ELEM_NONE;
                h->way.below = true;
                ask_along(h, ((const Iron_ArrayLit *)e)->elements[i], what, on);
                h->way = way;
            }
            h->path = path;
            return;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            const char *path = h->path;
            way_any(h);
            for (int i = 0; what == ASK_WITHIN && i < ((const Iron_EnumConstruct *)e)->arg_count; i++) {
                const Iron_EnumConstruct *ec = (const Iron_EnumConstruct *)e;
                Way way = h->way;
                h->way.field = NULL;
                h->way.elem = ELEM_NONE;
                h->way.below = true;
                ask_along(h, ec->args[i], what, ec->arg_count == 1 && way.field && same_name(way.field, ec->variant_name));
                h->way = way;
            }
            h->path = path;
            return;
        }
        default:
            return;
    }
}

static void begin(Handles *h, const void *object) {
    h->object = object;
    h->now = h->asked = h->read = h->seq;
    h->way = (Way){ .fixed = !h->none_yet, .elem = ELEM_NONE };
    hmfree(h->seen);
    h->seen = NULL;
    arrsetlen(h->found, 0);
}

/* ── Writes ──────────────────────────────────────────────────────────────── */

static void add_fixed(Handles *h, Iron_BorrowParamSummary *p, const Iron_BorrowFixed *f) {
    if (iron_borrow_fixed_add(&p->fixed, f, h->arena)) h->changed = true;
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

/* What was found is written. */
static void written(Handles *h) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        /* A write that is of one place for everybody is so however often. */
        Iron_BorrowFixed f = { .what = IRON_BORROW_FIXED_STORAGE, .by = o->by, .when = o->by || o->slot >= 0 ? o->when : 0,
                               .element = o->element, .inside = o->inside };
        if (o->slot < 0) {
            if (h->write && o->global->decl)
                h->write(h->write_ctx, h->at, o->global->decl, o->global->name, o->fixed);
            if (!h->own) continue;
            if (iron_borrow_summary_add_renamed_write(h->own, o->global, o->fixed ? &f : NULL, h->decl, h->arena))
                h->changed = true;
            continue;
        }
        const Iron_Param *given = h->result ? param_of_slot(h, o->slot) : NULL;
        if (given && !o->direct && iron_borrow_type_holds_function(given->resolved_type))
            h->result(h->write_ctx, h->at, (const Iron_Node *)given, o->shared != IRON_BORROW_SHARED_OWN);
        if (!h->own || o->slot >= h->own->param_count) continue;
        Iron_BorrowParamSummary *p = &h->own->params[o->slot];
        if (h->moves) grow(h, &p->moves);
        if (o->fixed) {
            f.what = o->shared == 0 ? IRON_BORROW_FIXED_STORAGE
                   : o->shared == IRON_BORROW_SHARED_OWN ? IRON_BORROW_FIXED_OWN : IRON_BORROW_FIXED_WITHIN;
            if (f.what == IRON_BORROW_FIXED_WITHIN) f.field = o->field;
            add_fixed(h, p, &f);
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

/* A write that names the place, or changes all of it. */
static const Iron_BorrowFixed WRITES_ONE = { .what = IRON_BORROW_FIXED_STORAGE };

/* `f`: how the write is of one place of what it is given, or NULL; of the
 * callee of `c`, unless it is WRITES_ONE. */
static void begin_write(Handles *h, const void *object, const Call *c, const Iron_BorrowFixed *f) {
    begin(h, object);
    if (!f) h->way.fixed = false;
    else if (f != &WRITES_ONE) by_callee(h, c, f);
}

/* `element`: the built-in method that writes the element it is told. */
static void write_storage(Handles *h, const Iron_Node *e, const Call *c, const Iron_BorrowFixed *f,
                          const Iron_Node *element) {
    begin_write(h, object_behind(type_of(e)), c, f);
    if (element) {
        h->way.fixed = h->way.fixed && element_on_way(h, element);
        h->way.elem = ELEM_NONE;
    }
    /* `g.bump()`, `poke(g)` for a pointer: recorded where the place names
     * the global. */
    const Iron_Node *place = e;
    while (place && place->kind == IRON_NODE_UNARY &&
           ((const Iron_UnaryExpr *)place)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        place = ((const Iron_UnaryExpr *)place)->operand;
    ask_storage(h, place, false);
    written(h);
}

/* A write of the place `e`: does it put a handle there? The parameter the
 * place starts at is known by its name. */
static void begin_moves(Handles *h, const Iron_Node *e, bool moves) {
    const Iron_Symbol *sym = moves ? root_of(e) : NULL;
    int slot = sym && h->own && !is_global(sym->decl_node) ? slot_of(h, sym) : -1;
    h->moves = moves;
    if (slot >= 0 && slot < h->own->param_count) grow(h, &h->own->params[slot].moves);
}

static void write_place(Handles *h, const Iron_Node *place, const Call *c, const Iron_BorrowFixed *f) {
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
    begin_write(h, object, c, f);
    ask_place(h, place, false);
    written(h);
}

/* `p`: the parameter of the callee of `c` it is given to, or NULL for one
 * that is not known. */
static void write_given(Handles *h, const Iron_Node *e, uint8_t shared, const Call *c, const Iron_BorrowParamSummary *p) {
    /* (of a function: the handle it returns) */
    const Iron_Type *t = given_back(type_of(e)) ? given_back(type_of(e)) : type_of(e);
    const void *object = object_behind(t);
    if ((shared & IRON_BORROW_SHARED_OWN) && is_handle(t)) {
        begin_write(h, object, NULL, NULL);
        ask(h, e, ASK_ITSELF);
        written(h);
        for (int i = 0; p && i < p->fixed.count; i++) {
            if (p->fixed.items[i].what != IRON_BORROW_FIXED_OWN) continue;
            begin_write(h, object, c, &p->fixed.items[i]);
            if (!h->way.fixed) continue;
            ask(h, e, ASK_ITSELF);
            written(h);
        }
    }
    if ((shared & IRON_BORROW_SHARED_WITHIN) || ((shared & IRON_BORROW_SHARED_OWN) && !is_handle(t))) {
        begin_write(h, NULL, NULL, NULL);
        ask(h, e, ASK_WITHIN);
        written(h);
        for (int i = 0; p && i < p->fixed.count; i++) {
            if (p->fixed.items[i].what != IRON_BORROW_FIXED_WITHIN) continue;
            begin(h, NULL);
            /* What is in that field, which the rest of the value is not. */
            ask_fact(h, c, e, &p->fixed.items[i], h->way, ASK_WITHIN);
            for (ptrdiff_t k = arrlen(h->found) - 1; k >= 0; k--)
                if (!h->found[k].fixed) arrdel(h->found, k);
            written(h);
        }
    }
}

/* The callee of `c` writes the storage of what it is given for `x`, or the
 * place itself (`place`). */
static void write_param(Handles *h, const Iron_Node *x, const Call *c, const Iron_BorrowParamSummary *p, bool place) {
    for (int i = -1; i < p->fixed.count; i++) {
        const Iron_BorrowFixed *f = i < 0 ? NULL : &p->fixed.items[i];
        if (f && f->what != IRON_BORROW_FIXED_STORAGE) continue;
        if (place) write_place(h, x, c, f);
        else write_storage(h, x, c, f, NULL);
    }
}

/* A callee writes a global where one of its parameters says: what is that
 * here? What it writes for everybody is in the summary already. */
static void write_globals(Handles *h, const Call *c) {
    for (int g = 0; g < c->s->changed_global_count; g++) {
        const Iron_BorrowGlobal *to = &c->s->changed_globals[g];
        for (int i = 0; i < to->fixed.count; i++) {
            if (!to->fixed.items[i].by) continue;
            begin_write(h, NULL, c, &to->fixed.items[i]);
            Origin o = origin(h, -1, to, true);
            if (o.fixed) found(h, o);
            written(h);
        }
    }
}

bool iron_borrow_function_writes_given(const Iron_BorrowSummaries *table, const Iron_Node *f) {
    const Iron_Node *fn = iron_borrow_function_value(f);
    if (!fn) fn = iron_borrow_global_callee(table, f);
    if (!fn) return true;
    if (fn->kind != IRON_NODE_FUNC_DECL) return false;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, fn);
    for (int k = 0; s && k < s->param_count; k++)
        if (s->params[k].shared_writes || s->params[k].writes || s->params[k].changes) return true;
    return !s;
}

bool iron_borrow_global_given_to(const Iron_BorrowGlobal *g, int slot) { return (g->hands & slot_bit(slot)) != 0; }

static void call_writes(Handles *h, const Iron_Node *n) {
    Call c;
    call_of(h, n, &c);
    ptrdiff_t count = arrlen(c.args);
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && c.recv && !orders(type_of(c.recv))) {
        /* (a declared method is a callee: its summary is read below) */
        bool element = writes_an_element(mc->method);
        begin_moves(h, c.recv, iron_builtin_receiver_use(type_of(c.recv), mc->method) == IRON_RECEIVER_CHANGED &&
                                   holds_handles(h, type_of(c.recv)));
        if (iron_builtin_receiver_use(type_of(c.recv), mc->method) == IRON_RECEIVER_CHANGED)
            write_storage(h, c.recv, NULL, !element || strncmp(mc->method, "set", 3) == 0 ? &WRITES_ONE : NULL,
                          element ? n : NULL);
    }
    int recv = c.recv ? 1 : 0;
    int first = c.decl && c.decl->kind == IRON_NODE_METHOD_DECL
                    ? iron_method_recv_count((const Iron_MethodDecl *)c.decl) : 0;
    for (ptrdiff_t i = 0; c.s && i < count; i++) {
        const Iron_Node *x = c.args[i].expr;
        int slot = c.args[i].slot;
        if (slot < 0) continue;
        const Iron_BorrowParamSummary *p = iron_borrow_summary_param(c.s, slot);
        begin_moves(h, x, moves_handles(&c, p));
        /* A `var` parameter writes the place it was given back, whatever
         * the place holds. */
        if (i >= recv && is_var_param(c.decl, first + (int)i - recv)) write_param(h, x, &c, p, true);
        else if ((iron_borrow_summary_writes_slot(c.s, slot) || p->changes) && !orders(type_of(x))) {
            if (i < recv && iron_native_method_changes_self(c.decl)) write_storage(h, x, NULL, &WRITES_ONE, NULL);
            else write_param(h, x, &c, p, false);
        }
        if (p->shared_writes) write_given(h, x, p->shared_writes, &c, p);
    }
    h->moves = true;
    if (c.s) write_globals(h, &c);
    /* What is changed out of sight is no write of the function for the
     * thread rule, but its caller is to know that something changes. */
    bool hidden = h->own && hidden_by(h, &c).changes;
    for (ptrdiff_t i = 0; hidden && i < count; i++) {
        begin(h, NULL);
        ask(h, c.args[i].expr, ASK_ITSELF);
        ask(h, c.args[i].expr, ASK_WITHIN);
        for (ptrdiff_t k = 0; k < arrlen(h->found); k++)
            if (h->found[k].slot >= 0 && h->found[k].slot < h->own->param_count) grow(h, &h->own->params[h->found[k].slot].moves);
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
    /* `for f in HANDLERS { f(g) }`: nothing shows which function runs. */
    const Iron_Node *held = NULL;
    if (n->kind == IRON_NODE_CALL && !c.decl && iron_borrow_value_call(h->table, n, &held) && !held) {
        for (ptrdiff_t i = 0; i < count; i++)
            if (!orders(type_of(c.args[i].expr))) write_given(h, c.args[i].expr, IRON_BORROW_SHARED_WITHIN, NULL, NULL);
    }
    /* A function given by name is called with what the call is given. */
    for (ptrdiff_t f = 0; f < count; f++) {
        const Iron_Type *ft = bare(type_of(c.args[f].expr));
        if (!ft || ft->kind != IRON_TYPE_FUNC) continue;
        if (!iron_borrow_function_writes_given(h->table, c.args[f].expr)) continue;
        for (ptrdiff_t i = 0; i < count; i++)
            if (i != f && !orders(type_of(c.args[i].expr)) && result_given(&c, i, f))
                write_given(h, c.args[i].expr, IRON_BORROW_SHARED_WITHIN, NULL, NULL);
        /* And with the handles of globals the callee gives it. */
        for (int g = 0; c.told && g < c.s->handed_global_count; g++) {
            if (!iron_borrow_global_given_to(&c.s->handed_globals[g], c.args[f].slot)) continue;
            begin(h, NULL);
            found(h, (Origin){ .slot = -1, .global = &c.s->handed_globals[g] });
            written(h);
        }
    }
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
        g->given = g->given || (s && s->handed_global_count) || iron_borrow_value_call(g->h->table, n, NULL);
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
                yes = v->global || is_given(h, v->expr);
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
    h->path = way_of(h, way);
    h->way.fixed = false;   /* asked of a write only */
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
    h->path = NULL;
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        if (o->slot < 0) {
            if (iron_borrow_summary_read_through(h->own, o->global, o->path, h->arena)) h->changed = true;
            continue;
        }
        /* (its own storage is not behind a handle; a type parameter may
         * be a handle and not look like one) */
        if (o->slot >= h->own->param_count || !o->shared) continue;
        const char *from = *o->path || o->shared == IRON_BORROW_SHARED_OWN ? o->path : IRON_BORROW_ANY_FIELD;
        if (iron_borrow_ways_add(&h->own->params[o->slot].reads, from, h->arena)) h->changed = true;
    }
}

static void reads_of(const Iron_Node *value, const Iron_BorrowWays *ways, Iron_BorrowCallRead **out) {
    for (int k = 0; k < ways->count; k++) arrput(*out, ((Iron_BorrowCallRead){ value, ways->list[k] }));
}

/* Is the callee the signature of an interface method, whose summary is
 * that of the methods it can run? */
static bool is_signature(const Call *c, const Iron_Node *n) {
    if (!c->decl || !c->recv || n->kind != IRON_NODE_METHOD_CALL) return false;
    return iron_borrow_interface_signature(behind(type_of(c->recv)), ((const Iron_MethodCallExpr *)n)->method) == c->decl;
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
            for (int i = 0; i < w->count; i++) {
                const char *star = strchr(w->list[i], '*');
                const Iron_Type *to = star ? NULL : iron_borrow_way_type(t, w->list[i]);
                char text[160];
                int n = snprintf(text, sizeof(text), "*%s",
                                 star ? star + 1 : is_handle(to) ? iron_borrow_object_name(behind(to)) : "");
                iron_borrow_ways_add(&any, n < (int)sizeof(text) ? text : IRON_BORROW_ANY_FIELD, arena);
            }
        }
        for (ptrdiff_t i = 0; i < arrlen(c->args); i++)
            if (i != f) reads_of(c->args[i].expr, &any, out);
    }
}

/* `s.add(k)`: the table runs `hash` and `equals` on the key it is given, and
 * on those it holds, which may read whatever a key leads to. */
static void key_reads(const Iron_BorrowSummaries *table, const Iron_Node *n, const Iron_BorrowWays *anything,
                      Iron_BorrowCallRead **out) {
    if (n->kind != IRON_NODE_METHOD_CALL || iron_borrow_call_target(table, n)) return;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    const Iron_Type *t = iron_receiver_type(type_of(mc->object));
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name ||
        (strcmp(t->object.decl->name, "Map") != 0 && strcmp(t->object.decl->name, "Set") != 0) || !t->object.elem ||
        iron_borrow_type_inert(t->object.elem) || is_handle(t->object.elem))
        return;
    reads_of(mc->object, anything, out);
    for (int i = 0; i < mc->arg_count; i++) reads_of(mc->args[i], anything, out);
}

void iron_borrow_call_reads(const Iron_BorrowSummaries *table, const Iron_Node *n, Iron_Arena *arena,
                            Iron_BorrowCallRead **out) {
    static const char *const ITSELF[] = { "" }, *const ANYTHING[] = { IRON_BORROW_ANY_FIELD };
    const Iron_BorrowWays itself = { ITSELF, 1 }, anything = { ANYTHING, 1 };
    key_reads(table, n, &anything, out);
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

/* `h.weak()` and `w.shared()` make another handle and leave the object. */
static bool makes_handle(const Handles *h, const Iron_Node *n) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    return mc->arg_count == 0 && mc->method && !iron_borrow_call_target(h->table, n) &&
           (strcmp(mc->method, "weak") == 0 || strcmp(mc->method, "shared") == 0);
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
    Iron_BorrowCallRead *reads = NULL;
    iron_borrow_call_reads(h->table, n, h->arena, &reads);
    for (ptrdiff_t i = 0; i < arrlen(reads); i++) read_way(h, reads[i].value, reads[i].way);
    arrfree(reads);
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

/* `Map()`, `[]`: a table with nothing in it. */
static bool made_empty(const Iron_Node *e) {
    if (!e) return false;
    if (e->kind == IRON_NODE_ARRAY_LIT) return ((const Iron_ArrayLit *)e)->element_count == 0;
    const Iron_Type *t = type_of(e);
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name ||
        (strcmp(t->object.decl->name, "Map") != 0 && strcmp(t->object.decl->name, "Set") != 0))
        return false;
    return (e->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)e)->arg_count == 0) ||
           (e->kind == IRON_NODE_CONSTRUCT && ((const Iron_ConstructExpr *)e)->arg_count == 0);
}

/* The block runs for what the call `n` replaces in a table of the function
 * (`m.put(k, v)`): had the table anything in it before? With nothing, the
 * block does not run, and that no argument says which object it is does not
 * make it one object for every call (#3702). Any doubt is a yes. */
static bool replaces_some(Handles *h, const Iron_Node *n, const Iron_BlockRun *run) {
    const Iron_Node *o = run->when == IRON_RUN_AT && n->kind == IRON_NODE_METHOD_CALL && run->run->kind == IRON_NODE_METHOD_CALL
                             ? ((const Iron_MethodCallExpr *)run->run)->object : NULL;
    const Iron_Symbol *sym = o && o->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)o)->resolved_sym : NULL;
    if (!sym || !sym->decl_node || is_global(sym->decl_node) || slot_of(h, sym) >= 0 ||
        (sym->decl_node->kind != IRON_NODE_VAL_DECL && sym->decl_node->kind != IRON_NODE_VAR_DECL))
        return true;
    ptrdiff_t at = hmgeti(h->values, sym->decl_node);
    if (at < 0) return true;
    const Value *values = h->values[at].value;
    bool made = false;
    for (ptrdiff_t i = 0; i < arrlen(values); i++) {
        if (values[i].how == VALUE_WHOLE && made_empty(values[i].expr)) { made = true; continue; }
        /* (Of the call itself, unless a loop or a closure runs it again.) */
        if (values[i].seq == h->seq && !turns_back(h, h->seq, h->seq, NOWHERE) && scope_at(h, h->seq, SCOPE_LATER) < 0) continue;
        if (values[i].seq > h->seq && !before(h, values[i].seq, h->seq)) continue;
        return true;
    }
    return !made;
}

static bool writes_visit(Iron_Visitor *v, Iron_Node *n) {
    Handles *h = v->ctx;
    h->seq++;
    h->at = n;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *target = ((const Iron_AssignStmt *)n)->target;
        begin_moves(h, target, holds_handles(h, type_of(target)));
        if (target && target->kind != IRON_NODE_IDENT) {
            write_place(h, target, NULL, &WRITES_ONE);
        } else if (target && ((const Iron_Ident *)target)->resolved_sym) {
            begin(h, NULL);
            found_direct(h, ((const Iron_Ident *)target)->resolved_sym);
            written(h);
        }
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        call_writes(h, n);
    }
    /* The blocks that run there. */
    const Iron_BlockRun *runs = iron_borrow_runs_of(n);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) {
        h->none_yet = !replaces_some(h, n, &runs[i]);
        call_writes(h, runs[i].run);
        h->none_yet = false;
        if (h->own) node_reads(h, runs[i].run);
    }
    if (h->own) node_reads(h, n);
    return true;
}

/* ── What is handed on ───────────────────────────────────────────────────── */

/* `at`: the part of the result, or the field of `self`, that is asked about.
 * `one`: a handle whose way here is fixed is surely there. */
static void hand(Handles *h, uint64_t where, const char *at, bool one) {
    for (ptrdiff_t i = 0; i < arrlen(h->found); i++) {
        const Origin *o = &h->found[i];
        uint64_t bit = where == IRON_BORROW_HANDS_RESULT && o->slot >= 0 && o->shared == IRON_BORROW_SHARED_WITHIN
                           ? IRON_BORROW_HANDS_OUT_OF : where;
        Iron_BorrowFixed f = { .at = at, .field = o->slot < 0 ? at : o->field, .by = o->by, .when = o->when, .element = o->element, .inside = o->inside,
                               .what = bit == IRON_BORROW_HANDS_RESULT ? IRON_BORROW_FIXED_RESULT
                                     : bit == IRON_BORROW_HANDS_OUT_OF ? IRON_BORROW_FIXED_OUT_OF
                                     : bit == IRON_BORROW_HANDS_IN_RESULT ? IRON_BORROW_FIXED_IN_RESULT
                                                                          : IRON_BORROW_FIXED_SELF };
        bool fixed = one && o->fixed;
        if (o->slot < 0) {
            Iron_BorrowGlobal g = *o->global;
            g.hands = bit;
            memset(&g.fixed, 0, sizeof(g.fixed));
            if (fixed) iron_borrow_fixed_add(&g.fixed, &f, h->arena);
            if (iron_borrow_summary_hand_global(h->own, &g, h->arena)) h->changed = true;
        } else if (o->slot < h->own->param_count && !(h->own->params[o->slot].hands & bit)) {
            h->own->params[o->slot].hands |= bit;
            h->changed = true;
        }
        if (fixed && o->slot >= 0 && o->slot < h->own->param_count) add_fixed(h, &h->own->params[o->slot], &f);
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

/* Which part of the result is it in? `(h, shared Page())`, `Hold(h, k)`. */
static void hand_part(Handles *h, const Iron_Node *e, const char *part, long elem) {
    if (!part) return;
    begin(h, NULL);
    if (elem == ELEM_NONE) {
        ask_field(h, e, part, ASK_WITHIN);
    } else {
        h->way.elem = elem;
        ask(h, e, ASK_WITHIN);
    }
    for (ptrdiff_t i = arrlen(h->found) - 1; i >= 0; i--)
        if (!h->found[i].fixed) arrdel(h->found, i);
    hand(h, IRON_BORROW_HANDS_IN_RESULT, part, true);
}

static void hand_parts(Handles *h, const Iron_Node *e) {
    enum { MAX_PARTS = 12 };
    const Iron_Type *t = behind(type_of(e));
    if (!t || is_pointer(type_of(e)) || !arrlen(h->found)) return;
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (carries(h, t->tuple.elem_types[i])) hand_part(h, e, part_name(i), ELEM_NONE);
    } else if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        const Iron_ObjectDecl *d = t->object.decl;
        for (int i = 0, n = 0; i < d->field_count && n < MAX_PARTS; i++) {
            const Iron_Field *f = (const Iron_Field *)d->fields[i];
            if (f && f->resolved_type && carries(h, f->resolved_type)) hand_part(h, e, f->name, ELEM_NONE), n++;
        }
    } else if (e->kind == IRON_NODE_ENUM_CONSTRUCT && ((const Iron_EnumConstruct *)e)->arg_count == 1) {
        hand_part(h, e, ((const Iron_EnumConstruct *)e)->variant_name, ELEM_NONE);
    } else if (e->kind == IRON_NODE_ARRAY_LIT) {
        for (int i = 0; i < ((const Iron_ArrayLit *)e)->element_count; i++) hand_part(h, e, part_name(i), i);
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
                if (h->found[k].slot >= 0 && !function_slot(h, h->found[k].slot)) arrdel(h->found, k);
            hand(h, IRON_BORROW_HANDS_RESULT, NULL, true);
        }
        begin(h, NULL);
        if (!hands_on(h, t)) continue;
        ask(h, e, ASK_WITHIN);
        hand(h, IRON_BORROW_HANDS_IN_RESULT, NULL, true);
        hand_parts(h, e);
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
            hand(h, slot_bit(slot), one ? v.field : NULL, one);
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
    h->judging = -1;
    h->object = NULL;
    iron_ast_walk(body, &values);
    if (h->own && !h->odd) grow(h, &h->own->steady);
    spread(h);
    h->seq = 0;
    Iron_Visitor writes = { h, writes_visit, NULL };
    if (h->own) given_locals(h);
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
    hmfree(h->ends);
    arrfree(h->starts);
    hmfree(h->carries);
    for (ptrdiff_t i = 0; i < arrlen(h->named); i++) free(h->named[i]);
    arrfree(h->named);
    hmfree(h->seen);
    hmfree(h->seen_all);
    shfree(h->ways);
    hmfree(h->given);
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
    iron_borrow_runs_read(table, decl);
    run(&h);
    return h.changed;
}

void iron_borrow_handle_writes(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                               Iron_BorrowHandleWrite write, void *ctx) {
    iron_borrow_given_writes(decl, table, write, NULL, ctx);
}

void iron_borrow_given_writes(const Iron_Node *decl, const Iron_BorrowSummaries *table,
                              Iron_BorrowHandleWrite write, Iron_BorrowResultWrite result, void *ctx) {
    if (!decl || !write) return;
    Handles h;
    memset(&h, 0, sizeof(h));
    h.decl = decl;
    h.table = table;
    h.write = write;
    h.result = result;
    h.write_ctx = ctx;
    iron_borrow_runs_read(table, decl);
    run(&h);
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

bool iron_borrow_handles_matter(const Iron_Program *program) {
    bool has_main = false;
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_FUNC_DECL) {
            const char *name = ((const Iron_FuncDecl *)d)->name;
            has_main = has_main || (name && strcmp(name, "main") == 0);
            /* (a private global of a library, which the stub does not declare) */
            if (name && strncmp(name, IRON_STUB_HELD, sizeof(IRON_STUB_HELD) - 1) == 0 && d->span.filename &&
                iron_origin_is_stub_changes_types(d->span.filename, name))
                return true;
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
