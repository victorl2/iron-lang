/* borrow_sent_turns.c: what the turns of a loop send (#4026).
 *
 *     for i in range(4) { ch.send(xs[i % 2]) }
 *     val xs = [o, o, o, o]
 *     for i in range(4) { ch.send(xs[i]) }
 *
 * The send rule follows a place by its names (sent_every_turn in
 * borrow_threads.c), and `xs[i]` has another name on each turn. Whether two of
 * them are one object is a question about numbers and about what is in the
 * list. It is answered by running the function up to the send with what is
 * known of its numbers, its conditions and its local lists.
 *
 *   - A number, a `Bool` and a local list of handles are followed through the
 *     locals that hold them. A local that a closure or a task changes, that is
 *     given to a `var` parameter, or that a method changes which is not read
 *     here, is not known at all.
 *   - A condition that is not known is taken as one that lets the send run, as
 *     the rule does for any place. What the branch assigned is not known after
 *     it. A branch that leaves the function or the loop is not followed by the
 *     turns that would come after.
 *   - A range that is not known is long. A number that is not known and that
 *     another is divided by is short: `xs[i % xs.len()]` comes back. Nothing
 *     that rests on this is ever said to be `apart`.
 *
 * `apart` accepts a program, so it is said only when every turn was followed
 * (`exact`), or when the loop itself says that one turn sends: `if i == k`,
 * and `if not sent { ..; sent = true }`. */
#include "analyzer/borrow_sent_turns.h"

#include "analyzer/borrow_flow.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "parser/ast.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    TURNS_MAX = 600,       /* of one loop */
    TURNS_LONG = 24,       /* of one that nothing says the end of */
    STEPS_MAX = 20000,     /* nodes that are read for one question */
    LIST_MAX = 256,
    SHORT = 3,             /* a number that is not known and divides another */
    DEPTH_MAX = 64
};

typedef enum { V_UNKNOWN, V_INT, V_BOOL, V_OBJECT, V_LIST, V_PLACE } ValKind;

typedef struct {
    ValKind   kind;
    bool      is_new;   /* V_OBJECT: made in this function, in nothing else, and leads to no other */
    long long n;        /* V_INT, V_BOOL; V_OBJECT: its number; V_LIST: in Run.lists */
    const Iron_Node *root;   /* V_PLACE: the local it is reached from */
    uint64_t  key;      /* V_PLACE: which one; V_UNKNOWN: the name of the number, or 0 */
} Val;

typedef struct { const Iron_Node *decl; Val val; } Slot;
typedef struct { Val *items; int branch; } List;           /* `items`: stb_ds; `branch`: Run.branch when it was made */
typedef struct { const Iron_Node *key; bool value; } NodeSet;
typedef struct { uint64_t key; int value; } Counts;
typedef struct { Val val; int left; bool closed, guess; } Sent;   /* `left`: the loop that its way left */

typedef enum { NEXT, NEXT_TURN, LEAVE_LOOP, LEAVE } After;

typedef struct {
    const Iron_Node  *decl, *at, *arg;
    Iron_SentNewFn    is_new;
    void             *ctx;
    const Iron_Node **way;      /* stb_ds: from the body down to `at` */
    NodeSet          *on_way;
    NodeSet          *wild;     /* locals that something not followed changes */
    NodeSet          *mutated;  /* locals that are assigned or changed */
    Slot             *env;      /* stb_ds */
    List             *lists;    /* stb_ds */
    struct { uint64_t key; long long value; } *assumed;
    Sent             *sent;     /* stb_ds */
    uint64_t          put;      /* the field that `put_val` was read from or given to last, 0 when that may have changed */
    Val               put_val;
    const Iron_Node  *put_root; /* the local whose value the field is in, NULL for an object that is known */
    Counts           *objects, *places;   /* of what was sent and is open */
    int               open;     /* sends that a later turn can follow */
    int               not_new;  /* of them, those of what may be an earlier object */
    int               made, steps, limit, loops, depth;
    int               branch;   /* a list of an earlier one is kept as it is */
    int               guess;    /* conditions around, that are not known and may tell the turns apart */
    bool              may_leave;   /* the way may have ended at something that is not known */
    bool              exact, stop, long_range;
    bool              same_object, same_place, sure, again, meets;
    bool              has_last;
    Val               last;
} Run;

static Val eval(Run *r, const Iron_Node *e);
static After run(Run *r, const Iron_Node *n);

static bool in_set(NodeSet *s, const Iron_Node *n) { return hmgeti(s, n) >= 0; }

static const Iron_Node *decl_of(const Iron_Node *e) {
    return e && e->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(e).decl : NULL;
}

static const Iron_Type *type_of(const Iron_Node *e) {
    /* (`val t = spawn(..)`: a statement, with no type of its own.) */
    return e && e->kind != IRON_NODE_SPAWN ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
}

static uint64_t mix(uint64_t h, uint64_t x) {
    h ^= x + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdull;
    return (h ^ (h >> 32)) | 1;
}

static uint64_t mix_name(uint64_t h, const char *s) {
    for (; s && *s; s++) h = mix(h, (unsigned char)*s);
    return mix(h, 7);
}

/* ── What the function does with its locals ──────────────────────────────── */

typedef struct {
    Run              *r;
    const Iron_Node **parents;    /* stb_ds */
    int               closures;
    bool              found;
} Scan;

static bool is_closure(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_DEFER ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}

static bool reads_list(const char *m) {
    return strcmp(m, "len") == 0 || strcmp(m, "get") == 0 || strcmp(m, "is_empty") == 0 || strcmp(m, "contains") == 0;
}

static const Iron_Node *callee_named(const Iron_Node *n, const char *name) {
    const Iron_Node *f = n && n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : NULL;
    return f && f->kind == IRON_NODE_IDENT && ((const Iron_Ident *)f)->name && strcmp(((const Iron_Ident *)f)->name, name) == 0 ? n : NULL;
}

/* Code that is not read here may change it: a global, and what a `var`
 * parameter was given. */
