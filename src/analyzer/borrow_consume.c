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
 * A task handle can also sit in a field or in an element of a list
 * (`await last.handle`, `await jobs[i]`). Such a place is followed like a
 * Box in a field; a second `await` or `take()` under the same name is
 * E0325 here too. An element is followed when its
 * index is an integer literal, a local binding, a field of a local value
 * that no closure mentions and whose address is not taken (`cfg.at`), or
 * integer arithmetic and proven integer function calls over those (`jobs[i + 1]`), and is forgotten when a
 * binding it names gets a new value, and, for a field, when a field of
 * that local is written or a call names the local. When the place is inside a local value
 * that no closure mentions and whose address is never taken, only a call
 * or a write that names that local can change it, so it is kept across the
 * others, and across a `spawn`.
 *
 * A lambda written as an argument runs during the call unless the callee
 * keeps it: its summary (borrow_summary.h) says whether the parameter
 * escapes, is kept in another argument or in the receiver, or comes back
 * in the result. The lambda can then run for as long as the keeper is
 * used.
 *
 * What is consumed under a condition is consumed on the paths where the
 * condition held. A later `if` on the same condition selects those paths,
 * or excludes them: `if first { free a }`, `if not first { use(a) }` is no
 * use after the free (borrow_conditions.h says which conditions keep their
 * value between two tests).
 *
 * A call can end a handle too: a function that awaits or takes a handle
 * in what it is passed (`jobs[i]`, `h.job`) lists the place in its summary
 * (borrow_takes.c) when it does so on every way out, and the call is then
 * an `await` or a `take()` of the caller's place.
 *
 * A client of the flow engine (borrow_flow.h). What it does not follow,
 * and so does not report: an element whose index is computed by anything
 * but those expressions over literals, locals and their fields, a handle
 * ended by a callee only on some way out, in a place its summary cannot
 * name (an element at a computed index, a place it reaches through a
 * closure or a value it hands on) or by a callee without a body, and a
 * lambda kept by a
 * function value or by a callee without a summary. */

#include "analyzer/borrow.h"
#include "analyzer/borrow_alloc.h"
#include "analyzer/borrow_conditions.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/types.h"
#include "analyzer/scope.h"
#include "analyzer/list_ownership.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { const Iron_Node *key; char value; } NodeSet;
typedef struct { const Iron_Node *key; int value; } NodeIndex;
typedef struct { const Iron_Node *key; const Iron_Node *value; } NodeNode;

typedef enum { K_FREE, K_BOX, K_AWAIT, K_MOVE, K_RESOURCE, K_VAR_RESOURCE } Kind;

/* A consuming operation found by the scan. For a call that ends a task
 * handle in what it was passed (borrow_takes.c): `taken`, with `only`
 * when it does nothing else to the argument. */
typedef struct {
    const Iron_Node *node;
    const Iron_Node *operand;
    Kind             kind;
    bool             taken, only, conditional;
    /* A take the callee makes when its Bool parameter has `when_truth`,
     * given here as the immutable binding `when`. */
    const Iron_Node *when;
    bool             when_truth;
} Site;

/* Something consumed that is not a local binding: a global, or a field
 * path. It takes a bit after those of the bindings. */
typedef struct {
    Iron_FlowPlace   place;
    const char      *name;
    const Iron_Node *index;   /* the index of its one element step, or NULL */
    bool             local;   /* inside a local that only code naming it can change */
} Slot;

typedef struct {
    Iron_BorrowFunc   *fn;
    Iron_Arena        *arena;
    Iron_DiagList     *diags;
    Iron_FlowBindings *table;
    int                locals;      /* bindings; the slots follow */
    Slot              *slots;       /* stb_ds */
    NodeIndex         *call_sites; /* call -> first of its consecutive consumed slots */
    Site              *sites;       /* stb_ds */
    bool               concurrent;  /* the function starts a task */
    NodeIndex         *spawn_decl;  /* spawn -> the handle it declares itself */
    int                words;
    const Iron_Node  **site;        /* per binding: where it was last consumed */
    const Iron_Node  **capturer;    /* per binding: the closure that mentions it */
    uint64_t          *reported;    /* per binding: one report is enough */
    NodeSet           *var_args;    /* a var call can replace the old resource before reading it */
    NodeSet           *operands;    /* the `x` of `free x`, `x.free()`, `await x` */
    NodeSet           *unwrapped;   /* the `b` of `b.unwrap()` */
    NodeSet           *arg_lambdas; /* lambdas written as a call argument */
    NodeSet           *callees;     /* identifiers in callee position */
    Iron_Node        **pending;     /* stb_ds: spawns whose body is analyzed on its own */
    NodeIndex         *holder_of;   /* lambda -> the binding it was given to */
    NodeNode          *stmt_of;     /* consuming node -> the statement it is in */
    uint64_t          *escapes;     /* per binding: used other than by calling it */
    const Iron_Node  **parents;     /* stb_ds stack, while scanning */
    Iron_Node         *root;
    struct BodyLive { const Iron_Node *root; Iron_FlowLiveness *live; } *lives;  /* stb_ds: the
                                       function, and the lambdas of it that were asked about */
    bool               live_failed; /* it could not be computed: nothing is proved */
    const _Atomic bool *cancel;
    const Iron_BorrowSummaries *summaries;
    NodeNode          *lambda_call; /* a lambda written as an argument -> the call */
    uint64_t          *shared;      /* per binding: a closure mentions it, or `&` is taken of it */
    /* Per binding: the one condition of the calls that end it only when a
     * binding has a value (Site.when), and the call; `cond_mixed`: calls
     * with different conditions end it, and none is followed. */
    const Iron_Node  **cond_decl;
    const Iron_Node  **cond_site;
    uint64_t          *cond_truth;
    uint64_t          *cond_mixed;
    Iron_PathConditions conds;      /* the conditions followed along a path */
} Consume;

/* The state: sets of bindings, one after the other. AWAITED: a task
 * handle that was awaited on every path, so its task has ended. COND: on
 * every path a call ended it if its condition binding has the value the
 * call needs; a branch that tests the binding decides which.
 *
 * After the sets, when conditions are followed: one word of the literals
 * known on this path, then one set per literal, the bindings consumed (SOME
 * or ALL) only on paths where the literal holds. Of a state in which the
 * literal is known that is true of every binding. */
enum { SOME = 0, ALL = 1, CAPTURED = 2, AWAITED = 3, CALL_END = 4, COND = 5, SETS = 6 };

static uint64_t *set_of(const Consume *c, void *state, int which) {
    return (uint64_t *)state + (size_t)which * (size_t)c->words;
}
static bool test(const uint64_t *s, int i) { return (s[i / 64] >> (i % 64)) & 1; }
static void set(uint64_t *s, int i) { s[i / 64] |= (uint64_t)1 << (i % 64); }
static void clear(uint64_t *s, int i) { s[i / 64] &= ~((uint64_t)1 << (i % 64)); }

/* How many words of a state may say where each binding was consumed. Beyond
 * the limit it is taken to be consumed on every path. */
#define CONSUME_CONDITION_WORDS 1024

static uint64_t *path_facts(const Consume *c, void *state) { return set_of(c, state, SETS); }
static size_t state_words(const Consume *c) {
    return (size_t)c->words * SETS + iron_path_facts_words(&c->conds, c->words);
}

static void cs_init(Iron_Flow *f, void *state) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    memset(state, 0, sizeof(uint64_t) * state_words(c));
}

static void cs_copy(Iron_Flow *f, void *dst, const void *src) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    memcpy(dst, src, sizeof(uint64_t) * state_words(c));
}

