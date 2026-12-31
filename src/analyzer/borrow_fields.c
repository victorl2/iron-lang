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
 * So for each field that can hold a pointer a summary says whether the
 * function may read what the field held when it was called, whether it may
 * do so after it changed something of the object itself (`late`: the value
 * the pointer leads into may be gone by then), and whether it gives the
 * field another value on every way out without having looked (`sets`).
 *
 * The body is read in the order it runs. A branch is read from the state
 * before it and joined after it, a loop body twice, and what a closure, a
 * task or a `defer` does counts as done after every change. */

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
    bool     changed;   /* something of the object may have changed */
    bool     left;      /* no way leads here: after a `return` */
} At;

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node *param;   /* the object: this parameter; NULL: `self` */
    const char *names[FIELDS_MAX];
    const Iron_Type *types[FIELDS_MAX];
    const Iron_ObjectDecl *od;
    Iron_Program *program;
    Iron_Arena *arena;
    int         count;
    uint32_t    reads, late;
    uint32_t    exits;  /* set on every way out so far */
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

/* A pointer or a handle through which an object that holds an interface
 * value can be changed: it may be this one. */
static bool may_alias(const Iron_Node *e) {
    const Iron_Type *t = type_of(e);
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return false;
    const Iron_Type *to = t->kind == IRON_TYPE_PTR ? t->ptr.pointee : t->kind == IRON_TYPE_VIEW ? t->view.elem : NULL;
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

/* May the call `n` change something of the object? A function value may:
 * what it does is not known here. */
static bool call_changes(const Fields *x, const Iron_Node *n) {
    Iron_Node **args;
    int argc;
    const Iron_Node *recv = NULL;
    if (n->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)n)->args;
        argc = ((const Iron_CallExpr *)n)->arg_count;
    } else {
        recv = ((const Iron_MethodCallExpr *)n)->object;
        args = ((const Iron_MethodCallExpr *)n)->args;
        argc = ((const Iron_MethodCallExpr *)n)->arg_count;
    }
    const Iron_Node *callee = iron_borrow_callee_of(x->table, n);
    if (!callee && n->kind == IRON_NODE_CALL) {
        const Iron_Type *t = type_of(((const Iron_CallExpr *)n)->callee);
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (t && t->kind == IRON_TYPE_FUNC) {
            const Iron_Node *f = ((const Iron_CallExpr *)n)->callee;
            const Iron_Symbol *sym = f->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)f)->resolved_sym : NULL;
            if (!sym || sym->sym_kind != IRON_SYM_FUNCTION) return true;
        }
        return false;
    }
    if (!callee) {
        if (!part_of_it(x, recv)) return false;
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Type *t = type_of(recv);
        /* A function kept in a field, `take()`, a built-in that changes
         * what it is called on. */
        return !t || t->kind == IRON_TYPE_OBJECT || mc->moves_binding || mc->moves_place ||
               iron_builtin_receiver_use(t, mc->method) == IRON_RECEIVER_CHANGED;
    }
    const Iron_BorrowSummary *s = iron_borrow_summary_of(x->table, callee);
    if (recv && part_of_it(x, recv)) {
        int slot = iron_borrow_summary_self_slot(s);
        if (!s || slot < 0 || iron_borrow_summary_writes_slot(s, slot) ||
            iron_borrow_summary_param(s, slot)->changes || iron_call_changes_receiver(x->table, n, callee))
            return true;
    } else if (recv && may_alias(recv)) {
        return true;
    }
    for (int i = 0; i < argc; i++) {
        if (args[i] && args[i]->kind == IRON_NODE_LAMBDA) return true;
        if (may_alias(args[i])) return true;
        if (!part_of_it(x, args[i])) continue;
        int slot = is_whole(x, args[i]) ? callee_slot(s, callee, i) : -1;
        if (slot >= 0 && !iron_borrow_summary_writes_slot(s, slot) &&
            !iron_borrow_summary_param(s, slot)->changes)
            continue;
        const Iron_Type *t = type_of(args[i]);
        if (args[i]->kind == IRON_NODE_UNARY || !t || t->kind == IRON_TYPE_FUNC || is_root(x, args[i]) ||
            iron_type_stores_interface(t))
            return true;
    }
    return s && s->runs_unknown;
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

typedef struct { const Fields *x; bool found; } ChangeScan;

static bool change_visit(Iron_Visitor *v, Iron_Node *n) {
    ChangeScan *s = v->ctx;
    if (s->found) return false;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *to = ((const Iron_AssignStmt *)n)->target;
        s->found = part_of_it(s->x, to) || through_alias(to);
    }
    else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) s->found = call_changes(s->x, n);
    return !s->found;
}

static bool changes(const Fields *x, Iron_Node *n) {
    ChangeScan s = { x, false };
    Iron_Visitor v = { &s, change_visit, NULL };
    if (n) iron_ast_walk(n, &v);
    return s.found;
}