static bool is_open(const Iron_Node *d) {
    return (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global) || (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
           (d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var);
}

/* Is the use of a list, a number or a `Bool` by the name `id` one that is
 * followed? 0: it is, 1: it changes the local where that is seen, 2: no. */
static int use_of(const Scan *s, const Iron_Node *id) {
    ptrdiff_t at = arrlen(s->parents);
    const Iron_Node *up = at > 0 ? s->parents[at - 1] : NULL, *over = at > 1 ? s->parents[at - 2] : NULL;
    if (((const Iron_Ident *)id)->is_var_arg) return 2;
    if (!up) return 0;
    const Iron_Type *t = type_of(id);
    bool list = t && t->kind == IRON_TYPE_ARRAY;
    switch ((int)up->kind) {
        case IRON_NODE_ASSIGN: return ((const Iron_AssignStmt *)up)->target == id ? 1 : 0;
        case IRON_NODE_INDEX: {
            const Iron_IndexExpr *ix = (const Iron_IndexExpr *)up;
            if (ix->object != id) return 0;
            if (ix->is_var_arg) return 2;
            return over && over->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)over)->target == up ? 1 : 0;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)up;
            if (mc->object != id) return 0;
            if (!list) return t && (t->kind == IRON_TYPE_RC || !mc->moves_binding) ? 0 : 2;
            if (!mc->method || mc->moves_binding || mc->moves_any) return 2;
            if (reads_list(mc->method)) return 0;
            bool followed = (strcmp(mc->method, "push") == 0 && mc->arg_count == 1) || (strcmp(mc->method, "reverse") == 0 && !mc->arg_count);
            return followed && over && over->kind == IRON_NODE_BLOCK ? 1 : 2;
        }
        case IRON_NODE_CALL: {
            if (callee_named(up, "len")) return 0;
            const Iron_Symbol *f = ((const Iron_CallExpr *)up)->callee->kind == IRON_NODE_IDENT
                                       ? ((const Iron_Ident *)((const Iron_CallExpr *)up)->callee)->resolved_sym : NULL;
            /* (`take(xs)` leaves an empty one; a pointer to it may be anywhere.) */
            return (f && f->decl_node) || (f && f->sym_kind == IRON_SYM_TYPE) || callee_named(up, "range") || callee_named(up, "println") ? 0 : 2;
        }
        case IRON_NODE_UNARY: return ((const Iron_UnaryExpr *)up)->op == IRON_TOK_NOT || ((const Iron_UnaryExpr *)up)->op == IRON_TOK_MINUS ? 0 : 2;
        default: return 0;
    }
}

static bool scan_visit(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = decl_of(n);
        int use = d ? use_of(s, n) : 0;
        if (use) hmput(s->r->mutated, d, true);
        if (use == 2 || (use && (s->closures || is_open(d)))) hmput(s->r->wild, d, true);
    }
    if (is_closure(n)) s->closures++;
    if (!s->found && n == s->r->at) {
        s->found = true;
        for (ptrdiff_t i = 0; i < arrlen(s->parents); i++) arrput(s->r->way, s->parents[i]);
        arrput(s->r->way, n);
    }
    arrput(s->parents, n);
    return true;
}

static void scan_post(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    if (is_closure(n)) s->closures--;
    if (arrlen(s->parents)) arrsetlen(s->parents, arrlen(s->parents) - 1);
}

static void scan(Run *r) {
    Scan s = { .r = r };
    Iron_Visitor v = { &s, scan_visit, scan_post };
    iron_ast_walk((Iron_Node *)r->decl, &v);
    arrfree(s.parents);
    for (ptrdiff_t i = 0; i < arrlen(r->way); i++) hmput(r->on_way, r->way[i], true);
}

/* ── Values ──────────────────────────────────────────────────────────────── */

static Slot *slot_of(Run *r, const Iron_Node *d) {
    for (ptrdiff_t i = arrlen(r->env) - 1; i >= 0; i--)
        if (r->env[i].decl == d) return &r->env[i];
    return NULL;
}

static void set_slot(Run *r, const Iron_Node *d, Val v) {
    Slot *s = slot_of(r, d);
    /* (A field of what this name stood for is another one now.) */
    if (r->put_root == d) r->put = 0;
    if (in_set(r->wild, d) || is_open(d)) v = (Val){ 0 };
    if (s) s->val = v;
    else arrput(r->env, ((Slot){ d, v }));
}

static Val number(long long n) { return (Val){ .kind = V_INT, .n = n }; }
static Val truth(bool b) { return (Val){ .kind = V_BOOL, .n = b }; }

static Val new_list(Run *r, Val *items) {
    List l = { items, r->branch };
    arrput(r->lists, l);
    return (Val){ .kind = V_LIST, .n = arrlen(r->lists) - 1 };
}

/* The list, to be changed: where a branch that may not be taken changes it, a
 * list of its own. */
static Val **own_items(Run *r, Slot *at) {
    if (r->lists[at->val.n].branch != r->branch) {
        Val *copy = NULL;
        const Val *in = r->lists[at->val.n].items;
        for (ptrdiff_t i = 0; i < arrlen(in); i++) arrput(copy, in[i]);
        at->val = new_list(r, copy);
    }
    return &r->lists[at->val.n].items;
}

/* The value of a name of its own: a list is copied. */
static Val named(Run *r, Val v) {
    if (v.kind != V_LIST) return v;
    Val *copy = NULL;
    const Val *in = r->lists[v.n].items;
    for (ptrdiff_t i = 0; i < arrlen(in); i++) arrput(copy, in[i]);
    return new_list(r, copy);
}

/* What is kept in a list or under another name is the object, and not the place
 * it was read from: that may have another one when it is read again. */
static Val kept(Val v) { return v.kind == V_PLACE ? (Val){ 0 } : v; }

/* A number that is known is what every width of integer has. */
static Val whole(const Iron_Node *e, long long n) {
    const Iron_Type *t = type_of(e);
    long long most = t && t->kind == IRON_TYPE_INT ? INT_MAX : 127, least = t && t->kind == IRON_TYPE_INT ? INT_MIN : 0;
    return n > most || n < least ? (Val){ 0 } : number(n);
}

static Val with_assumed(Run *r, Val v) {
    ptrdiff_t at = v.kind == V_UNKNOWN && v.key ? hmgeti(r->assumed, v.key) : -1;
    return at >= 0 ? number(r->assumed[at].value) : v;
}

