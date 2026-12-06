/* B2: a consumed binding is not used again
 * (docs/plans/2026-12-05-borrow-checker-design.md, "Rules").
 *
 * `free x` ends the value a local binding holds. Until the binding is
 * assigned again, any use of it is a use after free, and a second free is
 * a double free. `await h` and `h.take()` end a task handle the same way.
 * Each binding is in one of three states at each point: usable, consumed
 * (on every path here), or maybe consumed (on some path).
 *
 * A task handle is the only value Iron moves out of a named binding: every
 * other transfer of a `nocopy` value is a copy and already E0286, and
 * `take()` on a list, a map or a set leaves it empty and usable. A second
 * `await` or `take()` of a handle stays E0325 (concurrency.c), reported on
 * every build; this rule adds the other uses of a consumed handle.
 *
 * `b.free()` leaves a Box null: testing it and freeing it again are
 * defined, so the one use reported is `b.unwrap()`, which always panics.
 * The Box can also be a global or a field (`g.free()`, `p.cell.free()`).
 * Other code can reach those, so what is known about them is dropped at
 * every call and at every write through a field or an index, and they are
 * not followed in a function that starts a task.
 *
 * A closure that mentions a binding may run later. Freeing the binding is
 * reported when the closure can still run: it was returned or stored, its
 * binding is passed on, or its binding is called later. A lambda written
 * directly as an argument is taken to run only during that call. A spawned
 * body can run until its task was awaited on every path.
 *
 * A client of the flow engine (borrow_flow.h). What it does not follow,
 * and so does not report: a handle that is not a local binding, an element
 * of a list, and a callee that keeps a lambda it was given. */

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { const Iron_Node *key; char value; } NodeSet;
typedef struct { const Iron_Node *key; int value; } NodeIndex;
typedef struct { const Iron_Node *key; const Iron_Node *value; } NodeNode;

typedef enum { K_FREE, K_BOX, K_AWAIT, K_MOVE } Kind;

/* A consuming operation found by the scan. */
typedef struct { const Iron_Node *node; const Iron_Node *operand; Kind kind; } Site;

/* Something consumed that is not a local binding: a global, or a field
 * path. It takes a bit after those of the bindings. */
typedef struct { Iron_FlowPlace place; const char *name; } Slot;

typedef struct {
    Iron_BorrowFunc   *fn;
    Iron_Arena        *arena;
    Iron_DiagList     *diags;
    Iron_FlowBindings *table;
    int                locals;      /* bindings; the slots follow */
    Slot              *slots;       /* stb_ds */
    Site              *sites;       /* stb_ds */
    bool               concurrent;  /* the function starts a task */
    NodeIndex         *spawn_decl;  /* spawn -> the handle it declares itself */
    int                words;
    const Iron_Node  **site;        /* per binding: where it was last consumed */
    const Iron_Node  **capturer;    /* per binding: the closure that mentions it */
    uint64_t          *reported;    /* per binding: one report is enough */
    NodeSet           *operands;    /* the `x` of `free x`, `x.free()`, `await x` */
    NodeSet           *unwrapped;   /* the `b` of `b.unwrap()` */
    NodeSet           *arg_lambdas; /* lambdas written as a call argument */
    NodeSet           *callees;     /* identifiers in callee position */
    NodeIndex         *holder_of;   /* lambda -> the binding it was given to */
    NodeNode          *stmt_of;     /* consuming node -> the statement it is in */
    uint64_t          *escapes;     /* per binding: used other than by calling it */
    const Iron_Node  **parents;     /* stb_ds stack, while scanning */
    Iron_Node         *root;
    Iron_FlowLiveness *live;        /* computed when first needed */
    const _Atomic bool *cancel;
} Consume;

/* The state: sets of bindings, one after the other. AWAITED: a task
 * handle that was awaited on every path, so its task has ended. */
enum { SOME = 0, ALL = 1, CAPTURED = 2, AWAITED = 3, SETS = 4 };

static uint64_t *set_of(const Consume *c, void *state, int which) {
    return (uint64_t *)state + (size_t)which * (size_t)c->words;
}
static bool test(const uint64_t *s, int i) { return (s[i / 64] >> (i % 64)) & 1; }
static void set(uint64_t *s, int i) { s[i / 64] |= (uint64_t)1 << (i % 64); }
static void clear(uint64_t *s, int i) { s[i / 64] &= ~((uint64_t)1 << (i % 64)); }