typedef struct {
    Fields          *x;
    uint32_t         open;       /* the fields that still hold what they held */
    bool             late;
    int              deferred;   /* inside a closure or a task */
} ReadScan;

static void note(ReadScan *r, uint32_t bits, bool late) {
    bits &= r->open;
    r->x->reads |= bits;
    if (late || r->late || r->deferred) r->x->late |= bits;
}

static bool is_null(const Iron_Node *e) { return e && e->kind == IRON_NODE_NULL_LIT; }

/* An argument or the receiver of a call: read as the callee says when it is
 * the object. */
static void given(ReadScan *r, Iron_Visitor *v, const Iron_BorrowSummary *s, int slot, Iron_Node *e) {
    if (!e) return;
    if (!s || slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS || !((s->own_fields_known >> slot) & 1) ||
        !is_whole(r->x, e)) {
        iron_ast_walk(e, v);
        return;
    }
    for (int i = 0; i < s->own_field_count; i++) {
        const Iron_BorrowOwnField *f = &s->own_fields[i];
        if (f->slot == slot && f->reads) note(r, field_bit(r->x, f->name), f->late);
    }
}

static bool read_visit(Iron_Visitor *v, Iron_Node *n) {
    ReadScan *r = v->ctx;
    const Fields *x = r->x;
    switch ((int)n->kind) {
        case IRON_NODE_LAMBDA: case IRON_NODE_SPAWN:
            r->deferred++;
            return true;
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)n;
            if (!is_root(x, fa->object)) return true;
            note(r, field_bit(x, fa->field), false);
            return false;
        }
        case IRON_NODE_BINARY: {
            /* `self.p == null` looks at the pointer, not behind it. */
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)n;
            if ((int)b->op != IRON_TOK_EQUALS && (int)b->op != IRON_TOK_NOT_EQUALS) return true;
            return !((is_null(b->right) && own_field(x, b->left)) ||
                     (is_null(b->left) && own_field(x, b->right)));
        }
        case IRON_NODE_METHOD_CALL: case IRON_NODE_CALL: {
            bool method = n->kind == IRON_NODE_METHOD_CALL;
            Iron_Node *recv = method ? ((Iron_MethodCallExpr *)n)->object : NULL;
            Iron_Node **args = method ? ((Iron_MethodCallExpr *)n)->args : ((Iron_CallExpr *)n)->args;
            int argc = method ? ((Iron_MethodCallExpr *)n)->arg_count : ((Iron_CallExpr *)n)->arg_count;
            int whole = recv && is_whole(x, recv) ? 1 : 0;
            for (int i = 0; i < argc; i++) whole += is_whole(x, args[i]) ? 1 : 0;
            if (whole != 1) return true;   /* none, or by two names: read below */
            const Iron_Node *callee = iron_borrow_callee_of(x->table, n);
            const Iron_BorrowSummary *s = callee ? iron_borrow_summary_of(x->table, callee) : NULL;
            given(r, v, s, s ? iron_borrow_summary_self_slot(s) : -1, recv);
            for (int i = 0; i < argc; i++) given(r, v, s, callee_slot(s, callee, i), args[i]);
            return false;
        }
        case IRON_NODE_IDENT:
            /* The object as a whole: copied, given on, captured. */
            if (is_root(x, n)) note(r, UINT32_MAX, false);
            else if (is_bare_field(x, n)) note(r, field_bit(x, ((const Iron_Ident *)n)->name), false);
            return true;
        default:
            return true;
    }
}

static void read_leave(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) ((ReadScan *)v->ctx)->deferred--;
}

/* An expression, or a statement that is read as one: `late` when what it
 * changes may come before what it reads. */
static void leaf(Fields *x, Iron_Node *n, bool late, At *at) {
    if (!n) return;
    bool change = changes(x, n);
    ReadScan r = { x, ~at->set, at->changed || late || change, 0 };
    Iron_Visitor v = { &r, read_visit, read_leave };
    iron_ast_walk(n, &v);
    if (change) at->changed = true;
}

static void way_out(Fields *x, At *at) {
    x->exits &= at->set;
    at->left = true;
}

static At join(At a, At b) {
    if (a.left) return b;
    if (b.left) return a;
    return (At){ a.set & b.set, a.changed || b.changed, false };
}

typedef struct { bool found; } Returns;

static bool returns_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA) return false;
    if (n->kind == IRON_NODE_RETURN) ((Returns *)v->ctx)->found = true;
    return true;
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
static void replaced(Fields *x, uint32_t bits, At *at) {
    ReadScan r = { x, ~at->set, at->changed, 0 };
    for (int i = 0; i < x->count; i++) {
        uint32_t bit = (uint32_t)1 << i;
        if ((bits & bit & r.open) && may_drop(x, x->types[i], 0)) note(&r, bit, false);
    }
    at->set |= bits;
}

