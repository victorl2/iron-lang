/* capture.c — Free variable (capture) analysis pass for Iron.
 *
 * Pass 3b of the semantic pipeline: runs after type-checking and before
 * escape analysis. Identifies all outer-scope variables referenced inside
 * each lambda body and annotates the Iron_LambdaExpr node with the
 * capture set.
 *
 * Algorithm per lambda:
 *   1. Collect names declared INSIDE the lambda (params + val/var decls).
 *   2. Walk every IRON_NODE_IDENT in the body.
 *   3. If the ident's resolved_sym is non-NULL, not a local, and not a
 *      function/type/enum/field/extern symbol, it's a capture.
 *   4. Deduplicate by name, then arena-allocate the final array.
 */

#include "analyzer/capture.h"
#include "analyzer/list_ownership.h"
#include "analyzer/types.h"
#include "diagnostics/diagnostics.h"
#include "lexer/lexer.h"
#include "parser/printer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdbool.h>

/* ── Cancellation helper (HARD-05) ─────────────────────────────────────────── */
static inline bool iron_cancel_requested(const _Atomic bool *flag) {
    return flag != NULL && atomic_load_explicit(flag, memory_order_relaxed);
}

/* ── Context ─────────────────────────────────────────────────────────────── */

typedef struct {
    Iron_Arena         *arena;
    Iron_DiagList      *diags;
    const _Atomic bool *cancel_flag;  /* HARD-05 */
    /* Phase 22 OQ-04: set true when entering a readonly method/func body
     * (or readonly lambda); propagated AST-side per RESEARCH Pitfall 4
     * (TypeCtx not available post-typecheck). */
    bool               readonly_context;
    /* List ownership (#174): a closure that captures an owned list may
     * only borrow it for a call, so a lambda literal passed directly as an
     * argument is fine and any other lambda capturing one is an error. A
     * spawn capturing one must be awaited in the block that starts it. */
    bool               lambda_is_call_arg;
    /* nocopy captures (#512): how the lambda being reached is used, and
     * whether the spawn being reached is surely awaited in its block. */
    int                lambda_use;       /* LambdaUse */
    const char        *lambda_use_name;  /* binding, field, type or callee named in the error */
    bool               spawn_strict_await;
    bool               spawn_is_stmt;    /* a spawn whose handle is discarded */
    bool               in_initializer;   /* the code is the initializer of a global */
    const char        *func_name;        /* the function whose body is walked */
    Iron_Node         *func_body;        /* that body */
    Iron_Program      *program;
    struct ParamEsc   *param_escape;     /* stb_ds map: parameter node -> escapes */
    struct MethodEnt  *methods;          /* stb_ds map: "Type.method" -> decl */
    struct SpanSet    *reported;         /* capture spans already reported */
} CaptureCtx;

/* How a lambda literal is used by the expression around it. */
typedef enum {
    LUSE_OTHER = 0,     /* anything not listed below */
    LUSE_ARG_BORROW,    /* direct argument of a callee that only calls it */
    LUSE_ARG_KEEPS,     /* direct argument of a callee that may keep it */
    LUSE_BOUND,         /* initializer of a val / var */
    LUSE_ASSIGNED,      /* assigned to a binding */
    LUSE_RETURNED,      /* returned */
    LUSE_FIELD,         /* constructor argument (a field of the object) */
    LUSE_FIELD_ASSIGN,  /* assigned to a field */
    LUSE_LIST           /* list element, or handed to push / insert / set */
} LambdaUse;

typedef struct ParamEsc { Iron_Node *key; bool value; } ParamEsc;
typedef struct MethodEnt { char *key; Iron_MethodDecl *value; } MethodEnt;
typedef struct SpanSet { char *key; int value; } SpanSet;

/* An owned list or an object holding one by value. */
static bool capture_holds_list(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, capture_holds_list(t, &start));
    if (!t || !iron_type_enter(seen, t)) return false;
    if (t->kind == IRON_TYPE_NULLABLE) return capture_holds_list(t->nullable.inner, seen);
    if (t->kind == IRON_TYPE_ARRAY) return t->array.size < 0 && !t->array.is_bounded;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        Iron_ObjectDecl *od = t->object.decl;
        for (int i = 0; i < od->field_count; i++) {
            Iron_Field *f = (Iron_Field *)od->fields[i];
            if (f && capture_holds_list(f->resolved_type, seen)) return true;
        }
    }
    return false;
}

/* What a closure or a task may only borrow: an owned list or an object
 * holding one, and an interface value (or an object holding one) captured
 * by value, which would be an implicit copy (#1376). A captured `var` is
 * shared by reference and is not copied; with a nocopy implementor the
 * capture is the nocopy rule's (E0286). */
static bool capture_borrows_interface(const Iron_CaptureEntry *cap) {
    if (cap->is_mutable || !iron_type_holds_interface(cap->type) ||
        iron_type_nocopy_part(cap->type) != NULL)
        return false;
    /* (a `heap` binding: the env holds its handle) */
    if (cap->sym && cap->sym->decl_node && cap->sym->decl_node->kind == IRON_NODE_VAL_DECL) {
        Iron_ValDecl *vd = (Iron_ValDecl *)cap->sym->decl_node;
        if (vd->init && vd->init->kind == IRON_NODE_HEAP) return false;
    }
    return true;
}

/* A global is not a binding of the code around a closure: the body reads it
 * where it is, and nothing is copied into the env. In an initializer the
 * rules on what a capture may copy leave it out. In a function they do not
 * yet (#2595). */
static bool reads_global_in_place(const CaptureCtx *ctx, const Iron_CaptureEntry *cap) {
    const Iron_Node *d = cap->sym ? cap->sym->decl_node : NULL;
    return ctx->in_initializer && d &&
           ((d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
            (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global));
}

static bool capture_only_borrows(const CaptureCtx *ctx, const Iron_CaptureEntry *cap) {
    if (reads_global_in_place(ctx, cap)) return false;
    return capture_holds_list(cap->type, 0) || capture_borrows_interface(cap);
}

static void report_list_capture(CaptureCtx *ctx, const Iron_CaptureEntry *entry,
                                const char *what, const char *help) {
    char msg[320];
    const Iron_Type *type = entry->type;
    if (type && type->kind == IRON_TYPE_NULLABLE) type = type->nullable.inner;
    const char *name = entry->name ? entry->name : "?";
    if (!capture_holds_list(type, 0)) {
        if (type && type->kind == IRON_TYPE_INTERFACE)
            snprintf(msg, sizeof(msg), "%s captures '%s', a value of interface type %s, which it may only borrow",
                     what, name, iron_type_to_string(type, ctx->arena));
        else
            snprintf(msg, sizeof(msg), "%s captures '%s', which holds an interface value and which it may only borrow",
                     what, name);
        help = strcmp(what, "spawn") == 0
            ? "await the handle in the same block (`val h = spawn(...) {...}` then `await h`, "
              "with no return, break or continue before it), or capture a shared owner or a "
              "copy made with copy()"
            : "a closure that is bound, returned or stored outlives the borrow: pass the closure "
              "directly to a borrowing callee, capture a shared owner, or give the closure a "
              "parameter for the value";
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR, IRON_ERR_LIST_IMPLICIT_COPY,
                       entry->span, iron_arena_strdup(ctx->arena, msg, strlen(msg)), help);
        return;
    }
    if (type && type->kind == IRON_TYPE_ARRAY)
        snprintf(msg, sizeof(msg), "%s captures list '%s', which it may only borrow", what, name);
    else
        snprintf(msg, sizeof(msg), "%s captures '%s', which owns a list it may only borrow", what, name);
    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                   IRON_ERR_LIST_IMPLICIT_COPY, entry->span, msg, help);
}

/* ── nocopy captures (#512) ──────────────────────────────────────────────
 *
 * A nocopy value has a single owner, so a closure or a task may only
 * borrow it: a lambda passed directly as an argument to a callee that
 * only calls it during the call, or a spawn awaited in the block that
 * started it (on every path: no return, break or continue between). The
 * env then holds the bytes for reads and never copies or drops them. Any
 * other capture would need a second owner and is E0286; `rc` shares one.
 *
 * Not affected: a captured `var` (it moves into a counted cell shared by
 * every holder), a `heap` binding (the env holds its handle), an `rc` or
 * pointer value, and the runtime's shared handles Mutex, Channel, RWLock
 * and Arena, which a closure or task holds its own reference to. */

/* A captured value the rule governs: a val binding or parameter (not a
 * `var`, which is shared through its cell, nor a `heap` binding) whose type
 * is or holds a nocopy object. Returns that object type. */
static const struct Iron_Type *capture_nocopy_part(const CaptureCtx *ctx, const Iron_CaptureEntry *c) {
    if (!c || c->is_mutable || reads_global_in_place(ctx, c)) return NULL;
    if (c->sym && c->sym->decl_node && c->sym->decl_node->kind == IRON_NODE_VAL_DECL) {
        Iron_ValDecl *vd = (Iron_ValDecl *)c->sym->decl_node;
        if (vd->init && vd->init->kind == IRON_NODE_HEAP) return NULL;
    }
    /* A binding that is itself a counted handle, or an optional of one:
     * the env takes its own reference. A handle held inside another value
     * (a field, a tuple, a fixed array, an enum payload) is copied bitwise
     * with its holder and would be destroyed once per copy (#1828). */
    const struct Iron_Type *t = c->type;
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (iron_type_is_shared_handle(t)) return NULL;
    return iron_type_nocopy_part(c->type);
}

/* The nocopy part a captured value keeps in a list, a map or a set it owns
 * (an object with a `[Locked]` field, a map of them, a list of lists, a
 * map of interface values with an implementor that owns such a list), when
 * it holds none by value (#2400). The env's copy of such a value copied
 * the container element by element, and a nocopy element has no copy: the
 * clone shared each lock, channel and nocopy object with the binding and
 * the end of the closure or the task destroyed them under it. Such a
 * capture is a borrow like one of the nocopy part itself. A global is not
 * copied into an env: the body reads it where it is. */
static const struct Iron_Type *capture_kept_nocopy_part(const CaptureCtx *ctx, const Iron_CaptureEntry *c) {
    if (!c || c->is_mutable || capture_nocopy_part(ctx, c)) return NULL;
    if (c->sym && c->sym->decl_node && c->sym->decl_node->kind == IRON_NODE_VAL_DECL) {
        Iron_ValDecl *vd = (Iron_ValDecl *)c->sym->decl_node;
        if (vd->is_global || (vd->init && vd->init->kind == IRON_NODE_HEAP)) return NULL;
    }
    const struct Iron_Type *t = c->type;
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (iron_type_is_shared_handle(t)) return NULL;
    return iron_type_kept_nocopy_part(c->type);
}

/* ── Does a callee keep a closure it is given? ───────────────────────────
 *
 * A function-typed parameter escapes when the body uses it other than by
 * calling it, or handing it on as an argument to a parameter that does not
 * escape, outside any closure or spawn that outlives the call. Computed for
 * every function and method with a body as a least fixpoint (mutual
 * recursion starts from "does not escape"). A callee without a body (extern,
 * runtime-backed stdlib) keeps what it is given, except the list methods
 * map, filter, reduce and forEach, which only call it. */

typedef enum { VERDICT_BORROWS, VERDICT_KEEPS, VERDICT_FIELD, VERDICT_LIST } ArgVerdict;

static bool node_is_lambda(const Iron_Node *n) { return n && n->kind == IRON_NODE_LAMBDA; }

static Iron_MethodDecl *find_method(CaptureCtx *ctx, const char *type_name, const char *method) {
    if (!type_name || !method) return NULL;
    char key[512];
    snprintf(key, sizeof(key), "%s.%s", type_name, method);
    ptrdiff_t i = shgeti(ctx->methods, key);
    return i >= 0 ? ctx->methods[i].value : NULL;
}

static bool body_is_empty(Iron_Node *body) {
    return !body || (body->kind == IRON_NODE_BLOCK && ((Iron_Block *)body)->stmt_count == 0);
}

/* The parameter at `idx` escapes (true when unknown). */
static bool param_escapes(CaptureCtx *ctx, Iron_Node **params, int count, int idx) {
    if (idx < 0 || idx >= count || !params[idx]) return true;
    ptrdiff_t i = hmgeti(ctx->param_escape, params[idx]);
    return i < 0 ? true : ctx->param_escape[i].value;
}

static const char *call_callee_name(Iron_CallExpr *ce) {
    if (ce->callee && ce->callee->kind == IRON_NODE_IDENT) return ((Iron_Ident *)ce->callee)->name;
    if (ce->callee && ce->callee->kind == IRON_NODE_FIELD_ACCESS) return ((Iron_FieldAccess *)ce->callee)->field;
    return NULL;
}