static Val assume(Run *r, Val v, long long value) {
    if (v.kind != V_UNKNOWN || !v.key) return v;
    r->exact = false;
    hmput(r->assumed, v.key, value);
    return number(value);
}

static Val eval_ident(Run *r, const Iron_Node *e) {
    const Iron_Node *d = decl_of(e);
    if (!d) return (Val){ 0 };
    const Iron_Type *t = type_of(e);
    bool holds = t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_OBJECT);
    const Slot *s = slot_of(r, d);
    /* (A value that is not known is still at a place.) */
    if (s && (s->val.kind != V_UNKNOWN || !holds)) return with_assumed(r, s->val);
    if (!holds && in_set(r->wild, d)) return (Val){ 0 };
    const Iron_ValDecl *g = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    if (g && g->is_global && !g->binding_count && g->init && (g->init->kind == IRON_NODE_INT_LIT || g->init->kind == IRON_NODE_BOOL_LIT))
        return eval(r, g->init);
    uint64_t key = mix((uint64_t)(uintptr_t)d, 1);
    if (holds) {
        /* A handle that this function never replaces is one object. */
        if (!s && t->kind == IRON_TYPE_RC && d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var && !in_set(r->mutated, d)) {
            Val v = { .kind = V_OBJECT, .n = ++r->made };
            set_slot(r, d, v);
            return v;
        }
        return (Val){ .kind = V_PLACE, .key = key, .root = d };
    }
    bool fixed = d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var && !in_set(r->mutated, d);
    return with_assumed(r, (Val){ .key = fixed ? key : 0 });
}

/* Handles, numbers or `Bool`s. (A list in a list is changed through the outer
 * one: that is not followed.) */
static bool plain_list(const Iron_Type *t) {
    const Iron_Type *in = t && t->kind == IRON_TYPE_ARRAY ? t->array.elem : NULL;
    return in && (in->kind == IRON_TYPE_RC || in->kind == IRON_TYPE_INT || in->kind == IRON_TYPE_BOOL);
}

static Val element(Run *r, Val list, Val index) {
    if (index.kind != V_INT) return (Val){ 0 };
    if (list.kind == V_LIST) {
        const Val *items = r->lists[list.n].items;
        return index.n >= 0 && index.n < arrlen(items) ? items[index.n] : (Val){ 0 };
    }
    return list.kind == V_PLACE ? (Val){ .kind = V_PLACE, .root = list.root, .key = mix(mix(list.key, 3), (uint64_t)index.n) } : (Val){ 0 };
}

static Val length(Run *r, Val list) {
    if (list.kind == V_LIST) return number(arrlen(r->lists[list.n].items));
    return list.kind == V_PLACE ? with_assumed(r, (Val){ .key = mix(list.key, 5) }) : (Val){ 0 };
}

static Val eval_binary(Run *r, const Iron_BinaryExpr *b) {
    Val x = eval(r, b->left), y = eval(r, b->right);
    if (b->op == IRON_TOK_AND || b->op == IRON_TOK_OR) {
        bool ends = b->op == IRON_TOK_OR;
        if ((x.kind == V_BOOL && x.n == ends) || (y.kind == V_BOOL && y.n == ends)) return truth(ends);
        return x.kind == V_BOOL && y.kind == V_BOOL ? truth(!ends) : (Val){ 0 };
    }
    if (b->op == IRON_TOK_PERCENT && x.kind == V_INT && !r->long_range) y = assume(r, y, SHORT);
    if (x.kind == V_BOOL && y.kind == V_BOOL && (b->op == IRON_TOK_EQUALS || b->op == IRON_TOK_NOT_EQUALS))
        return truth((x.n == y.n) == (b->op == IRON_TOK_EQUALS));
    if (x.kind == V_OBJECT && y.kind == V_OBJECT && x.n == y.n && (b->op == IRON_TOK_EQUALS || b->op == IRON_TOK_NOT_EQUALS)) return truth(b->op == IRON_TOK_EQUALS);
    if (x.kind != V_INT || y.kind != V_INT) return (Val){ 0 };
    const Iron_Node *e = (const Iron_Node *)b;
    switch ((int)b->op) {
        case IRON_TOK_PLUS: return whole(e, x.n + y.n);
        case IRON_TOK_MINUS: return whole(e, x.n - y.n);
        case IRON_TOK_STAR: return whole(e, x.n * y.n);
        case IRON_TOK_SLASH: return x.n < 0 || y.n <= 0 ? (Val){ 0 } : whole(e, x.n / y.n);
        case IRON_TOK_PERCENT: return x.n < 0 || y.n <= 0 ? (Val){ 0 } : whole(e, x.n % y.n);
        case IRON_TOK_AMP: return x.n < 0 || y.n < 0 ? (Val){ 0 } : whole(e, x.n & y.n);
        case IRON_TOK_EQUALS: return truth(x.n == y.n);
        case IRON_TOK_NOT_EQUALS: return truth(x.n != y.n);
        case IRON_TOK_LESS: return truth(x.n < y.n);
        case IRON_TOK_LESS_EQ: return truth(x.n <= y.n);
        case IRON_TOK_GREATER: return truth(x.n > y.n);
        case IRON_TOK_GREATER_EQ: return truth(x.n >= y.n);
        default: return (Val){ 0 };
    }
}

