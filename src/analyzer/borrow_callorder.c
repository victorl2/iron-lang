/* borrow_callorder.c — when a function calls the functions it is given.
 *
 * A lambda written as an argument runs while the callee does. What it ends
 * (an arena it resets, a value it frees) is gone for the rest of the
 * callee, so the caller has to know two things of a parameter that holds a
 * function: whether the body may call it, and which other parameters the
 * body may still use once it returned. Both are read off the body and kept
 * in the summary (`calls`, `then_uses`).
 *
 * `then_uses` errs towards "not used": only a mention that comes after the
 * call in a block that contains it, or anywhere in a loop that contains
 * it, counts, and the search stops at a `return`, `break` or `continue`.
 * What a deferred statement or the rest of the calling expression uses is
 * not counted, and neither is a call made from a nested closure. */

#include "analyzer/borrow.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"

#include <string.h>

typedef struct {
    const Iron_Node    *decl;
    Iron_BorrowSummary *s;
    Iron_Node         **params;
    int                 param_count;
    const Iron_Node   **stack;    /* stb_ds: the nodes above the one visited */
    int                 nested;   /* closures entered */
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

typedef struct { const Order *x; uint64_t mask; } Uses;

static bool uses_visit(Iron_Visitor *v, Iron_Node *n) {
    Uses *u = (Uses *)v->ctx;
    if (n->kind != IRON_NODE_IDENT) return true;
    int slot = slot_of_ident(u->x, n);
    if (slot >= 0 && slot < IRON_BORROW_SUMMARY_MAX_SLOTS) u->mask |= (uint64_t)1 << slot;
    return true;
}

static uint64_t uses_in(const Order *x, const Iron_Node *n) {
    Uses u = { x, 0 };
    Iron_Visitor v = { &u, uses_visit, NULL };
    if (n) iron_ast_walk((Iron_Node *)n, &v);
    return u.mask;
}

/* What may be used after `call` returned, from where it stands. */
static uint64_t uses_after(const Order *x, const Iron_Node *call) {
    uint64_t mask = 0;
    const Iron_Node *child = call;
    for (int i = (int)arrlen(x->stack) - 1; i >= 0; i--) {
        const Iron_Node *up = x->stack[i];
        if (up->kind == IRON_NODE_WHILE || up->kind == IRON_NODE_FOR) {
            mask |= uses_in(x, up);     /* the next iteration */
        } else if (up->kind == IRON_NODE_BLOCK) {
            const Iron_Block *b = (const Iron_Block *)up;
            int at = 0;
            while (at < b->stmt_count && b->stmts[at] != child) at++;
            for (int k = at + 1; k < b->stmt_count; k++) {
                const Iron_Node *st = b->stmts[k];
                if (!st) continue;
                mask |= uses_in(x, st);
                if (st->kind == IRON_NODE_RETURN || st->kind == IRON_NODE_BREAK ||
                    st->kind == IRON_NODE_CONTINUE)
                    return mask;
            }
        }
        child = up;
    }
    return mask;
}

static bool order_visit(Iron_Visitor *v, Iron_Node *n) {
    Order *x = (Order *)v->ctx;
    if (n->kind == IRON_NODE_CALL && x->nested == 0) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        const Iron_Symbol *sym = (ce->callee && ce->callee->kind == IRON_NODE_IDENT)
                                     ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
        for (int i = 0; sym && sym->decl_node && i < x->param_count; i++) {
            if (sym->decl_node != x->params[i]) continue;
            int slot = iron_borrow_summary_slot(x->s, x->decl, i);
            if (slot < 0 || slot >= x->s->param_count) break;
            Iron_BorrowParamSummary *p = &x->s->params[slot];
            p->calls = true;
            uint64_t used = uses_after(x, n);
            if (slot < IRON_BORROW_SUMMARY_MAX_SLOTS) used &= ~((uint64_t)1 << slot);
            p->then_uses |= used;
            break;
        }
    }
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->nested++;
    arrput(x->stack, (const Iron_Node *)n);
    return true;
}

static void order_leave(Iron_Visitor *v, Iron_Node *n) {
    Order *x = (Order *)v->ctx;
    if (arrlen(x->stack) > 0) (void)arrpop(x->stack);
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->nested--;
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
    if (!any || !body) return;
    Iron_Visitor v = { &x, order_visit, order_leave };
    iron_ast_walk(body, &v);
    arrfree(x.stack);
}
