/* view_check.c: the borrow rules of View[T], ViewMut[T] and Bytes (manual
 * 2.15). See view_check.h.
 *
 * E0369, a view escapes:
 *   - a view type inside another type (a field, a global, a list or Map
 *     element, a nullable, a tuple, an rc or pointer target, the payload
 *     of an enum), wherever it is written: declarations, parameters,
 *     results, literals;
 *   - a function returning a view without exactly one view, String or list
 *     parameter, or returning a view not derived from that parameter. A
 *     lambda is a function here (#2640), in a body or in the initializer
 *     of a global.
 *   (Closures and spawns capturing a view are reported by capture.c.)
 *
 * E0370, the source of a live view:
 *   - is not borrowable: a temporary (a call result, a list literal) or a
 *     list or String reached through an rc, heap or pointer handle;
 *   - is resized (push, pop, insert, remove, clear, take, spare), reassigned,
 *     passed to a `var` parameter or changed by a mutating method, while a
 *     view of it is live. A view is live from its creation to its last use
 *     in execution order, including later iterations and deferred uses. */

#include "analyzer/view_check.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/intrinsics.h"
#include "analyzer/method_index.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    Iron_Program  *program;
    Iron_Arena    *arena;
    Iron_DiagList *diags;
    const _Atomic bool *cancel;
    Iron_MethodIndex *methods;   /* built on first use */
    const Iron_ViewLive *live;   /* set: iron_view_live(), nothing is reported */
} ViewCtx;

static void report(ViewCtx *ctx, int code, Iron_Span span, const char *msg, const char *help) {
    if (ctx->live) return;
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR, code, span,
                   iron_arena_strdup(ctx->arena, msg, strlen(msg)), help);
}

static Iron_Type *expr_type(Iron_Node *n) {
    if (!n) return NULL;
    switch ((int)n->kind) {
        case IRON_NODE_PARAM: return ((Iron_Param *)n)->resolved_type;
        case IRON_NODE_FIELD: return ((Iron_Field *)n)->resolved_type;
        case IRON_NODE_VAL_DECL: return ((Iron_ValDecl *)n)->declared_type;
        case IRON_NODE_VAR_DECL: return ((Iron_VarDecl *)n)->declared_type;
        case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT:
        case IRON_NODE_INTERP_STRING: case IRON_NODE_BOOL_LIT: case IRON_NODE_NULL_LIT:
        case IRON_NODE_IDENT: case IRON_NODE_BINARY: case IRON_NODE_UNARY:
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX: case IRON_NODE_SLICE: case IRON_NODE_LAMBDA:
        case IRON_NODE_HEAP: case IRON_NODE_RC: case IRON_NODE_COMPTIME:
        case IRON_NODE_IS: case IRON_NODE_CONSTRUCT: case IRON_NODE_ARRAY_LIT:
        case IRON_NODE_AWAIT: case IRON_NODE_ENUM_CONSTRUCT:
            return ((Iron_ExprNode *)n)->resolved_type;
        default:
            return NULL;
    }
}

static bool is_view(const Iron_Type *t) { return t && t->kind == IRON_TYPE_VIEW; }

