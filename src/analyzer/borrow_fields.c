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
 *
 * and of the object whether a value of interface type in it may be replaced
 * at all. Each is a "may" fact but `sets`, and errs to the side that refuses.
 *
 * The body is read in the order it runs. A branch is read from the state
 * before it and joined after it, a loop body until nothing is added (twice
 * at most), and what a closure, a task or a `defer` does counts as done after
 * every change. A callee of the same group of functions that has not been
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

typedef struct {
    uint32_t set;       /* given another value on every way to here */
    uint32_t out;       /* what it held was copied: a local may hold it */
    uint32_t fresh;     /* may hold a pointer: the old one, or one stored here */
    uint32_t stale;     /* and a value was replaced after that */
    bool     changed;   /* a value of interface type of it may be replaced */
    bool     left;      /* no way leads here: after a `return` */
} At;

static const At NOWHERE = { 0, 0, 0, 0, false, true };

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
    uint32_t    exits;  /* set on every way out so far */
    uint32_t    leaves_stale;
    bool        revalues;
    bool        defers_change;   /* a `defer` that replaces a value */
    At          jumps;  /* where a `break` or `continue` of the loop left */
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
static Told told(const Fields *x, const Call *c, int slot) {
    if (!c->s || slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS) return TOLD_NOTHING;
    if ((c->s->own_fields_known >> slot) & 1) return TOLD;
    if (c->s->declared || c->s->incomplete) return TOLD_NOTHING;
    if (c->callee->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)c->callee;
        bool own = slot == iron_borrow_summary_self_slot(c->s);
        return md->body && !md->is_static && !md->is_init &&
                       (!own || (x->od->name && md->type_name && strcmp(md->type_name, x->od->name) == 0))
                   ? TOLD_LATER : TOLD_NOTHING;
    }
    const Iron_FuncDecl *fd = (const Iron_FuncDecl *)c->callee;
    return c->callee->kind == IRON_NODE_FUNC_DECL && fd->body ? TOLD_LATER : TOLD_NOTHING;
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

/* May the call `n` replace a value of interface type of the object? A
 * function value may: what it does is not known here. */
static bool call_changes(const Fields *x, const Iron_Node *n) {
    Call c = call_of(x, n);
    if (!c.callee && n->kind == IRON_NODE_CALL) {
        const Iron_Type *t = type_of(((const Iron_CallExpr *)n)->callee);
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (t && t->kind == IRON_TYPE_FUNC) {
            const Iron_Node *f = ((const Iron_CallExpr *)n)->callee;
            const Iron_Symbol *sym = f->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)f)->resolved_sym : NULL;
            if (!sym || sym->sym_kind != IRON_SYM_FUNCTION) return true;
        }
    }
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
            Told say = told(x, &c, slot);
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
    uint32_t out;        /* copied to a local, before or here */
    uint32_t copied;     /* here */
    bool     late;
    bool     local;      /* a local that can hold a pointer is named here */
    int      deferred;   /* inside a closure or a task */
} ReadScan;

/* The value of the fields `bits` is read; `out`: and what is made of it may
 * still hold the pointer. */
static void note(ReadScan *r, uint32_t bits, bool late, bool out) {
    bits &= r->open;
    r->x->reads |= bits;
    if (late || r->late || r->deferred) r->x->late |= bits;
    if (out || r->deferred) {
        r->out |= bits;
        r->copied |= bits;
    }
    if (r->deferred) r->x->passes |= bits;
}