/* What the callee of `call` does with the lambda given as argument `argi`. */
static ArgVerdict lambda_arg_verdict(CaptureCtx *ctx, Iron_Node *call, int argi,
                                     const char **name_out) {
    *name_out = NULL;
    if (call->kind == IRON_NODE_CALL) {
        Iron_CallExpr *ce = (Iron_CallExpr *)call;
        *name_out = call_callee_name(ce);
        if (ce->desugared) return VERDICT_KEEPS;
        if (!ce->callee || ce->callee->kind != IRON_NODE_IDENT) return VERDICT_KEEPS;
        Iron_Symbol *sym = ((Iron_Ident *)ce->callee)->resolved_sym;
        if (!sym || !sym->decl_node) return VERDICT_KEEPS;
        if (sym->decl_node->kind == IRON_NODE_OBJECT_DECL) return VERDICT_FIELD;
        if (sym->sym_kind != IRON_SYM_FUNCTION || sym->decl_node->kind != IRON_NODE_FUNC_DECL)
            return VERDICT_KEEPS;
        Iron_FuncDecl *fd = (Iron_FuncDecl *)sym->decl_node;
        if (fd->is_extern || body_is_empty(fd->body)) return VERDICT_KEEPS;
        return param_escapes(ctx, fd->params, fd->param_count, argi) ? VERDICT_KEEPS
                                                                     : VERDICT_BORROWS;
    }
    if (call->kind != IRON_NODE_METHOD_CALL) return VERDICT_KEEPS;
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)call;
    *name_out = mc->method;
    const char *m = mc->method ? mc->method : "";
    bool storing = strcmp(m, "push") == 0 || strcmp(m, "insert") == 0 ||
                   strcmp(m, "set") == 0 || strcmp(m, "append") == 0 ||
                   strcmp(m, "put") == 0 || strcmp(m, "add") == 0 ||
                   strcmp(m, "push_front") == 0 || strcmp(m, "prepend") == 0;
    const char *type_name = NULL;
    const struct Iron_Type *rt = NULL;
    if (mc->object && mc->object->kind == IRON_NODE_IDENT) {
        Iron_Symbol *os = ((Iron_Ident *)mc->object)->resolved_sym;
        if (os && os->sym_kind == IRON_SYM_TYPE) type_name = os->name;   /* Type.method(...) */
    }
    if (!type_name && mc->object) {
        rt = ((Iron_Ident *)mc->object)->resolved_type;   /* expression prefix */
        while (rt && (rt->kind == IRON_TYPE_PTR || rt->kind == IRON_TYPE_RC))
            rt = rt->kind == IRON_TYPE_PTR ? rt->ptr.pointee : rt->rc.inner;
        if (rt && rt->kind == IRON_TYPE_ARRAY) {
            Iron_MethodDecl *ext = NULL;
            for (ptrdiff_t k = 0; k < shlen(ctx->methods); k++) {
                Iron_MethodDecl *md = ctx->methods[k].value;
                if (md->is_array_extension && md->method_name && strcmp(md->method_name, m) == 0 &&
                    !body_is_empty(md->body)) { ext = md; break; }
            }
            if (ext)
                return param_escapes(ctx, ext->params, ext->param_count,
                                     ext->is_receiver_form ? argi + 1 : argi)
                           ? VERDICT_KEEPS : VERDICT_BORROWS;
            if (strcmp(m, "map") == 0 || strcmp(m, "filter") == 0 ||
                strcmp(m, "reduce") == 0 || strcmp(m, "forEach") == 0)
                return VERDICT_BORROWS;
            return storing ? VERDICT_LIST : VERDICT_KEEPS;
        }
        if (rt && rt->kind == IRON_TYPE_OBJECT && rt->object.decl) type_name = rt->object.decl->name;
    }
    Iron_MethodDecl *md = find_method(ctx, type_name, m);
    if (!md || body_is_empty(md->body)) return storing ? VERDICT_LIST : VERDICT_KEEPS;
    return param_escapes(ctx, md->params, md->param_count,
                         argi + iron_method_recv_count(md))
               ? VERDICT_KEEPS : VERDICT_BORROWS;
}

/* One pass over a body, marking its tracked parameters that escape. */
typedef struct {
    CaptureCtx *ctx;
    Iron_Node **params;
    int         count;
    int         outliving;   /* > 0 inside a closure or spawn that may outlive the call */
    bool        changed;
} EscWalk;

static void esc_walk(EscWalk *w, Iron_Node *node);

static int tracked_param(EscWalk *w, Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_IDENT) return -1;
    Iron_Symbol *s = ((Iron_Ident *)n)->resolved_sym;
    if (!s || !s->decl_node) return -1;
    for (int i = 0; i < w->count; i++)
        if (w->params[i] == s->decl_node) return i;
    return -1;
}

static void esc_mark(EscWalk *w, int i) {
    ptrdiff_t k = hmgeti(w->ctx->param_escape, w->params[i]);
    if (k >= 0 && !w->ctx->param_escape[k].value) {
        w->ctx->param_escape[k].value = true;
        w->changed = true;
    }
}

static bool esc_visit(Iron_Visitor *v, Iron_Node *node) {
    EscWalk *w = (EscWalk *)v->ctx;
    int pi = tracked_param(w, node);
    if (pi >= 0) { esc_mark(w, pi); return false; }
    switch ((int)node->kind) {
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL: {
            bool is_call = node->kind == IRON_NODE_CALL;
            Iron_Node **args = is_call ? ((Iron_CallExpr *)node)->args
                                       : ((Iron_MethodCallExpr *)node)->args;
            int argc = is_call ? ((Iron_CallExpr *)node)->arg_count
                               : ((Iron_MethodCallExpr *)node)->arg_count;
            if (is_call) {
                Iron_Node *callee = ((Iron_CallExpr *)node)->callee;
                /* calling the parameter is the use it is for */
                if (!(w->outliving == 0 && tracked_param(w, callee) >= 0)) esc_walk(w, callee);
                if (((Iron_CallExpr *)node)->desugared) esc_walk(w, ((Iron_CallExpr *)node)->desugared);
            } else {
                esc_walk(w, ((Iron_MethodCallExpr *)node)->object);
            }
            for (int i = 0; i < argc; i++) {
                Iron_Node *a = args[i];
                if (!a) continue;
                int ap = tracked_param(w, a);
                bool lam = node_is_lambda(a);
                if (w->outliving == 0 && (ap >= 0 || lam)) {
                    const char *nm;
                    if (lambda_arg_verdict(w->ctx, node, i, &nm) == VERDICT_BORROWS) {
                        if (lam) esc_walk(w, ((Iron_LambdaExpr *)a)->body);
                        continue;   /* handed on to a parameter that only calls it */
                    }
                }
                esc_walk(w, a);
            }
            return false;
        }
        case IRON_NODE_LAMBDA:
        case IRON_NODE_SPAWN:
            /* a closure or task reached here may outlive the call */
            w->outliving++;
            return true;
        default:
            return true;
    }
}

static void esc_post(Iron_Visitor *v, Iron_Node *node) {
    EscWalk *w = (EscWalk *)v->ctx;
    if (node->kind == IRON_NODE_LAMBDA || node->kind == IRON_NODE_SPAWN) w->outliving--;
}

static void esc_walk(EscWalk *w, Iron_Node *node) {
    if (!node) return;
    Iron_Visitor v = { w, esc_visit, esc_post };
    iron_ast_walk(node, &v);
}

static bool param_tracked_type(Iron_Node *p) {
    if (!p || p->kind != IRON_NODE_PARAM) return false;
    const struct Iron_Type *t = ((Iron_Param *)p)->resolved_type;
    return !t || t->kind == IRON_TYPE_FUNC || t->kind == IRON_TYPE_GENERIC_PARAM ||
           (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
            t->nullable.inner->kind == IRON_TYPE_FUNC);
}

static void compute_param_escapes(CaptureCtx *ctx) {
    Iron_Program *prog = ctx->program;
    int total = prog->decl_count + prog->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = prog->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_METHOD_DECL) {
            Iron_MethodDecl *md = (Iron_MethodDecl *)d;
            const char *tn = md->type_name;
            if (tn && md->method_name) {
                char key[512];
                snprintf(key, sizeof(key), "%s.%s", tn, md->method_name);
                if (shgeti(ctx->methods, key) < 0) shput(ctx->methods, key, md);
                else if (body_is_empty(ctx->methods[shgeti(ctx->methods, key)].value->body))
                    shput(ctx->methods, key, md);
            } else if (md->is_array_extension && md->method_name) {
                char key[512];
                snprintf(key, sizeof(key), "[].%s", md->method_name);
                if (shgeti(ctx->methods, key) < 0) shput(ctx->methods, key, md);
            }
            for (int k = 0; k < md->param_count; k++)
                if (param_tracked_type(md->params[k])) hmput(ctx->param_escape, md->params[k], false);
        } else if (d->kind == IRON_NODE_FUNC_DECL) {
            Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
            for (int k = 0; k < fd->param_count; k++)
                if (param_tracked_type(fd->params[k])) hmput(ctx->param_escape, fd->params[k], false);
        }
    }
    for (int round = 0; round < 64; round++) {
        bool changed = false;
        for (int i = 0; i < total; i++) {
            if (iron_cancel_requested(ctx->cancel_flag)) return;
            Iron_Node *d = prog->decls[i];
            if (!d) continue;
            EscWalk w = { ctx, NULL, 0, 0, false };
            Iron_Node *body = NULL;
            if (d->kind == IRON_NODE_METHOD_DECL) {
                Iron_MethodDecl *md = (Iron_MethodDecl *)d;
                w.params = md->params; w.count = md->param_count; body = md->body;
            } else if (d->kind == IRON_NODE_FUNC_DECL) {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)d;
                w.params = fd->params; w.count = fd->param_count; body = fd->body;
            } else {
                continue;
            }
            bool any = false;
            for (int k = 0; k < w.count; k++)
                if (hmgeti(ctx->param_escape, w.params[k]) >= 0) any = true;
            if (!any || !body) continue;
            esc_walk(&w, body);
            if (w.changed) changed = true;
        }
        if (!changed) break;
    }
}

/* ── Is a spawn surely awaited in its block? ─────────────────────────────── */

/* The declaration (`val h = spawn ...`) whose await is being looked for.
 * The walks below carry the handle's name; a later binding of the same
 * name in a nested block is another task, and awaiting that one leaves the
 * first running (#2593). */
static _Thread_local const Iron_Node *t_awaited_decl;

/* Is `handle` the name of the task being looked for? */
static bool names_awaited_task(const Iron_Node *handle, const char *name) {
    if (!handle || handle->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)handle;
    if (!id->name || strcmp(id->name, name) != 0) return false;
    return !t_awaited_decl || (id->resolved_sym && id->resolved_sym->decl_node == t_awaited_decl);
}

/* Does evaluating expression `n` always await `name`? (`a && await t`
 * may skip the await; closures and spawn bodies run elsewhere.) */
static bool expr_surely_awaits(Iron_Node *n, const char *name) {
    if (!n) return false;
    switch ((int)n->kind) {
        case IRON_NODE_AWAIT: {
            Iron_AwaitExpr *ae = (Iron_AwaitExpr *)n;
            if (names_awaited_task(ae->handle, name))
                return true;
            return expr_surely_awaits(ae->handle, name);
        }
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *be = (Iron_BinaryExpr *)n;
            if (expr_surely_awaits(be->left, name)) return true;
            if (be->op == IRON_TOK_AND || be->op == IRON_TOK_OR) return false;
            return expr_surely_awaits(be->right, name);
        }
        case IRON_NODE_UNARY: return expr_surely_awaits(((Iron_UnaryExpr *)n)->operand, name);
        case IRON_NODE_FIELD_ACCESS: return expr_surely_awaits(((Iron_FieldAccess *)n)->object, name);
        case IRON_NODE_INDEX:
            return expr_surely_awaits(((Iron_IndexExpr *)n)->object, name) ||
                   expr_surely_awaits(((Iron_IndexExpr *)n)->index, name);
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)n;
            if (expr_surely_awaits(ce->callee, name)) return true;
            for (int i = 0; i < ce->arg_count; i++)
                if (expr_surely_awaits(ce->args[i], name)) return true;
            return false;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            if (expr_surely_awaits(mc->object, name)) return true;
            for (int i = 0; i < mc->arg_count; i++)
                if (expr_surely_awaits(mc->args[i], name)) return true;
            return false;
        }
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *ce = (Iron_ConstructExpr *)n;
            for (int i = 0; i < ce->arg_count; i++)
                if (expr_surely_awaits(ce->args[i], name)) return true;
            return false;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *is = (Iron_InterpString *)n;
            for (int i = 0; i < is->part_count; i++)
                if (expr_surely_awaits(is->parts[i], name)) return true;
            return false;
        }
        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *al = (Iron_ArrayLit *)n;
            for (int i = 0; i < al->element_count; i++)
                if (expr_surely_awaits(al->elements[i], name)) return true;
            return false;
        }
        case IRON_NODE_RC: return expr_surely_awaits(((Iron_RcExpr *)n)->inner, name);
        case IRON_NODE_HEAP: 
            return expr_surely_awaits(((Iron_HeapExpr *)n)->arena_expr, name) ||
                   expr_surely_awaits(((Iron_HeapExpr *)n)->inner, name);
        case IRON_NODE_IS: return expr_surely_awaits(((Iron_IsExpr *)n)->expr, name);
        default: return false;
    }
}