/* A view anywhere inside t, below the top level (t itself may be a view). */
static bool nested_view(const Iron_Type *t, int depth) {
    if (!t || depth > 24) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_VIEW:     return depth > 0 || nested_view(t->view.elem, depth + 1);
        case IRON_TYPE_NULLABLE: return nested_view(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:    return nested_view(t->array.elem, depth + 1);
        case IRON_TYPE_RC:       return nested_view(t->rc.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:  return nested_view(t->weak_rc.inner, depth + 1);
        case IRON_TYPE_PTR:      return nested_view(t->ptr.pointee, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (nested_view(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT:
            return nested_view(t->object.elem, depth + 1) || nested_view(t->object.elem2, depth + 1);
        case IRON_TYPE_ENUM:
            for (int i = 0; i < t->enu.type_arg_count; i++)
                if (nested_view(t->enu.type_args[i], depth + 1)) return true;
            return false;
        default:
            return false;
    }
}

static void check_type_pos(ViewCtx *ctx, const Iron_Type *t, Iron_Span span, const char *where) {
    if (!nested_view(t, 0)) return;
    char msg[320];
    snprintf(msg, sizeof(msg), "a view cannot be stored in %s ('%s')", where,
             iron_type_to_string(t, ctx->arena));
    report(ctx, IRON_ERR_VIEW_ESCAPE, span, msg,
           "a view only borrows its source for the block it lives in: keep the source "
           "(a list or String) and the start and end positions instead");
}

/* ── Roots ─────────────────────────────────────────────────────────────── */

typedef enum { ROOT_NONE, ROOT_SYM, ROOT_STATIC, ROOT_TEMP, ROOT_HANDLE } RootKind;
static bool is_view_producer(int id) {
    switch (id) {
        case IRON_INTR_STRING_BYTES: case IRON_INTR_LIST_VIEW: case IRON_INTR_LIST_VIEW_MUT:
        case IRON_INTR_LIST_SPARE: case IRON_INTR_VIEW_SLICE: case IRON_INTR_VIEW_AS_READ:
        case IRON_INTR_SB_SPARE: case IRON_INTR_SB_BYTES:
            return true;
        default:
            return false;
    }
}

/* The binding a place (a variable, a field or element path) lives in. */
static RootKind place_root(Iron_Node *e) {
    if (!e) return ROOT_NONE;
    switch ((int)e->kind) {
        case IRON_NODE_IDENT:
            return ROOT_SYM;
        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *fa = (Iron_FieldAccess *)e;
            Iron_Type *ot = expr_type(fa->object);
            if (ot && (ot->kind == IRON_TYPE_RC || ot->kind == IRON_TYPE_PTR ||
                       ot->kind == IRON_TYPE_WEAK_RC)) {
                return ROOT_HANDLE;
            }
            return place_root(fa->object);
        }
        case IRON_NODE_INDEX:
            return place_root(((Iron_IndexExpr *)e)->object);
        case IRON_NODE_STRING_LIT:
            return ROOT_STATIC;
        default:
            return ROOT_TEMP;
    }
}

/* The source a view-typed expression borrows. */
static Iron_Node *view_source(Iron_Node *e) {
    if (!e) return NULL;
    Iron_Node **args;
    int count;
    if (e->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)e;
        if (is_view_producer(mc->intrinsic) || mc->intrinsic == IRON_INTR_VIEW_BLOCKS)
            return mc->object;
        args = mc->args;
        count = mc->arg_count;
    } else if (e->kind == IRON_NODE_CALL) {
        Iron_CallExpr *ce = (Iron_CallExpr *)e;
        args = ce->args;
        count = ce->arg_count;
    } else {
        return NULL;
    }
    /* A view result borrows the one view, list or String argument. */
    Iron_Node *source = NULL;
    for (int i = 0; i < count; i++) {
        Iron_Type *t = expr_type(args[i]);
        if (t && (is_view(t) || t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_ARRAY)) {
            if (source) return NULL;
            source = args[i];
        }
    }
    return source;
}

/* For escape and borrowability checks on the declared source. Reassignments
 * and aliases of a live view are tracked separately by the flow below. */
static RootKind root_of_view(Iron_Node *e) {
    if (e && e->kind == IRON_NODE_IDENT) return place_root(e);
    Iron_Node *src = view_source(e);
    return is_view(expr_type(src)) ? root_of_view(src) : place_root(src);
}

/* Is the root of a source not borrowable for a view that outlives the
 * expression? Reports E0370 when so. */
static void check_borrowable(ViewCtx *ctx, Iron_Node *producer) {
    RootKind r = root_of_view(producer);
    if (r == ROOT_TEMP) {
        report(ctx, IRON_ERR_VIEW_SOURCE, producer->span,
               "a view cannot borrow a temporary value: it is freed at the end of the statement",
               "bind the value to a variable first (`val s = make()`, then `s.bytes()`)");
    }
    if (r == ROOT_HANDLE) {
        report(ctx, IRON_ERR_VIEW_SOURCE, producer->span,
               "a view cannot borrow a list or String reached through a shared, heap or pointer "
               "handle: another owner could change or free it",
               "copy it into a local first (`val s = p.name`, or `p.items.copy()`)");
    }
}

static Iron_MethodDecl *find_method(ViewCtx *ctx, const char *type_name, const char *name) {
    if (!type_name || !name) return NULL;
    if (!ctx->methods)
        ctx->methods = iron_method_index_new(ctx->program->decls, ctx->program->decl_count);
    return iron_method_index_find(ctx->methods, type_name, name, NULL);
}

/* Each flow slot holds the possible values of a view binding or expression.
 * A fact pairs the place borrowed at a producer with a change that reached
 * this value (NULL for the original value). Keeping the pair together at
 * joins avoids attributing one branch's change to another branch's borrow.
 * A change only becomes an error if one of its values is subsequently read. */
typedef struct {
    Iron_Node *site;
    Iron_FlowPlace place;
    const char *what;
    bool reported;
    /* The change is made through a view (`m[i].f = v`, `m.slice(a, b)[i]
     * = v`): `through` is the view expression that is indexed, and
     * `under[0..under_depth)` the steps from what it is a view of to the
     * place changed, the element first. What the view is a view of is
     * known where the change happens (#2403). */
    Iron_Node *through;
    const char *under[IRON_FLOW_PLACE_MAX];
    int under_depth;
    bool under_truncated;
} Change;

typedef struct Fact {
    Iron_Node *origin;
    Iron_FlowPlace source;
    Change *change;
    struct Fact *next;
} Fact;

typedef struct {
    ViewCtx *ctx;
    struct { const Iron_Node *key; Fact value; } *slots;
    struct { Iron_Node *key; Change *value; } *changes;
    Iron_Node **closures;
    /* The parameter a lambda's returned view must come from, for each
     * lambda that returns a view and has exactly one source (#2640). */
    struct { Iron_Node *key; Iron_Param *value; } *lambda_sources;
    struct { Iron_Node *key; Iron_Node **value; } *invocations;
    Iron_Param *result_source;
    /* In the run of a lambda that returns a view: for each view binding
     * declared outside the lambda (one it borrows from the function
     * around it), the value that stands for it, by slot; NULL elsewhere
     * and in every other run. */
    Fact **outside;
    bool in_callback;
    const char *fname;
    struct { Iron_Node *key; bool value; } *bad_returns;
} FnCtx;

/* The view a place is reached through: the object of the index step
 * nearest the root whose object is a view (`m` in `m[i].f.g`, the call in
 * `m.slice(a, b)[i]`). A view is stored in nothing, so there is at most
 * one. Fills the steps from the view's source to the place. */
static Iron_Node *place_through_view(Iron_Node *place, Change *c) {
    const char *steps[64];
    int n = 0;
    for (Iron_Node *e = place; e && (e->kind == IRON_NODE_FIELD_ACCESS ||
                                     e->kind == IRON_NODE_INDEX); ) {
        if (n == 64) return NULL;
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            steps[n++] = ((Iron_FieldAccess *)e)->field;
            e = ((Iron_FieldAccess *)e)->object;
            continue;
        }
        steps[n++] = IRON_FLOW_ELEMENTS;
        e = ((Iron_IndexExpr *)e)->object;
        if (is_view(expr_type(e))) {
            c->under_truncated = n > IRON_FLOW_PLACE_MAX;
            c->under_depth = c->under_truncated ? IRON_FLOW_PLACE_MAX : n;
            for (int i = 0; i < c->under_depth; i++) c->under[i] = steps[n - 1 - i];
            return e;
        }
    }
    return NULL;
}

static void add_change(FnCtx *f, Iron_Node *event, Iron_Node *at, Iron_Node *place,
                       const char *what) {
    Change change = { .site = at };
    /* The other reader asks about each event itself. */
    if (f->ctx->live) return;
    change.through = place_through_view(place, &change);
    if (!iron_flow_place_of(place, &change.place)) {
        /* (`xs.view_mut()[0].f = v`: the message names the place by its
         * source when it has no binding at its root.) */
        if (!change.through) return;
        Iron_Node *src = change.through;
        while (src && !iron_flow_place_of(src, &change.place)) src = view_source(src);
        if (!src) return;
    }
    change.what = iron_arena_strdup(f->ctx->arena, what, strlen(what));
    Change *changes = hmget(f->changes, event);
    arrput(changes, change);
    hmput(f->changes, event, changes);
}

/* A view cannot be captured, but a called closure can change the source of
 * an outer view. Its effects belong at the call, after argument evaluation. */
static Iron_Node *known_lambda(Iron_Node *expr) {
    const Iron_Node *decl = iron_flow_ident_binding(expr).decl;
    if (decl && decl->kind == IRON_NODE_VAL_DECL) expr = ((Iron_ValDecl *)decl)->init;
    return expr && expr->kind == IRON_NODE_LAMBDA ? expr : NULL;
}

static void collect_invocations(FnCtx *f, Iron_Node *call, Iron_Node *callee,
                                Iron_Node *decl, Iron_Node **args, int count, int first) {
    Iron_Node **bodies = NULL;
    Iron_Node *lambda = known_lambda(callee);
    if (lambda) arrput(bodies, lambda);
    Iron_BorrowSummary *summary = NULL;
    for (int i = 0; decl && i < count; i++) {
        lambda = known_lambda(args[i]);
        if (!lambda) continue;
        if (!summary) {
            summary = iron_borrow_summary_default(decl, f->ctx->arena);
            iron_borrow_call_order_infer(decl, summary, NULL);
        }
        int slot = iron_borrow_summary_slot(summary, decl, first + i);
        if (iron_borrow_summary_param(summary, slot)->calls) arrput(bodies, lambda);
    }
    if (bodies) hmput(f->invocations, call, bodies);
}

static void var_arguments(FnCtx *f, Iron_Node *call, Iron_Node **params, int param_count,
                          int first, Iron_Node **args, int count) {
    for (int i = 0; i < count && first + i < param_count; i++) {
        Iron_Param *p = (Iron_Param *)params[first + i];
        if (p && p->kind == IRON_NODE_PARAM && p->is_var) {
            /* `place.take()` on an optional place is such a call (#1473). */
            bool take = call->kind == IRON_NODE_CALL && ((Iron_CallExpr *)call)->callee &&
                        ((Iron_CallExpr *)call)->callee->kind == IRON_NODE_IDENT &&
                        ((Iron_Ident *)((Iron_CallExpr *)call)->callee)->result_method &&
                        strcmp(((Iron_Ident *)((Iron_CallExpr *)call)->callee)->result_method,
                               "take") == 0;
            add_change(f, call, args[i], args[i], take ? "take() from" : "pass to a var parameter");
        }
    }
}

static void collect_changes(FnCtx *f, Iron_Node *n) {
    switch ((int)n->kind) {
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            Iron_Type *tt = expr_type(as->target);
            bool scalar = tt && (iron_type_is_numeric(tt) || tt->kind == IRON_TYPE_BOOL);
            /* An element of a view of numbers is no view's source. */
            bool view_scalar = false;
            if (scalar && as->target && as->target->kind == IRON_NODE_INDEX)
                view_scalar = is_view(expr_type(((Iron_IndexExpr *)as->target)->object));
            if (as->target && !is_view(tt) && !view_scalar &&
                (as->target->kind == IRON_NODE_INDEX || !scalar)) {
                add_change(f, n, n, as->target, "assign to");
            }
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            Iron_Type *rt = expr_type(mc->object);
            const char *m = mc->method ? mc->method : "";
            bool mutates = false;
            if (mc->take_rejected) {
                /* Reported already; it moves nothing. */
            } else if (mc->moves_binding || mc->moves_place) {
                /* The value moves out of the place (#1473). */
                mutates = true;
            } else if (mc->intrinsic) {
                switch (mc->intrinsic) {
                    case IRON_INTR_LIST_SPARE: case IRON_INTR_LIST_COMMIT:
                    case IRON_INTR_SB_PUSH_BYTE:
                    case IRON_INTR_SB_PUSH_BYTES: case IRON_INTR_SB_PUSH_STR:
                    case IRON_INTR_SB_PUSH_INT: case IRON_INTR_SB_PUSH_UINT:
                    case IRON_INTR_SB_SPARE: case IRON_INTR_SB_RESERVE:
                    case IRON_INTR_SB_FINISH: case IRON_INTR_SB_CLEAR:
                        mutates = true;
                        break;
                    default:
                        break;
                }
            } else if (rt && rt->kind == IRON_TYPE_ARRAY) {
                mutates = strcmp(m, "push") == 0 || strcmp(m, "pop") == 0 ||
                          strcmp(m, "set") == 0 || strcmp(m, "reverse") == 0 ||
                          strcmp(m, "sort") == 0 ||
                          strcmp(m, "insert") == 0 || strcmp(m, "remove") == 0 ||
                          strcmp(m, "clear") == 0 || strcmp(m, "take") == 0 ||
                          strcmp(m, "append") == 0 || strcmp(m, "extend") == 0 ||
                          strcmp(m, "truncate") == 0 || strcmp(m, "resize") == 0;
            } else if (rt && rt->kind == IRON_TYPE_OBJECT && rt->object.decl &&
                       rt->object.decl->name) {
                Iron_MethodDecl *md = find_method(f->ctx, rt->object.decl->name, m);
                mutates = md && !md->is_static && !md->is_readonly && !md->is_pure;
                if (md) {
                    int first = iron_method_recv_count(md);
                    var_arguments(f, n, md->params, md->param_count, first, mc->args, mc->arg_count);
                    collect_invocations(f, n, NULL, (Iron_Node *)md, mc->args, mc->arg_count, first);
                }
            }
            if (mutates) {
                char what[96];
                snprintf(what, sizeof(what), "call %s() on", m);
                add_change(f, n, n, mc->object, what);
            }
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)n;
            Iron_FuncDecl *fd = NULL;
            if (ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
                Iron_Symbol *s = ((Iron_Ident *)ce->callee)->resolved_sym;
                if (s && s->decl_node && s->decl_node->kind == IRON_NODE_FUNC_DECL)
                    fd = (Iron_FuncDecl *)s->decl_node;
            }
            collect_invocations(f, n, ce->callee, (Iron_Node *)fd, ce->args, ce->arg_count, 0);
            if (fd) var_arguments(f, n, fd->params, fd->param_count, 0, ce->args, ce->arg_count);
            break;
        }
        default:
            break;
    }
}

