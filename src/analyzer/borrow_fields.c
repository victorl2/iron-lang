/* borrow_fields.c — what a function does with the pointers an object it is
 * given keeps: its own (`self`), or that of a parameter (#2278).
 *
 *     func mark() { self.p = self.sh.cell() }     sets `p`
 *     func turn(n: Int) { self.sh = mk(n) }       nothing
 *     func read() -> Int { return self.p.v }      reads `p`
 *
 * One object may hold a value of interface type and a pointer into it. When
 * the value is replaced the pointer is stale, and the object goes on: only
 * what reads the pointer may not be called until something has set it again.
 * So for each field that can hold a pointer a summary says
 *
 *   reads         it may read what the field held when it was called
 *   late          and what it read may be used after a value of interface type
 *                 in the object was replaced: the pointer was read after such
 *                 a change, or copied before one
 *   passes        it may leave that pointer somewhere: in another field, in a
 *                 parameter, a global, a closure
 *   sets          the field has another value on every way out
 *   leaves_stale  on some way out the field holds a pointer from before the
 *                 last such change: the old one, or one stored since
 *   stores        on some way out it may hold one stored here
 *   shares        and so may another place
 *   takes         it may hold what another field, or another argument, held
 *   returns       the result may hold what it held, before or since
 *   outlives      it may hold one stored before a value outside the object was
 *                 replaced
 *
 * and of the object whether a value of interface type in it may be replaced
 * at all. Each is a "may" fact but `sets`, and errs to the side that refuses.
 *
 * The body is read in the order it runs. A branch is read from the state
 * before it and joined after it, a loop body until nothing is added,
 * a `defer` is read at the end of its block, and what a closure or a task
 * does counts as done after every change. A callee of the same group of functions that has not been
 * read yet counts as doing nothing: the summaries are inferred to a fixed
 * point, and this one is read again when that one grows. */

#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/generics.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "util/arena.h"

#include <string.h>

/* An object with more such fields than this says nothing of them, and no
 * pointer is followed into it. */
#define FIELDS_MAX 32

/* Each turn of a loop but the last adds one bit or more to what is known
 * of the fields: far fewer than these are ever needed. */
#define TURNS_MAX 64

typedef struct {
    uint32_t set;       /* given another value on every way to here */
    uint32_t out;       /* what it held was copied: a local may hold it */
    uint32_t out_new;   /* and what was stored in it since */
    uint32_t fresh;     /* may hold a pointer: the old one, or one stored here */
    uint32_t stale;     /* and a value was replaced after that */
    uint32_t stale_by[FIELDS_MAX];   /* the values of which fields: all when not known */
    uint32_t stored;    /* may hold a pointer stored here */
    uint32_t outside;   /* and a value outside the object was replaced after that */
    bool     out_stale; /* a local may hold a stale one */
    bool     changed;   /* a value of interface type of it may be replaced */
    bool     left;      /* no way leads here: after a `return` */
} At;

static const At NOWHERE = { .left = true };

/* More `defer`s than this at once, and nothing is known of a function. */
#define DEFERS_MAX 32

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node *param;   /* the object: this parameter; NULL: `self` */
    const char *names[FIELDS_MAX];
    const Iron_Type *types[FIELDS_MAX];
    const Iron_ObjectDecl *od;
    Iron_Program *program;
    Iron_Arena *arena;
    int         count;
    uint32_t    reads, late, passes;
    uint32_t    stores; /* on some way out it may hold a pointer stored here */
    uint32_t    shares; /* what was stored in it is left in another place too */
    uint32_t    returns; /* the result may hold what it held */
    uint32_t    takes;  /* may be left with a pointer from another field, or another argument */
    uint32_t    exits;  /* set on every way out so far */
    uint32_t    leaves_stale, stale_by[FIELDS_MAX], outlives;
    bool        revalues;
    bool        lost;   /* not read to the end: anything may happen */
    At          jumps;  /* where a `break` or `continue` of the loop left */
    Iron_Node  *defers[DEFERS_MAX];   /* what runs at the ends of the open blocks */
    int         defer_count;
    int         loop_defers;   /* those from before the loop */
    bool        parallel;      /* in a parallel loop: a `return` ends the turn */
} Fields;

static const Iron_Type *type_of(const Iron_Node *e) {
    return e && e->kind >= IRON_NODE_INT_LIT ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
}

/* Is `e` the name of the object? */
static bool is_root(const Fields *x, const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)e;
    if (x->param) return id->resolved_sym && id->resolved_sym->decl_node == x->param;
    return id->name && strcmp(id->name, "self") == 0;
}

/* The object itself, given to a callee. */
static bool is_whole(const Fields *x, const Iron_Node *e) {
    if (e && e->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        e = ((const Iron_UnaryExpr *)e)->operand;
    return is_root(x, e);
}

/* A field written without `self.`. */
static bool is_bare_field(const Fields *x, const Iron_Node *e) {
    return !x->param && e && e->kind == IRON_NODE_IDENT && ((const Iron_Ident *)e)->resolved_sym &&
           ((const Iron_Ident *)e)->resolved_sym->sym_kind == IRON_SYM_FIELD;
}

static uint32_t field_bit(const Fields *x, const char *name) {
    for (int i = 0; name && i < x->count; i++)
        if (strcmp(x->names[i], name) == 0) return (uint32_t)1 << i;
    return 0;
}

/* The field `e` names when it is `self.f` and no more. */
static uint32_t own_field(const Fields *x, const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_FIELD_ACCESS || !is_root(x, ((const Iron_FieldAccess *)e)->object)) return 0;
    return field_bit(x, ((const Iron_FieldAccess *)e)->field);
}

/* Is `e` the object or a part of it that lies in the object, and not
 * behind a pointer it holds? */
static bool part_of_it(const Fields *x, const Iron_Node *e) {
    if (e && e->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        e = ((const Iron_UnaryExpr *)e)->operand;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        e = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                                              : ((const Iron_IndexExpr *)e)->object;
        const Iron_Type *t = type_of(e);
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (t && t->kind == IRON_TYPE_PTR) return false;
    }
    return is_bare_field(x, e) || is_root(x, e);
}

/* Is `e` a field of the object, or a step or more on from one? */
static bool own_or_step(const Fields *x, const Iron_Node *e) {
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        const Iron_Node *in = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                                                                : ((const Iron_IndexExpr *)e)->object;
        if (is_root(x, in) || is_bare_field(x, in)) return true;
        e = in;
    }
    return is_bare_field(x, e);
}