static void callee_sets(const Fields *x, const Iron_BorrowSummary *s, int slot, At *at) {
    for (int i = 0; slot >= 0 && i < s->own_field_count; i++)
        if (s->own_fields[i].slot == slot && s->own_fields[i].sets)
            at->set |= field_bit(x, s->own_fields[i].name);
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
            leaf(x, a->value, false, at);
            if (bit) {
                replaced(x, bit, at);
            } else if (a->op == IRON_TOK_ASSIGN && is_root(x, a->target)) {
                if (has_drop_block(x, x->od)) leaf(x, a->target, false, at);
                replaced(x, UINT32_MAX, at);
            } else {
                leaf(x, a->target, false, at);
            }
            /* (A pointer alone is no change of what a pointer leads into.) */
            const Iron_Type *t = type_of(a->target);
            while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
            if ((part_of_it(x, a->target) || through_alias(a->target)) && !(t && t->kind == IRON_TYPE_PTR))
                at->changed = true;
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
            At out = { 0, false, true };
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
            uint32_t before = at->set;
            for (int turn = 0; turn < 2; turn++) {
                if (loop) leaf(x, ((Iron_WhileStmt *)n)->condition, false, at);
                At in = *at;
                statement(x, body, &in);
                /* (Also when the turn was left early: by a `break`.) */
                at->changed = at->changed || in.changed || changes(x, body);
            }
            at->set = before;
            return;
        }
        case IRON_NODE_BREAK: case IRON_NODE_CONTINUE:
            at->left = true;
            return;
        case IRON_NODE_DEFER: {
            At end = *at;
            leaf(x, ((Iron_DeferStmt *)n)->expr, true, &end);
            at->changed = at->changed || end.changed;
            return;
        }
        default: {
            Returns r = { false };
            Iron_Visitor v = { &r, returns_visit, NULL };
            leaf(x, n, false, at);
            iron_ast_walk(n, &v);
            if (r.found) x->exits = 0;
            /* `self.clear()`, `mark(b)`: what the callee sets. */
            if (n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CALL) return;
            const Iron_Node *callee = iron_borrow_callee_of(x->table, n);
            const Iron_BorrowSummary *s = iron_borrow_summary_of(x->table, callee);
            if (!s) return;
            if (n->kind == IRON_NODE_METHOD_CALL && is_whole(x, ((Iron_MethodCallExpr *)n)->object))
                callee_sets(x, s, iron_borrow_summary_self_slot(s), at);
            Iron_Node **args = n->kind == IRON_NODE_CALL ? ((Iron_CallExpr *)n)->args
                                                         : ((Iron_MethodCallExpr *)n)->args;
            int argc = n->kind == IRON_NODE_CALL ? ((Iron_CallExpr *)n)->arg_count
                                                 : ((Iron_MethodCallExpr *)n)->arg_count;
            for (int i = 0; i < argc; i++)
                if (is_whole(x, args[i])) callee_sets(x, s, callee_slot(s, callee, i), at);
            return;
        }
    }
}

typedef struct { const Fields *x; const Iron_Type *type; } SelfType;

static bool self_type_visit(Iron_Visitor *v, Iron_Node *n) {
    SelfType *s = v->ctx;
    if (!s->type && is_root(s->x, n)) s->type = type_of(n);
    return !s->type;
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
static bool infer_object(Iron_Program *program, const Iron_Node *param, int slot, const Iron_Type *t,
                         Iron_Node *body, const Iron_BorrowSummaries *table, Iron_BorrowSummary *own, Iron_Arena *arena) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || slot < 0 ||
        slot >= IRON_BORROW_SUMMARY_MAX_SLOTS)
        return false;
    const Iron_ObjectDecl *od = t->object.decl;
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
    At at = { 0, false, false };
    statement(&x, body, &at);
    if (!at.left) way_out(&x, &at);
    uint64_t known = (uint64_t)1 << slot;
    bool grew = !(own->own_fields_known & known);
    own->own_fields_known |= known;
    for (int i = 0; i < x.count; i++) {
        uint32_t bit = (uint32_t)1 << i;
        Iron_BorrowOwnField f = { slot, x.names[i], (x.reads & bit) != 0, (x.late & bit) != 0,
                                  (x.exits & bit) != 0 };
        if (f.reads || f.late || f.sets) grew |= iron_borrow_summary_own_field(own, &f, arena);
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
            Fields self;
            memset(&self, 0, sizeof(self));
            SelfType st = { &self, NULL };
            Iron_Visitor find = { &st, self_type_visit, NULL };
            iron_ast_walk(body, &find);
            const Iron_Type *t = st.type;
            if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
            grew = infer_object(program, NULL, iron_borrow_summary_self_slot(own), t, body, table, own, arena);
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
                                 ((const Iron_Param *)params[i])->resolved_type, body, table, own, arena);
    return grew;
}
