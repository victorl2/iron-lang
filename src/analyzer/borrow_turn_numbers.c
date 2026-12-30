/* borrow_turn_numbers.c: loops that only calculate with numbers, run at once
 * (#3901).
 *
 * `main` may calculate for a long time before it comes to a parallel `for`,
 * and what it sets then can be up to the result. borrow_turn_run.c looks at a
 * few thousand nodes of it. A loop that does nothing else than to calculate
 * with numbers in locals is read once into a short list of operations (Op)
 * and run from that.
 *
 * Read are `for` over a range, `while`, `if`, `break`, `continue`, variables
 * with a number, those of globals too, their assignment, and calls of
 * functions that are made of the same and return a number. What is no whole
 * number or `Bool` (a `Float`, a string, a field, an element) is not known,
 * and what is calculated from it is neither. What such a value is made of is
 * run all the same, for what it writes: `"{bump()}"`. When a condition asks
 * one, or the loop is longer than what may be looked at, nothing that it
 * writes is known after it (IRON_NUMBERS_LOST), as long as it surely ends.
 * Anything else, a write of a field above all, and the loop is not read. */
#include "analyzer/borrow_turn_numbers.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { NESTED_MAX = 64, CALLS_MAX = 32 };

/* ── Numbers ─────────────────────────────────────────────────────────────── */

static bool is_int(const Iron_Type *t) { return t && (t->kind == IRON_TYPE_INT || t->kind == IRON_TYPE_INT64); }

/* Is `n` a number of the type? One that is not is left unknown. */
bool iron_turn_fits(const Iron_Type *t, long long n) {
    if (!t) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_INT: case IRON_TYPE_INT64:   return true;
        case IRON_TYPE_INT8:   return n >= INT8_MIN && n <= INT8_MAX;
        case IRON_TYPE_INT16:  return n >= INT16_MIN && n <= INT16_MAX;
        case IRON_TYPE_INT32:  return n >= INT32_MIN && n <= INT32_MAX;
        case IRON_TYPE_UINT8:  return n >= 0 && n <= UINT8_MAX;
        case IRON_TYPE_UINT16: return n >= 0 && n <= UINT16_MAX;
        case IRON_TYPE_UINT32: return n >= 0 && n <= UINT32_MAX;
        case IRON_TYPE_UINT: case IRON_TYPE_UINT64: return n >= 0;
        default: return false;
    }
}

/* A number as it is written, in the base ten. */
bool iron_turn_literal(const char *s, long long *n) {
    char *end = NULL;
    if (!s || !*s || (s[0] == '0' && s[1])) return false;
    errno = 0;
    *n = strtoll(s, &end, 10);
    return end && !*end && errno == 0;
}

/* `x op y` in the type; false for what is not calculated here. Only 64 bits
 * are known to wrap. */
bool iron_turn_calculated(int op, long long x, long long y, const Iron_Type *type, long long *n) {
    unsigned long long a = (unsigned long long)x, b = (unsigned long long)y, v;
    long long exact;
    if (!is_int(type) && ((op == IRON_TOK_PLUS && __builtin_add_overflow(x, y, &exact)) ||
                          (op == IRON_TOK_MINUS && __builtin_sub_overflow(x, y, &exact)) ||
                          (op == IRON_TOK_STAR && __builtin_mul_overflow(x, y, &exact))))
        return false;
    switch (op) {
        case IRON_TOK_PLUS:  v = a + b; break;
        case IRON_TOK_MINUS: v = a - b; break;
        case IRON_TOK_STAR:  v = a * b; break;
        case IRON_TOK_AMP:   v = a & b; break;
        case IRON_TOK_PIPE:  v = a | b; break;
        case IRON_TOK_CARET: v = a ^ b; break;
        case IRON_TOK_SLASH: case IRON_TOK_PERCENT:
            if (y == 0 || y == -1) return false;
            v = (unsigned long long)(op == IRON_TOK_SLASH ? x / y : x % y);
            break;
        case IRON_TOK_SHR:
            if (y < 0 || y > 62 || x < 0) return false;
            v = a >> b;
            break;
        case IRON_TOK_SHL:
            if (y < 0 || y > 62 || x < 0 || x > (LLONG_MAX >> y)) return false;
            v = a << b;
            break;
        default: return false;
    }
    *n = (long long)v;
    return iron_turn_fits(type, *n);
}