/* A pointer or a handle through which an object that holds an interface
 * value can be changed: it may be this one. */
static bool may_alias(const Iron_Node *e) {
    const Iron_Type *t = type_of(e);
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return false;
    const Iron_Type *to = t->kind == IRON_TYPE_PTR       ? t->ptr.pointee
                        : t->kind == IRON_TYPE_VIEW      ? t->view.elem
                        : t->kind == IRON_TYPE_RC        ? t->rc.inner
                        : t->kind == IRON_TYPE_WEAK_RC   ? t->weak_rc.inner
                                                         : NULL;
    return to && iron_type_holds_interface(to);
}

/* The slot argument `arg` of a call of `callee` fills, or -1. */
static int callee_slot(const Iron_BorrowSummary *s, const Iron_Node *callee, int arg) {
    if (!s || !callee) return -1;
    if (callee->kind == IRON_NODE_METHOD_DECL)
        arg += iron_method_recv_count((const Iron_MethodDecl *)callee);
    else if (callee->kind != IRON_NODE_FUNC_DECL) return -1;
    return iron_borrow_summary_slot(s, callee, arg);
}

/* What a call hands over. */
typedef struct {
    Iron_Node                *recv, **args;
    int                       argc;
    const Iron_Node          *callee;   /* NULL: built in, or not known */
    const Iron_BorrowSummary *s;
} Call;

static Call call_of(const Fields *x, const Iron_Node *n) {
    Call c;
    memset(&c, 0, sizeof(c));
    if (n->kind == IRON_NODE_CALL) {
        c.args = ((const Iron_CallExpr *)n)->args;
        c.argc = ((const Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        c.recv = ((const Iron_MethodCallExpr *)n)->object;
        c.args = ((const Iron_MethodCallExpr *)n)->args;
        c.argc = ((const Iron_MethodCallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        c.args = ((const Iron_ConstructExpr *)n)->args;
        c.argc = ((const Iron_ConstructExpr *)n)->arg_count;
    }
    c.callee = iron_borrow_callee_of(x->table, n);
    c.s = c.callee ? iron_borrow_summary_of(x->table, c.callee) : NULL;
    return c;
}

/* Argument `i` of the call, or its receiver (-1), and the slot it fills. */
static Iron_Node *call_part(const Call *c, int i, int *slot) {
    if (i < 0) {
        *slot = c->s ? iron_borrow_summary_self_slot(c->s) : -1;
        return c->recv;
    }
    *slot = callee_slot(c->s, c->callee, i);
    return c->args[i];
}

typedef enum { TOLD_NOTHING, TOLD, TOLD_LATER } Told;

/* Does the callee say what it does with the object it is given in `slot`?
 * TOLD_LATER: it will, its body was not read yet. */
static Told told(const Call *c, int slot) {
    if (!c->s || slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS) return TOLD_NOTHING;
    if ((c->s->own_fields_known >> slot) & 1) return TOLD;
    if (c->s->declared || c->s->incomplete) return TOLD_NOTHING;
    return (c->s->own_fields_pending >> slot) & 1 ? TOLD_LATER : TOLD_NOTHING;
}

/* How many of its operands are the object as a whole. */
static int times_given(const Fields *x, const Call *c) {
    int whole = 0, slot;
    for (int i = -1; i < c->argc; i++) {
        const Iron_Node *e = call_part(c, i, &slot);
        if (e && is_whole(x, e)) whole++;
        else if (e && part_of_it(x, e) && (!type_of(e) || iron_type_holds_interface(type_of(e)))) whole++;
    }
    return whole;
}

/* Is the call one of a function value: what it does is not known here. */
static bool calls_value(const Iron_Node *n) {
    if (n->kind != IRON_NODE_CALL) return false;
    const Iron_Node *f = ((const Iron_CallExpr *)n)->callee;
    const Iron_Type *t = type_of(f);
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_FUNC) return false;
    const Iron_Symbol *sym = f->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)f)->resolved_sym : NULL;
    return !sym || sym->sym_kind != IRON_SYM_FUNCTION;
}

/* May the call `n` replace a value of interface type of the object? A
 * function value may: what it does is not known here. */
static bool call_changes(const Fields *x, const Iron_Node *n) {
    Call c = call_of(x, n);
    if (!c.callee && calls_value(n)) return true;
    if (!c.callee && c.recv && part_of_it(x, c.recv)) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Type *t = type_of(c.recv);
        /* A function kept in a field, `take()`, a built-in that changes
         * what it is called on. */
        if (!t || t->kind == IRON_TYPE_FUNC || mc->moves_binding || mc->moves_place) return true;
        if (t->kind == IRON_TYPE_OBJECT && !(mc->method && strcmp(mc->method, "copy") == 0)) return true;
        if (iron_type_holds_interface(t) &&
            iron_builtin_receiver_use(t, mc->method) == IRON_RECEIVER_CHANGED)
            return true;
    }
    bool twice = times_given(x, &c) > 1;
    for (int i = -1; i < c.argc; i++) {
        int slot;
        const Iron_Node *e = call_part(&c, i, &slot);
        if (!e) continue;
        if (e->kind == IRON_NODE_LAMBDA) return true;
        if (may_alias(e)) return true;
        if (!part_of_it(x, e) || !c.callee) continue;
        if (is_whole(x, e) && !twice) {
            Told say = told(&c, slot);
            if (say == TOLD_LATER) continue;
            if (say == TOLD) {
                if ((c.s->own_changes >> slot) & 1) return true;
                continue;
            }
        }
        const Iron_Type *t = type_of(e);
        if (t && !iron_type_holds_interface(t) && t->kind != IRON_TYPE_FUNC) continue;
        if (slot < 0 || iron_borrow_summary_writes_slot(c.s, slot) ||
            iron_borrow_summary_param(c.s, slot)->changes ||
            (i < 0 && iron_call_changes_receiver(x->table, n, c.callee)))
            return true;
        if (i >= 0 && (e->kind == IRON_NODE_UNARY || !t || t->kind == IRON_TYPE_FUNC)) return true;
    }
    return c.s && c.s->runs_unknown;
}

/* Is the place assigned reached through such a pointer? */
static bool through_alias(const Iron_Node *e) {
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        e = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                                              : ((const Iron_IndexExpr *)e)->object;
        if (may_alias(e)) return true;
    }
    return false;
}