static bool view_slot(Iron_Node *n) {
    return is_view(expr_type(n)) ||
           (n && n->kind == IRON_NODE_METHOD_CALL &&
            ((Iron_MethodCallExpr *)n)->intrinsic == IRON_INTR_VIEW_BLOCKS);
}

static Iron_Node *place_parent(Iron_Node *n) {
    if (n && n->kind == IRON_NODE_INDEX) return ((Iron_IndexExpr *)n)->object;
    if (n && n->kind == IRON_NODE_FIELD_ACCESS) return ((Iron_FieldAccess *)n)->object;
    return NULL;
}

/* A source such as rows[i].items can itself be reached through a view.
 * Keep the intermediate values so their place can be built from the
 * source of rows on this path, including when rows has been rebound. */
static bool collect_projection(FnCtx *f, Iron_Node *n) {
    if (view_slot(n)) return true;
    Iron_Node *parent = place_parent(n);
    if (!parent || !collect_projection(f, parent)) return false;
    Fact origin = { .origin = n };
    hmput(f->slots, n, origin);
    return true;
}

/* The rules of E0369 on a signature, of a named function, a method or a
 * lambda (#2640): no view inside a parameter or a result type, and a
 * returned view has exactly one view, String or list parameter to come
 * from. `fname` is NULL for a lambda; `types` (may be NULL) gives the
 * parameter types where a lambda leaves them to be inferred. Returns the
 * parameter the result comes from, NULL when no view is returned or the
 * signature is an error. */
static Iron_Param *check_signature(ViewCtx *ctx, const char *fname, Iron_Node **params, int pcount,
                                   int first_param, Iron_Type **types, Iron_Type *ret_t,
                                   Iron_Node *ret_ann, Iron_Span span) {
    for (int i = 0; i < pcount; i++) {
        if (!params[i] || params[i]->kind != IRON_NODE_PARAM) continue;
        Iron_Param *p = (Iron_Param *)params[i];
        check_type_pos(ctx, types ? types[i] : p->resolved_type, p->span, "a parameter type");
    }
    check_type_pos(ctx, ret_t, ret_ann ? ret_ann->span : span, "a result type");
    if (!is_view(ret_t)) return NULL;
    int n = 0; Iron_Param *src = NULL;
    for (int i = first_param; i < pcount; i++) {
        if (!params[i] || params[i]->kind != IRON_NODE_PARAM) continue;
        Iron_Param *p = (Iron_Param *)params[i];
        Iron_Type *pt = types ? types[i] : p->resolved_type;
        if (pt && (pt->kind == IRON_TYPE_VIEW || pt->kind == IRON_TYPE_STRING ||
                   pt->kind == IRON_TYPE_ARRAY)) { n++; src = p; }
    }
    if (n == 1) return src;
    char msg[320];
    if (fname)
        snprintf(msg, sizeof(msg),
                 "'%s' returns a view but has %d view, String or list parameters (it needs exactly one)",
                 fname, n);
    else
        snprintf(msg, sizeof(msg),
                 "a lambda returns a view but has %d view, String or list parameters "
                 "(it needs exactly one)", n);
    report(ctx, IRON_ERR_VIEW_ESCAPE, ret_ann ? ret_ann->span : span, msg,
           "the result can only borrow from a single source; return positions "
           "or a copy instead");
    return NULL;
}

/* A lambda is held to the signature rules as a named function is. A call
 * through a function value gives its result the one view, String or list
 * argument as its source (view_source), whatever function is behind the
 * value, so every function that can be behind one keeps to that. */
static void check_lambda_signature(FnCtx *f, Iron_Node *n) {
    Iron_LambdaExpr *le = (Iron_LambdaExpr *)n;
    Iron_Type *ft = le->resolved_type;
    if (!ft || ft->kind != IRON_TYPE_FUNC) return;
    Iron_Type **types = ft->func.param_count == le->param_count ? ft->func.param_types : NULL;
    Iron_Param *src = check_signature(f->ctx, NULL, le->params, le->param_count, 0, types,
                                      ft->func.return_type, le->return_type, le->span);
    if (src) hmput(f->lambda_sources, n, src);
}

static bool collect_views(Iron_Visitor *v, Iron_Node *n) {
    FnCtx *f = v->ctx;
    if (view_slot(n)) {
        Fact origin = { .origin = n };
        if (n->kind == IRON_NODE_PARAM) {
            origin.source.root = (Iron_FlowBinding){ n, ((Iron_Param *)n)->name };
        } else {
            Iron_Node *source = view_source(n);
            if (source) collect_projection(f, source);
            iron_flow_place_of(source, &origin.source);
        }
        hmput(f->slots, n, origin);
        if (n->kind == IRON_NODE_VAL_DECL)
            check_borrowable(f->ctx, ((Iron_ValDecl *)n)->init);
        if (n->kind == IRON_NODE_VAR_DECL)
            check_borrowable(f->ctx, ((Iron_VarDecl *)n)->init);
    }
    if (n->kind == IRON_NODE_ASSIGN && is_view(expr_type(((Iron_AssignStmt *)n)->target)))
        check_borrowable(f->ctx, ((Iron_AssignStmt *)n)->value);
    if (n->kind == IRON_NODE_FOR && view_slot(((Iron_ForStmt *)n)->iterable))
        check_borrowable(f->ctx, ((Iron_ForStmt *)n)->iterable);
    /* For the other reader: a loop over a list reached through a view
     * (`for s in r[0].subs`), whose variable is an element of it. */
    if (n->kind == IRON_NODE_FOR && f->ctx->live && f->ctx->live->element &&
        ((Iron_ForStmt *)n)->iterable && !view_slot(((Iron_ForStmt *)n)->iterable))
        collect_projection(f, ((Iron_ForStmt *)n)->iterable);
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN)
        arrput(f->closures, n);
    if (n->kind == IRON_NODE_LAMBDA) check_lambda_signature(f, n);
    return true;
}

static bool changes_visit(Iron_Visitor *v, Iron_Node *n) {
    collect_changes(v->ctx, n);
    return true;
}

static Fact **slot(FnCtx *f, Fact **state, const Iron_Node *n) {
    ptrdiff_t i = hmgeti(f->slots, n);
    return i < 0 ? NULL : &state[i];
}

/* Sets are immutable so branch states and copied views can share them. */
static bool insert_fact(Iron_Flow *flow, Fact **set, const Fact *fact) {
    for (Fact *p = *set; p; p = p->next)
        if (p->origin == fact->origin && p->change == fact->change &&
            p->source.depth == fact->source.depth &&
            iron_flow_place_is_prefix(&p->source, &fact->source)) return false;
    Fact *p = ARENA_ALLOC(iron_flow_arena(flow), Fact);
    if (!p) iron_oom_abort("view flow");
    *p = *fact;
    FnCtx *f = iron_flow_ctx(flow);
    if (f->ctx->live && fact->change && *set && !(*set)->change) {
        /* For the other reader every event that may change a value marks
         * it, and a value is asked about at every expression: the values
         * no event has reached stay at the front, where ask_source()
         * stops. The front is copied, since sets are shared. */
        Fact *head = NULL, **tail = &head;
        Fact *q = *set;
        for (; q && !q->change; q = q->next) {
            Fact *copy = ARENA_ALLOC(iron_flow_arena(flow), Fact);
            if (!copy) iron_oom_abort("view flow");
            *copy = *q;
            *tail = copy;
            tail = &copy->next;
        }
        p->next = q;
        *tail = p;
        *set = head;
        return true;
    }
    p->next = *set;
    *set = p;
    return true;
}