int iron_turn_plain_operator(int op) {
    switch (op) {
        case IRON_TOK_PLUS_ASSIGN:  return IRON_TOK_PLUS;
        case IRON_TOK_MINUS_ASSIGN: return IRON_TOK_MINUS;
        case IRON_TOK_STAR_ASSIGN:  return IRON_TOK_STAR;
        case IRON_TOK_SLASH_ASSIGN: return IRON_TOK_SLASH;
        case IRON_TOK_AMP_ASSIGN:   return IRON_TOK_AMP;
        case IRON_TOK_PIPE_ASSIGN:  return IRON_TOK_PIPE;
        case IRON_TOK_CARET_ASSIGN: return IRON_TOK_CARET;
        case IRON_TOK_SHL_ASSIGN:   return IRON_TOK_SHL;
        case IRON_TOK_SHR_ASSIGN:   return IRON_TOK_SHR;
        default: return IRON_TOK_EOF;
    }
}

/* ── Operations ──────────────────────────────────────────────────────────── */

typedef enum {
    OP_CONST,      /* n */
    OP_UNKNOWN,    /* b: the first of what is calculated for it, and may do something (Op.next) */
    OP_LOCAL,      /* a: the slot in the frame of the function */
    OP_OUTER,      /* a: of Iron_TurnNumbers.outer */
    OP_BINARY,     /* a, b, n: the operator */
    OP_MINUS, OP_NOT, OP_TILDE, OP_CAST,   /* a */
    OP_AND, OP_OR,           /* a, b */
    OP_LEAST, OP_MOST,       /* a, b */
    OP_CALL,       /* a: the function, b: the first argument (Op.next) */
    OP_SET,        /* a: the slot, b */
    OP_SET_OUTER,  /* the same */
    OP_DO,         /* a: its value is not used */
    OP_IF,         /* a, b, c: the first statement of each way */
    OP_WHILE,      /* a, b */
    OP_FOR,        /* a: the slot of the variable, b: from, c: to, n: the body */
    OP_BREAK, OP_CONTINUE,
    OP_RETURN      /* a */
} OpKind;

/* An operation that is not there is -1. */
typedef struct { OpKind kind; int a, b, c, next; long long n; const Iron_Type *type; } Op;

typedef struct { const Iron_Node *decl; const char *name; } Local;
typedef struct { const Iron_Node *decl; int body, slots, params; bool read; } Function;
typedef struct { long long n; bool known; } Number;

struct Iron_TurnNumbers {
    const Iron_BorrowSummaries *table;
    Op              *ops;         /* stb_ds, and the rest */
    Function        *functions;   /* the first one is the loop itself */
    Iron_TurnNumber *outer;
    int              loop;        /* OP_FOR or OP_WHILE */
    bool             endless;     /* it has a `while`, or a function that calls itself */
    /* While it is read. */
    Local           *locals;      /* of the function that is read */
    int              function;
    /* While it runs. */
    Number          *slots;
    long long       *left;
    bool             lost, stops; /* a condition is not known; it stops the program, or may */
    int              calls;
    Number           result;
};

/* ── Reading ─────────────────────────────────────────────────────────────── */

static const Iron_Type *type_of(const Iron_Node *e) {
    return e && e->kind >= IRON_NODE_INT_LIT && e->kind <= IRON_NODE_AWAIT ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
}

/* (One that may be null is asked for that, which is not calculated.) */
static bool is_scalar(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING);
}

static int add(Iron_TurnNumbers *t, Op op) {
    op.next = -1;
    arrput(t->ops, op);
    return (int)arrlen(t->ops) - 1;
}

static int op_of(Iron_TurnNumbers *t, OpKind kind, int a, int b, const Iron_Type *type) {
    return add(t, (Op){ .kind = kind, .a = a, .b = b, .c = -1, .type = type });
}

