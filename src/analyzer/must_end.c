/* A value that has to be ended by a call (#3332). See must_end.h.
 *
 * Two readings of each body. The first looks at every call by itself, with
 * what stands around it: a value of a marked type that no name holds, and a
 * result of the ending method that is thrown away where it is made. The
 * second follows the local bindings along every path, with the flow engine
 * of the borrow checker (borrow_flow.h, which needs nothing else of it):
 *
 *   - a binding of a marked type is open, ended or moved. Leaving its block
 *     while it is open, or giving it another value then, is E0315; naming it
 *     after it was ended is E0317. A path that joins others keeps what each
 *     of them may have done;
 *   - a binding that is given the result of the ending method is unread
 *     until something names it. Leaving its block or giving it another value
 *     while it is unread is E0316.
 *
 * Only the code that owns the value ends it: a parameter is the caller's,
 * and a closure or a task runs at a time this function does not know, so the
 * method is not called on either (E0317). That is what makes it enough to
 * follow each binding in the body that declares it. */
#include "analyzer/must_end.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/scope.h"
#include "analyzer/stdlib_reach.h"
#include "analyzer/typecheck.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>

enum { OPEN = 1, ENDED = 2, MOVED = 4, UNREAD = 8 };

typedef struct { const Iron_Node *key; bool value; } NodeSet;

typedef struct {
    Iron_Arena          *arena;
    Iron_DiagList       *diags;
    const _Atomic bool  *cancel;
    Iron_MethodDecl    **enders;      /* stb_ds: the marked methods */
    /* The body that is read. */
    const Iron_Node    **parents;     /* stb_ds stack */
    Iron_Node          **closures;    /* stb_ds: read as bodies of their own */
    NodeSet             *results;     /* declarations given a result of an ending method */
    bool                 involved;    /* the body has something to follow */
    bool                 broken;      /* a part of it did not parse */
    Iron_FlowBindings   *table;
    int                  count;
    const Iron_Node    **ended_at;    /* per binding */
    const Iron_Node     *last;        /* the last thing evaluated */
} Must;

/* ── Types ───────────────────────────────────────────────────────────────── */

static Iron_Type *type_of(const Iron_Node *n) {
    if (!n) return NULL;
    switch ((int)n->kind) {
        case IRON_NODE_IDENT: case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL:
        case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX: case IRON_NODE_CONSTRUCT:
        case IRON_NODE_HEAP: case IRON_NODE_UNARY: case IRON_NODE_AWAIT:
            return ((const Iron_ExprNode *)n)->resolved_type;
        default:
            return NULL;
    }
}

static const Iron_MethodDecl *ender_named(const Must *m, const char *type_name) {
    for (ptrdiff_t i = 0; type_name && i < arrlen(m->enders); i++)
        if (strcmp(m->enders[i]->type_name, type_name) == 0) return m->enders[i];
    return NULL;
}

/* The method that ends a value of exactly this type, or NULL. */
static const Iron_MethodDecl *ender_of(const Must *m, const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) return NULL;
    return ender_named(m, t->object.decl->name);
}

/* The same for a value of this type that lies in a value of type `t`. */
static const Iron_MethodDecl *ender_inside(const Must *m, const Iron_Type *t, int depth) {
    if (!t || depth > 12) return NULL;
    const Iron_MethodDecl *e = ender_of(m, t);
    if (e) return e;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return ender_inside(m, t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:    return ender_inside(m, t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; !e && i < t->tuple.elem_count; i++)
                e = ender_inside(m, t->tuple.elem_types[i], depth + 1);
            return e;
        case IRON_TYPE_ENUM:
            for (int i = 0; !e && i < t->enu.type_arg_count; i++)
                e = ender_inside(m, t->enu.type_args[i], depth + 1);
            return e;
        case IRON_TYPE_OBJECT: {
            e = ender_inside(m, t->object.elem, depth + 1);
            if (!e) e = ender_inside(m, t->object.elem2, depth + 1);
            const Iron_ObjectDecl *od = t->object.decl;
            for (int i = 0; !e && od && i < od->field_count; i++) {
                const Iron_Field *fd = (const Iron_Field *)od->fields[i];
                if (fd && fd->kind == IRON_NODE_FIELD) e = ender_inside(m, fd->resolved_type, depth + 1);
            }
            return e;
        }
        default: return NULL;
    }
}