static bool cs_join(Iron_Flow *f, void *dst, const void *src) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    void *from = (void *)src;
    bool changed = iron_path_facts_join(&c->conds, path_facts(c, dst), path_facts(c, from), c->words,
                                        set_of(c, dst, SOME), set_of(c, dst, ALL),
                                        set_of(c, from, SOME), set_of(c, from, ALL));
    for (int which = 0; which < SETS; which++) {
        uint64_t *d = set_of(c, dst, which);
        const uint64_t *s = set_of(c, (void *)src, which);
        for (int i = 0; i < c->words; i++) {
            /* Consumed on every path only if it is on both. */
            uint64_t next = which == ALL || which == AWAITED || which == CALL_END || which == COND
                                ? (d[i] & s[i]) : (d[i] | s[i]);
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

/* A name, or a field or an element reached from one. */
static bool is_handle_place(const Iron_Node *x) {
    return x && (x->kind == IRON_NODE_IDENT || x->kind == IRON_NODE_FIELD_ACCESS ||
                 x->kind == IRON_NODE_INDEX);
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
        return is_handle_place(x) ? x : NULL;
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (mc->is_task_take) {
        *kind = K_MOVE;
        return is_handle_place(mc->object) ? mc->object : NULL;
    }
    if (is_box_method(n, "free")) {
        *kind = K_BOX;
        return mc->object;
    }
    return NULL;
}

static int target_index(const Consume *c, const Iron_Node *x);

/* How the binding or slot `idx` was last consumed: a call can consume
 * several places, each in its own way. */
static Kind kind_at(Consume *c, int idx);

static Kind kind_of(Consume *c, const Iron_Node *site) {
    ptrdiff_t at = site ? hmgeti(c->call_sites, site) : -1;
    if (at >= 0) return c->sites[c->call_sites[at].value].kind;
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

/* The index expression on the way to `x`, NULL when there is none; `many`
 * when there is more than one. */
static const Iron_Node *index_step(const Iron_Node *x, bool *many) {
    const Iron_Node *found = NULL;
    *many = false;
    while (x && (x->kind == IRON_NODE_FIELD_ACCESS || x->kind == IRON_NODE_INDEX)) {
        if (x->kind == IRON_NODE_INDEX) {
            if (found) *many = true;
            found = ((const Iron_IndexExpr *)x)->index;
            x = ((const Iron_IndexExpr *)x)->object;
        } else {
            x = ((const Iron_FieldAccess *)x)->object;
        }
    }
    return found;
}

/* Integer arithmetic that has one value for the same
 * operands. */
static const Iron_BinaryExpr *index_arith(const Iron_Node *index) {
    if (index->kind != IRON_NODE_BINARY) return NULL;
    const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)index;
    if (b->is_string_concat || !b->left || !b->right) return NULL;
    return (b->op == IRON_TOK_PLUS || b->op == IRON_TOK_MINUS || b->op == IRON_TOK_STAR ||
            b->op == IRON_TOK_SLASH || b->op == IRON_TOK_PERCENT) ? b : NULL;
}

static int param_number(const Iron_FuncDecl *fn, const Iron_Node *expr) {
    const Iron_Node *d = iron_flow_ident_binding(expr).decl;
    for (int i = 0; d && i < fn->param_count; i++)
        if (fn->params[i] == d) return i + 1;
    return 0;
}

static bool integer_formula(const Iron_FuncDecl *fn, const Iron_Node *expr,
                            const Iron_BorrowSummaries *table, int preceding) {
    if (!expr) return false;
    /* Only these expression kinds can form the formula. Check the kind
     * before reading the type: other nodes have no resolved_type. */
    if (expr->kind != IRON_NODE_INT_LIT && expr->kind != IRON_NODE_IDENT &&
        expr->kind != IRON_NODE_CALL && expr->kind != IRON_NODE_BINARY) return false;
    if (!iron_type_is_integer(((const Iron_ExprNode *)expr)->resolved_type)) return false;
    if (expr->kind == IRON_NODE_INT_LIT) return true;
    if (expr->kind == IRON_NODE_IDENT) {
        const Iron_Node *binding = iron_flow_ident_binding(expr).decl;
        if (param_number(fn, expr)) return true;
        const Iron_Block *body = (const Iron_Block *)fn->body;
        for (int i = 0; i < preceding; i++)
            if (binding == body->stmts[i]) return true;
        return false;
    }
    if (expr->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)expr;
        const Iron_Node *d = iron_borrow_callee_of(table, expr);
        const Iron_BorrowSummary *s = iron_borrow_summary_of(table, d);
        if (!s || !s->integer_function || s->param_count != call->arg_count) return false;
        for (int i = 0; i < call->arg_count; i++)
            if (!integer_formula(fn, call->args[i], table, preceding)) return false;
        return true;
    }
    const Iron_BinaryExpr *b = index_arith(expr);
    return b && integer_formula(fn, b->left, table, preceding) && integer_formula(fn, b->right, table, preceding);
}

bool iron_borrow_integer_function(const Iron_Node *decl, const Iron_BorrowSummaries *table) {
    if (decl->kind != IRON_NODE_FUNC_DECL) return false;
    const Iron_FuncDecl *fn = (const Iron_FuncDecl *)decl;
    if (!fn->body || fn->body->kind != IRON_NODE_BLOCK || fn->generic_param_count ||
        !iron_type_is_integer(fn->resolved_return_type)) return false;
    for (int i = 0; i < fn->param_count; i++) {
        const Iron_Param *p = (const Iron_Param *)fn->params[i];
        if (!p || p->is_var || !iron_type_is_integer(p->resolved_type)) return false;
    }
    const Iron_Block *body = (const Iron_Block *)fn->body;
    for (int i = 0; i < body->stmt_count; i++) {
        const Iron_Node *n = body->stmts[i];
        /* An early return chosen by comparing two repeatable integers is
         * repeatable too. The fall-through must still end in a return. */
        if (n->kind == IRON_NODE_IF) {
            const Iron_IfStmt *branch = (const Iron_IfStmt *)n;
            if (branch->elif_count || branch->else_body || branch->is_comptime ||
                !branch->condition || branch->condition->kind != IRON_NODE_BINARY ||
                !branch->body || branch->body->kind != IRON_NODE_BLOCK) return false;
            const Iron_BinaryExpr *cmp = (const Iron_BinaryExpr *)branch->condition;
            if (cmp->op != IRON_TOK_EQUALS && cmp->op != IRON_TOK_NOT_EQUALS &&
                cmp->op != IRON_TOK_LESS && cmp->op != IRON_TOK_GREATER &&
                cmp->op != IRON_TOK_LESS_EQ && cmp->op != IRON_TOK_GREATER_EQ) return false;
            const Iron_Block *arm = (const Iron_Block *)branch->body;
            if (arm->stmt_count != 1 || arm->stmts[0]->kind != IRON_NODE_RETURN ||
                !integer_formula(fn, cmp->left, table, i) ||
                !integer_formula(fn, cmp->right, table, i) ||
                !integer_formula(fn, ((const Iron_ReturnStmt *)arm->stmts[0])->value, table, i))
                return false;
            continue;
        }
        if (n->kind == IRON_NODE_RETURN)
            return i == body->stmt_count - 1 && integer_formula(fn, ((const Iron_ReturnStmt *)n)->value, table, i);
        if (n->kind != IRON_NODE_VAL_DECL) return false;
        const Iron_ValDecl *v = (const Iron_ValDecl *)n;
        if (v->binding_count || !integer_formula(fn, v->init, table, i)) return false;
    }
    return false;
}

static bool integer_call(const Consume *c, const Iron_Node *expr) {
    if (expr->kind != IRON_NODE_CALL) return false;
    const Iron_Node *decl = iron_borrow_callee_of(c->summaries, expr);
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, decl);
    return s && s->integer_function && ((const Iron_CallExpr *)expr)->arg_count == s->param_count;
}

/* The local a field read `cfg.at` (or `cfg.pos.at`) is in, when every
 * step stays inside that local's own storage and the local is a `val` or
 * a `var` of this function: only code that names it can change the field
 * (forget_slots). NULL otherwise. */
static const Iron_Node *index_field_root(const Iron_Node *index) {
    const Iron_Node *e = index;
    if (!e || e->kind != IRON_NODE_FIELD_ACCESS) return NULL;
    while (e && e->kind == IRON_NODE_FIELD_ACCESS) {
        if (!((const Iron_FieldAccess *)e)->field) return NULL;
        e = ((const Iron_FieldAccess *)e)->object;
        const Iron_Type *t = e ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
        if (!t || (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_TUPLE)) return NULL;
    }
    if (!e || e->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Node *d = iron_flow_ident_binding(e).decl;
    return d && (d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_VAR_DECL) ? e : NULL;
}

/* An index this rule can tell from another: an integer literal, a local
 * binding that no closure can change, a field of a local value that no
 * closure mentions and whose address is not taken, or arithmetic over
 * those. */
static bool index_known(const Consume *c, const Iron_Node *index) {
    if (!index) return false;
    if (index->kind == IRON_NODE_INT_LIT) return ((const Iron_IntLit *)index)->value != NULL;
    const Iron_BinaryExpr *arith = index_arith(index);
    if (arith) return index_known(c, arith->left) && index_known(c, arith->right);
    if (integer_call(c, index)) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)index;
        for (int i = 0; i < call->arg_count; i++)
            if (!index_known(c, call->args[i])) return false;
        return true;
    }
    if (index->kind == IRON_NODE_FIELD_ACCESS) {
        index = index_field_root(index);
        if (!index) return false;
    }
    if (index->kind != IRON_NODE_IDENT) return false;
    int idx = iron_flow_binding_index(c->table, iron_flow_ident_binding(index));
    return idx >= 0 && !(c->shared && test(c->shared, idx));
}