static void cs_init(Iron_Flow *f, void *state) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    memset(state, 0, sizeof(uint64_t) * (size_t)c->words * SETS);
}

static void cs_copy(Iron_Flow *f, void *dst, const void *src) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    memcpy(dst, src, sizeof(uint64_t) * (size_t)c->words * SETS);
}

static bool cs_join(Iron_Flow *f, void *dst, const void *src) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    bool changed = false;
    for (int which = 0; which < SETS; which++) {
        uint64_t *d = set_of(c, dst, which);
        const uint64_t *s = set_of(c, (void *)src, which);
        for (int i = 0; i < c->words; i++) {
            /* Consumed on every path only if it is on both. */
            uint64_t next = which == ALL || which == AWAITED ? (d[i] & s[i]) : (d[i] | s[i]);
            if (next != d[i]) { d[i] = next; changed = true; }
        }
    }
    return changed;
}

static bool is_box_method(const Iron_Node *n, const char *method) {
    if (n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (!mc->method || strcmp(mc->method, method) != 0 || mc->arg_count != 0) return false;
    if (!mc->object) return false;
    const Iron_Type *t = ((const Iron_ExprNode *)mc->object)->resolved_type;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
    return strcmp(t->object.decl->name, "Box") == 0;
}

static bool inside(const Iron_Node *inner, const Iron_Node *outer) {
    if (!inner || !outer) return false;
    Iron_Span a = inner->span, b = outer->span;
    if (a.line < b.line || (a.line == b.line && a.col < b.col)) return false;
    if (a.end_line > b.end_line || (a.end_line == b.end_line && a.end_col > b.end_col)) return false;
    return true;
}

/* The operand a node consumes, or NULL when it consumes nothing. */
static const Iron_Node *consumed_operand(const Iron_Node *n, Kind *kind) {
    const Iron_Node *x = NULL;
    if (n->kind == IRON_NODE_FREE) {
        x = ((const Iron_FreeStmt *)n)->expr;
        *kind = K_FREE;
        return x && x->kind == IRON_NODE_IDENT ? x : NULL;
    }
    if (n->kind == IRON_NODE_AWAIT) {
        x = ((const Iron_AwaitExpr *)n)->handle;
        *kind = K_AWAIT;
        return x && x->kind == IRON_NODE_IDENT ? x : NULL;
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (mc->is_task_take) {
        *kind = K_MOVE;
        return mc->object && mc->object->kind == IRON_NODE_IDENT ? mc->object : NULL;
    }
    if (is_box_method(n, "free")) {
        *kind = K_BOX;
        return mc->object;
    }
    return NULL;
}

static Kind kind_of(const Iron_Node *site) {
    if (site && site->kind == IRON_NODE_AWAIT) return K_AWAIT;
    if (site && site->kind == IRON_NODE_METHOD_CALL &&
        ((const Iron_MethodCallExpr *)site)->is_task_take)
        return K_MOVE;
    return site && site->kind == IRON_NODE_FREE ? K_FREE : K_BOX;
}

static bool place_eq(const Iron_FlowPlace *a, const Iron_FlowPlace *b) {
    return a->depth == b->depth && iron_flow_place_is_prefix(a, b);
}

/* A place this rule can follow as a slot: every step is a field. */
static bool slot_place(const Iron_Node *x, Iron_FlowPlace *out) {
    if (!iron_flow_place_of(x, out) || out->truncated || !out->root.decl || !out->root.name)
        return false;
    for (int i = 0; i < out->depth; i++)
        if (out->path[i] == IRON_FLOW_ELEMENTS) return false;
    return true;
}

/* The bit of what `x` names when it is consumed: a local binding, a slot,
 * or -1. */
static int target_index(const Consume *c, const Iron_Node *x) {
    if (!x) return -1;
    if (x->kind == IRON_NODE_IDENT) {
        int idx = iron_flow_binding_index(c->table, iron_flow_ident_binding(x));
        if (idx >= 0) return idx;
    }
    if (arrlen(c->slots) == 0) return -1;
    Iron_FlowPlace pl;
    if (!slot_place(x, &pl)) return -1;
    for (int i = 0; i < (int)arrlen(c->slots); i++)
        if (place_eq(&c->slots[i].place, &pl)) return c->locals + i;
    return -1;
}

static const char *name_of(const Consume *c, int idx) {
    return idx < c->locals ? iron_flow_binding_at(c->table, idx).name
                           : c->slots[idx - c->locals].name;
}

static void forget(Consume *c, void *state, int idx) {
    for (int which = 0; which < SETS; which++) clear(set_of(c, state, which), idx);
}

/* Other code may have given the slots a new value. */
static void forget_slots(Consume *c, void *state) {
    for (int i = 0; i < (int)arrlen(c->slots); i++) forget(c, state, c->locals + i);
}

/* `root` got a new value, and with it everything under it. */
static void forget_slots_of(Consume *c, void *state, Iron_FlowBinding root) {
    for (int i = 0; i < (int)arrlen(c->slots); i++)
        if (iron_flow_binding_eq(c->slots[i].place.root, root)) forget(c, state, c->locals + i);
}

static void report(Consume *c, int idx, const Iron_Node *at, const char *text,
                   const Iron_Node *related, const char *related_label, const char *hint) {
    if (test(c->reported, idx)) return;
    set(c->reported, idx);
    char msg[256];
    snprintf(msg, sizeof(msg), "`%s` %s", name_of(c, idx), text);
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_CONSUMED, at->span,
                                  msg, NULL, related ? related->span : none, related_label, hint);
}

static void use(Iron_Flow *f, void *state, int idx, const Iron_Node *at) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    if (idx < 0 || !iron_flow_final(f) || !test(set_of(c, state, SOME), idx)) return;
    bool all = test(set_of(c, state, ALL), idx);
    switch (kind_of(c->site[idx])) {
        case K_AWAIT:
            report(c, idx, at,
                   all ? "is used after it was awaited" : "is used after it may have been awaited",
                   c->site[idx], "awaited here",
                   "a task handle ends when it is awaited: keep the result of `await` instead");
            break;
        case K_MOVE:
            report(c, idx, at,
                   all ? "is used after it was moved" : "is used after it may have been moved",
                   c->site[idx], "moved here", "use the handle that `take()` returned");
            break;
        case K_FREE:
            report(c, idx, at,
                   all ? "is used after it was freed" : "is used after it may have been freed",
                   c->site[idx], "freed here",
                   "assign it a new value before this use, or free it after the last use");
            break;
        case K_BOX:
            /* A freed Box is null: only unwrapping it fails. */
            if (hmgeti(c->unwrapped, at) < 0) break;
            report(c, idx, at,
                   all ? "is unwrapped after it was freed"
                       : "is unwrapped after it may have been freed",
                   c->site[idx], "freed here",
                   "a freed Box is null and `unwrap()` on it panics: free it after the last use");
            break;
    }
}