/* `x.finish()`: the marked method it calls, or NULL. */
static const Iron_MethodDecl *ending_call(const Must *m, const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    const Iron_Type *t = type_of(mc->object);
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_PTR))
        t = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner
          : t->kind == IRON_TYPE_RC ? t->rc.inner : t->ptr.pointee;
    const Iron_MethodDecl *e = ender_of(m, t);
    return e && mc->method && strcmp(mc->method, e->method_name) == 0 ? e : NULL;
}

/* The ending call at the root of `x.finish()`, `x.finish().is_ok()` and the
 * like: an expression that says what the call returned. `expect` stops the
 * program on an error, so nothing is lost behind it. */
static const Iron_MethodDecl *result_of_ending(const Must *m, const Iron_Node *n) {
    /* (A method of a Result is a call of a library function by now.) */
    while (n && n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        const char *method = ce->callee && ce->callee->kind == IRON_NODE_IDENT
                                 ? ((const Iron_Ident *)ce->callee)->result_method : NULL;
        if (!method || strcmp(method, "expect") == 0 || ce->arg_count < 1) return NULL;
        n = ce->args[0];
    }
    return ending_call(m, n);
}

/* ── Reports ─────────────────────────────────────────────────────────────── */

static bool same_place(Iron_Span a, Iron_Span b) {
    return a.line == b.line && a.col == b.col &&
           (a.filename == b.filename || (a.filename && b.filename && strcmp(a.filename, b.filename) == 0));
}

/* Once for a place: the instances of a generic function share it. */
static void report(Must *m, int code, Iron_Span span, const Iron_Node *other, const char *other_label,
                   const char *msg, const char *help) {
    for (int i = 0; i < m->diags->count; i++)
        if (m->diags->items[i].code == code && same_place(m->diags->items[i].span, span)) return;
    msg = iron_arena_strdup(m->arena, msg, strlen(msg));
    help = iron_arena_strdup(m->arena, help, strlen(help));
    /* The warning about any lost Result (W0620) offers `val _ =`, which is no
     * way out here: this error takes its place. */
    for (int i = 0; code == IRON_ERR_MUST_END_RESULT && i < m->diags->count; i++) {
        Iron_Diagnostic *d = &m->diags->items[i];
        if (d->code != IRON_WARN_RESULT_DISCARDED || d->level != IRON_DIAG_WARNING || !same_place(d->span, span))
            continue;
        d->level = IRON_DIAG_ERROR;
        d->code = code;
        d->message = msg;
        d->suggestion = help;
        m->diags->warning_count--;
        m->diags->error_count++;
        return;
    }
    if (other)
        iron_diag_emit_labeled(m->diags, m->arena, IRON_DIAG_ERROR, code, span, msg, NULL,
                               other->span, other_label, NULL, help);
    else
        iron_diag_emit(m->diags, m->arena, IRON_DIAG_ERROR, code, span, msg, help);
}

static void report_unheld(Must *m, const Iron_MethodDecl *e, const Iron_Node *at) {
    char msg[320], help[320];
    snprintf(msg, sizeof(msg),
             "this '%s' ends here without '%s()': an error it has not reported would go unnoticed",
             e->type_name, e->method_name);
    snprintf(help, sizeof(help), "bind it to a variable, and call '%s()' on that when it is done with",
             e->method_name);
    report(m, IRON_ERR_MUST_END_OPEN, at->span, NULL, NULL, msg, help);
}