/* Do the two surely name the same element (or are both absent)? */
static bool same_index(const Iron_Node *a, const Iron_Node *b) {
    if (!a || !b) return a == b;
    if (a->kind != b->kind) return false;
    if (a->kind == IRON_NODE_INT_LIT) {
        const char *x = ((const Iron_IntLit *)a)->value, *y = ((const Iron_IntLit *)b)->value;
        return x && y && strcmp(x, y) == 0;
    }
    const Iron_BinaryExpr *p = index_arith(a), *q = index_arith(b);
    if (p || q)
        return p && q && p->op == q->op && same_index(p->left, q->left) &&
               same_index(p->right, q->right);
    if (a->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *x = (const Iron_CallExpr *)a, *y = (const Iron_CallExpr *)b;
        if (x->arg_count != y->arg_count || !x->callee || !y->callee ||
            x->callee->kind != IRON_NODE_IDENT || y->callee->kind != IRON_NODE_IDENT ||
            ((const Iron_Ident *)x->callee)->resolved_sym != ((const Iron_Ident *)y->callee)->resolved_sym)
            return false;
        for (int i = 0; i < x->arg_count; i++)
            if (!same_index(x->args[i], y->args[i])) return false;
        return true;
    }
    if (a->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *p = (const Iron_FieldAccess *)a, *q = (const Iron_FieldAccess *)b;
        return p->field && q->field && strcmp(p->field, q->field) == 0 &&
               same_index(p->object, q->object);
    }
    if (a->kind != IRON_NODE_IDENT) return false;
    Iron_FlowBinding x = iron_flow_ident_binding(a), y = iron_flow_ident_binding(b);
    return x.decl && iron_flow_binding_eq(x, y);
}

/* A place a task handle can be followed in: fields, and at most one
 * element whose index is known. */
static bool handle_place(const Consume *c, const Iron_Node *x, Iron_FlowPlace *out,
                         const Iron_Node **index) {
    if (!iron_flow_place_of(x, out) || out->truncated || !out->root.decl || !out->root.name)
        return false;
    bool many;
    *index = index_step(x, &many);
    return !many && (!*index || index_known(c, *index));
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
    const Iron_Node *index;
    if (!handle_place(c, x, &pl, &index)) return -1;
    for (int i = 0; i < (int)arrlen(c->slots); i++)
        if (place_eq(&c->slots[i].place, &pl) && same_index(c->slots[i].index, index))
            return c->locals + i;
    return -1;
}

static Kind kind_at(Consume *c, int idx) {
    const Iron_Node *at = c->site[idx];
    ptrdiff_t pos = at ? hmgeti(c->call_sites, at) : -1;
    for (int i = pos >= 0 ? c->call_sites[pos].value : (int)arrlen(c->sites);
         i < (int)arrlen(c->sites) && c->sites[i].node == at; i++)
        if (target_index(c, c->sites[i].operand) == idx) return c->sites[i].kind;
    return kind_of(c, at);
}

static const char *name_of(const Consume *c, int idx) {
    return idx < c->locals ? iron_flow_binding_at(c->table, idx).name
                           : c->slots[idx - c->locals].name;
}

static void forget(Consume *c, void *state, int idx) {
    for (int which = 0; which < SETS; which++) clear(set_of(c, state, which), idx);
}

typedef struct { Iron_FlowBinding binding; bool found; } Mention;

static bool mention_visit(Iron_Visitor *v, Iron_Node *n) {
    Mention *m = (Mention *)v->ctx;
    if (n->kind == IRON_NODE_IDENT && iron_flow_binding_eq(iron_flow_ident_binding(n), m->binding))
        m->found = true;
    return !m->found;
}

typedef struct { Iron_FlowBinding binding; int count; } MentionCount;

static bool mention_count_visit(Iron_Visitor *v, Iron_Node *n) {
    MentionCount *m = (MentionCount *)v->ctx;
    if (n->kind == IRON_NODE_IDENT && iron_flow_binding_eq(iron_flow_ident_binding(n), m->binding))
        m->count++;
    return true;
}

/* How many times does `e` name the binding? */
static int mention_count(const Iron_Node *e, Iron_FlowBinding binding) {
    MentionCount m = { binding, 0 };
    Iron_Visitor v = { &m, mention_count_visit, NULL };
    if (e) iron_ast_walk((Iron_Node *)e, &v);
    return m.count;
}

static bool mentions(const Iron_Node *e, Iron_FlowBinding binding) {
    Mention m = { binding, false };
    Iron_Visitor v = { &m, mention_visit, NULL };
    if (e) iron_ast_walk((Iron_Node *)e, &v);
    return m.found;
}

typedef struct { Iron_FlowBinding binding; const Iron_Node *top; bool found; } Passed;

static bool passed_visit(Iron_Visitor *v, Iron_Node *n) {
    Passed *m = (Passed *)v->ctx;
    if (m->found) return false;
    if (n->kind == IRON_NODE_IDENT && iron_flow_binding_eq(iron_flow_ident_binding(n), m->binding))
        m->found = true;
    if (n == m->top) return true;
    /* What an `await` gives is the task's result, and a call inside has
     * run already (cs_expr): one that returns a number, a Boolean, a
     * string or an enum value hands nothing of the binding on. */
    if (n->kind == IRON_NODE_AWAIT) return false;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
        if (t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL ||
                  t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_ENUM))
            return false;
    }
    return !m->found;
}

/* Can `by`, a call or a place written, reach the binding: is it named
 * where its value goes to `by` itself and not only to an `await` or to
 * a call inside whose result is a plain value? */
static bool passed(const Iron_Node *by, Iron_FlowBinding binding) {
    Passed m = { binding, by, false };
    Iron_Visitor v = { &m, passed_visit, NULL };
    if (by) iron_ast_walk((Iron_Node *)by, &v);
    return m.found;
}

/* A built-in observation cannot replace a slot of its receiver. Any
 * nested calls in the arguments have already run through cs_expr. */
static bool reads_local_list(const Consume *c, const Iron_Node *by, Iron_FlowBinding root) {
    if (!by || by->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)by;
    if (!mc->object || mc->object->kind != IRON_NODE_IDENT || !mc->method ||
        !iron_flow_binding_eq(iron_flow_ident_binding(mc->object), root)) return false;
    const Iron_Type *t = ((const Iron_Ident *)mc->object)->resolved_type;
    if (!t || t->kind != IRON_TYPE_ARRAY || !c->summaries ||
        iron_borrow_method_decl(c->summaries, "__Array", mc->method)) return false;
    static const char *const reads[] = { "len", "is_empty", "capacity", "get", "get_unchecked",
                                         "contains", "copy", NULL };
    for (int i = 0; reads[i]; i++)
        if (strcmp(mc->method, reads[i]) == 0) return true;
    return false;
}

/* Does `by`, a call or a place written, name a local whose field is part
 * of `index`? Writing a field, or calling a method on the local or passing
 * it, may change the field, and with it which element the index names. */
static bool index_fields_named(const Iron_Node *index, const Iron_Node *by) {
    if (!index || !by) return false;
    const Iron_BinaryExpr *arith = index_arith(index);
    if (arith) return index_fields_named(arith->left, by) || index_fields_named(arith->right, by);
    if (index->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)index;
        for (int i = 0; i < call->arg_count; i++)
            if (index_fields_named(call->args[i], by)) return true;
    }
    const Iron_Node *root = index_field_root(index);
    return root && mentions(by, iron_flow_ident_binding(root));
}

/* Other code may have given the slots a new value: `by` is the call that
 * ran or the place that was written (NULL: anything). A slot inside a
 * local of its own changes only through code that names the local, and
 * not through a call that cannot write it. */
static void forget_slots(Consume *c, void *state, const Iron_Node *by) {
    for (int i = 0; i < (int)arrlen(c->slots); i++) {
        Iron_FlowBinding root = c->slots[i].place.root;
        if (!by || !c->slots[i].local ||
            (passed(by, root) && !reads_local_list(c, by, root)) ||
            index_fields_named(c->slots[i].index, by))
            forget(c, state, c->locals + i);
    }
}

/* `root` got a new value, and with it everything under it and every
 * element it is the index of. */