static int local_of(const Iron_TurnNumbers *t, const Iron_Symbol *sym) {
    for (ptrdiff_t i = arrlen(t->locals) - 1; i >= 0; i--)
        if (t->locals[i].decl == sym->decl_node && strcmp(t->locals[i].name, sym->name) == 0) return (int)i;
    return -1;
}

static int new_local(Iron_TurnNumbers *t, const Iron_Node *decl, const char *name) {
    arrput(t->locals, ((Local){ decl, name }));
    if (arrlen(t->locals) > t->functions[t->function].slots) t->functions[t->function].slots = (int)arrlen(t->locals);
    return (int)arrlen(t->locals) - 1;
}

static int outer_of(Iron_TurnNumbers *t, const Iron_Symbol *sym, const Iron_Type *type, bool writes) {
    ptrdiff_t at = 0;
    while (at < arrlen(t->outer) && !(t->outer[at].sym->decl_node == sym->decl_node && strcmp(t->outer[at].sym->name, sym->name) == 0)) at++;
    if (at == arrlen(t->outer)) arrput(t->outer, ((Iron_TurnNumber){ .sym = sym, .truth = type && type->kind == IRON_TYPE_BOOL }));
    t->outer[at].written |= writes;
    return (int)at;
}

static const Iron_Symbol *name_of(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && sym->decl_node && sym->name && sym->sym_kind != IRON_SYM_TYPE && sym->sym_kind != IRON_SYM_FUNCTION ? sym : NULL;
}

static int expression(Iron_TurnNumbers *t, const Iron_Node *e, int depth);
static int statements(Iron_TurnNumbers *t, const Iron_Node *body, int depth);
static bool statement(Iron_TurnNumbers *t, const Iron_Node *s, int *op, int depth);

/* Operations that are run one after the other. An operation may be named once
 * only, so each is one of its own. */
typedef struct { int first, last; } Parts;
#define NO_PARTS ((Parts){ -1, -1 })

static void part(Iron_TurnNumbers *t, Parts *p, int op) {
    if (p->last >= 0) t->ops[p->last].next = op;
    else p->first = op;
    p->last = op;
}

/* `a.b[k].c`, from a name: read, and nothing else but what `k` does. */
static bool only_read(Iron_TurnNumbers *t, const Iron_Node *e, Parts *parts, int depth) {
    if (!e || depth > NESTED_MAX) return false;
    if (e->kind == IRON_NODE_IDENT) return name_of(e) != NULL;
    if (e->kind == IRON_NODE_FIELD_ACCESS) return only_read(t, ((const Iron_FieldAccess *)e)->object, parts, depth + 1);
    if (e->kind != IRON_NODE_INDEX || !only_read(t, ((const Iron_IndexExpr *)e)->object, parts, depth + 1)) return false;
    int at = expression(t, ((const Iron_IndexExpr *)e)->index, depth + 1);
    if (at >= 0) part(t, parts, at);
    return at >= 0;
}

/* The number of the function; -1 when it does something else. */
static int function_of(Iron_TurnNumbers *t, const Iron_Node *decl, int depth) {
    if (!decl || decl->kind != IRON_NODE_FUNC_DECL || iron_borrow_decl_is_foreign(decl)) return -1;
    for (ptrdiff_t i = 1; i < arrlen(t->functions); i++)
        if (t->functions[i].decl == decl) {
            t->endless |= !t->functions[i].read;   /* it calls itself */
            return (int)i;
        }
    const Iron_FuncDecl *f = (const Iron_FuncDecl *)decl;
    if (!f->body || depth > NESTED_MAX) return -1;
    int at = (int)arrlen(t->functions), around = t->function;
    arrput(t->functions, ((Function){ .decl = decl, .body = -1, .params = f->param_count }));
    Local *locals = t->locals;
    t->locals = NULL;
    t->function = at;
    bool reads = true;
    for (int i = 0; i < f->param_count && reads; i++) {
        const Iron_Param *p = (const Iron_Param *)f->params[i];
        reads = p && p->kind == IRON_NODE_PARAM && p->name && !p->is_var && is_scalar(p->resolved_type);
        if (reads) (void)new_local(t, f->params[i], p->name);
    }
    int body = reads ? statements(t, f->body, depth + 1) : -2;
    arrfree(t->locals);
    t->locals = locals;
    t->function = around;
    t->functions[at].body = body;
    t->functions[at].read = true;
    return body == -2 ? -1 : at;
}