/* Does the assignment to `target` replace a value of interface type? */
static bool assignment_changes(const Fields *x, const Iron_Node *target) {
    if (!part_of_it(x, target) && !through_alias(target)) return false;
    const Iron_Type *t = type_of(target);
    return !t || iron_type_holds_interface(t);
}

/* May the call `n` store a pointer in a field of the object? One that is
 * given no part of it, and no pointer to it, does not. */
static bool call_stores(const Fields *x, const Iron_Node *n) {
    Call c = call_of(x, n);
    for (int i = -1; i < c.argc; i++) {
        int slot;
        const Iron_Node *e = call_part(&c, i, &slot);
        if (!e) continue;
        if (may_alias(e) || e->kind == IRON_NODE_LAMBDA) return true;
        if (!part_of_it(x, e)) continue;
        /* (A built-in method: `self.ps.push(q)`, `self.copy()`.) */
        const Iron_Type *t = type_of(e);
        if (c.callee || i >= 0 || !t || t->kind == IRON_TYPE_FUNC ||
            (t->kind != IRON_TYPE_OBJECT &&
             iron_builtin_receiver_use(t, ((const Iron_MethodCallExpr *)n)->method) == IRON_RECEIVER_CHANGED))
            return true;
    }
    return calls_value(n) || (c.s && c.s->runs_unknown);
}

static bool own_storage(const Fields *x, const Iron_Node *e);

/* May the call `n` replace a value of interface type that is not in the
 * object: in another argument, in a global? */
static bool call_changes_outside(const Fields *x, const Iron_Node *n) {
    Call c = call_of(x, n);
    if (c.s && (c.s->runs_unknown || c.s->writes_globals || c.s->written_global_count || c.s->changed_global_count))
        return true;
    for (int i = -1; i < c.argc; i++) {
        int slot;
        const Iron_Node *e = call_part(&c, i, &slot);
        if (!e || part_of_it(x, e)) continue;
        const Iron_Type *t = type_of(e);
        if (!t || t->kind == IRON_TYPE_FUNC || e->kind == IRON_NODE_LAMBDA || may_alias(e)) return true;
        if (!iron_type_holds_interface(t)) continue;
        if (!c.callee) {
            if (i < 0 && iron_builtin_receiver_use(t, ((const Iron_MethodCallExpr *)n)->method) == IRON_RECEIVER_CHANGED)
                return true;
            continue;
        }
        if (slot < 0 || iron_borrow_summary_writes_slot(c.s, slot) || iron_borrow_summary_param(c.s, slot)->changes ||
            (i < 0 && iron_call_changes_receiver(x->table, n, c.callee)))
            return true;
    }
    return false;
}

/* What an expression may do beside reading. */
typedef struct { const Fields *x; bool stores, outside; } EffectScan;

static bool effect_visit(Iron_Visitor *v, Iron_Node *n) {
    EffectScan *s = v->ctx;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        s->stores = s->stores || call_stores(s->x, n);
        s->outside = s->outside || call_changes_outside(s->x, n);
    } else if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *target = ((const Iron_AssignStmt *)n)->target;
        const Iron_Type *t = type_of(target);
        s->outside = s->outside || (!part_of_it(s->x, target) && (!t || iron_type_holds_interface(t)));
    }
    return true;
}

static bool stores(const Fields *x, Iron_Node *n) {
    EffectScan s = { x, false, false };
    Iron_Visitor v = { &s, effect_visit, NULL };
    iron_ast_walk(n, &v);
    return s.stores;
}

typedef struct { const Fields *x; bool found; } ChangeScan;

static bool change_visit(Iron_Visitor *v, Iron_Node *n) {
    ChangeScan *s = v->ctx;
    if (s->found) return false;
    if (n->kind == IRON_NODE_ASSIGN) s->found = assignment_changes(s->x, ((const Iron_AssignStmt *)n)->target);
    else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT)
        s->found = call_changes(s->x, n);
    return !s->found;
}

static bool changes(const Fields *x, Iron_Node *n) {
    ChangeScan s = { x, false };
    Iron_Visitor v = { &s, change_visit, NULL };
    if (n) iron_ast_walk(n, &v);
    return s.found;
}

static bool may_point(const Iron_Type *t, int depth);

typedef struct {
    Fields  *x;
    uint32_t open;       /* the fields that still hold what they held */
    uint32_t stored;     /* those that may hold what was stored here */
    uint32_t out;        /* copied to a local, before or here */
    uint32_t out_new;    /* and of the fields that hold another value */
    uint32_t copied;     /* here, of all */
    bool     late;
    bool     local;      /* a local that can hold a pointer is named here */
    int      deferred;   /* inside a closure or a task */
} ReadScan;

/* What the fields `bits` hold, or held when a local copied it, is left in
 * the fields `where`, or in none of the object (0). `open`: those that may
 * hold what they did at the start, `stored`: what was stored here. */
static void left_in(Fields *x, uint32_t bits, uint32_t open, uint32_t stored, uint32_t where) {
    x->passes |= bits & open;
    x->shares |= bits & stored;
    if (bits) x->takes |= where;
}

/* The value of the fields `bits` is read; `out`: and what is made of it may
 * still hold the pointer. */
static void note(ReadScan *r, uint32_t bits, bool late, bool out) {
    uint32_t old = bits & r->open;
    r->x->reads |= old;
    if (late || r->late || r->deferred) r->x->late |= old;
    if (out || r->deferred) {
        r->out |= old;
        r->out_new |= bits & r->stored;
        r->copied |= bits;
    }
    if (r->deferred) left_in(r->x, bits, r->open, r->stored, UINT32_MAX);
}

static bool is_null(const Iron_Node *e) { return e && e->kind == IRON_NODE_NULL_LIT; }

/* `null`, `[]`, `[null, null]`. */
static bool holds_none(const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_ARRAY_LIT) return is_null(e);
    const Iron_ArrayLit *list = (const Iron_ArrayLit *)e;
    for (int i = 0; i < list->element_count; i++)
        if (!holds_none(list->elements[i])) return false;
    return true;
}

/* The field a chain of steps starts from: `self.p` of `self.p.v`,
 * `self.ps[i]`. */
static uint32_t chain_field(const Fields *x, const Iron_Node *e) {
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        uint32_t bit = own_field(x, e);
        if (bit) return bit;
        e = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                                              : ((const Iron_IndexExpr *)e)->object;
    }
    return is_bare_field(x, e) ? field_bit(x, ((const Iron_Ident *)e)->name) : 0;
}

