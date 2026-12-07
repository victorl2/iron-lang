/* B5: raw memory is confined to vouched functions
 * (docs/plans/2026-12-05-borrow-checker-design.md, "Rules").
 *
 * A verified function may not obtain an unchecked pointer and may not call
 * C directly. Unchecked pointers have one representation, `*unchecked T`
 * (`RawPtr` is the erased form of it), and three producers: `Box.unwrap()`,
 * `RawPtr.of(x)` and `Ptr.cast[T](raw)`. The rule therefore looks at where a
 * raw value enters a function, not at every later use of it:
 *
 *   - a parameter whose type mentions an unchecked pointer;
 *   - a call, a field read or an element read whose value does;
 *   - a direct call to an `extern func`, or one taken as a value;
 *   - failing all of those, any name whose value holds one (a global, a
 *     `match` binding, a loop variable).
 *
 * It reads resolved types only, so it catches an inferred `val p = b.unwrap()`
 * as well as a spelled-out annotation. No flow analysis is involved. */

#include "analyzer/borrow.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"

#include <stdio.h>
#include <string.h>

static bool mentions_unchecked(const Iron_Type *t, int depth) {
    if (!t || depth > 16) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_PTR:
            return t->ptr.is_unchecked || mentions_unchecked(t->ptr.pointee, depth + 1);
        case IRON_TYPE_NULLABLE: return mentions_unchecked(t->nullable.inner, depth + 1);
        case IRON_TYPE_RC:       return mentions_unchecked(t->rc.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:  return mentions_unchecked(t->weak_rc.inner, depth + 1);
        case IRON_TYPE_ARRAY:    return mentions_unchecked(t->array.elem, depth + 1);
        case IRON_TYPE_VIEW:     return mentions_unchecked(t->view.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (mentions_unchecked(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_FUNC:
            for (int i = 0; i < t->func.param_count; i++)
                if (mentions_unchecked(t->func.param_types[i], depth + 1)) return true;
            return mentions_unchecked(t->func.return_type, depth + 1);
        default:
            return false;
    }
}

typedef struct {
    Iron_BorrowFunc *fn;
    Iron_Arena      *arena;
    Iron_DiagList   *diags;
    /* The callee of the extern call being visited: reported with the call,
     * not again as an extern function taken as a value. */
    const Iron_Node *extern_callee;
    int              reported;
    /* The first name whose value holds an unchecked pointer. Reported only
     * when nothing else was: the value then came in some way the cases
     * below do not name (a global, a `match` binding, a loop variable). */
    const Iron_Node *raw_ident;
} RawCtx;

static void report(RawCtx *c, Iron_Span span, const char *what) {
    char msg[320];
    c->reported++;
    snprintf(msg, sizeof(msg), "%s in a function that is borrow-checked", what);
    iron_borrow_violation(c->fn, c->arena, c->diags, IRON_ERR_BORROW_RAW_MEMORY, span, msg,
                          "move this into a function marked `//iron:noborrow`");
}

static const Iron_Symbol *extern_symbol(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    return sym && sym->is_extern ? sym : NULL;
}

static bool raw_visit(Iron_Visitor *v, Iron_Node *node) {
    RawCtx *c = (RawCtx *)v->ctx;
    char what[256];
    switch ((int)node->kind) {
        case IRON_NODE_PARAM: {
            const Iron_Param *p = (const Iron_Param *)node;
            if (mentions_unchecked(p->resolved_type, 0)) {
                snprintf(what, sizeof(what), "parameter `%s` holds an unchecked pointer",
                         p->name ? p->name : "?");
                report(c, node->span, what);
            }
            break;
        }
        case IRON_NODE_CALL: {
            const Iron_CallExpr *call = (const Iron_CallExpr *)node;
            const Iron_Symbol *ext = extern_symbol(call->callee);
            if (ext) {
                c->extern_callee = call->callee;
                snprintf(what, sizeof(what), "direct call to the extern function `%s`", ext->name);
                report(c, node->span, what);
            } else if (mentions_unchecked(call->resolved_type, 0)) {
                report(c, node->span, "this call yields an unchecked pointer");
            }
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)node;
            if (mentions_unchecked(mc->resolved_type, 0)) {
                snprintf(what, sizeof(what), "`%s()` yields an unchecked pointer",
                         mc->method ? mc->method : "?");
                report(c, node->span, what);
            }
            break;
        }
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)node;
            if (mentions_unchecked(fa->resolved_type, 0)) {
                snprintf(what, sizeof(what), "field `%s` holds an unchecked pointer",
                         fa->field ? fa->field : "?");
                report(c, node->span, what);
            }
            break;
        }
        case IRON_NODE_INDEX: {
            const Iron_IndexExpr *ix = (const Iron_IndexExpr *)node;
            if (mentions_unchecked(ix->resolved_type, 0))
                report(c, node->span, "this element holds an unchecked pointer");
            break;
        }
        case IRON_NODE_IDENT: {
            const Iron_Symbol *ext = extern_symbol(node);
            if (ext && node != c->extern_callee) {
                snprintf(what, sizeof(what), "the extern function `%s` is used as a value",
                         ext->name);
                report(c, node->span, what);
            } else if (!ext && !c->raw_ident &&
                       mentions_unchecked(((const Iron_Ident *)node)->resolved_type, 0)) {
                c->raw_ident = node;
            }
            break;
        }
        default:
            break;
    }
    return true;
}

void iron_borrow_rule_raw(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags) {
    if (!fn || !fn->decl || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    RawCtx ctx = { fn, arena, diags, NULL, 0, NULL };
    Iron_Visitor v = { &ctx, raw_visit, NULL };
    /* The walker visits a declaration's parameters and its body. */
    iron_ast_walk((Iron_Node *)fn->decl, &v);

    /* A result type is written once, on the signature. */
    const Iron_Type *ret = NULL;
    if (fn->decl->kind == IRON_NODE_FUNC_DECL)
        ret = ((const Iron_FuncDecl *)fn->decl)->resolved_return_type;
    else if (fn->decl->kind == IRON_NODE_METHOD_DECL)
        ret = ((const Iron_MethodDecl *)fn->decl)->resolved_return_type;
    if (mentions_unchecked(ret, 0))
        report(&ctx, fn->decl->span, "the result holds an unchecked pointer");

    if (ctx.reported == 0 && ctx.raw_ident) {
        char what[256];
        snprintf(what, sizeof(what), "`%s` holds an unchecked pointer",
                 ((const Iron_Ident *)ctx.raw_ident)->name);
        report(&ctx, ctx.raw_ident->span, what);
    }
}