static bool is_null(const Iron_Node *e) { return e && e->kind == IRON_NODE_NULL_LIT; }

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
        Told say = twice ? TOLD_NOTHING : told(x, c, slot);
        if (say == TOLD_LATER) return;
        if (say == TOLD) {
            for (int k = 0; k < c->s->own_field_count; k++) {
                const Iron_BorrowOwnField *f = &c->s->own_fields[k];
                if (f->slot != slot || !f->reads) continue;
                uint32_t bit = field_bit(x, f->name);
                note(r, bit, f->late, result || f->passes);
                if (f->passes) x->passes |= bit & r->open;
            }
            return;
        }
        note(r, UINT32_MAX, false, true);
        if (c->callee) x->passes |= r->open;
        return;
    }
    const Iron_BorrowParamSummary *p = c->s && slot >= 0 ? iron_borrow_summary_param(c->s, slot) : NULL;
    /* Used during the call, and neither kept nor returned. */
    bool clean = p && !p->to_param && !p->escapes && !p->calls && !c->s->runs_unknown;
    uint32_t bit = chain_field(x, e);
    if (bit && own_or_step(x, e)) {
        note(r, bit, false, result || !clean);
        if (!clean && (i >= 0 || c->callee) && may_point(type_of(e), 0)) x->passes |= bit & r->open;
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
        x->passes |= r->copied;
        if (names_carrier(x, e)) x->passes |= r->out;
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
            x->passes |= r->out;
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

/* A value of interface type of the object may be replaced now. */
static void changed(Fields *x, At *at) {
    at->changed = true;
    at->stale |= at->fresh;
    x->late |= at->out;
    x->revalues = true;
}

static void way_out(Fields *x, At *at) {
    if (x->defers_change) changed(x, at);
    x->exits &= at->set;
    x->leaves_stale |= at->stale;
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

/* An expression, or a statement that is read as one: `late` when what it
 * changes may come before what it reads. Returns the fields whose value it
 * may give on. */
static uint32_t leaf(Fields *x, Iron_Node *n, bool late, At *at) {
    if (!n) return 0;
    bool change = changes(x, n);
    ReadScan r;
    memset(&r, 0, sizeof(r));
    r.x = x;
    r.open = ~at->set;
    r.out = at->out;
    r.late = at->changed || late || change;
    Iron_Visitor v = { &r, read_visit, read_leave };
    iron_ast_walk(n, &v);
    at->out = r.out;
    Inner in = { x, 0, false, false };
    Iron_Visitor iv = { &in, inner_visit, NULL };
    iron_ast_walk(n, &iv);
    if (in.assigns) {
        at->fresh |= in.assigned;
        x->passes |= at->out;
    }
    if (change) changed(x, at);
    if (in.returns) {
        At out = *at;
        way_out(x, &out);
    }
    return r.copied;
}

static At join(At a, At b) {
    if (a.left) return b;
    if (b.left) return a;
    return (At){ a.set & b.set, a.out | b.out, a.fresh | b.fresh, a.stale | b.stale,
                 a.changed || b.changed, false };
}

/* Is there nothing in `b` that a second round from it would add? */
static bool same_at(const At *a, const At *b) {
    return a->set == b->set && a->out == b->out && a->fresh == b->fresh && a->stale == b->stale &&
           a->changed == b->changed;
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
    r.late = at->changed;
    for (int i = 0; i < x->count; i++) {
        uint32_t bit = (uint32_t)1 << i;
        if ((bits & bit & r.open) && may_drop(x, x->types[i], 0)) note(&r, bit, false, false);
    }
    at->set |= bits;
    at->stale &= ~bits;
    at->fresh = null ? at->fresh & ~bits : at->fresh | bits;
}

/* What the callee did to the fields of the object it was given. */
static void callee_sets(const Fields *x, const Call *c, int slot, const At *was, At *at) {
    const Iron_BorrowSummary *s = c->s;
    if (slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS || !((s->own_fields_known >> slot) & 1)) return;
    /* Only the callee changes the object: what it does not leave stale is
     * as good as before. */
    bool alone = true;
    for (int i = -1; i < c->argc; i++) {
        int at_slot;
        Iron_Node *e = call_part(c, i, &at_slot);
        if (e && !is_whole(x, e) && changes(x, e)) alone = false;
    }
    if (alone) at->stale = was->stale;
    for (int i = 0; i < s->own_field_count; i++) {
        const Iron_BorrowOwnField *f = &s->own_fields[i];
        if (f->slot != slot) continue;
        uint32_t bit = field_bit(x, f->name);
        if (f->sets) {
            at->set |= bit;
            at->fresh |= bit;
            at->stale &= ~bit;
        }
        if (f->leaves_stale) at->stale |= bit & (at->fresh | was->fresh);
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

static void statement(Fields *x, Iron_Node *n, At *at) {
    if (!n || at->left) return;
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: {
            const Iron_Block *b = (const Iron_Block *)n;
            for (int i = 0; i < b->stmt_count; i++) statement(x, b->stmts[i], at);
            return;
        }
        case IRON_NODE_RETURN:
            leaf(x, ((Iron_ReturnStmt *)n)->value, false, at);
            way_out(x, at);
            return;
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *a = (Iron_AssignStmt *)n;
            uint32_t bit = a->op == IRON_TOK_ASSIGN ? own_field(x, a->target) : 0;
            if (!bit && a->op == IRON_TOK_ASSIGN && is_bare_field(x, a->target))
                bit = field_bit(x, ((const Iron_Ident *)a->target)->name);
            uint32_t from = leaf(x, a->value, false, at);
            if (!is_null(a->value) && may_point(type_of(a->target), 0) && !own_storage(x, a->target)) {
                x->passes |= from;
                if (names_carrier(x, a->value)) x->passes |= at->out;
            }
            if (bit) {
                replaced(x, bit, is_null(a->value), at);
            } else if (a->op == IRON_TOK_ASSIGN && is_root(x, a->target)) {
                if (has_drop_block(x, x->od)) leaf(x, a->target, false, at);
                replaced(x, UINT32_MAX, false, at);
            } else if (part_of_it(x, a->target) && !own_field(x, a->target)) {
                leaf(x, a->target, false, at);
                /* (An element of a list of pointers: one more it holds.) */
                if (may_point(type_of(a->target), 0) && !is_null(a->value)) at->fresh |= chain_field(x, a->target);
            } else {
                leaf(x, a->target, false, at);
            }
            if (assignment_changes(x, a->target)) {
                /* What was stored just now is from before no change. */
                uint32_t keep = bit | (is_root(x, a->target) ? UINT32_MAX : 0), was = at->stale;
                changed(x, at);
                at->stale = (at->stale & ~keep) | (was & keep);
            }
            return;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *f = (Iron_IfStmt *)n;
            leaf(x, f->condition, false, at);
            At out = *at;
            statement(x, f->body, &out);
            for (int i = 0; i < f->elif_count; i++) {
                leaf(x, f->elif_conds[i], false, at);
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
            leaf(x, m->subject, false, at);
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
            if (!loop) leaf(x, ((Iron_ForStmt *)n)->iterable, false, at);
            Iron_Node *body = loop ? ((Iron_WhileStmt *)n)->body : ((Iron_ForStmt *)n)->body;
            At outer = x->jumps;
            for (int turn = 0; turn < 4; turn++) {
                At start = *at;
                if (loop) leaf(x, ((Iron_WhileStmt *)n)->condition, false, at);
                At in = *at;
                x->jumps = NOWHERE;
                statement(x, body, &in);
                *at = join(join(*at, in), x->jumps);
                if (same_at(&start, at)) break;
            }
            x->jumps = outer;
            return;
        }
        case IRON_NODE_BREAK: case IRON_NODE_CONTINUE:
            x->jumps = join(x->jumps, *at);
            at->left = true;
            return;
        case IRON_NODE_IN_ARENA:
            leaf(x, ((Iron_InArenaBlock *)n)->arena_expr, false, at);
            statement(x, ((Iron_InArenaBlock *)n)->body, at);
            return;
        case IRON_NODE_DEFER: {
            At end = *at;
            leaf(x, ((Iron_DeferStmt *)n)->expr, true, &end);
            /* It runs after what follows here. */
            at->out |= end.out;
            at->fresh |= end.fresh;
            x->defers_change = x->defers_change || changes(x, ((Iron_DeferStmt *)n)->expr);
            return;
        }
        default: {
            At was = *at;
            leaf(x, n, false, at);
            /* `self.clear()`, `mark(b)`: what the callee sets. */
            if (list_call(x, n, "clear")) {
                replaced(x, own_field(x, ((Iron_MethodCallExpr *)n)->object), true, at);
                return;
            }
            if (n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CALL) return;
            Call c = call_of(x, n);
            if (!c.s || times_given(x, &c) != 1) return;
            for (int i = -1; i < c.argc; i++) {
                int slot;
                const Iron_Node *e = call_part(&c, i, &slot);
                if (e && is_whole(x, e)) callee_sets(x, &c, slot, &was, at);
            }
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
                         Iron_Node *body, const Iron_BorrowSummaries *table, Iron_BorrowSummary *own, Iron_Arena *arena) {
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
    x.jumps = NOWHERE;
    At at = NOWHERE;
    at.left = false;
    at.fresh = UINT32_MAX;
    statement(&x, body, &at);
    if (!at.left) way_out(&x, &at);
    uint64_t known = (uint64_t)1 << slot;
    bool grew = !(own->own_fields_known & known) || (x.revalues && !(own->own_changes & known));
    own->own_fields_known |= known;
    if (x.revalues) own->own_changes |= known;
    for (int i = 0; i < x.count; i++) {
        uint32_t bit = (uint32_t)1 << i;
        Iron_BorrowOwnField f = { slot, x.names[i], (x.reads & bit) != 0, (x.late & bit) != 0,
                                  (x.passes & bit) != 0, (x.exits & bit) != 0, (x.leaves_stale & bit) != 0 };
        if (f.reads || f.sets || f.leaves_stale) grew |= iron_borrow_summary_own_field(own, &f, arena);
    }
    return grew;
}

bool iron_borrow_own_fields_infer(const Iron_Node *decl, Iron_Program *program, const Iron_BorrowSummaries *table,
                                  Iron_BorrowSummary *own, Iron_Arena *arena) {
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
                                object_of(owner ? owner->type : NULL), body, table, own, arena);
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
                                 object_of(((const Iron_Param *)params[i])->resolved_type), body, table, own, arena);
    return grew;
}