static size_t slot_count(Iron_Flow *flow) {
    FnCtx *f = iron_flow_ctx(flow);
    return hmlenu(f->slots) + 1; /* final slot: returned value during unwind */
}

static void view_init(Iron_Flow *flow, void *s) {
    memset(s, 0, slot_count(flow) * sizeof(Fact *));
    FnCtx *f = iron_flow_ctx(flow);
    if (f->outside) memcpy(s, f->outside, hmlenu(f->slots) * sizeof(Fact *));
}

static void view_copy(Iron_Flow *flow, void *dst, const void *src) {
    memcpy(dst, src, slot_count(flow) * sizeof(Fact *));
}

static bool view_join(Iron_Flow *flow, void *dst, const void *src) {
    Fact **to = dst;
    Fact *const *from = src;
    bool changed = false;
    for (size_t i = 0; i < slot_count(flow); i++) {
        if (!from[i] || to[i] == from[i]) continue;
        if (!to[i]) {
            to[i] = from[i];
            changed = true;
        } else {
            for (Fact *p = from[i]; p; p = p->next)
                changed |= insert_fact(flow, &to[i], p);
        }
    }
    return changed;
}

static void read_view(Iron_Flow *flow, Fact **value) {
    if (!value || !iron_flow_final(flow)) return;
    FnCtx *f = iron_flow_ctx(flow);
    for (Fact *p = *value; p; p = p->next) {
        Change *c = p->change;
        if (!c || c->reported) continue;
        if (f->ctx->live) {
            f->ctx->live->live(f->ctx->live->ctx, c->site, p->origin);
            continue;
        }
        char msg[320];
        if (c->through)
            snprintf(msg, sizeof(msg),
                     "cannot %s a part of '%s' while a view of that part is in use "
                     "(view taken at line %u)",
                     c->what, c->place.root.name, p->origin->span.line);
        else
            snprintf(msg, sizeof(msg),
                     "cannot %s '%s' while a view of it is in use (view taken at line %u)",
                     c->what, c->place.root.name, p->origin->span.line);
        report(f->ctx, IRON_ERR_VIEW_SOURCE, c->site->span, msg,
               "finish using the view first, or take it again after this change");
        c->reported = true;
    }
}

/* For the other reader: every view value made so far that `n` may change
 * the source of, as its client says. One Change stands for the event. */
static void ask_source(Iron_Flow *flow, Fact **state, Iron_Node *n) {
    FnCtx *f = iron_flow_ctx(flow);
    const Iron_ViewLive *live = f->ctx->live;
    Change *event = NULL;
    for (size_t i = 0; i < slot_count(flow); i++) {
        /* The values no event has reached are at the front (insert_fact). */
        for (Fact *p = state[i]; p && !p->change; p = p->next) {
            if (!live->may_change(live->ctx, n, p->origin)) continue;
            if (!event) {
                Change *made = hmget(f->changes, n);
                if (!made) {
                    Change one = { .site = n };
                    arrput(made, one);
                    hmput(f->changes, n, made);
                }
                event = &made[0];
            }
            Fact marked = *p;
            marked.change = event;
            insert_fact(flow, &state[i], &marked);
        }
    }
}

/* What a view expression is a view of here: the sources of the values its
 * binding may hold, or the place it is taken of. Appended to `out`
 * (stb_ds). */
static Iron_FlowPlace *through_sources(FnCtx *f, Fact **state, Iron_Node *view, Iron_FlowPlace *out) {
    for (int guard = 0; view && guard < 64; guard++) {
        if (view->kind == IRON_NODE_IDENT) {
            Fact **value = slot(f, state, iron_flow_ident_binding(view).decl);
            for (Fact *p = value ? *value : NULL; p; p = p->next) {
                bool seen = false;
                for (ptrdiff_t k = 0; k < arrlen(out) && !seen; k++)
                    seen = out[k].depth == p->source.depth && out[k].truncated == p->source.truncated &&
                           iron_flow_place_is_prefix(&out[k], &p->source);
                if (!seen) arrput(out, p->source);
            }
            return out;
        }
        Iron_Node *src = view_source(view);
        if (!src) return out;
        if (!is_view(expr_type(src))) {
            Iron_FlowPlace place;
            if (iron_flow_place_of(src, &place)) arrput(out, place);
            return out;
        }
        view = src;
    }
    return out;
}

/* A change made through a view replaces a value where it sits: the views
 * of that value, or of a part of it, are views of what the change ended.
 * A view of the list around it (the view the change goes through, a slice
 * of it) is not affected. */
static void change_through_view(Iron_Flow *flow, Fact **state, Change *c) {
    FnCtx *f = iron_flow_ctx(flow);
    Iron_FlowPlace *changed = through_sources(f, state, c->through, NULL);
    for (ptrdiff_t k = 0; k < arrlen(changed); k++) {
        for (int d = 0; d < c->under_depth; d++) {
            if (changed[k].depth == IRON_FLOW_PLACE_MAX) { changed[k].truncated = true; break; }
            changed[k].path[changed[k].depth++] = c->under[d];
        }
        if (c->under_truncated) changed[k].truncated = true;
    }
    for (size_t i = 0; i < slot_count(flow) && arrlen(changed); i++) {
        for (Fact *p = state[i]; p; p = p->next) {
            if (p->change) continue;
            bool hit = false;
            for (ptrdiff_t k = 0; k < arrlen(changed) && !hit; k++)
                hit = iron_flow_place_is_prefix(&changed[k], &p->source);
            if (!hit) continue;
            Fact marked = *p;
            marked.change = c;
            insert_fact(flow, &state[i], &marked);
        }
    }
    arrfree(changed);
}

static void change_source(Iron_Flow *flow, Fact **state, Iron_Node *n) {
    FnCtx *f = iron_flow_ctx(flow);
    if (f->ctx->live) return;
    Change *changes = hmget(f->changes, n);
    for (ptrdiff_t j = 0; j < arrlen(changes); j++) {
        if (changes[j].through) {
            change_through_view(flow, state, &changes[j]);
            continue;
        }
        for (size_t i = 0; i < slot_count(flow); i++) {
            for (Fact *p = state[i]; p; p = p->next) {
                if (p->change || !iron_flow_place_overlaps(&changes[j].place, &p->source))
                    continue;
                Fact marked = *p;
                marked.change = &changes[j];
                insert_fact(flow, &state[i], &marked);
            }
        }
    }
}

/* Keep an evaluated receiver or argument until its consumer runs: a later
 * argument can change its source in between. */
static void consume(Iron_Flow *flow, Fact **state, Iron_Node *event, Iron_Node *operand) {
    FnCtx *f = iron_flow_ctx(flow);
    Fact **value = slot(f, state, operand);
    if (value) {
        /* Each value is in the set as it was made, at the front, however
         * many events have marked it since (insert_fact). */
        if (f->ctx->live && iron_flow_final(flow))
            for (Fact *p = *value; p && !p->change; p = p->next)
                f->ctx->live->given(f->ctx->live->ctx, event, operand, p->origin);
        read_view(flow, value);
        *value = NULL;
    }
}

