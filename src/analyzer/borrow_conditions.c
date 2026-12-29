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

/* An expression whose value is the same each time it is evaluated while
 * its bindings are in scope. */
static bool cond_fixed(const Iron_FlowBindings *t, const Iron_Node *e) {
    if (!e) return false;
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT:
        case IRON_NODE_BOOL_LIT:
            return true;
        case IRON_NODE_IDENT: {
            Iron_FlowBinding b = iron_flow_ident_binding(e);
            if (!b.decl || iron_flow_binding_index(t, b) < 0 ||
                !cond_plain_type(((const Iron_ExprNode *)e)->resolved_type)) return false;
            if (b.decl->kind == IRON_NODE_PARAM) return !((const Iron_Param *)b.decl)->is_var;
            if (b.decl->kind == IRON_NODE_VAL_DECL) return !((const Iron_ValDecl *)b.decl)->is_global;
            return b.decl->kind == IRON_NODE_FOR;
        }
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            return (u->op == (Iron_OpKind)IRON_TOK_NOT || u->op == (Iron_OpKind)IRON_TOK_MINUS) &&
                   cond_fixed(t, u->operand);
        }
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            return cond_fixed(t, b->left) && cond_fixed(t, b->right);
        }
        default:
            return false;
    }
}

static bool cond_same(const Iron_Node *a, const Iron_Node *b) {
    if (!a || !b || a->kind != b->kind) return false;
    switch ((int)a->kind) {
        case IRON_NODE_INT_LIT: {
            const char *x = ((const Iron_IntLit *)a)->value, *y = ((const Iron_IntLit *)b)->value;
            return x && y && strcmp(x, y) == 0;
        }
        case IRON_NODE_BOOL_LIT:
            return ((const Iron_BoolLit *)a)->value == ((const Iron_BoolLit *)b)->value;
        case IRON_NODE_IDENT:
            return iron_flow_binding_eq(iron_flow_ident_binding(a), iron_flow_ident_binding(b));
        case IRON_NODE_UNARY:
            return ((const Iron_UnaryExpr *)a)->op == ((const Iron_UnaryExpr *)b)->op &&
                   cond_same(((const Iron_UnaryExpr *)a)->operand, ((const Iron_UnaryExpr *)b)->operand);
        case IRON_NODE_BINARY:
            return ((const Iron_BinaryExpr *)a)->op == ((const Iron_BinaryExpr *)b)->op &&
                   cond_same(((const Iron_BinaryExpr *)a)->left, ((const Iron_BinaryExpr *)b)->left) &&
                   cond_same(((const Iron_BinaryExpr *)a)->right, ((const Iron_BinaryExpr *)b)->right);
        default:
            return false;
    }
}

static int cond_index(const Iron_PathConditions *p, const Iron_Node *e) {
    for (int i = 0; i < p->count; i++)
        if (cond_same(p->cond[i], e)) return i;
    return -1;
}

static bool cond_splits(const Iron_Node *e) {
    if (e->kind == IRON_NODE_UNARY) return ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_TOK_NOT;
    if (e->kind != IRON_NODE_BINARY) return false;
    Iron_OpKind op = ((const Iron_BinaryExpr *)e)->op;
    return op == (Iron_OpKind)IRON_TOK_AND || op == (Iron_OpKind)IRON_TOK_OR;
}

/* The conditions seen while looking for those worth following. */
typedef struct {
    const Iron_FlowBindings *table;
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
    if (!(e->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_TOK_NOT) &&
        e->kind != IRON_NODE_BOOL_LIT && cond_fixed(s->table, e)) {
        int i = 0;
        while (i < s->count && !cond_same(s->seen[i], e)) i++;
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

void iron_path_conditions_plan(Iron_PathConditions *out, Iron_Node *root,
                               const Iron_FlowBindings *table) {
    memset(out, 0, sizeof(*out));
    CondScan s;
    memset(&s, 0, sizeof(s));
    s.table = table;
    Iron_Visitor v = { &s, cond_scan, cond_leave };
    iron_ast_walk(root, &v);
    arrfree(s.repeats);
    for (int i = 0; i < s.count && out->count < IRON_PATH_CONDITIONS_MAX; i++)
        if (s.again[i]) out->cond[out->count++] = s.seen[i];
}

uint32_t iron_path_conditions_decided(const Iron_PathConditions *p, const Iron_Node *e,
                                      bool truth) {
    if (!e || !p->count) return 0;
    int i = cond_index(p, e);
    uint32_t holds = i >= 0 ? UINT32_C(1) << (2 * i + (truth ? 0 : 1)) : 0;
    if (e->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_TOK_NOT)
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