static void report_unused(Must *m, const Iron_MethodDecl *e, Iron_Span span, const char *name) {
    char msg[320], help[320];
    if (name)
        snprintf(msg, sizeof(msg),
                 "'%s' holds the result of '%s()' and is not read on every way from here: it is the "
                 "only place where an error of the '%s' is reported",
                 name, e->method_name, e->type_name);
    else
        snprintf(msg, sizeof(msg),
                 "the result of '%s()' is not used: it is the only place where an error of the '%s' "
                 "is reported", e->method_name, e->type_name);
    snprintf(help, sizeof(help), "handle it with `match`, `try` or `.expect(message)`, or return it");
    report(m, IRON_ERR_MUST_END_RESULT, span, NULL, NULL, msg, help);
}

/* ── Each call by itself ─────────────────────────────────────────────────── */

static const Iron_Node *parent_at(const Must *m, ptrdiff_t up) {
    ptrdiff_t at = arrlen(m->parents) - 1 - up;
    return at >= 0 ? m->parents[at] : NULL;
}

/* `n`, with `p` around it, stands where its value is dropped: a statement,
 * a deferred expression, the arm of a `match` that gives no value, or
 * `val _ = n`. */
static bool dropped_there(const Iron_Node *n, const Iron_Node *p) {
    if (!p) return false;
    switch ((int)p->kind) {
        case IRON_NODE_BLOCK: return true;
        case IRON_NODE_DEFER: return ((const Iron_DeferStmt *)p)->expr == n;
        case IRON_NODE_MATCH_CASE: return ((const Iron_MatchCase *)p)->body == n;
        case IRON_NODE_MATCH: return ((const Iron_MatchStmt *)p)->else_body == n;
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *vd = (const Iron_ValDecl *)p;
            return vd->binding_count == 0 && vd->name && strcmp(vd->name, "_") == 0;
        }
        default: return false;
    }
}

/* A call that gives a value of a marked type: does what is around it only
 * borrow the value, so that it ends with the statement? */
static bool lent_there(const Iron_Node *n, const Iron_Node *p) {
    if (!p) return false;
    if (p->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)p;
        if (mc->object == n) return true;
        /* The methods of the library's containers keep what they are given;
         * a parameter of a program's own method borrows it. */
        const Iron_Type *t = type_of(mc->object);
        return !mc->intrinsic && t && t->kind == IRON_TYPE_OBJECT && t->object.decl &&
               iron_stdlib_origin_classify(t->object.decl->span.filename) != 1;
    }
    if (p->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)p;
        if (!ce->callee || ce->callee->kind != IRON_NODE_IDENT) return true;
        const Iron_Symbol *sym = ((const Iron_Ident *)ce->callee)->resolved_sym;
        return !sym || sym->sym_kind != IRON_SYM_TYPE;
    }
    return p->kind == IRON_NODE_FIELD_ACCESS;
}

static bool local_decl(const Iron_Node *d) {
    return d && (d->kind == IRON_NODE_VAL_DECL ? !((const Iron_ValDecl *)d)->is_global
               : d->kind == IRON_NODE_VAR_DECL ? !((const Iron_VarDecl *)d)->is_global : false);
}