/* A local, or a binding of a pattern or a loop. */
static bool names_local(const Fields *x, const Iron_Node *e) {
    if (e->kind != IRON_NODE_IDENT || is_root(x, e) || is_bare_field(x, e)) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    return !sym || (sym->sym_kind != IRON_SYM_FUNCTION && sym->sym_kind != IRON_SYM_TYPE);
}

static bool local_visit(Iron_Visitor *v, Iron_Node *n) {
    ReadScan *r = v->ctx;
    if (names_local(r->x, n) && may_point(type_of(n), 0)) r->local = true;
    return !r->local;
}

static bool names_carrier(Fields *x, Iron_Node *e) {
    ReadScan r;
    memset(&r, 0, sizeof(r));
    r.x = x;
    Iron_Visitor v = { &r, local_visit, NULL };
    if (e) iron_ast_walk(e, &v);
    return r.local;
}

static bool read_visit(Iron_Visitor *v, Iron_Node *n);

/* An operand of a call: read as the callee says when it is the object, and
 * else as what it holds. */
static void given(ReadScan *r, Iron_Visitor *v, const Call *c, int i, bool result, bool twice) {
    Fields *x = r->x;
    int slot;
    Iron_Node *e = call_part(c, i, &slot);
    if (!e) return;
    if (is_whole(x, e)) {
        Told say = twice ? TOLD_NOTHING : told(c, slot);
        if (say == TOLD_LATER) return;
        if (say == TOLD) {
            for (int k = 0; k < c->s->own_field_count; k++) {
                const Iron_BorrowOwnField *f = &c->s->own_fields[k];
                if (f->slot != slot || !f->reads) continue;
                uint32_t bit = field_bit(x, f->name);
                note(r, bit, f->late, result || f->passes);
                if (f->passes) left_in(x, bit, r->open, r->stored, 0);
            }
            for (int k = 0; k < c->s->own_field_count; k++) {
                const Iron_BorrowOwnField *f = &c->s->own_fields[k];
                if (f->slot == slot && f->takes) x->takes |= field_bit(x, f->name);
                if (f->slot == slot && f->shares) x->shares |= field_bit(x, f->name);
            }
            return;
        }
        note(r, UINT32_MAX, false, true);
        if (c->callee) left_in(x, UINT32_MAX, r->open, r->stored, UINT32_MAX);
        return;
    }
    const Iron_BorrowParamSummary *p = c->s && slot >= 0 ? iron_borrow_summary_param(c->s, slot) : NULL;
    /* Used during the call, and neither kept nor returned. */
    bool clean = p && !p->to_param && !p->escapes && !p->calls && !c->s->runs_unknown;
    uint32_t bit = chain_field(x, e);
    if (bit && own_or_step(x, e)) {
        note(r, bit, false, result || !clean);
        /* `self.ps.push(q)`. */
        if (i < 0 && !c->callee && c->argc > 0 && may_point(type_of(e), 0)) x->takes |= bit;
        if (!clean && (i >= 0 || c->callee) && may_point(type_of(e), 0)) left_in(x, bit, r->open, r->stored, UINT32_MAX);
        while (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX) {
            if (e->kind == IRON_NODE_INDEX && ((Iron_IndexExpr *)e)->index)
                iron_ast_walk(((Iron_IndexExpr *)e)->index, v);
            e = e->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)e)->object : ((Iron_IndexExpr *)e)->object;
        }
        return;
    }
    uint32_t before = r->copied;
    r->copied = 0;
    iron_ast_walk(e, v);
    if (!clean && i >= 0 && may_point(type_of(e), 0)) {
        left_in(x, r->copied, r->open, r->stored, UINT32_MAX);
        if (names_carrier(x, e)) {
            left_in(x, r->out, UINT32_MAX, 0, UINT32_MAX);
            left_in(x, r->out_new, 0, UINT32_MAX, UINT32_MAX);
        }
    }
    r->copied |= before;
}

static bool list_call(const Fields *x, const Iron_Node *n, const char *name) {
    if (n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    const Iron_Type *t = type_of(mc->object);
    return own_field(x, mc->object) && t && t->kind == IRON_TYPE_ARRAY && mc->arg_count == 0 && mc->method &&
           strcmp(mc->method, name) == 0 && !iron_borrow_callee_of(x->table, n);
}

static bool may_drop(const Fields *x, const Iron_Type *t, int depth);

static bool list_untouched(const Fields *x, const Iron_Node *n) {
    return list_call(x, n, "len") ||
           (list_call(x, n, "clear") && !may_drop(x, type_of(((const Iron_MethodCallExpr *)n)->object), 0));
}

static bool read_visit(Iron_Visitor *v, Iron_Node *n) {
    ReadScan *r = v->ctx;
    Fields *x = r->x;
    switch ((int)n->kind) {
        case IRON_NODE_LAMBDA: case IRON_NODE_SPAWN:
            r->deferred++;
            /* (It may keep a pointer a local holds.) */
            left_in(x, r->out, UINT32_MAX, 0, UINT32_MAX);
            left_in(x, r->out_new, 0, UINT32_MAX, UINT32_MAX);
            return true;
        case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX: {
            uint32_t bit = own_or_step(x, n) ? chain_field(x, n) : 0;
            if (!bit) {
                /* (`self.n`: no field that can hold a pointer.) */
                return !(n->kind == IRON_NODE_FIELD_ACCESS && is_root(x, ((Iron_FieldAccess *)n)->object));
            }
            note(r, bit, false, may_point(type_of(n), 0));
            for (Iron_Node *e = n; e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX;
                 e = e->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)e)->object
                                                       : ((Iron_IndexExpr *)e)->object)
                if (e->kind == IRON_NODE_INDEX && ((Iron_IndexExpr *)e)->index)
                    iron_ast_walk(((Iron_IndexExpr *)e)->index, v);
            return false;
        }
        case IRON_NODE_BINARY: {
            /* `self.p == null` looks at the pointer, not behind it. */
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)n;
            if ((int)b->op != IRON_TOK_EQUALS && (int)b->op != IRON_TOK_NOT_EQUALS) return true;
            return !((is_null(b->right) && own_field(x, b->left)) ||
                     (is_null(b->left) && own_field(x, b->right)));
        }
        case IRON_NODE_METHOD_CALL: case IRON_NODE_CALL: case IRON_NODE_CONSTRUCT: {
            /* `self.ps.len()`: looks at no element. */
            if (list_untouched(x, n)) return false;
            Call c = call_of(x, n);
            bool result = n->kind == IRON_NODE_CONSTRUCT || may_point(type_of(n), 0);
            bool twice = times_given(x, &c) > 1;
            if (n->kind == IRON_NODE_CALL && ((Iron_CallExpr *)n)->callee)
                iron_ast_walk(((Iron_CallExpr *)n)->callee, v);
            for (int i = -1; i < c.argc; i++) given(r, v, &c, i, result, twice);
            return false;
        }
        case IRON_NODE_IDENT:
            /* The object as a whole: copied, given on, captured. */
            if (is_root(x, n)) note(r, UINT32_MAX, false, true);
            else if (is_bare_field(x, n)) note(r, field_bit(x, ((const Iron_Ident *)n)->name), false, true);
            return true;
        default:
            return true;
    }
}