static int call(Iron_TurnNumbers *t, const Iron_Node *e, int depth) {
    const Iron_CallExpr *c = (const Iron_CallExpr *)e;
    if (c->desugared) return -1;
    if (c->is_primitive_cast) {
        int of = c->arg_count == 1 && is_scalar(type_of(c->args[0])) ? expression(t, c->args[0], depth + 1) : -1;
        return of < 0 ? -1 : op_of(t, OP_CAST, of, -1, type_of(e));
    }
    int args[2] = { -1, -1 };
    Parts given = NO_PARTS;
    for (int i = 0; i < c->arg_count; i++) {
        int a = is_scalar(type_of(c->args[i])) ? expression(t, c->args[i], depth + 1) : -1;
        if (a < 0) return -1;
        if (i < 2) args[i] = a;
        part(t, &given, a);
    }
    const Iron_Ident *id = c->callee && c->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)c->callee : NULL;
    if (!id || !id->name || !id->resolved_sym) return -1;
    if (!id->resolved_sym->decl_node) {   /* a function of the language */
        if (strcmp(id->name, "print") == 0 || strcmp(id->name, "println") == 0) return op_of(t, OP_UNKNOWN, -1, given.first, NULL);
        bool least = strcmp(id->name, "min") == 0, most = strcmp(id->name, "max") == 0;
        return (least || most) && c->arg_count == 2 ? op_of(t, least ? OP_LEAST : OP_MOST, args[0], args[1], type_of(e)) : -1;
    }
    const Iron_Node *decl = iron_borrow_call_target(t->table, e);
    int fn = function_of(t, decl ? decl : iron_borrow_bound_callee(e), depth + 1);
    return fn < 0 || t->functions[fn].params != c->arg_count ? -1 : op_of(t, OP_CALL, fn, given.first, type_of(e));
}

/* The operation; -1 when it is none of these. */
static int expression(Iron_TurnNumbers *t, const Iron_Node *e, int depth) {
    if (!e || depth > NESTED_MAX) return -1;
    const Iron_Type *type = type_of(e);
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: {
            long long n;
            if (!iron_turn_literal(((const Iron_IntLit *)e)->value, &n) || !iron_turn_fits(type, n)) return op_of(t, OP_UNKNOWN, -1, -1, NULL);
            return add(t, (Op){ .kind = OP_CONST, .n = n });
        }
        case IRON_NODE_BOOL_LIT: return add(t, (Op){ .kind = OP_CONST, .n = ((const Iron_BoolLit *)e)->value });
        case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT: return op_of(t, OP_UNKNOWN, -1, -1, NULL);
        case IRON_NODE_INTERP_STRING: {
            const Iron_InterpString *s = (const Iron_InterpString *)e;
            Parts parts = NO_PARTS;
            for (int i = 0; i < s->part_count; i++) {
                int of = is_scalar(type_of(s->parts[i])) ? expression(t, s->parts[i], depth + 1) : -1;
                if (of < 0) return -1;
                part(t, &parts, of);
            }
            return op_of(t, OP_UNKNOWN, -1, parts.first, NULL);
        }
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = name_of(e);
            if (!sym || !is_scalar(type)) return -1;
            int at = local_of(t, sym);
            return at >= 0 ? op_of(t, OP_LOCAL, at, -1, NULL) : op_of(t, OP_OUTER, outer_of(t, sym, type, false), -1, NULL);
        }
        case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX: {
            Parts parts = NO_PARTS;
            return is_scalar(type) && only_read(t, e, &parts, depth) ? op_of(t, OP_UNKNOWN, -1, parts.first, NULL) : -1;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *m = (const Iron_MethodCallExpr *)e;
            Parts parts = NO_PARTS;
            return m->method && strcmp(m->method, "len") == 0 && m->arg_count == 0 && only_read(t, m->object, &parts, depth) &&
                           iron_builtin_receiver_use(type_of(m->object), "len") != IRON_RECEIVER_UNKNOWN
                       ? op_of(t, OP_UNKNOWN, -1, parts.first, NULL) : -1;
        }
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            OpKind kind = u->op == (Iron_OpKind)IRON_TOK_MINUS ? OP_MINUS : u->op == (Iron_OpKind)IRON_TOK_NOT ? OP_NOT
                        : u->op == (Iron_OpKind)IRON_TOK_TILDE ? OP_TILDE : OP_UNKNOWN;
            int of = kind == OP_UNKNOWN || !is_scalar(type) ? -1 : expression(t, u->operand, depth + 1);
            return of < 0 ? -1 : op_of(t, kind, of, -1, type);
        }
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            if (!is_scalar(type_of(b->left)) || !is_scalar(type_of(b->right))) return -1;
            int left = expression(t, b->left, depth + 1), right = left < 0 ? -1 : expression(t, b->right, depth + 1);
            if (right < 0) return -1;
            if (b->op == (Iron_OpKind)IRON_TOK_AND || b->op == (Iron_OpKind)IRON_TOK_OR)
                return op_of(t, b->op == (Iron_OpKind)IRON_TOK_AND ? OP_AND : OP_OR, left, right, type);
            return add(t, (Op){ .kind = OP_BINARY, .a = left, .b = right, .c = -1, .n = (long long)b->op, .type = type });
        }
        case IRON_NODE_CALL: return call(t, e, depth);
        default: return -1;
    }
}

