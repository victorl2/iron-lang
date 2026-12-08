/* An element read needs a nonempty list. Only track a private local whose
 * header cannot be written through another name. A fact is the take/clear
 * that emptied it. At a join every incoming state must have a fact. */
#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    const Iron_Node *key;   /* var declaration */
    bool local;
    bool captured;
} ListSlot;

typedef struct {
    Iron_Node *key;         /* element access, possibly reached at several defer exits */
    const Iron_MethodCallExpr *origin;
    const char *name;
} Read;

typedef struct { Iron_Node *key; int value; } NodeSet;

typedef struct {
    ListSlot *slots;
    Read *reads;
    NodeSet *unguarded_lengths;
    NodeSet *changing_indices;
    NodeSet *exposures;
    Iron_Node **parents;
    Iron_Node **nested;
    Iron_Node *root;
    int closure_depth;
} Empty;

static bool nested_body(const Iron_Node *n) {
    return n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}

static bool empties(const Iron_MethodCallExpr *m) {
    return m->arg_count == 0 && m->method &&
           (strcmp(m->method, "take") == 0 || strcmp(m->method, "clear") == 0);
}

static bool candidates(Iron_Visitor *v, Iron_Node *n) {
    Empty *c = v->ctx;
    if (n != c->root && nested_body(n)) {
        arrput(c->nested, n);
        return false;
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return true;
    Iron_MethodCallExpr *m = (Iron_MethodCallExpr *)n;
    if (!empties(m) || !m->object || m->object->kind != IRON_NODE_IDENT) return true;
    Iron_Type *t = ((Iron_Ident *)m->object)->resolved_type;
    Iron_FlowBinding b = iron_flow_ident_binding(m->object);
    if (b.decl && b.decl->kind == IRON_NODE_VAR_DECL && t && t->kind == IRON_TYPE_ARRAY &&
        t->array.size < 0 && !t->array.is_bounded && hmgeti(c->slots, b.decl) < 0) {
        ListSlot slot = { .key = b.decl };
        hmputs(c->slots, slot);
    }
    return true;
}

static bool reads_element(const Iron_MethodCallExpr *m) {
    return m->method && (strcmp(m->method, "get") == 0 || strcmp(m->method, "get_unchecked") == 0 ||
                         strcmp(m->method, "pop") == 0 || strcmp(m->method, "remove") == 0);
}

/* len(xs) and xs.len() read the same list. */
static Iron_Node *length_receiver(Iron_Node *n) {
    if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *m = (Iron_MethodCallExpr *)n;
        if (m->method && !strcmp(m->method, "len") && !m->arg_count) return m->object;
    } else if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *call = (Iron_CallExpr *)n;
        Iron_Node *id = call->callee;
        if (call->arg_count == 1 && id && id->kind == IRON_NODE_IDENT &&
            !strcmp(((Iron_Ident *)id)->name, "len") && !iron_flow_ident_binding(id).decl)
            return call->args[0];
    }
    return NULL;
}

/* A length used to compute this position, or only printed, cannot guard
 * the next read. An emptying inside the position expression may happen
 * after evaluation of the receiver, so it cannot prove this read started
 * empty. */
static void inspect_operand(Empty *c, Iron_Node *expr) {
    Iron_Node *length = length_receiver(expr);
    Iron_MethodCallExpr *m = expr->kind == IRON_NODE_METHOD_CALL ? (Iron_MethodCallExpr *)expr : NULL;
    if (!length && !(m && empties(m))) return;
    Iron_FlowBinding b = iron_flow_ident_binding(length ? length : m->object);
    if (!b.decl || hmgeti(c->slots, b.decl) < 0) return;
    for (ptrdiff_t k = arrlen(c->parents); k-- > 0;) {
        Iron_Node *n = c->parents[k];
        Iron_Node *object = NULL;
        if (n->kind == IRON_NODE_INDEX) object = ((Iron_IndexExpr *)n)->object;
        if (n->kind == IRON_NODE_METHOD_CALL && reads_element((Iron_MethodCallExpr *)n))
            object = ((Iron_MethodCallExpr *)n)->object;
        if (iron_flow_binding_eq(b, iron_flow_ident_binding(object))) {
            if (length) hmput(c->unguarded_lengths, expr, 1);
            else hmput(c->changing_indices, n, 1);
        }
        if (n->kind == IRON_NODE_CALL && length) {
            Iron_Node *id = ((Iron_CallExpr *)n)->callee;
            if (id && id->kind == IRON_NODE_IDENT && !iron_flow_ident_binding(id).decl &&
                (!strcmp(((Iron_Ident *)id)->name, "println") || !strcmp(((Iron_Ident *)id)->name, "print")))
                hmput(c->unguarded_lengths, expr, 1);
        }
        if (length) {
            /* Only arithmetic and formatting may intervene. A short-circuit
             * operand can guard another read inside the same print or index. */
            if (n->kind == IRON_NODE_BINARY) {
                Iron_OpKind op = ((Iron_BinaryExpr *)n)->op;
                if (op == IRON_TOK_AND || op == IRON_TOK_OR) break;
            } else if (n->kind != IRON_NODE_INTERP_STRING && n->kind != IRON_NODE_UNARY) break;
        }
        if (n->kind == IRON_NODE_BLOCK || nested_body(n)) break;
    }
}