static void forget_slots_of(Consume *c, void *state, Iron_FlowBinding root) {
    for (int i = 0; i < (int)arrlen(c->slots); i++) {
        const Iron_Node *index = c->slots[i].index;
        bool indexes = index && mentions(index, root);
        if (indexes || iron_flow_binding_eq(c->slots[i].place.root, root))
            forget(c, state, c->locals + i);
    }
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
    if (idx < 0 || !iron_flow_final(f)) return;
    bool ended = test(set_of(c, state, CALL_END), idx);
    bool all = test(set_of(c, state, ALL), idx);
    if (!all && !test(set_of(c, state, SOME), idx) && (!ended || hmgeti(c->var_args, at) >= 0)) return;
    all |= ended;
    Kind kind = kind_at(c, idx);
    /* A call that awaited the handle or took it out of this place. */
    bool by_call = c->site[idx] && hmgeti(c->call_sites, c->site[idx]) >= 0;
    switch (kind) {
        case K_AWAIT:
            report(c, idx, at,
                   all ? "is used after it was awaited" : "is used after it may have been awaited",
                   c->site[idx], by_call ? "awaited by this call" : "awaited here",
                   by_call ? "the function awaits the handle it is given here: use the place "
                             "before the call, or give it a new task after it"
                           : "a task handle ends when it is awaited: keep the result of `await` instead");
            break;
        case K_MOVE:
            report(c, idx, at,
                   all ? "is used after it was moved" : "is used after it may have been moved",
                   c->site[idx], by_call ? "moved out by this call" : "moved here",
                   by_call ? "the function takes the handle out of what it is given: use the "
                             "handle it returns, or give the place a new task after the call"
                           : "use the handle that `take()` returned");
            break;
        case K_FREE:
            report(c, idx, at,
                   all ? "is used after it was freed" : "is used after it may have been freed",
                   c->site[idx], "freed here",
                   "assign it a new value before this use, or free it after the last use");
            break;
        case K_VAR_RESOURCE:
        case K_RESOURCE:
            report(c, idx, at,
                   all ? "is used after its resource was consumed"
                       : "is used after its resource may have been consumed",
                   c->site[idx], "resource consumed here", "use the resource before this call");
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
    bool many;
    const Iron_Node *index = index_step(e, &many);
    for (int i = 0; i < (int)arrlen(c->slots); i++) {
        if (!iron_flow_place_is_prefix(&c->slots[i].place, &pl)) continue;
        /* Another element of the same list is another handle. */
        if (c->slots[i].index && (many || !same_index(c->slots[i].index, index))) continue;
        use(f, state, c->locals + i, e);
    }
}

/* Has the task `spawn` starts ended, on every path to this point? */
static bool task_ended(Consume *c, void *state, const Iron_Node *spawn) {
    ptrdiff_t a = hmgeti(c->holder_of, spawn);
    if (a >= 0 && test(set_of(c, state, AWAITED), c->holder_of[a].value)) return true;
    ptrdiff_t b = hmgeti(c->spawn_decl, spawn);
    return b >= 0 && test(set_of(c, state, AWAITED), c->spawn_decl[b].value);
}

/* What the callee of the call `lambda` is written in does with it. */
enum { KEPT_FOREVER = 1, KEPT_IN_ARG = 2, KEPT_IN_RESULT = 4 };

static int kept_by_callee(Consume *c, const Iron_Node *lambda, const Iron_Node **keeper) {
    ptrdiff_t at = hmgeti(c->lambda_call, lambda);
    if (at < 0 || !c->summaries) return 0;
    const Iron_Node *call = c->lambda_call[at].value;
    const Iron_Node *decl = iron_borrow_callee_of(c->summaries, call);
    const Iron_BorrowSummary *s = decl ? iron_borrow_summary_of(c->summaries, decl) : NULL;
    if (!s) return 0;
    Iron_Node **args;
    int argc, first = 0;
    const Iron_Node *recv = NULL;
    if (call->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)call)->args;
        argc = ((const Iron_CallExpr *)call)->arg_count;
    } else {
        args = ((const Iron_MethodCallExpr *)call)->args;
        argc = ((const Iron_MethodCallExpr *)call)->arg_count;
        recv = ((const Iron_MethodCallExpr *)call)->object;
    }
    if (decl->kind == IRON_NODE_METHOD_DECL)
        first = iron_method_recv_count((const Iron_MethodDecl *)decl);
    int mine = -1;
    for (int i = 0; i < argc && mine < 0; i++)
        if (args[i] == lambda) mine = i;
    int slot = mine >= 0 ? iron_borrow_summary_slot(s, decl, first + mine) : -1;
    if (slot < 0) return 0;
    const Iron_BorrowParamSummary *p = iron_borrow_summary_param(s, slot);
    int kept = 0;
    if (p->escapes) kept |= KEPT_FOREVER;
    if (p->to_result) kept |= KEPT_IN_RESULT;
    if (!p->to_param) return kept;
    int self = iron_borrow_summary_self_slot(s);
    if (recv && self >= 0 && iron_borrow_summary_flows(s, slot, self)) {
        *keeper = recv;
        return kept | KEPT_IN_ARG;
    }
    for (int i = 0; i < argc; i++) {
        int to = i == mine ? -1 : iron_borrow_summary_slot(s, decl, first + i);
        if (to < 0 || !iron_borrow_summary_flows(s, slot, to)) continue;
        /* Kept in more than one place: the first that is found alive decides. */
        if (*keeper) return kept | KEPT_FOREVER;
        *keeper = args[i];
        kept |= KEPT_IN_ARG;
    }
    return kept;
}

typedef struct { const Iron_Node *point, *decl; Iron_Node *best; } BodyOf;

/* The innermost lambda or task body that holds both the point and the
 * declaration. */
static bool body_of_visit(Iron_Visitor *v, Iron_Node *n) {
    BodyOf *b = v->ctx;
    if (n->kind != IRON_NODE_LAMBDA && n->kind != IRON_NODE_SPAWN) return true;
    const Iron_Node *body = n->kind == IRON_NODE_LAMBDA ? ((const Iron_LambdaExpr *)n)->body
                                                        : ((const Iron_SpawnStmt *)n)->body;
    if (body && inside(b->point, body) && inside(b->decl, body)) b->best = n;
    return true;
}

/* Is `b` used after `point`? A local of a lambda is read in the body of
 * that lambda, where nothing outside names it: read from the function
 * around it, whatever a lambda mentions may be used at any time. */
static bool live_after(Consume *c, const Iron_Node *point, Iron_FlowBinding b) {
    BodyOf body = { point, b.decl, NULL };
    Iron_Visitor v = { &body, body_of_visit, NULL };
    if (point && b.decl) iron_ast_walk(c->root, &v);
    Iron_Node *root = body.best ? body.best : c->root;
    for (int i = 0; i < (int)arrlen(c->lives); i++)
        if (c->lives[i].root == root) return iron_flow_live_after(c->lives[i].live, point, b);
    struct BodyLive one = { root, iron_flow_liveness(root, NULL, 0, c->arena, c->cancel) };
    if (!one.live) { c->live_failed = true; return true; }
    arrput(c->lives, one);
    return iron_flow_live_after(one.live, point, b);
}

/* Is what a callee kept a lambda in still used after `point`? A keeper
 * that is not a local of this function outlives it. */
static bool keeper_alive(Consume *c, const Iron_Node *keeper, const Iron_Node *point) {
    const Iron_Node *e = keeper;
    while (e) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) e = ((const Iron_IndexExpr *)e)->object;
        else if (e->kind == IRON_NODE_UNARY) e = ((const Iron_UnaryExpr *)e)->operand;
        else break;
    }
    if (!e || e->kind != IRON_NODE_IDENT) return false;   /* a temporary: gone after the call */
    Iron_FlowBinding b = iron_flow_ident_binding(e);
    if (iron_flow_binding_index(c->table, b) < 0 || !b.decl || b.decl->kind == IRON_NODE_PARAM)
        return true;
    return live_after(c, point, b);
}

/* Can `closure` still run after the consuming node `at`? */
static bool may_run_later(Iron_Flow *f, void *state, const Iron_Node *closure,
                          const Iron_Node *at) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    if (!closure) return false;
    if (closure->kind == IRON_NODE_FOR) return false;      /* a parallel `for` has ended */
    if (closure->kind != IRON_NODE_LAMBDA) return !task_ended(c, state, closure);
    const Iron_Node *point = iron_flow_exiting_scope(f);
    if (!point) {
        ptrdiff_t st = hmgeti(c->stmt_of, at);
        point = st >= 0 ? c->stmt_of[st].value : at;
    }
    ptrdiff_t slot = hmgeti(c->holder_of, closure);
    bool in_result = false;
    if (hmgeti(c->arg_lambdas, closure) >= 0) {
        /* It runs during the call, unless the callee keeps it. */
        const Iron_Node *keeper = NULL;
        int kept = kept_by_callee(c, closure, &keeper);
        if (kept & KEPT_FOREVER) return true;
        if ((kept & KEPT_IN_ARG) && keeper_alive(c, keeper, point)) return true;
        if (!(kept & KEPT_IN_RESULT) || slot < 0) return false;
        in_result = true;
    }
    if (slot < 0) return true;                             /* returned or stored */
    int holder = c->holder_of[slot].value;
    /* A lambda's own binding that is used other than to call it has passed
     * the lambda on. A value that holds one is alive while it is used. */
    if (!in_result && test(c->escapes, holder)) return true;
    return live_after(c, point, iron_flow_binding_at(c->table, holder));
}