/* The variable is given the value. */
static int set(Iron_TurnNumbers *t, const Iron_Node *target, int value) {
    const Iron_Symbol *sym = name_of(target);
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!sym || !is_scalar(type_of(target)) || d->kind != IRON_NODE_VAR_DECL) return -1;
    int at = local_of(t, sym);
    return at >= 0 ? op_of(t, OP_SET, at, value, NULL) : op_of(t, OP_SET_OUTER, outer_of(t, sym, type_of(target), true), value, NULL);
}

static bool range_of(Iron_TurnNumbers *t, const Iron_ForStmt *f, int *from, int *to, int depth) {
    const Iron_CallExpr *c = f->iterable && f->iterable->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)f->iterable : NULL;
    const Iron_Ident *id = c && c->callee && c->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)c->callee : NULL;
    if (!id || !id->name || strcmp(id->name, "range") != 0 || !id->resolved_sym || id->resolved_sym->decl_node || c->arg_count < 1 || c->arg_count > 2 ||
        f->is_comptime || f->is_parallel || !f->var_name || f->var_name2)
        return false;
    *from = c->arg_count == 2 ? expression(t, c->args[0], depth + 1) : add(t, (Op){ .kind = OP_CONST, .n = 0 });
    *to = *from < 0 ? -1 : expression(t, c->args[c->arg_count - 1], depth + 1);
    return *to >= 0;
}

/* Reads the statement; false when it is none of these. `op`: -1 when there
 * is nothing to do. */
