/* borrow_loans.c — the loan model and B1: a loan does not outlive its
 * origin (#961; docs/plans/2026-12-05-borrow-checker-design.md, "Model"
 * and "Rules"). The model is described in borrow_loans.h.
 *
 * A client of the flow engine (borrow_flow.h). Borrows are made by
 * `&place`, by `view()` / `view_mut()` / `bytes()`, by `heap` in an arena
 * (the value borrows from the arena) and by a closure that mentions a
 * carrier or captures a value as a borrow. They are copied by bindings,
 * assignments, positional construction, enum payloads, list literals,
 * `push` and patterns. They end when
 *
 *   - the block of a local ends (a parameter never ends; a `var` a closure
 *     mentions lives in a cell the closure keeps alive, so it is not
 *     ended either);
 *   - a `heap` binding is freed;
 *   - an arena is reset, restored to a save point taken before the value
 *     was allocated, or itself ends.
 *
 * B1 reports the next use of a binding whose borrow has ended, a value
 * that is returned while it borrows from a local, and a value with a
 * `drop` block that is destroyed after what it borrows from.
 *
 * What is not followed, and so not reported: what a callee does with its
 * arguments (call_effect() answers with the default until summaries
 * exist), a value stored through a pointer, in `self` or in a global, a
 * field of an `rc` object after its last handle, an element of a growable
 * list (B3), a task. A use of a field that cannot hold a borrow
 * (`slot.count`) is not a use of the borrow, and a store into a field
 * forgets that the aggregate was dangling: both lose reports rather than
 * invent them. */

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_loans.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { const Iron_Node *key; char value; } NodeSet;
typedef struct { const Iron_Node *key; int value; } NodeIndex;
typedef struct { const Iron_Node *key; const Iron_Node *value; } NodeNode;

/* What ends the storage of a binding. */
typedef enum {
    KIND_STACK = 0,     /* the end of its block */
    KIND_PARAM,         /* nothing within the body */
    KIND_HEAP,          /* `free` */
    KIND_ARENA_VALUE,   /* whatever ends its arena: the binding borrows from it */
    KIND_MARK,          /* an arena save point: `restore` ends what came after it */
    KIND_OTHER          /* not known: never ended */
} OriginKind;

typedef struct {
    Iron_Span    where;
    const char  *origin;
    Iron_LoanEnd why;
} Dangle;

enum { NONUSE_WRITE = 1, NONUSE_PLAIN_READ = 2 };

typedef struct {
    Iron_BorrowFunc    *fn;
    Iron_Program       *program;
    Iron_Arena         *arena;
    Iron_DiagList      *diags;
    const _Atomic bool *cancel;
    Iron_Node          *root;
    Iron_FlowBindings  *table;
    int                 n;           /* bindings; row n is the returned value */
    int                 rows, row_words;
    int                 cols, col_words;
    int                *col_of;      /* per binding: its column, or -1 */
    int                *col_owner;   /* stb_ds: column -> binding */
    int                *payload_col; /* per binding: the column of a nullable's payload, or -1 (B3) */
    uint8_t            *kind;        /* per binding: OriginKind */
    const Iron_Type   **type;        /* per binding, NULL when not known */
    uint64_t           *pinned;      /* per binding: a closure mentions it */
    uint64_t           *reported;    /* per row: one report is enough */
    Dangle             *dangle;      /* per row: how its borrow last ended */
    NodeIndex          *heap_arena;  /* `heap` expression -> its arena's binding, -1 unknown */
    NodeSet            *nonuse;      /* identifiers that do not read a borrow */
    NodeNode           *subject_of;  /* pattern -> the subject it destructures */
    NodeSet            *arg_lambdas; /* lambdas written as a call argument */
    NodeSet            *queued;      /* closures already in `pending` */
    NodeSet            *constructs;  /* construction -> 1 positional, 2 through an `init` */
    Iron_Node         **pending;     /* stb_ds: closures to analyze on their own */
    int                *marks;       /* stb_ds: bindings that hold a save point */
    const Iron_Node    *cur_return;
    const char *const  *drop_types;
    int                 drop_count;
    bool                drops_known;
    /* While scanning. */
    const Iron_Node   **parents;
    const Iron_Node   **arenas;
    const Iron_Node   **closures;
} Loans;

/* ── Sets ────────────────────────────────────────────────────────────────── */

static bool test(const uint64_t *s, int i) { return (s[i / 64] >> (i % 64)) & 1; }
static void set(uint64_t *s, int i) { s[i / 64] |= (uint64_t)1 << (i % 64); }
static void clear(uint64_t *s, int i) { s[i / 64] &= ~((uint64_t)1 << (i % 64)); }

/* The state: one set of origins per row, then two sets of rows. */
static uint64_t *row_loans(const Loans *c, void *state, int row) {
    return (uint64_t *)state + (size_t)row * (size_t)c->col_words;
}
static uint64_t *dang_some(const Loans *c, void *state) {
    return (uint64_t *)state + (size_t)c->rows * (size_t)c->col_words;
}
static uint64_t *dang_all(const Loans *c, void *state) {
    return dang_some(c, state) + c->row_words;
}
static size_t state_words(const Loans *c) {
    return (size_t)c->rows * (size_t)c->col_words + 2 * (size_t)c->row_words;
}

static void ls_init(Iron_Flow *f, void *state) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    memset(state, 0, sizeof(uint64_t) * state_words(c));
}

static void ls_copy(Iron_Flow *f, void *dst, const void *src) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    memcpy(dst, src, sizeof(uint64_t) * state_words(c));
}

static bool ls_join(Iron_Flow *f, void *dst, const void *src) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    uint64_t *d = (uint64_t *)dst;
    const uint64_t *s = (const uint64_t *)src;
    size_t all_from = (size_t)c->rows * (size_t)c->col_words + (size_t)c->row_words;
    size_t total = state_words(c);
    bool changed = false;
    for (size_t i = 0; i < total; i++) {
        /* Dangling on every path only if it is on both. */
        uint64_t next = i >= all_from ? (d[i] & s[i]) : (d[i] | s[i]);
        if (next != d[i]) { d[i] = next; changed = true; }
    }
    return changed;
}