/* A statement of the block that always awaits `name` when it runs. */
static bool stmt_surely_awaits(Iron_Node *st, const char *name) {
    if (!st) return false;
    switch ((int)st->kind) {
        case IRON_NODE_VAL_DECL: return expr_surely_awaits(((Iron_ValDecl *)st)->init, name);
        case IRON_NODE_VAR_DECL: return expr_surely_awaits(((Iron_VarDecl *)st)->init, name);
        case IRON_NODE_ASSIGN:
            return expr_surely_awaits(((Iron_AssignStmt *)st)->value, name) ||
                   expr_surely_awaits(((Iron_AssignStmt *)st)->target, name);
        case IRON_NODE_RETURN: return expr_surely_awaits(((Iron_ReturnStmt *)st)->value, name);
        case IRON_NODE_BLOCK: {
            Iron_Block *b = (Iron_Block *)st;
            for (int i = 0; i < b->stmt_count; i++)
                if (stmt_surely_awaits(b->stmts[i], name)) return true;
            return false;
        }
        case IRON_NODE_IF: case IRON_NODE_WHILE: case IRON_NODE_FOR: case IRON_NODE_MATCH:
        case IRON_NODE_DEFER: case IRON_NODE_SPAWN: case IRON_NODE_LAMBDA:
            return false;
        default:
            return expr_surely_awaits(st, name);
    }
}

/* Can statement `st` leave the enclosing block (return, or a break /
 * continue not inside a loop of its own)? */
static bool stmt_may_exit(Iron_Node *st, bool in_loop);
typedef struct { bool in_loop; bool found; } ExitWalk;
static bool exit_visit(Iron_Visitor *v, Iron_Node *n) {
    ExitWalk *e = (ExitWalk *)v->ctx;
    if (e->found) return false;
    switch ((int)n->kind) {
        case IRON_NODE_RETURN: e->found = true; return false;
        case IRON_NODE_UNARY:
            /* `try x` returns from the function on an Err. */
            if ((int)((Iron_UnaryExpr *)n)->op == IRON_TOK_TRY) { e->found = true; return false; }
            return true;
        case IRON_NODE_BREAK: case IRON_NODE_CONTINUE:
            if (!e->in_loop) e->found = true;
            return false;
        case IRON_NODE_LAMBDA: case IRON_NODE_SPAWN: return false;
        case IRON_NODE_WHILE: case IRON_NODE_FOR: {
            Iron_Node *body = n->kind == IRON_NODE_WHILE ? ((Iron_WhileStmt *)n)->body
                                                         : ((Iron_ForStmt *)n)->body;
            if (stmt_may_exit(body, true)) e->found = true;
            return false;
        }
        default: return true;
    }
}
static bool stmt_may_exit(Iron_Node *st, bool in_loop) {
    if (!st) return false;
    ExitWalk e = { in_loop, false };
    Iron_Visitor v = { &e, exit_visit, NULL };
    iron_ast_walk(st, &v);
    return e.found;
}

/* Can `st` return through a `try` before it has awaited `name`? Operands
 * are evaluated before the operation that uses them, so the order of the
 * walk's post visits is the order of evaluation: `f(try g(), await h)`
 * may leave before the await, `try await h` and `f(await h, try g())`
 * may not. */
typedef struct { const char *name; bool awaited; bool exits_first; } TryAwaitWalk;
static bool try_await_visit(Iron_Visitor *v, Iron_Node *n) {
    (void)v;
    return n->kind != IRON_NODE_LAMBDA && n->kind != IRON_NODE_SPAWN;
}
static void try_await_post(Iron_Visitor *v, Iron_Node *n) {
    TryAwaitWalk *w = (TryAwaitWalk *)v->ctx;
    if (n->kind == IRON_NODE_AWAIT) {
        Iron_AwaitExpr *ae = (Iron_AwaitExpr *)n;
        if (names_awaited_task(ae->handle, w->name))
            w->awaited = true;
    } else if (n->kind == IRON_NODE_UNARY && (int)((Iron_UnaryExpr *)n)->op == IRON_TOK_TRY) {
        if (!w->awaited) w->exits_first = true;
    }
}
static bool try_exits_before_await(Iron_Node *st, const char *name) {
    TryAwaitWalk w = { name, false, false };
    Iron_Visitor v = { &w, try_await_visit, try_await_post };
    iron_ast_walk(st, &v);
    return w.exits_first;
}

/* A `var` handle can be given another task before its await (`t = u.take()`,
 * an assignment in a lambda, a `var` parameter of a callee), and the await
 * then joins that one while the spawn keeps running. Such a handle counts
 * only when the rest of the block does nothing with it but await it:
 * every mention of the variable is the operand of an `await`. */
typedef struct { const Iron_Node *decl; const char *name; int uses; int awaits; } HandleUseWalk;
static bool handle_use_visit(Iron_Visitor *v, Iron_Node *n) {
    HandleUseWalk *w = (HandleUseWalk *)v->ctx;
    if (n->kind == IRON_NODE_AWAIT) {
        const Iron_Node *h = ((Iron_AwaitExpr *)n)->handle;
        if (h && h->kind == IRON_NODE_IDENT && ((const Iron_Ident *)h)->resolved_sym &&
            ((const Iron_Ident *)h)->resolved_sym->decl_node == w->decl)
            w->awaits++;
    } else if (n->kind == IRON_NODE_IDENT) {
        const Iron_Ident *id = (const Iron_Ident *)n;
        if (id->resolved_sym ? id->resolved_sym->decl_node == w->decl
                             : (id->name && strcmp(id->name, w->name) == 0))
            w->uses++;
    }
    return true;
}
static bool var_handle_only_awaited(Iron_Block *blk, int i, const char *name) {
    HandleUseWalk w = { blk->stmts[i], name, 0, 0 };
    Iron_Visitor v = { &w, handle_use_visit, NULL };
    for (int j = i + 1; j < blk->stmt_count; j++) iron_ast_walk(blk->stmts[j], &v);
    return w.uses == w.awaits;
}

/* The spawn bound by stmts[i] (`val h = spawn ...`) is awaited by a later
 * statement of the same block that always runs once the spawn has. */
static bool spawn_surely_awaited(Iron_Block *blk, int i, const char *name) {
    const Iron_Node *outer = t_awaited_decl;
    bool sure = false;
    if (blk->stmts[i]->kind == IRON_NODE_VAR_DECL && !var_handle_only_awaited(blk, i, name))
        return false;
    t_awaited_decl = blk->stmts[i];
    for (int j = i + 1; j < blk->stmt_count; j++) {
        if (stmt_surely_awaits(blk->stmts[j], name) &&
            !try_exits_before_await(blk->stmts[j], name)) {
            sure = true;
            break;
        }
        if (stmt_may_exit(blk->stmts[j], false)) break;
    }
    t_awaited_decl = outer;
    return sure;
}

/* ── Captures of what the caller lends: var parameters and `self` ────────
 *
 * A var parameter, and the receiver of a method that may change it (every
 * method but a `readonly` or `pure` one, an init, a drop block, a setter),
 * is the caller's storage: the closure holds its address. The object can
 * end or move (a list grows) once the call has returned, so only what is
 * over before that may capture it: a closure given to a callee that only
 * calls it, a task surely awaited in its block, and for `self` a closure
 * bound to a local that the body only calls (#2594). */

/* The receiver of the method, when the method works on the caller's object. */
static bool is_lent_self(const Iron_Symbol *sym) {
    if (!sym || !sym->decl_node) return false;
    if (sym->decl_node->kind == IRON_NODE_PARAM)
        return ((const Iron_Param *)sym->decl_node)->is_mut_receiver;
    return sym->decl_node->kind == IRON_NODE_METHOD_DECL && sym->name &&
           strcmp(sym->name, "self") == 0;
}

/* Does a lambda leave the call it is written in? A lambda stays when it is
 * called where it is written, given to a parameter that is only called, or
 * bound to a local that stays. A local (or a parameter of a lambda bound to
 * a `val`) stays when every mention of it is a call of it, an assignment of
 * a lambda literal to it, or an argument of a parameter that is only
 * called, in code that runs no later than the code that declares it: not
 * in a lambda that leaves or a task that is not surely awaited. */
typedef struct {
    const Iron_Node *decl;
    int              level;    /* `outliving` where it is declared */
    bool             leaves;
} LocalClosure;
typedef struct {
    CaptureCtx      *ctx;
    const Iron_Node *target;        /* the lambda asked about */
    bool             target_leaves;
    LocalClosure    *locals;        /* stb_ds */
    int              outliving;     /* closures and tasks around that may outlive the call */
    bool             changed;
} LocalWalk;

static void local_walk(LocalWalk *w, Iron_Node *node);

static LocalClosure *local_closure(LocalWalk *w, const Iron_Node *decl) {
    for (ptrdiff_t i = 0; decl && i < arrlen(w->locals); i++)
        if (w->locals[i].decl == decl) return &w->locals[i];
    return NULL;
}