static void consume(Iron_Flow *f, void *state, int idx, const Iron_Node *at) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    if (idx < 0) return;
    Kind kind = kind_of(c, at);
    /* A handle awaited or moved a second time is E0325: that check goes by
     * the name a place starts with, so it covers fields and elements too. */
    if (iron_flow_final(f) && (kind == K_FREE || kind == K_RESOURCE)) {
        if (kind == K_FREE && test(set_of(c, state, SOME), idx)) {
            report(c, idx, at,
                   test(set_of(c, state, ALL), idx) ? "is freed twice" : "may be freed twice",
                   c->site[idx], "first freed here", "free it once");
        } else if (idx < c->locals && test(set_of(c, state, CAPTURED), idx) &&
                   !inside(at, c->capturer[idx]) &&
                   may_run_later(f, state, c->capturer[idx], at)) {
            report(c, idx, at, kind == K_FREE ? "is freed while a closure that uses it may still run"
                                              : "is consumed while a closure that uses it may still run",
                   c->capturer[idx], "used in this closure",
                   "release it after the closure is no longer called");
        }
    }
    set(set_of(c, state, SOME), idx);
    set(set_of(c, state, ALL), idx);
    iron_path_facts_made(&c->conds, path_facts(c, state), c->words, idx);
    if (kind == K_AWAIT) set(set_of(c, state, AWAITED), idx);
    else clear(set_of(c, state, AWAITED), idx);
    c->site[idx] = at;
}

static void cs_declare(Iron_Flow *f, void *state, Iron_FlowBinding b, const Iron_Node *init) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    int idx = iron_flow_binding_index(c->table, b);
    if (idx < 0) return;
    iron_path_facts_declared(&c->conds, path_facts(c, state), c->words, b);
    if (init && (init->kind == IRON_NODE_LAMBDA || init->kind == IRON_NODE_SPAWN))
        hmput(c->holder_of, init, idx);
    if (init && (init->kind == IRON_NODE_CALL || init->kind == IRON_NODE_METHOD_CALL)) {
        /* `val w = wrap(func() { ... })`: the value may hold the lambda. */
        Iron_Node **args = init->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)init)->args
                                                        : ((const Iron_MethodCallExpr *)init)->args;
        int argc = init->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)init)->arg_count
                                                : ((const Iron_MethodCallExpr *)init)->arg_count;
        for (int i = 0; i < argc; i++) {
            const Iron_Node *keeper = NULL;
            if (args[i] && args[i]->kind == IRON_NODE_LAMBDA &&
                (kept_by_callee(c, args[i], &keeper) & KEPT_IN_RESULT))
                hmput(c->holder_of, (const Iron_Node *)args[i], idx);
        }
    }
    if (b.decl && b.decl->kind == IRON_NODE_SPAWN) hmput(c->spawn_decl, b.decl, idx);
    forget(c, state, idx);
    /* A new instance of a condition binding says nothing of the call that
     * read the old one. */
    for (int i = 0; b.decl && c->cond_decl && i < c->locals + (int)arrlen(c->slots); i++)
        if (c->cond_decl[i] == b.decl) clear(set_of(c, state, COND), i);
    forget_slots_of(c, state, b);
}

/* Passing a whole resource needs its components too. A sibling field or
 * a different list element can still be used. */
static void use_resource_parts(Iron_Flow *f, void *state, const Iron_Node *x) {
    Consume *c = iron_flow_ctx(f);
    Iron_FlowPlace pl;
    const Iron_Node *index;
    if (!iron_flow_final(f) || !arrlen(c->slots) || !handle_place(c, x, &pl, &index)) return;
    for (int i = 0; i < arrlen(c->slots); i++) {
        const Slot *slot = &c->slots[i];
        int idx = c->locals + i;
        if (test(set_of(c, state, SOME), idx) && kind_at(c, idx) == K_RESOURCE &&
            iron_flow_place_is_prefix(&pl, &slot->place) &&
            (!index || same_index(index, slot->index)))
            use(f, state, idx, x);
    }
}

static void consume_resource(Iron_Flow *f, void *state, const Site *site) {
    Consume *c = iron_flow_ctx(f);
    const Iron_Node *x = site->operand;
    if (site->kind == K_VAR_RESOURCE) {
        /* The caller receives a consumed value. The wrapper might first
         * have replaced its incoming value, so passing it need not read it. */
        int idx = target_index(c, x);
        if (idx >= 0 && !c->concurrent) {
            set(set_of(c, state, CALL_END), idx);
            c->site[idx] = site->node;
        }
        return;
    }
    Iron_FlowPlace pl;
    if (iron_flow_final(f) && iron_flow_place_of(x, &pl) &&
        pl.root.decl->kind == IRON_NODE_PARAM) {
        const Iron_Param *p = (const Iron_Param *)pl.root.decl;
        /* Lists lend their elements too. Consuming through a pointer is
         * governed by the pointee's ownership, not the pointer parameter. */
        if (!p->is_var && !p->is_mut_receiver && p->resolved_type &&
            (p->resolved_type->kind == IRON_TYPE_ARRAY || iron_lent_parameter((Iron_Node *)x))) {
            iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_CONSUMED,
                x->span, "cannot consume a resource lent by the caller", NULL,
                p->span, "readonly parameter", "unload the resource in its owning scope");
            return;
        }
    }
    use_resource_parts(f, state, x);
    int idx = target_index(c, x);
    use(f, state, idx, x);
    consume(f, state, idx, site->node);
}

/* A call ended the task handle in a place of this function, as an `await`
 * or a `take()` written here would. */
static void take_by_call(Iron_Flow *f, void *state, const Site *site) {
    Consume *c = iron_flow_ctx(f);
    int idx = target_index(c, site->operand);
    if (idx < 0) return;
    /* A handle that is already ended cannot be awaited or taken again. */
    use(f, state, idx, site->node);
    /* A take specialized at this call is definite here. At a join the
     * caller may know it took the complementary path. Retain this new
     * fact only on paths where the handle has definitely ended. */
    if (!site->conditional) set(set_of(c, state, SOME), idx);
    set(set_of(c, state, ALL), idx);
    iron_path_facts_made(&c->conds, path_facts(c, state), c->words, idx);
    if (site->kind == K_AWAIT) set(set_of(c, state, AWAITED), idx);
    else clear(set_of(c, state, AWAITED), idx);
    c->site[idx] = site->node;
}

/* A call ended the handle if its condition binding has the needed value.
 * The handle may still be live, so this is no use of it. */
static void take_when(Iron_Flow *f, void *state, const Site *site) {
    Consume *c = iron_flow_ctx(f);
    int idx = target_index(c, site->operand);
    if (idx < 0 || test(c->cond_mixed, idx)) return;
    set(set_of(c, state, COND), idx);
}

/* A branch decides a condition binding: the handles its calls ended under
 * the same value are ended here, the others were not touched by them. */
static void cs_assume(Iron_Flow *f, void *state, const Iron_Node *cond, bool truth) {
    Consume *c = iron_flow_ctx(f);
    iron_path_facts_hold(&c->conds, path_facts(c, state), c->words,
                         iron_path_conditions_decided(&c->conds, cond, truth),
                         set_of(c, state, SOME), set_of(c, state, ALL));
    while (cond && cond->kind == IRON_NODE_UNARY &&
           ((const Iron_UnaryExpr *)cond)->op == (Iron_OpKind)IRON_TOK_NOT) {
        cond = ((const Iron_UnaryExpr *)cond)->operand;
        truth = !truth;
    }
    if (!cond || cond->kind != IRON_NODE_IDENT || !c->cond_decl) return;
    const Iron_Node *d = iron_flow_ident_binding(cond).decl;
    if (!d) return;
    uint64_t *when = set_of(c, state, COND);
    for (int idx = 0; idx < c->locals + (int)arrlen(c->slots); idx++) {
        if (!test(when, idx) || c->cond_decl[idx] != d) continue;
        clear(when, idx);
        if (test(c->cond_truth, idx) != truth) continue;
        c->site[idx] = c->cond_site[idx];
        set(set_of(c, state, ALL), idx);
        iron_path_facts_made(&c->conds, path_facts(c, state), c->words, idx);
        if (kind_at(c, idx) == K_AWAIT) set(set_of(c, state, AWAITED), idx);
        else clear(set_of(c, state, AWAITED), idx);
    }
}