/* ── Types ───────────────────────────────────────────────────────────────── */

static const Iron_Type *strip(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t;
}

static const Iron_Type *expr_type(const Iron_Node *e) {
    switch ((int)e->kind) {
        case IRON_NODE_IDENT: case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX:
        case IRON_NODE_METHOD_CALL: case IRON_NODE_CALL: case IRON_NODE_UNARY:
            return ((const Iron_ExprNode *)e)->resolved_type;
        default:
            return NULL;
    }
}

/* Can a value of this type hold a pointer, a view or a closure? Unknown
 * types cannot: a borrow that is not followed is never reported. */
static bool can_carry(const Iron_Type *t, int depth) {
    if (!t) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_PTR: case IRON_TYPE_VIEW: case IRON_TYPE_FUNC:
        case IRON_TYPE_INTERFACE: case IRON_TYPE_GENERIC_PARAM:
            return true;
        case IRON_TYPE_NULLABLE: return can_carry(t->nullable.inner, depth);
        case IRON_TYPE_ARRAY:    return can_carry(t->array.elem, depth);
        case IRON_TYPE_RC:       return can_carry(t->rc.inner, depth);
        case IRON_TYPE_WEAK_RC:  return can_carry(t->weak_rc.inner, depth);
        case IRON_TYPE_ENUM:     return !t->enu.decl || t->enu.decl->has_payloads;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (can_carry(t->tuple.elem_types[i], depth)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            if (can_carry(t->object.elem, depth) || can_carry(t->object.elem2, depth)) return true;
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return false;
            if (depth >= 6) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Node *fn = od->fields[i];
                if (!fn || fn->kind != IRON_NODE_FIELD) continue;
                const Iron_Field *fd = (const Iron_Field *)fn;
                const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
                if (!ft && fd->type_ann) return true;   /* not resolved: assume it can */
                if (can_carry(ft, depth + 1)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* A value stored in place: reaching a field or an element of it stays in
 * the same storage. */
static bool is_value_aggregate(const Iron_Type *t) {
    t = strip(t);
    return t && (t->kind == IRON_TYPE_OBJECT || t->kind == IRON_TYPE_TUPLE ||
                 t->kind == IRON_TYPE_ARRAY);
}

static bool is_arena_type(const Iron_Type *t) {
    t = strip(t);
    if (t && t->kind == IRON_TYPE_PTR) t = strip(t->ptr.pointee);
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, "Arena") == 0;
}

static bool inside(const Iron_Node *inner, const Iron_Node *outer) {
    if (!inner || !outer) return false;
    Iron_Span a = inner->span, b = outer->span;
    if (a.line < b.line || (a.line == b.line && a.col < b.col)) return false;
    if (a.end_line > b.end_line || (a.end_line == b.end_line && a.end_col > b.end_col)) return false;
    return true;
}

static int binding_of(const Loans *c, const Iron_Node *ident) {
    if (!ident || ident->kind != IRON_NODE_IDENT) return -1;
    return iron_flow_binding_index(c->table, iron_flow_ident_binding(ident));
}

/* `a.method(...)` on an arena named by a binding: that binding, else -1. */
static int arena_call(const Loans *c, const Iron_Node *e, const char *method) {
    if (!e || e->kind != IRON_NODE_METHOD_CALL) return -1;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    if (!mc->method || strcmp(mc->method, method) != 0) return -1;
    if (!mc->object || mc->object->kind != IRON_NODE_IDENT) return -1;
    if (!is_arena_type(expr_type(mc->object))) return -1;
    return binding_of(c, mc->object);
}

/* `x.view()`, `x.view_mut()`, `s.bytes()`: the result borrows from x. */
static bool is_view_call(const Iron_Node *e) {
    if (e->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    const Iron_Type *t = strip(mc->resolved_type);
    if (!t || t->kind != IRON_TYPE_VIEW || !mc->method || !mc->object) return false;
    return strcmp(mc->method, "view") == 0 || strcmp(mc->method, "view_mut") == 0 ||
           strcmp(mc->method, "bytes") == 0;
}

/* ── Calls: the seam for summaries (#964) ────────────────────────────────── */

/* What does `call` do with argument `arg` (IRON_LOAN_RECEIVER for the
 * receiver)? Until functions have summaries the answer is the default of
 * the specification for every callee: it borrows the argument for the call
 * and keeps nothing. Two operations of the language itself are known:
 * positional construction stores each argument in the new value, and
 * `push` / `insert` store theirs in the list. */
/* `T(a, b)` for an object without an `init`: each argument becomes a field. */
static bool is_positional_construction(Loans *c, const Iron_Node *e) {
    const char *type_name = NULL;
    if (e->kind == IRON_NODE_CONSTRUCT) {
        if (((const Iron_ConstructExpr *)e)->desugared) return false;
        type_name = ((const Iron_ConstructExpr *)e)->type_name;
    } else if (e->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)e;
        if (call->desugared || call->is_primitive_cast || !call->callee ||
            call->callee->kind != IRON_NODE_IDENT)
            return false;
        const Iron_Symbol *sym = ((const Iron_Ident *)call->callee)->resolved_sym;
        if (!sym || sym->sym_kind != IRON_SYM_TYPE) return false;
        type_name = sym->name;
    }
    if (!type_name) return false;
    ptrdiff_t slot = hmgeti(c->constructs, e);
    if (slot >= 0) return c->constructs[slot].value == 1;
    bool has_init = false;
    int total = c->program ? c->program->decl_count + c->program->prelude_decl_count : 0;
    for (int i = 0; i < total && !has_init; i++) {
        const Iron_Node *d = c->program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        has_init = md->is_init && md->type_name && strcmp(md->type_name, type_name) == 0;
    }
    hmput(c->constructs, e, has_init ? 2 : 1);
    return !has_init;
}

static Iron_LoanCallEffect call_effect(Loans *c, const Iron_Node *call, int arg) {
    Iron_LoanCallEffect e;
    memset(&e, 0, sizeof(e));
    if (!call || arg == IRON_LOAN_RECEIVER) return e;
    if (call->kind != IRON_NODE_METHOD_CALL) {
        e.to_result = is_positional_construction(c, call);
        return e;
    }
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    if (mc->is_memberwise) {
        e.to_result = true;
        return e;
    }
    const Iron_Type *rt = mc->object ? strip(expr_type(mc->object)) : NULL;
    if (rt && rt->kind == IRON_TYPE_ARRAY && mc->method && arg == mc->arg_count - 1 &&
        (strcmp(mc->method, "push") == 0 || strcmp(mc->method, "insert") == 0))
        e.to_receiver = true;
    return e;
}

/* ── What an expression borrows from ─────────────────────────────────────── */

static void or_into(const Loans *c, uint64_t *dst, const uint64_t *src) {
    for (int i = 0; i < c->col_words; i++) dst[i] |= src[i];
}

static void loans_of(Loans *c, void *state, const Iron_Node *e, uint64_t *out, int depth);

/* The storage `place` names, as a set of origins: the address of it, or a
 * view of it, borrows from these. */
static void place_loans(Loans *c, void *state, const Iron_Node *place, uint64_t *out) {
    bool through = false;   /* reached through a pointer or a view the root holds */
    const Iron_Node *e = place;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        const Iron_Node *obj = e->kind == IRON_NODE_FIELD_ACCESS
                                   ? ((const Iron_FieldAccess *)e)->object
                                   : ((const Iron_IndexExpr *)e)->object;
        const Iron_Type *t = obj ? strip(expr_type(obj)) : NULL;
        if (!t) return;
        if (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW) {
            through = true;
        } else if (e->kind == IRON_NODE_INDEX) {
            /* An element of a growable list lives in the list's buffer (B3). */
            if (t->kind != IRON_TYPE_ARRAY || t->array.size < 0) return;
        } else if (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_TUPLE) {
            return;         /* an `rc` object, an interface value: not followed */
        }
        e = obj;
    }
    int idx = binding_of(c, e);
    if (idx < 0) return;
    /* A place inside a nullable binding also borrows its payload (B3). */
    if (!through && e != place && c->payload_col[idx] >= 0) set(out, c->payload_col[idx]);
    if (through || c->kind[idx] == KIND_ARENA_VALUE) {
        or_into(c, out, row_loans(c, state, idx));
    } else if ((c->kind[idx] == KIND_STACK || c->kind[idx] == KIND_HEAP) && c->col_of[idx] >= 0) {
        set(out, c->col_of[idx]);
    }
}

typedef struct { Loans *c; void *state; uint64_t *out; const Iron_Node *closure; } CaptureCtx;

static bool capture_visit(Iron_Visitor *v, Iron_Node *n) {
    CaptureCtx *x = (CaptureCtx *)v->ctx;
    if (n->kind != IRON_NODE_IDENT) return true;
    Iron_FlowBinding b = iron_flow_ident_binding(n);
    int idx = iron_flow_binding_index(x->c->table, b);
    if (idx >= 0 && !inside(b.decl, x->closure))
        or_into(x->c, x->out, row_loans(x->c, x->state, idx));
    return true;
}

static int capture_binding(const Loans *c, const Iron_CaptureEntry *entry) {
    if (!entry->sym || !entry->sym->decl_node) return -1;
    Iron_FlowBinding b = { entry->sym->decl_node, entry->sym->name };
    return iron_flow_binding_index(c->table, b);
}

static void loans_of(Loans *c, void *state, const Iron_Node *e, uint64_t *out, int depth) {
    if (!e || depth > 32) return;
    switch ((int)e->kind) {
        case IRON_NODE_IDENT: {
            int idx = binding_of(c, e);
            if (idx >= 0 && can_carry(expr_type(e), 0)) or_into(c, out, row_loans(c, state, idx));
            break;
        }
        case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX: {
            /* An aggregate is one carrier: a part of it that can hold a
             * borrow may hold any of them. */
            Iron_FlowPlace place;
            if (!can_carry(expr_type(e), 0) || !iron_flow_place_of(e, &place)) break;
            int idx = iron_flow_binding_index(c->table, place.root);
            if (idx >= 0) or_into(c, out, row_loans(c, state, idx));
            break;
        }
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            if (u->op == (Iron_OpKind)IRON_TOK_AMP) place_loans(c, state, u->operand, out);
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            if (is_view_call(e)) {
                place_loans(c, state, mc->object, out);
                break;
            }
            int arena = arena_call(c, e, "save");
            if (arena >= 0) {
                if (c->col_of[arena] >= 0) set(out, c->col_of[arena]);
                break;
            }
            if (call_effect(c, e, IRON_LOAN_RECEIVER).to_result)
                loans_of(c, state, mc->object, out, depth + 1);
            for (int i = 0; i < mc->arg_count; i++)
                if (call_effect(c, e, i).to_result) loans_of(c, state, mc->args[i], out, depth + 1);
            break;
        }
        case IRON_NODE_CALL: {
            const Iron_CallExpr *call = (const Iron_CallExpr *)e;
            if (call->desugared) { loans_of(c, state, call->desugared, out, depth + 1); break; }
            for (int i = 0; i < call->arg_count; i++)
                if (call_effect(c, e, i).to_result)
                    loans_of(c, state, call->args[i], out, depth + 1);
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)e;
            if (ce->desugared) { loans_of(c, state, ce->desugared, out, depth + 1); break; }
            for (int i = 0; i < ce->arg_count; i++)
                if (call_effect(c, e, i).to_result) loans_of(c, state, ce->args[i], out, depth + 1);
            break;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            const Iron_EnumConstruct *ec = (const Iron_EnumConstruct *)e;
            for (int i = 0; i < ec->arg_count; i++) loans_of(c, state, ec->args[i], out, depth + 1);
            break;
        }
        case IRON_NODE_ARRAY_LIT: {
            const Iron_ArrayLit *a = (const Iron_ArrayLit *)e;
            for (int i = 0; i < a->element_count; i++)
                loans_of(c, state, a->elements[i], out, depth + 1);
            break;
        }
        case IRON_NODE_HEAP: {
            const Iron_HeapExpr *h = (const Iron_HeapExpr *)e;
            ptrdiff_t slot = hmgeti(c->heap_arena, e);
            int arena = slot >= 0 ? c->heap_arena[slot].value : -1;
            if (arena >= 0 && c->col_of[arena] >= 0) {
                /* The value lives in the arena, and ends with a restore to
                 * any save point taken before it. */
                int col = c->col_of[arena];
                set(out, col);
                for (int i = 0; i < (int)arrlen(c->marks); i++) {
                    int m = c->marks[i];
                    if (c->col_of[m] >= 0 && test(row_loans(c, state, m), col))
                        set(out, c->col_of[m]);
                }
            }
            loans_of(c, state, h->inner, out, depth + 1);
            break;
        }
        case IRON_NODE_RC:
            loans_of(c, state, ((const Iron_RcExpr *)e)->inner, out, depth + 1);
            break;
        case IRON_NODE_LAMBDA: {
            /* The closure holds a copy of every carrier it mentions, and
             * borrows what it captured as a borrow. */
            const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)e;
            CaptureCtx x = { c, state, out, e };
            Iron_Visitor v = { &x, capture_visit, NULL };
            if (le->body) iron_ast_walk(le->body, &v);
            for (int i = 0; i < le->capture_count; i++) {
                if (!le->captures[i].is_borrowed) continue;
                int idx = capture_binding(c, &le->captures[i]);
                if (idx >= 0 && c->kind[idx] == KIND_STACK && c->col_of[idx] >= 0)
                    set(out, c->col_of[idx]);
            }
            break;
        }
        default:
            break;
    }
}