/* The tracked local that `name` mentions. */
static LocalClosure *mentioned_closure(LocalWalk *w, const Iron_Node *name) {
    if (!name || name->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Symbol *s = ((const Iron_Ident *)name)->resolved_sym;
    return s ? local_closure(w, s->decl_node) : NULL;
}

static void declare_closure(LocalWalk *w, const Iron_Node *decl) {
    LocalClosure *lc = local_closure(w, decl);
    if (lc) lc->level = w->outliving;
}

static void local_walk_lambda(LocalWalk *w, Iron_Node *lambda, bool leaves) {
    Iron_LambdaExpr *le = (Iron_LambdaExpr *)lambda;
    if (lambda == w->target) w->target_leaves = leaves;
    if (leaves) w->outliving++;
    for (int i = 0; i < le->param_count; i++) declare_closure(w, le->params[i]);
    local_walk(w, le->body);
    if (leaves) w->outliving--;
}

/* `value` is what the local `lc` (NULL when it is not tracked) is given. */
static void local_walk_value(LocalWalk *w, const LocalClosure *lc, Iron_Node *value) {
    if (node_is_lambda(value)) local_walk_lambda(w, value, !lc || lc->leaves);
    else local_walk(w, value);
}

/* Is argument `i` of `call` only called by what it is given to? */
static bool local_arg_only_called(LocalWalk *w, Iron_Node *call, int i) {
    const char *name;
    if (lambda_arg_verdict(w->ctx, call, i, &name) == VERDICT_BORROWS) return true;
    if (call->kind != IRON_NODE_CALL) return false;
    /* a lambda bound to a `val` of this body */
    LocalClosure *lc = mentioned_closure(w, ((Iron_CallExpr *)call)->callee);
    if (!lc || lc->decl->kind != IRON_NODE_VAL_DECL) return false;
    Iron_LambdaExpr *le = (Iron_LambdaExpr *)((const Iron_ValDecl *)lc->decl)->init;
    LocalClosure *param = i < le->param_count ? local_closure(w, le->params[i]) : NULL;
    return param && !param->leaves;
}

static void local_walk_spawn(LocalWalk *w, Iron_SpawnStmt *ss, bool awaited) {
    local_walk(w, ss->pool_expr);
    if (!awaited) w->outliving++;
    local_walk(w, ss->body);
    if (!awaited) w->outliving--;
}

static bool local_visit(Iron_Visitor *v, Iron_Node *node) {
    LocalWalk *w = (LocalWalk *)v->ctx;
    switch ((int)node->kind) {
        case IRON_NODE_IDENT: {
            LocalClosure *lc = mentioned_closure(w, node);
            if (lc && !lc->leaves) { lc->leaves = true; w->changed = true; }
            return false;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *blk = (Iron_Block *)node;
            for (int i = 0; i < blk->stmt_count; i++) {
                Iron_Node *st = blk->stmts[i];
                if (!st) continue;
                Iron_Node *init = st->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)st)->init
                                : st->kind == IRON_NODE_VAR_DECL ? ((Iron_VarDecl *)st)->init : NULL;
                const char *name = st->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)st)->name
                                 : st->kind == IRON_NODE_VAR_DECL ? ((Iron_VarDecl *)st)->name : NULL;
                if (init && name && init->kind == IRON_NODE_SPAWN)
                    local_walk_spawn(w, (Iron_SpawnStmt *)init, spawn_surely_awaited(blk, i, name));
                else
                    local_walk(w, st);
            }
            return false;
        }
        case IRON_NODE_VAL_DECL:
            declare_closure(w, node);
            local_walk_value(w, local_closure(w, node), ((Iron_ValDecl *)node)->init);
            return false;
        case IRON_NODE_VAR_DECL:
            declare_closure(w, node);
            local_walk_value(w, local_closure(w, node), ((Iron_VarDecl *)node)->init);
            return false;
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)node;
            LocalClosure *lc = mentioned_closure(w, as->target);
            if (!lc || w->outliving > lc->level) local_walk(w, as->target);
            local_walk_value(w, lc, as->value);
            return false;
        }
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL: {
            bool is_call = node->kind == IRON_NODE_CALL;
            Iron_Node **args = is_call ? ((Iron_CallExpr *)node)->args
                                       : ((Iron_MethodCallExpr *)node)->args;
            int argc = is_call ? ((Iron_CallExpr *)node)->arg_count
                               : ((Iron_MethodCallExpr *)node)->arg_count;
            Iron_Node *callee = is_call ? ((Iron_CallExpr *)node)->callee
                                        : ((Iron_MethodCallExpr *)node)->object;
            LocalClosure *called = is_call ? mentioned_closure(w, callee) : NULL;
            if (is_call && node_is_lambda(callee)) local_walk_lambda(w, callee, false);
            else if (!called || w->outliving > called->level) local_walk(w, callee);
            for (int i = 0; i < argc; i++) {
                Iron_Node *a = args[i];
                if (!a) continue;
                LocalClosure *lc = mentioned_closure(w, a);
                if (node_is_lambda(a))
                    local_walk_lambda(w, a, !local_arg_only_called(w, node, i));
                else if (!lc || w->outliving > lc->level || !local_arg_only_called(w, node, i))
                    local_walk(w, a);
            }
            return false;
        }
        case IRON_NODE_AWAIT: {
            Iron_Node *h = ((Iron_AwaitExpr *)node)->handle;
            if (h && h->kind == IRON_NODE_SPAWN) local_walk_spawn(w, (Iron_SpawnStmt *)h, true);
            else local_walk(w, h);
            return false;
        }
        case IRON_NODE_SPAWN:
            local_walk_spawn(w, (Iron_SpawnStmt *)node, false);
            return false;
        case IRON_NODE_LAMBDA:
            local_walk_lambda(w, node, true);
            return false;
        default:
            return true;
    }
}

static void local_walk(LocalWalk *w, Iron_Node *node) {
    if (!node) return;
    Iron_Visitor v = { w, local_visit, NULL };
    iron_ast_walk(node, &v);
}

static void track_closure(LocalWalk *w, const Iron_Node *decl) {
    if (!decl || local_closure(w, decl)) return;
    LocalClosure lc = { decl, 0, false };
    arrput(w->locals, lc);
}

static bool local_collect(Iron_Visitor *v, Iron_Node *node) {
    LocalWalk *w = (LocalWalk *)v->ctx;
    if (node->kind == IRON_NODE_VAL_DECL && node_is_lambda(((Iron_ValDecl *)node)->init)) {
        Iron_LambdaExpr *le = (Iron_LambdaExpr *)((Iron_ValDecl *)node)->init;
        track_closure(w, node);
        for (int i = 0; i < le->param_count; i++) track_closure(w, le->params[i]);
    } else if (node->kind == IRON_NODE_VAR_DECL && node_is_lambda(((Iron_VarDecl *)node)->init)) {
        track_closure(w, node);
    } else if (node->kind == IRON_NODE_ASSIGN && node_is_lambda(((Iron_AssignStmt *)node)->value)) {
        const Iron_Node *t = ((Iron_AssignStmt *)node)->target;
        const Iron_Symbol *s = t && t->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)t)->resolved_sym : NULL;
        const Iron_Node *d = s ? s->decl_node : NULL;
        if (d && d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global)
            track_closure(w, d);
    }
    return true;
}

/* Asked only for a lambda that captures `self`, which few programs write. */
static bool lambda_stays(CaptureCtx *ctx, const Iron_LambdaExpr *le) {
    if (!ctx->func_body) return false;
    LocalWalk w = { ctx, (const Iron_Node *)le, true, NULL, 0, false };
    Iron_Visitor collect = { &w, local_collect, NULL };
    iron_ast_walk(ctx->func_body, &collect);
    /* a round that changes nothing is the last; each other marks a local */
    do {
        w.changed = false;
        local_walk(&w, ctx->func_body);
    } while (w.changed);
    arrfree(w.locals);
    return !w.target_leaves;
}

/* Reports the captures of the caller's storage by a closure (`le`) or a
 * task (NULL) that may outlive the call. */
static void check_reference_capture(CaptureCtx *ctx, const Iron_CaptureEntry *caps,
                                    int count, Iron_Span span, const Iron_LambdaExpr *le) {
    const bool task = le == NULL;
    for (int i = 0; i < count; i++) {
        const Iron_Symbol *sym = caps[i].sym;
        char message[256];
        const char *help = "share the value with shared, or borrow it only during this call";
        if (is_lent_self(sym)) {
            /* (an object that owns a list is E0328, reported by the caller) */
            if (capture_only_borrows(ctx, &caps[i])) continue;
            if (!task && lambda_stays(ctx, le)) continue;
            const char *name = caps[i].name ? caps[i].name : "self";
            snprintf(message, sizeof(message), "capture of '%s' by a %s that may outlive the call",
                     name, task ? "task" : "closure");
            help = task
                ? "the object belongs to the caller and may end or move while the task runs: await the "
                  "task in this block, capture the fields it reads (`val n = self.n`), or start it in a "
                  "function that takes the object as a `shared` handle"
                : "the object belongs to the caller and may end or move before the closure runs: capture "
                  "the fields it reads (`val n = self.n`), pass the lambda directly to a function that "
                  "only calls it, or make the closure in a function that takes the object as a "
                  "`shared` handle";
        } else if (sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_PARAM &&
                   ((Iron_Param *)sym->decl_node)->is_var) {
            snprintf(message, sizeof(message), "capture of var parameter '%s' may outlive the call",
                     caps[i].name);
        } else {
            continue;
        }
        iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR, IRON_ERR_PTR_ESCAPE_STACK_REF,
                       span, message, help);
    }
}

/* ── The E0286 report ─────────────────────────────────────────────────────── */

static const char *nocopy_type_name(const struct Iron_Type *t) {
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name
        ? t->object.decl->name : "the value";
}

/* `val h = rc <init>` for a val binding whose initializer can be shown. */
static const char *rc_rewrite(CaptureCtx *ctx, const Iron_CaptureEntry *c) {
    if (!c->sym || !c->sym->decl_node || c->sym->decl_node->kind != IRON_NODE_VAL_DECL) return NULL;
    Iron_ValDecl *vd = (Iron_ValDecl *)c->sym->decl_node;
    if (!vd->init || vd->binding_count > 0 || !vd->name) return NULL;
    if (vd->init->kind == IRON_NODE_RC) return NULL;
    char *txt = iron_print_ast(vd->init, NULL, ctx->arena);
    if (!txt || !txt[0]) return NULL;
    size_t n = strlen(txt);
    while (n > 0 && (txt[n - 1] == '\n' || txt[n - 1] == ' ' || txt[n - 1] == ';')) txt[--n] = '\0';
    if (n == 0 || n > 200 || strchr(txt, '\n')) return NULL;
    size_t sz = n + strlen(vd->name) + 32;
    char *out = (char *)iron_arena_alloc(ctx->arena, sz, 1);
    if (!out) return NULL;
    snprintf(out, sz, "val %s = shared %s", vd->name, txt);
    return out;
}

static bool already_reported(CaptureCtx *ctx, Iron_Span sp) {
    char key[96];
    snprintf(key, sizeof(key), "%p:%u:%u", (const void *)sp.filename, sp.line, sp.col);
    if (shgeti(ctx->reported, key) >= 0) return true;
    shput(ctx->reported, key, 1);
    return false;
}

typedef enum {
    NOCOPY_CAPTURE_CLOSURE,
    NOCOPY_CAPTURE_SPAWN,
    NOCOPY_CAPTURE_PARALLEL_FOR
} NocopyCaptureKind;

static void report_nocopy_capture(CaptureCtx *ctx, const Iron_CaptureEntry *c,
                                  const struct Iron_Type *nc, NocopyCaptureKind kind,
                                  Iron_Span fallback) {
    Iron_Span at = c->span.line > 0 ? c->span : fallback;
    if (already_reported(ctx, at)) return;
    const char *name = c->name ? c->name : "?";
    const char *tn = nocopy_type_name(nc);
    const struct Iron_Type *ct = c->type;
    bool direct = ct && ct->kind == IRON_TYPE_OBJECT && ct->object.decl == nc->object.decl;

    char label[320], rel[400], help[900];
    const char *operation = kind == NOCOPY_CAPTURE_SPAWN ? "capture by the spawn"
                          : kind == NOCOPY_CAPTURE_PARALLEL_FOR ? "capture by the parallel for"
                          : "capture by the closure";
    const char *msg = iron_nocopy_message(ctx->arena, name, direct, nc, operation, "copy");

    const char *un = ctx->lambda_use_name ? ctx->lambda_use_name : "?";
    if (kind == NOCOPY_CAPTURE_SPAWN) {
        snprintf(label, sizeof(label), ctx->spawn_is_stmt
                 ? "captured here by a spawn whose handle is discarded, so it is never awaited"
                 : "captured here by a spawn that is not surely awaited in the block that starts it");
    } else if (kind == NOCOPY_CAPTURE_PARALLEL_FOR) {
        snprintf(label, sizeof(label),
                 "captured here by a parallel for, which is not a permitted nocopy borrow");
    } else {
        switch (ctx->lambda_use) {
            case LUSE_BOUND: case LUSE_ASSIGNED:
                snprintf(label, sizeof(label), "captured here by a closure that is stored in `%s`", un); break;
            case LUSE_RETURNED:
                snprintf(label, sizeof(label), "captured here by a closure that is returned from `%s`", un); break;
            case LUSE_FIELD:
                snprintf(label, sizeof(label), "captured here by a closure that is stored in a field of `%s`", un); break;
            case LUSE_FIELD_ASSIGN:
                snprintf(label, sizeof(label), "captured here by a closure that is stored in the field `%s`", un); break;
            case LUSE_LIST:
                snprintf(label, sizeof(label), "captured here by a closure that is stored in a list or map"); break;
            case LUSE_ARG_KEEPS:
                snprintf(label, sizeof(label), "captured here by a closure passed to `%s`, which may keep it after the call returns", un); break;
            default:
                snprintf(label, sizeof(label), "captured here by a closure that is not passed directly as a call argument"); break;
        }
    }

    bool is_param = c->sym && c->sym->decl_node && c->sym->decl_node->kind == IRON_NODE_PARAM;
    const Iron_Param *param = is_param ? (const Iron_Param *)c->sym->decl_node : NULL;
    if (param && !param->is_var && !param->is_mut_receiver)
        snprintf(rel, sizeof(rel), "`%s` is a parameter lent by the caller", name);
    else if (direct)
        snprintf(rel, sizeof(rel), "`%s` is %s here; %s is nocopy, so it has a single owner",
                 name, is_param ? "a parameter" : "declared", tn);
    else if (nc->kind == IRON_TYPE_INTERFACE)
        snprintf(rel, sizeof(rel), "`%s` is %s here; it holds a %s value, which cannot be copied, so it has a single owner",
                 name, is_param ? "a parameter" : "declared", iron_type_to_string(nc, ctx->arena));
    else
        snprintf(rel, sizeof(rel), "`%s` is %s here; it holds a %s, which is nocopy, so it has a single owner",
                 name, is_param ? "a parameter" : "declared", tn);

    const char *note = "a nocopy value can only be borrowed by a lambda passed directly as a call "
                       "argument, or by a spawn awaited in the same block";
    const char *rw = rc_rewrite(ctx, c);
    const char *ctn = direct ? tn : nocopy_type_name(ct);
    char share[300], guarded[300];
    if (rw) {
        snprintf(share, sizeof(share), "    %s", rw);
        snprintf(guarded, sizeof(guarded), "    val %s = Mutex(%s)", name, rw + strlen(name) + 7);
    } else {
        snprintf(share, sizeof(share), "    create it as `shared %s(...)` and take `shared %s` here instead of `%s`",
                 ctn, ctn, ctn);
        snprintf(guarded, sizeof(guarded), "    val m = Mutex(shared %s(...))", ctn);
    }
    if (kind == NOCOPY_CAPTURE_SPAWN) {
        snprintf(help, sizeof(help),
                 "await the task in this block (`val t = spawn(\"t\") { ... }`, then `await t`) to lend it to the task;\n"
                 "to share it with a task that outlives this block, make it reference counted:\n"
                 "%s\n"
                 "the task then holds its own reference, and the value is dropped once, when the last holder is gone;\n"
                 "if both threads use it, also guard it with a Mutex, since two threads must not use one %s at the same time:\n"
                 "%s\n"
                 "and lock it around each use (`val g = %s.lock()`, then `g.get()`)",
                 share, tn, guarded, rw ? name : "m");
    } else if (kind == NOCOPY_CAPTURE_PARALLEL_FOR) {
        snprintf(help, sizeof(help),
                 "make the value reference counted and guard it with a Mutex, since several worker threads must not use one %s at the same time:\n"
                 "%s\n"
                 "lock it in the parallel body (`val g = %s.lock()`, then use `g.get()`); "
                 "each worker then holds a reference, and the value is dropped once, when the last holder is gone",
                 tn, guarded, rw ? name : "m");
    } else {
        snprintf(help, sizeof(help),
                 "to share it with a closure that is stored, returned or outlives this block, make it reference counted:\n"
                 "%s\n"
                 "the closure then holds its own reference, and the value is dropped once, when the last holder is gone",
                 share);
    }
    Iron_Span decl = c->sym ? c->sym->span : (Iron_Span){0};
    /* A val / var symbol sits at its keyword: point at the name. */
    if (c->sym && c->sym->decl_node &&
        (c->sym->decl_node->kind == IRON_NODE_VAL_DECL || c->sym->decl_node->kind == IRON_NODE_VAR_DECL) &&
        decl.line == c->sym->decl_node->span.line && decl.col == c->sym->decl_node->span.col) {
        decl.col += 4;
        decl.end_line = decl.line;
        decl.end_col = decl.col + (uint32_t)strlen(name);
    }
    iron_diag_emit_labeled(ctx->diags, ctx->arena, IRON_DIAG_ERROR, IRON_ERR_COPY_OF_NOCOPY_TYPE,
                           at, msg, label, decl, rel, note, help);
}