static void cs_expr(Iron_Flow *f, void *state, Iron_Node *e) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    bool slots = arrlen(c->slots) > 0;
    if (e->kind == IRON_NODE_IDENT || e->kind == IRON_NODE_FIELD_ACCESS ||
        (slots && e->kind == IRON_NODE_INDEX)) {
        if (hmgeti(c->operands, (const Iron_Node *)e) >= 0) {
            /* E0325 sees the awaits and takes written in this function.
             * One that a call made is visible only here. */
            int idx = target_index(c, e);
            if (idx >= 0 && (test(set_of(c, state, CALL_END), idx) ||
                             ((test(set_of(c, state, SOME), idx) || test(set_of(c, state, ALL), idx)) && c->site[idx] &&
                              hmgeti(c->call_sites, c->site[idx]) >= 0)))
                use(f, state, idx, e);
            return;
        }
        int idx = e->kind == IRON_NODE_IDENT
                      ? iron_flow_binding_index(c->table, iron_flow_ident_binding(e)) : -1;
        if (idx >= 0) use(f, state, idx, e);
        else if (slots) use_place(f, state, e);
        return;
    }
    ptrdiff_t pos = hmgeti(c->call_sites, (const Iron_Node *)e);
    /* A call may repair the resource or put other handles in the places
     * through an alias. One that only takes handles out of what it is
     * passed changes nothing else. */
    bool transfer = pos >= 0;
    for (int i = pos >= 0 ? c->call_sites[pos].value : 0;
         pos >= 0 && i < arrlen(c->sites) && c->sites[i].node == e; i++)
        if (!c->sites[i].taken || !c->sites[i].only) transfer = false;
    if (!transfer && (e->kind == IRON_NODE_CALL || e->kind == IRON_NODE_METHOD_CALL || e->kind == IRON_NODE_CONSTRUCT))
        memset(set_of(c, state, CALL_END), 0, sizeof(uint64_t) * (size_t)c->words);
    if (pos >= 0) {
        bool forgot = false;
        for (int i = c->call_sites[pos].value;
             i < arrlen(c->sites) && c->sites[i].node == e; i++) {
            const Site *site = &c->sites[i];
            if (!site->taken) { consume_resource(f, state, site); continue; }
            /* What else the callee does to the argument comes first. */
            if (!site->only && !forgot && slots) {
                forget_slots(c, state, e);
                forgot = true;
            }
            if (site->when) take_when(f, state, site);
            else take_by_call(f, state, site);
        }
        return;
    }
    Kind kind;
    const Iron_Node *x = consumed_operand(e, &kind);
    if (x) consume(f, state, target_index(c, x), e);
    else if (slots && (e->kind == IRON_NODE_CALL || e->kind == IRON_NODE_METHOD_CALL)) {
        if (c->call_sites && iron_flow_final(f)) {
            Iron_Node **args;
            int argc;
            if (e->kind == IRON_NODE_METHOD_CALL) {
                Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)e;
                args = mc->args;
                argc = mc->arg_count;
                if (mc->object && iron_type_lent_part(((Iron_ExprNode *)mc->object)->resolved_type))
                    use_resource_parts(f, state, mc->object);
            } else {
                args = ((Iron_CallExpr *)e)->args;
                argc = ((Iron_CallExpr *)e)->arg_count;
            }
            for (int i = 0; i < argc; i++)
                if (args[i] && iron_type_lent_part(((Iron_ExprNode *)args[i])->resolved_type))
                    use_resource_parts(f, state, args[i]);
        }
        if (!integer_call(c, e)) forget_slots(c, state, e);
    }
}

static void cs_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    Consume *c = (Consume *)iron_flow_ctx(f);
    if (n->kind == IRON_NODE_FREE) {
        const Iron_Node *x = ((Iron_FreeStmt *)n)->expr;
        if (x && x->kind == IRON_NODE_IDENT) consume(f, state, target_index(c, x), n);
    } else if (n->kind == IRON_NODE_ASSIGN) {
        Iron_AssignStmt *a = (Iron_AssignStmt *)n;
        if (!a->target) return;
        iron_path_facts_declared(&c->conds, path_facts(c, state), c->words,
                                 iron_flow_ident_binding(a->target));
        memset(set_of(c, state, CALL_END), 0, sizeof(uint64_t) * (size_t)c->words);
        if (a->target->kind != IRON_NODE_IDENT) {
            /* A write through a field or an index: it may reach any slot. */
            forget_slots(c, state, a->target);
            return;
        }
        Iron_FlowBinding b = iron_flow_ident_binding(a->target);
        int idx = iron_flow_binding_index(c->table, b);
        forget_slots_of(c, state, b);
        if (idx < 0) {
            if (a->op != IRON_TOK_ASSIGN && arrlen(c->slots) > 0) use_place(f, state, a->target);
            return;
        }
        if (a->op == IRON_TOK_ASSIGN) {
            /* A new value: the binding is usable again. */
            clear(set_of(c, state, SOME), idx);
            clear(set_of(c, state, ALL), idx);
            clear(set_of(c, state, AWAITED), idx);
            clear(set_of(c, state, COND), idx);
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
    if (kind != IRON_FLOW_CLOSURE_SPAWN) return IRON_FLOW_CLOSURE_INLINE;
    /* What the task does with its own bindings is followed afterwards, as
     * a body of its own that knows nothing of the code around it. */
    Consume *c = (Consume *)iron_flow_ctx(f);
    if (iron_flow_final(f)) arrput(c->pending, n);
    return IRON_FLOW_CLOSURE_SKIP;
}

/* A type-qualified stub can take an explicit receiver (Image.unload(img))
 * or omit its synthetic receiver (Image.from_texture(tex)). The arity
 * distinguishes the two. A pointer variable names a different binding
 * from its pointee: only follow an actual place supplied by the caller. */
static const Iron_Node *resource_operand(const Iron_BorrowSummary *s, int slot,
                                         const Iron_Node *receiver, Iron_Node **args, int argc) {
    bool explicit_self = false;
    if (receiver && receiver->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)receiver)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_TYPE) {
            explicit_self = s->has_self && argc == s->param_count;
            receiver = NULL;
        }
    }
    int first = s->has_self && !explicit_self ? 1 : 0;
    if (argc + first != s->param_count) return NULL;
    const Iron_Node *x = slot < first ? receiver : args[slot - first];
    if (x && x->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)x)->op == IRON_OP_IMPLICIT_ADDRESS)
        x = ((const Iron_UnaryExpr *)x)->operand;
    if (!is_handle_place(x)) return NULL;
    const Iron_Type *t = ((const Iron_ExprNode *)x)->resolved_type;
    return t && t->kind != IRON_TYPE_PTR && t->kind != IRON_TYPE_RC ? x : NULL;
}

static void scan_consumes(Consume *c, const Iron_Node *call, const Iron_Node *receiver,
                          Iron_Node **args, int argc) {
    const Iron_Node *decl = iron_borrow_callee_of(c->summaries, call);
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, decl);
    int start = (int)arrlen(c->sites);
    Iron_Node **params = NULL;
    int count = 0;
    if (decl && decl->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)decl)->params;
        count = ((const Iron_FuncDecl *)decl)->param_count;
    } else if (decl && decl->kind == IRON_NODE_METHOD_DECL) {
        params = ((const Iron_MethodDecl *)decl)->params;
        count = ((const Iron_MethodDecl *)decl)->param_count;
    }
    for (int i = 0; s && i < count; i++) {
        int slot = iron_borrow_summary_slot(s, decl, i);
        if (slot < 0 || !((const Iron_Param *)params[i])->is_var) continue;
        const Iron_Node *x = resource_operand(s, slot, receiver, args, argc);
        if (x) hmput(c->var_args, x, 1);
    }
    for (int slot = 0; s && slot < s->param_count; slot++) {
        if (!s->params[slot].consumes) continue;
        const Iron_Node *x = resource_operand(s, slot, receiver, args, argc);
        if (x) {
            Site site = { call, x, hmgeti(c->var_args, x) >= 0 ? K_VAR_RESOURCE : K_RESOURCE,
                          false, false, false, NULL, false };
            arrput(c->sites, site);
        }
    }
    /* The task handles the callee ends in what it is passed: the places
     * as this function names them. An argument that the call names twice
     * could be changed through its other name, so nothing is known of it. */
    for (int k = 0; s && k < s->take_count; k++) {
        const Iron_BorrowTake *t = &s->takes[k];
        bool when_truth = false;
        const Iron_Node *when = NULL;
        if (!iron_borrow_take_applies(s, t, call) &&
            !(when = iron_borrow_take_condition(s, t, call, &when_truth)))
            continue;
        const Iron_Node *root = iron_borrow_take_arg(s, t->slot, call);
        const Iron_Node *index = t->index_slot >= 0 ? iron_borrow_take_arg(s, t->index_slot, call)
                                                    : NULL;
        if (!root || !is_handle_place(root) || (t->index_slot >= 0 && !index)) continue;
        Iron_FlowPlace pl;
        if (!iron_flow_place_of(root, &pl) || !pl.root.decl) continue;
        /* The callee can reach a global by its name as well. */
        if ((pl.root.decl->kind == IRON_NODE_VAL_DECL &&
             ((const Iron_ValDecl *)pl.root.decl)->is_global) ||
            (pl.root.decl->kind == IRON_NODE_VAR_DECL &&
             ((const Iron_VarDecl *)pl.root.decl)->is_global))
            continue;
        int named = 0;
        if (receiver) named += mention_count(receiver, pl.root);
        for (int i = 0; i < argc; i++) named += mention_count(args[i], pl.root);
        if (named != 1) continue;
        const Iron_Node *x = iron_borrow_take_place(t->place, root, index, call->span, c->arena);
        if (!x) continue;
        Site site = { call, x, t->awaited ? K_AWAIT : K_MOVE, true,
                      (s->takes_only >> t->slot) & 1u, t->condition != 0, when, when_truth };
        arrput(c->sites, site);
    }
    if (arrlen(c->sites) > start) hmput(c->call_sites, call, start);
}