/* ── Reports ─────────────────────────────────────────────────────────────── */

static const char *row_name(const Loans *c, int row) {
    return row < c->n ? iron_flow_binding_at(c->table, row).name : "the returned value";
}

static Iron_Span end_of(const Iron_Node *scope) {
    Iron_Span s = scope->span;
    s.line = s.end_line;
    s.col = s.end_col;
    return s;
}

static bool claim(Loans *c, int row) {
    if (test(c->reported, row)) return false;
    set(c->reported, row);
    return true;
}

static void emit(Loans *c, Iron_Span at, const char *msg, Iron_Span related, const char *label,
                 const char *hint) {
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_OUTLIVES, at, msg,
                                  NULL, related, label, hint);
}

static void report_use(Loans *c, void *state, int row, Iron_Span at, bool by_drop) {
    const Dangle *d = &c->dangle[row];
    /* A view that outlives the block of its source is E0369 / E0370. */
    const Iron_Type *own = row < c->n ? strip(c->type[row]) : NULL;
    if (own && own->kind == IRON_TYPE_VIEW && d->why == IRON_LOAN_END_SCOPE) return;
    if (!claim(c, row)) return;
    const char *o = d->origin ? d->origin : "?";
    bool sure = test(dang_all(c, state), row);
    const char *name = row_name(c, row);
    const char *verb = by_drop ? (sure ? "is dropped" : "may be dropped")
                               : (sure ? "is used" : "may be used");
    char msg[320], label[160], hint[320];
    switch (d->why) {
        case IRON_LOAN_END_FREE:
            snprintf(msg, sizeof(msg), "`%s` %s after `%s`, which it borrows from, was freed",
                     name, verb, o);
            snprintf(label, sizeof(label), "`%s` is freed here", o);
            snprintf(hint, sizeof(hint), "free `%s` after the last use of `%s`", o, name);
            break;
        case IRON_LOAN_END_RESET:
            snprintf(msg, sizeof(msg),
                     "`%s` %s after the arena `%s`, which holds its storage, was reset", name,
                     verb, o);
            snprintf(label, sizeof(label), "`%s` is reset here", o);
            snprintf(hint, sizeof(hint), "reset `%s` after the last use of `%s`", o, name);
            break;
        case IRON_LOAN_END_RESTORE:
            snprintf(msg, sizeof(msg),
                     "`%s` %s after its arena was restored to `%s`, a save point taken before "
                     "its storage was allocated", name, verb, o);
            snprintf(label, sizeof(label), "restored to `%s` here", o);
            snprintf(hint, sizeof(hint), "restore the arena after the last use of `%s`", name);
            break;
        case IRON_LOAN_END_REPLACED:
            /* B3: the storage is still there, what it held is not. */
            snprintf(msg, sizeof(msg),
                     "`%s` %s after `%s`, which it points into, was set to a value that may be "
                     "null", name, verb, o);
            snprintf(label, sizeof(label), "`%s` is assigned here", o);
            snprintf(hint, sizeof(hint),
                     "take the address again after the assignment, or keep a copy of the value "
                     "instead of its address");
            iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                          at, msg, NULL, d->where, label, hint);
            return;
        case IRON_LOAN_END_SCOPE:
        default:
            if (by_drop) {
                snprintf(msg, sizeof(msg),
                         "`%s` still borrows from `%s` when its `drop` block runs, and `%s` "
                         "is destroyed first", name, o, o);
                snprintf(label, sizeof(label), "`%s` ends here, before `%s` is dropped", o, name);
                snprintf(hint, sizeof(hint),
                         "declare `%s` before `%s`: locals are destroyed in reverse order of "
                         "declaration", o, name);
            } else {
                snprintf(msg, sizeof(msg),
                         "`%s` %s after `%s`, which it borrows from, went out of scope", name,
                         verb, o);
                snprintf(label, sizeof(label), "`%s` ends here", o);
                snprintf(hint, sizeof(hint),
                         "declare `%s` in the block where `%s` is last used, or keep a copy "
                         "of the value instead of its address", o, name);
            }
            break;
    }
    emit(c, at, msg, d->where, label, hint);
}