static void look_at(Must *m, Iron_Node *n) {
    const Iron_Node *p = parent_at(m, 0);
    switch ((int)n->kind) {
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodDecl *e = ender_of(m, type_of(n));
            if (e) {
                m->involved = true;
                const Iron_MethodDecl *ends = p ? ending_call(m, p) : NULL;
                if (!(ends && ((const Iron_MethodCallExpr *)p)->object == n) &&
                    (dropped_there(n, p) || lent_there(n, p)))
                    report_unheld(m, e, n);
            }
            if ((e = ending_call(m, n)) != NULL) m->involved = true;
            if ((e = result_of_ending(m, n)) != NULL && dropped_there(n, p))
                report_unused(m, e, n->span, NULL);
            break;
        }
        case IRON_NODE_IDENT: {
            /* `val _ = e` and `e` as a statement look at nothing. */
            const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (d && hmgeti(m->results, d) >= 0 && dropped_there(n, p))
                for (ptrdiff_t i = 0; i < arrlen(m->enders); i++) {
                    report_unused(m, m->enders[i], n->span, NULL);
                    break;
                }
            break;
        }
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL: {
            const Iron_ValDecl *vl = n->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)n : NULL;
            const Iron_VarDecl *vr = vl ? NULL : (const Iron_VarDecl *)n;
            const Iron_Type *t = vl ? vl->declared_type : vr->declared_type;
            if (ender_inside(m, t, 0)) m->involved = true;
            if (result_of_ending(m, vl ? vl->init : vr->init)) hmput(m->results, (const Iron_Node *)n, true);
            break;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
            if (as->target && as->target->kind == IRON_NODE_IDENT && result_of_ending(m, as->value)) {
                const Iron_Symbol *sym = ((const Iron_Ident *)as->target)->resolved_sym;
                if (sym && local_decl(sym->decl_node)) hmput(m->results, (const Iron_Node *)sym->decl_node, true);
            }
            break;
        }
        case IRON_NODE_HEAP: {
            const Iron_MethodDecl *e = ender_inside(m, type_of(n), 0);
            if (!e) break;
            char msg[320];
            snprintf(msg, sizeof(msg),
                     "a value that holds a '%s' cannot be made with `heap`: without a `free` it would "
                     "never end, and a missing '%s()' would go unnoticed", e->type_name, e->method_name);
            report(m, IRON_ERR_MUST_END_OPEN, n->span, NULL, NULL, msg,
                   "keep it in a local, or share it with `shared`");
            break;
        }
        case IRON_NODE_LEAK: {
            const Iron_MethodDecl *e = ender_inside(m, type_of(((const Iron_LeakStmt *)n)->expr), 0);
            if (!e) break;
            char msg[320];
            snprintf(msg, sizeof(msg), "a value that holds a '%s' cannot be leaked: a missing '%s()' "
                     "would go unnoticed", e->type_name, e->method_name);
            report(m, IRON_ERR_MUST_END_OPEN, n->span, NULL, NULL, msg, "end it instead");
            break;
        }
        case IRON_NODE_LAMBDA:
        case IRON_NODE_SPAWN:
            arrput(m->closures, n);
            break;
        case IRON_NODE_FOR:
            if (((const Iron_ForStmt *)n)->is_parallel) arrput(m->closures, n);
            break;
        case IRON_NODE_ERROR:
            m->broken = true;
            break;
        default:
            break;
    }
}

static bool look_visit(Iron_Visitor *v, Iron_Node *n) {
    Must *m = (Must *)v->ctx;
    look_at(m, n);
    arrput(m->parents, n);
    return true;
}
static void look_leave(Iron_Visitor *v, Iron_Node *n) {
    Must *m = (Must *)v->ctx;
    (void)n;
    if (arrlen(m->parents) > 0) (void)arrpop(m->parents);
}

/* ── Along the paths ─────────────────────────────────────────────────────── */

static Must *must(Iron_Flow *f) { return (Must *)iron_flow_ctx(f); }

static void st_init(Iron_Flow *f, void *s) { memset(s, 0, (size_t)must(f)->count + 1); }
static void st_copy(Iron_Flow *f, void *dst, const void *src) { memcpy(dst, src, (size_t)must(f)->count + 1); }
static bool st_join(Iron_Flow *f, void *dst, const void *src) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    bool changed = false;
    for (int i = 0; i < must(f)->count; i++) {
        if ((d[i] | s[i]) != d[i]) changed = true;
        d[i] |= s[i];
    }
    return changed;
}

static int index_of(const Must *m, const Iron_Node *n) {
    return n && n->kind == IRON_NODE_IDENT
               ? iron_flow_binding_index(m->table, iron_flow_ident_binding(n)) : -1;
}