static void view_expr(Iron_Flow *flow, void *s, Iron_Node *n) {
    FnCtx *f = iron_flow_ctx(flow);
    Fact **state = s, **out = slot(f, state, n);
    Fact *result = NULL;
    if (out) {
        Iron_Node *parent = place_parent(n);
        Iron_Node *src = parent ? parent : view_source(n);
        const Iron_Node *from = n->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(n).decl : src;
        Fact **value = slot(f, state, from);
        if (value) {
            read_view(flow, value);
            if (parent) {
                /* For the other reader: what the view that is indexed may
                 * be here (each value is in the set as it was made). */
                if (f->ctx->live && f->ctx->live->element && n->kind == IRON_NODE_INDEX &&
                    view_slot(parent))
                    for (Fact *p = *value; p; p = p->next)
                        if (!p->change) f->ctx->live->element(f->ctx->live->ctx, n, p->origin);
                for (Fact *p = *value; p; p = p->next) {
                    Fact projected = *p;
                    projected.origin = n;
                    if (projected.source.depth == IRON_FLOW_PLACE_MAX) projected.source.truncated = true;
                    else projected.source.path[projected.source.depth++] = n->kind == IRON_NODE_INDEX
                        ? IRON_FLOW_ELEMENTS : ((Iron_FieldAccess *)n)->field;
                    insert_fact(flow, &result, &projected);
                }
            } else {
                result = *value;
            }
        } else {
            result = &f->slots[out - state].value;
        }
    }
    Iron_Node **bodies = hmget(f->invocations, n);
    for (ptrdiff_t i = 0; i < arrlen(bodies); i++) {
        bool nested = f->in_callback;
        f->in_callback = true;
        iron_flow_invoke_lambda(flow, state, bodies[i]);
        f->in_callback = nested;
    }
    change_source(flow, state, n);
    if (n->kind == IRON_NODE_METHOD_CALL) {
        Iron_MethodCallExpr *m = (Iron_MethodCallExpr *)n;
        consume(flow, state, n, m->object);
        for (int i = 0; i < m->arg_count; i++) consume(flow, state, n, m->args[i]);
    } else if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *c = (Iron_CallExpr *)n;
        for (int i = 0; i < c->arg_count; i++) consume(flow, state, n, c->args[i]);
    } else if (n->kind == IRON_NODE_CONSTRUCT && f->ctx->live && iron_flow_final(flow)) {
        /* For the other reader only: what an `init` is given. */
        Iron_ConstructExpr *c = (Iron_ConstructExpr *)n;
        for (int i = 0; i < c->arg_count; i++) {
            Fact **value = slot(f, state, c->args[i]);
            for (Fact *p = value ? *value : NULL; p && !p->change; p = p->next)
                f->ctx->live->given(f->ctx->live->ctx, n, c->args[i], p->origin);
        }
    } else if (place_parent(n)) {
        consume(flow, state, n, place_parent(n));
    }
    /* After its operands were read: what a call does to the source of a
     * view it was given is the callee's to answer for. */
    if (f->ctx->live) ask_source(flow, state, n);
    if (out) *out = result;
}

static void bind_view(Iron_Flow *flow, Fact **state, const Iron_Node *decl, const Iron_Node *init) {
    FnCtx *f = iron_flow_ctx(flow);
    Fact **dst = slot(f, state, decl);
    if (!dst) return;
    Fact **value = slot(f, state, init);
    *dst = value ? *value : NULL;
    if (value) *value = NULL;
}

static void view_declare(Iron_Flow *flow, void *s, Iron_FlowBinding b, const Iron_Node *init) {
    if (b.decl->kind == IRON_NODE_FOR) {
        /* The iterator holds the original value even if the named view is
         * assigned again in the body. Each iteration reads that value. */
        FnCtx *f = iron_flow_ctx(flow);
        Fact **value = slot(f, s, ((Iron_ForStmt *)b.decl)->iterable);
        /* For the other reader: what the view that is looped over may be. */
        if (value && f->ctx->live && f->ctx->live->element)
            for (Fact *p = *value; p; p = p->next)
                if (!p->change)
                    f->ctx->live->element(f->ctx->live->ctx, (Iron_Node *)b.decl, p->origin);
        read_view(flow, value);
    } else if (b.decl->kind == IRON_NODE_PARAM) {
        FnCtx *f = iron_flow_ctx(flow);
        ptrdiff_t i = hmgeti(f->slots, b.decl);
        if (i >= 0) ((Fact **)s)[i] = &f->slots[i].value;
    } else {
        bind_view(flow, s, b.decl, init);
    }
}

static void view_stmt(Iron_Flow *flow, void *s, Iron_Node *n) {
    if (n->kind == IRON_NODE_RETURN) {
        FnCtx *f = iron_flow_ctx(flow);
        if (f->in_callback) return;
        Iron_Node *expr = ((Iron_ReturnStmt *)n)->value;
        Fact **value = slot(f, s, expr);
        ((Fact **)s)[hmlenu(f->slots)] = value ? *value : NULL;
        /* A view this lambda did not make and was not given: one it
         * borrows from the function around it (a lambda written as an
         * argument may), whose binding has no value in this body. */
        if (f->result_source && !f->fname && value && !*value && iron_flow_final(flow) &&
            !hmget(f->bad_returns, n)) {
            char msg[320];
            snprintf(msg, sizeof(msg),
                     "a lambda returns a view that does not come from its parameter '%s'",
                     f->result_source->name);
            report(f->ctx, IRON_ERR_VIEW_ESCAPE, expr->span, msg,
                   "a returned view must be (a slice of) a view of the one view, String or list "
                   "parameter; return positions or a copy (to_list(), to_string()) otherwise");
            hmput(f->bad_returns, n, true);
        }
        if (f->result_source && value && iron_flow_final(flow)) {
            for (Fact *p = *value; p; p = p->next) {
                if (p->source.root.decl == (Iron_Node *)f->result_source ||
                    root_of_view(p->origin) == ROOT_STATIC) continue;
                if (hmget(f->bad_returns, n)) break;
                char msg[320];
                if (f->fname)
                    snprintf(msg, sizeof(msg),
                             "'%s' returns a view that does not come from its parameter '%s'",
                             f->fname, f->result_source->name);
                else
                    snprintf(msg, sizeof(msg),
                             "a lambda returns a view that does not come from its parameter '%s'",
                             f->result_source->name);
                report(f->ctx, IRON_ERR_VIEW_ESCAPE, expr->span, msg,
                       "a returned view must be (a slice of) a view of the one view, String or list "
                       "parameter; return positions or a copy (to_list(), to_string()) otherwise");
                hmput(f->bad_returns, n, true);
                break;
            }
        }
        return;
    }
    if (n->kind != IRON_NODE_ASSIGN) return;
    Iron_AssignStmt *a = (Iron_AssignStmt *)n;
    change_source(flow, s, n);
    if (((FnCtx *)iron_flow_ctx(flow))->ctx->live) ask_source(flow, s, n);
    if (a->target && a->target->kind == IRON_NODE_IDENT && is_view(expr_type(a->target)))
        bind_view(flow, s, iron_flow_ident_binding(a->target).decl, a->value);
    if (a->target && a->target->kind == IRON_NODE_INDEX)
        consume(flow, s, n, ((Iron_IndexExpr *)a->target)->object);
}

static Iron_FlowClosureAction view_closure(Iron_Flow *flow, void *s, Iron_Node *n,
                                           Iron_FlowClosureKind kind) {
    (void)flow; (void)s; (void)n;
    return kind == IRON_FLOW_CLOSURE_PARALLEL_FOR ? IRON_FLOW_CLOSURE_INLINE : IRON_FLOW_CLOSURE_SKIP;
}

static void view_exit(Iron_Flow *flow, const void *s) {
    Fact *result = ((Fact *const *)s)[slot_count(flow) - 1];
    read_view(flow, &result);
}

typedef struct { struct { const Iron_Node *key; bool value; } *own; } OwnBindings;
static bool own_bindings_visit(Iron_Visitor *v, Iron_Node *n) {
    OwnBindings *o = v->ctx;
    if (n->kind == IRON_NODE_VAL_DECL || n->kind == IRON_NODE_VAR_DECL || n->kind == IRON_NODE_PARAM)
        hmput(o->own, n, true);
    return true;
}

/* A lambda written as an argument may borrow a view of the function
 * around it. In the lambda's own run such a binding is declared nowhere,
 * so it would hold no value and a `var` that joins it with the parameter
 * would pass for the parameter alone (#2640). Each view binding declared
 * outside the lambda starts the run with a value of its own, whose source
 * is rooted at the lambda, so a return of it does not come from the
 * parameter. The value carries a change that counts as reported: no
 * change marks it and no read reports it, so E0370 sees what it saw when
 * the binding held nothing (what a lambda does to the source of a view
 * of the function around it is checked at the call, in that function). */
static Change outside_change = { .reported = true };

static void seed_outside(FnCtx *f, Iron_Node *lambda, Iron_Arena *scratch) {
    OwnBindings own = { 0 };
    Iron_Visitor v = { .ctx = &own, .visit_node = own_bindings_visit, .post_visit = NULL };
    iron_ast_walk(lambda, &v);
    size_t n = hmlenu(f->slots);
    f->outside = iron_arena_alloc(scratch, n * sizeof(Fact *), _Alignof(Fact *));
    if (!f->outside) iron_oom_abort("view flow");
    memset(f->outside, 0, n * sizeof(Fact *));
    for (size_t i = 0; i < n; i++) {
        const Iron_Node *k = f->slots[i].key;
        if (k->kind != IRON_NODE_VAL_DECL && k->kind != IRON_NODE_VAR_DECL &&
            k->kind != IRON_NODE_PARAM)
            continue;
        if (hmgeti(own.own, k) >= 0) continue;
        Fact *fact = ARENA_ALLOC(scratch, Fact);
        if (!fact) iron_oom_abort("view flow");
        memset(fact, 0, sizeof(*fact));
        fact->origin = (Iron_Node *)k;
        fact->source.root = (Iron_FlowBinding){ lambda, "" };
        fact->change = &outside_change;
        f->outside[i] = fact;
    }
    hmfree(own.own);
}