static void read_leave(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) ((ReadScan *)v->ctx)->deferred--;
}

static void add_stale(At *at, uint32_t bits, uint32_t by) {
    at->stale |= bits;
    for (int i = 0; i < FIELDS_MAX; i++)
        if ((bits >> i) & 1) at->stale_by[i] |= by;
}

static void drop_stale(At *at, uint32_t bits) {
    at->stale &= ~bits;
    for (int i = 0; i < FIELDS_MAX; i++)
        if ((bits >> i) & 1) at->stale_by[i] = 0;
}

/* The value of interface type in the fields `by` may be replaced now. */
static void changed(Fields *x, At *at, uint32_t by) {
    at->changed = true;
    add_stale(at, at->fresh, by);
    at->out_stale = at->out_stale || at->out || at->out_new;
    x->late |= at->out;
    x->revalues = true;
}

static At join(At a, At b) {
    if (a.left) return b;
    if (b.left) return a;
    a.set &= b.set;
    a.out |= b.out;
    a.out_new |= b.out_new;
    a.fresh |= b.fresh;
    a.stale |= b.stale;
    for (int i = 0; i < FIELDS_MAX; i++) a.stale_by[i] |= b.stale_by[i];
    a.stored |= b.stored;
    a.outside |= b.outside;
    a.out_stale = a.out_stale || b.out_stale;
    a.changed = a.changed || b.changed;
    return a;
}

static void statement(Fields *x, Iron_Node *n, At *at);

/* What was deferred since there were `base` of them runs, the last first. */
static void run_defers(Fields *x, int base, At *at) {
    int count = x->defer_count;
    for (int i = count; i > base && !at->left; i--) {
        x->defer_count = i - 1;
        statement(x, x->defers[i - 1], at);
    }
    x->defer_count = count;
}

static void way_out(Fields *x, At *at) {
    run_defers(x, x->parallel ? x->loop_defers : 0, at);
    if (x->parallel) {
        x->jumps = join(x->jumps, *at);
    } else if (!at->left) {
        x->exits &= at->set;
        x->leaves_stale |= at->stale;
        for (int i = 0; i < FIELDS_MAX; i++) x->stale_by[i] |= at->stale_by[i];
        x->outlives |= at->outside;
        x->stores |= at->stored;
    }
    at->left = true;
}

/* What an expression has inside that is more than one: a `return` (a `try`),
 * and the fields that statements in it assign. */
typedef struct {
    const Fields *x;
    uint32_t      assigned;
    bool          assigns, returns;
} Inner;

static bool inner_visit(Iron_Visitor *v, Iron_Node *n) {
    Inner *in = v->ctx;
    if (n->kind == IRON_NODE_RETURN) in->returns = true;
    if (n->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_TRY)
        in->returns = true;
    if (n->kind == IRON_NODE_ASSIGN) {
        in->assigns = true;
        in->assigned |= is_root(in->x, ((const Iron_AssignStmt *)n)->target)
                            ? UINT32_MAX : chain_field(in->x, ((const Iron_AssignStmt *)n)->target);
    }
    return true;
}

/* The call an expression or a declaration is, whose value is bound,
 * tested or returned: it runs last, and always. */