static bool statement(Iron_TurnNumbers *t, const Iron_Node *s, int *op, int depth) {
    *op = -1;
    if (!s) return true;
    if (depth > NESTED_MAX) return false;
    switch ((int)s->kind) {
        case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: {
            const Iron_ValDecl *val = s->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)s : NULL;
            const Iron_VarDecl *var = val ? NULL : (const Iron_VarDecl *)s;
            const Iron_Node *init = val ? val->init : var->init;
            const char *name = val ? val->name : var->name;
            const Iron_Type *type = val ? val->declared_type : var->declared_type;
            if ((val && val->binding_count) || !name || !init || !is_scalar(type_of(init)) || (type && !is_scalar(type))) return false;
            int value = expression(t, init, depth + 1);
            if (value < 0) return false;
            *op = op_of(t, OP_SET, new_local(t, s, name), value, NULL);
            return true;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *a = (const Iron_AssignStmt *)s;
            int value = is_scalar(type_of(a->value)) ? expression(t, a->value, depth + 1) : -1;
            if (value < 0) return false;
            if (a->op != (Iron_OpKind)IRON_TOK_ASSIGN) {
                int by = iron_turn_plain_operator(a->op), old = expression(t, a->target, depth + 1);
                if (old < 0) return false;
                value = by == IRON_TOK_EOF ? op_of(t, OP_UNKNOWN, -1, value, NULL)
                                           : add(t, (Op){ .kind = OP_BINARY, .a = old, .b = value, .c = -1, .n = by, .type = type_of(a->target) });
            }
            *op = set(t, a->target, value);
            return *op >= 0;
        }
        case IRON_NODE_IF: {
            const Iron_IfStmt *f = (const Iron_IfStmt *)s;
            if (f->is_comptime) return false;
            int cond = expression(t, f->condition, depth + 1), then = cond < 0 ? -2 : statements(t, f->body, depth + 1);
            if (then == -2) return false;
            *op = op_of(t, OP_IF, cond, then, NULL);
            int last = *op;
            for (int i = 0; i < f->elif_count; i++) {
                cond = expression(t, f->elif_conds[i], depth + 1);
                then = cond < 0 ? -2 : statements(t, f->elif_bodies[i], depth + 1);
                if (then == -2) return false;
                int next = op_of(t, OP_IF, cond, then, NULL);
                t->ops[last].c = next;
                last = next;
            }
            int other = statements(t, f->else_body, depth + 1);
            t->ops[last].c = other;
            return other != -2;
        }
        case IRON_NODE_WHILE: {
            const Iron_WhileStmt *w = (const Iron_WhileStmt *)s;
            int cond = expression(t, w->condition, depth + 1), body = cond < 0 ? -2 : statements(t, w->body, depth + 1);
            if (body == -2) return false;
            t->endless = true;
            *op = op_of(t, OP_WHILE, cond, body, NULL);
            return true;
        }
        case IRON_NODE_FOR: {
            const Iron_ForStmt *f = (const Iron_ForStmt *)s;
            int from, to;
            if (!range_of(t, f, &from, &to, depth)) return false;
            int slot = new_local(t, s, f->var_name), body = statements(t, f->body, depth + 1);
            if (body == -2) return false;
            *op = add(t, (Op){ .kind = OP_FOR, .a = slot, .b = from, .c = to, .n = body });
            return true;
        }
        case IRON_NODE_BLOCK: {
            /* (its statements in the place of one) */
            int first = statements(t, s, depth + 1);
            if (first == -2) return false;
            *op = add(t, (Op){ .kind = OP_IF, .a = add(t, (Op){ .kind = OP_CONST, .n = 1 }), .b = first, .c = -1 });
            return true;
        }
        case IRON_NODE_BREAK:    *op = op_of(t, OP_BREAK, -1, -1, NULL); return true;
        case IRON_NODE_CONTINUE: *op = op_of(t, OP_CONTINUE, -1, -1, NULL); return true;
        case IRON_NODE_RETURN: {
            const Iron_Node *value = ((const Iron_ReturnStmt *)s)->value;
            if (!t->function || (value && !is_scalar(type_of(value)))) return false;   /* (of the function that has the loop) */
            int of = value ? expression(t, value, depth + 1) : op_of(t, OP_UNKNOWN, -1, -1, NULL);
            if (of < 0) return false;
            *op = op_of(t, OP_RETURN, of, -1, NULL);
            return true;
        }
        default: {
            int of = s->kind == IRON_NODE_CALL ? expression(t, s, depth + 1) : -1;
            if (of < 0) return false;
            *op = op_of(t, OP_DO, of, -1, NULL);
            return true;
        }
    }
}

/* The first statement of the block, -1 when it has none, -2 when one is not
 * read. */
static int statements(Iron_TurnNumbers *t, const Iron_Node *body, int depth) {
    const Iron_Block *b = body && body->kind == IRON_NODE_BLOCK ? (const Iron_Block *)body : NULL;
    int first = -1, last = -1;
    for (int i = 0; i < (b ? b->stmt_count : body ? 1 : 0); i++) {
        int op;
        if (!statement(t, b ? b->stmts[i] : body, &op, depth)) return -2;
        if (op < 0) continue;
        if (last >= 0) t->ops[last].next = op;
        else first = op;
        last = op;
    }
    return first;
}

