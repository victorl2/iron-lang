/* The conditions a path of a function keeps (borrow_conditions.h). */
#include "analyzer/borrow_conditions.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <string.h>

/* How many different conditions are looked at to find those that are tested
 * more than once. */
#define CONDITIONS_SEEN 64

static bool inside(const Iron_Node *inner, const Iron_Node *outer) {
    if (!inner || !outer) return false;
    Iron_Span a = inner->span, b = outer->span;
    if (a.line < b.line || (a.line == b.line && a.col < b.col)) return false;
    if (a.end_line > b.end_line || (a.end_line == b.end_line && a.end_col > b.end_col)) return false;
    return true;
}

static bool cond_plain_type(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_ENUM);
}

/* `Side.Buy`: a constant of an enum, without a payload. */
static bool cond_enum_constant(const Iron_Node *e) {
    return e->kind == IRON_NODE_ENUM_CONSTRUCT && ((const Iron_EnumConstruct *)e)->enum_name &&
           ((const Iron_EnumConstruct *)e)->variant_name &&
           ((const Iron_EnumConstruct *)e)->arg_count == 0;
}

/* Whether a binding of this optional type is null cannot change while the
 * binding is in scope and not assigned. A local has storage of its own. A parameter is only
 * lent what the caller holds, unless it is copied: a plain value or a
 * pointer. A `weak` handle and a Box say more by being null than what was
 * stored in them. */
static bool cond_null_fixed(const Iron_Node *decl, const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_NULLABLE || !t->nullable.inner) return false;
    const Iron_Type *inner = t->nullable.inner;
    bool local = decl->kind == IRON_NODE_VAL_DECL || decl->kind == IRON_NODE_VAR_DECL;
    if (cond_plain_type(inner) || inner->kind == IRON_TYPE_PTR) return local || decl->kind == IRON_NODE_PARAM;
    if (inner->kind == IRON_TYPE_WEAK_RC) return false;
    if (inner->kind == IRON_TYPE_OBJECT &&
        (!inner->object.decl || !inner->object.decl->name || strcmp(inner->object.decl->name, "Box") == 0))
        return false;
    return local;
}

/* The names a condition may be made of. */
typedef struct {
    const Iron_FlowBindings *table;
    Iron_Node *root;
    bool       vars;         /* a `var` that only assignments can change, too */
    bool       met_var;      /* a condition was left out because of one */
    bool       looked;       /* `shared` is filled */
    struct { const Iron_Node *key; bool value; } *shared;   /* stb_ds: cond_shared_vars */
    struct { const Iron_Node *key; bool value; } *read;     /* stb_ds: names that are only read or assigned */
    int        closures;     /* open closures and `defer`s */
} CondNames;

static bool cond_own_control(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_DEFER ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}

static void cond_only_read(CondNames *c, const Iron_Node *e) {
    if (e && e->kind == IRON_NODE_IDENT) hmput(c->read, e, true);
}

/* A `var` can change without being assigned: through a pointer to it, by a
 * function or a method it is lent to, in a closure, a task or a `defer`.
 * Every mention that is not the target of an assignment, an operand, a
 * condition or a part of a text counts as one of those. */