/* A use of a slot: `e` names it or something inside it. */
static void use_place(Iron_Flow *f, void *state, const Iron_Node *e) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    Iron_FlowPlace pl;
    if (!iron_flow_place_of(e, &pl)) return;
    for (int i = 0; i < (int)arrlen(c->slots); i++)
        if (iron_flow_place_is_prefix(&c->slots[i].place, &pl)) use(f, state, c->locals + i, e);
}

/* Has the task `spawn` starts ended, on every path to this point? */
static bool task_ended(Consume *c, void *state, const Iron_Node *spawn) {
    ptrdiff_t a = hmgeti(c->holder_of, spawn);
    if (a >= 0 && test(set_of(c, state, AWAITED), c->holder_of[a].value)) return true;
    ptrdiff_t b = hmgeti(c->spawn_decl, spawn);
    return b >= 0 && test(set_of(c, state, AWAITED), c->spawn_decl[b].value);
}

/* Can `closure` still run after the consuming node `at`? */
static bool may_run_later(Iron_Flow *f, void *state, const Iron_Node *closure,
                          const Iron_Node *at) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    if (!closure) return false;
    if (closure->kind == IRON_NODE_FOR) return false;      /* a parallel `for` has ended */
    if (closure->kind != IRON_NODE_LAMBDA) return !task_ended(c, state, closure);
    if (hmgeti(c->arg_lambdas, closure) >= 0) return false;
    ptrdiff_t slot = hmgeti(c->holder_of, closure);
    if (slot < 0) return true;                             /* returned or stored */
    int holder = c->holder_of[slot].value;
    if (test(c->escapes, holder)) return true;
    /* Only ever called by name: is that name still needed after this? */
    const Iron_Node *point = iron_flow_exiting_scope(f);
    if (!point) {
        ptrdiff_t st = hmgeti(c->stmt_of, at);
        point = st >= 0 ? c->stmt_of[st].value : at;
    }
    if (!c->live) c->live = iron_flow_liveness(c->root, NULL, 0, c->arena, c->cancel);
    return iron_flow_live_after(c->live, point, iron_flow_binding_at(c->table, holder));
}