static Iron_Node *last_call(Iron_Node *n) {
    if (n && n->kind == IRON_NODE_VAL_DECL) n = ((Iron_ValDecl *)n)->init;
    else if (n && n->kind == IRON_NODE_VAR_DECL) n = ((Iron_VarDecl *)n)->init;
    while (n && n->kind == IRON_NODE_UNARY &&
           (((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_TRY ||
            ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_NOT))
        n = ((Iron_UnaryExpr *)n)->operand;
    return n && (n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CALL) ? n : NULL;
}

static void callee_sets(const Fields *x, const Iron_Node *call, const At *was, At *at);

/* An expression, or a statement that is read as one. Returns the fields
 * whose value it may give on. */
static uint32_t leaf_reads(Fields *x, Iron_Node *n, At *at);

/* The place assigned, inside a field of the object: the steps to it look
 * at no pointer, but an index is read, and so is what the `drop` block of
 * the value that goes looks at. */
static void part_assigned(Fields *x, Iron_Node *target, At *at) {
    if (may_drop(x, type_of(target), 0)) {
        leaf_reads(x, target, at);
        return;
    }
    for (Iron_Node *e = target; e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX;
         e = e->kind == IRON_NODE_FIELD_ACCESS ? ((Iron_FieldAccess *)e)->object : ((Iron_IndexExpr *)e)->object)
        if (e->kind == IRON_NODE_INDEX) leaf_reads(x, ((Iron_IndexExpr *)e)->index, at);
}

static uint32_t leaf_reads(Fields *x, Iron_Node *n, At *at) {
    if (!n) return 0;
    At was = *at;
    bool change = changes(x, n);
    EffectScan effect = { x, false, false };
    Iron_Visitor ev = { &effect, effect_visit, NULL };
    iron_ast_walk(n, &ev);
    ReadScan r;
    memset(&r, 0, sizeof(r));
    r.x = x;
    r.open = ~at->set;
    r.stored = effect.stores ? UINT32_MAX : at->stored;
    r.out = at->out;
    r.out_new = at->out_new;
    r.late = at->changed || change;
    Iron_Visitor v = { &r, read_visit, read_leave };
    iron_ast_walk(n, &v);
    at->out = r.out;
    at->out_new = r.out_new;
    if (r.copied & at->stale) at->out_stale = true;
    Inner in = { x, 0, false, false };
    Iron_Visitor iv = { &in, inner_visit, NULL };
    iron_ast_walk(n, &iv);
    if (effect.stores) in.assigned = UINT32_MAX;
    at->fresh |= in.assigned;
    at->stored |= in.assigned;
    if (in.assigns) {
        left_in(x, at->out, UINT32_MAX, 0, UINT32_MAX);
        left_in(x, at->out_new, 0, UINT32_MAX, UINT32_MAX);
    }
    if (effect.outside) at->outside |= at->stored;
    if (change) changed(x, at, UINT32_MAX);
    /* A `try` in an argument leaves before the callee runs. */
    Iron_Node *last = last_call(n);
    if (in.returns && last) {
        Call c = call_of(x, last);
        Inner given_in = { x, 0, false, false };
        Iron_Visitor gv = { &given_in, inner_visit, NULL };
        for (int i = -1; i < c.argc; i++) {
            int slot;
            Iron_Node *e = call_part(&c, i, &slot);
            if (e) iron_ast_walk(e, &gv);
        }
        if (given_in.returns) {
            At out = *at;
            way_out(x, &out);
        }
    }
    callee_sets(x, last, &was, at);
    if (in.returns) {
        At out = *at;
        way_out(x, &out);
    }
    return r.copied;
}

/* Is there nothing in `b` that a second round from it would add? */
static bool same_at(const At *a, const At *b) {
    return a->set == b->set && a->out == b->out && a->out_new == b->out_new && a->fresh == b->fresh &&
           a->stale == b->stale && memcmp(a->stale_by, b->stale_by, sizeof(a->stale_by)) == 0 && a->stored == b->stored && a->outside == b->outside &&
           a->out_stale == b->out_stale && a->changed == b->changed;
}

static bool has_drop_block(const Fields *x, const Iron_ObjectDecl *od) {
    int count = 0;
    const char *const *names = iron_flow_drop_types(x->program, x->arena, &count);
    for (int i = 0; i < count; i++)
        if (names[i] && od->name && strcmp(names[i], od->name) == 0) return true;
    return false;
}

/* May the end of a value of this type run a `drop` block, which reads what
 * the value holds? */
static bool may_drop(const Fields *x, const Iron_Type *t, int depth) {
    if (!t || depth > 6) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return may_drop(x, t->nullable.inner, depth);
        case IRON_TYPE_ARRAY:    return may_drop(x, t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (may_drop(x, t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || !od->name || t->object.elem || t->object.elem2 || od->generic_param_count > 0) return true;
            if (has_drop_block(x, od)) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && f->kind == IRON_NODE_FIELD &&
                    may_drop(x, f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1))
                    return true;
            }
            return false;
        }
        case IRON_TYPE_ENUM: return !t->enu.decl || t->enu.decl->has_payloads;
        case IRON_TYPE_FUNC: case IRON_TYPE_INTERFACE: case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC:
        case IRON_TYPE_GENERIC_PARAM:
            return true;
        default: return false;
    }
}

/* The fields `bits` take another value: what they held ends, and its `drop`
 * block may look at it. */
static void replaced(Fields *x, uint32_t bits, bool null, At *at) {
    ReadScan r;
    memset(&r, 0, sizeof(r));
    r.x = x;
    r.open = ~at->set;
    r.stored = at->stored;
    r.late = at->changed;
    for (int i = 0; i < x->count; i++) {
        uint32_t bit = (uint32_t)1 << i;
        if ((bits & bit & r.open) && may_drop(x, x->types[i], 0)) note(&r, bit, false, false);
    }
    at->set |= bits;
    drop_stale(at, bits);
    at->outside &= ~bits;
    at->fresh = null ? at->fresh & ~bits : at->fresh | bits;
    at->stored = null ? at->stored & ~bits : at->stored | bits;
}

/* What the callee of `call` did to the fields of the object it was given. */
static void callee_sets(const Fields *x, const Iron_Node *call, const At *was, At *at) {
    if (!call) return;
    Call c = call_of(x, call);
    const Iron_BorrowSummary *s = c.s;
    if (!s || times_given(x, &c) != 1) return;
    /* Only the callee changes the object: what it does not leave stale is
     * as good as before. */
    bool alone = true;
    int slot = -1;
    for (int i = -1; i < c.argc; i++) {
        int at_slot;
        Iron_Node *e = call_part(&c, i, &at_slot);
        if (e && is_whole(x, e)) slot = at_slot;
        else if (e && (changes(x, e) || stores(x, e))) alone = false;
    }
    if (slot < 0 || told(&c, slot) != TOLD) return;
    if (alone) {
        at->stale = was->stale;
        memcpy(at->stale_by, was->stale_by, sizeof(at->stale_by));
        at->fresh = was->fresh;
        at->stored = was->stored;
        at->outside = was->outside | (at->outside & was->stored);
    }
    for (int i = 0; i < s->own_field_count; i++) {
        const Iron_BorrowOwnField *f = &s->own_fields[i];
        if (f->slot != slot) continue;
        uint32_t bit = field_bit(x, f->name);
        if (f->sets) {
            at->set |= bit;
            at->fresh &= ~bit;
            at->stored &= ~bit;
            at->outside &= ~bit;
            drop_stale(at, bit);
        }
        if (f->stores || f->takes) {
            at->fresh |= bit;
            at->stored |= bit;
        }
        if (f->leaves_stale) add_stale(at, bit, f->stale_by ? field_bit(x, f->stale_by) : UINT32_MAX);
        if (f->outlives) at->outside |= bit;
    }
}

/* Does the place assigned end with this function: a local, and nothing
 * behind a pointer or a handle it holds? */
static bool own_storage(const Fields *x, const Iron_Node *e) {
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        e = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                                              : ((const Iron_IndexExpr *)e)->object;
        const Iron_Type *t = type_of(e);
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (!t || t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW || t->kind == IRON_TYPE_RC ||
            t->kind == IRON_TYPE_WEAK_RC)
            return false;
    }
    if (!e || !names_local(x, e)) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    return d && ((d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global) ||
                 (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global));
}

/* `self.inner.p`, when `p` is all of `inner` that can hold a pointer: the
 * field `inner` takes another one. */