/* Passing the list itself can expose the header (including implicit address
 * arguments and var writeback). A closure may retain it even across a later
 * clear. Only direct operations on the local qualify. */
static bool private_uses(Iron_Visitor *v, Iron_Node *n) {
    Empty *c = v->ctx;
    Iron_Node *parent = arrlen(c->parents) ? arrlast(c->parents) : NULL;
    if (n != c->root && nested_body(n)) c->closure_depth++;
    if (n->kind == IRON_NODE_VAR_DECL && !c->closure_depth) {
        ptrdiff_t i = hmgeti(c->slots, n);
        if (i >= 0) c->slots[i].local = true;
    }
    if (n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CALL) inspect_operand(c, n);
    if (n->kind == IRON_NODE_IDENT) {
        Iron_FlowBinding b = iron_flow_ident_binding(n);
        ptrdiff_t i = hmgeti(c->slots, b.decl);
        if (i >= 0) {
            bool direct = parent &&
                ((length_receiver(parent) == n) ||
                 (parent->kind == IRON_NODE_METHOD_CALL && ((Iron_MethodCallExpr *)parent)->object == n) ||
                 (parent->kind == IRON_NODE_INDEX && ((Iron_IndexExpr *)parent)->object == n) ||
                 (parent->kind == IRON_NODE_ASSIGN && ((Iron_AssignStmt *)parent)->target == n));
            if (c->closure_depth) c->slots[i].captured = true;
            if (!direct || ((Iron_Ident *)n)->is_auto_address_target)
                hmput(c->exposures, n, 1);
        }
    }
    arrput(c->parents, n);
    return true;
}

static void leave(Iron_Visitor *v, Iron_Node *n) {
    Empty *c = v->ctx;
    (void)arrpop(c->parents);
    if (n != c->root && nested_body(n)) c->closure_depth--;
}

typedef struct {
    const Iron_MethodCallExpr *origin;
    bool exposed;  /* an alias may survive a later clear or take */
} ListState;

static void initial(Iron_Flow *f, void *s) {
    Empty *c = iron_flow_ctx(f);
    memset(s, 0, (size_t)hmlen(c->slots) * sizeof(ListState));
}

static void copy(Iron_Flow *f, void *dst, const void *src) {
    Empty *c = iron_flow_ctx(f);
    memcpy(dst, src, (size_t)hmlen(c->slots) * sizeof(ListState));
}

static bool join(Iron_Flow *f, void *dst, const void *src) {
    Empty *c = iron_flow_ctx(f);
    ListState *out = dst;
    const ListState *in = src;
    bool changed = false;
    for (ptrdiff_t i = 0; i < hmlen(c->slots); i++) {
        if (out[i].origin && !in[i].origin) {
            out[i].origin = NULL;
            changed = true;
        }
        if (!out[i].exposed && in[i].exposed) {
            out[i].exposed = true;
            changed = true;
        }
    }
    return changed;
}

static void declare(Iron_Flow *f, void *s, Iron_FlowBinding b, const Iron_Node *init) {
    (void)init;
    Empty *c = iron_flow_ctx(f);
    ptrdiff_t i = hmgeti(c->slots, b.decl);
    if (i >= 0) ((ListState *)s)[i] = (ListState){0};
}