static bool cond_shared_visit(Iron_Visitor *v, Iron_Node *n) {
    CondNames *c = v->ctx;
    if (cond_own_control(n)) c->closures++;
    switch ((int)n->kind) {
        case IRON_NODE_ASSIGN:
            cond_only_read(c, ((const Iron_AssignStmt *)n)->target);
            break;
        case IRON_NODE_UNARY:
            if (((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_NOT ||
                ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_MINUS)
                cond_only_read(c, ((const Iron_UnaryExpr *)n)->operand);
            break;
        case IRON_NODE_BINARY:
            cond_only_read(c, ((const Iron_BinaryExpr *)n)->left);
            cond_only_read(c, ((const Iron_BinaryExpr *)n)->right);
            break;
        case IRON_NODE_IF:
            cond_only_read(c, ((const Iron_IfStmt *)n)->condition);
            for (int i = 0; i < ((const Iron_IfStmt *)n)->elif_count; i++)
                cond_only_read(c, ((const Iron_IfStmt *)n)->elif_conds[i]);
            break;
        case IRON_NODE_WHILE:
            cond_only_read(c, ((const Iron_WhileStmt *)n)->condition);
            break;
        case IRON_NODE_INTERP_STRING:
            for (int i = 0; i < ((const Iron_InterpString *)n)->part_count; i++)
                cond_only_read(c, ((const Iron_InterpString *)n)->parts[i]);
            break;
        case IRON_NODE_IDENT: {
            const Iron_Node *decl = iron_flow_ident_binding(n).decl;
            if (decl && decl->kind == IRON_NODE_VAR_DECL &&
                (c->closures > 0 || hmgeti(c->read, (const Iron_Node *)n) < 0))
                hmput(c->shared, decl, true);
            break;
        }
        default:
            break;
    }
    return true;
}

static void cond_shared_leave(Iron_Visitor *v, Iron_Node *n) {
    if (cond_own_control(n)) ((CondNames *)v->ctx)->closures--;
}

/* A local `var` of the function that nothing but an assignment written in
 * its body, outside every closure, can change. */
static bool cond_assigned_only(CondNames *c, const Iron_Node *decl) {
    if (((const Iron_VarDecl *)decl)->is_global) return false;
    if (!c->looked) {
        c->looked = true;
        Iron_Visitor v = { c, cond_shared_visit, cond_shared_leave };
        iron_ast_walk(c->root, &v);
    }
    return hmgeti(c->shared, decl) < 0;
}

/* A local whose value is known to be the same until it is declared again
 * or assigned: a `val`, a parameter that is not `var`, a loop variable, or
 * a `var` that only assignments change. */
static bool cond_fixed_binding(CondNames *c, Iron_FlowBinding b) {
    if (!b.decl || iron_flow_binding_index(c->table, b) < 0) return false;
    if (b.decl->kind == IRON_NODE_VAR_DECL) {
        if (!c->vars) c->met_var = true;
        return c->vars && cond_assigned_only(c, b.decl);
    }
    if (b.decl->kind == IRON_NODE_PARAM) return !((const Iron_Param *)b.decl)->is_var;
    if (b.decl->kind == IRON_NODE_VAL_DECL) return !((const Iron_ValDecl *)b.decl)->is_global;
    return b.decl->kind == IRON_NODE_FOR;
}

static bool cond_op(const Iron_Node *e, Iron_TokenKind op) {
    return (e->kind == IRON_NODE_BINARY && ((const Iron_BinaryExpr *)e)->op == (Iron_OpKind)op) ||
           (e->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)op);
}

/* `x == null`, `null != x`: the operand that is compared, NULL for any
 * other expression. */
static const Iron_Node *cond_null_test(const Iron_Node *e) {
    if (!cond_op(e, IRON_TOK_EQUALS) && !cond_op(e, IRON_TOK_NOT_EQUALS)) return NULL;
    const Iron_Node *l = ((const Iron_BinaryExpr *)e)->left, *r = ((const Iron_BinaryExpr *)e)->right;
    if (!l || !r) return NULL;
    if (r->kind == IRON_NODE_NULL_LIT) return l;
    return l->kind == IRON_NODE_NULL_LIT ? r : NULL;
}

/* An expression whose value is the same each time it is evaluated while
 * its bindings are in scope and not assigned. */
static bool cond_fixed(CondNames *t, const Iron_Node *e) {
    if (!e) return false;
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT:
        case IRON_NODE_BOOL_LIT:
            return true;
        case IRON_NODE_ENUM_CONSTRUCT:
            return cond_enum_constant(e);
        case IRON_NODE_IDENT:
            return cond_plain_type(((const Iron_ExprNode *)e)->resolved_type) &&
                   cond_fixed_binding(t, iron_flow_ident_binding(e));
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            return (cond_op(e, IRON_TOK_NOT) || cond_op(e, IRON_TOK_MINUS)) && cond_fixed(t, u->operand);
        }
        case IRON_NODE_BINARY: {
            const Iron_Node *x = cond_null_test(e);
            if (x) {
                Iron_FlowBinding b = x->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(x)
                                                                : (Iron_FlowBinding){ NULL, NULL };
                return cond_fixed_binding(t, b) &&
                       cond_null_fixed(b.decl, ((const Iron_ExprNode *)x)->resolved_type);
            }
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            return cond_fixed(t, b->left) && cond_fixed(t, b->right);
        }
        default:
            return false;
    }
}