/* stb_ds string hashmap entry (int value — we just use it as a set) */
typedef struct { char *key; int value; } StrSet;

/* Temporary capture accumulator entry (uses stb_ds dynamic array) */
typedef struct {
    const char      *name;
    struct Iron_Type *type;
    bool             is_mutable;
    bool             is_boxed;
    Iron_Span        span;
    struct Iron_Symbol *sym;
} TmpCapture;

/* ── Helpers ─────────────────────────────────────────────────────────────── */

/* Returns true if a symbol kind should never be treated as a capture. */
static bool sym_kind_is_non_capture(Iron_SymbolKind k) {
    switch ((int)(k)) {
        case IRON_SYM_FUNCTION:
        case IRON_SYM_METHOD:
        case IRON_SYM_TYPE:
        case IRON_SYM_ENUM:
        case IRON_SYM_ENUM_VARIANT:
        case IRON_SYM_INTERFACE:
        case IRON_SYM_FIELD:
            return true;
        /* -Wswitch-enum opt-out: IRON_SYM_VARIABLE and IRON_SYM_PARAM ARE
         * capturable and intentionally fall through to `false`. */
        default:
            return false;
    }
}

/* ── Capture collection ───────────────────────────────────────────────────── */

/* Forward declaration for mutual recursion. */
static void walk_node_for_lambdas(CaptureCtx *ctx, Iron_Node *node);

static StrSet *strset_copy(StrSet *s) {
    StrSet *out = NULL;
    for (ptrdiff_t i = 0; i < shlen(s); i++) shput(out, s[i].key, 1);
    return out;
}

/* The names a match pattern binds, nested patterns included. */
static void pattern_locals(Iron_Node *pat, StrSet **locals) {
    if (!pat || pat->kind != IRON_NODE_PATTERN) return;
    Iron_Pattern *p = (Iron_Pattern *)pat;
    for (int i = 0; i < p->binding_count; i++) {
        if (p->binding_names && p->binding_names[i])
            shput(*locals, (char *)p->binding_names[i], 1);
        if (p->nested_patterns && p->nested_patterns[i])
            pattern_locals(p->nested_patterns[i], locals);
    }
}

/* Each body collects its captures and reports releases into its own analysis. */
typedef struct {
    CaptureCtx *ctx;
    const char *body_kind;
    StrSet     *locals;
    StrSet     *seen;
    TmpCapture *captures;
} CaptureWalk;

static void report_captured_release(CaptureWalk *walk, Iron_Node *stmt,
                                    Iron_Node *expr, const char *verb) {
    if (!expr || expr->kind != IRON_NODE_IDENT) return;
    const char *name = ((Iron_Ident *)expr)->name;
    if (shgeti(walk->locals, name) >= 0) return;
    char msg[256];
    snprintf(msg, sizeof(msg), "cannot %s '%s' inside a %s that captured it",
             verb, name, walk->body_kind);
    iron_diag_emit(walk->ctx->diags, walk->ctx->arena, IRON_DIAG_ERROR,
                   IRON_ERR_FREE_NON_HEAP, stmt->span, msg,
                   "the body has its own copy of the binding; free or leak the heap"
                   " value in the function that allocated it");
}

static void collect_idents(Iron_Node *node, CaptureWalk *walk) {
    if (!node) return;
    switch ((int)(node->kind)) {
        case IRON_NODE_IDENT: {
            Iron_Ident *id = (Iron_Ident *)node;
            if (!id->resolved_sym) break;
            if (sym_kind_is_non_capture(id->resolved_sym->sym_kind)) break;
            if (id->resolved_sym->is_extern) break;
            /* Skip if declared inside this lambda */
            if (shgeti(walk->locals, id->name) >= 0) break;
            /* Skip if already recorded */
            if (shgeti(walk->seen, id->name) >= 0) break;
            /* It's a new capture */
            shput(walk->seen, id->name, 1);
            TmpCapture cap;
            cap.name       = id->resolved_sym->name;
            /* Prefer the typechecker-annotated resolved_type on the ident node.
             * resolver-owned symbols have type=NULL for variables (types are set
             * during type-checking in the typechecker's own scope chain, not back-
             * propagated to the resolver symbol). */
            cap.type       = id->resolved_type
                                 ? id->resolved_type
                                 : id->resolved_sym->type;
            /* The environment holds the binding's storage. A null test can
             * narrow a use inside the closure, but the lifted body still
             * unwraps that optional at the use, just like its caller. */
            Iron_Type *bound = id->resolved_sym->type;
            Iron_Node *decl = id->resolved_sym->decl_node;
            if (!bound && decl) {
                if (decl->kind == IRON_NODE_VAL_DECL && !((Iron_ValDecl *)decl)->binding_count)
                    bound = ((Iron_ValDecl *)decl)->declared_type;
                else if (decl->kind == IRON_NODE_VAR_DECL)
                    bound = ((Iron_VarDecl *)decl)->declared_type;
                else if (decl->kind == IRON_NODE_PARAM)
                    bound = ((Iron_Param *)decl)->resolved_type;
            }
            if (bound && bound->kind == IRON_TYPE_NULLABLE) cap.type = bound;
            cap.is_mutable = id->resolved_sym->is_mutable;
            cap.span       = id->span;
            cap.sym        = id->resolved_sym;
            /* A captured `var` local moves into a counted cell (#210). */
            cap.is_boxed = false;
            if (cap.is_mutable && id->resolved_sym->decl_node &&
                id->resolved_sym->decl_node->kind == IRON_NODE_VAR_DECL) {
                ((Iron_VarDecl *)id->resolved_sym->decl_node)->is_boxed = true;
                cap.is_boxed = true;
            }
            arrput(walk->captures, cap);
            break;
        }
        /* Do NOT recurse into a nested IRON_NODE_LAMBDA: it was analyzed
         * first (walk_node_for_lambdas goes inner-out). But every variable it
         * captures from outside this lambda must be captured here too, or
         * the inner closure has nothing to take it from (its env field was
         * filled from an undeclared value). */
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *inner = (Iron_LambdaExpr *)node;
            for (int i = 0; i < inner->capture_count; i++) {
                Iron_CaptureEntry *ic = &inner->captures[i];
                if (!ic->name || shgeti(walk->locals, ic->name) >= 0) continue;
                if (shgeti(walk->seen, ic->name) >= 0) {
                    for (ptrdiff_t k = 0; k < arrlen(walk->captures); k++)
                        if (strcmp(walk->captures[k].name, ic->name) == 0 && ic->is_mutable) {
                            walk->captures[k].is_mutable = true;
                            if (ic->is_boxed) walk->captures[k].is_boxed = true;
                        }
                    continue;
                }
                shput(walk->seen, ic->name, 1);
                TmpCapture cap;
                cap.name       = ic->name;
                cap.type       = ic->type;
                cap.is_mutable = ic->is_mutable;
                cap.is_boxed   = ic->is_boxed;
                cap.span       = ic->span;
                cap.sym        = ic->sym;
                arrput(walk->captures, cap);
            }
            break;
        }

        /* Recurse into all other node types that can contain expressions.
         * A name declared in a block is local from its declaration to the
         * end of that block (manual 4.1): before it, and outside the block,
         * the same name still reaches the binding of an enclosing scope,
         * which is then a capture (`val v = v + 1` reads the outer v). */
        case IRON_NODE_BLOCK: {
            Iron_Block *blk = (Iron_Block *)node;
            StrSet *saved = strset_copy(walk->locals);
            for (int i = 0; i < blk->stmt_count; i++) {
                collect_idents(blk->stmts[i], walk);
            }
            shfree(walk->locals);
            walk->locals = saved;
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            collect_idents(vd->init, walk);
            if (vd->name) shput(walk->locals, (char *)vd->name, 1);
            for (int i = 0; i < vd->binding_count; i++) {
                if (vd->binding_names && vd->binding_names[i])
                    shput(walk->locals, (char *)vd->binding_names[i], 1);
            }
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)node;
            collect_idents(vd->init, walk);
            if (vd->name) shput(walk->locals, (char *)vd->name, 1);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)node;
            collect_idents(as->target, walk);
            collect_idents(as->value, walk);
            break;
        }
        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *rs = (Iron_ReturnStmt *)node;
            collect_idents(rs->value, walk);
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            collect_idents(is->condition, walk);
            collect_idents(is->body, walk);
            for (int i = 0; i < is->elif_count; i++) {
                collect_idents(is->elif_conds[i], walk);
                collect_idents(is->elif_bodies[i], walk);
            }
            collect_idents(is->else_body, walk);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            collect_idents(ws->condition, walk);
            collect_idents(ws->body, walk);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            collect_idents(fs->iterable, walk);
            collect_idents(fs->pool_expr, walk);
            StrSet *saved = strset_copy(walk->locals);
            if (fs->var_name) shput(walk->locals, (char *)fs->var_name, 1);
            if (fs->var_name2) shput(walk->locals, (char *)fs->var_name2, 1);
            collect_idents(fs->body, walk);
            shfree(walk->locals);
            walk->locals = saved;
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            collect_idents(ms->subject, walk);
            for (int i = 0; i < ms->case_count; i++) {
                collect_idents(ms->cases[i], walk);
            }
            collect_idents(ms->else_body, walk);
            break;
        }
        case IRON_NODE_MATCH_CASE: {
            Iron_MatchCase *mc = (Iron_MatchCase *)node;
            collect_idents(mc->pattern, walk);
            StrSet *saved = strset_copy(walk->locals);
            pattern_locals(mc->pattern, &walk->locals);
            collect_idents(mc->body, walk);
            shfree(walk->locals);
            walk->locals = saved;
            break;
        }
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *be = (Iron_BinaryExpr *)node;
            collect_idents(be->left, walk);
            collect_idents(be->right, walk);
            break;
        }
        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *ue = (Iron_UnaryExpr *)node;
            collect_idents(ue->operand, walk);
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)node;
            collect_idents(ce->callee, walk);
            for (int i = 0; i < ce->arg_count; i++) {
                collect_idents(ce->args[i], walk);
            }
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
            collect_idents(mc->object, walk);
            for (int i = 0; i < mc->arg_count; i++) {
                collect_idents(mc->args[i], walk);
            }
            break;
        }
        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *fa = (Iron_FieldAccess *)node;
            collect_idents(fa->object, walk);
            break;
        }
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *ie = (Iron_IndexExpr *)node;
            collect_idents(ie->object, walk);
            collect_idents(ie->index, walk);
            break;
        }
        case IRON_NODE_SLICE: {
            Iron_SliceExpr *se = (Iron_SliceExpr *)node;
            collect_idents(se->object, walk);
            collect_idents(se->start, walk);
            collect_idents(se->end, walk);
            break;
        }
        case IRON_NODE_HEAP: {
            Iron_HeapExpr *he = (Iron_HeapExpr *)node;
            /* `heap(in: a) T()` reads the arena binding too (inside a spawn
             * or parallel for body it was not captured: C compile error). */
            collect_idents(he->arena_expr, walk);
            collect_idents(he->inner, walk);
            break;
        }
        case IRON_NODE_RC: {
            Iron_RcExpr *re = (Iron_RcExpr *)node;
            collect_idents(re->inner, walk);
            break;
        }
        case IRON_NODE_COMPTIME: {
            Iron_ComptimeExpr *ce = (Iron_ComptimeExpr *)node;
            collect_idents(ce->inner, walk);
            break;
        }
        case IRON_NODE_IS: {
            Iron_IsExpr *ie = (Iron_IsExpr *)node;
            collect_idents(ie->expr, walk);
            break;
        }
        case IRON_NODE_AWAIT: {
            Iron_AwaitExpr *ae = (Iron_AwaitExpr *)node;
            collect_idents(ae->handle, walk);
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *ce = (Iron_ConstructExpr *)node;
            for (int i = 0; i < ce->arg_count; i++) {
                collect_idents(ce->args[i], walk);
            }
            break;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            /* `Tok.Pair(a, b)`: the payload arguments may be captures. */
            Iron_EnumConstruct *ec = (Iron_EnumConstruct *)node;
            for (int i = 0; i < ec->arg_count; i++) {
                collect_idents(ec->args[i], walk);
            }
            break;
        }
        case IRON_NODE_IN_ARENA: {
            Iron_InArenaBlock *ia = (Iron_InArenaBlock *)node;
            collect_idents(ia->arena_expr, walk);
            collect_idents(ia->body, walk);
            break;
        }
        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *al = (Iron_ArrayLit *)node;
            collect_idents(al->size, walk);
            for (int i = 0; i < al->element_count; i++) {
                collect_idents(al->elements[i], walk);
            }
            break;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *is = (Iron_InterpString *)node;
            for (int i = 0; i < is->part_count; i++) {
                collect_idents(is->parts[i], walk);
            }
            break;
        }
        case IRON_NODE_FREE: {
            Iron_FreeStmt *fs = (Iron_FreeStmt *)node;
            report_captured_release(walk, node, fs->expr, "free");
            collect_idents(fs->expr, walk);
            break;
        }
        case IRON_NODE_LEAK: {
            Iron_LeakStmt *ls = (Iron_LeakStmt *)node;
            report_captured_release(walk, node, ls->expr, "leak");
            collect_idents(ls->expr, walk);
            break;
        }
        case IRON_NODE_DEFER: {
            Iron_DeferStmt *ds = (Iron_DeferStmt *)node;
            collect_idents(ds->expr, walk);
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)node;
            collect_idents(ss->pool_expr, walk);
            collect_idents(ss->body, walk);
            break;
        }
        /* -Wswitch-enum opt-out: collect_idents walks every expression-bearing
         * kind; leaf nodes (literals, self, super) have no identifiers of
         * their own and intentionally fall through. */
        default:
            break;
    }
}

