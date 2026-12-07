/* borrow_structural.c — B3: no structural change while borrowed (#962;
 * docs/plans/2026-12-05-borrow-checker-design.md, "Rules" and "Iterator
 * invalidation").
 *
 * The elements of a growable list are borrowed in two ways, and both last
 * for one construct of the source:
 *
 *   - a `for` loop over the list reads them in place until it is done;
 *   - a call that is given a pointer to an element (`f(&xs[i])`, an element
 *     passed to a `*T` or `var` parameter, a method called on an element)
 *     holds it until it returns. `&xs[i]` is allowed nowhere else (E0330).
 *
 * While either runs the list may not be added to, removed from or
 * replaced: at run time that is the abort `list changed while a pointer to
 * one of its elements is in use`. This file reports the changes that can be
 * seen in the function itself (E0377):
 *
 *   - in the body of the loop, when the list is named by a field path
 *     (`for x in self.items { self.items.push(x) }`). A list named by a
 *     plain binding is E0346 already, on every build, and is left to it;
 *   - in a lambda written as an argument of a call in the loop body, or of
 *     the call that holds the element, when the callee does nothing with
 *     that parameter but call it.
 *
 * A map or a set iterated by a `for` may not lose entries in the same way
 * (`remove`, `clear`, `take`, replacing it).
 *
 * The same list is recognized by its name: a binding followed by fields of
 * objects stored in place. Nothing is assumed about a list reached another
 * way (another `rc` handle, a pointer, an element of a list), and nothing
 * about what a called function does: see call_restructures(). A pointer
 * into the payload of a nullable is followed by the loan model
 * (borrow_loans.c). */

#include "analyzer/borrow.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

#define PLACE_MAX 8

/* A binding and the fields that lead from it to a list. */
typedef struct {
    const Iron_Symbol *root;
    const char        *root_name;
    const char        *path[PLACE_MAX];
    int                depth;
    bool               root_is_handle;   /* the binding is a pointer or an `rc` handle */
} Place;

typedef enum { HOLD_FOR, HOLD_ELEMENT } HoldKind;

typedef struct {
    HoldKind  kind;
    Place     place;
    Iron_Span span;          /* the iterable, or the element */
    bool      is_table;      /* a map or a set */
    bool      plain;         /* a `for` over a plain binding: E0346 sees its body */
    int       lambda_depth;  /* lambdas entered when the hold started */
} Hold;

typedef struct { const Iron_Node *key; Hold value; } ForBody;
typedef struct { const Iron_Node *key; Hold *value; } LambdaHolds;   /* stb_ds array of holds */
typedef struct { const Iron_Node *key; char value; } NodeSet;

typedef struct {
    Iron_BorrowFunc *fn;
    Iron_Program    *program;
    Iron_Arena      *arena;
    Iron_DiagList   *diags;
    Hold            *holds;         /* stb_ds: those in force, innermost last */
    int              barrier;       /* holds below this index are out of sight */
    int             *saved;         /* stb_ds: barriers and counts to restore */
    int              lambda_depth;
    ForBody         *for_bodies;    /* loop body -> the hold it starts */
    LambdaHolds     *inline_lambdas;/* argument lambda -> the holds of its call */
    NodeSet         *reported;
} Structural;

/* ── Types ───────────────────────────────────────────────────────────────── */

static const Iron_Type *expr_type(const Iron_Node *e) {
    switch ((int)e->kind) {
        case IRON_NODE_IDENT: case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX:
        case IRON_NODE_METHOD_CALL: case IRON_NODE_CALL:
            return ((const Iron_ExprNode *)e)->resolved_type;
        default:
            return NULL;
    }
}

/* The type behind a nullable, a pointer or an `rc` handle. */
static const Iron_Type *reached(const Iron_Type *t) {
    for (int i = 0; t && i < 8; i++) {
        if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else break;
    }
    return t;
}

static bool is_growable_list(const Iron_Type *t) {
    t = reached(t);
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0;
}

static bool is_table(const Iron_Type *t) {
    t = reached(t);
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
    return strcmp(t->object.decl->name, "Map") == 0 || strcmp(t->object.decl->name, "Set") == 0;
}

static bool is_handle(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_RC);
}

/* ── Places ──────────────────────────────────────────────────────────────── */

/* `x`, `x.a.b`: a binding and fields of objects stored in place. False for
 * anything else, and for a path that goes through a pointer or an `rc`
 * handle after the first step, which may name another object later. */