static void check_flow(FnCtx *f, Iron_Node *root) {
    Iron_Visitor views = { f, collect_views, NULL };
    iron_ast_walk(root, &views);
    if (hmlen(f->slots)) {
        Iron_Visitor mutations = { f, changes_visit, NULL };
        iron_ast_walk(root, &mutations);
    }
    if (hmlen(f->changes) || f->result_source || hmlen(f->lambda_sources) ||
        (f->ctx->live && hmlen(f->slots))) {
        Iron_Arena scratch = iron_arena_create(4096);
        Iron_FlowClient client = {
            .ctx = f, .state_size = (hmlenu(f->slots) + 1) * sizeof(Fact *),
            .init = view_init, .copy = view_copy, .join = view_join, .declare = view_declare,
            .expr = view_expr, .stmt = view_stmt, .closure = view_closure, .func_exit = view_exit
        };
        /* Each join only adds (producer, change) pairs to slots. A chain of
         * loop-carried copies can need more passes than an optional rule. */
        for (ptrdiff_t i = -1; i < arrlen(f->closures); i++) {
            Iron_Node *fn = i < 0 ? root : f->closures[i];
            if (i >= 0) {
                /* A lambda answers for its own returned view. */
                f->result_source = hmget(f->lambda_sources, fn);
                f->fname = NULL;
                f->outside = NULL;
                if (f->result_source && !f->ctx->live) seed_outside(f, fn, &scratch);
            }
            if (!iron_flow_run_bounded(&client, fn, &scratch, f->ctx->cancel, SIZE_MAX)) {
                if (!f->ctx->cancel || !atomic_load(f->ctx->cancel)) iron_oom_abort("view flow");
                break;
            }
        }
        f->outside = NULL;
        iron_arena_free(&scratch);
    }
    for (ptrdiff_t i = 0; i < hmlen(f->changes); i++) arrfree(f->changes[i].value);
    for (ptrdiff_t i = 0; i < hmlen(f->invocations); i++) arrfree(f->invocations[i].value);
    hmfree(f->invocations);
    hmfree(f->lambda_sources);
    hmfree(f->bad_returns);
    hmfree(f->changes);
    hmfree(f->slots);
    arrfree(f->closures);
}

static void check_function(ViewCtx *ctx, Iron_Node *root, const char *fname, Iron_Node **params, int pcount,
                           int first_param, Iron_Type *ret_t, Iron_Node *ret_ann,
                           Iron_Node *body, Iron_Span span) {
    if (!body) {
        for (int i = 0; i < pcount; i++) {
            if (!params[i] || params[i]->kind != IRON_NODE_PARAM) continue;
            Iron_Param *p = (Iron_Param *)params[i];
            check_type_pos(ctx, p->resolved_type, p->span, "a parameter type");
        }
        check_type_pos(ctx, ret_t, ret_ann ? ret_ann->span : span, "a result type");
        return;
    }
    FnCtx f = { 0 };
    f.ctx = ctx;
    f.fname = fname ? fname : "?";
    f.result_source = check_signature(ctx, f.fname, params, pcount, first_param, NULL, ret_t,
                                      ret_ann, span);
    check_flow(&f, root);
}

/* Expression and local types: a view inside a list literal, a tuple, a
 * nullable binding... */
typedef struct { ViewCtx *ctx; } TypePosCtx;
static bool typepos_visit(Iron_Visitor *v, Iron_Node *n) {
    ViewCtx *ctx = ((TypePosCtx *)v->ctx)->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL:
            check_type_pos(ctx, expr_type(n), n->span, "a variable of this type");
            break;
        case IRON_NODE_ARRAY_LIT:
        case IRON_NODE_CONSTRUCT:
            check_type_pos(ctx, expr_type(n), n->span, "this value");
            break;
        /* A value of a generic enum made where no declared type names it
         * (`match Opt.Some(xs.view()) { ... }`, #2615). A variant without
         * a payload wraps nothing: the type it is given to is the error. */
        case IRON_NODE_ENUM_CONSTRUCT:
            if (((Iron_EnumConstruct *)n)->arg_count > 0)
                check_type_pos(ctx, expr_type(n), n->span, "this value");
            break;
        default:
            break;
    }
    return true;
}

static bool has_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *hit = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) *hit = true;
    return !*hit;
}

/* The type positions inside the lambdas of a global's initializer. */
static bool global_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind != IRON_NODE_LAMBDA) return true;
    Iron_Visitor tv = { .ctx = v->ctx, .visit_node = typepos_visit, .post_visit = NULL };
    if (((Iron_LambdaExpr *)n)->body) iron_ast_walk(((Iron_LambdaExpr *)n)->body, &tv);
    return false;
}

/* Does the annotation of an enum payload write a view type, at the top or
 * inside it (`View[T]`, `[Bytes]`, `(Int, ViewMut[T])`, `Opt[View[T]]`)?
 * Read from the annotation, so that the declaration of a generic enum is
 * judged once, before any instance exists. The names are the built-in
 * ones unless the program declares a type, an enum or an interface of
 * that name, or the enum has a type parameter of that name, as
 * resolve_type_annotation decides. A
 * function type stores no view: its parameter and result are not walked. */
static bool ann_writes_view(const Iron_Node *n, const Iron_EnumDecl *ed, Iron_Scope *globals,
                            int depth) {
    if (!n || n->kind != IRON_NODE_TYPE_ANNOTATION || depth > 24) return false;
    const Iron_TypeAnnotation *a = (const Iron_TypeAnnotation *)n;
    if (a->is_func) return false;
    if (a->is_tuple) {
        for (int i = 0; i < a->tuple_elem_count; i++)
            if (ann_writes_view(a->tuple_elems[i], ed, globals, depth + 1)) return true;
        return false;
    }
    if (a->is_pointer) return ann_writes_view(a->pointer_pointee, ed, globals, depth + 1);
    if (a->is_weak_rc) return ann_writes_view(a->weak_rc_inner, ed, globals, depth + 1);
    if (a->is_rc)      return ann_writes_view(a->rc_inner, ed, globals, depth + 1);
    if (a->array_elem_ann && ann_writes_view(a->array_elem_ann, ed, globals, depth + 1)) return true;
    for (int i = 0; i < a->generic_arg_count; i++)
        if (ann_writes_view(a->generic_args[i], ed, globals, depth + 1)) return true;
    if (!a->name) return false;
    if (strcmp(a->name, "View") != 0 && strcmp(a->name, "ViewMut") != 0 &&
        strcmp(a->name, "Bytes") != 0)
        return false;
    for (int i = 0; i < ed->generic_param_count; i++) {
        const Iron_Ident *gp = (const Iron_Ident *)ed->generic_params[i];
        if (gp && gp->name && strcmp(gp->name, a->name) == 0) return false;
    }
    /* Only a declared type shadows the built-in name: a function, a
     * global or an enum variant of that spelling (MysqlValue.Bytes) does
     * not, exactly as in resolve_type_annotation. */
    Iron_Symbol *sym = globals ? iron_scope_lookup(globals, a->name) : NULL;
    return !(sym && (sym->sym_kind == IRON_SYM_TYPE || sym->sym_kind == IRON_SYM_ENUM ||
                     sym->sym_kind == IRON_SYM_INTERFACE));
}

/* A view kept as the payload of an enum value (#2615). The hold of a view
 * ends where the view is wrapped, so the enum would carry it past a change
 * of its source: the declaration is the error, as a field of that type is. */
static void check_enum_payloads(ViewCtx *ctx, Iron_EnumDecl *ed, Iron_Scope *globals) {
    Iron_Type *et = NULL;
    if (globals && ed->name && ed->generic_param_count == 0) {
        Iron_Symbol *sym = iron_scope_lookup(globals, ed->name);
        if (sym && sym->type && sym->type->kind == IRON_TYPE_ENUM && sym->type->enu.decl == ed)
            et = sym->type;
    }
    for (int j = 0; j < ed->variant_count; j++) {
        Iron_EnumVariant *ev = (Iron_EnumVariant *)ed->variants[j];
        if (!ev) continue;
        for (int k = 0; k < ev->payload_count; k++) {
            Iron_Node *ann = ev->payload_type_anns ? ev->payload_type_anns[k] : NULL;
            /* The resolved type where there is one (a plain enum), the
             * annotation as written otherwise (a generic one). */
            const Iron_Type *pt = (et && et->enu.variant_payload_types &&
                                   et->enu.variant_payload_types[j])
                                      ? et->enu.variant_payload_types[j][k] : NULL;
            bool view = pt ? (is_view(pt) || nested_view(pt, 0))
                           : ann_writes_view(ann, ed, globals, 0);
            if (!view) continue;
            char msg[320];
            snprintf(msg, sizeof(msg), "a payload of '%s.%s' cannot hold a view",
                     ed->name ? ed->name : "?", ev->name ? ev->name : "?");
            report(ctx, IRON_ERR_VIEW_ESCAPE, ann ? ann->span : ev->span, msg,
                   "a view only borrows its source for the block it lives in: "
                   "keep the source (a list or String) and positions instead");
        }
    }
}