static void report_return(Loans *c, int origin, Iron_LoanEnd why, Iron_Span where) {
    if (!c->cur_return || !claim(c, c->n)) return;
    const Iron_ReturnStmt *r = (const Iron_ReturnStmt *)c->cur_return;
    const char *o = iron_flow_binding_at(c->table, origin).name;
    char msg[320], label[160];
    if (why == IRON_LOAN_END_FREE) {
        snprintf(msg, sizeof(msg),
                 "the returned value borrows from `%s`, which is freed before the function "
                 "returns", o);
        snprintf(label, sizeof(label), "`%s` is freed here", o);
        emit(c, r->value ? r->value->span : r->span, msg, where, label,
             "return a copy of the value, or leave the `free` to the caller");
    } else {
        snprintf(msg, sizeof(msg),
                 "the returned value borrows from `%s`, which ends when the function returns", o);
        snprintf(label, sizeof(label), "`%s` is declared here", o);
        emit(c, r->value ? r->value->span : r->span, msg,
             iron_flow_binding_at(c->table, origin).decl->span, label,
             "return the value itself instead of something that points to it");
    }
}

/* ── Events ──────────────────────────────────────────────────────────────── */

/* The storage of column `col` is gone: every row that borrowed from it is
 * dangling from here on. */
static void end_origin(Loans *c, void *state, int col, Iron_Span where, Iron_LoanEnd why) {
    const char *name = iron_flow_binding_at(c->table, c->col_owner[col]).name;
    for (int row = 0; row < c->rows; row++) {
        uint64_t *loans = row_loans(c, state, row);
        if (!test(loans, col)) continue;
        clear(loans, col);
        set(dang_some(c, state), row);
        set(dang_all(c, state), row);
        c->dangle[row].where = where;
        c->dangle[row].origin = name;
        c->dangle[row].why = why;
    }
}