static Val eval_kind(Run *r, const Iron_Node *e) {
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: {
            const char *s = ((const Iron_IntLit *)e)->value;
            char *end = NULL;
            long long n = s ? strtoll(s, &end, 10) : 0;
            return s && *s && end && !*end && !((const Iron_IntLit *)e)->exceeds_int ? whole(e, n) : (Val){ 0 };
        }
        case IRON_NODE_BOOL_LIT: return truth(((const Iron_BoolLit *)e)->value);
        case IRON_NODE_IDENT: return eval_ident(r, e);
        case IRON_NODE_UNARY: {
            Val v = eval(r, ((const Iron_UnaryExpr *)e)->operand);
            if (((const Iron_UnaryExpr *)e)->op == IRON_TOK_NOT && v.kind == V_BOOL) return truth(!v.n);
            return ((const Iron_UnaryExpr *)e)->op == IRON_TOK_MINUS && v.kind == V_INT ? whole(e, -v.n) : (Val){ 0 };
        }
        case IRON_NODE_BINARY: return eval_binary(r, (const Iron_BinaryExpr *)e);
        case IRON_NODE_INDEX:
            return element(r, eval(r, ((const Iron_IndexExpr *)e)->object), eval(r, ((const Iron_IndexExpr *)e)->index));
        case IRON_NODE_FIELD_ACCESS: {
            Val of = eval(r, ((const Iron_FieldAccess *)e)->object);
            const Iron_Type *t = type_of(e);
            /* (A number in a field may be counted up by whoever has the object.) */
            if (!t || !(t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_OBJECT)) return (Val){ 0 };
            uint64_t key = of.kind == V_PLACE ? of.key : of.kind == V_OBJECT ? mix((uint64_t)of.n, 11) : 0;
            if (!key) return (Val){ 0 };
            key = mix_name(key, ((const Iron_FieldAccess *)e)->field);
            if (t->kind != IRON_TYPE_RC) return (Val){ .kind = V_PLACE, .key = key, .root = of.root };
            /* What is read is there until something may put another one there. */
            if (key != r->put || r->put_val.kind != V_OBJECT) {
                r->put = key;
                r->put_root = of.root;
                r->put_val = (Val){ .kind = V_OBJECT, .n = ++r->made };
            }
            return r->put_val;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            const Iron_Type *t = type_of(mc->object);
            if (!mc->method || !t || t->kind != IRON_TYPE_ARRAY) break;
            if (strcmp(mc->method, "len") == 0 && !mc->arg_count) return length(r, eval(r, mc->object));
            if (strcmp(mc->method, "get") == 0 && mc->arg_count == 1) return element(r, eval(r, mc->object), eval(r, mc->args[0]));
            break;
        }
        case IRON_NODE_CALL:
            if (callee_named(e, "len") && ((const Iron_CallExpr *)e)->arg_count == 1) return length(r, eval(r, ((const Iron_CallExpr *)e)->args[0]));
            break;
        case IRON_NODE_ARRAY_LIT: {
            const Iron_ArrayLit *a = (const Iron_ArrayLit *)e;
            if (a->size || a->element_count > LIST_MAX || !plain_list(type_of(e))) return (Val){ 0 };
            Val *items = NULL;
            for (int i = 0; i < a->element_count; i++) arrput(items, kept(eval(r, a->elements[i])));
            return new_list(r, items);
        }
        default: break;
    }
    const Iron_Type *t = type_of(e);
    if (t && t->kind == IRON_TYPE_RC && r->is_new(r->ctx, e)) {
        /* (One that leads to others may be given a part of another one later.) */
        return (Val){ .kind = V_OBJECT, .is_new = r->is_new(r->ctx, e) == IRON_SENT_NEW_ALONE, .n = ++r->made };
    }
    return (Val){ 0 };
}

static Val eval(Run *r, const Iron_Node *e) {
    if (!e || r->depth > DEPTH_MAX || ++r->steps > r->limit) {
        if (e) r->exact = false;
        if (r->steps > r->limit) r->stop = true;
        return (Val){ 0 };
    }
    r->depth++;
    Val v = eval_kind(r, e);
    r->depth--;
    return v;
}

/* ── The run ─────────────────────────────────────────────────────────────── */

static bool forget_visit(Iron_Visitor *v, Iron_Node *n) {
    Run *r = v->ctx;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = decl_of(n);
        Slot *s = d && in_set(r->mutated, d) ? slot_of(r, d) : NULL;
        if (s) s->val = (Val){ 0 };
    }
    return true;
}

/* What `n` may have changed is not known any more. */
static void forget(Run *r, const Iron_Node *n) {
    r->put = 0;
    Iron_Visitor v = { r, forget_visit, NULL };
    if (n) iron_ast_walk((Iron_Node *)n, &v);
}

static void count(Counts **m, uint64_t key, int by) {
    ptrdiff_t at = hmgeti(*m, key);
    int is = at >= 0 ? (*m)[at].value : 0;
    hmput(*m, key, is + by);
}

static bool counted(Counts *m, uint64_t key) {
    ptrdiff_t at = hmgeti(m, key);
    return at >= 0 && m[at].value > 0;
}

static void tally(Run *r, const Sent *s, int by) {
    r->open += by;
    /* (The turns that a condition tells apart may be ones that send another.) */
    if (!s->guess && s->val.kind == V_OBJECT) count(&r->objects, (uint64_t)s->val.n, by);
    if (!s->guess && s->val.kind == V_PLACE) count(&r->places, s->val.key, by);
    if (!(s->val.kind == V_OBJECT && s->val.is_new)) r->not_new += by;
}

/* The send is reached. */
static void reach(Run *r) {
    Val v = eval(r, r->arg);
    r->last = v;
    if (r->open) {
        r->again = true;
        if (!r->guess && v.kind == V_OBJECT && counted(r->objects, (uint64_t)v.n)) {
            r->same_object = r->meets = true;
            if (!r->may_leave && r->exact) r->sure = true;
        }
        for (ptrdiff_t i = 0; v.kind == V_OBJECT && !r->meets && i < arrlen(r->sent); i++)
            if (!r->sent[i].closed && r->sent[i].val.kind == V_OBJECT && r->sent[i].val.n == v.n) r->meets = true;
        if (!r->guess && v.kind == V_PLACE && counted(r->places, v.key)) r->same_place = true;
        if (r->not_new || !(v.kind == V_OBJECT && v.is_new)) r->meets = true;
    }
    Sent s = { v, 0, false, r->guess > 0 };
    arrput(r->sent, s);
    tally(r, &s, 1);
    r->has_last = true;
}

/* The sends from `from` on are followed by no other: the way that made them
 * left the function, or this `loop` alone: the loops around it go on. */
static void close_from(Run *r, ptrdiff_t from, bool loop) {
    for (ptrdiff_t i = from; i < arrlen(r->sent); i++)
        if (!r->sent[i].closed) {
            r->sent[i].closed = true;
            if (loop) r->sent[i].left = r->loops;
            tally(r, &r->sent[i], -1);
        }
}