/* What a condition asks, whatever way it is written: `a != b` is not
 * `a == b`, `a > b` is `b < a`, and, between integers, `a >= b` is not
 * `a < b`. Between floats it is not: with a NaN both are false. */
typedef struct {
    const Iron_Node *node;    /* what is left when the `not`s are taken off */
    Iron_TokenKind   op;      /* of a comparison, one of == < <=; IRON_TOK_EOF for the rest */
    const Iron_Node *left, *right;
    bool             negated;
} CondForm;

static bool cond_integer(const Iron_Node *e) {
    return iron_type_is_integer(((const Iron_ExprNode *)e)->resolved_type);
}

static CondForm cond_form(const Iron_Node *e) {
    CondForm f = { e, IRON_TOK_EOF, NULL, NULL, false };
    while (cond_op(f.node, IRON_TOK_NOT) && ((const Iron_UnaryExpr *)f.node)->operand) {
        f.node = ((const Iron_UnaryExpr *)f.node)->operand;
        f.negated = !f.negated;
    }
    if (f.node->kind != IRON_NODE_BINARY) return f;
    const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)f.node;
    if (!b->left || !b->right) return f;
    bool swap = cond_op(f.node, IRON_TOK_GREATER) || cond_op(f.node, IRON_TOK_GREATER_EQ);
    if (cond_op(f.node, IRON_TOK_EQUALS) || cond_op(f.node, IRON_TOK_NOT_EQUALS)) f.op = IRON_TOK_EQUALS;
    else if (cond_op(f.node, IRON_TOK_LESS) || cond_op(f.node, IRON_TOK_GREATER)) f.op = IRON_TOK_LESS;
    else if (cond_op(f.node, IRON_TOK_LESS_EQ) || cond_op(f.node, IRON_TOK_GREATER_EQ)) f.op = IRON_TOK_LESS_EQ;
    else return f;
    f.left = swap ? b->right : b->left;
    f.right = swap ? b->left : b->right;
    if (cond_op(f.node, IRON_TOK_NOT_EQUALS)) f.negated = !f.negated;
    if (f.op == IRON_TOK_LESS_EQ && cond_integer(f.left) && cond_integer(f.right)) {
        const Iron_Node *l = f.left;
        f.op = IRON_TOK_LESS;
        f.left = f.right;
        f.right = l;
        f.negated = !f.negated;
    }
    return f;
}

/* Two fixed expressions: 1 when they have the same value, -1 when one is
 * true exactly where the other is false, 0 when neither is known. */
static int cond_relation(const Iron_Node *a, const Iron_Node *b);

static bool cond_same(const Iron_Node *a, const Iron_Node *b) { return cond_relation(a, b) == 1; }