/* The type of a local that this pass follows, by the name it declares. */
static const Iron_Type *followed_type(Iron_FlowBinding b) {
    if (b.decl->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)b.decl)->declared_type;
    if (b.decl->kind != IRON_NODE_VAL_DECL) return NULL;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)b.decl;
    if (vd->binding_count == 0) return vd->declared_type;
    const Iron_Type *t = vd->declared_type;
    for (int i = 0; t && t->kind == IRON_TYPE_TUPLE && i < vd->binding_count && i < t->tuple.elem_count; i++)
        if (vd->binding_names[i] && strcmp(vd->binding_names[i], b.name) == 0) return t->tuple.elem_types[i];
    return NULL;
}

static void on_declare(Iron_Flow *f, void *state, Iron_FlowBinding b, const Iron_Node *init) {
    Must *m = must(f);
    int i = iron_flow_binding_index(m->table, b);
    if (i < 0) return;
    uint8_t *s = (uint8_t *)state;
    s[i] = 0;
    if (!init || strcmp(b.name, "_") == 0) return; /* (look_at() has seen those) */
    if (ender_of(m, followed_type(b))) s[i] = OPEN;
    else if (result_of_ending(m, init)) s[i] = UNREAD;
}

static Iron_Span name_span(const Iron_Node *decl, const char *name) {
    Iron_Span s = decl->span;
    if (name && (decl->kind == IRON_NODE_VAL_DECL || decl->kind == IRON_NODE_VAR_DECL)) {
        s.end_line = s.line;
        s.end_col = s.col + 3 + (uint32_t)strlen(name);
    }
    return s;
}

static void read_binding(Iron_Flow *f, uint8_t *s, int i, const Iron_Node *at) {
    Must *m = must(f);
    if (i < 0) return;
    if ((s[i] & ENDED) && iron_flow_final(f)) {
        Iron_FlowBinding b = iron_flow_binding_at(m->table, i);
        const Iron_MethodDecl *e = ender_of(m, followed_type(b));
        if (e) {
            char msg[320], help[320];
            snprintf(msg, sizeof(msg), "'%s' is used after '%s()' ended it%s", b.name, e->method_name,
                     s[i] & (OPEN | MOVED) ? " on some of the ways here" : "");
            snprintf(help, sizeof(help), "call '%s()' after the last use", e->method_name);
            report(m, IRON_ERR_MUST_END_AFTER, at->span, m->ended_at[i], "ended here", msg, help);
        }
    }
    s[i] &= (uint8_t)~UNREAD;
}

/* `method` is called on something other than a local of this body. */
static void ends_what_is_not_its_own(Must *m, const Iron_MethodDecl *e, const Iron_Node *at,
                                     const Iron_Node *obj) {
    const Iron_Node *d = NULL;
    const char *name = "self";
    if (obj->kind == IRON_NODE_IDENT) {
        const Iron_Ident *id = (const Iron_Ident *)obj;
        name = id->name;
        d = id->resolved_sym ? id->resolved_sym->decl_node : NULL;
        bool self = name && strcmp(name, "self") == 0;
        bool param = d && d->kind == IRON_NODE_PARAM;
        bool captured = local_decl(d) && index_of(m, obj) < 0;
        if (!self && !param && !captured) return;
        char msg[320], help[320];
        snprintf(msg, sizeof(msg),
                 captured ? "'%s()' cannot end '%s' here: a closure or a task does not own what it captures"
                          : "'%s()' cannot end '%s' here: a parameter is lent by the caller, which still "
                            "has to end it",
                 e->method_name, name);
        snprintf(help, sizeof(help), "call '%s()' in the function that made the '%s'", e->method_name,
                 e->type_name);
        report(m, IRON_ERR_MUST_END_AFTER, at->span, NULL, NULL, msg, help);
    }
}