Iron_TurnNumbers *iron_turn_numbers(const Iron_BorrowSummaries *table, const Iron_Node *loop) {
    if (!loop || (loop->kind != IRON_NODE_FOR && loop->kind != IRON_NODE_WHILE)) return NULL;
    Iron_TurnNumbers *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->table = table;
    arrput(t->functions, ((Function){ .decl = loop, .body = -1 }));
    if (statement(t, loop, &t->loop, 0) && t->loop >= 0) return t;
    iron_turn_numbers_free(t);
    return NULL;
}

void iron_turn_numbers_free(Iron_TurnNumbers *t) {
    if (!t) return;
    arrfree(t->ops);
    arrfree(t->functions);
    arrfree(t->outer);
    arrfree(t->locals);
    arrfree(t->slots);
    free(t);
}

Iron_TurnNumber *iron_turn_numbers_names(Iron_TurnNumbers *t, int *count) {
    *count = (int)arrlen(t->outer);
    return t->outer;
}

/* ── Running ─────────────────────────────────────────────────────────────── */

typedef enum { ON, BROKE, CONTINUED, RETURNED } Way;

static const Number NOTHING = { 0, false };

static bool over(Iron_TurnNumbers *t) {
    if (--*t->left < 0) t->lost = true;
    return t->lost || t->stops;
}

static Number known(long long n) { return (Number){ n, true }; }

static Way run(Iron_TurnNumbers *t, int op, int frame);

static Number value(Iron_TurnNumbers *t, int at, int frame) {
    const Op op = t->ops[at];
    if (over(t)) return NOTHING;
    switch (op.kind) {
        case OP_CONST: return known(op.n);
        case OP_LOCAL: return t->slots[frame + op.a];
        case OP_OUTER: return (Number){ t->outer[op.a].n, t->outer[op.a].known };
        case OP_AND: case OP_OR: {
            Number a = value(t, op.a, frame);
            if (!a.known) t->lost = true;   /* (what comes after it may stop the program) */
            if (over(t) || (a.n != 0) == (op.kind == OP_OR)) return a;
            return value(t, op.b, frame);
        }
        case OP_BINARY: {
            Number a = value(t, op.a, frame), b = value(t, op.b, frame);
            if ((op.n == IRON_TOK_SLASH || op.n == IRON_TOK_PERCENT) && b.known && b.n == 0) t->stops = true;
            if (!a.known || !b.known) return NOTHING;
            switch ((int)op.n) {
                case IRON_TOK_EQUALS:     return known(a.n == b.n);
                case IRON_TOK_NOT_EQUALS: return known(a.n != b.n);
                case IRON_TOK_LESS:       return known(a.n < b.n);
                case IRON_TOK_LESS_EQ:    return known(a.n <= b.n);
                case IRON_TOK_GREATER:    return known(a.n > b.n);
                case IRON_TOK_GREATER_EQ: return known(a.n >= b.n);
                default: break;
            }
            long long n;
            return iron_turn_calculated((int)op.n, a.n, b.n, op.type, &n) ? known(n) : NOTHING;
        }
        case OP_MINUS: {
            Number a = value(t, op.a, frame);
            return a.known && a.n > LLONG_MIN && iron_turn_fits(op.type, -a.n) ? known(-a.n) : NOTHING;
        }
        case OP_NOT: {
            Number a = value(t, op.a, frame);
            return a.known ? known(!a.n) : NOTHING;
        }
        case OP_TILDE: {
            Number a = value(t, op.a, frame);
            return a.known && is_int(op.type) ? known(~a.n) : NOTHING;
        }
        case OP_CAST: {
            Number a = value(t, op.a, frame);
            return a.known && iron_turn_fits(op.type, a.n) ? a : NOTHING;
        }
        case OP_LEAST: case OP_MOST: {
            Number a = value(t, op.a, frame), b = value(t, op.b, frame);
            if (!a.known || !b.known) return NOTHING;
            return (a.n < b.n) == (op.kind == OP_LEAST) ? a : b;
        }
        case OP_CALL: {
            const Function f = t->functions[op.a];
            int first = (int)arrlen(t->slots), slot = first;
            if (t->calls >= CALLS_MAX) {
                t->lost = t->endless = true;   /* (it may not come back) */
                return NOTHING;
            }
            for (int i = 0; i < f.slots; i++) arrput(t->slots, NOTHING);
            for (int a = op.b; a >= 0; a = t->ops[a].next) {
                Number in = value(t, a, frame);
                t->slots[slot++] = in;
            }
            t->calls++;
            t->result = NOTHING;
            (void)run(t, f.body, first);
            t->calls--;
            arrsetlen(t->slots, first);
            Number result = t->result;
            t->result = NOTHING;
            return result;
        }
        case OP_UNKNOWN:
            for (int a = op.b; a >= 0; a = t->ops[a].next) (void)value(t, a, frame);
            return NOTHING;
        case OP_SET: case OP_SET_OUTER: case OP_DO: case OP_IF: case OP_WHILE: case OP_FOR: case OP_BREAK: case OP_CONTINUE: case OP_RETURN:
            return NOTHING;
    }
    return NOTHING;
}