static int cond_relation(const Iron_Node *a, const Iron_Node *b) {
    if (!a || !b) return 0;
    CondForm x = cond_form(a), y = cond_form(b);
    int same = x.negated == y.negated ? 1 : -1;
    if (x.op != y.op) return 0;
    if (x.op != IRON_TOK_EOF) {
        bool equal = cond_same(x.left, y.left) && cond_same(x.right, y.right);
        if (!equal && x.op == IRON_TOK_EQUALS)
            equal = cond_same(x.left, y.right) && cond_same(x.right, y.left);
        return equal ? same : 0;
    }
    a = x.node;
    b = y.node;
    if (a->kind != b->kind) return 0;
    switch ((int)a->kind) {
        case IRON_NODE_INT_LIT: {
            const char *m = ((const Iron_IntLit *)a)->value, *n = ((const Iron_IntLit *)b)->value;
            return m && n && strcmp(m, n) == 0 ? 1 : 0;
        }
        case IRON_NODE_NULL_LIT:
            return 1;
        case IRON_NODE_BOOL_LIT:
            return ((const Iron_BoolLit *)a)->value == ((const Iron_BoolLit *)b)->value ? same : -same;
        case IRON_NODE_ENUM_CONSTRUCT: {
            const Iron_EnumConstruct *m = (const Iron_EnumConstruct *)a, *n = (const Iron_EnumConstruct *)b;
            return cond_enum_constant(a) && cond_enum_constant(b) &&
                   strcmp(m->enum_name, n->enum_name) == 0 &&
                   strcmp(m->variant_name, n->variant_name) == 0 ? 1 : 0;
        }
        case IRON_NODE_IDENT:
            return iron_flow_binding_eq(iron_flow_ident_binding(a), iron_flow_ident_binding(b)) ? same : 0;
        case IRON_NODE_UNARY:
            return ((const Iron_UnaryExpr *)a)->op == ((const Iron_UnaryExpr *)b)->op &&
                   cond_same(((const Iron_UnaryExpr *)a)->operand, ((const Iron_UnaryExpr *)b)->operand) ? 1 : 0;
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *m = (const Iron_BinaryExpr *)a, *n = (const Iron_BinaryExpr *)b;
            int left = cond_relation(m->left, n->left);
            int right = left ? cond_relation(m->right, n->right) : 0;
            if (m->op == n->op) return left == 1 && right == 1 ? same : 0;
            /* `not (a and b)` is `not a or not b`. */
            bool dual = (cond_op(a, IRON_TOK_AND) && cond_op(b, IRON_TOK_OR)) ||
                        (cond_op(a, IRON_TOK_OR) && cond_op(b, IRON_TOK_AND));
            return dual && left == -1 && right == -1 ? -same : 0;
        }
        default:
            return 0;
    }
}

/* The literal that `e` being true is, -1 when it is no condition followed. */
static int cond_literal(const Iron_PathConditions *p, const Iron_Node *e) {
    for (int i = 0; i < p->count; i++) {
        int r = cond_relation(p->cond[i], e);
        if (r) return 2 * i + (r < 0 ? 1 : 0);
    }
    return -1;
}

static bool cond_splits(const Iron_Node *e) {
    return cond_op(e, IRON_TOK_NOT) || (e->kind == IRON_NODE_BINARY &&
           (cond_op(e, IRON_TOK_AND) || cond_op(e, IRON_TOK_OR)));
}

/* The conditions seen while looking for those worth following. */
typedef struct {
    CondNames        *names;
    const Iron_Node  *seen[CONDITIONS_SEEN];
    bool              again[CONDITIONS_SEEN];
    int               count;
    const Iron_Node **repeats;   /* stb_ds: the open loops and lambdas */
} CondScan;

typedef struct { const Iron_Node *repeat; bool found; } CondInside;

static bool cond_inside_visit(Iron_Visitor *v, Iron_Node *n) {
    CondInside *in = v->ctx;
    if (n->kind == IRON_NODE_IDENT && inside(iron_flow_ident_binding(n).decl, in->repeat))
        in->found = true;
    return !in->found;
}

/* The condition is tested again, with the same value, by another turn of a
 * loop it is in (or another call of the lambda): one it depends on nothing
 * of. */
static bool cond_repeats(const CondScan *s, const Iron_Node *e) {
    for (ptrdiff_t i = arrlen(s->repeats) - 1; i >= 0; i--) {
        CondInside in = { s->repeats[i], false };
        Iron_Visitor v = { &in, cond_inside_visit, NULL };
        iron_ast_walk((Iron_Node *)e, &v);
        if (!in.found) return true;
    }
    return false;
}

/* The conditions of one `if`: the whole of it, and what `not`, `and` and
 * `or` are made of. One that is tested once selects no path a second time
 * and is not followed. */