static void on_expr(Iron_Flow *f, void *state, Iron_Node *n) {
    Must *m = must(f);
    uint8_t *s = (uint8_t *)state;
    m->last = n;
    if (n->kind == IRON_NODE_IDENT) {
        read_binding(f, s, index_of(m, n), n);
        return;
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    int i = index_of(m, mc->object);
    const Iron_MethodDecl *e = ending_call(m, n);
    if (e) {
        if (i >= 0 && followed_type(iron_flow_binding_at(m->table, i))) {
            if (ender_of(m, followed_type(iron_flow_binding_at(m->table, i)))) {
                s[i] = ENDED;
                m->ended_at[i] = n;
            }
        } else if (iron_flow_final(f)) {
            ends_what_is_not_its_own(m, e, n, mc->object);
        }
    } else if (i >= 0 && mc->moves_binding && (s[i] & (OPEN | ENDED | MOVED))) {
        s[i] = MOVED;
    }
}

static void left_open(Iron_Flow *f, int i, const Iron_Node *at, const char *label, bool replaced) {
    Must *m = must(f);
    Iron_FlowBinding b = iron_flow_binding_at(m->table, i);
    const Iron_MethodDecl *e = ender_of(m, followed_type(b));
    if (!e || !iron_flow_final(f)) return;
    char msg[320], help[320];
    snprintf(msg, sizeof(msg),
             replaced ? "'%s' is given another '%s' before '%s()' ended the one it holds: an error that "
                        "one has not reported would go unnoticed"
                      : "'%s' (a '%s') can end without '%s()': an error it has not reported would go "
                        "unnoticed",
             b.name, e->type_name, e->method_name);
    snprintf(help, sizeof(help), "call '%s()' on every way out, `return`, `break` and `try` included, and "
             "use its result", e->method_name);
    if (replaced) report(m, IRON_ERR_MUST_END_OPEN, at->span, b.decl, "declared here", msg, help);
    else report(m, IRON_ERR_MUST_END_OPEN, name_span(b.decl, b.name), at, label, msg, help);
}

static void left_unread(Iron_Flow *f, int i) {
    Must *m = must(f);
    if (!iron_flow_final(f)) return;
    Iron_FlowBinding b = iron_flow_binding_at(m->table, i);
    report_unused(m, m->enders[0], name_span(b.decl, b.name), b.name);
}

static void on_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    Must *m = must(f);
    uint8_t *s = (uint8_t *)state;
    m->last = n;
    if (n->kind == IRON_NODE_RETURN) {
        int i = index_of(m, ((const Iron_ReturnStmt *)n)->value);
        if (i >= 0 && (s[i] & (OPEN | ENDED | MOVED))) s[i] = MOVED;
        return;
    }
    if (n->kind != IRON_NODE_ASSIGN) return;
    const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
    int i = index_of(m, as->target);
    if (i < 0 || as->op != (Iron_OpKind)IRON_TOK_ASSIGN) return;
    if (ender_of(m, followed_type(iron_flow_binding_at(m->table, i)))) {
        if (s[i] & OPEN) left_open(f, i, n, NULL, true);
        s[i] = OPEN;
        return;
    }
    if (s[i] & UNREAD) left_unread(f, i);
    s[i] = result_of_ending(m, as->value) ? UNREAD : 0;
}

static void on_scope_exit(Iron_Flow *f, void *state, const Iron_Node *scope,
                          const Iron_FlowBinding *locals, int count, Iron_FlowExitKind kind) {
    Must *m = must(f);
    uint8_t *s = (uint8_t *)state;
    const char *label = kind == IRON_FLOW_EXIT_RETURN ? "this way out of the function leaves it open"
                      : kind == IRON_FLOW_EXIT_BREAK ? "the `break` after this leaves it open"
                      : kind == IRON_FLOW_EXIT_CONTINUE ? "the `continue` after this leaves it open"
                      : "it is still open where its block ends";
    for (int k = 0; k < count; k++) {
        int i = iron_flow_binding_index(m->table, locals[k]);
        if (i < 0) continue;
        if (s[i] & OPEN) left_open(f, i, m->last ? m->last : scope, label, false);
        if (s[i] & UNREAD) left_unread(f, i);
        s[i] = 0;
    }
}

typedef struct { Iron_Flow *f; uint8_t *s; } Mentions;

