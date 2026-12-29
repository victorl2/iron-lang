/* B5: raw memory is confined to vouched functions
 * (docs/plans/2026-12-05-borrow-checker-design.md, "Rules").
 *
 * A verified function may not obtain an unchecked pointer and may not call
 * C directly. Unchecked pointers have one representation, `*unchecked T`
 * (including `*unchecked Void`), and three producers: `Box.unwrap()`,
 * `Ptr.of(x)` and `Ptr.cast[T](raw)`. The rule therefore looks at where a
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
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

/* Each query explores a graph of resolved types. Reuse the worklist and
 * visitation table between expressions of the same function. A back edge
 * ends that path without hiding fields still pending on another path. */
typedef struct {
    const Iron_Type *key;
    size_t value;
} TypeVisit;

typedef struct {
    const Iron_Type **pending;
    TypeVisit *visited;
    size_t query;
} TypeSearch;

static bool mentions_unchecked(TypeSearch *s, const Iron_Type *t) {
    s->query++;
    arrsetlen(s->pending, 0);
    arrput(s->pending, t);
    while (arrlen(s->pending)) {
        t = arrpop(s->pending);
        if (!t || hmget(s->visited, t) == s->query) continue;
        hmput(s->visited, t, s->query);
        switch ((int)t->kind) {
            case IRON_TYPE_PTR:
                if (t->ptr.is_unchecked) return true;
                arrput(s->pending, t->ptr.pointee);
                break;
            case IRON_TYPE_NULLABLE: arrput(s->pending, t->nullable.inner); break;
            case IRON_TYPE_RC:       arrput(s->pending, t->rc.inner); break;
            case IRON_TYPE_WEAK_RC:  arrput(s->pending, t->weak_rc.inner); break;
            case IRON_TYPE_ARRAY:    arrput(s->pending, t->array.elem); break;
            case IRON_TYPE_VIEW:     arrput(s->pending, t->view.elem); break;
            case IRON_TYPE_TUPLE:
                for (int i = 0; i < t->tuple.elem_count; i++)
                    arrput(s->pending, t->tuple.elem_types[i]);
                break;
            case IRON_TYPE_OBJECT: {
                const Iron_ObjectDecl *od = t->object.decl;
                arrput(s->pending, t->object.elem);
                arrput(s->pending, t->object.elem2);
                for (int i = 0; od && i < od->field_count; i++) {
                    const Iron_Field *f = (const Iron_Field *)od->fields[i];
                    if (f && f->kind == IRON_NODE_FIELD &&
                        (!(od->hints & IRON_HINT_NOBORROW) || f->is_pub))
                        arrput(s->pending, f->resolved_type ? f->resolved_type : f->field_type_cached);
                }
                break;
            }
            case IRON_TYPE_ENUM: {
                const Iron_EnumDecl *ed = t->enu.decl;
                for (int i = 0; ed && t->enu.variant_payload_types && i < ed->variant_count; i++) {
                    const Iron_EnumVariant *v = (const Iron_EnumVariant *)ed->variants[i];
                    for (int j = 0; v && t->enu.variant_payload_types[i] && j < v->payload_count; j++)
                        arrput(s->pending, t->enu.variant_payload_types[i][j]);
                }
                break;
            }
            case IRON_TYPE_FUNC:
                for (int i = 0; i < t->func.param_count; i++)
                    arrput(s->pending, t->func.param_types[i]);
                arrput(s->pending, t->func.return_type);
                break;
        }
    }
    return false;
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
    TypeSearch types;
} RawCtx;

static void report(RawCtx *c, Iron_Span span, const char *what) {
    char msg[320];
    c->reported++;
    /* What a reflection loop (`for f in fields(T)`) wrote stands at the
     * field of T, which may be in the standard library: say it at the
     * function that is checked. */
    const char *file = c->fn->decl->span.filename;
    if (span.filename && file && strcmp(span.filename, file) != 0) span = c->fn->decl->span;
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
            if (mentions_unchecked(&c->types, p->resolved_type)) {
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
            } else if (mentions_unchecked(&c->types, call->resolved_type)) {
                report(c, node->span, "this call yields an unchecked pointer");
            }
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)node;
            if (mentions_unchecked(&c->types, mc->resolved_type)) {
                snprintf(what, sizeof(what), "`%s()` yields an unchecked pointer",
                         mc->method ? mc->method : "?");
                report(c, node->span, what);
            }
            break;
        }
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)node;
            if (mentions_unchecked(&c->types, fa->resolved_type)) {
                snprintf(what, sizeof(what), "field `%s` holds an unchecked pointer",
                         fa->field ? fa->field : "?");
                report(c, node->span, what);
            }
            break;
        }
        case IRON_NODE_INDEX: {
            const Iron_IndexExpr *ix = (const Iron_IndexExpr *)node;
            if (mentions_unchecked(&c->types, ix->resolved_type))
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
                       mentions_unchecked(&c->types, ((const Iron_Ident *)node)->resolved_type)) {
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
    RawCtx ctx = { fn, arena, diags, NULL, 0, NULL, {0} };
    Iron_Visitor v = { &ctx, raw_visit, NULL };
    /* The walker visits a declaration's parameters and its body. */
    iron_ast_walk((Iron_Node *)fn->decl, &v);

    /* A result type is written once, on the signature. */
    const Iron_Type *ret = NULL;
    if (fn->decl->kind == IRON_NODE_FUNC_DECL)
        ret = ((const Iron_FuncDecl *)fn->decl)->resolved_return_type;
    else if (fn->decl->kind == IRON_NODE_METHOD_DECL)
        ret = ((const Iron_MethodDecl *)fn->decl)->resolved_return_type;
    if (mentions_unchecked(&ctx.types, ret))
        report(&ctx, fn->decl->span, "the result holds an unchecked pointer");

    if (ctx.reported == 0 && ctx.raw_ident) {
        char what[256];
        snprintf(what, sizeof(what), "`%s` holds an unchecked pointer",
                 ((const Iron_Ident *)ctx.raw_ident)->name);
        report(&ctx, ctx.raw_ident->span, what);
    }
    hmfree(ctx.types.visited);
    arrfree(ctx.types.pending);
}