/* Takes ownership of the body's locals. The caller owns the captures. */
static TmpCapture *collect_body_captures(CaptureCtx *ctx, Iron_Node *body,
                                         StrSet *locals, const char *body_kind) {
    CaptureWalk walk = { .ctx = ctx, .body_kind = body_kind, .locals = locals };
    collect_idents(body, &walk);
    shfree(walk.locals);
    shfree(walk.seen);
    return walk.captures;
}

/* Core capture analysis for a single lambda node. */
static void find_captures(CaptureCtx *ctx, Iron_LambdaExpr *le) {
    /* Build the locals set: lambda's own params */
    StrSet *locals = NULL;
    for (int i = 0; i < le->param_count; i++) {
        Iron_Node *p = le->params[i];
        if (!p) continue;
        if (p->kind == IRON_NODE_PARAM) {
            Iron_Param *param = (Iron_Param *)p;
            shput(locals, param->name, 1);
        }
    }
    /* The body's own declarations become local as the walk reaches them
     * (collect_idents), so a name read before a shadowing declaration is
     * still captured from the enclosing scope. */

    /* Collect captures via ident walk */
    TmpCapture *captures = collect_body_captures(ctx, le->body, locals, "lambda");

    /* Copy to arena-allocated array */
    int count = arrlen(captures);
    if (count > 0) {
        Iron_CaptureEntry *arr = iron_arena_alloc(
            ctx->arena, (size_t)count * sizeof(Iron_CaptureEntry),
            _Alignof(Iron_CaptureEntry));
        if (!arr) { /* HARD-09 REPLACE (capture.c:find_captures arr) */ return; }
        for (int i = 0; i < count; i++) {
            arr[i].name       = iron_arena_strdup(ctx->arena, captures[i].name,
                                                  strlen(captures[i].name));
            if (!arr[i].name) { /* HARD-09 REPLACE (capture.c:find_captures name) */ return; }
            arr[i].type       = captures[i].type;
            arr[i].is_mutable = captures[i].is_mutable;
            arr[i].is_boxed   = captures[i].is_boxed;
            arr[i].span       = captures[i].span;
            arr[i].sym        = captures[i].sym;
            arr[i].in_place   = reads_global_in_place(ctx, &arr[i]);
        }
        le->captures      = arr;
        le->capture_count = count;

        /* A callee that keeps the closure (stores it, a constructor, push)
         * would keep the borrow past the call too. */
        if (ctx->lambda_use != LUSE_ARG_BORROW) {
            check_reference_capture(ctx, arr, count, le->span, le);
            /* A view borrows its source for the block it lives in (manual
             * 2.15): the closure may use it only during the call. */
            for (int ci = 0; ci < count; ci++) {
                if (!arr[ci].type || arr[ci].type->kind != IRON_TYPE_VIEW) continue;
                char msg[320];
                snprintf(msg, sizeof(msg),
                         "closure captures view '%s', which must not outlive its block",
                         arr[ci].name ? arr[ci].name : "?");
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR, IRON_ERR_VIEW_ESCAPE,
                               le->span, msg,
                               "pass the closure directly as a call argument, or capture the "
                               "source (a list or String) instead of the view");
                break;
            }
            for (int ci = 0; ci < count; ci++) {
                if (!capture_only_borrows(ctx, &arr[ci])) continue;
                report_list_capture(ctx, &arr[ci], "closure",
                    ctx->lambda_use == LUSE_ARG_KEEPS || ctx->lambda_use == LUSE_FIELD ||
                    ctx->lambda_use == LUSE_LIST
                    ? "the callee keeps the closure (it stores it), so the closure outlives the borrow: "
                      "share the owner through shared, or pass the list as a parameter using copy() or take() when calling the closure"
                    : "a closure bound, returned or stored outlives the borrow: "
                      "share the owner through shared, pass the closure directly to a borrowing callee, "
                      "or give it a list parameter and pass a copy() or take() result when calling it");
                break;
            }
        }

        /* nocopy values (#512): borrowed by a closure the callee only
         * calls during the call, an error anywhere else. An interface
         * value is borrowed the same way there (#1376): the env points at
         * the binding and makes no copy of it. */
        for (int ci = 0; ci < count; ci++) {
            const struct Iron_Type *nc = capture_nocopy_part(ctx, &arr[ci]);
            if (!nc) {
                const struct Iron_Type *kept = capture_kept_nocopy_part(ctx, &arr[ci]);
                if (ctx->lambda_use == LUSE_ARG_BORROW &&
                    (kept || capture_borrows_interface(&arr[ci])))
                    arr[ci].is_borrowed = true;
                else if (kept && !capture_only_borrows(ctx, &arr[ci]))
                    /* (one that holds a list is E0328, reported above) */
                    report_nocopy_capture(ctx, &arr[ci], kept, NOCOPY_CAPTURE_CLOSURE, le->span);
                continue;
            }
            if (ctx->lambda_use == LUSE_ARG_BORROW) arr[ci].is_borrowed = true;
            else report_nocopy_capture(ctx, &arr[ci], nc, NOCOPY_CAPTURE_CLOSURE, le->span);
        }

        /* A local var belongs to this invocation, even when a nested
         * lambda reaches it through another lambda's capture. A mutable
         * parameter or a global still belongs to the caller or program. */
        if (ctx->readonly_context) {
            for (int ci = 0; ci < count; ci++) {
                if (arr[ci].is_mutable) {
                    const Iron_Node *decl = arr[ci].sym ? arr[ci].sym->decl_node : NULL;
                    if (decl && decl->kind == IRON_NODE_VAR_DECL &&
                        !((const Iron_VarDecl *)decl)->is_global)
                        continue;
                    char cap_msg[256];
                    snprintf(cap_msg, sizeof(cap_msg),
                             "cannot capture mutable binding '%s' in readonly closure",
                             arr[ci].name ? arr[ci].name : "?");
                    iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR,
                                   IRON_ERR_READONLY_PARAM_MUTATION,
                                   le->span, cap_msg,
                                   "a closure in a readonly method can only change a local var: capture a val copy instead");
                }
            }
        }
    } else {
        le->captures      = NULL;
        le->capture_count = 0;
    }

    /* Cleanup stb_ds temporaries */
    arrfree(captures);
}

/* Core capture analysis for a spawn block (Iron_SpawnStmt).
 * Spawn blocks can capture outer-scope variables by value (read-only captures
 * for val-bindings, or pointer captures for var-bindings). */
static void find_spawn_captures(CaptureCtx *ctx, Iron_SpawnStmt *ss) {
    /* The body's own declarations become local as the walk reaches them
     * (collect_idents), as for lambdas: a name read before a shadowing
     * declaration in the body is still captured from the enclosing scope
     * (collected up front, it was taken for the local and the capture was
     * missed: C compile error). */
    TmpCapture *captures = collect_body_captures(ctx, ss->body, NULL, "spawn body");

    /* Copy to arena-allocated array */
    int count = (int)arrlen(captures);
    if (count > 0) {
        Iron_CaptureEntry *arr = iron_arena_alloc(
            ctx->arena, (size_t)count * sizeof(Iron_CaptureEntry),
            _Alignof(Iron_CaptureEntry));
        if (!arr) { /* HARD-09 REPLACE (capture.c:find_spawn_captures arr) */ return; }
        for (int i = 0; i < count; i++) {
            arr[i].name       = iron_arena_strdup(ctx->arena, captures[i].name,
                                                  strlen(captures[i].name));
            if (!arr[i].name) { /* HARD-09 REPLACE (capture.c:find_spawn_captures name) */ return; }
            arr[i].type       = captures[i].type;
            arr[i].is_mutable = captures[i].is_mutable;
            arr[i].is_boxed   = captures[i].is_boxed;
            arr[i].span       = captures[i].span;
            arr[i].sym        = captures[i].sym;
            arr[i].in_place   = reads_global_in_place(ctx, &arr[i]);
        }
        ss->captures      = arr;
        ss->capture_count = count;

        /* An await that a return, break or continue may skip, or that only
         * a branch runs, leaves the task running past the list. */
        if (!ctx->spawn_strict_await) {
            check_reference_capture(ctx, arr, count, ss->span, NULL);
            for (int ci = 0; ci < count; ci++) {
                if (!arr[ci].type || arr[ci].type->kind != IRON_TYPE_VIEW) continue;
                char msg[320];
                snprintf(msg, sizeof(msg),
                         "spawn captures view '%s', which must not outlive its block",
                         arr[ci].name ? arr[ci].name : "?");
                iron_diag_emit(ctx->diags, ctx->arena, IRON_DIAG_ERROR, IRON_ERR_VIEW_ESCAPE,
                               ss->span, msg,
                               "await the handle in the same block (`val h = spawn(...) {...}` "
                               "then `await h`)");
                break;
            }
            for (int ci = 0; ci < count; ci++) {
                if (!capture_only_borrows(ctx, &arr[ci])) continue;
                report_list_capture(ctx, &arr[ci], "spawn",
                    "await the handle in the same block (`val h = spawn(...) {...}` "
                    "then `await h`, with no return, break or continue before it), "
                    "or capture a shared owner. Create that owner with copy() for independent contents or take() to transfer them");
                break;
            }
        }

        /* nocopy values (#512): borrowed by a task surely awaited in the
         * block that starts it, an error otherwise. */
        for (int ci = 0; ci < count; ci++) {
            const struct Iron_Type *nc = capture_nocopy_part(ctx, &arr[ci]);
            if (!nc) {
                /* (an interface value is borrowed the same way, #1376) */
                const struct Iron_Type *kept = capture_kept_nocopy_part(ctx, &arr[ci]);
                if (ctx->spawn_strict_await && (kept || capture_borrows_interface(&arr[ci])))
                    arr[ci].is_borrowed = true;
                else if (kept && !capture_only_borrows(ctx, &arr[ci]))
                    /* (one that holds a list is E0328, reported above) */
                    report_nocopy_capture(ctx, &arr[ci], kept, NOCOPY_CAPTURE_SPAWN, ss->span);
                continue;
            }
            if (ctx->spawn_strict_await) arr[ci].is_borrowed = true;
            else report_nocopy_capture(ctx, &arr[ci], nc, NOCOPY_CAPTURE_SPAWN, ss->span);
        }
    } else {
        ss->captures      = NULL;
        ss->capture_count = 0;
    }

    arrfree(captures);
}