/* Does the expression run code that may put another object in a field? */
static bool calls_visit(Iron_Visitor *v, Iron_Node *n) {
    Run *r = v->ctx;
    bool calls = n->kind == IRON_NODE_CALL ? !callee_named(n, "len") && !callee_named(n, "range") && !callee_named(n, "println")
                                           : n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT || n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_AWAIT;
    if (n->kind == IRON_NODE_LAMBDA) calls = true;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_Type *t = type_of(((const Iron_MethodCallExpr *)n)->object);
        while (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
        /* (A list and a channel run nothing of the program.) */
        if (t && (t->kind == IRON_TYPE_ARRAY || (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name && strcmp(t->object.decl->name, "Channel") == 0)))
            calls = t->kind == IRON_TYPE_ARRAY && r->put_root && ((const Iron_MethodCallExpr *)n)->method && !reads_list(((const Iron_MethodCallExpr *)n)->method);
    }
    if (calls && r->is_new(r->ctx, n)) return false;
    if (calls) r->put = 0;
    return r->put != 0;
}

/* An expression with the send in it, or a statement that is not followed. */
static After reach_in(Run *r, const Iron_Node *n) {
    ptrdiff_t i = 0;
    while (i < arrlen(r->way) && r->way[i] != n) i++;
    for (; i < arrlen(r->way); i++) {
        const Iron_Node *k = r->way[i];
        if (k->kind == IRON_NODE_SPAWN) {
            ptrdiff_t from = arrlen(r->sent);
            (void)run(r, ((const Iron_SpawnStmt *)k)->body);
            /* (A task that returned leaves the loop that started it alone.) */
            for (ptrdiff_t s = from; s < arrlen(r->sent); s++)
                if (r->sent[s].closed) {
                    r->sent[s].closed = false;
                    tally(r, &r->sent[s], 1);
                }
            return NEXT;
        }
        if (k->kind == IRON_NODE_LAMBDA || k->kind == IRON_NODE_DEFER || k->kind == IRON_NODE_MATCH_EXPR) break;
        if (k == r->at) {
            reach(r);
            return NEXT;
        }
    }
    r->exact = false;
    r->stop = true;
    return LEAVE;
}

static bool leaves_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = v->ctx;
    if (n->kind == IRON_NODE_CONTINUE || n->kind == IRON_NODE_BREAK || n->kind == IRON_NODE_RETURN) *found = true;
    return !*found;
}

static bool tells_apart(Run *r, const Iron_Node *cond);

/* A branch that is taken or not. */
static void maybe(Run *r, const Iron_Node *body, bool guess) {
    if (!body) return;
    /* What comes after it is then done, or not. */
    bool leaves = false;
    Iron_Visitor lv = { &leaves, leaves_visit, NULL };
    iron_ast_walk((Iron_Node *)body, &lv);
    if (leaves) {
        r->exact = false;
        r->may_leave = true;
    }
    if (!in_set(r->on_way, body)) return;
    r->guess += guess;
    r->branch++;
    Slot *before = NULL;
    for (ptrdiff_t i = 0; i < arrlen(r->env); i++) arrput(before, r->env[i]);
    uint64_t put = r->put;
    Val put_val = r->put_val;
    ptrdiff_t from = arrlen(r->sent);
    After a = run(r, body);
    if (a == LEAVE || a == LEAVE_LOOP) close_from(r, from, a == LEAVE_LOOP);
    arrfree(r->env);
    r->env = before;
    r->guess -= guess;
    r->branch++;
    r->put = put;
    r->put_val = put_val;
}

static After run_if(Run *r, const Iron_IfStmt *s) {
    bool open = false;   /* an earlier condition is not known */
    bool guess = false;  /* ... and may say another thing on each turn */
    After out = NEXT;
    for (int i = -1; i <= s->elif_count; i++) {
        const Iron_Node *cond = i < 0 ? s->condition : i < s->elif_count ? s->elif_conds[i] : NULL;
        const Iron_Node *body = i < 0 ? s->body : i < s->elif_count ? s->elif_bodies[i] : s->else_body;
        if (cond && in_set(r->on_way, cond)) (void)reach_in(r, cond);
        Val v = cond ? eval(r, cond) : truth(true);
        /* (What a later condition calls.) */
        if (i >= 0 && cond) r->put = 0;
        if (v.kind == V_BOOL && !v.n) continue;
        bool is = v.kind == V_BOOL;
        if (is && !open) {
            out = body ? run(r, body) : NEXT;
            return out;
        }
        guess |= !is && tells_apart(r, cond);
        maybe(r, body, guess);
        open = true;
        if (is) break;
    }
    forget(r, (const Iron_Node *)s);
    return NEXT;
}

static After loop_ends(Run *r, After a, ptrdiff_t from) {
    /* What left this loop only is followed by what the loops around it send. */
    for (ptrdiff_t i = from; i < arrlen(r->sent); i++)
        if (r->sent[i].closed && r->sent[i].left == r->loops) {
            r->sent[i].closed = false;
            r->sent[i].left = 0;
            tally(r, &r->sent[i], 1);
        }
    r->loops--;
    return a == LEAVE ? LEAVE : NEXT;
}

static After run_while(Run *r, const Iron_WhileStmt *w) {
    r->loops++;
    ptrdiff_t from = arrlen(r->sent);
    After a = NEXT;
    bool known = true;
    int turns = 0;
    for (; !r->stop && a != LEAVE && a != LEAVE_LOOP; turns++) {
        if (in_set(r->on_way, w->condition)) (void)reach_in(r, w->condition);
        Val v = eval(r, w->condition);
        if (turns && w->condition && r->put) {
            Iron_Visitor cv = { r, calls_visit, NULL };
            iron_ast_walk(w->condition, &cv);
        }
        if (v.kind == V_BOOL && !v.n) break;
        if (v.kind != V_BOOL) known = r->exact = false;
        if (turns >= (known ? TURNS_MAX : TURNS_LONG)) {
            known = r->exact = false;
            break;
        }
        a = run(r, w->body);
    }
    if (!known) forget(r, w->body);
    return loop_ends(r, known ? a : NEXT, from);
}