static void consume(Iron_Flow *f, void *state, int idx, const Iron_Node *at) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    if (idx < 0) return;
    Kind kind = kind_of(at);
    /* A handle awaited or moved a second time is E0325. */
    if (iron_flow_final(f) && kind == K_FREE) {
        if (test(set_of(c, state, SOME), idx)) {
            report(c, idx, at,
                   test(set_of(c, state, ALL), idx) ? "is freed twice" : "may be freed twice",
                   c->site[idx], "first freed here", "free it once");
        } else if (idx < c->locals && test(set_of(c, state, CAPTURED), idx) &&
                   !inside(at, c->capturer[idx]) &&
                   may_run_later(f, state, c->capturer[idx], at)) {
            report(c, idx, at, "is freed while a closure that uses it may still run",
                   c->capturer[idx], "used in this closure",
                   "free it after the closure is no longer called");
        }
    }
    set(set_of(c, state, SOME), idx);
    set(set_of(c, state, ALL), idx);
    if (kind == K_AWAIT) set(set_of(c, state, AWAITED), idx);
    else clear(set_of(c, state, AWAITED), idx);
    c->site[idx] = at;
}

static void cs_declare(Iron_Flow *f, void *state, Iron_FlowBinding b, const Iron_Node *init) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    int idx = iron_flow_binding_index(c->table, b);
    if (idx < 0) return;
    if (init && (init->kind == IRON_NODE_LAMBDA || init->kind == IRON_NODE_SPAWN))
        hmput(c->holder_of, init, idx);
    if (b.decl && b.decl->kind == IRON_NODE_SPAWN) hmput(c->spawn_decl, b.decl, idx);
    forget(c, state, idx);
    forget_slots_of(c, state, b);
}

static void cs_expr(Iron_Flow *f, void *state, Iron_Node *e) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    bool slots = arrlen(c->slots) > 0;
    if (e->kind == IRON_NODE_IDENT || e->kind == IRON_NODE_FIELD_ACCESS) {
        if (hmgeti(c->operands, (const Iron_Node *)e) >= 0) return;   /* the free decides */
        int idx = e->kind == IRON_NODE_IDENT
                      ? iron_flow_binding_index(c->table, iron_flow_ident_binding(e)) : -1;
        if (idx >= 0) use(f, state, idx, e);
        else if (slots) use_place(f, state, e);
        return;
    }
    Kind kind;
    const Iron_Node *x = consumed_operand(e, &kind);
    if (x) consume(f, state, target_index(c, x), e);
    else if (slots && (e->kind == IRON_NODE_CALL || e->kind == IRON_NODE_METHOD_CALL))
        forget_slots(c, state);   /* the callee may have replaced them */
}

static void cs_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    if (n->kind == IRON_NODE_FREE) {
        const Iron_Node *x = ((Iron_FreeStmt *)n)->expr;
        if (x && x->kind == IRON_NODE_IDENT) consume(f, state, target_index(c, x), n);
    } else if (n->kind == IRON_NODE_ASSIGN) {
        Iron_AssignStmt *a = (Iron_AssignStmt *)n;
        if (!a->target) return;
        if (a->target->kind != IRON_NODE_IDENT) {
            /* A write through a field or an index: it may reach any slot. */
            forget_slots(c, state);
            return;
        }
        Iron_FlowBinding b = iron_flow_ident_binding(a->target);
        int idx = iron_flow_binding_index(c->table, b);
        if (a->op == IRON_TOK_ASSIGN) forget_slots_of(c, state, b);
        if (idx < 0) {
            if (a->op != IRON_TOK_ASSIGN && arrlen(c->slots) > 0) use_place(f, state, a->target);
            return;
        }
        if (a->op == IRON_TOK_ASSIGN) {
            /* A new value: the binding is usable again. */
            clear(set_of(c, state, SOME), idx);
            clear(set_of(c, state, ALL), idx);
            clear(set_of(c, state, AWAITED), idx);
        } else {
            use(f, state, idx, a->target);   /* `x += 1` reads x */
        }
    }
}