static bool place_of(const Iron_Node *e, Place *out) {
    const char *rev[PLACE_MAX];
    int depth = 0;
    while (e && e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        if (!fa->object || !fa->field || depth >= PLACE_MAX) return false;
        const Iron_Type *ot = expr_type(fa->object);
        if (!ot) return false;
        if (fa->object->kind != IRON_NODE_IDENT) {
            while (ot && ot->kind == IRON_TYPE_NULLABLE) ot = ot->nullable.inner;
            if (!ot || ot->kind != IRON_TYPE_OBJECT) return false;
        }
        rev[depth++] = fa->field;
        e = fa->object;
    }
    if (!e || e->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)e;
    if (!id->name) return false;
    if (!id->resolved_sym && strcmp(id->name, "self") != 0) return false;
    out->root = id->resolved_sym;
    out->root_name = id->name;
    out->root_is_handle = is_handle(id->resolved_type);
    out->depth = depth;
    for (int i = 0; i < depth; i++) out->path[i] = rev[depth - 1 - i];
    return true;
}

static bool same_root(const Place *a, const Place *b) {
    if (a->root || b->root) return a->root == b->root;
    return strcmp(a->root_name, b->root_name) == 0;
}

/* `a` is `b` or a place that contains it. */
static bool is_prefix(const Place *a, const Place *b) {
    if (!same_root(a, b) || a->depth > b->depth) return false;
    for (int i = 0; i < a->depth; i++)
        if (strcmp(a->path[i], b->path[i]) != 0) return false;
    return true;
}

static bool same_place(const Place *a, const Place *b) {
    return a->depth == b->depth && is_prefix(a, b);
}

static void place_text(const Place *p, char *buf, size_t size) {
    size_t at = (size_t)snprintf(buf, size, "%s", p->root_name);
    for (int i = 0; i < p->depth && at < size; i++)
        at += (size_t)snprintf(buf + at, size - at, ".%s", p->path[i]);
}

/* The growable list an element expression is read out of: `xs` for
 * `xs[i]`, `xs[i].field`, `xs[i].fixed[0]`. */
static bool element_list(const Iron_Node *e, Place *out) {
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        if (e->kind == IRON_NODE_INDEX) {
            const Iron_Node *obj = ((const Iron_IndexExpr *)e)->object;
            if (obj && is_growable_list(expr_type(obj)) && place_of(obj, out))
                return out->depth == 0 || !is_handle(expr_type(obj));
            e = obj;
        } else {
            e = ((const Iron_FieldAccess *)e)->object;
        }
    }
    return false;
}

/* ── Callees ─────────────────────────────────────────────────────────────── */

/* The declaration a call runs, when it can be told from the call alone:
 * a named function, or a method of an object type. `params` receives its
 * parameters. NULL for a function value, an interface method, a built-in. */
static const Iron_Node *callee_decl(Structural *c, const Iron_Node *call, Iron_Node ***params,
                                    int *param_count) {
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        if (ce->desugared || !ce->callee || ce->callee->kind != IRON_NODE_IDENT) return NULL;
        const Iron_Symbol *sym = ((const Iron_Ident *)ce->callee)->resolved_sym;
        if (!sym || sym->sym_kind != IRON_SYM_FUNCTION || !sym->decl_node ||
            sym->decl_node->kind != IRON_NODE_FUNC_DECL)
            return NULL;
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)sym->decl_node;
        if (!fd->body || fd->param_count != ce->arg_count) return NULL;
        *params = fd->params;
        *param_count = fd->param_count;
        return sym->decl_node;
    }
    if (call->kind != IRON_NODE_METHOD_CALL || !c->program) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    if (!mc->object || !mc->method) return NULL;
    const Iron_Type *rt = reached(expr_type(mc->object));
    if (!rt || rt->kind != IRON_TYPE_OBJECT || !rt->object.decl || !rt->object.decl->name)
        return NULL;
    const char *type_name = rt->object.decl->name;
    const Iron_Node *found = NULL;
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = c->program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        if (!md->type_name || !md->method_name || strcmp(md->type_name, type_name) != 0 ||
            strcmp(md->method_name, mc->method) != 0)
            continue;
        if (found) return NULL;     /* more than one: not told apart here */
        found = d;
    }
    if (!found) return NULL;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)found;
    if (!md->body) return NULL;
    /* The receiver is the first parameter of a method that has one. */
    int skip = 0;
    if (md->param_count == mc->arg_count + 1 && md->params[0] &&
        md->params[0]->kind == IRON_NODE_PARAM && ((const Iron_Param *)md->params[0])->name &&
        strcmp(((const Iron_Param *)md->params[0])->name, "self") == 0)
        skip = 1;
    if (md->param_count != mc->arg_count + skip) return NULL;
    *params = md->params + skip;
    *param_count = md->param_count - skip;
    return found;
}