static After run_for(Run *r, const Iron_ForStmt *f) {
    const Iron_Node *d = (const Iron_Node *)f, *over = f->iterable;
    const Iron_CallExpr *range = callee_named(over, "range") ? (const Iron_CallExpr *)over : NULL;
    if (over && in_set(r->on_way, over)) return reach_in(r, over);
    long long turns = TURNS_LONG;
    bool known = false, was = r->long_range;
    Val list = { 0 };
    if (range && range->arg_count == 1) {
        Val n = eval(r, range->args[0]);
        if (n.kind != V_INT && !n.key) r->long_range = true;   /* (what divides may be this number) */
        n = assume(r, n, TURNS_LONG);
        if (n.kind == V_INT) {
            known = true;
            turns = n.n;
        }
    } else if (!range && !f->var_name2) {
        list = eval(r, over);
        if (list.kind == V_LIST) {
            known = true;
            turns = arrlen(r->lists[list.n].items);
        }
    }
    r->loops++;
    ptrdiff_t from = arrlen(r->sent);
    After a = NEXT;
    if (!known) r->exact = false;
    for (long long i = 0; i < turns && !r->stop && a != LEAVE && a != LEAVE_LOOP; i++) {
        if (i >= TURNS_MAX) {
            known = r->exact = false;
            break;
        }
        if (!f->var_name2) set_slot(r, d, range ? number(i) : list.kind == V_LIST ? r->lists[list.n].items[i] : (Val){ 0 });
        a = run(r, f->body);
        /* (The turns of a parallel `for` do not see each other's end.) */
        if (f->is_parallel) a = NEXT;
    }
    if (!known) forget(r, f->body);
    r->long_range = was;
    return loop_ends(r, known ? a : NEXT, from);
}

static After run_assign(Run *r, const Iron_AssignStmt *s) {
    const Iron_Node *t = s->target;
    Val v = eval(r, s->value);
    if (t && t->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = decl_of(t);
        if (!d) return NEXT;
        if (s->op != IRON_TOK_ASSIGN) {
            Val x = eval(r, t);
            long long n = 0;
            bool is = x.kind == V_INT && v.kind == V_INT;
            if (is && s->op == IRON_TOK_PLUS_ASSIGN) n = x.n + v.n;
            else if (is && s->op == IRON_TOK_MINUS_ASSIGN) n = x.n - v.n;
            else is = false;
            v = is ? whole(t, n) : (Val){ 0 };
        }
        set_slot(r, d, v.kind == V_LIST ? named(r, v) : kept(v));
        return NEXT;
    }
    if (t && t->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_Type *ft = type_of(t);
        if (ft && (ft->kind == IRON_TYPE_INT || ft->kind == IRON_TYPE_BOOL || ft->kind == IRON_TYPE_FLOAT || ft->kind == IRON_TYPE_STRING)) return NEXT;
        Val of = eval(r, ((const Iron_FieldAccess *)t)->object);
        uint64_t key = of.kind == V_PLACE ? of.key : of.kind == V_OBJECT ? mix((uint64_t)of.n, 11) : 0;
        r->put_root = of.root;
        r->put = key && ft && ft->kind == IRON_TYPE_RC && s->op == IRON_TOK_ASSIGN ? mix_name(key, ((const Iron_FieldAccess *)t)->field) : 0;
        r->put_val = v;
        return NEXT;
    }
    if (t && t->kind == IRON_NODE_INDEX) {
        const Iron_Node *d = decl_of(((const Iron_IndexExpr *)t)->object);
        if (r->put_root) r->put = 0;
        Val index = eval(r, ((const Iron_IndexExpr *)t)->index);
        Slot *at = d ? slot_of(r, d) : NULL;   /* (after what is read, which may add a slot) */
        if (!at || at->val.kind != V_LIST) return NEXT;
        Val *items = *own_items(r, at);
        for (ptrdiff_t i = 0; i < arrlen(items); i++)
            if (index.kind != V_INT || index.n == i) items[i] = index.kind == V_INT && s->op == IRON_TOK_ASSIGN ? kept(v) : (Val){ 0 };
    }
    return NEXT;
}

/* `xs.push(o)` and `xs.reverse()`, of a list that is followed. */
static void run_change(Run *r, const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = type_of(mc->object);
    const Iron_Node *d = decl_of(mc->object);
    if (!d || !t || t->kind != IRON_TYPE_ARRAY || !mc->method) return;
    Slot *at = slot_of(r, d);
    if (!at || at->val.kind != V_LIST) return;
    if (strcmp(mc->method, "reverse") == 0 && !mc->arg_count) {
        Val *items = *own_items(r, at);
        for (ptrdiff_t i = 0, k = arrlen(items) - 1; i < k; i++, k--) {
            Val x = items[i];
            items[i] = items[k];
            items[k] = x;
        }
        return;
    }
    if (strcmp(mc->method, "push") != 0 || mc->arg_count != 1) return;
    Val v = kept(eval(r, mc->args[0]));
    at = slot_of(r, d);   /* (what was read may have added a slot) */
    if (!at || at->val.kind != V_LIST) return;
    if (arrlen(r->lists[at->val.n].items) >= LIST_MAX) at->val = (Val){ 0 };
    else arrput(*own_items(r, at), v);
}