static void use(Iron_Flow *f, void *state, int idx, const Iron_Node *at) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    if (idx < 0 || !iron_flow_final(f) || !test(dang_some(c, state), idx)) return;
    if (c->kind[idx] != KIND_ARENA_VALUE && hmgeti(c->nonuse, at) >= 0) return;
    report_use(c, state, idx, at->span, false);
}

static void rebind(Loans *c, void *state, int row, const uint64_t *loans) {
    memcpy(row_loans(c, state, row), loans, sizeof(uint64_t) * (size_t)c->col_words);
    clear(dang_some(c, state), row);
    clear(dang_all(c, state), row);
}

static uint64_t *scratch(Loans *c) {
    uint64_t *s = (uint64_t *)iron_arena_alloc(c->arena, sizeof(uint64_t) * (size_t)c->col_words,
                                               _Alignof(uint64_t));
    if (s) memset(s, 0, sizeof(uint64_t) * (size_t)c->col_words);
    return s;
}

static void ls_declare(Iron_Flow *f, void *state, Iron_FlowBinding b, const Iron_Node *init) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    int idx = iron_flow_binding_index(c->table, b);
    if (idx < 0) return;
    uint64_t *loans = scratch(c);
    if (!loans) return;
    const Iron_Node *from = init;
    if (!from && b.decl->kind == IRON_NODE_FOR) from = ((const Iron_ForStmt *)b.decl)->iterable;
    if (!from && b.decl->kind == IRON_NODE_PATTERN) {
        ptrdiff_t slot = hmgeti(c->subject_of, b.decl);
        if (slot >= 0) from = c->subject_of[slot].value;
    }
    if (from && (c->kind[idx] == KIND_ARENA_VALUE || c->kind[idx] == KIND_MARK ||
                 !c->type[idx] || can_carry(c->type[idx], 0)))
        loans_of(c, state, from, loans, 0);
    rebind(c, state, idx, loans);
}

/* The root of `place` when every step to it stays inside the root's own
 * storage (`s.a.b`, `xs[i]`), else -1. */
static int plain_root(const Loans *c, const Iron_Node *place) {
    const Iron_Node *e = place;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        const Iron_Node *obj = e->kind == IRON_NODE_FIELD_ACCESS
                                   ? ((const Iron_FieldAccess *)e)->object
                                   : ((const Iron_IndexExpr *)e)->object;
        if (!obj || !is_value_aggregate(expr_type(obj))) return -1;
        e = obj;
    }
    return binding_of(c, e);
}

static void ls_expr(Iron_Flow *f, void *state, Iron_Node *e) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    if (e->kind == IRON_NODE_IDENT) {
        use(f, state, binding_of(c, e), e);
        return;
    }
    if (e->kind != IRON_NODE_METHOD_CALL) return;
    Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)e;
    int arena = arena_call(c, e, "reset");
    if (arena >= 0) {
        if (c->col_of[arena] >= 0)
            end_origin(c, state, c->col_of[arena], e->span, IRON_LOAN_END_RESET);
        return;
    }
    if (arena_call(c, e, "restore") >= 0) {
        int mark = mc->arg_count == 1 ? binding_of(c, mc->args[0]) : -1;
        if (mark >= 0 && c->kind[mark] == KIND_MARK && c->col_of[mark] >= 0)
            end_origin(c, state, c->col_of[mark], e->span, IRON_LOAN_END_RESTORE);
        return;
    }
    /* An argument the callee stores in its receiver. */
    int receiver = -2;
    for (int i = 0; i < mc->arg_count; i++) {
        if (!call_effect(c, e, i).to_receiver) continue;
        if (receiver == -2) receiver = plain_root(c, mc->object);
        if (receiver < 0) break;
        loans_of(c, state, mc->args[i], row_loans(c, state, receiver), 0);
    }
}