typedef struct {
    const Iron_Node *param;
    NodeSet         *callees;   /* identifiers that are the callee of a call */
    int              nested;    /* lambdas and spawns entered */
    bool             other_use;
} OnlyCalled;

static bool only_called_visit(Iron_Visitor *v, Iron_Node *n) {
    OnlyCalled *x = (OnlyCalled *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->nested++;
    if (n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        if (ce->callee && ce->callee->kind == IRON_NODE_IDENT)
            hmput(x->callees, (const Iron_Node *)ce->callee, 1);
    } else if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym && sym->decl_node == x->param &&
            (x->nested > 0 || hmgeti(x->callees, (const Iron_Node *)n) < 0))
            x->other_use = true;
    }
    return !x->other_use;
}

static void only_called_leave(Iron_Visitor *v, Iron_Node *n) {
    OnlyCalled *x = (OnlyCalled *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->nested--;
}

/* Does the callee do nothing with this parameter but call it, in its own
 * body? Then a lambda passed for it runs during the call and not after. */
bool iron_borrow_param_only_called(const Iron_Node *decl, const Iron_Node *param) {
    Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->body
                                                        : ((const Iron_MethodDecl *)decl)->body;
    if (!body || !param || param->kind != IRON_NODE_PARAM) return false;
    OnlyCalled x = { param, NULL, 0, false };
    Iron_Visitor v = { &x, only_called_visit, only_called_leave };
    iron_ast_walk(body, &v);
    hmfree(x.callees);
    return !x.other_use;
}

/* What a called function does to a list it can reach is its summary's
 * `restructures` fact (#964). Until summaries are applied here the answer
 * is the default of the specification, "it restructures nothing", so a
 * change made by a callee (a helper given the list by `var`, a method of
 * the object that owns it, another `rc` handle) is not reported. This is
 * the one place to connect it: called for every call made while `hold` is
 * in force. */
static bool call_restructures(Structural *c, const Iron_Node *call, const Hold *hold) {
    (void)c; (void)call; (void)hold;
    return false;
}

/* ── Reports ─────────────────────────────────────────────────────────────── */

static void report(Structural *c, const Iron_Node *at, const Hold *hold, const char *what) {
    if (hmgeti(c->reported, at) >= 0) return;
    hmput(c->reported, at, 1);
    char name[160], msg[320];
    place_text(&hold->place, name, sizeof(name));
    const char *thing = hold->is_table ? "the map or set" : "list";
    if (hold->kind == HOLD_FOR) {
        snprintf(msg, sizeof(msg), "cannot %s %s `%s` while a `for` loop over it is running",
                 what, thing, name);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at->span, msg, NULL,
            hold->span, "iterated here",
            "collect the changes and apply them after the loop, or loop over a `copy()` of it"
            " or over indices with `while`");
    } else {
        snprintf(msg, sizeof(msg),
                 "cannot %s list `%s` while a pointer to one of its elements is in use", what,
                 name);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at->span, msg, NULL,
            hold->span, "this element is borrowed until the call returns",
            "make the change before or after the call, or pass a copy of the element");
    }
}

/* A change of `place` was reached: is it held? `direct` when E0346 looks
 * at this kind of change. */
static void changed(Structural *c, const Iron_Node *at, const Place *place, bool replaced,
                    bool table, const char *what) {
    for (int i = (int)arrlen(c->holds) - 1; i >= c->barrier; i--) {
        const Hold *h = &c->holds[i];
        if (replaced ? !is_prefix(place, &h->place) : !same_place(place, &h->place)) continue;
        if (!replaced && h->is_table != table) continue;
        /* The body of a loop over a plain binding is E0346's. */
        if (h->kind == HOLD_FOR && h->plain && !h->is_table && place->depth == 0 &&
            c->lambda_depth == h->lambda_depth)
            continue;
        report(c, at, h, what);
        return;
    }
}

/* ── The walk ────────────────────────────────────────────────────────────── */

typedef struct { const Iron_Symbol *sym; bool found; } AssignedCtx;