static After run(Run *r, const Iron_Node *n) {
    if (!n || r->stop) return NEXT;
    const Iron_Node *first = n->kind == IRON_NODE_IF      ? ((const Iron_IfStmt *)n)->condition
                             : n->kind == IRON_NODE_WHILE ? ((const Iron_WhileStmt *)n)->condition
                             : n->kind == IRON_NODE_FOR   ? ((const Iron_ForStmt *)n)->iterable
                             : n->kind == IRON_NODE_BLOCK ? NULL : n;
    if (r->put && first) {
        Iron_Visitor v = { r, calls_visit, NULL };
        iron_ast_walk((Iron_Node *)first, &v);
    }
    if (++r->steps > r->limit) {
        r->exact = false;
        r->stop = true;
        return LEAVE;
    }
    bool way = in_set(r->on_way, n);
    switch ((int)n->kind) {
        case IRON_NODE_BLOCK: {
            const Iron_Block *b = (const Iron_Block *)n;
            for (int i = 0; i < b->stmt_count && !r->stop; i++) {
                After a = run(r, b->stmts[i]);
                if (a != NEXT) return a;
            }
            return NEXT;
        }
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL: {
            const Iron_ValDecl *vd = n->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)n : NULL;
            const Iron_Node *init = vd ? vd->init : ((const Iron_VarDecl *)n)->init;
            After a = way && init ? reach_in(r, init) : NEXT;
            Val v = init && !(vd && vd->binding_count) ? eval(r, init) : (Val){ 0 };
            /* (A `val` read from a place is the object it had then.) */
            set_slot(r, n, init && init->kind == IRON_NODE_IDENT ? named(r, v) : v);
            return a;
        }
        case IRON_NODE_ASSIGN: {
            After a = way ? reach_in(r, n) : NEXT;
            return a == NEXT ? run_assign(r, (const Iron_AssignStmt *)n) : a;
        }
        case IRON_NODE_IF: return run_if(r, (const Iron_IfStmt *)n);
        case IRON_NODE_WHILE: return run_while(r, (const Iron_WhileStmt *)n);
        case IRON_NODE_FOR: return run_for(r, (const Iron_ForStmt *)n);
        case IRON_NODE_BREAK: return LEAVE_LOOP;
        case IRON_NODE_CONTINUE: return NEXT_TURN;
        case IRON_NODE_RETURN: {
            if (way) (void)reach_in(r, n);
            return LEAVE;
        }
        case IRON_NODE_MATCH: {
            const Iron_MatchStmt *m = (const Iron_MatchStmt *)n;
            if (m->subject && in_set(r->on_way, m->subject)) (void)reach_in(r, m->subject);
            Val on = m->subject ? eval(r, m->subject) : (Val){ 0 };
            bool known = on.kind == V_INT;
            for (int i = 0; i < m->case_count; i++) {
                const Iron_MatchCase *mc = m->cases[i] && m->cases[i]->kind == IRON_NODE_MATCH_CASE ? (const Iron_MatchCase *)m->cases[i] : NULL;
                Val at = known && mc && mc->pattern && mc->pattern->kind == IRON_NODE_INT_LIT ? eval(r, mc->pattern) : (Val){ 0 };
                if (at.kind == V_INT && at.n == on.n) return run(r, mc->body);
                known &= at.kind == V_INT;
            }
            if (known) return m->else_body ? run(r, m->else_body) : NEXT;
            for (int i = 0; i < m->case_count; i++)
                if (m->cases[i] && m->cases[i]->kind == IRON_NODE_MATCH_CASE) maybe(r, ((const Iron_MatchCase *)m->cases[i])->body, true);
            maybe(r, m->else_body, true);
            forget(r, n);
            return NEXT;
        }
        case IRON_NODE_METHOD_CALL:
            if (way) return reach_in(r, n);
            run_change(r, (const Iron_MethodCallExpr *)n);
            return NEXT;
        default:
            if (way) return reach_in(r, n);
            /* (What a call, a task or a closure changes was never known.) */
            if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_SPAWN && n->kind != IRON_NODE_AWAIT && n->kind != IRON_NODE_DEFER) forget(r, n);
            return NEXT;
    }
}

/* ── One turn that the loop itself says ──────────────────────────────────── */

typedef struct {
    const Iron_Node *local;
    bool other;
} Assigned;

/* Is the local given something else than `true` in the loop? */
static bool assigned_visit(Iron_Visitor *v, Iron_Node *n) {
    Assigned *a = v->ctx;
    if (n->kind == IRON_NODE_ASSIGN && decl_of(((const Iron_AssignStmt *)n)->target) == a->local) {
        const Iron_AssignStmt *s = (const Iron_AssignStmt *)n;
        if (s->op != IRON_TOK_ASSIGN || !s->value || s->value->kind != IRON_NODE_BOOL_LIT || !((const Iron_BoolLit *)s->value)->value) a->other = true;
    }
    return !a->other;
}

typedef struct { const Iron_Node *what; bool found; } Within;

static bool within_visit(Iron_Visitor *v, Iron_Node *n) {
    Within *w = v->ctx;
    if (n == w->what) w->found = true;
    return !w->found;
}

static bool within(const Iron_Node *top, const Iron_Node *what) {
    Within w = { what, false };
    Iron_Visitor v = { &w, within_visit, NULL };
    iron_ast_walk((Iron_Node *)top, &v);
    return w.found;
}