static uint32_t only_pointer(const Fields *x, const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_FIELD_ACCESS || !may_point(type_of(e), 0)) return 0;
    const Iron_Node *in = ((const Iron_FieldAccess *)e)->object;
    const Iron_Type *t = type_of(in);
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!od || od->extends_name || t->object.elem || t->object.elem2) return 0;
    int holders = 0;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->kind == IRON_NODE_FIELD)
            holders += may_point(f->resolved_type ? f->resolved_type : f->field_type_cached, 0);
    }
    return holders == 1 ? own_field(x, in) : 0;
}

/* `Book(3)`. */
static bool makes_object(const Iron_Node *e) {
    if (e->kind == IRON_NODE_CONSTRUCT) return true;
    const Iron_Node *f = e->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)e)->callee : NULL;
    const Iron_Symbol *sym = f && f->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)f)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_TYPE;
}

static void statement(Fields *x, Iron_Node *n, At *at) {
    if (!n || at->left || x->lost) return;
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: {
            const Iron_Block *b = (const Iron_Block *)n;
            int base = x->defer_count;
            for (int i = 0; i < b->stmt_count; i++) statement(x, b->stmts[i], at);
            if (!at->left) run_defers(x, base, at);
            x->defer_count = base;
            return;
        }
        case IRON_NODE_RETURN:
            {
                Iron_Node *value = ((Iron_ReturnStmt *)n)->value;
                uint32_t from = leaf_reads(x, value, at);
                if (value && may_point(type_of(value), 0))
                    x->returns |= from | (names_carrier(x, value) || value->kind == IRON_NODE_LAMBDA
                                              ? at->out | at->out_new : 0);
            }
            way_out(x, at);
            return;
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *a = (Iron_AssignStmt *)n;
            uint32_t bit = a->op == IRON_TOK_ASSIGN ? own_field(x, a->target) : 0;
            if (!bit && a->op == IRON_TOK_ASSIGN) bit = only_pointer(x, a->target);
            if (!bit && a->op == IRON_TOK_ASSIGN && is_bare_field(x, a->target))
                bit = field_bit(x, ((const Iron_Ident *)a->target)->name);
            uint32_t from = leaf_reads(x, a->value, at), open = ~at->set, stored = at->stored;
            bool local = !is_null(a->value) && names_carrier(x, a->value);
            /* (`self.p2 = self.p`: what `p` held counts as copied, and a later
             * read of `p2` is a read of it.) */
            bool stale = (from & at->stale) || (local && at->out_stale);
            if (!is_null(a->value) && may_point(type_of(a->target), 0) && !own_storage(x, a->target)) {
                uint32_t where = bit ? bit : is_bare_field(x, a->target) || part_of_it(x, a->target)
                                     ? chain_field(x, a->target) : 0;
                if (!where && (part_of_it(x, a->target) || through_alias(a->target))) where = UINT32_MAX;
                left_in(x, from, open, stored, where);
                if (local) {
                    x->takes |= where;
                    left_in(x, at->out, UINT32_MAX, 0, where);
                    left_in(x, at->out_new, 0, UINT32_MAX, where);
                }
            }
            if (bit) {
                replaced(x, bit, holds_none(a->value), at);
            } else if (a->op == IRON_TOK_ASSIGN && is_root(x, a->target)) {
                if (has_drop_block(x, x->od)) leaf_reads(x, a->target, at);
                /* (`b = Book(3)`: a new one, given no pointer.) */
                replaced(x, UINT32_MAX, makes_object(a->value) && !from && !local, at);
            } else if (part_of_it(x, a->target) && !own_field(x, a->target)) {
                if (a->op == IRON_TOK_ASSIGN) part_assigned(x, a->target, at);
                else leaf_reads(x, a->target, at);
                /* (An element of a list of pointers: one more it holds.) */
                if (may_point(type_of(a->target), 0) && !is_null(a->value)) {
                    at->fresh |= chain_field(x, a->target);
                    at->stored |= chain_field(x, a->target);
                    if (stale) add_stale(at, chain_field(x, a->target), UINT32_MAX);
                }
            } else {
                leaf_reads(x, a->target, at);
                const Iron_Type *t = type_of(a->target);
                if ((!t || iron_type_holds_interface(t)) && !own_storage(x, a->target)) at->outside |= at->stored;
            }
            if (bit && stale) add_stale(at, bit, UINT32_MAX);
            if (assignment_changes(x, a->target)) {
                /* What was stored just now is from before no change. */
                uint32_t keep = bit | (is_root(x, a->target) ? UINT32_MAX : 0), fresh = at->fresh;
                uint32_t by = part_of_it(x, a->target) && !is_root(x, a->target) ? chain_field(x, a->target) : 0;
                at->fresh &= ~keep;
                changed(x, at, by ? by : UINT32_MAX);
                at->fresh = fresh;
            }
            return;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *f = (Iron_IfStmt *)n;
            leaf_reads(x, f->condition, at);
            At out = *at;
            statement(x, f->body, &out);
            for (int i = 0; i < f->elif_count; i++) {
                leaf_reads(x, f->elif_conds[i], at);
                At arm = *at;
                statement(x, f->elif_bodies[i], &arm);
                out = join(out, arm);
            }
            statement(x, f->else_body, at);
            *at = join(out, *at);
            return;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *m = (Iron_MatchStmt *)n;
            leaf_reads(x, m->subject, at);
            At out = NOWHERE;
            for (int i = 0; i < m->case_count; i++) {
                At arm = *at;
                if (m->cases[i] && m->cases[i]->kind == IRON_NODE_MATCH_CASE)
                    statement(x, ((Iron_MatchCase *)m->cases[i])->body, &arm);
                out = join(out, arm);
            }
            if (m->else_body || m->case_count == 0) {
                statement(x, m->else_body, at);
                out = join(out, *at);
            }
            *at = out;
            return;
        }
        case IRON_NODE_WHILE: case IRON_NODE_FOR: {
            bool loop = n->kind == IRON_NODE_WHILE;
            if (!loop) leaf_reads(x, ((Iron_ForStmt *)n)->iterable, at);
            Iron_Node *body = loop ? ((Iron_WhileStmt *)n)->body : ((Iron_ForStmt *)n)->body;
            At outer = x->jumps;
            int defers = x->loop_defers;
            bool parallel = x->parallel;
            x->loop_defers = x->defer_count;
            x->parallel = !loop && ((Iron_ForStmt *)n)->is_parallel;
            for (int turn = 0;; turn++) {
                if (turn == TURNS_MAX) {
                    x->lost = true;
                    break;
                }
                At start = *at;
                if (loop) leaf_reads(x, ((Iron_WhileStmt *)n)->condition, at);
                At in = *at;
                x->jumps = NOWHERE;
                statement(x, body, &in);
                *at = join(join(*at, in), x->jumps);
                if (same_at(&start, at)) break;
            }
            x->jumps = outer;
            x->loop_defers = defers;
            x->parallel = parallel;
            return;
        }
        case IRON_NODE_BREAK: case IRON_NODE_CONTINUE:
            run_defers(x, x->loop_defers, at);
            x->jumps = join(x->jumps, *at);
            at->left = true;
            return;
        case IRON_NODE_IN_ARENA:
            leaf_reads(x, ((Iron_InArenaBlock *)n)->arena_expr, at);
            statement(x, ((Iron_InArenaBlock *)n)->body, at);
            return;
        case IRON_NODE_DEFER: {
            if (x->defer_count == DEFERS_MAX) x->lost = true;
            else x->defers[x->defer_count++] = ((Iron_DeferStmt *)n)->expr;
            return;
        }
        default: {
            leaf_reads(x, n, at);
            /* `self.ps.clear()`: it holds none. */
            if (list_call(x, n, "clear"))
                replaced(x, own_field(x, ((Iron_MethodCallExpr *)n)->object), true, at);
            return;
        }
    }
}