static void cond_register(CondScan *s, const Iron_Node *e) {
    if (!e) return;
    if (!cond_op(e, IRON_TOK_NOT) &&
        e->kind != IRON_NODE_BOOL_LIT && cond_fixed(s->names, e)) {
        int i = 0;
        while (i < s->count && !cond_relation(s->seen[i], e)) i++;
        if (i < s->count) {
            s->again[i] = true;
        } else if (i < CONDITIONS_SEEN) {
            s->seen[i] = e;
            s->again[i] = cond_repeats(s, e);
            s->count++;
        }
    }
    if (!cond_splits(e)) return;
    if (e->kind == IRON_NODE_UNARY) {
        cond_register(s, ((const Iron_UnaryExpr *)e)->operand);
    } else {
        cond_register(s, ((const Iron_BinaryExpr *)e)->left);
        cond_register(s, ((const Iron_BinaryExpr *)e)->right);
    }
}

static bool cond_repeated_body(const Iron_Node *n) {
    return n->kind == IRON_NODE_WHILE || n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_LAMBDA;
}

static bool cond_scan(Iron_Visitor *v, Iron_Node *n) {
    CondScan *s = v->ctx;
    if (cond_repeated_body(n)) arrput(s->repeats, n);
    if (n->kind == IRON_NODE_IF) {
        const Iron_IfStmt *is = (const Iron_IfStmt *)n;
        cond_register(s, is->condition);
        for (int i = 0; i < is->elif_count; i++) cond_register(s, is->elif_conds[i]);
    }
    return true;
}

static void cond_leave(Iron_Visitor *v, Iron_Node *n) {
    CondScan *s = v->ctx;
    if (cond_repeated_body(n)) (void)arrpop(s->repeats);
}

/* Adds the conditions worth following that are not there yet. */
static void cond_choose(Iron_PathConditions *out, CondNames *names) {
    CondScan s;
    memset(&s, 0, sizeof(s));
    s.names = names;
    Iron_Visitor v = { &s, cond_scan, cond_leave };
    iron_ast_walk(names->root, &v);
    arrfree(s.repeats);
    for (int i = 0; i < s.count && out->count < IRON_PATH_CONDITIONS_MAX; i++)
        if (s.again[i] && cond_literal(out, s.seen[i]) < 0) out->cond[out->count++] = s.seen[i];
}

void iron_path_conditions_plan(Iron_PathConditions *out, Iron_Node *root,
                               const Iron_FlowBindings *table) {
    memset(out, 0, sizeof(*out));
    CondNames names;
    memset(&names, 0, sizeof(names));
    names.table = table;
    names.root = root;
    cond_choose(out, &names);
    out->unassigned = out->count;
    /* The conditions over a `var` take the room that is left. */
    if (names.met_var && out->count < IRON_PATH_CONDITIONS_MAX) {
        names.vars = true;
        cond_choose(out, &names);
    }
    hmfree(names.shared);
    hmfree(names.read);
}

uint32_t iron_path_conditions_decided(const Iron_PathConditions *p, const Iron_Node *e,
                                      bool truth) {
    if (!e || !p->count) return 0;
    int lit = cond_literal(p, e);
    uint32_t holds = lit >= 0 ? UINT32_C(1) << (truth ? lit : lit ^ 1) : 0;
    if (cond_op(e, IRON_TOK_NOT))
        return holds | iron_path_conditions_decided(p, ((const Iron_UnaryExpr *)e)->operand, !truth);
    if (e->kind == IRON_NODE_BINARY) {
        const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
        /* Both sides of a true `and`, and of a false `or`. */
        if ((b->op == (Iron_OpKind)IRON_TOK_AND && truth) || (b->op == (Iron_OpKind)IRON_TOK_OR && !truth))
            return holds | iron_path_conditions_decided(p, b->left, truth) |
                   iron_path_conditions_decided(p, b->right, truth);
    }
    return holds;
}

typedef struct { Iron_FlowBinding binding; bool found; } CondMention;

static bool cond_mention_visit(Iron_Visitor *v, Iron_Node *n) {
    CondMention *m = v->ctx;
    if (n->kind == IRON_NODE_IDENT && iron_flow_binding_eq(iron_flow_ident_binding(n), m->binding))
        m->found = true;
    return !m->found;
}