static void ls_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    if (n->kind == IRON_NODE_ASSIGN) {
        Iron_AssignStmt *a = (Iron_AssignStmt *)n;
        if (!a->target || a->op != IRON_TOK_ASSIGN) {
            if (a->target && a->target->kind == IRON_NODE_IDENT)
                use(f, state, binding_of(c, a->target), a->target);
            return;
        }
        if (a->target->kind == IRON_NODE_IDENT) {
            int idx = binding_of(c, a->target);
            uint64_t *loans = idx >= 0 ? scratch(c) : NULL;
            if (!loans) return;
            /* B3: a nullable that may now be null has no payload to point into. */
            if (c->payload_col[idx] >= 0 && a->value) {
                const Iron_Type *vt = expr_type(a->value);
                if (a->value->kind == IRON_NODE_NULL_LIT || (vt && vt->kind == IRON_TYPE_NULLABLE))
                    end_origin(c, state, c->payload_col[idx], n->span, IRON_LOAN_END_REPLACED);
            }
            if (c->kind[idx] == KIND_ARENA_VALUE || !c->type[idx] || can_carry(c->type[idx], 0))
                loans_of(c, state, a->value, loans, 0);
            rebind(c, state, idx, loans);
            return;
        }
        /* A store into a part of an aggregate: it now also borrows what the
         * value does. Which part held the borrow that ended is not known,
         * so the store is taken to have replaced it. */
        int idx = plain_root(c, a->target);
        if (idx < 0) return;
        loans_of(c, state, a->value, row_loans(c, state, idx), 0);
        if (c->kind[idx] != KIND_ARENA_VALUE && a->value &&
            (a->value->kind == IRON_NODE_NULL_LIT || can_carry(expr_type(a->target), 0))) {
            clear(dang_some(c, state), idx);
            clear(dang_all(c, state), idx);
        }
    } else if (n->kind == IRON_NODE_RETURN) {
        const Iron_Node *value = ((Iron_ReturnStmt *)n)->value;
        uint64_t *loans = scratch(c);
        if (!loans) return;
        /* `return &local` is E0271 already, and a returned view E0369. */
        bool direct = value && value->kind == IRON_NODE_UNARY &&
                      ((const Iron_UnaryExpr *)value)->op == (Iron_OpKind)IRON_TOK_AMP;
        const Iron_Type *vt = value ? strip(expr_type(value)) : NULL;
        if (vt && vt->kind == IRON_TYPE_VIEW) direct = true;
        if (value && !direct) loans_of(c, state, value, loans, 0);
        rebind(c, state, c->n, loans);
        c->cur_return = n;
    } else if (n->kind == IRON_NODE_FREE) {
        const Iron_Node *x = ((Iron_FreeStmt *)n)->expr;
        int idx = binding_of(c, x);
        if (idx < 0 || c->kind[idx] != KIND_HEAP || c->col_of[idx] < 0) return;
        int col = c->col_of[idx];
        bool returned = iron_flow_final(f) && iron_flow_exiting_scope(f) &&
                        iron_flow_exiting_kind(f) == IRON_FLOW_EXIT_RETURN &&
                        test(row_loans(c, state, c->n), col);
        end_origin(c, state, col, n->span, IRON_LOAN_END_FREE);
        if (returned) report_return(c, idx, IRON_LOAN_END_FREE, n->span);
    }
}

static bool has_drop(Loans *c, int idx) {
    const Iron_Type *t = strip(c->type[idx]);
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
    if (!c->drops_known) {
        c->drop_types = iron_flow_drop_types(c->program, c->arena, &c->drop_count);
        c->drops_known = true;
    }
    for (int i = 0; i < c->drop_count; i++)
        if (c->drop_types[i] && strcmp(c->drop_types[i], t->object.decl->name) == 0) return true;
    return false;
}

static void ls_scope_exit(Iron_Flow *f, void *state, const Iron_Node *scope,
                          const Iron_FlowBinding *locals, int count, Iron_FlowExitKind kind) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    bool final = iron_flow_final(f);
    /* In the order the locals are destroyed. */
    for (int k = 0; k < count; k++) {
        int idx = iron_flow_binding_index(c->table, locals[k]);
        if (idx < 0) continue;
        /* Its `drop` block runs now and may read what it holds. */
        if (final && test(dang_some(c, state), idx) && c->kind[idx] == KIND_STACK &&
            c->dangle[idx].why == IRON_LOAN_END_SCOPE && has_drop(c, idx))
            report_use(c, state, idx, locals[k].decl->span, true);
        int col = c->col_of[idx];
        if (col < 0 || c->kind[idx] != KIND_STACK || test(c->pinned, idx)) continue;
        bool returned = final && kind == IRON_FLOW_EXIT_RETURN &&
                        test(row_loans(c, state, c->n), col);
        end_origin(c, state, col, end_of(scope), IRON_LOAN_END_SCOPE);
        if (returned) report_return(c, idx, IRON_LOAN_END_SCOPE, end_of(scope));
    }
}

static Iron_FlowClosureAction ls_closure(Iron_Flow *f, void *state, Iron_Node *n,
                                         Iron_FlowClosureKind kind) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    (void)state;
    if (kind == IRON_FLOW_CLOSURE_PARALLEL_FOR) return IRON_FLOW_CLOSURE_INLINE;
    /* A lambda written as an argument runs during the call. Any other
     * closure runs at a time this pass does not follow: its body is
     * analyzed on its own, knowing nothing of what it captured. */
    if (kind == IRON_FLOW_CLOSURE_LAMBDA && hmgeti(c->arg_lambdas, (const Iron_Node *)n) >= 0)
        return IRON_FLOW_CLOSURE_INLINE;
    if (hmgeti(c->queued, (const Iron_Node *)n) < 0) {
        hmput(c->queued, (const Iron_Node *)n, 1);
        arrput(c->pending, n);
    }
    return IRON_FLOW_CLOSURE_SKIP;
}

/* ── The scan before the analysis ────────────────────────────────────────── */

static void add_column(Loans *c, int idx) {
    if (idx < 0 || c->col_of[idx] >= 0) return;
    c->col_of[idx] = (int)arrlen(c->col_owner);
    arrput(c->col_owner, idx);
}

/* B3: `&opt.field` where `opt` is a nullable `var`: the pointer is good
 * only while `opt` holds the value it was taken from. */