static bool assigned_visit(Iron_Visitor *v, Iron_Node *n) {
    AssignedCtx *x = (AssignedCtx *)v->ctx;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *t = ((const Iron_AssignStmt *)n)->target;
        if (t && t->kind == IRON_NODE_IDENT && ((const Iron_Ident *)t)->resolved_sym == x->sym)
            x->found = true;
    }
    return !x->found;
}

/* A handle that is pointed elsewhere under the hold names another list
 * from then on: such a hold is not started. */
static bool root_is_stable(const Place *place, Iron_Node *within) {
    if (!place->root || !place->root_is_handle) return true;
    AssignedCtx x = { place->root, false };
    Iron_Visitor v = { &x, assigned_visit, NULL };
    iron_ast_walk(within, &v);
    return !x.found;
}

static void start_for(Structural *c, Iron_ForStmt *fs) {
    if (fs->is_comptime || !fs->iterable || !fs->body) return;
    const Iron_Type *t = expr_type(fs->iterable);
    bool table = is_table(t);
    if (!table && !is_growable_list(t)) return;
    Hold h;
    memset(&h, 0, sizeof(h));
    if (!place_of(fs->iterable, &h.place)) return;
    /* An `rc` list in a field: the field may be given another list. */
    if (h.place.depth > 0 && is_handle(t)) return;
    if (!root_is_stable(&h.place, fs->body)) return;
    h.kind = HOLD_FOR;
    h.span = fs->iterable->span;
    h.is_table = table;
    h.plain = h.place.depth == 0;
    hmput(c->for_bodies, (const Iron_Node *)fs->body, h);
}

/* The holds a call gives to the lambdas written as its arguments: every
 * `for` hold in force, and the elements this call borrows. */
static void start_call(Structural *c, Iron_Node *call) {
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver = NULL;
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        if (ce->desugared) return;
        args = ce->args;
        arg_count = ce->arg_count;
    } else {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        args = mc->args;
        arg_count = mc->arg_count;
        receiver = mc->object;
    }
    for (int i = (int)arrlen(c->holds) - 1; i >= c->barrier; i--)
        if (call_restructures(c, call, &c->holds[i])) {
            report(c, call, &c->holds[i], "change");
            break;
        }
    bool any_lambda = false;
    for (int i = 0; i < arg_count; i++)
        if (args[i] && args[i]->kind == IRON_NODE_LAMBDA) any_lambda = true;
    if (!any_lambda) return;

    Iron_Node **params = NULL;
    int param_count = 0;
    const Iron_Node *decl = callee_decl(c, call, &params, &param_count);
    if (!decl) return;      /* what it does with a lambda is not known */

    Hold *elements = NULL;
    Hold h;
    memset(&h, 0, sizeof(h));
    h.kind = HOLD_ELEMENT;
    h.lambda_depth = c->lambda_depth;
    if (receiver && element_list(receiver, &h.place)) {
        h.span = receiver->span;
        arrput(elements, h);
    }
    for (int i = 0; i < arg_count; i++) {
        const Iron_Node *a = args[i];
        if (!a) continue;
        const Iron_Node *place = NULL;
        if (a->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)a)->op == (Iron_OpKind)IRON_TOK_AMP) {
            place = ((const Iron_UnaryExpr *)a)->operand;
        } else if (a->kind == IRON_NODE_INDEX || a->kind == IRON_NODE_FIELD_ACCESS) {
            const Iron_Param *p = params[i] && params[i]->kind == IRON_NODE_PARAM
                                      ? (const Iron_Param *)params[i] : NULL;
            const Iron_Type *pt = p ? p->resolved_type : NULL;
            while (pt && pt->kind == IRON_TYPE_NULLABLE) pt = pt->nullable.inner;
            if (p && (p->is_var || (pt && pt->kind == IRON_TYPE_PTR))) place = a;
        }
        if (place && element_list(place, &h.place)) {
            h.span = a->span;
            arrput(elements, h);
        }
    }
    for (int i = 0; i < arg_count; i++) {
        if (!args[i] || args[i]->kind != IRON_NODE_LAMBDA) continue;
        if (!iron_borrow_param_only_called(decl, params[i])) continue;
        Hold *given = NULL;
        Iron_Node *body = ((Iron_LambdaExpr *)args[i])->body;
        for (int k = 0; k < (int)arrlen(elements); k++)
            if (body && root_is_stable(&elements[k].place, body)) arrput(given, elements[k]);
        /* Present even when empty: the lambda runs during the call, so the
         * loops around the call are still running in it. */
        hmput(c->inline_lambdas, (const Iron_Node *)args[i], given);
    }
    arrfree(elements);
}