static void assign(Iron_Flow *f, void *s, Iron_Node *n) {
    if (n->kind != IRON_NODE_ASSIGN) return;
    Empty *c = iron_flow_ctx(f);
    Iron_Node *target = ((Iron_AssignStmt *)n)->target;
    Iron_FlowBinding b = iron_flow_ident_binding(target);
    ptrdiff_t i = hmgeti(c->slots, b.decl);
    if (i >= 0) ((ListState *)s)[i].origin = NULL;
}

static void expression(Iron_Flow *f, void *s, Iron_Node *n) {
    Iron_MethodCallExpr *m = n->kind == IRON_NODE_METHOD_CALL ? (Iron_MethodCallExpr *)n : NULL;
    Iron_Node *receiver = n->kind == IRON_NODE_IDENT ? n : m ? m->object :
                          n->kind == IRON_NODE_INDEX ? ((Iron_IndexExpr *)n)->object : length_receiver(n);
    Iron_FlowBinding b = iron_flow_ident_binding(receiver);
    if (!b.decl) return;
    Empty *c = iron_flow_ctx(f);
    ptrdiff_t i = hmgeti(c->slots, b.decl);
    if (i < 0 || !c->slots[i].local || c->slots[i].captured) return;
    ListState *slot = &((ListState *)s)[i];
    if (n->kind == IRON_NODE_IDENT) {
        if (hmgeti(c->exposures, n) >= 0) *slot = (ListState){ .exposed = true };
        return;
    }
    if (m && empties(m)) {
        if (!slot->exposed) slot->origin = m;
        return;
    }
    if (n->kind == IRON_NODE_CALL || (m && !reads_element(m))) {
        if (hmgeti(c->unguarded_lengths, n) >= 0) return;
        if (m && m->method && (!strcmp(m->method, "reverse") || !strcmp(m->method, "sort"))) return;
        /* A push, insert or unknown method may grow the list. Observations
         * such as len() can also guard a subsequent access. */
        slot->origin = NULL;
        return;
    }
    if (!iron_flow_final(f) || hmgeti(c->changing_indices, n) >= 0) return;
    ptrdiff_t r = hmgeti(c->reads, n);
    if (r < 0) {
        Read read = {n, slot->origin, b.name};
        hmputs(c->reads, read);
    } else if (!slot->origin) {
        c->reads[r].origin = NULL;
    }
}

static void check_body(Iron_BorrowFunc *fn, Iron_Node *root, Iron_Arena *arena,
                       Iron_DiagList *diags, const _Atomic bool *cancel) {
    Empty c = { .root = root };
    Iron_Visitor scan = { &c, candidates, NULL };
    iron_ast_walk(root, &scan);
    if (hmlen(c.slots)) {
        Iron_Visitor uses = { &c, private_uses, leave };
        iron_ast_walk(root, &uses);
        Iron_FlowClient client = {
            .ctx = &c, .state_size = (size_t)hmlen(c.slots) * sizeof(ListState),
            .init = initial, .copy = copy, .join = join, .declare = declare,
            .expr = expression, .stmt = assign
        };
        if (iron_flow_run(&client, root, arena, cancel)) {
            for (ptrdiff_t i = 0; i < hmlen(c.reads); i++) {
                Read *r = &c.reads[i];
                if (!r->origin) continue;
                char msg[320], label[96];
                snprintf(msg, sizeof(msg), "cannot read an element of empty list '%s'", r->name);
                snprintf(label, sizeof(label), "%s() emptied the list here", r->origin->method);
                iron_borrow_violation_labeled(fn, arena, diags, IRON_WARN_BORROW_EMPTY_LIST,
                    r->key->span, msg, NULL, r->origin->span, label,
                    strcmp(r->origin->method, "take") == 0
                    ? "read from the list returned by take(), or add an element before reading this list"
                    : "add an element before reading the cleared list");
            }
        }
    }
    hmfree(c.slots);
    hmfree(c.reads);
    hmfree(c.unguarded_lengths);
    hmfree(c.changing_indices);
    hmfree(c.exposures);
    arrfree(c.parents);
    for (ptrdiff_t i = 0; i < arrlen(c.nested); i++)
        check_body(fn, c.nested[i], arena, diags, cancel);
    arrfree(c.nested);
}

void iron_borrow_rule_empty(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                            const _Atomic bool *cancel) {
    check_body(fn, (Iron_Node *)fn->decl, arena, diags, cancel);
}