void iron_view_live(Iron_Program *program, Iron_Node *root, Iron_Arena *arena,
                    const Iron_ViewLive *client) {
    if (!program || !root || !client) return;
    ViewCtx ctx = { program, arena, NULL, NULL, NULL, client };
    FnCtx f = { 0 };
    f.ctx = &ctx;
    check_flow(&f, root);
    iron_method_index_free(ctx.methods);
}

void iron_view_check(Iron_Program *program, Iron_Scope *global_scope, Iron_Arena *arena,
                     Iron_DiagList *diags, const _Atomic bool *cancel_flag) {
    if (!program) return;
    ViewCtx ctx = { program, arena, diags, cancel_flag, NULL, NULL };
    for (int i = 0; i < program->decl_count; i++) {
        if (cancel_flag && atomic_load_explicit(cancel_flag, memory_order_relaxed)) break;
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        switch ((int)d->kind) {
            case IRON_NODE_OBJECT_DECL: {
                Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
                for (int k = 0; k < od->field_count; k++) {
                    Iron_Field *fld = (Iron_Field *)od->fields[k];
                    if (!fld) continue;
                    Iron_Type *ft = fld->resolved_type ? fld->resolved_type : fld->field_type_cached;
                    if (is_view(ft) || nested_view(ft, 0)) {
                        char msg[320];
                        snprintf(msg, sizeof(msg), "field '%s' cannot hold a view ('%s')",
                                 fld->name ? fld->name : "?", iron_type_to_string(ft, arena));
                        report(&ctx, IRON_ERR_VIEW_ESCAPE, fld->span, msg,
                               "a view only borrows its source for the block it lives in: "
                               "store the source (a list or String) and positions instead");
                    }
                }
                break;
            }
            case IRON_NODE_ENUM_DECL:
                check_enum_payloads(&ctx, (Iron_EnumDecl *)d, global_scope);
                break;
            case IRON_NODE_VAL_DECL:
            case IRON_NODE_VAR_DECL: {
                Iron_Type *t = expr_type(d);
                if (is_view(t) || nested_view(t, 0)) {
                    report(&ctx, IRON_ERR_VIEW_ESCAPE, d->span,
                           "a global cannot hold a view",
                           "a view only borrows its source for the block it lives in");
                }
                /* A lambda in the initializer of a global is a function body
                 * no function or method holds: it is checked here (#2640). */
                Iron_Node *init = d->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)d)->init
                                                                : ((Iron_VarDecl *)d)->init;
                bool lambda = false;
                TypePosCtx tp = { &ctx };
                Iron_Visitor lv = { .ctx = &lambda, .visit_node = has_lambda_visit, .post_visit = NULL };
                if (init) iron_ast_walk(init, &lv);
                if (!lambda) break;
                FnCtx f = { 0 };
                f.ctx = &ctx;
                check_flow(&f, d);
                Iron_Visitor gv = { .ctx = &tp, .visit_node = global_lambda_visit, .post_visit = NULL };
                iron_ast_walk(init, &gv);
                break;
            }
            case IRON_NODE_FUNC_DECL: {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
                if (fd->generic_param_count > 0) break;   /* checked per instance */
                check_function(&ctx, d, fd->name, fd->params, fd->param_count, 0,
                               fd->resolved_return_type, fd->return_type, fd->body, fd->span);
                if (fd->body) {
                    TypePosCtx tp = { &ctx };
                    Iron_Visitor tv = { .ctx = &tp, .visit_node = typepos_visit, .post_visit = NULL };
                    iron_ast_walk(fd->body, &tv);
                }
                break;
            }
            case IRON_NODE_METHOD_DECL: {
                Iron_MethodDecl *md = (Iron_MethodDecl *)d;
                if (md->generic_param_count > 0) break;
                int first = iron_method_recv_count(md);
                check_function(&ctx, d, md->method_name, md->params, md->param_count, first,
                               md->resolved_return_type, md->return_type, md->body, md->span);
                if (md->body) {
                    TypePosCtx tp = { &ctx };
                    Iron_Visitor tv = { .ctx = &tp, .visit_node = typepos_visit, .post_visit = NULL };
                    iron_ast_walk(md->body, &tv);
                }
                break;
            }
            default:
                break;
        }
    }
    iron_method_index_free(ctx.methods);
}

/* ── Compiler hints that cannot be honored ─────────────────────────────── */

typedef struct { Iron_Node *self; bool hit; } SelfCall;
static bool self_call_visit(Iron_Visitor *v, Iron_Node *n) {
    SelfCall *sc = (SelfCall *)v->ctx;
    if (sc->hit) return false;
    if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *ce = (Iron_CallExpr *)n;
        if (ce->callee && ce->callee->kind == IRON_NODE_IDENT) {
            Iron_Symbol *s = ((Iron_Ident *)ce->callee)->resolved_sym;
            if (s && s->decl_node == sc->self) sc->hit = true;
        }
    }
    return true;
}

void iron_hint_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    if (!program) return;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_FUNC_DECL) continue;
        Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
        if (!(fd->hints & IRON_HINT_INLINE) || !fd->body) continue;
        SelfCall sc = { d, false };
        Iron_Visitor v = { .ctx = &sc, .visit_node = self_call_visit, .post_visit = NULL };
        iron_ast_walk(fd->body, &v);
        if (!sc.hit) continue;
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "`//iron:inline` cannot be honored: '%s' calls itself",
                 fd->name ? fd->name : "?");
        iron_diag_emit(diags, arena, IRON_DIAG_WARNING, IRON_WARN_INLINE_NOT_HONORED, fd->span,
                       iron_arena_strdup(arena, msg, strlen(msg)),
                       "a recursive function is inlined at most one level; remove the hint");
    }
}

/* ── //iron:align ──────────────────────────────────────────────────────────
 * E0368: an alignment below the natural one of what it applies to, or an
 * over-aligned (above 16 bytes) value in storage that cannot honor it yet.
 * Closure and spawn
 * environments, interface payloads and Map / Set tables return 16-byte
 * aligned memory. Stack values, fields, fixed
 * arrays and list storage honor any alignment now. */

static unsigned stated_align(uint16_t a) {
    return a == IRON_ALIGN_CACHELINE ? 128u : (unsigned)a;   /* the larger cacheline */
}

static unsigned type_align(const Iron_Type *t, int depth);

static unsigned object_align(const Iron_ObjectDecl *od, int depth) {
    if (!od || depth > 16) return 8;
    unsigned a = stated_align(od->align);
    if (a < 1) a = 1;
    for (int i = 0; i < od->field_count; i++) {
        Iron_Field *f = (Iron_Field *)od->fields[i];
        if (!f) continue;
        Iron_Type *ft = f->resolved_type ? f->resolved_type : f->field_type_cached;
        unsigned fa = type_align(ft, depth + 1);
        if (stated_align(f->align) > fa) fa = stated_align(f->align);
        if (fa > a) a = fa;
    }
    return a;
}

/* Alignment of a value of type t as Iron lays it out (an estimate that is
 * exact for the cases the checks need: scalars and over-aligned objects). */
static unsigned type_align(const Iron_Type *t, int depth) {
    if (!t || depth > 16) return 1;
    switch ((int)t->kind) {
        case IRON_TYPE_BOOL: case IRON_TYPE_INT8: case IRON_TYPE_UINT8: return 1;
        case IRON_TYPE_INT16: case IRON_TYPE_UINT16: return 2;
        case IRON_TYPE_INT32: case IRON_TYPE_UINT32: case IRON_TYPE_FLOAT32: return 4;
        case IRON_TYPE_OBJECT:
            if (t->object.elem) return 8;   /* runtime containers: handles */
            return object_align(t->object.decl, depth);
        case IRON_TYPE_ARRAY:
            return t->array.size >= 0 ? type_align(t->array.elem, depth + 1) : 8;
        case IRON_TYPE_NULLABLE: return type_align(t->nullable.inner, depth + 1);
        case IRON_TYPE_TUPLE: {
            unsigned a = 1;
            for (int i = 0; i < t->tuple.elem_count; i++) {
                unsigned e = type_align(t->tuple.elem_types[i], depth + 1);
                if (e > a) a = e;
            }
            return a;
        }
        default:
            return 8;
    }
}