static bool is_change(const char *m, bool table) {
    if (strcmp(m, "remove") == 0 || strcmp(m, "clear") == 0 || strcmp(m, "take") == 0) return true;
    /* `put` and `add` on a key that is present change no entry. */
    if (table) return false;
    return strcmp(m, "push") == 0 || strcmp(m, "pop") == 0 || strcmp(m, "insert") == 0;
}

static bool walk_visit(Iron_Visitor *v, Iron_Node *n) {
    Structural *c = (Structural *)v->ctx;
    ptrdiff_t slot = hmgeti(c->for_bodies, (const Iron_Node *)n);
    if (slot >= 0) {
        Hold h = c->for_bodies[slot].value;
        h.lambda_depth = c->lambda_depth;
        arrput(c->holds, h);
    }
    switch ((int)n->kind) {
        case IRON_NODE_FOR:
            start_for(c, (Iron_ForStmt *)n);
            break;
        case IRON_NODE_LAMBDA: {
            arrput(c->saved, c->barrier);
            arrput(c->saved, (int)arrlen(c->holds));
            ptrdiff_t at = hmgeti(c->inline_lambdas, (const Iron_Node *)n);
            if (at >= 0) {
                Hold *given = c->inline_lambdas[at].value;
                for (int i = 0; i < (int)arrlen(given); i++) arrput(c->holds, given[i]);
            } else {
                /* It runs at a time this pass does not follow. */
                c->barrier = (int)arrlen(c->holds);
            }
            c->lambda_depth++;
            break;
        }
        case IRON_NODE_SPAWN:
            arrput(c->saved, c->barrier);
            arrput(c->saved, (int)arrlen(c->holds));
            c->barrier = (int)arrlen(c->holds);
            c->lambda_depth++;
            break;
        case IRON_NODE_CALL:
            start_call(c, n);
            break;
        case IRON_NODE_METHOD_CALL: {
            start_call(c, n);
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
            if (!mc->object || !mc->method || (int)arrlen(c->holds) <= c->barrier) break;
            const Iron_Type *t = expr_type(mc->object);
            bool table = is_table(t);
            if ((!table && !is_growable_list(t)) || !is_change(mc->method, table)) break;
            Place place;
            if (!place_of(mc->object, &place)) break;
            changed(c, n, &place, false, table,
                    strcmp(mc->method, "push") == 0 || strcmp(mc->method, "insert") == 0
                        ? "add to" : "remove from");
            break;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
            if (!as->target || as->op != IRON_TOK_ASSIGN || (int)arrlen(c->holds) <= c->barrier)
                break;
            Place place;
            if (!place_of(as->target, &place)) break;
            /* Pointing a handle elsewhere replaces no list. */
            if (is_handle(expr_type(as->target))) break;
            changed(c, n, &place, true, false, "replace");
            break;
        }
        default:
            break;
    }
    return true;
}

static void walk_leave(Iron_Visitor *v, Iron_Node *n) {
    Structural *c = (Structural *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) {
        int count = arrpop(c->saved);
        c->barrier = arrpop(c->saved);
        arrsetlen(c->holds, count);
        c->lambda_depth--;
    }
    if (hmgeti(c->for_bodies, (const Iron_Node *)n) >= 0 && arrlen(c->holds) > 0)
        (void)arrpop(c->holds);
}

void iron_borrow_rule_structural(Iron_BorrowFunc *fn, Iron_Program *program, Iron_Arena *arena,
                                 Iron_DiagList *diags) {
    if (!fn || !fn->decl || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    Iron_Node *root = (Iron_Node *)fn->decl;
    if (root->kind != IRON_NODE_FUNC_DECL && root->kind != IRON_NODE_METHOD_DECL) return;

    Structural c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.program = program;
    c.arena = arena;
    c.diags = diags;
    Iron_Visitor v = { &c, walk_visit, walk_leave };
    iron_ast_walk(root, &v);

    for (int i = 0; i < (int)hmlen(c.inline_lambdas); i++) arrfree(c.inline_lambdas[i].value);
    hmfree(c.inline_lambdas);
    hmfree(c.for_bodies);
    hmfree(c.reported);
    arrfree(c.holds);
    arrfree(c.saved);
}