/* Core capture analysis for a parallel-for body (Iron_ForStmt with is_parallel).
 * The loop variable is a local; any other outer-scope references are captures. */
static void find_pfor_captures(CaptureCtx *ctx, Iron_ForStmt *fs) {
    /* Locals: the loop variable; the body's own declarations become local
     * as collect_idents reaches them (see find_spawn_captures). */
    StrSet *locals = NULL;
    shput(locals, fs->var_name, 1);
    if (fs->var_name2) shput(locals, fs->var_name2, 1);

    /* Collect captures via ident walk (also walk iterable for range expr) */
    TmpCapture *captures = collect_body_captures(ctx, fs->body, locals, "parallel for body");

    /* Copy to arena-allocated array */
    int count = (int)arrlen(captures);
    if (count > 0) {
        Iron_CaptureEntry *arr = iron_arena_alloc(
            ctx->arena, (size_t)count * sizeof(Iron_CaptureEntry),
            _Alignof(Iron_CaptureEntry));
        if (!arr) { /* HARD-09 REPLACE (capture.c:find_pfor_captures arr) */ return; }
        for (int i = 0; i < count; i++) {
            arr[i].name       = iron_arena_strdup(ctx->arena, captures[i].name,
                                                  strlen(captures[i].name));
            if (!arr[i].name) { /* HARD-09 REPLACE (capture.c:find_pfor_captures name) */ return; }
            arr[i].type       = captures[i].type;
            arr[i].is_mutable = captures[i].is_mutable;
            arr[i].is_boxed   = captures[i].is_boxed;
            arr[i].span       = captures[i].span;
            arr[i].sym        = captures[i].sym;
            arr[i].in_place   = reads_global_in_place(ctx, &arr[i]);
        }
        fs->pfor_captures      = arr;
        fs->pfor_capture_count = count;

        /* The nocopy borrow rule deliberately has only two forms: a lambda
         * argument whose callee only calls it, and a surely awaited spawn.
         * A parallel for has several workers, so sharing requires rc plus a
         * lock rather than copying the single-owner value (#703). */
        for (int ci = 0; ci < count; ci++) {
            const struct Iron_Type *nc = capture_nocopy_part(ctx, &arr[ci]);
            if (nc)
                report_nocopy_capture(ctx, &arr[ci], nc,
                                      NOCOPY_CAPTURE_PARALLEL_FOR, fs->span);
        }
    } else {
        fs->pfor_captures      = NULL;
        fs->pfor_capture_count = 0;
    }

    arrfree(captures);
}

/* ── Lambda walker ────────────────────────────────────────────────────────── */

/* Walk `child` with the lambda use `use` (it applies only if `child` is
 * itself a lambda literal: walk_node_for_lambdas clears it otherwise). */
static void walk_with_use(CaptureCtx *ctx, Iron_Node *child, int use, const char *name) {
    int su = ctx->lambda_use;
    const char *sn = ctx->lambda_use_name;
    ctx->lambda_use = use;
    ctx->lambda_use_name = name;
    walk_node_for_lambdas(ctx, child);
    ctx->lambda_use = su;
    ctx->lambda_use_name = sn;
}

/* Walk the arguments of a call or method call: a lambda literal argument
 * borrows only when the callee does not keep it. */
static void walk_call_args(CaptureCtx *ctx, Iron_Node *call, Iron_Node **args, int argc) {
    for (int i = 0; i < argc; i++) {
        bool prev = ctx->lambda_is_call_arg;
        ctx->lambda_is_call_arg = args[i] && args[i]->kind == IRON_NODE_LAMBDA;
        int use = LUSE_OTHER;
        const char *nm = NULL;
        if (ctx->lambda_is_call_arg) {
            switch (lambda_arg_verdict(ctx, call, i, &nm)) {
                case VERDICT_BORROWS: use = LUSE_ARG_BORROW; break;
                case VERDICT_FIELD:   use = LUSE_FIELD; break;
                case VERDICT_LIST:    use = LUSE_LIST; break;
                case VERDICT_KEEPS:   use = LUSE_ARG_KEEPS; break;
            }
        }
        walk_with_use(ctx, args[i], use, nm);
        ctx->lambda_is_call_arg = prev;
    }
}

static void walk_node_for_lambdas(CaptureCtx *ctx, Iron_Node *node) {
    if (!node) return;
    /* HARD-05: cancel poll at recursive walker entry. */
    if (iron_cancel_requested(ctx->cancel_flag)) return;
    /* A lambda use describes the node it was set for, never a node below. */
    if (node->kind != IRON_NODE_LAMBDA && ctx->lambda_use != LUSE_OTHER) {
        walk_with_use(ctx, node, LUSE_OTHER, NULL);
        return;
    }
    switch ((int)(node->kind)) {
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)node;
            bool is_arg = ctx->lambda_is_call_arg;
            int use = ctx->lambda_use;
            const char *use_name = ctx->lambda_use_name;
            /* Process nested lambdas first */
            ctx->lambda_is_call_arg = false;
            ctx->lambda_use = LUSE_OTHER;
            ctx->lambda_use_name = NULL;
            walk_node_for_lambdas(ctx, le->body);
            ctx->lambda_is_call_arg = is_arg;
            ctx->lambda_use = use;
            ctx->lambda_use_name = use_name;
            /* Now analyze this lambda */
            find_captures(ctx, le);
            break;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *blk = (Iron_Block *)node;
            for (int i = 0; i < blk->stmt_count; i++) {
                Iron_Node *st = blk->stmts[i];
                /* `val h = spawn(...) {...}` awaited later in this block. */
                bool prev_strict = ctx->spawn_strict_await;
                bool prev_stmt = ctx->spawn_is_stmt;
                ctx->spawn_strict_await = false;
                ctx->spawn_is_stmt = st && st->kind == IRON_NODE_SPAWN;
                if (st && st->kind == IRON_NODE_VAL_DECL) {
                    Iron_ValDecl *vd = (Iron_ValDecl *)st;
                    if (vd->init && vd->init->kind == IRON_NODE_SPAWN && vd->name)
                        ctx->spawn_strict_await = spawn_surely_awaited(blk, i, vd->name);
                } else if (st && st->kind == IRON_NODE_VAR_DECL) {
                    Iron_VarDecl *vd = (Iron_VarDecl *)st;
                    if (vd->init && vd->init->kind == IRON_NODE_SPAWN && vd->name)
                        ctx->spawn_strict_await = spawn_surely_awaited(blk, i, vd->name);
                }
                walk_node_for_lambdas(ctx, st);
                ctx->spawn_strict_await = prev_strict;
                ctx->spawn_is_stmt = prev_stmt;
            }
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            walk_with_use(ctx, vd->init, LUSE_BOUND, vd->name ? vd->name : "the tuple");
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)node;
            walk_with_use(ctx, vd->init, LUSE_BOUND, vd->name);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)node;
            Iron_Node *t = as->target;
            if (t && t->kind == IRON_NODE_IDENT)
                walk_with_use(ctx, as->value, LUSE_ASSIGNED, ((Iron_Ident *)t)->name);
            else if (t && t->kind == IRON_NODE_FIELD_ACCESS)
                walk_with_use(ctx, as->value, LUSE_FIELD_ASSIGN, ((Iron_FieldAccess *)t)->field);
            else if (t && t->kind == IRON_NODE_INDEX)
                walk_with_use(ctx, as->value, LUSE_LIST, NULL);
            else
                walk_node_for_lambdas(ctx, as->value);
            /* A lambda in the target (`xs[pick(func() { n += 1 })] = v`)
             * captures as any other: left unwalked, it was built without
             * its environment (#2892). */
            if (t && t->kind != IRON_NODE_IDENT) walk_node_for_lambdas(ctx, t);
            break;
        }
        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *rs = (Iron_ReturnStmt *)node;
            walk_with_use(ctx, rs->value, LUSE_RETURNED, ctx->func_name);
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            walk_node_for_lambdas(ctx, is->condition);
            walk_node_for_lambdas(ctx, is->body);
            for (int i = 0; i < is->elif_count; i++) {
                walk_node_for_lambdas(ctx, is->elif_conds[i]);
                walk_node_for_lambdas(ctx, is->elif_bodies[i]);
            }
            walk_node_for_lambdas(ctx, is->else_body);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            walk_node_for_lambdas(ctx, ws->condition);
            walk_node_for_lambdas(ctx, ws->body);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            walk_node_for_lambdas(ctx, fs->iterable);
            walk_node_for_lambdas(ctx, fs->pool_expr);
            walk_node_for_lambdas(ctx, fs->body);
            /* Perform capture analysis for parallel-for bodies */
            if (fs->is_parallel) {
                find_pfor_captures(ctx, fs);
            }
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *ms = (Iron_MatchStmt *)node;
            walk_node_for_lambdas(ctx, ms->subject);
            for (int i = 0; i < ms->case_count; i++) {
                walk_node_for_lambdas(ctx, ms->cases[i]);
            }
            walk_node_for_lambdas(ctx, ms->else_body);
            break;
        }
        case IRON_NODE_MATCH_CASE: {
            Iron_MatchCase *mc = (Iron_MatchCase *)node;
            walk_node_for_lambdas(ctx, mc->body);
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)node;
            walk_node_for_lambdas(ctx, ce->callee);
            walk_call_args(ctx, node, ce->args, ce->arg_count);
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)node;
            walk_node_for_lambdas(ctx, mc->object);
            walk_call_args(ctx, node, mc->args, mc->arg_count);
            break;
        }
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *be = (Iron_BinaryExpr *)node;
            walk_node_for_lambdas(ctx, be->left);
            walk_node_for_lambdas(ctx, be->right);
            break;
        }
        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *ue = (Iron_UnaryExpr *)node;
            walk_node_for_lambdas(ctx, ue->operand);
            break;
        }
        case IRON_NODE_FIELD_ACCESS: {
            Iron_FieldAccess *fa = (Iron_FieldAccess *)node;
            walk_node_for_lambdas(ctx, fa->object);
            break;
        }
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *ie = (Iron_IndexExpr *)node;
            walk_node_for_lambdas(ctx, ie->object);
            walk_node_for_lambdas(ctx, ie->index);
            break;
        }
        case IRON_NODE_SLICE: {
            Iron_SliceExpr *se = (Iron_SliceExpr *)node;
            walk_node_for_lambdas(ctx, se->object);
            walk_node_for_lambdas(ctx, se->start);
            walk_node_for_lambdas(ctx, se->end);
            break;
        }
        case IRON_NODE_HEAP: {
            Iron_HeapExpr *he = (Iron_HeapExpr *)node;
            walk_node_for_lambdas(ctx, he->arena_expr);
            walk_node_for_lambdas(ctx, he->inner);
            break;
        }
        case IRON_NODE_RC: {
            Iron_RcExpr *re = (Iron_RcExpr *)node;
            walk_node_for_lambdas(ctx, re->inner);
            break;
        }
        case IRON_NODE_COMPTIME: {
            Iron_ComptimeExpr *ce = (Iron_ComptimeExpr *)node;
            walk_node_for_lambdas(ctx, ce->inner);
            break;
        }
        case IRON_NODE_IS: {
            Iron_IsExpr *ie = (Iron_IsExpr *)node;
            walk_node_for_lambdas(ctx, ie->expr);
            break;
        }
        case IRON_NODE_AWAIT: {
            Iron_AwaitExpr *ae = (Iron_AwaitExpr *)node;
            bool prev_strict = ctx->spawn_strict_await;
            bool prev_stmt = ctx->spawn_is_stmt;
            if (ae->handle && ae->handle->kind == IRON_NODE_SPAWN) {
                ctx->spawn_strict_await = true;
                ctx->spawn_is_stmt = false;
            }
            walk_node_for_lambdas(ctx, ae->handle);
            ctx->spawn_strict_await = prev_strict;
            ctx->spawn_is_stmt = prev_stmt;
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            Iron_ConstructExpr *ce = (Iron_ConstructExpr *)node;
            for (int i = 0; i < ce->arg_count; i++) {
                walk_with_use(ctx, ce->args[i], LUSE_FIELD, ce->type_name);
            }
            break;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            /* A payload is stored in the enum value like a field (#1206:
             * a lambda payload was never analyzed, and the C named its
             * captures as globals). */
            Iron_EnumConstruct *ec = (Iron_EnumConstruct *)node;
            for (int i = 0; i < ec->arg_count; i++) {
                walk_with_use(ctx, ec->args[i], LUSE_FIELD, ec->enum_name);
            }
            break;
        }
        case IRON_NODE_ARRAY_LIT: {
            Iron_ArrayLit *al = (Iron_ArrayLit *)node;
            walk_node_for_lambdas(ctx, al->size);
            for (int i = 0; i < al->element_count; i++) {
                walk_with_use(ctx, al->elements[i], LUSE_LIST, NULL);
            }
            break;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *is = (Iron_InterpString *)node;
            for (int i = 0; i < is->part_count; i++) {
                walk_node_for_lambdas(ctx, is->parts[i]);
            }
            break;
        }
        case IRON_NODE_FREE: {
            Iron_FreeStmt *fs = (Iron_FreeStmt *)node;
            walk_node_for_lambdas(ctx, fs->expr);
            break;
        }
        case IRON_NODE_LEAK: {
            Iron_LeakStmt *ls = (Iron_LeakStmt *)node;
            walk_node_for_lambdas(ctx, ls->expr);
            break;
        }
        case IRON_NODE_DEFER: {
            Iron_DeferStmt *ds = (Iron_DeferStmt *)node;
            walk_node_for_lambdas(ctx, ds->expr);
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)node;
            /* Whether this spawn is surely awaited describes it alone. */
            bool strict = ctx->spawn_strict_await, is_stmt = ctx->spawn_is_stmt;
            ss->surely_awaited = strict;
            ctx->spawn_strict_await = false;
            ctx->spawn_is_stmt = false;
            walk_node_for_lambdas(ctx, ss->pool_expr);
            walk_node_for_lambdas(ctx, ss->body);
            ctx->spawn_strict_await = strict;
            ctx->spawn_is_stmt = is_stmt;
            /* Perform capture analysis for spawn block body */
            find_spawn_captures(ctx, ss);
            break;
        }
        /* An `in a { }` body: a lambda, spawn or parallel for in it had no
         * capture analysis (its captures were undeclared in the C). */
        case IRON_NODE_IN_ARENA: {
            Iron_InArenaBlock *ia = (Iron_InArenaBlock *)node;
            walk_node_for_lambdas(ctx, ia->arena_expr);
            walk_node_for_lambdas(ctx, ia->body);
            break;
        }
        /* -Wswitch-enum opt-out: walk_node_for_lambdas is a generic AST
         * walker; every kind that does not contain a lambda / spawn / pfor
         * is a valid no-op. */
        default:
            break;
    }
}