/* "consumes" promises the resource is gone on every returning path.
 * The flow engine joins returns after unwinding their defers. A write or
 * another call may repair a parameter through a second alias. */
typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node *params[IRON_BORROW_SUMMARY_MAX_SLOTS];
    uint64_t ended;
} ResourceExit;

static void resource_init(Iron_Flow *f, void *state) {
    (void)f;
    *(uint64_t *)state = 0;
}

static void resource_copy(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    *(uint64_t *)dst = *(const uint64_t *)src;
}

static bool resource_join(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    uint64_t before = *(uint64_t *)dst;
    *(uint64_t *)dst &= *(const uint64_t *)src;
    return before != *(uint64_t *)dst;
}

static void resource_call(Iron_Flow *f, void *state, Iron_Node *e) {
    const Iron_MethodCallExpr *mc = e->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)e : NULL;
    if (!mc && e->kind != IRON_NODE_CALL && e->kind != IRON_NODE_CONSTRUCT) return;
    ResourceExit *r = iron_flow_ctx(f);
    *(uint64_t *)state = 0;
    if (!mc && e->kind != IRON_NODE_CALL) return;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)e;
    const Iron_Node *d = iron_borrow_callee_of(r->table, e);
    const Iron_BorrowSummary *s = iron_borrow_summary_of(r->table, d);
    for (int k = 0; s && k < s->param_count; k++) {
        if (!s->params[k].consumes) continue;
        const Iron_Node *x = resource_operand(s, k, mc ? mc->object : NULL,
                                              mc ? mc->args : ce->args,
                                              mc ? mc->arg_count : ce->arg_count);
        if (!x || x->kind != IRON_NODE_IDENT) continue;
        const Iron_Node *param = iron_flow_ident_binding(x).decl;
        for (int i = 0; param && i < IRON_BORROW_SUMMARY_MAX_SLOTS; i++)
            if (r->params[i] == param) *(uint64_t *)state |= UINT64_C(1) << i;
    }
}

static void resource_write(Iron_Flow *f, void *state, Iron_Node *n) {
    (void)f;
    if (n->kind == IRON_NODE_ASSIGN) *(uint64_t *)state = 0;
}

static void resource_exit(Iron_Flow *f, const void *state) {
    ((ResourceExit *)iron_flow_ctx(f))->ended = *(const uint64_t *)state;
}

void iron_borrow_resource_exit(const Iron_Node *decl, Iron_BorrowSummary *s,
                               const Iron_BorrowSummaries *table, const _Atomic bool *cancel) {
    const Iron_FuncDecl *fn = (const Iron_FuncDecl *)decl;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
    bool method = decl->kind == IRON_NODE_METHOD_DECL;
    Iron_Node **params = method ? md->params : fn->params;
    ResourceExit r = { .table = table };
    bool any = false;
    for (int i = 0; i < (method ? md->param_count : fn->param_count); i++) {
        const Iron_Param *p = (const Iron_Param *)params[i];
        int slot = iron_borrow_summary_slot(s, decl, i);
        if (slot >= 0 && slot < IRON_BORROW_SUMMARY_MAX_SLOTS && p->is_var) {
            r.params[slot] = params[i];
            any = true;
        }
    }
    if (!any) return;
    Iron_Arena scratch = iron_arena_create(4096);
    Iron_FlowClient flow = { .ctx = &r, .state_size = sizeof(uint64_t),
        .init = resource_init, .copy = resource_copy, .join = resource_join,
        .expr = resource_call, .stmt = resource_write, .func_exit = resource_exit };
    if (iron_flow_run(&flow, (Iron_Node *)decl, &scratch, cancel))
        for (int i = 0; i < IRON_BORROW_SUMMARY_MAX_SLOTS; i++)
            if ((r.ended >> i) & 1u) s->params[i].consumes = true;
    iron_arena_free(&scratch);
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
        Site site = { n, x, kind, false, false, false, NULL, false };
        arrput(c->sites, site);
        hmput(c->operands, x, (char)(1 + (int)kind));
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
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL)
        scan_consumes(c, n, n->kind == IRON_NODE_METHOD_CALL ? ((Iron_MethodCallExpr *)n)->object : NULL,
                      args, arg_count);
    if (x || hmgeti(c->call_sites, (const Iron_Node *)n) >= 0) {
        /* The innermost statement that sits directly in a block. */
        const Iron_Node *stmt = n;
        for (int i = (int)arrlen(c->parents) - 1; i >= 0; i--) {
            if (c->parents[i]->kind == IRON_NODE_BLOCK) break;
            stmt = c->parents[i];
        }
        hmput(c->stmt_of, (const Iron_Node *)n, stmt);
    }
    for (int i = 0; i < arg_count; i++)
        if (args[i] && args[i]->kind == IRON_NODE_LAMBDA) {
            hmput(c->arg_lambdas, (const Iron_Node *)args[i], 1);
            hmput(c->lambda_call, (const Iron_Node *)args[i], (const Iron_Node *)n);
        }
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
    hmfree(c->var_args);
    hmfree(c->call_sites);
    hmfree(c->operands);
    hmfree(c->unwrapped);
    hmfree(c->arg_lambdas);
    hmfree(c->callees);
    arrfree(c->pending);
    hmfree(c->holder_of);
    hmfree(c->stmt_of);
    hmfree(c->spawn_decl);
    hmfree(c->lambda_call);
    arrfree(c->slots);
    arrfree(c->sites);
    arrfree(c->parents);
    for (int i = 0; i < (int)arrlen(c->lives); i++) iron_flow_liveness_free(c->lives[i].live);
    arrfree(c->lives);
}

/* Bindings a closure mentions from outside, or whose address is taken:
 * other code can reach what they hold. */
typedef struct { Consume *c; const Iron_Node **closures; } SharedCtx;

static bool shared_visit(Iron_Visitor *v, Iron_Node *n) {
    SharedCtx *x = (SharedCtx *)v->ctx;
    Consume *c = x->c;
    if (n->kind == IRON_NODE_IDENT && arrlen(x->closures) > 0) {
        Iron_FlowBinding b = iron_flow_ident_binding(n);
        int idx = iron_flow_binding_index(c->table, b);
        if (idx >= 0 && !inside(b.decl, x->closures[arrlen(x->closures) - 1])) set(c->shared, idx);
    } else if (n->kind == IRON_NODE_UNARY &&
               ((Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
        Iron_FlowPlace pl;
        if (((Iron_UnaryExpr *)n)->operand && iron_flow_place_of(((Iron_UnaryExpr *)n)->operand, &pl)) {
            int idx = iron_flow_binding_index(c->table, pl.root);
            /* The address of one list element does not expose the binding
             * that owns the list or let other code replace the list. */
            if (idx >= 0 && ((Iron_UnaryExpr *)n)->operand->kind == IRON_NODE_IDENT)
                set(c->shared, idx);
        }
    }
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
        (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel))
        arrput(x->closures, (const Iron_Node *)n);
    return true;
}

static void shared_leave(Iron_Visitor *v, Iron_Node *n) {
    SharedCtx *x = (SharedCtx *)v->ctx;
    if ((n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
         (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel)) &&
        arrlen(x->closures) > 0)
        (void)arrpop(x->closures);
}

/* Is `x` a place inside a local value of this function that only code
 * naming the local can change? */
static bool local_place(const Consume *c, const Iron_Node *x) {
    const Iron_Node *e = x;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        e = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                                              : ((const Iron_IndexExpr *)e)->object;
        /* Each step must stay in the value: not through a pointer or a handle. */
        const Iron_Type *t = e ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
        if (!t || (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_ARRAY &&
                   t->kind != IRON_TYPE_TUPLE))
            return false;
    }
    if (!e || e->kind != IRON_NODE_IDENT) return false;
    Iron_FlowBinding b = iron_flow_ident_binding(e);
    int idx = iron_flow_binding_index(c->table, b);
    if (idx < 0 || test(c->shared, idx)) return false;
    return b.decl->kind == IRON_NODE_VAL_DECL || b.decl->kind == IRON_NODE_VAR_DECL;
}