typedef struct { Iron_Flow *f; void *state; const Iron_Node *closure; bool check_uses; } BodyCtx;

static bool body_visit(Iron_Visitor *v, Iron_Node *n) {
    BodyCtx *b = (BodyCtx *)v->ctx;
    Consume *c = (Consume *)iron_flow_ctx(b->f);
    if (n->kind != IRON_NODE_IDENT) return true;
    int idx = iron_flow_binding_index(c->table, iron_flow_ident_binding(n));
    if (idx < 0) return true;
    /* A handle awaited or moved a second time is E0325, here too. */
    ptrdiff_t op = hmgeti(c->operands, (const Iron_Node *)n);
    bool second = op >= 0 && c->operands[op].value > 1 + (int)K_BOX;
    if (b->check_uses && !second) use(b->f, b->state, idx, n);
    set(set_of(c, b->state, CAPTURED), idx);
    c->capturer[idx] = b->closure;
    return true;
}

static Iron_FlowClosureAction cs_closure(Iron_Flow *f, void *state, Iron_Node *n,
                                         Iron_FlowClosureKind kind) {
    Iron_Node *body = kind == IRON_FLOW_CLOSURE_LAMBDA ? ((Iron_LambdaExpr *)n)->body
                    : kind == IRON_FLOW_CLOSURE_SPAWN  ? ((Iron_SpawnStmt *)n)->body
                                                       : ((Iron_ForStmt *)n)->body;
    /* The code may run later: from here on, freeing what it mentions is
     * reported. A spawned body is not followed in place, so what it reads
     * is checked against the state where the task starts. */
    BodyCtx b = { f, state, n, kind == IRON_FLOW_CLOSURE_SPAWN };
    Iron_Visitor v = { &b, body_visit, NULL };
    if (body) iron_ast_walk(body, &v);
    return kind == IRON_FLOW_CLOSURE_SPAWN ? IRON_FLOW_CLOSURE_SKIP : IRON_FLOW_CLOSURE_INLINE;
}

/* One walk before the analysis: what is consumed and in which statement,
 * which lambdas are call arguments, which identifiers are only called. */
static bool scan_visit(Iron_Visitor *v, Iron_Node *n) {
    Consume *c = (Consume *)v->ctx;
    Kind kind = K_FREE;
    const Iron_Node *x = consumed_operand(n, &kind);
    if (is_box_method(n, "unwrap"))
        hmput(c->unwrapped, (const Iron_Node *)((Iron_MethodCallExpr *)n)->object, 1);
    if (n->kind == IRON_NODE_SPAWN || (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel))
        c->concurrent = true;
    if (x) {
        Site site = { n, x, kind };
        arrput(c->sites, site);
        hmput(c->operands, x, (char)(1 + (int)kind));
        /* The innermost statement that sits directly in a block. */
        const Iron_Node *stmt = n;
        for (int i = (int)arrlen(c->parents) - 1; i >= 0; i--) {
            if (c->parents[i]->kind == IRON_NODE_BLOCK) break;
            stmt = c->parents[i];
        }
        hmput(c->stmt_of, (const Iron_Node *)n, stmt);
    }
    Iron_Node **args = NULL;
    int arg_count = 0;
    if (n->kind == IRON_NODE_CALL) {
        Iron_CallExpr *call = (Iron_CallExpr *)n;
        args = call->args;
        arg_count = call->arg_count;
        if (call->callee && call->callee->kind == IRON_NODE_IDENT)
            hmput(c->callees, (const Iron_Node *)call->callee, 1);
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        args = ((Iron_MethodCallExpr *)n)->args;
        arg_count = ((Iron_MethodCallExpr *)n)->arg_count;
    }
    for (int i = 0; i < arg_count; i++)
        if (args[i] && args[i]->kind == IRON_NODE_LAMBDA)
            hmput(c->arg_lambdas, (const Iron_Node *)args[i], 1);
    arrput(c->parents, n);
    return true;
}

static void scan_leave(Iron_Visitor *v, Iron_Node *n) {
    Consume *c = (Consume *)v->ctx;
    (void)n;
    if (arrlen(c->parents) > 0) (void)arrpop(c->parents);
}