static void add_payload_column(Loans *c, int idx, const Iron_Node *operand) {
    if (idx < 0 || c->payload_col[idx] >= 0 || !operand || operand->kind == IRON_NODE_IDENT) return;
    const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
    const Iron_Type *t = NULL;
    if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        t = vd->declared_type ? vd->declared_type : (vd->init ? expr_type(vd->init) : NULL);
    } else if (d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var) {
        t = ((const Iron_Param *)d)->resolved_type;
    }
    if (!t || t->kind != IRON_TYPE_NULLABLE) return;
    c->payload_col[idx] = (int)arrlen(c->col_owner);
    arrput(c->col_owner, idx);
}

static void map_pattern(Loans *c, const Iron_Node *pat, const Iron_Node *subject) {
    if (!pat || pat->kind != IRON_NODE_PATTERN) return;
    hmput(c->subject_of, pat, subject);
    const Iron_Pattern *p = (const Iron_Pattern *)pat;
    for (int i = 0; i < p->binding_count; i++)
        if (p->nested_patterns && i < (int)arrlen(p->nested_patterns))
            map_pattern(c, p->nested_patterns[i], subject);
}

/* Is this identifier only the way to a part of its binding that holds no
 * borrow, or to a part that is being overwritten? */
static void classify_ident(Loans *c, const Iron_Node *ident) {
    const Iron_Node *cur = ident;
    int i = (int)arrlen(c->parents) - 1;
    for (; i >= 0; i--) {
        const Iron_Node *p = c->parents[i];
        const Iron_Node *obj = p->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)p)->object
                             : p->kind == IRON_NODE_INDEX        ? ((const Iron_IndexExpr *)p)->object
                                                                 : NULL;
        if (obj != cur) break;
        if (!is_value_aggregate(expr_type(cur))) return;
        cur = p;
    }
    if (cur == ident) return;
    const Iron_Node *parent = i >= 0 ? c->parents[i] : NULL;
    if (parent && parent->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)parent)->target == cur)
        hmput(c->nonuse, ident, NONUSE_WRITE);
    else if (!can_carry(expr_type(cur), 0))
        hmput(c->nonuse, ident, NONUSE_PLAIN_READ);
}

static bool scan_visit(Iron_Visitor *v, Iron_Node *n) {
    Loans *c = (Loans *)v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_IDENT: {
            Iron_FlowBinding b = iron_flow_ident_binding(n);
            int idx = iron_flow_binding_index(c->table, b);
            if (idx < 0) break;
            if (!c->type[idx]) c->type[idx] = ((Iron_Ident *)n)->resolved_type;
            if (arrlen(c->closures) > 0 &&
                !inside(b.decl, c->closures[arrlen(c->closures) - 1]))
                set(c->pinned, idx);
            classify_ident(c, n);
            break;
        }
        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *u = (Iron_UnaryExpr *)n;
            Iron_FlowPlace place;
            if (u->op == (Iron_OpKind)IRON_TOK_AMP && u->operand &&
                iron_flow_place_of(u->operand, &place)) {
                add_column(c, iron_flow_binding_index(c->table, place.root));
                add_payload_column(c, iron_flow_binding_index(c->table, place.root), u->operand);
            }
            break;
        }
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL: {
            Iron_Node **args;
            int arg_count;
            if (n->kind == IRON_NODE_CALL) {
                args = ((Iron_CallExpr *)n)->args;
                arg_count = ((Iron_CallExpr *)n)->arg_count;
            } else {
                Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
                args = mc->args;
                arg_count = mc->arg_count;
                Iron_FlowPlace place;
                if (is_view_call(n) && iron_flow_place_of(mc->object, &place))
                    add_column(c, iron_flow_binding_index(c->table, place.root));
            }
            for (int i = 0; i < arg_count; i++)
                if (args[i] && args[i]->kind == IRON_NODE_LAMBDA)
                    hmput(c->arg_lambdas, (const Iron_Node *)args[i], 1);
            break;
        }
        case IRON_NODE_HEAP: {
            Iron_HeapExpr *h = (Iron_HeapExpr *)n;
            const Iron_Node *arena = h->arena_expr;
            if (!arena && arrlen(c->arenas) > 0) arena = c->arenas[arrlen(c->arenas) - 1];
            if (arena) {
                int idx = binding_of(c, arena);
                hmput(c->heap_arena, (const Iron_Node *)n, idx);
                add_column(c, idx);
            }
            break;
        }
        case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL: {
            const Iron_Node *init = n->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)n)->init
                                                                   : ((Iron_VarDecl *)n)->init;
            const char *name = n->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)n)->name
                                                              : ((Iron_VarDecl *)n)->name;
            if (!name || arena_call(c, init, "save") < 0) break;
            Iron_FlowBinding b = { n, name };
            int idx = iron_flow_binding_index(c->table, b);
            if (idx < 0) break;
            add_column(c, idx);
            arrput(c->marks, idx);
            break;
        }
        case IRON_NODE_MATCH: {
            Iron_MatchStmt *m = (Iron_MatchStmt *)n;
            for (int i = 0; i < m->case_count; i++) {
                Iron_MatchCase *mc = (Iron_MatchCase *)m->cases[i];
                if (mc && mc->kind == IRON_NODE_MATCH_CASE) map_pattern(c, mc->pattern, m->subject);
            }
            break;
        }
        case IRON_NODE_LAMBDA: {
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)n;
            for (int i = 0; i < le->capture_count; i++)
                if (le->captures[i].is_borrowed) add_column(c, capture_binding(c, &le->captures[i]));
            break;
        }
        default:
            break;
    }
    if (n->kind == IRON_NODE_IN_ARENA) arrput(c->arenas, ((Iron_InArenaBlock *)n)->arena_expr);
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) arrput(c->closures, n);
    arrput(c->parents, n);
    return true;
}