static bool mention_visit(Iron_Visitor *v, Iron_Node *n) {
    Mentions *c = (Mentions *)v->ctx;
    if (n->kind == IRON_NODE_IDENT) read_binding(c->f, c->s, index_of(must(c->f), n), n);
    return true;
}

/* What a closure, a task or a parallel loop names is read there: the body
 * is followed by itself, for its own bindings. */
static Iron_FlowClosureAction on_closure(Iron_Flow *f, void *state, Iron_Node *n,
                                         Iron_FlowClosureKind kind) {
    Iron_Node *body = kind == IRON_FLOW_CLOSURE_LAMBDA ? ((Iron_LambdaExpr *)n)->body
                    : kind == IRON_FLOW_CLOSURE_SPAWN  ? ((Iron_SpawnStmt *)n)->body
                                                       : ((Iron_ForStmt *)n)->body;
    Mentions c = { f, (uint8_t *)state };
    Iron_Visitor v = { &c, mention_visit, NULL };
    if (body) iron_ast_walk(body, &v);
    return IRON_FLOW_CLOSURE_SKIP;
}

static void follow(Must *m, Iron_Node *root) {
    m->table = iron_flow_bindings(root, m->arena);
    if (!m->table) return;
    m->count = iron_flow_binding_count(m->table);
    m->last = NULL;
    arrsetlen(m->ended_at, m->count);
    if (m->count) memset(m->ended_at, 0, (size_t)m->count * sizeof(*m->ended_at));
    Iron_FlowClient client = {
        .ctx = m, .state_size = (size_t)m->count + 1,
        .init = st_init, .copy = st_copy, .join = st_join,
        .declare = on_declare, .expr = on_expr, .stmt = on_stmt,
        .scope_exit = on_scope_exit, .closure = on_closure,
    };
    if (iron_flow_run(&client, root, m->arena, m->cancel)) return;
    if (m->cancel && atomic_load_explicit(m->cancel, memory_order_relaxed)) return;
    char msg[256];
    snprintf(msg, sizeof(msg), "this body has too many ways through it to tell whether '%s()' is called on "
             "every one", m->enders[0]->method_name);
    report(m, IRON_ERR_MUST_END_OPEN, root->span, NULL, NULL, msg, "split it into smaller functions");
}

static void check_body(Must *m, Iron_Node *decl) {
    arrsetlen(m->parents, 0);
    arrsetlen(m->closures, 0);
    hmfree(m->results);
    m->involved = m->broken = false;
    Iron_Visitor v = { m, look_visit, look_leave };
    iron_ast_walk(decl, &v);
    /* (The part that did not parse may be the one that ends the value.) */
    if (!m->involved || m->broken) return;
    follow(m, decl);
    for (ptrdiff_t i = 0; i < arrlen(m->closures); i++) follow(m, m->closures[i]);
}

void iron_must_end_check(Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags,
                         const _Atomic bool *cancel_flag) {
    if (!program) return;
    Must m;
    memset(&m, 0, sizeof(m));
    m.arena = arena;
    m.diags = diags;
    m.cancel = cancel_flag;
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *d = program->decls[i];
        if (d && d->kind == IRON_NODE_METHOD_DECL && (((Iron_MethodDecl *)d)->hints & IRON_HINT_MUST_END) &&
            ((Iron_MethodDecl *)d)->type_name && ((Iron_MethodDecl *)d)->method_name)
            arrput(m.enders, (Iron_MethodDecl *)d);
    }
    for (int i = 0; arrlen(m.enders) > 0 && i < program->decl_count; i++) {
        if (cancel_flag && atomic_load_explicit(cancel_flag, memory_order_relaxed)) break;
        Iron_Node *d = program->decls[i];
        if (!d || iron_decl_body_elided(d)) continue;
        if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL ||
            d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_VAR_DECL)
            check_body(&m, d);
    }
    arrfree(m.enders);
    arrfree(m.parents);
    arrfree(m.closures);
    arrfree(m.ended_at);
    hmfree(m.results);
}