/* Is the number the same on every turn of the loop? */
static bool same_in_loop(Run *r, const Iron_Node *e, const Iron_Node *loop) {
    if (!e) return false;
    if (e->kind == IRON_NODE_INT_LIT) return true;
    if (e->kind == IRON_NODE_UNARY) return same_in_loop(r, ((const Iron_UnaryExpr *)e)->operand, loop);
    if (e->kind == IRON_NODE_BINARY) return same_in_loop(r, ((const Iron_BinaryExpr *)e)->left, loop) && same_in_loop(r, ((const Iron_BinaryExpr *)e)->right, loop);
    const Iron_Node *d = decl_of(e);
    if (!d || in_set(r->mutated, d) || d == loop) return false;
    if (d->kind == IRON_NODE_PARAM) return !((const Iron_Param *)d)->is_var;
    if (d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->is_global || !within(loop, d);
    return (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global && !within(loop, d)) || (d->kind == IRON_NODE_FOR && !within(loop, d));
}

/* May the condition say another thing on another turn, of any loop around? */
static bool tells_apart(Run *r, const Iron_Node *cond) {
    for (ptrdiff_t i = 0; i < arrlen(r->way); i++)
        if (r->way[i]->kind == IRON_NODE_FOR || r->way[i]->kind == IRON_NODE_WHILE) return !same_in_loop(r, cond, r->way[i]);
    return false;
}

/* Does the condition hold on one turn of the loop at the most? `body` is what
 * it guards, `at` its place on the way. */
static bool holds_once(Run *r, const Iron_Node *cond, ptrdiff_t loop, ptrdiff_t body) {
    if (!cond) return false;
    const Iron_BinaryExpr *b = cond->kind == IRON_NODE_BINARY ? (const Iron_BinaryExpr *)cond : NULL;
    if (b && b->op == IRON_TOK_AND) return holds_once(r, b->left, loop, body) || holds_once(r, b->right, loop, body);
    const Iron_ForStmt *f = r->way[loop]->kind == IRON_NODE_FOR ? (const Iron_ForStmt *)r->way[loop] : NULL;
    if (b && b->op == IRON_TOK_EQUALS && f && !f->var_name2 && callee_named(f->iterable, "range"))
        return (decl_of(b->left) == r->way[loop] && same_in_loop(r, b->right, r->way[loop])) ||
               (decl_of(b->right) == r->way[loop] && same_in_loop(r, b->left, r->way[loop]));
    /* `if not sent { ..; sent = true }` */
    if (cond->kind != IRON_NODE_UNARY || ((const Iron_UnaryExpr *)cond)->op != IRON_TOK_NOT) return false;
    const Iron_Node *d = decl_of(((const Iron_UnaryExpr *)cond)->operand);
    if (!d || d->kind != IRON_NODE_VAR_DECL || ((const Iron_VarDecl *)d)->is_global || in_set(r->wild, d) || within(r->way[loop], d) ||
        (f && f->is_parallel))
        return false;
    Assigned a = { d, false };
    Iron_Visitor v = { &a, assigned_visit, NULL };
    iron_ast_walk((Iron_Node *)r->way[loop], &v);
    if (a.other || r->way[body]->kind != IRON_NODE_BLOCK || body + 1 >= arrlen(r->way)) return false;
    /* Set beside the way to the send, with nothing that leaves in between. */
    const Iron_Block *in = (const Iron_Block *)r->way[body];
    int from = 0;
    while (from < in->stmt_count && in->stmts[from] != r->way[body + 1]) from++;
    bool leaves = false;
    for (int i = from; i < in->stmt_count && !leaves; i++) {
        const Iron_Node *s = in->stmts[i];
        if (s->kind == IRON_NODE_ASSIGN && decl_of(((const Iron_AssignStmt *)s)->target) == d) return true;
        Iron_Visitor lv = { &leaves, leaves_visit, NULL };
        iron_ast_walk((Iron_Node *)s, &lv);
    }
    for (int i = 0; i < from; i++)
        if (in->stmts[i]->kind == IRON_NODE_ASSIGN && decl_of(((const Iron_AssignStmt *)in->stmts[i])->target) == d) return true;
    return false;
}

/* Of every loop around the send, does one turn alone reach it? */
static bool one_turn(Run *r) {
    for (ptrdiff_t i = 0; i < arrlen(r->way); i++) {
        const Iron_Node *n = r->way[i];
        if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_DEFER) return false;
        if (n->kind != IRON_NODE_FOR && n->kind != IRON_NODE_WHILE) continue;
        bool once = false;
        for (ptrdiff_t k = i + 1; !once && k + 1 < arrlen(r->way); k++) {
            if (r->way[k]->kind != IRON_NODE_IF) continue;
            const Iron_IfStmt *s = (const Iron_IfStmt *)r->way[k];
            const Iron_Node *cond = s->body == r->way[k + 1] ? s->condition : NULL;
            for (int j = 0; j < s->elif_count; j++)
                if (s->elif_bodies[j] == r->way[k + 1]) cond = s->elif_conds[j];
            once = holds_once(r, cond, i, k + 1);
        }
        if (!once) return false;
    }
    return true;
}

/* ── The questions ───────────────────────────────────────────────────────── */

static const Iron_Node *body_of(const Iron_Node *d) {
    if (!d) return NULL;
    if (d->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)d)->body;
    return d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body : NULL;
}

static void run_free(Run *r) {
    for (ptrdiff_t i = 0; i < arrlen(r->lists); i++) arrfree(r->lists[i].items);
    arrfree(r->lists);
    arrfree(r->way);
    arrfree(r->env);
    arrfree(r->sent);
    hmfree(r->on_way);
    hmfree(r->wild);
    hmfree(r->mutated);
    hmfree(r->assumed);
    hmfree(r->objects);
    hmfree(r->places);
}

Iron_SentTurns iron_borrow_sent_turns(const Iron_Node *decl, const Iron_Node *at, const Iron_Node *arg,
                                      const Iron_SentGiven *given,
                                      Iron_SentNewFn is_new, void *ctx, int *steps, Iron_SentGiven *value) {
    Iron_SentTurns out = { 0 };
    const Iron_Node *body = body_of(decl);
    if (value) *value = (Iron_SentGiven){ 0 };
    if (!body || !at || !arg) return out;
    Run r = { .decl = decl, .at = at, .arg = arg, .is_new = is_new, .ctx = ctx, .exact = true,
              .limit = *steps < STEPS_MAX ? *steps : STEPS_MAX };
    scan(&r);
    if (arrlen(r.way)) {
        for (ptrdiff_t g = 0; g < arrlen(given); g++) {
            Val *items = NULL;
            for (ptrdiff_t i = 0; i < arrlen(given[g].objects); i++) {
                int o = given[g].objects[i];
                arrput(items, o < 0 ? (Val){ 0 } : ((Val){ .kind = V_OBJECT, .n = o }));
                if (o > r.made) r.made = o;
            }
            if (given[g].kind == IRON_SENT_LIST) set_slot(&r, given[g].param, new_list(&r, items));
            else if (given[g].kind == IRON_SENT_NUMBER) set_slot(&r, given[g].param, number(given[g].number));
        }
        (void)run(&r, body);
        *steps -= r.steps < *steps ? r.steps : *steps;
        out.same_object = r.same_object;
        out.surely = r.sure;
        out.same_place = r.same_place;
        bool all = r.exact && !r.stop;
        out.once = one_turn(&r) || (all && !r.again);
        out.apart = out.once || (all && !r.meets);
        if (value && r.has_last && !r.stop && r.last.kind == V_INT && !hmlen(r.assumed)) *value = (Iron_SentGiven){ .kind = IRON_SENT_NUMBER, .number = r.last.n };
        if (value && r.has_last && !r.stop && r.last.kind == V_LIST) {
            const Val *items = r.lists[r.last.n].items;
            value->kind = IRON_SENT_LIST;
            for (ptrdiff_t i = 0; i < arrlen(items); i++) arrput(value->objects, items[i].kind == V_OBJECT ? (int)items[i].n : -1);
        }
    }
    run_free(&r);
    return out;
}

bool iron_borrow_sent_fixed(const Iron_Node *decl, const Iron_Node *local) {
    if (!local) return false;
    Run r = { .decl = decl };
    scan(&r);
    bool fixed = !in_set(r.mutated, local);
    run_free(&r);
    return fixed;
}