static const Iron_ObjectDecl *object_of(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
}

static bool may_point(const Iron_Type *t, int depth) {
    if (!t || depth > 6) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return may_point(t->nullable.inner, depth);
        case IRON_TYPE_ARRAY:    return may_point(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (may_point(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || t->object.elem || t->object.elem2 || od->generic_param_count > 0) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && f->kind == IRON_NODE_FIELD &&
                    may_point(f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1))
                    return true;
            }
            return false;
        }
        case IRON_TYPE_ENUM: return !t->enu.decl || t->enu.decl->has_payloads;
        case IRON_TYPE_PTR: case IRON_TYPE_VIEW: case IRON_TYPE_FUNC: case IRON_TYPE_INTERFACE:
        case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC: case IRON_TYPE_GENERIC_PARAM:
            return true;
        default: return false;
    }
}

/* The object `param` is (NULL: `self`), in the slot `slot`. */
static bool infer_object(Iron_Program *program, const Iron_Node *param, int slot, const Iron_ObjectDecl *od,
                         Iron_Node *body, const Iron_BorrowSummaries *table, Iron_BorrowSummary *own, Iron_Arena *arena, bool start) {
    /* (The fields of a parent are not in the list.) */
    if (!od || od->extends_name || slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS) return false;
    Fields x;
    memset(&x, 0, sizeof(x));
    x.table = table;
    x.param = param;
    x.od = od;
    x.program = program;
    x.arena = arena;
    x.exits = UINT32_MAX;
    bool holds = false;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || f->kind != IRON_NODE_FIELD || !f->name) continue;
        const Iron_Type *ft = f->resolved_type ? f->resolved_type : f->field_type_cached;
        /* (A list of interface values too: its elements are places.) */
        holds = holds || !ft || iron_type_holds_interface(ft);
        if (!may_point(ft, 0)) continue;
        if (x.count == FIELDS_MAX) return false;
        x.types[x.count] = ft;
        x.names[x.count++] = f->name;
    }
    /* A pointer into such a value beside the value: two of them. */
    if (!holds || x.count < 2) return false;
    uint64_t known = (uint64_t)1 << slot;
    if (start) {
        own->own_fields_pending |= known;
        return false;
    }
    x.jumps = NOWHERE;
    At at = NOWHERE;
    at.left = false;
    at.fresh = UINT32_MAX;
    statement(&x, body, &at);
    if (!at.left) way_out(&x, &at);
    if (x.lost) {
        x.reads = x.late = x.passes = x.shares = x.takes = x.returns = x.stores = x.leaves_stale = x.outlives = UINT32_MAX;
        memset(x.stale_by, 0xff, sizeof(x.stale_by));
        x.exits = 0;
        x.revalues = true;
    }
    bool grew = !(own->own_fields_known & known) || (x.revalues && !(own->own_changes & known));
    own->own_fields_known |= known;
    if (x.revalues) own->own_changes |= known;
    for (int i = 0; i < x.count; i++) {
        uint32_t bit = (uint32_t)1 << i;
        Iron_BorrowOwnField f = { slot, x.names[i], (x.reads & bit) != 0, (x.late & bit) != 0,
                                  (x.passes & bit) != 0, (x.exits & bit) != 0, (x.leaves_stale & bit) != 0,
                                  (x.shares & bit) != 0, (x.takes & bit) != 0, (x.outlives & bit) != 0,
                                  (x.stores & bit) != 0, (x.returns & bit) != 0, NULL };
        for (int k = 0; k < x.count; k++)
            if (x.stale_by[i] == (uint32_t)1 << k) f.stale_by = x.names[k];
        if (f.reads || f.sets || f.leaves_stale || f.shares || f.takes || f.outlives || f.stores || f.returns) grew |= iron_borrow_summary_own_field(own, &f, arena);
    }
    return grew;
}

bool iron_borrow_own_fields_infer(const Iron_Node *decl, Iron_Program *program, const Iron_BorrowSummaries *table,
                                  Iron_BorrowSummary *own, Iron_Arena *arena, bool start) {
    if (!own || own->declared || !decl) return false;
    Iron_Node *body, **params;
    int count, recv = 0;
    bool grew = false;
    if (decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
        body = md->body;
        params = md->params;
        count = md->param_count;
        recv = iron_method_recv_count(md);
        if (body && !md->is_static && !md->is_init) {
            const Iron_Symbol *owner = md->owner_sym;
            grew = infer_object(program, NULL, iron_borrow_summary_self_slot(own),
                                object_of(owner ? owner->type : NULL), body, table, own, arena, start);
        }
    } else if (decl->kind == IRON_NODE_FUNC_DECL) {
        body = ((const Iron_FuncDecl *)decl)->body;
        params = ((const Iron_FuncDecl *)decl)->params;
        count = ((const Iron_FuncDecl *)decl)->param_count;
    } else {
        return false;
    }
    for (int i = recv; body && i < count; i++)
        if (params[i] && params[i]->kind == IRON_NODE_PARAM)
            grew |= infer_object(program, params[i], iron_borrow_summary_slot(own, decl, i),
                                 object_of(((const Iron_Param *)params[i])->resolved_type), body, table, own, arena, start);
    return grew;
}