/* ── Verbose report helpers ───────────────────────────────────────────────── */

/* Walk the AST and print capture info for every lambda/spawn/pfor found.
 * Called by iron_capture_verbose_report only when --verbose is active. */
static void verbose_walk(Iron_Node *node, Iron_Arena *arena, int depth) {
    if (!node) return;
    switch ((int)(node->kind)) {
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)node;
            fprintf(stderr, "  [capture] lambda at %s:%u captures %d variable(s):\n",
                    le->span.filename ? le->span.filename : "<unknown>",
                    le->span.line,
                    le->capture_count);
            for (int i = 0; i < le->capture_count; i++) {
                const char *kind = le->captures[i].is_mutable ? "var (ref)" : "val (copy)";
                const char *type_str = le->captures[i].type
                    ? iron_type_to_string(le->captures[i].type, arena)
                    : "?";
                fprintf(stderr, "            %s: %s  [%s]\n",
                        le->captures[i].name, type_str, kind);
            }
            /* Recurse into the body for nested lambdas */
            verbose_walk(le->body, arena, depth + 1);
            break;
        }
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *ss = (Iron_SpawnStmt *)node;
            fprintf(stderr, "  [capture] spawn at %s:%u captures %d variable(s):\n",
                    ss->span.filename ? ss->span.filename : "<unknown>",
                    ss->span.line,
                    ss->capture_count);
            for (int i = 0; i < ss->capture_count; i++) {
                const char *kind = ss->captures[i].is_mutable ? "var (ref)" : "val (copy)";
                const char *type_str = ss->captures[i].type
                    ? iron_type_to_string(ss->captures[i].type, arena)
                    : "?";
                fprintf(stderr, "            %s: %s  [%s]\n",
                        ss->captures[i].name, type_str, kind);
            }
            verbose_walk(ss->pool_expr, arena, depth);
            verbose_walk(ss->body, arena, depth);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *fs = (Iron_ForStmt *)node;
            if (fs->is_parallel && fs->pfor_capture_count > 0) {
                fprintf(stderr, "  [capture] pfor at %s:%u captures %d variable(s):\n",
                        fs->span.filename ? fs->span.filename : "<unknown>",
                        fs->span.line,
                        fs->pfor_capture_count);
                for (int i = 0; i < fs->pfor_capture_count; i++) {
                    const char *kind = fs->pfor_captures[i].is_mutable ? "var (ref)" : "val (copy)";
                    const char *type_str = fs->pfor_captures[i].type
                        ? iron_type_to_string(fs->pfor_captures[i].type, arena)
                        : "?";
                    fprintf(stderr, "            %s: %s  [%s]\n",
                            fs->pfor_captures[i].name, type_str, kind);
                }
            }
            verbose_walk(fs->iterable, arena, depth);
            verbose_walk(fs->body, arena, depth);
            break;
        }
        case IRON_NODE_BLOCK: {
            Iron_Block *blk = (Iron_Block *)node;
            for (int i = 0; i < blk->stmt_count; i++) {
                verbose_walk(blk->stmts[i], arena, depth);
            }
            break;
        }
        case IRON_NODE_VAL_DECL: {
            Iron_ValDecl *vd = (Iron_ValDecl *)node;
            verbose_walk(vd->init, arena, depth);
            break;
        }
        case IRON_NODE_VAR_DECL: {
            Iron_VarDecl *vd = (Iron_VarDecl *)node;
            verbose_walk(vd->init, arena, depth);
            break;
        }
        case IRON_NODE_IF: {
            Iron_IfStmt *is = (Iron_IfStmt *)node;
            verbose_walk(is->condition, arena, depth);
            verbose_walk(is->body, arena, depth);
            for (int i = 0; i < is->elif_count; i++) {
                verbose_walk(is->elif_bodies[i], arena, depth);
            }
            verbose_walk(is->else_body, arena, depth);
            break;
        }
        case IRON_NODE_WHILE: {
            Iron_WhileStmt *ws = (Iron_WhileStmt *)node;
            verbose_walk(ws->body, arena, depth);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)node;
            verbose_walk(as->target, arena, depth);
            verbose_walk(as->value, arena, depth);
            break;
        }
        case IRON_NODE_RETURN: {
            Iron_ReturnStmt *rs = (Iron_ReturnStmt *)node;
            verbose_walk(rs->value, arena, depth);
            break;
        }
        case IRON_NODE_CALL: {
            Iron_CallExpr *ce = (Iron_CallExpr *)node;
            verbose_walk(ce->callee, arena, depth);
            for (int i = 0; i < ce->arg_count; i++) {
                verbose_walk(ce->args[i], arena, depth);
            }
            break;
        }
        /* -Wswitch-enum opt-out: verbose_walk is a debugging dumper that
         * only descends into the kinds it explicitly handles. */
        default:
            break;
    }
}

/* ── Public API ───────────────────────────────────────────────────────────── */

void iron_capture_analyze(Iron_Program *program, Iron_Scope *global_scope,
                          Iron_Arena *arena, Iron_DiagList *diags,
                          const _Atomic bool *cancel_flag) {
    if (!program) return;
    /* HARD-05: pre-entry cancel check. */
    if (iron_cancel_requested(cancel_flag)) return;
    (void)global_scope; /* not needed: resolved_sym already attached to idents */

    CaptureCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.arena            = arena;
    ctx.diags            = diags;
    ctx.lambda_is_call_arg = false;
    ctx.cancel_flag      = cancel_flag;
    ctx.readonly_context = false;
    ctx.program          = program;
    sh_new_strdup(ctx.methods);
    sh_new_strdup(ctx.reported);
    compute_param_escapes(&ctx);

    for (int i = 0; i < program->decl_count; i++) {
        /* HARD-05: cancel poll inside top-level decl loop. */
        if (iron_cancel_requested(cancel_flag)) break;
        Iron_Node *decl = program->decls[i];
        if (!decl) continue;
        switch ((int)(decl->kind)) {
            case IRON_NODE_FUNC_DECL: {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
                /* Phase 22 OQ-04: set readonly_context from AST is_readonly flag
                 * per RESEARCH Pitfall 4 (TypeCtx not available post-typecheck). */
                bool prev_readonly = ctx.readonly_context;
                ctx.readonly_context = fd->is_readonly;
                ctx.func_name = fd->name;
                ctx.func_body = fd->body;
                if (fd->body) walk_node_for_lambdas(&ctx, fd->body);
                ctx.readonly_context = prev_readonly;
                break;
            }
            case IRON_NODE_METHOD_DECL: {
                Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
                /* Phase 22 OQ-04: set readonly_context from AST is_readonly flag;
                 * pure methods also set readonly_context since pure >= readonly. */
                bool prev_readonly = ctx.readonly_context;
                ctx.readonly_context = (md->is_readonly || md->is_pure);
                ctx.func_name = md->method_name;
                ctx.func_body = md->body;
                if (md->body) walk_node_for_lambdas(&ctx, md->body);
                ctx.readonly_context = prev_readonly;
                break;
            }
            /* The initializer of a global holds code too: the lambdas in it,
             * and the lambdas, tasks and parallel loops in those (#2685). */
            case IRON_NODE_VAL_DECL:
            case IRON_NODE_VAR_DECL:
                ctx.func_name = decl->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)decl)->name
                                                                 : ((Iron_VarDecl *)decl)->name;
                ctx.func_body = decl;
                ctx.in_initializer = true;
                walk_node_for_lambdas(&ctx, decl);
                ctx.in_initializer = false;
                break;
            /* -Wswitch-enum opt-out: no other declaration holds code. */
            default:
                break;
        }
    }
    hmfree(ctx.param_escape);
    shfree(ctx.methods);
    shfree(ctx.reported);
}

void iron_capture_verbose_report(Iron_Program *program, Iron_Arena *arena) {
    if (!program) return;

    int total_lambdas = 0;
    int capturing_lambdas = 0;

    /* Count pass: walk all top-level declarations */
    for (int i = 0; i < program->decl_count; i++) {
        Iron_Node *decl = program->decls[i];
        if (!decl) continue;
        switch ((int)(decl->kind)) {
            case IRON_NODE_FUNC_DECL: {
                Iron_FuncDecl *fd = (Iron_FuncDecl *)decl;
                if (fd->body) verbose_walk(fd->body, arena, 0);
                break;
            }
            case IRON_NODE_METHOD_DECL: {
                Iron_MethodDecl *md = (Iron_MethodDecl *)decl;
                if (md->body) verbose_walk(md->body, arena, 0);
                break;
            }
            case IRON_NODE_VAL_DECL:
            case IRON_NODE_VAR_DECL:
                verbose_walk(decl, arena, 0);
                break;
            /* -Wswitch-enum opt-out: no other declaration holds code. */
            default:
                break;
        }
    }
    (void)total_lambdas;
    (void)capturing_lambdas;
}