/* `jobs[i]`, `last.handle`: the text of a place for a message. */
/* An index as it is written: `2`, `i`, `i + 1`. */
static int index_text(const Iron_Node *index, char *buf, size_t cap) {
    if (cap == 0) return 0;
    const Iron_BinaryExpr *arith = index ? index_arith(index) : NULL;
    if (arith) {
        int n = index_text(arith->left, buf, cap);
        if ((size_t)n < cap)
            n += snprintf(buf + n, cap - (size_t)n, " %s ",
                          iron_token_spelling(arith->op));
        if ((size_t)n < cap) n += index_text(arith->right, buf + n, cap - (size_t)n);
        return (size_t)n < cap ? n : (int)cap - 1;
    }
    if (index && index->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)index;
        int n = index_text(fa->object, buf, cap);
        if ((size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, ".%s", fa->field ? fa->field : "?");
        return (size_t)n < cap ? n : (int)cap - 1;
    }
    if (index && index->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)index;
        int n = index_text(call->callee, buf, cap);
        if ((size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, "(");
        for (int i = 0; i < call->arg_count && (size_t)n < cap; i++) {
            if (i) n += snprintf(buf + n, cap - (size_t)n, ", ");
            if ((size_t)n < cap) n += index_text(call->args[i], buf + n, cap - (size_t)n);
        }
        if ((size_t)n < cap) n += snprintf(buf + n, cap - (size_t)n, ")");
        return (size_t)n < cap ? n : (int)cap - 1;
    }
    const char *text = !index ? "?"
                     : index->kind == IRON_NODE_INT_LIT ? ((const Iron_IntLit *)index)->value
                     : index->kind == IRON_NODE_IDENT   ? ((const Iron_Ident *)index)->name
                                                        : "?";
    int n = snprintf(buf, cap, "%s", text ? text : "?");
    return (size_t)n < cap ? n : (int)cap - 1;
}

static const char *place_text(Consume *c, const Iron_Node *x) {
    char parts[IRON_FLOW_PLACE_MAX + 1][96];
    int count = 0;
    const Iron_Node *e = x;
    while (e && count < IRON_FLOW_PLACE_MAX &&
           (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            snprintf(parts[count++], sizeof(parts[0]), ".%s",
                     ((const Iron_FieldAccess *)e)->field ? ((const Iron_FieldAccess *)e)->field : "?");
            e = ((const Iron_FieldAccess *)e)->object;
        } else {
            char text[80];
            index_text(((const Iron_IndexExpr *)e)->index, text, sizeof(text));
            snprintf(parts[count++], sizeof(parts[0]), "[%s]", text);
            e = ((const Iron_IndexExpr *)e)->object;
        }
    }
    char text[512];
    int len = snprintf(text, sizeof(text), "%s",
                       e && e->kind == IRON_NODE_IDENT && ((const Iron_Ident *)e)->name
                           ? ((const Iron_Ident *)e)->name : "?");
    for (int k = count - 1; k >= 0 && len < (int)sizeof(text); k--)
        len += snprintf(text + len, sizeof(text) - (size_t)len, "%s", parts[k]);
    return iron_arena_strdup(c->arena, text, strlen(text));
}

void iron_borrow_rule_consume(Iron_BorrowFunc *fn, const Iron_BorrowSummaries *summaries,
                              Iron_Arena *arena, Iron_DiagList *diags,
                              const _Atomic bool *cancel_flag) {
    if (!fn || !fn->decl || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    Iron_Node *root = (Iron_Node *)fn->decl;
    if (root->kind != IRON_NODE_FUNC_DECL && root->kind != IRON_NODE_METHOD_DECL &&
        root->kind != IRON_NODE_VAL_DECL && root->kind != IRON_NODE_VAR_DECL) return;

    Consume c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.arena = arena;
    c.diags = diags;

    c.root = root;
    c.cancel = cancel_flag;
    c.summaries = summaries;

    /* Nothing is freed in most functions: look before building anything. */
    Iron_Visitor scan = { &c, scan_visit, scan_leave };
    iron_ast_walk(root, &scan);
    bool any = false;
    for (int i = 0; i < (int)arrlen(c.sites) && !any; i++)
        any = c.sites[i].kind != K_BOX || hmlen(c.unwrapped) > 0;
    if (!any) { consume_free(&c); return; }

    c.table = iron_flow_bindings(root, arena);
    c.locals = iron_flow_binding_count(c.table);
    if (c.locals > 0) {
        size_t bytes = sizeof(uint64_t) * (size_t)((c.locals + 63) / 64);
        c.shared = (uint64_t *)iron_arena_alloc(arena, bytes, _Alignof(uint64_t));
        if (!c.shared) { consume_free(&c); return; }
        memset(c.shared, 0, bytes);
        SharedCtx sx = { &c, NULL };
        Iron_Visitor sv = { &sx, shared_visit, shared_leave };
        iron_ast_walk(root, &sv);
        arrfree(sx.closures);
    }
    /* What is consumed and is not a local binding gets a slot. Other
     * threads can reach a global or what a pointer leads to, so in a
     * function that starts a task only a place inside a local is followed. */
    for (int i = 0; i < (int)arrlen(c.sites); i++) {
        const Iron_Node *x = c.sites[i].operand;
        Iron_FlowPlace pl;
        const Iron_Node *index = NULL;
        bool local = false;
        if (c.sites[i].kind == K_FREE || target_index(&c, x) >= 0) continue;
        if (c.sites[i].kind == K_BOX) {
            if (c.concurrent || !slot_place(x, &pl)) continue;
        } else {
            if (x->kind == IRON_NODE_IDENT && c.sites[i].kind != K_RESOURCE) continue;
            if (!handle_place(&c, x, &pl, &index)) continue;
            local = c.locals > 0 && local_place(&c, x);
            if (c.concurrent && !local) continue;
        }
        if (pl.depth == 0 && strcmp(pl.root.name, "self") == 0) continue;
        Slot slot = { pl, place_text(&c, x), index, local };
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
        c.cond_decl = (const Iron_Node **)iron_arena_alloc(arena, sizeof(void *) * (size_t)n, _Alignof(void *));
        c.cond_site = (const Iron_Node **)iron_arena_alloc(arena, sizeof(void *) * (size_t)n, _Alignof(void *));
        c.cond_truth = (uint64_t *)iron_arena_alloc(arena, sizeof(uint64_t) * (size_t)c.words,
                                                    _Alignof(uint64_t));
        c.cond_mixed = (uint64_t *)iron_arena_alloc(arena, sizeof(uint64_t) * (size_t)c.words,
                                                    _Alignof(uint64_t));
    }
    if (n > 0 && c.site && c.capturer && c.reported && c.escapes && c.cond_decl && c.cond_site &&
        c.cond_truth && c.cond_mixed) {
        memset(c.cond_decl, 0, sizeof(void *) * (size_t)n);
        memset(c.cond_site, 0, sizeof(void *) * (size_t)n);
        memset(c.cond_truth, 0, sizeof(uint64_t) * (size_t)c.words);
        memset(c.cond_mixed, 0, sizeof(uint64_t) * (size_t)c.words);
        /* Each handle keeps a condition only while every call that ends
         * it under one names the same binding and value. */
        for (int i = 0; i < (int)arrlen(c.sites); i++) {
            const Site *site = &c.sites[i];
            int idx = site->when ? target_index(&c, site->operand) : -1;
            if (idx < 0) continue;
            if (!c.cond_decl[idx]) {
                c.cond_decl[idx] = site->when;
                c.cond_site[idx] = site->node;
                if (site->when_truth) set(c.cond_truth, idx);
            } else if (c.cond_decl[idx] != site->when || test(c.cond_truth, idx) != site->when_truth ||
                       c.cond_site[idx] != site->node) {
                set(c.cond_mixed, idx);
            }
        }
        memset(c.escapes, 0, sizeof(uint64_t) * (size_t)c.words);
        Iron_Visitor esc = { &c, escape_visit, NULL };
        iron_ast_walk(root, &esc);
        memset(c.site, 0, sizeof(void *) * (size_t)n);
        memset(c.capturer, 0, sizeof(void *) * (size_t)n);
        memset(c.reported, 0, sizeof(uint64_t) * (size_t)c.words);
        iron_path_conditions_plan(&c.conds, root, c.table);
        if (iron_path_facts_words(&c.conds, c.words) > CONSUME_CONDITION_WORDS + 1)
            c.conds.count = c.conds.unassigned;
        if (iron_path_facts_words(&c.conds, c.words) > CONSUME_CONDITION_WORDS + 1) c.conds.count = 0;
        Iron_FlowClient client = { &c, sizeof(uint64_t) * state_words(&c),
                                   cs_init, cs_copy, cs_join, cs_declare, cs_expr, cs_stmt,
                                   NULL, cs_closure, NULL, NULL, NULL };
        bool ok = iron_flow_run_assuming(&client, root, arena, cancel_flag, cs_assume);
        /* A spawned body runs on its own thread: what it frees, awaits and
         * then uses of its own is checked from a clean state. Analyzing
         * one may find more. */
        for (int i = 0; ok && i < (int)arrlen(c.pending); i++)
            ok = iron_flow_run_assuming(&client, c.pending[i], arena, cancel_flag, cs_assume);
        if (!ok) fn->incomplete = true;
    }
    if (c.live_failed) fn->incomplete = true;
    consume_free(&c);
}