unsigned iron_natural_alignment(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_SIMD)
        return t->simd.lanes * iron_simd_lane_bits(t->simd.elem->kind) / 8;
    return type_align(t, 0);
}

static bool over_aligned(const Iron_Type *t) { return type_align(t, 0) > 16; }

/* Does a type hold an over-aligned value by value inside storage the
 * runtime allocates (Map / Set entries, enum payloads)? */
static bool over_aligned_in_container(const Iron_Type *t, int depth) {
    if (!t || depth > 16) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_OBJECT:
            if (t->object.elem && t->object.decl && t->object.decl->name &&
                (strcmp(t->object.decl->name, "Map") == 0 || strcmp(t->object.decl->name, "Set") == 0 ||
                 strcmp(t->object.decl->name, "Box") == 0 || strcmp(t->object.decl->name, "Mutex") == 0 ||
                 strcmp(t->object.decl->name, "Channel") == 0 || strcmp(t->object.decl->name, "RWLock") == 0))
                return over_aligned(t->object.elem) || (t->object.elem2 && over_aligned(t->object.elem2));
            return false;
        case IRON_TYPE_ARRAY:    return over_aligned_in_container(t->array.elem, depth + 1);
        case IRON_TYPE_NULLABLE: return over_aligned_in_container(t->nullable.inner, depth + 1);
        case IRON_TYPE_ENUM:
            for (int i = 0; i < t->enu.type_arg_count; i++)
                if (over_aligned(t->enu.type_args[i])) return true;
            return false;
        default:
            return false;
    }
}

static void align_unsupported(Iron_Arena *arena, Iron_DiagList *diags, Iron_Span span,
                              const Iron_Type *t, const char *where) {
    char msg[320];
    snprintf(msg, sizeof(msg),
             "'%s' is aligned above 16 bytes, which %s cannot provide yet",
             iron_type_to_string(t, arena), where);
    iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, span,
                   iron_arena_strdup(arena, msg, strlen(msg)),
                   "keep it on the stack, in a field of a stack value, in a fixed array "
                   "or in a list, or lower its //iron:align to 16");
}

typedef struct { Iron_Arena *arena; Iron_DiagList *diags; } AlignCtx;

static bool align_visit(Iron_Visitor *v, Iron_Node *n) {
    AlignCtx *ac = (AlignCtx *)v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)n;
            for (int i = 0; i < le->capture_count; i++)
                if (le->captures && over_aligned(le->captures[i].type)) {
                    align_unsupported(ac->arena, ac->diags, n->span, le->captures[i].type,
                                      "a closure environment");
                    break;
                }
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)n;
            for (int i = 0; i < ss->capture_count; i++)
                if (ss->captures && over_aligned(ss->captures[i].type)) {
                    align_unsupported(ac->arena, ac->diags, n->span, ss->captures[i].type,
                                      "a spawn environment");
                    break;
                }
            break;
        }
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL: {
            Iron_Type *t = expr_type(n);
            uint16_t a = n->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)n)->align
                                                       : ((Iron_VarDecl *)n)->align;
            if (a && a != IRON_ALIGN_CACHELINE && t && (unsigned)a < type_align(t, 0)) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "//iron:align=%u is below the natural alignment of '%s' (%u)",
                         (unsigned)a, iron_type_to_string(t, ac->arena), type_align(t, 0));
                iron_diag_emit(ac->diags, ac->arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, n->span,
                               iron_arena_strdup(ac->arena, msg, strlen(msg)),
                               "an alignment hint only raises alignment");
            }
            if (t && over_aligned_in_container(t, 0))
                align_unsupported(ac->arena, ac->diags, n->span, t, "this container");
            break;
        }
        default:
            break;
    }
    return true;
}

void iron_align_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    if (!program) return;
    AlignCtx ac = { arena, diags };
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_OBJECT_DECL) {
            Iron_ObjectDecl *od = (Iron_ObjectDecl *)d;
            unsigned natural = 1;
            for (int k = 0; k < od->field_count; k++) {
                Iron_Field *f = (Iron_Field *)od->fields[k];
                if (!f) continue;
                Iron_Type *ft = f->resolved_type ? f->resolved_type : f->field_type_cached;
                unsigned fa = type_align(ft, 0);
                if (f->align && f->align != IRON_ALIGN_CACHELINE && (unsigned)f->align < fa) {
                    char msg[256];
                    snprintf(msg, sizeof(msg),
                             "//iron:align=%u is below the natural alignment of field '%s' (%u)",
                             (unsigned)f->align, f->name ? f->name : "?", fa);
                    iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, f->span,
                                   iron_arena_strdup(arena, msg, strlen(msg)),
                                   "an alignment hint only raises alignment");
                }
                if (stated_align(f->align) > fa) fa = stated_align(f->align);
                if (fa > natural) natural = fa;
                if (ft && over_aligned_in_container(ft, 0))
                    align_unsupported(arena, diags, f->span, ft, "this container");
            }
            if (od->align && od->align != IRON_ALIGN_CACHELINE && (unsigned)od->align < natural) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "//iron:align=%u is below the natural alignment of '%s' (%u)",
                         (unsigned)od->align, od->name ? od->name : "?", natural);
                iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, od->span,
                               iron_arena_strdup(arena, msg, strlen(msg)),
                               "an alignment hint only raises alignment");
            }
            if (od->implements_count > 0 && object_align(od, 0) > 16) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "'%s' is aligned above 16 bytes, which an interface value cannot hold yet",
                         od->name ? od->name : "?");
                iron_diag_emit(diags, arena, IRON_DIAG_ERROR, IRON_ERR_ALIGN_VALUE, od->span,
                               iron_arena_strdup(arena, msg, strlen(msg)),
                               "lower its //iron:align to 16, or do not implement interfaces");
            }
            continue;
        }
        Iron_Node *body = d->kind == IRON_NODE_FUNC_DECL ? ((Iron_FuncDecl *)d)->body
                        : d->kind == IRON_NODE_METHOD_DECL ? ((Iron_MethodDecl *)d)->body : NULL;
        if (!body) continue;
        Iron_Visitor v = { .ctx = &ac, .visit_node = align_visit, .post_visit = NULL };
        iron_ast_walk(body, &v);
    }
}

/* ── The slice in the header of a `for` loop (#2357) ─────────────────────── */

static bool header_slice_place(const Iron_Node *e) {
    for (int depth = 0; e && depth < 32; depth++) {
        if (e->kind == IRON_NODE_IDENT) return true;
        if (e->kind != IRON_NODE_FIELD_ACCESS) return false;
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        /* A `pub` field is read through a getter. */
        if (fa->is_pub_access || fa->is_enum_candidate) return false;
        e = fa->object;
    }
    return false;
}

static bool header_slice_bound(const Iron_Node *e, int depth) {
    if (!e || depth > 16) return false;
    const Iron_Type *t = expr_type((Iron_Node *)e);
    if (!t || t->kind != IRON_TYPE_INT) return false;
    switch ((int)e->kind) {
    case IRON_NODE_INT_LIT:
        return true;
    case IRON_NODE_IDENT:
    case IRON_NODE_FIELD_ACCESS:
        return header_slice_place(e);
    case IRON_NODE_BINARY: {
        const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
        int op = (int)b->op;
        if (op != IRON_TOK_PLUS && op != IRON_TOK_MINUS && op != IRON_TOK_STAR &&
            op != IRON_TOK_SLASH && op != IRON_TOK_PERCENT)
            return false;
        return header_slice_bound(b->left, depth + 1) && header_slice_bound(b->right, depth + 1);
    }
    case IRON_NODE_UNARY: {
        const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
        return (int)u->op == IRON_TOK_MINUS && header_slice_bound(u->operand, depth + 1);
    }
    case IRON_NODE_METHOD_CALL: {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
        if (mc->arg_count != 0 || !header_slice_place(mc->object)) return false;
        const Iron_Type *rt = expr_type(mc->object);
        if (mc->intrinsic == IRON_INTR_VIEW_LEN) return is_view(rt);
        return mc->is_builtin_len && rt && rt->kind == IRON_TYPE_ARRAY;
    }
    default:
        return false;
    }
}

const Iron_MethodCallExpr *iron_for_header_slice(const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    if (mc->intrinsic != IRON_INTR_VIEW_SLICE || mc->arg_count != 2 || !mc->object ||
        !header_slice_bound(mc->args[0], 0) || !header_slice_bound(mc->args[1], 0))
        return NULL;
    return mc;
}