static bool escape_visit(Iron_Visitor *v, Iron_Node *n) {
    Consume *c = (Consume *)v->ctx;
    if (n->kind != IRON_NODE_IDENT || hmgeti(c->callees, (const Iron_Node *)n) >= 0) return true;
    int idx = iron_flow_binding_index(c->table, iron_flow_ident_binding(n));
    if (idx >= 0) set(c->escapes, idx);
    return true;
}

static void consume_free(Consume *c) {
    hmfree(c->operands);
    hmfree(c->unwrapped);
    hmfree(c->arg_lambdas);
    hmfree(c->callees);
    hmfree(c->holder_of);
    hmfree(c->stmt_of);
    hmfree(c->spawn_decl);
    arrfree(c->slots);
    arrfree(c->sites);
    arrfree(c->parents);
    iron_flow_liveness_free(c->live);
}

void iron_borrow_rule_consume(Iron_BorrowFunc *fn, Iron_Arena *arena, Iron_DiagList *diags,
                              const _Atomic bool *cancel_flag) {
    if (!fn || !fn->decl || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    Iron_Node *root = (Iron_Node *)fn->decl;
    if (root->kind != IRON_NODE_FUNC_DECL && root->kind != IRON_NODE_METHOD_DECL) return;

    Consume c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.arena = arena;
    c.diags = diags;

    c.root = root;
    c.cancel = cancel_flag;

    /* Nothing is freed in most functions: look before building anything. */
    Iron_Visitor scan = { &c, scan_visit, scan_leave };
    iron_ast_walk(root, &scan);
    bool any = false;
    for (int i = 0; i < (int)arrlen(c.sites) && !any; i++)
        any = c.sites[i].kind != K_BOX || hmlen(c.unwrapped) > 0;
    if (!any) { consume_free(&c); return; }

    c.table = iron_flow_bindings(root, arena);
    c.locals = iron_flow_binding_count(c.table);
    /* What is freed and is not a local binding gets a slot. */
    for (int i = 0; i < (int)arrlen(c.sites) && !c.concurrent; i++) {
        const Iron_Node *x = c.sites[i].operand;
        Iron_FlowPlace pl;
        if (c.sites[i].kind != K_BOX || target_index(&c, x) >= 0 || !slot_place(x, &pl)) continue;
        if (pl.depth == 0 && strcmp(pl.root.name, "self") == 0) continue;
        char text[256];
        int len = snprintf(text, sizeof(text), "%s", pl.root.name);
        for (int k = 0; k < pl.depth && len < (int)sizeof(text); k++)
            len += snprintf(text + len, sizeof(text) - (size_t)len, ".%s", pl.path[k]);
        Slot slot = { pl, iron_arena_strdup(arena, text, strlen(text)) };
        if (slot.name) arrput(c.slots, slot);
    }
    int n = c.locals + (int)arrlen(c.slots);
    c.words = (n + 63) / 64;
    if (n > 0) {
        c.site = (const Iron_Node **)iron_arena_alloc(arena, sizeof(void *) * (size_t)n, _Alignof(void *));
        c.capturer = (const Iron_Node **)iron_arena_alloc(arena, sizeof(void *) * (size_t)n, _Alignof(void *));
        c.reported = (uint64_t *)iron_arena_alloc(arena, sizeof(uint64_t) * (size_t)c.words,
                                                  _Alignof(uint64_t));
        c.escapes = (uint64_t *)iron_arena_alloc(arena, sizeof(uint64_t) * (size_t)c.words,
                                                 _Alignof(uint64_t));
    }
    if (n > 0 && c.site && c.capturer && c.reported && c.escapes) {
        memset(c.escapes, 0, sizeof(uint64_t) * (size_t)c.words);
        Iron_Visitor esc = { &c, escape_visit, NULL };
        iron_ast_walk(root, &esc);
        memset(c.site, 0, sizeof(void *) * (size_t)n);
        memset(c.capturer, 0, sizeof(void *) * (size_t)n);
        memset(c.reported, 0, sizeof(uint64_t) * (size_t)c.words);
        Iron_FlowClient client = { &c, sizeof(uint64_t) * (size_t)c.words * SETS,
                                   cs_init, cs_copy, cs_join, cs_declare, cs_expr, cs_stmt,
                                   NULL, cs_closure, NULL };
        (void)iron_flow_run(&client, root, arena, cancel_flag);
    }
    consume_free(&c);
}
