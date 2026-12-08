/* borrow_callorder.c — when a function calls the functions it is given.
 *
 * A lambda written as an argument runs while the callee does. What it ends
 * (an arena it resets, a value it frees) is gone for the rest of the
 * callee, so the caller has to know two things of a parameter that holds a
 * function: whether the body may call it, and which other parameters the
 * body may still use once it returned. Both are read off the body and kept
 * in the summary (`calls`, `then_uses`).
 *
 * The flow engine evaluates calls after their arguments and executes
 * registered defers at each exit. Nested task and lambda bodies have a
 * separate invocation and do not contribute to this summary. */

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"

#include <string.h>

typedef struct {
    const Iron_Node    *decl;
    Iron_BorrowSummary *s;
    Iron_Node         **params;
    int                 param_count;
    int                 words;   /* of the state: one bit per summary slot */
} Order;

/* The slot a mention of `ident` is a use of, or -1. */
static int slot_of_ident(const Order *x, const Iron_Node *ident) {
    const Iron_Ident *id = (const Iron_Ident *)ident;
    const Iron_Symbol *sym = id->resolved_sym;
    if (!sym || !sym->decl_node) return -1;
    for (int i = 0; i < x->param_count; i++)
        if (sym->decl_node == x->params[i]) return iron_borrow_summary_slot(x->s, x->decl, i);
    if (sym->decl_node == x->decl && id->name && strcmp(id->name, "self") == 0)
        return iron_borrow_summary_self_slot(x->s);
    return -1;
}

/* The state is the set of function parameters that may have been called,
 * over every slot: a callback past the 64th still records the uses of the
 * first 64 that follow it. */
static void order_init(Iron_Flow *f, void *state) {
    const Order *x = iron_flow_ctx(f);
    memset(state, 0, sizeof(uint64_t) * (size_t)x->words);
}

static void order_copy(Iron_Flow *f, void *dst, const void *src) {
    const Order *x = iron_flow_ctx(f);
    memcpy(dst, src, sizeof(uint64_t) * (size_t)x->words);
}

static bool order_join(Iron_Flow *f, void *dst, const void *src) {
    const Order *x = iron_flow_ctx(f);
    uint64_t *d = dst;
    const uint64_t *s = src;
    bool changed = false;
    for (int i = 0; i < x->words; i++) {
        uint64_t next = d[i] | s[i];
        if (next != d[i]) { d[i] = next; changed = true; }
    }
    return changed;
}

static bool any_called(const Order *x, const uint64_t *called) {
    for (int i = 0; i < x->words; i++)
        if (called[i]) return true;
    return false;
}

static void order_event(Iron_Flow *f, void *state, Iron_Node *n) {
    Order *x = iron_flow_ctx(f);
    uint64_t *called = state;
    if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *callee = ((const Iron_CallExpr *)n)->callee;
        int slot = callee && callee->kind == IRON_NODE_IDENT ? slot_of_ident(x, callee) : -1;
        if (slot >= 0 && slot < x->s->param_count) {
            called[slot / 64] |= (uint64_t)1 << (slot % 64);
            if (iron_flow_final(f)) x->s->params[slot].calls = true;
        }
        return;
    }
    if (!iron_flow_final(f) || !any_called(x, called)) return;
    const Iron_Node *use = n->kind == IRON_NODE_ASSIGN ? ((const Iron_AssignStmt *)n)->target : n;
    if (!use || use->kind != IRON_NODE_IDENT) return;
    int slot = slot_of_ident(x, use);
    if (slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS) return;
    uint64_t used = (uint64_t)1 << slot;
    for (int i = 0; i < x->s->param_count; i++)
        if (i != slot && (called[i / 64] >> (i % 64) & 1u)) x->s->params[i].then_uses |= used;
}

void iron_borrow_call_order_infer(const Iron_Node *decl, Iron_BorrowSummary *s) {
    if (!decl || !s || s->declared) return;
    Order x;
    memset(&x, 0, sizeof(x));
    x.decl = decl;
    x.s = s;
    Iron_Node *body;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        x.params = ((const Iron_FuncDecl *)decl)->params;
        x.param_count = ((const Iron_FuncDecl *)decl)->param_count;
        body = ((const Iron_FuncDecl *)decl)->body;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        x.params = ((const Iron_MethodDecl *)decl)->params;
        x.param_count = ((const Iron_MethodDecl *)decl)->param_count;
        body = ((const Iron_MethodDecl *)decl)->body;
    } else {
        return;
    }
    bool any = false;
    for (int i = 0; i < x.param_count && !any; i++) {
        const Iron_Param *p = (const Iron_Param *)x.params[i];
        const Iron_Type *t = (p && p->kind == IRON_NODE_PARAM) ? p->resolved_type : NULL;
        if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        any = t && t->kind == IRON_TYPE_FUNC;
    }
    if (!any || !body || s->param_count <= 0) return;
    x.words = (s->param_count + 63) / 64;
    Iron_FlowClient client = { &x, sizeof(uint64_t) * (size_t)x.words, order_init, order_copy, order_join,
                               NULL, order_event, order_event, NULL, NULL, NULL };
    Iron_Arena scratch = iron_arena_create(32768);
    (void)iron_flow_run(&client, (Iron_Node *)decl, &scratch, NULL);
    iron_arena_free(&scratch);
}