/* A condition that is not known: neither is what is done then. */
static bool holds(Iron_TurnNumbers *t, int op, int frame) {
    Number v = value(t, op, frame);
    if (!v.known) t->lost = true;
    return v.n != 0;
}

/* The rounds from `from` on. */
static Way rounds(Iron_TurnNumbers *t, const Op op, long long from, long long to, int frame) {
    for (long long k = from; k < to && !over(t); k++) {
        t->slots[frame + op.a] = known(k);
        Way way = run(t, (int)op.n, frame);
        if (way == BROKE) break;
        if (way == RETURNED) return way;
    }
    return ON;
}

/* Runs the statements from `at` on. */
static Way run(Iron_TurnNumbers *t, int at, int frame) {
    for (; at >= 0; at = t->ops[at].next) {
        const Op op = t->ops[at];
        if (over(t)) return ON;
        Way way = ON;
        switch (op.kind) {
            case OP_SET: {
                Number v = value(t, op.b, frame);
                t->slots[frame + op.a] = v;
                break;
            }
            case OP_SET_OUTER: {
                Number v = value(t, op.b, frame);
                t->outer[op.a].n = v.n;
                t->outer[op.a].known = v.known;
                break;
            }
            case OP_IF: {
                bool yes = holds(t, op.a, frame);
                if (over(t)) return ON;
                way = run(t, yes ? op.b : op.c, frame);
                break;
            }
            case OP_WHILE:
                while (holds(t, op.a, frame) && !over(t)) {
                    way = run(t, op.b, frame);
                    if (way == BROKE || way == RETURNED) break;
                }
                if (way != RETURNED) way = ON;
                break;
            case OP_FOR: {
                Number from = value(t, op.b, frame), to = value(t, op.c, frame);
                if (!from.known || !to.known) t->lost = true;
                if (over(t)) return ON;
                way = rounds(t, op, from.n, to.n, frame);
                break;
            }
            case OP_BREAK:    return BROKE;
            case OP_CONTINUE: return CONTINUED;
            case OP_RETURN:
                t->result = value(t, op.a, frame);
                return RETURNED;
            case OP_DO: (void)value(t, op.a, frame); break;
            case OP_CONST: case OP_UNKNOWN: case OP_LOCAL: case OP_OUTER: case OP_BINARY: case OP_MINUS: case OP_NOT: case OP_TILDE: case OP_CAST:
            case OP_AND: case OP_OR: case OP_LEAST: case OP_MOST: case OP_CALL:
                break;
        }
        if (way != ON) return way;
    }
    return ON;
}

Iron_NumbersEnd iron_turn_numbers_run(Iron_TurnNumbers *t, long long from, long long to, long long *left) {
    t->left = left;
    t->lost = t->stops = false;
    t->calls = 0;
    t->result = NOTHING;
    arrsetlen(t->slots, 0);
    for (int i = 0; i < t->functions[0].slots; i++) arrput(t->slots, NOTHING);
    const Op op = t->ops[t->loop];
    if (op.kind == OP_FOR) (void)rounds(t, op, from, to, 0);
    else (void)run(t, t->loop, 0);
    if (t->stops) return IRON_NUMBERS_NO;
    if (t->lost) return t->endless ? IRON_NUMBERS_NO : IRON_NUMBERS_LOST;
    return IRON_NUMBERS_DONE;
}