uint32_t iron_path_conditions_declared(const Iron_PathConditions *p, Iron_FlowBinding binding) {
    uint32_t gone = 0;
    if (!binding.decl) return 0;
    for (int i = 0; i < p->count; i++) {
        CondMention m = { binding, false };
        Iron_Visitor v = { &m, cond_mention_visit, NULL };
        iron_ast_walk((Iron_Node *)p->cond[i], &v);
        if (m.found) gone |= UINT32_C(3) << (2 * i);
    }
    return gone;
}

/* ── Facts of a path ─────────────────────────────────────────────────────── */

/* One word of the literals known on this path, then one set per literal:
 * the facts that exist only where it holds. Of a state in which the literal
 * is known that is true of every fact, so nothing has to be written for one
 * until the paths join. */
static uint64_t *only_where(uint64_t *facts, int words, int lit) {
    return facts + 1 + (size_t)lit * (size_t)words;
}

size_t iron_path_facts_words(const Iron_PathConditions *p, int words) {
    return p->count ? 1 + 2 * (size_t)p->count * (size_t)words : 0;
}

void iron_path_facts_made(const Iron_PathConditions *p, uint64_t *facts, int words, int idx) {
    uint64_t bit = UINT64_C(1) << (idx % 64);
    for (int lit = 0; lit < 2 * p->count; lit++) {
        uint64_t *word = only_where(facts, words, lit) + idx / 64;
        if ((facts[0] >> lit) & 1) *word |= bit;
        else *word &= ~bit;
    }
}

void iron_path_facts_hold(const Iron_PathConditions *p, uint64_t *facts, int words,
                          uint32_t holds, uint64_t *some, uint64_t *all) {
    for (int lit = 0; holds && lit < 2 * p->count; lit++) {
        if (!((holds >> lit) & 1)) continue;
        uint64_t *opposite = only_where(facts, words, lit ^ 1);
        for (int i = 0; i < words; i++) {
            some[i] &= ~opposite[i];
            if (all) all[i] &= ~opposite[i];
            opposite[i] = 0;
        }
        facts[0] |= UINT64_C(1) << lit;
    }
}

void iron_path_facts_declared(const Iron_PathConditions *p, uint64_t *facts, int words,
                              Iron_FlowBinding binding) {
    uint32_t gone = iron_path_conditions_declared(p, binding);
    if (!gone) return;
    facts[0] &= ~(uint64_t)gone;
    for (int lit = 0; lit < 2 * p->count; lit++)
        if ((gone >> lit) & 1)
            memset(only_where(facts, words, lit), 0, sizeof(uint64_t) * (size_t)words);
}

bool iron_path_facts_join(const Iron_PathConditions *p, uint64_t *dst, const uint64_t *src,
                          int words, const uint64_t *d_some, const uint64_t *d_all,
                          const uint64_t *s_some, const uint64_t *s_all) {
    if (!p->count) return false;
    bool changed = false;
    uint64_t d_known = dst[0], s_known = src[0];
    for (int lit = 0; lit < 2 * p->count; lit++) {
        uint64_t *d = only_where(dst, words, lit);
        const uint64_t *s = only_where((uint64_t *)src, words, lit);
        uint64_t dk = (d_known >> lit) & 1 ? UINT64_MAX : 0;
        uint64_t sk = (s_known >> lit) & 1 ? UINT64_MAX : 0;
        for (int i = 0; i < words; i++) {
            uint64_t da = d_all ? d_all[i] : 0, sa = s_all ? s_all[i] : 0;
            uint64_t in_dst = d_some[i] | da, in_src = s_some[i] | sa;
            uint64_t joined = d_some[i] | s_some[i] | (da & sa);
            /* The literal holds wherever each side that has the fact has it. */
            uint64_t next = (d[i] | dk | ~in_dst) & (s[i] | sk | ~in_src) & joined;
            if (next != d[i]) { d[i] = next; changed = true; }
        }
    }
    if (d_known & ~s_known) { dst[0] = d_known & s_known; changed = true; }
    return changed;
}