static void scan_leave(Iron_Visitor *v, Iron_Node *n) {
    Loans *c = (Loans *)v->ctx;
    if (arrlen(c->parents) > 0) (void)arrpop(c->parents);
    if (n->kind == IRON_NODE_IN_ARENA && arrlen(c->arenas) > 0) (void)arrpop(c->arenas);
    if ((n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) && arrlen(c->closures) > 0)
        (void)arrpop(c->closures);
}

static OriginKind kind_of(Loans *c, int idx, int depth) {
    Iron_FlowBinding b = iron_flow_binding_at(c->table, idx);
    if (b.decl->kind == IRON_NODE_PARAM) return KIND_PARAM;
    const Iron_Node *init = NULL;
    if (b.decl->kind == IRON_NODE_VAL_DECL) {
        if (((const Iron_ValDecl *)b.decl)->binding_count > 0) return KIND_STACK;
        init = ((const Iron_ValDecl *)b.decl)->init;
    } else if (b.decl->kind == IRON_NODE_VAR_DECL) {
        init = ((const Iron_VarDecl *)b.decl)->init;
    } else {
        return KIND_STACK;
    }
    for (int i = 0; i < (int)arrlen(c->marks); i++)
        if (c->marks[i] == idx) return KIND_MARK;
    if (!init) return KIND_STACK;
    if (init->kind == IRON_NODE_HEAP) {
        ptrdiff_t slot = hmgeti(c->heap_arena, init);
        if (slot < 0) return KIND_HEAP;
        return c->heap_arena[slot].value >= 0 ? KIND_ARENA_VALUE : KIND_OTHER;
    }
    if (init->kind == IRON_NODE_IDENT) {
        /* Another name for a heap or arena value: not followed. */
        int from = binding_of(c, init);
        if (from >= 0 && from != idx && depth < 16) {
            OriginKind k = kind_of(c, from, depth + 1);
            if (k == KIND_HEAP || k == KIND_ARENA_VALUE || k == KIND_OTHER) return KIND_OTHER;
        }
    }
    return KIND_STACK;
}

static void loans_free(Loans *c) {
    hmfree(c->heap_arena);
    hmfree(c->nonuse);
    hmfree(c->subject_of);
    hmfree(c->arg_lambdas);
    hmfree(c->queued);
    hmfree(c->constructs);
    arrfree(c->pending);
    arrfree(c->marks);
    arrfree(c->col_owner);
    arrfree(c->parents);
    arrfree(c->arenas);
    arrfree(c->closures);
}

static void *zeroed(Iron_Arena *arena, size_t size, size_t align) {
    void *p = iron_arena_alloc(arena, size ? size : 1, align);
    if (p) memset(p, 0, size);
    return p;
}

void iron_borrow_rule_loans(Iron_BorrowFunc *fn, Iron_Program *program, Iron_Arena *arena,
                            Iron_DiagList *diags, const _Atomic bool *cancel_flag) {
    if (!fn || !fn->decl || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    Iron_Node *root = (Iron_Node *)fn->decl;
    if (root->kind != IRON_NODE_FUNC_DECL && root->kind != IRON_NODE_METHOD_DECL) return;

    Loans c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.program = program;
    c.arena = arena;
    c.diags = diags;
    c.cancel = cancel_flag;
    c.root = root;
    c.table = iron_flow_bindings(root, arena);
    c.n = c.table ? iron_flow_binding_count(c.table) : 0;
    if (c.n == 0) return;

    c.rows = c.n + 1;
    c.row_words = (c.rows + 63) / 64;
    c.col_of = (int *)zeroed(arena, sizeof(int) * (size_t)c.n, _Alignof(int));
    c.payload_col = (int *)zeroed(arena, sizeof(int) * (size_t)c.n, _Alignof(int));
    c.kind = (uint8_t *)zeroed(arena, (size_t)c.n, 1);
    c.type = (const Iron_Type **)zeroed(arena, sizeof(void *) * (size_t)c.n, _Alignof(void *));
    c.pinned = (uint64_t *)zeroed(arena, sizeof(uint64_t) * (size_t)c.row_words, _Alignof(uint64_t));
    if (!c.col_of || !c.payload_col || !c.kind || !c.type || !c.pinned) return;
    for (int i = 0; i < c.n; i++) {
        c.col_of[i] = -1;
        c.payload_col[i] = -1;
        const Iron_Node *d = iron_flow_binding_at(c.table, i).decl;
        c.type[i] = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->declared_type
                  : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->declared_type
                  : d->kind == IRON_NODE_PARAM    ? ((const Iron_Param *)d)->resolved_type
                                                  : NULL;
        if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count > 0)
            c.type[i] = NULL;   /* the tuple's type, not the binding's */
    }

    /* Nothing is borrowed in most functions: look before building a state. */
    Iron_Visitor scan = { &c, scan_visit, scan_leave };
    iron_ast_walk(root, &scan);
    c.cols = (int)arrlen(c.col_owner);
    if (c.cols == 0) { loans_free(&c); return; }
    c.col_words = (c.cols + 63) / 64;
    for (int i = 0; i < c.n; i++) c.kind[i] = (uint8_t)kind_of(&c, i, 0);

    c.reported = (uint64_t *)zeroed(arena, sizeof(uint64_t) * (size_t)c.row_words, _Alignof(uint64_t));
    c.dangle = (Dangle *)zeroed(arena, sizeof(Dangle) * (size_t)c.rows, _Alignof(Dangle));
    if (c.reported && c.dangle) {
        Iron_FlowClient client = { &c, sizeof(uint64_t) * state_words(&c),
                                   ls_init, ls_copy, ls_join, ls_declare, ls_expr, ls_stmt,
                                   ls_scope_exit, ls_closure, NULL };
        bool ok = iron_flow_run(&client, root, arena, cancel_flag);
        /* Closures found on the way; analyzing one may find more. */
        for (int i = 0; ok && i < (int)arrlen(c.pending); i++) {
            c.cur_return = NULL;
            ok = iron_flow_run(&client, c.pending[i], arena, cancel_flag);
        }
    }
    loans_free(&c);
}
