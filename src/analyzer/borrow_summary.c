/* borrow_summary.c — function summaries: the declared ones of bodyless
 * functions (`//iron:summary`) and their validation (#964). */
#include "analyzer/borrow_runs.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/generics.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_builtins.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_alloc.h"
#include "analyzer/borrow_contract.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "hir/stdlib_origin.h"

#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Shape ───────────────────────────────────────────────────────────────── */

typedef struct {
    Iron_Node **generics;
    int generic_count;
    Iron_Node **params;
    int         param_count;
    int         recv_count;   /* leading params[] entries that are the receiver */
    bool        has_self;
    bool        has_result;
    const char *name;         /* for messages: `f`, `T.m` */
    const char *type_name;    /* NULL for a function */
} DeclShape;

/* The words for Iron_BorrowParamSummary.behind. */
static const struct { const char *word; uint32_t bit; } BEHIND[] = {
    { "locked", IRON_BORROW_BEHIND_LOCKED_READS }, { "locked-writes", IRON_BORROW_BEHIND_LOCKED_WRITES },
    { "unlocked", IRON_BORROW_BEHIND_READS },      { "unlocked-writes", IRON_BORROW_BEHIND_WRITES },
    { "open", IRON_BORROW_BEHIND_OPEN_READS },     { "open-writes", IRON_BORROW_BEHIND_OPEN_WRITES },
    { "runs", IRON_BORROW_TENSOR_RUNS },           { "adds-gradients", IRON_BORROW_TENSOR_ADDS },
    { "gradient", IRON_BORROW_TENSOR_GRADIENT },   { "gains", IRON_BORROW_TENSOR_GAINS },
    { "apart", IRON_BORROW_TENSOR_APART },         { "reads-given", IRON_BORROW_TENSOR_READS_GIVEN },
    { "runs-locked", IRON_BORROW_TENSOR_RUNS_LOCKED },
    { "adds-gradients-locked", IRON_BORROW_TENSOR_ADDS_LOCKED },
    { "gradient-locked", IRON_BORROW_TENSOR_GRADIENT_LOCKED },
    { "writes-now", IRON_BORROW_TENSOR_WRITES_NOW },
    { "uses-now", IRON_BORROW_TENSOR_USES_NOW },
    { "reads-given-each", IRON_BORROW_TENSOR_READS_EACH },
    { "keeps-made", IRON_BORROW_TENSOR_KEEPS_MADE },
    { "sends-twice", IRON_BORROW_TENSOR_SENDS_TWICE },
    { "uses-sent", IRON_BORROW_TENSOR_USES_SENT },
    { "writes-sent", IRON_BORROW_TENSOR_WRITES_SENT },
    { "locks-apart", IRON_BORROW_TENSOR_LOCKS_APART },
    { "relocks", IRON_BORROW_TENSOR_RELOCKS },
    { "locks-tangled", IRON_BORROW_TENSOR_LOCKS_TANGLED },
    { "sends-each", IRON_BORROW_TENSOR_SENDS_EACH },
    { "gives-run", IRON_BORROW_TENSOR_GIVES_RUN },
    { "uses-run", IRON_BORROW_TENSOR_USES_RUN },
    { "writes-run", IRON_BORROW_TENSOR_WRITES_RUN },
    { "put-apart", IRON_BORROW_TENSOR_PUT_APART },
    { NULL, 0 },
};
static const struct { const char *word; uint32_t bit; } OF_RESULT[] = {
    { "result-gains", IRON_BORROW_TENSOR_GAINS },  { "result-tangled", IRON_BORROW_TENSOR_TANGLED },
    { "result-writes-given", IRON_BORROW_TENSOR_WRITES_GIVEN },
    { "result-locks-tangled", IRON_BORROW_TENSOR_LOCKS_TANGLED },
    { NULL, 0 },
};

/* The words for the masks of slots beside `hands`. */
enum { ROUTES = 11, GLOBAL_ROUTES = 14 };   /* (`gets`: of a global alone) */
static const char *const ROUTE[GLOBAL_ROUTES] = { "hands-locked", "hands-run", "hands-run-locked", "hands-caught",
                                                 "hands-caught-locked", "beside", "hands-graph",
                                                 "hands-gives", "hands-gives-graph", "hands-adds", "hands-takes", "gets", "gets-run", "gets-caught" };

static uint64_t *param_route(Iron_BorrowParamSummary *p, int route) {
    return route == 0 ? &p->behind_hands : route == 1 ? &p->run_hands : route == 2 ? &p->run_hands_locked
         : route == 3 ? &p->caught_hands : route == 4 ? &p->caught_hands_locked : route == 5 ? &p->beside : route == 6 ? &p->graph_hands
         : route == 7 ? &p->gives_hands : route == 8 ? &p->gives_graph_hands : route == 9 ? &p->adds_hands : &p->takes_hands;
}

static uint64_t *global_route(Iron_BorrowGlobal *g, int route) {
    return route == 0 ? &g->behind_hands : route == 1 ? &g->run_hands : route == 2 ? &g->run_hands_locked
         : route == 3 ? &g->caught_hands : route == 4 ? &g->caught_hands_locked
         : route == 5 ? &g->beside : route == 6 ? &g->graph_hands : route == 7 ? &g->gives_hands
         : route == 8 ? &g->gives_graph_hands : route == 9 ? &g->adds_hands : route == 10 ? &g->takes_hands
         : route == 11 ? &g->gets : route == 12 ? &g->gets_run : &g->gets_caught;
}

static uint64_t hands_bit(int slot) {
    return (uint64_t)1 << (slot < IRON_BORROW_HANDS_SLOTS ? slot : IRON_BORROW_HANDS_SLOTS - 1);
}

static bool decl_shape(const Iron_Node *d, DeclShape *out) {
    memset(out, 0, sizeof(*out));
    if (!d) return false;
    if (d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        out->generics = fd->generic_params;
        out->generic_count = fd->generic_param_count;
        out->params = fd->params;
        out->param_count = fd->param_count;
        out->has_result = fd->return_type != NULL;
        out->name = fd->name ? fd->name : "?";
        return true;
    }
    if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        out->generics = md->generic_params;
        out->generic_count = md->generic_param_count;
        out->params = md->params;
        out->param_count = md->param_count;
        out->recv_count = iron_method_recv_count(md);
        if (out->recv_count > out->param_count) out->recv_count = out->param_count;
        out->has_self = !md->is_static;
        out->has_result = md->return_type != NULL;
        out->name = md->method_name ? md->method_name : "?";
        out->type_name = md->type_name;
        return true;
    }
    return false;
}

static const Iron_BorrowParamSummary DEFAULT_PARAM = { .name = "" };

/* An interface method signature is a function declaration, but what it
 * stands for has a receiver unless it is `static`. */
static bool sig_shape(const Iron_Node *sig, DeclShape *out) {
    if (!sig || sig->kind != IRON_NODE_FUNC_DECL || !decl_shape(sig, out)) return false;
    out->has_self = !((const Iron_FuncDecl *)sig)->is_static;
    return true;
}

static char *summary_string(Iron_Arena *arena, const char *s, size_t len) {
    char *copy = iron_arena_strdup(arena, s, len);
    if (!copy) iron_oom_abort("borrow summary string");
    return copy;
}

static Iron_BorrowSummary *summary_for_shape(const DeclShape *sh, Iron_Arena *arena);

Iron_BorrowSummary *iron_borrow_summary_default(const Iron_Node *decl, Iron_Arena *arena) {
    DeclShape shape;
    if (!decl_shape(decl, &shape)) return NULL;
    return summary_for_shape(&shape, arena);
}

static Iron_BorrowSummary *summary_for_shape(const DeclShape *sh, Iron_Arena *arena) {
    DeclShape shape = *sh;
    Iron_BorrowSummary *s = BORROW_ARRAY(arena, Iron_BorrowSummary, 1);
    s->has_self = shape.has_self;
    s->has_result = shape.has_result;
    s->param_count = shape.param_count - shape.recv_count;
    if (shape.has_self) {
        if (s->param_count == INT_MAX) iron_oom_abort("borrow parameter count");
        s->param_count++;
    }
    if (s->param_count == 0) return s;
    s->params = BORROW_ARRAY(arena, Iron_BorrowParamSummary, (size_t)s->param_count);
    int slot = 0;
    if (shape.has_self) s->params[slot++].name = "self";
    for (int i = shape.recv_count; i < shape.param_count; i++) {
        const Iron_Param *p = (const Iron_Param *)shape.params[i];
        const Iron_Type *pt = p ? p->resolved_type : NULL;
        while (pt && pt->kind == IRON_TYPE_NULLABLE) pt = pt->nullable.inner;
        s->params[slot].pointer = pt && (pt->kind == IRON_TYPE_PTR || pt->kind == IRON_TYPE_VIEW);
        s->params[slot++].name = (p && p->name) ? p->name : "";
    }
    return s;
}

int iron_borrow_summary_self_slot(const Iron_BorrowSummary *s) {
    return (s && s->has_self) ? 0 : -1;
}

int iron_borrow_summary_slot(const Iron_BorrowSummary *s, const Iron_Node *callee_decl,
                             int param_index) {
    DeclShape shape;
    if (!decl_shape(callee_decl, &shape)) return -1;
    if (param_index < 0 || param_index >= shape.param_count) return -1;
    int slot = param_index < shape.recv_count
                   ? 0
                   : param_index - shape.recv_count
                         + ((s ? s->has_self : shape.has_self) ? 1 : 0);
    if (param_index < shape.recv_count && !shape.has_self) return -1;
    if (s && slot >= s->param_count) return -1;
    return slot;
}

const Iron_BorrowParamSummary *iron_borrow_summary_param(const Iron_BorrowSummary *s, int slot) {
    if (!s || slot < 0 || slot >= s->param_count) return &DEFAULT_PARAM;
    return &s->params[slot];
}

bool iron_borrow_summary_flows(const Iron_BorrowSummary *s, int from, int to) {
    if (to < 0 || to >= IRON_BORROW_SUMMARY_MAX_SLOTS) return false;
    return (iron_borrow_summary_param(s, from)->to_param >> to) & 1u;
}

bool iron_borrow_summary_direct(const Iron_BorrowSummary *s, int slot, Iron_BorrowFact fact) {
    if (!s) return false;
    return (iron_borrow_summary_param(s, slot)->direct >> (int)fact) & 1u;
}

bool iron_borrow_summary_writes_slot(const Iron_BorrowSummary *s, int slot) {
    if (!s || slot < 0 || slot >= s->param_count) return false;
    if (s->params[slot].restructures || s->params[slot].writes) return true;
    for (int i = 0; i < s->param_count && slot < IRON_BORROW_SUMMARY_MAX_SLOTS; i++)
        if (i != slot && ((s->params[i].to_param >> slot) & 1u)) return true;
    return false;
}

bool iron_borrow_summary_is_default(const Iron_BorrowSummary *s) {
    if (!s) return true;
    if (s->task_fact_count || s->shared_type_count || s->reads_globals || s->writes_globals || s->detaches ||
        s->read_global_count || s->written_global_count || s->changed_global_count ||
        s->handed_global_count || s->tensor_global_count || s->tensor_move_count || s->result_tensors || s->touches_guarded || s->block_touches || s->main_thread || s->unfollowed_call || s->calls_field ||
        s->into_count || s->own_fields_known)
        return false;
    for (int i = 0; i < s->param_count; i++) {
        const Iron_BorrowParamSummary *p = &s->params[i];
        if (p->to_result || p->to_param || p->task.line || p->escapes || p->restructures || p->resets ||
            p->releases || p->consumes || p->stale || p->calls || p->writes || p->changes || p->lent ||
            p->shared_writes || p->updates || p->behind || p->behind_hands || p->run_hands ||
            p->run_hands_locked || p->caught_hands || p->caught_hands_locked || p->beside || p->graph_hands || p->gives_hands ||
            p->gives_graph_hands || p->adds_hands || p->takes_hands || p->hands || p->replaces)
            return false;
    }
    return true;
}

/* ── Join ────────────────────────────────────────────────────────────────── */

bool iron_borrow_add_task_fact(Iron_BorrowSummary *s, Iron_TaskFactKind kind, const char *name, bool alone,
                               Iron_Span at, Iron_Arena *arena) {
    int i = 0;
    for (; i < s->task_fact_count; i++) {
        Iron_TaskFact *f = &s->task_facts[i];
        int cmp = kind == f->kind ? strcmp(name, f->name) : (int)kind - (int)f->kind;
        if (!cmp) cmp = (int)alone - (int)f->alone;
        if (!cmp) return false;
        if (cmp < 0) break;
    }
    Iron_TaskFact *facts = BORROW_ARRAY(arena, Iron_TaskFact, (size_t)s->task_fact_count + 1);
    if (i) memcpy(facts, s->task_facts, (size_t)i * sizeof(*facts));
    facts[i] = (Iron_TaskFact){ kind, summary_string(arena, name, strlen(name)), at, alone };
    if (i < s->task_fact_count)
        memcpy(facts + i + 1, s->task_facts + i, (size_t)(s->task_fact_count - i) * sizeof(*facts));
    s->task_facts = facts;
    s->task_fact_count++;
    return true;
}

/* Adds a type to the sorted set. True when it was not there. */
static bool add_shared_type(Iron_BorrowSummary *s, const char *type, Iron_Arena *arena) {
    int at = 0;
    while (at < s->shared_type_count) {
        int c = strcmp(s->shared_types[at], type);
        if (c == 0) return false;
        if (c > 0) break;
        at++;
    }
    const char **grown = BORROW_ARRAY(arena, const char *, (size_t)s->shared_type_count + 1);
    for (int i = 0; i < at; i++) grown[i] = s->shared_types[i];
    grown[at] = type;
    for (int i = at; i < s->shared_type_count; i++) grown[i + 1] = s->shared_types[i];
    s->shared_types = grown;
    s->shared_type_count++;
    return true;
}

bool iron_borrow_summary_add_shared(Iron_BorrowSummary *s, const char *type, Iron_Arena *arena) {
    if (!s || !type) return false;
    for (int i = 0; i < s->shared_type_count; i++)
        if (strcmp(s->shared_types[i], type) == 0) return false;
    return add_shared_type(s, summary_string(arena, type, strlen(type)), arena);
}

bool iron_borrow_summary_join_field(const char **have, const char *field) {
    if (!field) field = IRON_BORROW_ANY_FIELD;
    if (*have && (strcmp(*have, field) == 0 || strcmp(*have, IRON_BORROW_ANY_FIELD) == 0)) return false;
    *have = *have ? IRON_BORROW_ANY_FIELD : field;
    return true;
}

static bool same_part(const char *a, const char *b) { return a == b || (a && b && strcmp(a, b) == 0); }

/* Does `a` say all that `b` says? The part `x` of a result that is the
 * parameter itself is the part `x` of the parameter. */
static bool fixed_covers(const Iron_BorrowFixed *a, const Iron_BorrowFixed *b) {
    if (a->what != b->what || (a->by & ~b->by) || (a->when & ~b->when) ||
        (a->element && !b->element) || a->inside > b->inside)
        return false;
    return (same_part(a->at, b->at) && same_part(a->field, b->field)) ||
           (!a->at && !a->field && b->at && same_part(b->at, b->field));
}

/* More ways than this are not kept: what is left out is not refused for the
 * turns of a loop in a build without the checker. */
#define FIXED_MAX 24

bool iron_borrow_fixed_add(Iron_BorrowFixedSet *set, const Iron_BorrowFixed *f, Iron_Arena *arena) {
    int kept = 0;
    for (int i = 0; i < set->count; i++) {
        if (fixed_covers(&set->items[i], f)) return false;
        if (!fixed_covers(f, &set->items[i])) kept++;
    }
    if (kept >= FIXED_MAX) return false;
    Iron_BorrowFixed *items = BORROW_ARRAY(arena, Iron_BorrowFixed, (size_t)kept + 1);
    int n = 0;
    for (int i = 0; i < set->count; i++)
        if (!fixed_covers(f, &set->items[i])) items[n++] = set->items[i];
    items[n++] = *f;
    set->items = items;
    set->count = n;
    return true;
}

static bool add_fixed_set(Iron_BorrowFixedSet *set, const Iron_BorrowFixedSet *from, Iron_Arena *arena) {
    bool grew = false;
    if (set->items == from->items) return false;
    for (int i = 0; i < from->count; i++) grew |= iron_borrow_fixed_add(set, &from->items[i], arena);
    return grew;
}

static int name_order(const char *a, const char *b) {
    return a && b ? strcmp(a, b) : (a ? 1 : 0) - (b ? 1 : 0);
}

/* The entries are kept in this order: the set does not depend on which of
 * two implementations was read first. */
static int into_order(const Iron_BorrowInto *a, const Iron_BorrowInto *b) {
    int c = a->to != b->to ? a->to - b->to : a->slot != b->slot ? a->slot - b->slot : a->depth - b->depth;
    if (!c) c = name_order(a->field, b->field);
    if (!c) c = name_order(a->global_name, b->global_name);
    if (!c) c = (a->global ? 1 : 0) - (b->global ? 1 : 0);
    for (int i = 0; i < a->depth && !c; i++) {
        c = name_order(a->steps[i], b->steps[i]);
        if (!c) c = a->index[i] - b->index[i];
    }
    return c;
}

/* More of them than this are not kept: a pointer into one that is left out
 * is stopped where it is read. */
#define INTO_MAX 32

bool iron_borrow_summary_add_into(Iron_BorrowSummary *s, const Iron_BorrowInto *into, Iron_Arena *arena) {
    int at = 0;
    for (; at < s->into_count; at++) {
        int c = into_order(&s->into[at], into);
        if (c == 0) return false;
        if (c > 0) break;
    }
    if (s->into_count >= INTO_MAX) return false;
    Iron_BorrowInto *items = BORROW_ARRAY(arena, Iron_BorrowInto, (size_t)s->into_count + 1);
    for (int i = 0; i < at; i++) items[i] = s->into[i];
    items[at] = *into;
    for (int i = at; i < s->into_count; i++) items[i + 1] = s->into[i];
    s->into = items;
    s->into_count++;
    return true;
}

bool iron_borrow_into_place(const Iron_BorrowSummary *s, const Iron_BorrowInto *in, char *out, size_t size) {
    size_t at = (size_t)snprintf(out, size, "%s%s", in->slot < 0 ? "global " : "",
                                 in->slot < 0 ? in->global_name : s->params[in->slot].name);
    for (int k = 0; k < in->depth && at < size; k++) {
        if (in->steps[k]) at += (size_t)snprintf(out + at, size - at, ".%s", in->steps[k]);
        else if (in->index[k] >= 0) at += (size_t)snprintf(out + at, size - at, "[%d]", in->index[k]);
        else at += (size_t)snprintf(out + at, size - at, "[]");
    }
    return at < size;
}

bool iron_borrow_summary_own_field(Iron_BorrowSummary *s, const Iron_BorrowOwnField *f, Iron_Arena *arena) {
    int at = 0;
    for (; at < s->own_field_count; at++) {
        int c = s->own_fields[at].slot - f->slot;
        if (!c) c = strcmp(s->own_fields[at].name, f->name);
        if (c > 0) break;
        if (c < 0) continue;
        /* (The set is the summary's own.) */
        Iron_BorrowOwnField *have = &((Iron_BorrowOwnField *)s->own_fields)[at];
        bool grew = (f->reads && !have->reads) || (f->late && !have->late) || (f->sets && !have->sets) ||
                    (f->passes && !have->passes) || (f->leaves_stale && !have->leaves_stale) ||
                    (f->leaves_stale && have->leaves_stale && have->stale_by &&
                     (!f->stale_by || strcmp(f->stale_by, have->stale_by) != 0)) ||
                    (f->shares && !have->shares) || (f->takes && !have->takes) || (f->outlives && !have->outlives) ||
                    (f->stores && !have->stores) || (f->returns && !have->returns);
        have->stores |= f->stores;
        have->returns |= f->returns;
        have->shares |= f->shares;
        have->takes |= f->takes;
        have->outlives |= f->outlives;
        have->passes |= f->passes;
        /* (Of one value, then of another: of any.) */
        if (f->leaves_stale && !have->leaves_stale) have->stale_by = f->stale_by;
        else if (f->leaves_stale && have->stale_by && (!f->stale_by || strcmp(f->stale_by, have->stale_by) != 0))
            have->stale_by = NULL;
        have->leaves_stale |= f->leaves_stale;
        have->reads |= f->reads;
        have->late |= f->late;
        have->sets |= f->sets;
        return grew;
    }
    Iron_BorrowOwnField *items = BORROW_ARRAY(arena, Iron_BorrowOwnField, (size_t)s->own_field_count + 1);
    for (int i = 0; i < at; i++) items[i] = s->own_fields[i];
    items[at] = *f;
    for (int i = at; i < s->own_field_count; i++) items[i + 1] = s->own_fields[i];
    s->own_fields = items;
    s->own_field_count++;
    return true;
}

bool iron_borrow_global_is_one_place(const Iron_BorrowGlobal *g) {
    for (int i = 0; i < g->fixed.count; i++)
        if (!g->fixed.items[i].by) return true;
    return false;
}

/* Adds a global to a sorted set. True when it was not there. */
static bool add_global(const Iron_BorrowGlobal **set, int *count, Iron_BorrowGlobal g,
                       Iron_Arena *arena) {
    int at = 0;
    while (at < *count) {
        int c = strcmp((*set)[at].name, g.name);
        /* A global of a library, which has no declaration here, is not the
         * program's global of the same name: it sorts after it. */
        if (c == 0) c = (int)!(*set)[at].decl - (int)!g.decl;
        if (c == 0) {
            /* The set is the summary's own: mark a whole assignment, and
             * where else a handle goes. */
            Iron_BorrowGlobal *have = &((Iron_BorrowGlobal *)*set)[at];
            bool grew = (g.assigned && !have->assigned) || (g.hands & ~have->hands) ||
                        (have->renamed && !g.renamed) || (g.behind & ~have->behind);
            grew |= add_fixed_set(&have->fixed, &g.fixed, arena);
            have->behind |= g.behind;
            for (int r = 0; r < GLOBAL_ROUTES; r++) {
                grew |= (*global_route(&g, r) & ~*global_route(have, r)) != 0;
                *global_route(have, r) |= *global_route(&g, r);
            }
            have->assigned |= g.assigned;
            have->hands |= g.hands;
            have->renamed &= g.renamed;
            return grew;
        }
        if (c > 0) break;
        at++;
    }
    Iron_BorrowGlobal *grown = BORROW_ARRAY(arena, Iron_BorrowGlobal, (size_t)*count + 1);
    for (int i = 0; i < at; i++) grown[i] = (*set)[i];
    grown[at] = g;
    for (int i = at; i < *count; i++) grown[i + 1] = (*set)[i];
    *set = grown;
    (*count)++;
    return true;
}

/* Is `g` a top-level binding? */
static bool is_global_decl(const Iron_Node *g) {
    if (g && g->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)g)->is_global;
    if (g && g->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)g)->is_global;
    return false;
}

static bool same_name(const char *name, size_t len, const char *n) {
    return n && strlen(n) == len && memcmp(name, n, len) == 0;
}

/* The name `name` as the top-level binding `g` declares it, or NULL when
 * it does not. A destructuring `val (a, b) = e` declares each of its names
 * and has no name of its own: a summary lists each one it touches by that
 * name (#1722). */
static const char *global_decl_names(const Iron_Node *g, const char *name, size_t len) {
    if (!is_global_decl(g)) return NULL;
    if (g->kind == IRON_NODE_VAR_DECL) {
        const char *n = ((const Iron_VarDecl *)g)->name;
        return same_name(name, len, n) ? n : NULL;
    }
    const Iron_ValDecl *v = (const Iron_ValDecl *)g;
    if (v->binding_count == 0) return same_name(name, len, v->name) ? v->name : NULL;
    for (int i = 0; i < v->binding_count; i++)
        if (same_name(name, len, v->binding_names[i])) return v->binding_names[i];
    return NULL;
}

static const char *decl_label(const DeclShape *shape, char *buf, size_t size);

static bool add_one_global(Iron_BorrowSummary *s, const Iron_Node *global_decl, const char *name,
                           bool write, bool assigned, const Iron_Node *toucher,
                           Iron_Arena *arena);

bool iron_borrow_summary_add_global(Iron_BorrowSummary *s, const Iron_Node *global_decl,
                                    const char *name, bool write, const Iron_Node *toucher,
                                    Iron_Arena *arena) {
    return add_one_global(s, global_decl, name, write, false, toucher, arena);
}

bool iron_borrow_summary_assign_global(Iron_BorrowSummary *s, const Iron_Node *global_decl,
                                       const char *name, const Iron_Node *toucher,
                                       Iron_Arena *arena) {
    return add_one_global(s, global_decl, name, true, true, toucher, arena);
}

bool iron_borrow_summary_assigns_global(const Iron_BorrowSummary *s, const Iron_Node *decl) {
    for (int i = 0; s && decl && i < s->written_global_count; i++)
        if (s->written_globals[i].decl == decl) return s->written_globals[i].assigned;
    return false;
}

static bool add_one_global(Iron_BorrowSummary *s, const Iron_Node *global_decl, const char *name,
                           bool write, bool assigned, const Iron_Node *toucher,
                           Iron_Arena *arena) {
    name = name ? global_decl_names(global_decl, name, strlen(name)) : NULL;
    if (!s || !name || iron_borrow_global_is_guarded(global_decl, name)) return false;
    const Iron_BorrowGlobal *set = write ? s->written_globals : s->read_globals;
    int count = write ? s->written_global_count : s->read_global_count;
    for (int i = 0; i < count; i++) {
        if (!set[i].decl || strcmp(set[i].name, name) != 0) continue;
        if (!assigned || set[i].assigned) return false;
        ((Iron_BorrowGlobal *)set)[i].assigned = true;
        return true;
    }
    Iron_BorrowGlobal g = { .name = name, .decl = global_decl, .assigned = assigned };
    DeclShape shape;
    if (toucher && decl_shape(toucher, &shape) && shape.name) {
        char label[256];
        decl_label(&shape, label, sizeof(label));
        g.in = summary_string(arena, label, strlen(label));
    }
    return write ? add_global(&s->written_globals, &s->written_global_count, g, arena)
                 : add_global(&s->read_globals, &s->read_global_count, g, arena);
}

bool iron_borrow_summary_add_changed_global(Iron_BorrowSummary *s, const Iron_Node *global_decl,
                                            const char *name, const Iron_Node *toucher,
                                            Iron_Arena *arena) {
    name = name ? global_decl_names(global_decl, name, strlen(name)) : NULL;
    if (!s || !name || iron_borrow_global_is_guarded(global_decl, name)) return false;
    Iron_BorrowGlobal g = { .name = name, .decl = global_decl };
    DeclShape shape;
    if (toucher && decl_shape(toucher, &shape) && shape.name) {
        char label[256];
        decl_label(&shape, label, sizeof(label));
        g.in = summary_string(arena, label, strlen(label));
    }
    return add_global(&s->changed_globals, &s->changed_global_count, g, arena);
}

bool iron_borrow_summary_add_renamed_write(Iron_BorrowSummary *s, const Iron_BorrowGlobal *g,
                                           const Iron_BorrowFixed *fixed, const Iron_Node *writer,
                                           Iron_Arena *arena) {
    if (!s || (g->decl && iron_borrow_global_is_guarded(g->decl, g->name))) return false;
    Iron_BorrowGlobal far = *g;
    far.hands = 0;
    far.renamed = true;
    memset(&far.fixed, 0, sizeof(far.fixed));
    if (fixed) iron_borrow_fixed_add(&far.fixed, fixed, arena);
    DeclShape shape;
    if (!far.in && writer && decl_shape(writer, &shape) && shape.name) {
        char label[256];
        decl_label(&shape, label, sizeof(label));
        far.in = summary_string(arena, label, strlen(label));
    }
    return add_global(&s->changed_globals, &s->changed_global_count, far, arena);
}

bool iron_borrow_summary_hand_global(Iron_BorrowSummary *s, const Iron_BorrowGlobal *g,
                                     Iron_Arena *arena) {
    return s && add_global(&s->handed_globals, &s->handed_global_count, *g, arena);
}

bool iron_borrow_summary_tensor_global(Iron_BorrowSummary *s, const Iron_BorrowGlobal *g, Iron_Arena *arena) {
    return s && add_global(&s->tensor_globals, &s->tensor_global_count, *g, arena);
}

/* Adds the two to a sorted list. True when they were not there. */
bool iron_borrow_summary_tensor_move(Iron_BorrowSummary *s, const Iron_BorrowMove *m, Iron_Arena *arena) {
    if (!s) return false;
    int at = 0;
    for (; at < s->tensor_move_count; at++) {
        const Iron_BorrowMove *have = &s->tensor_moves[at];
        int c = strcmp(have->from, m->from);
        if (!c) c = strcmp(have->to, m->to);
        if (!c) c = (int)!have->from_decl - (int)!m->from_decl;
        if (!c) c = (int)!have->to_decl - (int)!m->to_decl;
        if (!c) return false;
        if (c > 0) break;
    }
    Iron_BorrowMove *grown = BORROW_ARRAY(arena, Iron_BorrowMove, (size_t)s->tensor_move_count + 1);
    for (int i = 0; i < at; i++) grown[i] = s->tensor_moves[i];
    grown[at] = *m;
    for (int i = at; i < s->tensor_move_count; i++) grown[i + 1] = s->tensor_moves[i];
    s->tensor_moves = grown;
    s->tensor_move_count++;
    return true;
}

bool iron_borrow_summary_set_unfollowed(Iron_BorrowSummary *s, const Iron_Node *caller,
                                        bool field, Iron_Arena *arena) {
    if (!s || (s->unfollowed_call && (!field || s->unfollowed_field))) return false;
    DeclShape shape;
    char label[256] = "?";
    if (caller && decl_shape(caller, &shape) && shape.name) decl_label(&shape, label, sizeof(label));
    const char *in = summary_string(arena, label, strlen(label));
    if (!s->unfollowed_call) s->unfollowed_call = in;
    if (field) s->unfollowed_field = in;
    return true;
}

bool iron_borrow_summary_join_globals(Iron_BorrowSummary *dst, const Iron_BorrowSummary *src,
                                      Iron_Arena *arena) {
    if (!dst || !src || dst == src) return false;
    bool changed = false;
    for (int i = 0; i < src->read_global_count; i++)
        changed |= add_global(&dst->read_globals, &dst->read_global_count, src->read_globals[i],
                              arena);
    for (int i = 0; i < src->written_global_count; i++)
        changed |= add_global(&dst->written_globals, &dst->written_global_count,
                              src->written_globals[i], arena);
    for (int i = 0; i < src->changed_global_count; i++) {
        Iron_BorrowGlobal g = src->changed_globals[i];
        /* Which place it is may be up to a parameter of `src`: what `dst`
         * gives for it is looked at there (borrow_handles.c). */
        static const Iron_BorrowFixed one = { .what = IRON_BORROW_FIXED_STORAGE };
        bool fixed = iron_borrow_global_is_one_place(&g);
        g.fixed.items = fixed ? &one : NULL;
        g.fixed.count = fixed;
        changed |= add_global(&dst->changed_globals, &dst->changed_global_count, g, arena);
    }
    return changed;
}

bool iron_borrow_summary_hand_field(Iron_BorrowParamSummary *p, const char *field) {
    return iron_borrow_summary_join_field(&p->hands_field, field);
}

static bool set_fact(bool *flag, Iron_Span *cause, Iron_Span from) {
    if (*flag) return false;
    *flag = true;
    *cause = from;
    return true;
}

bool iron_borrow_summary_join(Iron_BorrowSummary *dst, const Iron_BorrowSummary *src,
                              Iron_Arena *arena) {
    if (!dst || !src) return false;
    bool changed = false;
    int n = dst->param_count < src->param_count ? dst->param_count : src->param_count;
    for (int i = 0; i < n; i++) {
        Iron_BorrowParamSummary *d = &dst->params[i];
        const Iron_BorrowParamSummary *p = &src->params[i];
        if (p->to_result)
            changed |= set_fact(&d->to_result, &d->cause[IRON_BORROW_FACT_TO_RESULT],
                                p->cause[IRON_BORROW_FACT_TO_RESULT]);
        if (p->task.line && !d->task.line) { d->task = p->task; changed = true; }
        if (p->escapes)
            changed |= set_fact(&d->escapes, &d->cause[IRON_BORROW_FACT_ESCAPES],
                                p->cause[IRON_BORROW_FACT_ESCAPES]);
        if (p->restructures)
            changed |= set_fact(&d->restructures, &d->cause[IRON_BORROW_FACT_RESTRUCTURES],
                                p->cause[IRON_BORROW_FACT_RESTRUCTURES]);
        if (p->resets)
            changed |= set_fact(&d->resets, &d->cause[IRON_BORROW_FACT_RESETS],
                                p->cause[IRON_BORROW_FACT_RESETS]);
        if (p->stale)
            changed |= set_fact(&d->stale, &d->cause[IRON_BORROW_FACT_STALE],
                                p->cause[IRON_BORROW_FACT_STALE]);
        uint8_t direct = p->direct;
        if (direct & ~d->direct) { d->direct |= direct; changed = true; }
        if (p->calls && !d->calls) { d->calls = true; changed = true; }
        if (p->writes && !d->writes) { d->writes = true; changed = true; }
        if (p->changes && !d->changes) { d->changes = true; changed = true; }
        if (p->shared_writes & ~d->shared_writes) { d->shared_writes |= p->shared_writes; changed = true; }
        if (p->moves && !d->moves) d->moves = changed = true;
        if (p->behind & ~d->behind) { d->behind |= p->behind; changed = true; }
        for (int r = 0; r < ROUTES; r++) {
            const uint64_t more = *param_route((Iron_BorrowParamSummary *)p, r);
            uint64_t *have = param_route(d, r);
            if (more & ~*have) { *have |= more; changed = true; }
        }
        if (p->hands & ~d->hands) { d->hands |= p->hands; changed = true; }
        if (p->hands_field) changed |= iron_borrow_summary_hand_field(d, p->hands_field);
        if (p->runs_field) changed |= iron_borrow_summary_join_field(&d->runs_field, p->runs_field);
        changed |= add_fixed_set(&d->fixed, &p->fixed, arena);
        /* consumes requires a definite callee. */
        if (p->lent && !d->lent) { d->lent = true; changed = true; }
        if (p->then_uses & ~d->then_uses) { d->then_uses |= p->then_uses; changed = true; }
        if (p->to_param & ~d->to_param) {
            if (!d->to_param)
                d->cause[IRON_BORROW_FACT_TO_PARAM] = p->cause[IRON_BORROW_FACT_TO_PARAM];
            d->to_param |= p->to_param;
            changed = true;
        }
    }
    for (int i = 0; i < src->into_count; i++)
        if (src->into[i].to < dst->param_count && src->into[i].slot < dst->param_count)
            changed |= iron_borrow_summary_add_into(dst, &src->into[i], arena);
    for (int i = 0; i < src->task_fact_count; i++) {
        const Iron_TaskFact *f = &src->task_facts[i];
        changed |= iron_borrow_add_task_fact(dst, f->kind, f->name, f->alone, f->at, arena);
    }
    for (int i = 0; i < src->shared_type_count; i++)
        changed |= add_shared_type(dst, src->shared_types[i], arena);
    changed |= iron_borrow_summary_join_globals(dst, src, arena);
    for (int i = 0; i < src->handed_global_count; i++)
        changed |= iron_borrow_summary_hand_global(dst, &src->handed_globals[i], arena);
    for (int i = 0; i < src->tensor_global_count; i++)
        changed |= iron_borrow_summary_tensor_global(dst, &src->tensor_globals[i], arena);
    for (int i = 0; i < src->tensor_move_count; i++)
        changed |= iron_borrow_summary_tensor_move(dst, &src->tensor_moves[i], arena);
    if (src->result_tensors & ~dst->result_tensors) { dst->result_tensors |= src->result_tensors; changed = true; }
    if (src->reads_globals && !dst->reads_globals) { dst->reads_globals = true; changed = true; }
    if (src->writes_globals && !dst->writes_globals) { dst->writes_globals = true; changed = true; }
    if (src->detaches && !dst->detaches) { dst->detaches = true; changed = true; }
    if (src->block_touches > dst->block_touches) { dst->block_touches = src->block_touches; changed = true; }
    if (src->touches_guarded && !dst->touches_guarded) { dst->touches_guarded = true; changed = true; }
    if (src->handle_lock && !dst->handle_lock) { dst->handle_lock = true; changed = true; }
    if (src->takes_held && !dst->takes_held) dst->takes_held = changed = true;
    if (src->runs_unknown && !dst->runs_unknown) { dst->runs_unknown = true; changed = true; }
    if (src->calls_foreign && !dst->calls_foreign) { dst->calls_foreign = true; changed = true; }
    if (src->main_thread && !dst->main_thread) { dst->main_thread = src->main_thread; changed = true; }
    if (src->runs_any && !dst->runs_any) dst->runs_any = changed = true;
    if (src->unfollowed_call && !dst->unfollowed_call) {
        dst->unfollowed_call = src->unfollowed_call;
        changed = true;
    }
    if (src->unfollowed_field && !dst->unfollowed_field) {
        dst->unfollowed_field = src->unfollowed_field;
        changed = true;
    }
    return changed;
}

/* ── Text ────────────────────────────────────────────────────────────────── */

typedef struct {
    char  *buf;
    size_t len, cap;
    Iron_Arena *arena;
    /* Listing (iron_borrow_summary_items): each item is kept on its own,
     * with `span`, where the fact it states comes from. */
    bool         listing;
    Iron_Span    span;
    const char **items;
    Iron_Span   *spans;
    int          count, items_cap;
} Text;

static void text_list(Text *t, const char *item, size_t n) {
    if (t->count == t->items_cap) {
        int cap = t->items_cap ? t->items_cap * 2 : 8;
        const char **items = BORROW_ARRAY(t->arena, const char *, (size_t)cap);
        Iron_Span *spans = BORROW_ARRAY(t->arena, Iron_Span, (size_t)cap);
        if (t->count) {
            memcpy(items, t->items, sizeof(*items) * (size_t)t->count);
            memcpy(spans, t->spans, sizeof(*spans) * (size_t)t->count);
        }
        t->items = items;
        t->spans = spans;
        t->items_cap = cap;
    }
    t->items[t->count] = summary_string(t->arena, item, n);
    t->spans[t->count] = t->span;
    t->count++;
}

static void text_put(Text *t, const char *item, size_t n) {
    if (t->listing) {
        text_list(t, item, n);
        return;
    }
    size_t need = t->len + (t->len ? 2 : 0) + n + 1;
    if (need > t->cap) {
        size_t cap = t->cap && t->cap <= SIZE_MAX / 2 ? t->cap * 2 : 128;
        if (cap < need) cap = need;
        char *grown = BORROW_ARRAY(t->arena, char, cap);
        if (t->len) memcpy(grown, t->buf, t->len);
        t->buf = grown;
        t->cap = cap;
    }
    if (t->len) { memcpy(t->buf + t->len, ", ", 2); t->len += 2; }
    memcpy(t->buf + t->len, item, n);
    t->len += n;
    t->buf[t->len] = '\0';
}

static void text_add(Text *t, const char *fmt, ...) {
    char item[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(item, sizeof(item), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(item)) n = (int)sizeof(item) - 1;
    text_put(t, item, (size_t)n);
}

/* `globals(r: a b)`: names are separated by spaces, since a comma ends an
 * item. */
static void text_globals(Text *t, const char *mode, const Iron_BorrowGlobal *set, int count) {
    if (count <= 0) return;
    size_t need = 16;
    for (int i = 0; i < count; i++) need += strlen(set[i].name) + 1;
    char *item = BORROW_ARRAY(t->arena, char, need);
    size_t at = (size_t)snprintf(item, need, "globals(%s:", mode);
    for (int i = 0; i < count; i++) {
        /* A program's global and a library's of the same name: once. */
        if (i > 0 && strcmp(set[i - 1].name, set[i].name) == 0) continue;
        at += (size_t)snprintf(item + at, need - at, " %s", set[i].name);
    }
    at += (size_t)snprintf(item + at, need - at, ")");
    text_put(t, item, at);
}

/* The globals the function hands out: `o` for one whose handle is the
 * result, `h` for one that is reached from the result or left under a
 * parameter. */
static void text_handed(Text *t, const Iron_BorrowSummary *s) {
    if (s->handed_global_count <= 0) return;
    Iron_BorrowGlobal *set = BORROW_ARRAY(t->arena, Iron_BorrowGlobal, (size_t)s->handed_global_count);
    for (int out = 0; out < 2; out++) {
        int n = 0;
        for (int i = 0; i < s->handed_global_count; i++) {
            uint64_t hands = s->handed_globals[i].hands;
            if (out == 0 ? (hands & IRON_BORROW_HANDS_RESULT) : (hands & ~IRON_BORROW_HANDS_RESULT))
                set[n++] = s->handed_globals[i];
        }
        text_globals(t, out == 0 ? "o" : "h", set, n);
    }
}

/* `tensors(g: locked-writes hands-locked>result beside>0)`: a slot by its
 * number, since a name could be one of the words. */
static void text_tensor_global(Text *t, const Iron_BorrowSummary *s, const Iron_BorrowGlobal *g) {
    size_t need = strlen(g->name) + 1024 + (size_t)GLOBAL_ROUTES * (size_t)(s->param_count + 1) * 32;
    char *item = BORROW_ARRAY(t->arena, char, need);
    size_t at = (size_t)snprintf(item, need, "tensors(%s:", g->name);
    for (int j = 0; BEHIND[j].word; j++)
        if (g->behind & BEHIND[j].bit) at += (size_t)snprintf(item + at, need - at, " %s", BEHIND[j].word);
    for (int r = 0; r < GLOBAL_ROUTES; r++) {
        const uint64_t to = *global_route((Iron_BorrowGlobal *)g, r);
        if (to & IRON_BORROW_HANDS_IN_RESULT) at += (size_t)snprintf(item + at, need - at, " %s>result", ROUTE[r]);
        for (int j = 0; to && j < s->param_count && j < IRON_BORROW_HANDS_SLOTS; j++)
            if ((to >> j) & 1u) at += (size_t)snprintf(item + at, need - at, " %s>%d", ROUTE[r], j);
    }
    at += (size_t)snprintf(item + at, need - at, ")");
    text_put(t, item, at);
}

/* `calls(f)`, or `calls(f: a b)` with the parameters the function may use
 * after `f` returned. */
static void text_calls(Text *t, const Iron_BorrowSummary *s, const Iron_BorrowParamSummary *p) {
    size_t need = strlen(p->name) + 16;
    for (int j = 0; j < s->param_count && j < IRON_BORROW_SUMMARY_MAX_SLOTS; j++)
        if ((p->then_uses >> j) & 1u) need += strlen(s->params[j].name) + 1;
    char *item = BORROW_ARRAY(t->arena, char, need);
    size_t at = (size_t)snprintf(item, need, "calls(%s", p->name);
    bool first = true;
    for (int j = 0; j < s->param_count && j < IRON_BORROW_SUMMARY_MAX_SLOTS; j++) {
        if (!((p->then_uses >> j) & 1u)) continue;
        at += (size_t)snprintf(item + at, need - at, "%s %s", first ? ":" : "", s->params[j].name);
        first = false;
    }
    at += (size_t)snprintf(item + at, need - at, ")");
    text_put(t, item, at);
}

/* Every item of the summary in the syntax of the hint, in a fixed order,
 * each with `t->span` set to where its fact comes from before it is added
 * (line 0 when that is not recorded). */
static void summary_walk(const Iron_BorrowSummary *s, Text *t) {
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    for (int i = 0; i < s->param_count; i++) {
        const Iron_BorrowParamSummary *p = &s->params[i];
        /* `&`: the parameter's own storage, where the plain form does not
         * already say so (a pointer is what its value carries). */
        #define AMP(fact) ((!p->pointer && ((p->direct >> (int)(fact)) & 1u)) ? "&" : "")
        t->span = p->cause[IRON_BORROW_FACT_TO_RESULT];
        if (p->to_result) text_add(t, "%s%s>result", AMP(IRON_BORROW_FACT_TO_RESULT), p->name);
        t->span = p->cause[IRON_BORROW_FACT_TO_PARAM];
        for (int j = 0; j < s->param_count && j < IRON_BORROW_SUMMARY_MAX_SLOTS; j++)
            if ((p->to_param >> j) & 1u)
                text_add(t, "%s%s>%s", AMP(IRON_BORROW_FACT_TO_PARAM), p->name, s->params[j].name);
        t->span = p->cause[IRON_BORROW_FACT_ESCAPES];
        if (p->escapes) text_add(t, "escapes(%s%s)", AMP(IRON_BORROW_FACT_ESCAPES), p->name);
        t->span = p->task;
        if (p->task.line) text_add(t, "task(%s)", p->name);
        #undef AMP
        t->span = p->cause[IRON_BORROW_FACT_RESTRUCTURES];
        if (p->restructures) text_add(t, "restructures(%s)", p->name);
        t->span = p->cause[IRON_BORROW_FACT_RESETS];
        if (p->resets) text_add(t, "resets(%s)", p->name);
        t->span = none;
        if (p->releases) text_add(t, "releases(%s)", p->name);
        if (p->consumes) text_add(t, "consumes(%s)", p->name);
        t->span = p->cause[IRON_BORROW_FACT_STALE];
        if (p->stale) text_add(t, "stale(%s)", p->name);
        t->span = none;
        if (p->calls) text_calls(t, s, p);
        for (int j = 0; j < IRON_BORROW_SUMMARY_MAX_SLOTS; j++)
            if ((p->short_args >> j) & 1u) text_add(t, "calls-local(%s %d)", p->name, j);
        if (p->writes) text_add(t, "writes(%s)", p->name);
        if (p->changes) text_add(t, "changes(%s)", p->name);
        if (p->shared_writes & IRON_BORROW_SHARED_OWN) text_add(t, "writes-shared(%s)", p->name);
        if (p->shared_writes & IRON_BORROW_SHARED_WITHIN) text_add(t, "writes-within(%s)", p->name);
        if (p->updates) text_add(t, "updates(%s)", p->name);
        for (int j = 0; BEHIND[j].word; j++)
            if (p->behind & BEHIND[j].bit) text_add(t, "%s(%s)", BEHIND[j].word, p->name);
        if (p->runs_field && *p->runs_field != '*') text_add(t, "runs-field(%s.%s)", p->name, p->runs_field);
        for (int r = 0; r < ROUTES; r++) {
            const uint64_t to = *param_route((Iron_BorrowParamSummary *)p, r);
            if (to & IRON_BORROW_HANDS_IN_RESULT) text_add(t, "%s(%s>result)", ROUTE[r], p->name);
            for (int j = 0; to && j < s->param_count; j++)
                if (to & hands_bit(j)) text_add(t, "%s(%s>%s)", ROUTE[r], p->name, s->params[j].name);
        }
        if (p->hands & IRON_BORROW_HANDS_RESULT) text_add(t, "hands(%s>result)", p->name);
        if (p->hands & IRON_BORROW_HANDS_OUT_OF) text_add(t, "hands(%s.part>result)", p->name);
        if (p->hands & IRON_BORROW_HANDS_IN_RESULT) text_add(t, "hands-part(%s>result)", p->name);
        for (int j = 0; j < s->param_count; j++)
            if ((p->hands >> (j < IRON_BORROW_HANDS_SLOTS ? j : IRON_BORROW_HANDS_SLOTS - 1)) & 1u)
                text_add(t, j == 0 && s->has_self && p->hands_field && *p->hands_field != '*'
                                ? "hands-part(%s>%s.%s)" : "hands-part(%s>%s)",
                         p->name, s->params[j].name, p->hands_field);
        if (p->lent) text_add(t, "result>%s", p->name);
        for (int j = 0; j < s->param_count && j < IRON_BORROW_SUMMARY_MAX_SLOTS; j++)
            if ((p->replaces >> j) & 1u)
                text_add(t, "replaces(%s>%s)", p->name, s->params[j].name);
    }
    for (int i = 0; i < s->task_fact_count; i++) {
        const Iron_TaskFact *f = &s->task_facts[i];
        /* (`alone` is not said: the plain fact beside it is the same line.) */
        if (i && f[-1].kind == f->kind && strcmp(f[-1].name, f->name) == 0) continue;
        t->span = f->at;
        static const char *const word[] = { "task", "task-field", "task-interface", "task-reads",
                                            "task-writes", "task-locked", "result-reads",
                                            "result-writes", "result-locked" };
        text_add(t, "%s(%s)", word[f->kind], f->name);
    }
    t->span = none;
    for (int i = 0; i < s->into_count; i++) {
        const Iron_BorrowInto *in = &s->into[i];
        char place[320];
        if (!iron_borrow_into_place(s, in, place, sizeof(place))) continue;
        text_add(t, "into(%s>%s%s%s)", place, in->to < 0 ? "result" : s->params[in->to].name,
                 in->field ? "." : "", in->field ? in->field : "");
    }
    for (int slot = 0; slot < s->param_count && slot < IRON_BORROW_SUMMARY_MAX_SLOTS; slot++) {
        if (!((s->own_fields_known >> slot) & 1)) continue;
        const char *of = s->params[slot].name;
        bool some = false;
        for (int i = 0; i < s->own_field_count; i++) {
            const Iron_BorrowOwnField *f = &s->own_fields[i];
            if (f->slot != slot) continue;
            some = true;
            if (f->reads) text_add(t, f->late ? "reads-late(%s.%s)" : "reads(%s.%s)", of, f->name);
            if (f->passes) text_add(t, "passes(%s.%s)", of, f->name);
            if (f->sets) text_add(t, "sets(%s.%s)", of, f->name);
            if (f->leaves_stale && f->stale_by) text_add(t, "leaves-stale(%s.%s>%s.%s)", of, f->stale_by, of, f->name);
            else if (f->leaves_stale) text_add(t, "leaves-stale(%s.%s)", of, f->name);
            if (f->shares) text_add(t, "shares(%s.%s)", of, f->name);
            if (f->takes) text_add(t, "takes(%s.%s)", of, f->name);
            if (f->outlives) text_add(t, "outlives(%s.%s)", of, f->name);
            if (f->stores) text_add(t, "stores(%s.%s)", of, f->name);
            if (f->returns) text_add(t, "returns(%s.%s)", of, f->name);
        }
        if ((s->own_changes >> slot) & 1) text_add(t, "revalues(%s)", of);
        else if (!some) text_add(t, "reads(%s)", of);
    }
    if (s->calls_field) text_add(t, "calls(self.%s)", s->calls_field);
    for (int i = 0; i < s->shared_type_count; i++)
        text_add(t, "restructures-shared(%s)", s->shared_types[i]);
    if (s->reads_globals || s->writes_globals)
        text_add(t, "globals(%s%s)", s->reads_globals ? "r" : "", s->writes_globals ? "w" : "");
    text_globals(t, "r", s->read_globals, s->read_global_count);
    text_globals(t, "w", s->written_globals, s->written_global_count);
    text_globals(t, "c", s->changed_globals, s->changed_global_count);
    text_handed(t, s);
    for (int i = 0; i < s->tensor_global_count; i++) text_tensor_global(t, s, &s->tensor_globals[i]);
    for (int i = 0; i < s->tensor_move_count; i++)
        text_add(t, "tensors-move(%s>%s)", s->tensor_moves[i].from, s->tensor_moves[i].to);
    for (int j = 0; OF_RESULT[j].word; j++)
        if (s->result_tensors & OF_RESULT[j].bit) text_add(t, "%s", OF_RESULT[j].word);
    if (s->touches_guarded) text_add(t, "globals(guarded)");
    if (s->detaches) text_add(t, "detaches");
    if (s->block_touches) text_add(t, "touches(%s)", s->block_touches == IRON_BORROW_BLOCK_WRITES ? "w" : "r");
    if (s->main_thread) text_add(t, "main-thread");
    if (s->unfollowed_call) text_add(t, "calls-unfollowed");
}

const char *iron_borrow_summary_text(const Iron_BorrowSummary *s, Iron_Arena *arena) {
    if (iron_borrow_summary_is_default(s)) return "none";
    Text t;
    memset(&t, 0, sizeof(t));
    t.arena = arena;
    summary_walk(s, &t);
    return t.buf ? t.buf : "none";
}

int iron_borrow_summary_items(const Iron_BorrowSummary *s, Iron_Arena *arena,
                              const char ***items, Iron_Span **spans) {
    *items = NULL;
    *spans = NULL;
    if (iron_borrow_summary_is_default(s)) return 0;
    Text t;
    memset(&t, 0, sizeof(t));
    t.arena = arena;
    t.listing = true;
    summary_walk(s, &t);
    *items = t.items;
    *spans = t.spans;
    return t.count;
}

/* ── Table ───────────────────────────────────────────────────────────────── */

typedef struct {
    const Iron_Node    *key;
    Iron_BorrowSummary *value;
} Entry;

typedef struct {
    const char      *type_name;
    const char      *method_name;
    const Iron_Node *decl;       /* a method, or a signature of an interface */
    bool             is_init;
    int              arg_count;  /* of an init: its parameters after the receiver */
} MethodEntry;

/* The contract of a public function (borrow_contract.h): what a call from
 * outside its package, or from another of its package's files when the
 * package asks for that, reads in place of the inferred summary. */
typedef struct {
    Iron_BorrowSummary *summary;
    int                 package;
    const char         *file;
    bool                files;
} ContractView;

typedef struct {
    const Iron_Node *key;
    ContractView     value;
} ViewEntry;

typedef struct { const Iron_Node *key; const Iron_Node *value; } CodeEntry;

struct Iron_BorrowSummaries {
    Entry       *entries;   /* keyed by declaration identity */
    MethodEntry *methods;   /* sorted by type name, then method name */
    int          method_count;
    ViewEntry   *views;     /* NULL unless a contract file is read */
    /* The function whose body is being read: whether a call reads a
     * contract depends on where it is made. NULL outside such a read. */
    const Iron_Node *caller;
    int              caller_package;
    const char      *caller_file;
    /* A global that holds functions -> what stands for them. */
    CodeEntry *codes;
    const Iron_Node **code_list;   /* stb_ds: the values, in program order */
};

static int cmp_methods(const void *a, const void *b) {
    const MethodEntry *x = (const MethodEntry *)a, *y = (const MethodEntry *)b;
    int c = strcmp(x->type_name, y->type_name);
    return c ? c : strcmp(x->method_name, y->method_name);
}

/* The first entry of `type_name.method_name`, or -1. */
static int find_method(const Iron_BorrowSummaries *table, const char *type_name,
                       const char *method_name) {
    if (!table || !type_name || !method_name) return -1;
    int lo = 0, hi = table->method_count;
    MethodEntry key = { type_name, method_name, NULL, false, 0 };
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (cmp_methods(&table->methods[mid], &key) < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= table->method_count || cmp_methods(&table->methods[lo], &key) != 0) return -1;
    return lo;
}

const Iron_Node *iron_borrow_method_decl(const Iron_BorrowSummaries *table, const char *type_name,
                                         const char *method_name) {
    int at = find_method(table, type_name, method_name);
    /* An init of that name is reached by construction, not by a call. */
    for (; at >= 0 && at < table->method_count; at++) {
        const MethodEntry *m = &table->methods[at];
        if (strcmp(m->type_name, type_name) != 0 || strcmp(m->method_name, method_name) != 0) break;
        if (!m->is_init || strcmp(method_name, "init") != 0) return m->decl;
    }
    return NULL;
}

const Iron_Node *iron_borrow_init_decl(const Iron_BorrowSummaries *table, const char *type_name,
                                       int arg_count) {
    int at = find_method(table, type_name, "init");
    for (; at >= 0 && at < table->method_count; at++) {
        const MethodEntry *m = &table->methods[at];
        if (strcmp(m->type_name, type_name) != 0 || strcmp(m->method_name, "init") != 0) break;
        if (m->is_init && m->arg_count == arg_count) return m->decl;
    }
    /* `Mutex(v)`, `Box(v)`: a type of the runtime is made by its `new`
     * stub, which declares what the value it returns keeps. */
    at = find_method(table, type_name, "new");
    for (; at >= 0 && at < table->method_count; at++) {
        const MethodEntry *m = &table->methods[at];
        if (strcmp(m->type_name, type_name) != 0 || strcmp(m->method_name, "new") != 0) break;
        if (!m->is_init && m->arg_count == arg_count && iron_borrow_decl_is_foreign(m->decl))
            return m->decl;
    }
    return NULL;
}

/* Refine a parameter-to-parameter summary when the entire body is a
 * direct store. There is then exactly one destination field for that flow. */
const char *iron_borrow_direct_store_field(const Iron_Node *decl) {
    const Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->body
                          : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->body
                                                               : NULL;
    if (!body || body->kind != IRON_NODE_BLOCK) return NULL;
    const Iron_Block *block = (const Iron_Block *)body;
    if (block->stmt_count != 1 || block->stmts[0]->kind != IRON_NODE_ASSIGN) return NULL;
    const Iron_AssignStmt *a = (const Iron_AssignStmt *)block->stmts[0];
    if (a->op != IRON_TOK_ASSIGN || !a->target || a->target->kind != IRON_NODE_FIELD_ACCESS || !a->value ||
        a->value->kind != IRON_NODE_IDENT) return NULL;
    const Iron_FieldAccess *fa = (const Iron_FieldAccess *)a->target;
    if (!fa->object || fa->object->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Symbol *dst = ((const Iron_Ident *)fa->object)->resolved_sym;
    const Iron_Symbol *src = ((const Iron_Ident *)a->value)->resolved_sym;
    if (!src || !src->decl_node || src->decl_node->kind != IRON_NODE_PARAM || !dst ||
        !dst->decl_node || (dst->decl_node->kind != IRON_NODE_PARAM && dst->decl_node != decl))
        return NULL;
    return fa->field;
}

/* Does a statement leave the function or run code later: a `return`, a
 * `defer`, a lambda or a task? */
static bool leaves_or_defers(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_RETURN || n->kind == IRON_NODE_DEFER ||
        n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
        (n->kind == IRON_NODE_UNARY && (int)((const Iron_UnaryExpr *)n)->op == IRON_TOK_TRY)) {
        *(bool *)v->ctx = true;
        return false;
    }
    return !*(bool *)v->ctx;
}

/* A function that ends by setting the value behind a borrowed write guard.
 * The lock belongs to its caller. Every way out of the body passes that
 * last statement (nothing before it returns or defers code), so the lock
 * holds exactly the value: preserve the replacement, so a subsequent call
 * can also repair an expired pointer before it is read. */
void iron_borrow_guard_setter(const Iron_Node *decl, Iron_BorrowSummary *s,
                              const Iron_BorrowSummaries *table) {
    if (decl->kind != IRON_NODE_FUNC_DECL || !s) return;
    const Iron_FuncDecl *fn = (const Iron_FuncDecl *)decl;
    const Iron_Block *body = (const Iron_Block *)fn->body;
    if (!body || body->kind != IRON_NODE_BLOCK || body->stmt_count < 1) return;
    bool exits = false;
    Iron_Visitor v = { .ctx = &exits, .visit_node = leaves_or_defers };
    for (int i = 0; i + 1 < body->stmt_count && !exits; i++) iron_ast_walk(body->stmts[i], &v);
    if (exits) return;
    const Iron_Node *call = body->stmts[body->stmt_count - 1];
    const Iron_Node *callee = iron_borrow_callee_of(table, call);
    const Iron_BorrowSummary *effect = iron_borrow_summary_of(table, callee);
    if (!effect || effect->param_count != 2) return;
    const Iron_Node *g, *p;
    if (call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        if (!effect->has_self || !effect->declared || callee->kind != IRON_NODE_METHOD_DECL ||
            mc->arg_count != 1 || !(effect->params[1].replaces & 1u)) return;
        const char *guard = ((const Iron_MethodDecl *)callee)->type_name;
        if (!guard || (strcmp(guard, "MutexGuard") && strcmp(guard, "RWWriteGuard"))) return;
        g = mc->object;
        p = mc->args[0];
    } else if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        if (effect->has_self || ce->arg_count != 2) return;
        int src = effect->params[0].replaces == 2 ? 0 : 1;
        if (!(effect->params[src].replaces & (1u << (1 - src)))) return;
        g = ce->args[1 - src];
        p = ce->args[src];
    } else return;
    if (!g || !p || g->kind != IRON_NODE_IDENT || p->kind != IRON_NODE_IDENT) return;
    const Iron_Symbol *receiver = ((const Iron_Ident *)g)->resolved_sym;
    const Iron_Symbol *value = ((const Iron_Ident *)p)->resolved_sym;
    if (!receiver || !value) return;
    int from = -1, to = -1;
    for (int i = 0; i < fn->param_count; i++) {
        if (fn->params[i] == receiver->decl_node) to = i;
        if (fn->params[i] == value->decl_node) from = i;
    }
    if (from < 0 || to < 0 || to >= IRON_BORROW_SUMMARY_MAX_SLOTS || !s->params[from].pointer)
        return;
    /* An earlier statement may give a `var` parameter another value. */
    if (((const Iron_Param *)fn->params[from])->is_var || ((const Iron_Param *)fn->params[to])->is_var)
        return;
    uint64_t dest = UINT64_C(1) << to;
    s->params[from].to_param |= dest;
    s->params[from].replaces |= dest;
    s->params[from].direct |= (uint8_t)(1u << IRON_BORROW_FACT_TO_PARAM);
}

bool iron_borrow_whole_program(const Iron_Program *program) {
    for (int i = 0; program && i < program->decl_count; i++) {
        const Iron_FuncDecl *f = (const Iron_FuncDecl *)program->decls[i];
        if (f && f->kind == IRON_NODE_FUNC_DECL && f->name && strcmp(f->name, "main") == 0)
            return true;
    }
    return false;
}

bool iron_borrow_callee_foreign(const Iron_BorrowSummary *s, const Iron_Node *decl) {
    if (s && s->all_in_view) return false;
    if (!decl || (decl->kind != IRON_NODE_FUNC_DECL && decl->kind != IRON_NODE_METHOD_DECL))
        return false;
    if (!iron_borrow_decl_is_foreign(decl)) return false;
    if (!iron_stdlib_origin_is_stub_file(decl->span.filename)) return true;
    /* The atomic operations of the standard library on a bare handle (an
     * `Int`): a compare-and-swap loop over one is a lock that no type
     * shows. `AtomicInt` and `AtomicBool` are built on them. */
    return decl->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)decl)->type_name &&
           strcmp(((const Iron_MethodDecl *)decl)->type_name, "AtomicNative") == 0;
}

/* The runtime target of a regular call or an explicit object initializer.
 * Positional construction and desugared outer nodes have no such target. */
const Iron_Node *iron_borrow_call_target(const Iron_BorrowSummaries *table, const Iron_Node *n) {
    const Iron_Node *callee = iron_borrow_callee_of(table, n);
    if (callee || !table || !n) return callee;
    if (n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)n;
        if (!ce->desugared && ce->type_name)
            return iron_borrow_init_decl(table, ce->type_name, ce->arg_count);
    } else if (n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        if (ce->desugared || ce->is_primitive_cast || !ce->callee ||
            ce->callee->kind != IRON_NODE_IDENT) return NULL;
        const Iron_Symbol *sym = ((const Iron_Ident *)ce->callee)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_TYPE && sym->name)
            return iron_borrow_init_decl(table, sym->name, ce->arg_count);
    }
    return NULL;
}

const Iron_Node *iron_borrow_function_value(const Iron_Node *e) {
    /* A `val` names a declaration before it: the chain ends. */
    for (int depth = 0; e && depth < 64; depth++) {
        if (e->kind == IRON_NODE_LAMBDA) return e;
        if (e->kind != IRON_NODE_IDENT) return NULL;
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d) return NULL;
        if (d->kind == IRON_NODE_FUNC_DECL) return sym->sym_kind == IRON_SYM_FUNCTION ? d : NULL;
        if (d->kind == IRON_NODE_PARAM) return d;
        if (d->kind != IRON_NODE_VAL_DECL) return NULL;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count > 0 || !vd->init) return NULL;
        const Iron_Type *t = ((const Iron_Ident *)e)->resolved_type;
        if (!t || t->kind != IRON_TYPE_FUNC) return NULL;
        e = vd->init;
    }
    return NULL;
}

/* ── Functions held by globals (#3673) ───────────────────────────────────── */

static bool holds_function(const Iron_Type *t, const void ***seen, int depth) {
    if (!t) return false;
    if (depth > 64) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC:     return true;
        case IRON_TYPE_NULLABLE: return holds_function(t->nullable.inner, seen, depth + 1);
        case IRON_TYPE_RC:       return holds_function(t->rc.inner, seen, depth + 1);
        case IRON_TYPE_WEAK_RC:  return holds_function(t->weak_rc.inner, seen, depth + 1);
        case IRON_TYPE_PTR:      return holds_function(t->ptr.pointee, seen, depth + 1);
        case IRON_TYPE_ARRAY:    return holds_function(t->array.elem, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_function(t->tuple.elem_types[i], seen, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    if (holds_function(t->enu.variant_payload_types[v][k], seen, depth + 1)) return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (holds_function(t->object.elem, seen, depth + 1) ||
                holds_function(t->object.elem2, seen, depth + 1)) return true;
            if (!od) return false;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return false;
            arrput(*seen, (const void *)od);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && f->kind == IRON_NODE_FIELD && holds_function(f->resolved_type, seen, depth + 1))
                    return true;
            }
            return false;
        }
        default: return false;
    }
}

bool iron_borrow_type_holds_function(const Iron_Type *t) {
    const void **seen = NULL;
    bool holds = holds_function(t, &seen, 0);
    arrfree(seen);
    return holds;
}

/* A global of a library has no initializer in the stub: the function named
 * after it carries the line of its code (borrow_stub.h, format 27). */
static void stub_global_code(Iron_BorrowSummaries *table, const Iron_Program *program,
                             const Iron_Node *d, const char *name) {
    static const size_t len = sizeof(IRON_STUB_GLOBAL_CODE) - 1;
    const char *file = d->span.filename;
    if (!name || !file || !iron_borrow_is_library_stub(file)) return;
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *f = program->decls[i];
        const char *fname = f && f->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)f)->name : NULL;
        if (!fname || strncmp(fname, IRON_STUB_GLOBAL_CODE, len) != 0 || strcmp(fname + len, name) != 0 ||
            !f->span.filename || strcmp(f->span.filename, file) != 0)
            continue;
        hmput(table->codes, d, f);
        arrput(table->code_list, f);
        return;
    }
}

static void add_global_code(Iron_BorrowSummaries *table, const Iron_Program *program,
                            const Iron_Node *d, Iron_Arena *arena) {
    if (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL)) return;
    bool is_val = d->kind == IRON_NODE_VAL_DECL;
    const Iron_ValDecl *vd = is_val ? (const Iron_ValDecl *)d : NULL;
    const Iron_VarDecl *rd = is_val ? NULL : (const Iron_VarDecl *)d;
    Iron_Node *init = is_val ? vd->init : rd->init;
    if (!init) {
        stub_global_code(table, program, d, is_val ? vd->name : rd->name);
        return;
    }
    bool holds = false;
    for (int i = 0; !holds && i < (is_val && vd->binding_count ? vd->binding_count : 1); i++)
        holds = iron_borrow_type_holds_function(iron_borrow_type_of_global(
            d, !is_val ? rd->name : vd->binding_count ? vd->binding_names[i] : vd->name));
    if (!holds) return;
    Iron_FuncDecl *fd = BORROW_ARRAY(arena, Iron_FuncDecl, 1);
    memset(fd, 0, sizeof(*fd));
    fd->span = d->span;
    fd->kind = IRON_NODE_FUNC_DECL;
    fd->name = !is_val ? rd->name : vd->binding_count ? vd->binding_names[0] : vd->name;
    if (!fd->name) fd->name = "_";
    if (is_val && !vd->binding_count && init->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *l = (const Iron_LambdaExpr *)init;
        fd->params = l->params;
        fd->param_count = l->param_count;
        fd->body = l->body;
        if (l->resolved_type && l->resolved_type->kind == IRON_TYPE_FUNC)
            fd->resolved_return_type = l->resolved_type->func.return_type;
    } else {
        /* `{ val name = <the initializer> }` */
        Iron_Block *b = BORROW_ARRAY(arena, Iron_Block, 1);
        memset(b, 0, sizeof(*b));
        b->span = d->span;
        b->kind = IRON_NODE_BLOCK;
        b->stmts = BORROW_ARRAY(arena, Iron_Node *, 1);
        b->stmt_count = 1;
        if (is_val) {
            Iron_ValDecl *copy = BORROW_ARRAY(arena, Iron_ValDecl, 1);
            *copy = *vd;
            copy->is_global = false;
            b->stmts[0] = (Iron_Node *)copy;
        } else {
            Iron_VarDecl *copy = BORROW_ARRAY(arena, Iron_VarDecl, 1);
            *copy = *rd;
            copy->is_global = false;
            b->stmts[0] = (Iron_Node *)copy;
        }
        fd->body = (Iron_Node *)b;
    }
    Iron_BorrowSummary *s = iron_borrow_summary_default((const Iron_Node *)fd, arena);
    if (!s) return;
    hmput(table->entries, (const Iron_Node *)fd, s);
    hmput(table->codes, d, (const Iron_Node *)fd);
    arrput(table->code_list, (const Iron_Node *)fd);
}

const Iron_Node *const *iron_borrow_global_codes(const Iron_BorrowSummaries *table, int *count) {
    *count = table ? (int)arrlen(table->code_list) : 0;
    return table ? table->code_list : NULL;
}

const Iron_Node *iron_borrow_code_of_global(const Iron_BorrowSummaries *table, const Iron_Node *global) {
    if (!table || !table->codes || !global) return NULL;
    ptrdiff_t at;
    CodeEntry *codes = table->codes;   /* read by several threads */
    (void)hmgeti_ts(codes, global, at);
    return at >= 0 ? codes[at].value : NULL;
}

/* The global `e` names, through local `val`s bound to one. */
static const Iron_Node *named_global(const Iron_Node *e) {
    for (int depth = 0; e && e->kind == IRON_NODE_IDENT && depth < 64; depth++) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d) return NULL;
        if (d->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)d)->is_global ? d : NULL;
        if (d->kind != IRON_NODE_VAL_DECL) return NULL;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global) return d;
        if (vd->binding_count) return NULL;
        e = vd->init;
    }
    return NULL;
}

const Iron_Node *iron_borrow_global_code(const Iron_BorrowSummaries *table, const Iron_Node *e) {
    return iron_borrow_code_of_global(table, named_global(e));
}

const Iron_Node *iron_borrow_global_callee(const Iron_BorrowSummaries *table, const Iron_Node *e) {
    for (int depth = 0; depth < 64; depth++) {
        const Iron_Node *g = named_global(e);
        const Iron_ValDecl *vd = g && g->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)g : NULL;
        if (!vd || vd->binding_count || !vd->init) return NULL;
        if (vd->init->kind == IRON_NODE_LAMBDA) return iron_borrow_code_of_global(table, g);
        const Iron_Node *f = iron_borrow_function_value(vd->init);
        if (f) return f->kind == IRON_NODE_FUNC_DECL ? f : NULL;
        e = vd->init;
    }
    return NULL;
}

const Iron_Node *iron_borrow_promised_function(const Iron_Node *e) {
    for (int depth = 0; e && depth < 64; depth++) {
        const Iron_Node *fn = iron_borrow_function_value(e);
        if (fn) return fn->kind == IRON_NODE_PARAM ? NULL : fn;
        /* Through the local `val`s to what the last one is bound to. */
        const Iron_Node *d = NULL;
        for (int i = 0; i < 64 && e && e->kind == IRON_NODE_IDENT; i++) {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            d = sym ? sym->decl_node : NULL;
            if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->is_global ||
                ((const Iron_ValDecl *)d)->binding_count > 0)
                break;
            e = ((const Iron_ValDecl *)d)->init;
        }
        if (!e || e->kind != IRON_NODE_IDENT || !d || d->kind != IRON_NODE_VAL_DECL) return NULL;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        const Iron_Type *t = ((const Iron_Ident *)e)->resolved_type;
        if (!vd->is_global || vd->binding_count > 0 || !vd->init || !t ||
            t->kind != IRON_TYPE_FUNC || t->func.is_threadsafe)
            return NULL;
        e = vd->init;
    }
    return NULL;
}

static const Iron_Type *value_type(const Iron_Node *e) {
    const Iron_Type *t = e ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t;
}

static bool is_param_of(const Iron_Node *owner, const Iron_Node *param) {
    Iron_Node **params = NULL;
    int count = 0;
    if (owner && owner->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)owner)->params;
        count = ((const Iron_FuncDecl *)owner)->param_count;
    } else if (owner && owner->kind == IRON_NODE_METHOD_DECL) {
        params = ((const Iron_MethodDecl *)owner)->params;
        count = ((const Iron_MethodDecl *)owner)->param_count;
    }
    for (int i = 0; i < count; i++)
        if (params[i] == param) return true;
    return false;
}

bool iron_borrow_unfollowed_value(const Iron_Node *e, const Iron_Node *owner) {
    const Iron_Type *t = value_type(e);
    if (!t || t->kind != IRON_TYPE_FUNC || t->func.is_threadsafe) return false;
    if (e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_Field *field = iron_thread_field((const Iron_FieldAccess *)e, NULL);
        if (field && field->is_threadsafe) return false;
    }
    if (e->kind == IRON_NODE_IDENT) {
        /* A name that is not a binding is a function of the program or a
         * built-in one, not a value held somewhere. */
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        if (!sym || (sym->sym_kind != IRON_SYM_VARIABLE && sym->sym_kind != IRON_SYM_PARAM &&
                     sym->sym_kind != IRON_SYM_FIELD))
            return false;
    }
    const Iron_Node *f = iron_borrow_function_value(e);
    if (!f) return true;
    return f->kind == IRON_NODE_PARAM && !is_param_of(owner, f);
}

/* The function-typed field `x.f(...)` calls when the type of `x` has no
 * method `f`: through an optional, a handle or a pointer too. */
static const Iron_Field *called_field(const Iron_BorrowSummaries *table,
                                      const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    for (int depth = 0; t && depth < 8; depth++) {
        if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        else break;
    }
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!od || !od->name || !mc->method || iron_borrow_method_decl(table, od->name, mc->method))
        return NULL;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *field = (const Iron_Field *)od->fields[i];
        if (field && field->kind == IRON_NODE_FIELD && field->name &&
            strcmp(field->name, mc->method) == 0)
            return field;
    }
    return NULL;
}

bool iron_borrow_value_call(const Iron_BorrowSummaries *table, const Iron_Node *call,
                            const Iron_Node **held) {
    if (held) *held = NULL;
    if (!call || iron_borrow_call_target(table, call)) return false;
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        if (ce->desugared || ce->is_primitive_cast || !ce->callee) return false;
        const Iron_Type *t = value_type(ce->callee);
        if (!t || t->kind != IRON_TYPE_FUNC) return false;
        if (ce->callee->kind == IRON_NODE_IDENT) {
            const Iron_Symbol *sym = ((const Iron_Ident *)ce->callee)->resolved_sym;
            if (!sym || (sym->sym_kind != IRON_SYM_VARIABLE && sym->sym_kind != IRON_SYM_PARAM &&
                         sym->sym_kind != IRON_SYM_FIELD))
                return false;
        }
        if (held) *held = iron_borrow_function_value(ce->callee);
        return true;
    }
    if (call->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_Field *field = called_field(table, (const Iron_MethodCallExpr *)call);
    const Iron_Type *t = field ? field->resolved_type : NULL;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_FUNC;
}

bool iron_borrow_call_runs_unknown(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                   const Iron_Node *owner) {
    const Iron_Node *held = NULL;
    if (!iron_borrow_value_call(table, call, &held)) return false;
    return !held || (held->kind == IRON_NODE_PARAM && !is_param_of(owner, held));
}

/* `fields`: only a value held in a field counts, a local that was given
 * one included; `body` is the function the call is in. */
static bool call_unfollowed(const Iron_BorrowSummaries *table, const Iron_Node *call,
                            const Iron_Node *owner, bool fields, const Iron_Node *body,
                            const Iron_Node **what);

bool iron_borrow_call_unfollowed(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                 const Iron_Node *owner, const Iron_Node **what) {
    return call_unfollowed(table, call, owner, false, NULL, what);
}

bool iron_borrow_call_unfollowed_field(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                       const Iron_Node *owner, const Iron_Node *body,
                                       const Iron_Node **what) {
    return call_unfollowed(table, call, owner, true, body, what);
}

/* An expression a function value may come from, `depth` steps from the one
 * that is asked about. */
typedef struct {
    const Iron_Node *e;
    int              depth;
} HeldStep;

typedef struct { const Iron_Node *key; } HeldVar;

typedef struct {
    HeldStep        *steps;    /* stb_ds, read from the front */
    HeldVar         *vars;     /* stb_ds set: the `var`s already followed */
    const Iron_Node **assigns; /* stb_ds: the assignments to a name in the body */
    bool             read;     /* `assigns` is filled */
} HeldWalk;

static void held_push(HeldWalk *w, const Iron_Node *e, int depth) {
    HeldStep step = { e, depth };
    if (e) arrput(w->steps, step);
}

static bool held_assign_visit(Iron_Visitor *v, Iron_Node *n) {
    HeldWalk *w = v->ctx;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        if (as->target && as->target->kind == IRON_NODE_IDENT &&
            ((const Iron_Ident *)as->target)->resolved_sym)
            arrput(w->assigns, n);
    }
    return true;
}

/* Everything the local `var` of `d` is given: its initializer and each
 * assignment in the body. Once for each `var`: a value copied out of one and
 * assigned back leads to it again (#4200). */
static void held_push_var(HeldWalk *w, const Iron_Node *d, const Iron_Node *body, int depth) {
    if (hmgeti(w->vars, d) >= 0) return;
    HeldVar var = { d };
    hmputs(w->vars, var);
    held_push(w, ((const Iron_VarDecl *)d)->init, depth);
    if (!w->read && body) {
        Iron_Visitor v = { w, held_assign_visit, NULL };
        iron_ast_walk((Iron_Node *)body, &v);
    }
    w->read = true;
    for (ptrdiff_t i = 0; i < arrlen(w->assigns); i++) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)w->assigns[i];
        if (((const Iron_Ident *)as->target)->resolved_sym->decl_node == d)
            held_push(w, as->value, depth);
    }
}

/* One step back from `e`, at `depth`. True when `e` is read from a field. */
static bool held_step(HeldWalk *w, const Iron_Node *e, const Iron_Node *body, int depth) {
    switch ((int)e->kind) {
        case IRON_NODE_FIELD_ACCESS:
            /* A part of a tuple is no field: what the tuple is read from. */
            if (iron_thread_field((const Iron_FieldAccess *)e, NULL)) return true;
            held_push(w, ((const Iron_FieldAccess *)e)->object, depth + 1);
            return false;
        case IRON_NODE_INDEX:
            held_push(w, ((const Iron_IndexExpr *)e)->object, depth + 1);
            return false;
        case IRON_NODE_METHOD_CALL: {
            /* An element a collection gives (`h.cbs.get(0)`). */
            const Iron_Node *in = ((const Iron_MethodCallExpr *)e)->object;
            const Iron_Type *t = value_type(in);
            if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
            if (t && (t->kind == IRON_TYPE_ARRAY ||
                      (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
                       strcmp(t->object.decl->name, "Map") == 0)))
                held_push(w, in, depth + 1);
            return false;
        }
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (!d) return false;
            if (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) {
                held_push(w, ((const Iron_ValDecl *)d)->init, depth + 1);
            } else if (d->kind == IRON_NODE_FOR) {
                const Iron_ForStmt *fs = (const Iron_ForStmt *)d;
                const Iron_Node *from = fs->iterable;
                /* A parallel loop over a list goes over its indices, and
                 * the body starts with `val x = xs[i]` (typecheck.c). */
                const Iron_Block *b = fs->is_parallel && fs->body && fs->body->kind == IRON_NODE_BLOCK
                                          ? (const Iron_Block *)fs->body : NULL;
                const Iron_Node *first = b && b->stmt_count > 0 ? b->stmts[0] : NULL;
                if (first && first->kind == IRON_NODE_VAL_DECL) {
                    const Iron_ValDecl *vd = (const Iron_ValDecl *)first;
                    if (vd->name && sym->name && strcmp(vd->name, sym->name) == 0) from = vd->init;
                }
                held_push(w, from, depth + 1);
            } else if (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global) {
                held_push_var(w, d, body, depth + 1);
            }
            return false;
        }
        default:
            return false;
    }
}

/* May the function value `e` have been read from a field, in at most 16
 * steps? The steps are taken in the order of their depth, so a `var` is
 * first reached on the shortest way to it. */
static bool held_in_field(const Iron_Node *e, const Iron_Node *body) {
    HeldWalk w = { 0 };
    bool found = false;
    held_push(&w, e, 0);
    for (ptrdiff_t i = 0; i < arrlen(w.steps) && w.steps[i].depth < 16 && !found; i++)
        found = held_step(&w, w.steps[i].e, body, w.steps[i].depth);
    arrfree(w.steps);
    hmfree(w.vars);
    arrfree(w.assigns);
    return found;
}

static bool call_unfollowed(const Iron_BorrowSummaries *table, const Iron_Node *call,
                            const Iron_Node *owner, bool fields, const Iron_Node *body,
                            const Iron_Node **what) {
    if (!call) return false;
    Iron_Node **args = NULL;
    int argc = 0;
    const Iron_Node *target = iron_borrow_call_target(table, call);
    bool by_value = false;
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        if (ce->desugared || ce->is_primitive_cast || !ce->callee) return false;
        args = ce->args;
        argc = ce->arg_count;
        const Iron_Type *t = value_type(ce->callee);
        if (!target && t && t->kind == IRON_TYPE_FUNC) {
            const Iron_Node *f = iron_borrow_function_value(ce->callee);
            if (f && f->kind == IRON_NODE_FUNC_DECL) {
                target = f;
            } else {
                if (iron_borrow_unfollowed_value(ce->callee, owner) &&
                    (!fields || held_in_field(ce->callee, body))) {
                    if (what) *what = ce->callee;
                    return true;
                }
                /* A lambda runs what its body shows; a parameter and a
                 * value that carries a promise may run what they are
                 * given. */
                by_value = !f || f->kind != IRON_NODE_LAMBDA;
            }
        }
    } else if (call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        args = mc->args;
        argc = mc->arg_count;
        const Iron_Field *field = target ? NULL : called_field(table, mc);
        const Iron_Type *t = field ? field->resolved_type : NULL;
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (t && t->kind == IRON_TYPE_FUNC) {
            if (!t->func.is_threadsafe && !field->is_threadsafe) {
                if (what) *what = call;
                return true;
            }
            by_value = true;
        }
    } else if (call->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)call)->args;
        argc = ((const Iron_ConstructExpr *)call)->arg_count;
    } else {
        return false;
    }
    if (by_value) {
        for (int i = 0; i < argc; i++) {
            const Iron_Type *t = value_type(args[i]);
            if (!t || t->kind != IRON_TYPE_FUNC || t->func.is_threadsafe) continue;
            const Iron_Node *f = iron_borrow_function_value(args[i]);
            if (f && f->kind != IRON_NODE_PARAM) continue;
            if (!f && !iron_borrow_unfollowed_value(args[i], NULL)) continue;
            if (fields && !held_in_field(args[i], body)) continue;
            if (args[i]->kind == IRON_NODE_FIELD_ACCESS) {
                const Iron_Field *field = iron_thread_field((const Iron_FieldAccess *)args[i], NULL);
                if (field && field->is_threadsafe) continue;
            }
            if (what) *what = args[i];
            return true;
        }
        return false;
    }
    const Iron_BorrowSummary *s = target ? iron_borrow_summary_of(table, target) : NULL;
    if (!s) return false;
    int recv = target->kind == IRON_NODE_METHOD_DECL
                   ? iron_method_recv_count((const Iron_MethodDecl *)target) : 0;
    /* A function with no body (a runtime stub, a stub of a library, a
     * signature of an interface) may call any function it is given: its
     * summary says `calls` only for what a rule on call order needs. */
    bool bodyless = target->kind == IRON_NODE_METHOD_DECL
                        ? !((const Iron_MethodDecl *)target)->body
                        : target->kind == IRON_NODE_FUNC_DECL && !((const Iron_FuncDecl *)target)->body;
    for (int i = 0; i < argc; i++) {
        int slot = iron_borrow_summary_slot(s, target, recv + i);
        if (slot < 0 || (!bodyless && !iron_borrow_summary_param(s, slot)->calls)) continue;
        if (!iron_borrow_unfollowed_value(args[i], owner)) continue;
        if (fields && !held_in_field(args[i], body)) continue;
        if (what) *what = args[i];
        return true;
    }
    return false;
}

bool iron_borrow_call_runs_any(const Iron_BorrowSummaries *table, const Iron_Node *call,
                               const Iron_Node *owner) {
    const Iron_Node *what = NULL;
    if (!iron_borrow_call_unfollowed(table, call, owner, &what)) return false;
    if (!what || what == call || !iron_borrow_global_callee(table, what)) return true;
    /* The function a global is bound to: one of the others the call is given
     * may still be one nothing shows. */
    Iron_Node **args = NULL;
    int argc = 0;
    if (call->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)call)->args;
        argc = ((const Iron_CallExpr *)call)->arg_count;
    } else if (call->kind == IRON_NODE_METHOD_CALL) {
        args = ((const Iron_MethodCallExpr *)call)->args;
        argc = ((const Iron_MethodCallExpr *)call)->arg_count;
    } else if (call->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)call)->args;
        argc = ((const Iron_ConstructExpr *)call)->arg_count;
    }
    for (int i = 0; i < argc; i++)
        if (args[i] != what && iron_borrow_unfollowed_value(args[i], owner) &&
            !iron_borrow_global_callee(table, args[i]))
            return true;
    return false;
}

const Iron_Node *iron_borrow_bound_lambda(const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Node *f = iron_borrow_function_value(e);
    return f && f->kind == IRON_NODE_LAMBDA ? f : NULL;
}

static bool view_source_type(const Iron_Type *t) {
    return t && (t->kind == IRON_TYPE_VIEW || t->kind == IRON_TYPE_STRING ||
                 t->kind == IRON_TYPE_ARRAY);
}

int iron_borrow_view_result_sources(const Iron_Node *call, const Iron_Node *method, int *at, int max) {
    Iron_Node **args = NULL, **params = NULL;
    Iron_Type **types = NULL;
    int count = 0, known = 0, first = 0;
    if (!call) return 0;
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        args = ce->args;
        count = ce->arg_count;
        const Iron_Type *ft = ce->callee ? ((const Iron_ExprNode *)ce->callee)->resolved_type : NULL;
        if (ft && ft->kind == IRON_TYPE_FUNC && ft->func.param_count == count) {
            types = ft->func.param_types;
            known = count;
        }
    } else if (call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        args = mc->args;
        count = mc->arg_count;
        if (method && method->kind == IRON_NODE_METHOD_DECL) {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)method;
            first = md->param_count - count;
            if (first >= 0) { params = md->params; known = count; }
        } else if (method && method->kind == IRON_NODE_FUNC_DECL) {
            /* The signature of an interface method. */
            const Iron_FuncDecl *fd = (const Iron_FuncDecl *)method;
            first = fd->param_count - count;
            if (first >= 0) { params = fd->params; known = count; }
        } else if (!method && mc->object && mc->method) {
            /* A function kept in a field of the receiver, called as a
             * method is: its type says what its parameters are. */
            const Iron_Type *t = ((const Iron_ExprNode *)mc->object)->resolved_type;
            for (int depth = 0; t && depth < 8; depth++) {
                if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
                else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
                else if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
                else break;
            }
            const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
            for (int i = 0; od && i < od->field_count; i++) {
                const Iron_Field *field = (const Iron_Field *)od->fields[i];
                if (!field || field->kind != IRON_NODE_FIELD || !field->name ||
                    strcmp(field->name, mc->method) != 0)
                    continue;
                const Iron_Type *ft = field->resolved_type ? field->resolved_type
                                                           : field->field_type_cached;
                while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
                if (ft && ft->kind == IRON_TYPE_FUNC && ft->func.param_count == count) {
                    types = ft->func.param_types;
                    known = count;
                }
                break;
            }
        }
    } else {
        return 0;
    }
    int n = 0;
    for (int i = 0; i < count; i++) {
        const Iron_Type *t = args[i] ? ((const Iron_ExprNode *)args[i])->resolved_type : NULL;
        if (!view_source_type(t)) continue;
        const Iron_Type *pt = NULL;
        if (i < known && types) pt = types[i];
        if (i < known && params && params[first + i] && params[first + i]->kind == IRON_NODE_PARAM)
            pt = ((const Iron_Param *)params[first + i])->resolved_type;
        if (pt && pt->kind != IRON_TYPE_GENERIC_PARAM && !view_source_type(pt)) continue;
        if (n < max) at[n] = i;
        n++;
    }
    return n;
}

/* Can a value of type `t`, or something stored under it, be what a view
 * of elements `elem` is a view of? A type that is not known, a handle, a
 * map, a function value, a pointer and an object that cannot be copied
 * (its numbers may be a buffer, #2344) are taken to. */
static bool holds_view_source(const Iron_Type *t, const Iron_Type *elem, int depth) {
    if (!t || !elem || depth > 12 || elem->kind == IRON_TYPE_GENERIC_PARAM) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_BOOL: case IRON_TYPE_VOID: case IRON_TYPE_NULL: case IRON_TYPE_SIMD:
        case IRON_TYPE_ERROR:
            return false;
        case IRON_TYPE_STRING:
            return elem->kind == IRON_TYPE_UINT8;
        case IRON_TYPE_NULLABLE:
            return holds_view_source(t->nullable.inner, elem, depth + 1);
        case IRON_TYPE_VIEW:
            return iron_type_equals(t->view.elem, elem) ||
                   holds_view_source(t->view.elem, elem, depth + 1);
        case IRON_TYPE_ARRAY:
            return iron_type_equals(t->array.elem, elem) ||
                   holds_view_source(t->array.elem, elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_view_source(t->tuple.elem_types[i], elem, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            if (!ed) return true;
            if (!ed->has_payloads) return false;
            if (!t->enu.variant_payload_types || iron_type_enum_has_boxed_payload(t)) return true;
            for (int i = 0; i < ed->variant_count; i++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
                const Iron_Type **pts = (const Iron_Type **)t->enu.variant_payload_types[i];
                if (ev && ev->payload_count > 0 && !pts) return true;
                for (int k = 0; ev && k < ev->payload_count; k++)
                    if (holds_view_source(pts[k], elem, depth + 1)) return true;
            }
            return false;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || t->object.elem || t->object.elem2 || od->is_nocopy ||
                od->generic_param_count > 0)
                return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached)
                                        : NULL;
                if (!f || f->kind != IRON_NODE_FIELD || holds_view_source(ft, elem, depth + 1))
                    return true;
            }
            return false;
        }
        default:
            return !iron_type_is_numeric(t);
    }
}

bool iron_borrow_view_source_in(const Iron_Type *given, const Iron_Type *view) {
    if (!given || !view || view->kind != IRON_TYPE_VIEW) return true;
    return holds_view_source(given, view->view.elem, 0);
}

bool iron_borrow_part_yields(const Iron_Type *given, const Iron_Type *view) {
    if (!given || !view || view->kind != IRON_TYPE_VIEW) return true;
    if (given->kind == IRON_TYPE_STRING) return false;
    if (given->kind == IRON_TYPE_VIEW) return holds_view_source(given->view.elem, view->view.elem, 0);
    if (given->kind == IRON_TYPE_ARRAY) return holds_view_source(given->array.elem, view->view.elem, 0);
    return true;
}

const Iron_Node *iron_borrow_interface_signature(const Iron_Type *t, const char *method) {
    if (!t || t->kind != IRON_TYPE_INTERFACE || !t->interface.decl || !method) return NULL;
    const Iron_InterfaceDecl *id = t->interface.decl;
    for (int i = 0; i < id->method_count; i++) {
        const Iron_Node *sig = id->method_sigs[i];
        if (!sig) continue;
        const char *name = sig->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)sig)->name
                         : sig->kind == IRON_NODE_METHOD_DECL
                               ? ((const Iron_MethodDecl *)sig)->method_name : NULL;
        if (name && strcmp(name, method) == 0) return sig;
    }
    return NULL;
}

const Iron_Node *iron_borrow_called_lambda(const Iron_Node *callee) {
    if (callee && callee->kind == IRON_NODE_LAMBDA) return callee;
    return iron_borrow_bound_lambda(callee);
}

const Iron_Node *iron_borrow_bound_callee(const Iron_Node *call) {
    if (!call || call->kind != IRON_NODE_CALL) return NULL;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
    if (ce->desugared || ce->is_primitive_cast || !ce->callee || ce->callee->kind != IRON_NODE_IDENT)
        return NULL;
    const Iron_Symbol *sym = ((const Iron_Ident *)ce->callee)->resolved_sym;
    if (!sym || !sym->decl_node || sym->decl_node->kind != IRON_NODE_VAL_DECL) return NULL;
    const Iron_Node *f = iron_borrow_function_value(ce->callee);
    if (!f || f->kind != IRON_NODE_FUNC_DECL) return NULL;
    const Iron_FuncDecl *fd = (const Iron_FuncDecl *)f;
    return fd->param_count == ce->arg_count ? f : NULL;
}

const Iron_Node *iron_borrow_callee_of(const Iron_BorrowSummaries *table, const Iron_Node *call) {
    if (!table || !call) return NULL;
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        if (ce->desugared || ce->is_primitive_cast) return NULL;
        const Iron_Node *target = ce->callee;
        /* An unspecialized generic template still spells f[T](...). */
        if (target && target->kind == IRON_NODE_INDEX) target = ((const Iron_IndexExpr *)target)->object;
        if (!target || target->kind != IRON_NODE_IDENT) return NULL;
        const Iron_Symbol *sym = ((const Iron_Ident *)target)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        return (d && d->kind == IRON_NODE_FUNC_DECL && sym->sym_kind == IRON_SYM_FUNCTION) ? d : NULL;
    }
    if (call->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_Node *block = iron_borrow_run_block(call);
    if (block) return block;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    if (!mc->object || !mc->method || mc->intrinsic || mc->is_memberwise ||
        mc->is_builtin_copy || mc->is_builtin_to_string ||
        (mc->moves_binding || mc->take_rejected || mc->moves_place))
        return NULL;
    /* `T.make(...)`: a static method, named through its type. */
    if (mc->object->kind == IRON_NODE_IDENT) {
        const Iron_Ident *id = (const Iron_Ident *)mc->object;
        if (id->resolved_sym && id->resolved_sym->sym_kind == IRON_SYM_TYPE)
            return iron_borrow_method_decl(table, id->name, mc->method);
    }
    const Iron_Type *t = ((const Iron_ExprNode *)mc->object)->resolved_type;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return NULL;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name)
        return iron_borrow_method_decl(table, t->object.decl->name, mc->method);
    /* Primitive extensions use the same method table as object methods. */
    if (iron_type_make_primitive(t->kind))
        return iron_borrow_method_decl(table, iron_type_to_string(t, NULL), mc->method);
    if (t->kind == IRON_TYPE_INTERFACE && t->interface.decl && t->interface.decl->name)
        return iron_borrow_method_decl(table, t->interface.decl->name, mc->method);
    /* The list methods the library declares (`func [T].map`); the built-in
     * ones have no declaration and are the rules' own. */
    if (t->kind == IRON_TYPE_ARRAY)
        return iron_borrow_method_decl(table, "__Array", mc->method);
    return NULL;
}

static void free_summary_index(void *ctx) {
    Iron_BorrowSummaries *table = ctx;
    hmfree(table->entries);
    hmfree(table->views);
    hmfree(table->codes);
    arrfree(table->code_list);
}

Iron_BorrowSummary *iron_borrow_summary_mut(Iron_BorrowSummaries *table,
                                            const Iron_Node *callee_decl) {
    if (!table || !table->entries || !callee_decl) return NULL;
    ptrdiff_t at;
    Entry *entries = table->entries;
    (void)hmgeti_ts(entries, callee_decl, at);
    return at >= 0 ? entries[at].value : NULL;
}

/* A contract as a call reads it. What the text of a summary cannot say is
 * proved by the body, as for a call within the package: those facts stay
 * the body's own, and so does an analysis that did not finish. */
static const Iron_BorrowSummary *contract_view(Iron_BorrowSummary *c, const Iron_BorrowSummary *own) {
    if (!own) return c;
    c->integer_function = own->integer_function;
    c->reads_elements = own->reads_elements;
    c->appends_element = own->appends_element;
    c->returns_pointer_arg = own->returns_pointer_arg;
    memcpy(c->takes, own->takes, sizeof(c->takes));
    c->take_count = own->take_count;
    c->takes_only = own->takes_only;
    c->incomplete = own->incomplete;
    return c;
}

const Iron_BorrowSummary *iron_borrow_summary_of(const Iron_BorrowSummaries *table,
                                                 const Iron_Node *callee_decl) {
    Iron_BorrowSummary *own = iron_borrow_summary_mut((Iron_BorrowSummaries *)table, callee_decl);
    if (!own || !table->views || !table->caller) return own;
    ptrdiff_t at;
    ViewEntry *views = table->views;
    (void)hmgeti_ts(views, callee_decl, at);
    if (at < 0) return own;
    const ContractView *v = &views[at].value;
    if (v->package == table->caller_package &&
        !(v->files && v->file && table->caller_file && strcmp(v->file, table->caller_file) != 0))
        return own;
    return contract_view(v->summary, own);
}

const Iron_BorrowSummary *iron_borrow_summary_contract_of(const Iron_BorrowSummaries *table,
                                                          const Iron_Node *decl) {
    if (!table || !table->views || !decl) return NULL;
    ptrdiff_t at;
    ViewEntry *views = table->views;
    (void)hmgeti_ts(views, decl, at);
    return at >= 0 ? contract_view(views[at].value.summary,
                                   iron_borrow_summary_mut((Iron_BorrowSummaries *)table, decl))
                   : NULL;
}

void iron_borrow_summaries_set_contract(Iron_BorrowSummaries *table, const Iron_Node *decl,
                                        Iron_BorrowSummary *contract, int package,
                                        bool files) {
    if (!table || !decl || !contract) return;
    ContractView v = { contract, package, decl->span.filename, files };
    hmput(table->views, decl, v);
}

void iron_borrow_summaries_set_caller(Iron_BorrowSummaries *table, const Iron_Node *caller) {
    if (!table) return;
    table->caller = table->views ? caller : NULL;
    if (!table->caller) return;
    table->caller_file = caller->span.filename;
    table->caller_package = iron_borrow_contract_package_of(caller->span.filename);
}

/* ── `//iron:summary` ────────────────────────────────────────────────────── */

static const char ITEMS_HELP[] =
    "the items are: a>result, a>self, a>b, &a>result, result>a, task(a), escapes(a), restructures(a), resets(a), consumes(a), releases(a), "
    "stale(a), writes(a), changes(a), writes-shared(a), writes-within(a), hands(a>result), hands(a.part>result), hands-part(a>b), hands-part(a>self.f), replaces(a>b), calls(f), calls(f: a b), calls(self.cb), calls-local(f 0), restructures-shared(T), globals(r), globals(w), globals(rw), "
    "globals(r: g h), globals(w: g h), globals(c: g h), globals(o: g h), globals(h: g h), globals(guarded), detaches, touches(r), touches(w), main-thread, task-reads(T), task-writes(T), task-locked(T), "
    "result-reads(T), result-writes(T), result-locked(T), into(self.a>result), reads(self), reads(self.p), reads-late(self.p), passes(self.p), sets(self.p), leaves-stale(self.p), revalues(self), none";

typedef struct {
    Iron_Arena         *arena;
    Iron_DiagList      *diags;
    const Iron_Node    *decl;
    DeclShape           shape;
    Iron_BorrowSummary *summary;
    Iron_Span           span;      /* the hint line being read */
    Iron_Program       *program;
    bool                failed;
    bool                saw_none, saw_item;
} Hint;

static void hint_error(Hint *h, const char *hint, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    h->failed = true;
    iron_diag_emit(h->diags, h->arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_SUMMARY, h->span,
                   summary_string(h->arena, msg, strlen(msg)), hint);
}

static const char *decl_label(const DeclShape *shape, char *buf, size_t size) {
    if (shape->type_name) snprintf(buf, size, "%s.%s", shape->type_name, shape->name);
    else snprintf(buf, size, "%s", shape->name);
    return buf;
}

static void trim(const char **s, size_t *len) {
    while (*len && ((*s)[0] == ' ' || (*s)[0] == '\t')) { (*s)++; (*len)--; }
    while (*len && ((*s)[*len - 1] == ' ' || (*s)[*len - 1] == '\t')) (*len)--;
}

static bool is_word(const char *s, size_t len, const char *word) {
    return strlen(word) == len && memcmp(s, word, len) == 0;
}

static bool is_name(const char *s, size_t len) {
    if (len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        if (!alpha && !(i > 0 && c >= '0' && c <= '9')) return false;
    }
    return true;
}

/* The slot a name stands for, or -1 after reporting why it has none. */
static int slot_of(Hint *h, const char *s, size_t len) {
    char label[256];
    decl_label(&h->shape, label, sizeof(label));
    if (!is_name(s, len)) {
        hint_error(h, ITEMS_HELP, "`%.*s` in `//iron:summary` is not a parameter name",
                   (int)(len > 80 ? 80 : len), s);
        return -1;
    }
    int slot = -1;
    if (is_word(s, len, "self")) {
        if (!h->shape.has_self) {
            hint_error(h, "`self` is the receiver of a method",
                       "`//iron:summary` names `self`, but `%s` has no receiver", label);
            return -1;
        }
        slot = 0;
    } else {
        for (int i = 0; i < h->shape.param_count && slot < 0; i++) {
            const Iron_Param *p = (const Iron_Param *)h->shape.params[i];
            if (!p || !p->name || !is_word(s, len, p->name)) continue;
            slot = i < h->shape.recv_count
                       ? 0
                       : i - h->shape.recv_count + (h->shape.has_self ? 1 : 0);
        }
        if (slot < 0) {
            hint_error(h, "use the names of the declaration's parameters, or `self`",
                       "`//iron:summary` names `%.*s`, which is not a parameter of `%s`",
                       (int)(len > 80 ? 80 : len), s, label);
            return -1;
        }
    }
    return slot;
}

/* Destinations in to_param and then_uses are represented by a bit. */
static int mask_slot(Hint *h, const char *name, size_t len) {
    int slot = slot_of(h, name, len);
    if (slot >= IRON_BORROW_SUMMARY_MAX_SLOTS) {
        hint_error(h, NULL, "`//iron:summary` describes the first %d parameters only",
                   IRON_BORROW_SUMMARY_MAX_SLOTS);
        return -1;
    }
    return slot;
}

/* A leading `&`: the parameter's own storage, not only what it carries. */
static bool take_amp(const char **s, size_t *len) {
    if (*len == 0 || (*s)[0] != '&') return false;
    (*s)++;
    (*len)--;
    trim(s, len);
    return true;
}

/* The global of the program called `name`, or NULL. */
static const Iron_Node *program_global(Iron_Program *program, const char *name, size_t len) {
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (global_decl_names(d, name, len)) return d;
    }
    return NULL;
}

/* The global of that name in a slice that is not the standard library's. */
static const Iron_Node *slice_global(Iron_Program *program, const char *name, size_t len) {
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (global_decl_names(d, name, len) && !iron_origin_is_standard(d->span.filename)) return d;
    }
    return NULL;
}

/* The global of that name declared in one file. */
static const Iron_Node *file_global(Iron_Program *program, const char *name, size_t len,
                                    const char *filename) {
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (global_decl_names(d, name, len) && d->span.filename &&
            strcmp(d->span.filename, filename) == 0)
            return d;
    }
    return NULL;
}

static void add_named_global(Iron_BorrowSummary *sum, char kind, Iron_BorrowGlobal g, Iron_Arena *arena) {
    if (kind == 'r') add_global(&sum->read_globals, &sum->read_global_count, g, arena);
    else if (kind == 'w') add_global(&sum->written_globals, &sum->written_global_count, g, arena);
    else if (kind == 'c') add_global(&sum->changed_globals, &sum->changed_global_count, g, arena);
    else add_global(&sum->handed_globals, &sum->handed_global_count, g, arena);
}

/* The global a summary names, or NULL when the program has none that it can
 * be. `*either`: it may be one that is not in view as well. */
static const Iron_Node *global_in_hint(const Hint *h, const char *name, size_t len, bool *either) {
    const Iron_Node *decl = program_global(h->program, name, len);
    bool of_stub = h->decl && iron_origin_is_library_stub(h->decl->span.filename);
    if (decl && of_stub && iron_origin_in_slice()) {
        const Iron_Node *own = slice_global(h->program, name, len);
        if (own) decl = own;
    } else if (decl && of_stub && !iron_stdlib_origin_is_stub_file(decl->span.filename)) {
        decl = NULL;
    }
    /* A stub declares the `pub` globals of its library (#1612), so the
     * name may be one of this function's own stub. One that only the
     * stub of another library declares is that library's `pub` global
     * or a private one of this library with the same name, and the
     * stub does not say which: it is taken to be both. */
    if (decl && of_stub && iron_origin_is_other_library(decl->span.filename) &&
        strcmp(decl->span.filename, h->decl->span.filename) != 0) {
        const Iron_Node *own = file_global(h->program, name, len,
                                           h->decl->span.filename);
        if (own) decl = own;
        else *either = true;
    }
    return decl;
}

/* `globals(r: a b)`, `globals(w: a b)`: the globals by name. A library's
 * stub names the library's own, which the program does not declare: such a
 * name is kept as it is, with no declaration. A global the program itself
 * declares under that name is another variable, which the library never
 * saw, so a stub's name is looked up among the standard library and the
 * stubs only: taking the program's for it would give the library's global
 * the type and the writers of the program's (#1721). */
static void read_named_globals(Hint *h, const char *arg, size_t arg_len, const char *item,
                               int shown) {
    const char *colon = memchr(arg, ':', arg_len);
    const char *mode = arg;
    size_t mode_len = (size_t)(colon - arg);
    trim(&mode, &mode_len);
    bool write = is_word(mode, mode_len, "w");
    char kind = mode_len == 1 && memchr("rwcoh", mode[0], 5) ? mode[0] : '\0';
    if (!kind) {
        hint_error(h, "use globals(r: g h) or globals(w: g h)",
                   "invalid item `%.*s` in `//iron:summary`", shown, item);
        return;
    }
    const char *p = colon + 1, *end = arg + arg_len;
    int names = 0;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        const char *start = p;
        while (p < end && *p != ' ' && *p != '\t') p++;
        if (p == start) break;
        if (!is_name(start, (size_t)(p - start))) {
            hint_error(h, "use globals(r: g h) or globals(w: g h)",
                       "`%.*s` in `//iron:summary` is not the name of a global",
                       (int)(p - start > 80 ? 80 : p - start), start);
            return;
        }
        names++;
        bool either = false;
        const Iron_Node *decl = global_in_hint(h, start, (size_t)(p - start), &either);
        const bool of_stub = h->decl && iron_origin_is_library_stub(h->decl->span.filename);
        /* A global the library's stub declares (#1612): the stub does not
         * say whether the function assigns it as a whole, so it may. */
        bool library = decl && decl->span.filename &&
                       (iron_borrow_is_library_stub(decl->span.filename) ||
                        (of_stub && iron_origin_in_slice()));
        Iron_BorrowGlobal g = { .name = summary_string(h->arena, start, (size_t)(p - start)), .decl = decl,
                                .assigned = write && library };
        if (decl && iron_borrow_global_is_guarded(decl, g.name)) {
            if (!either) continue;
            g.decl = NULL;
            g.assigned = false;
            either = false;
        }
        /* The function of the library a report can name: the body that
         * touches the global is not in the program. */
        if (of_stub && h->shape.name) {
            char label[256];
            decl_label(&h->shape, label, sizeof(label));
            g.in = summary_string(h->arena, label, strlen(label));
        }
        if (kind == 'o') g.hands = IRON_BORROW_HANDS_RESULT;
        else if (kind == 'h') g.hands = ~IRON_BORROW_HANDS_RESULT;
        Iron_BorrowSummary *sum = h->summary;
        add_named_global(sum, kind, g, h->arena);
        if (either) {
            g.decl = NULL;
            g.assigned = false;
            add_named_global(sum, kind, g, h->arena);
        }
    }
    if (names == 0)
        hint_error(h, "use globals(r: g h) or globals(w: g h)",
                   "`%.*s` in `//iron:summary` names no global", shown, item);
}

/* `tensors(g: word..)`, as text_tensor_global writes it. */
static void read_tensor_global(Hint *h, const char *arg, size_t arg_len, const char *item, int shown) {
    const char *colon = memchr(arg, ':', arg_len), *name = arg, *end = arg + arg_len;
    size_t name_len = colon ? (size_t)(colon - arg) : 0;
    trim(&name, &name_len);
    if (!colon || !is_name(name, name_len)) {
        hint_error(h, ITEMS_HELP, "invalid item `%.*s` in `//iron:summary`", shown, item);
        return;
    }
    Iron_BorrowGlobal g = { .name = summary_string(h->arena, name, name_len) };
    for (const char *p = colon + 1; p < end;) {
        while (p < end && *p == ' ') p++;
        const char *word = p;
        while (p < end && *p != ' ') p++;
        const size_t len = (size_t)(p - word);
        for (int j = 0; BEHIND[j].word; j++)
            if (is_word(word, len, BEHIND[j].word)) g.behind |= BEHIND[j].bit;
        const char *to = memchr(word, '>', len);
        for (int r = 0; to && r < GLOBAL_ROUTES; r++) {
            if (!is_word(word, (size_t)(to - word), ROUTE[r])) continue;
            if (is_word(to + 1, (size_t)(p - to - 1), "result")) *global_route(&g, r) |= IRON_BORROW_HANDS_IN_RESULT;
            else if (to + 1 < p) {
                int slot = 0;
                for (const char *d = to + 1; d < p && *d >= '0' && *d <= '9' && slot < 1000; d++) slot = 10 * slot + *d - '0';
                *global_route(&g, r) |= hands_bit(slot);
            }
        }
    }
    bool either = false;
    g.decl = global_in_hint(h, name, name_len, &either);
    (void)iron_borrow_summary_tensor_global(h->summary, &g, h->arena);
    if (!either) return;
    g.decl = NULL;
    (void)iron_borrow_summary_tensor_global(h->summary, &g, h->arena);
}

/* `tensors-move(g>h)`. */
static void read_tensor_move(Hint *h, const char *arg, size_t arg_len, const char *item, int shown) {
    const char *mid = memchr(arg, '>', arg_len), *from = arg, *to = mid ? mid + 1 : arg;
    size_t from_len = mid ? (size_t)(mid - arg) : 0, to_len = mid ? arg_len - from_len - 1 : 0;
    trim(&from, &from_len);
    trim(&to, &to_len);
    if (!mid || !is_name(from, from_len) || !is_name(to, to_len)) {
        hint_error(h, ITEMS_HELP, "invalid item `%.*s` in `//iron:summary`", shown, item);
        return;
    }
    Iron_BorrowMove m = { .from = summary_string(h->arena, from, from_len), .to = summary_string(h->arena, to, to_len) };
    /* (either of a program's global and a library's of the same name: both) */
    bool either_from = false, either_to = false;
    m.from_decl = global_in_hint(h, from, from_len, &either_from);
    m.to_decl = global_in_hint(h, to, to_len, &either_to);
    const Iron_Node *const decls[2][2] = { { m.from_decl, NULL }, { m.to_decl, NULL } };
    for (int i = 0; i <= (int)either_from; i++)
        for (int k = 0; k <= (int)either_to; k++) {
            m.from_decl = decls[0][i];
            m.to_decl = decls[1][k];
            (void)iron_borrow_summary_tensor_move(h->summary, &m, h->arena);
        }
}

/* `calls(f)` and `calls(f: a b)`: the function may call the function its
 * parameter `f` holds, and may use `a` and `b` after that call returned. */
static void read_calls(Hint *h, const char *arg, size_t arg_len, const char *item, int shown) {
    const char *colon = memchr(arg, ':', arg_len);
    const char *fn = arg;
    size_t fn_len = colon ? (size_t)(colon - arg) : arg_len;
    trim(&fn, &fn_len);
    if (fn_len == 0) {
        hint_error(h, "name the parameter that holds the function: calls(f)",
                   "`%.*s` in `//iron:summary` names no parameter", shown, item);
        return;
    }
    int slot = slot_of(h, fn, fn_len);
    if (slot < 0) return;
    Iron_BorrowParamSummary *p = &h->summary->params[slot];
    p->calls = true;
    if (!colon) return;
    const char *q = colon + 1, *end = arg + arg_len;
    while (q < end) {
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        const char *start = q;
        while (q < end && *q != ' ' && *q != '\t') q++;
        if (q == start) break;
        int used = mask_slot(h, start, (size_t)(q - start));
        if (used < 0) return;
        if (used < IRON_BORROW_SUMMARY_MAX_SLOTS) p->then_uses |= (uint64_t)1 << used;
    }
}

/* `into(self.a[2].b>result)`, `into(global g.a>x.p)`. */
static bool read_into(Hint *h, const char *arg, size_t len) {
    Iron_BorrowInto in;
    memset(&in, 0, sizeof(in));
    in.to = -1;
    const char *end = arg + len, *mid = memchr(arg, '>', len);
    if (!mid) return false;
    const char *p = arg;
    bool global = mid - p > 7 && memcmp(p, "global ", 7) == 0;
    if (global) p += 7;
    const char *q = p;
    while (q < mid && *q != '.' && *q != '[') q++;
    if (global) {
        if (!is_name(p, (size_t)(q - p))) return false;
        in.slot = -1;
        in.global_name = summary_string(h->arena, p, (size_t)(q - p));
        in.global = slice_global(h->program, p, (size_t)(q - p));
    } else {
        in.slot = slot_of(h, p, (size_t)(q - p));
        if (in.slot < 0) return true;   /* reported */
    }
    while (q < mid) {
        if (in.depth >= IRON_BORROW_INTO_STEPS) return false;
        in.index[in.depth] = -1;
        if (*q == '.') {
            const char *name = ++q;
            while (q < mid && *q != '.' && *q != '[') q++;
            if (!is_name(name, (size_t)(q - name))) return false;
            in.steps[in.depth++] = summary_string(h->arena, name, (size_t)(q - name));
        } else {
            int index = 0;
            const char *digits = ++q;
            for (; q < mid && *q >= '0' && *q <= '9' && index < 100000000; q++) index = index * 10 + (*q - '0');
            if (q >= mid || *q != ']') return false;
            if (q > digits) in.index[in.depth] = index;
            in.depth++;
            q++;
        }
    }
    const char *to = mid + 1, *dot = memchr(to, '.', (size_t)(end - to));
    const char *to_end = dot ? dot : end;
    if (is_word(to, (size_t)(to_end - to), "result")) {
        if (!h->shape.has_result || dot) return false;
    } else {
        in.to = slot_of(h, to, (size_t)(to_end - to));
        if (in.to < 0) return true;
        if (dot && !is_name(dot + 1, (size_t)(end - dot - 1))) return false;
        if (dot) in.field = summary_string(h->arena, dot + 1, (size_t)(end - dot - 1));
    }
    iron_borrow_summary_add_into(h->summary, &in, h->arena);
    return true;
}

static void read_item(Hint *h, const char *s, size_t len) {
    trim(&s, &len);
    int shown = (int)(len > 80 ? 80 : len);
    if (len == 0) {
        hint_error(h, ITEMS_HELP, "empty item in `//iron:summary`");
        return;
    }
    if (is_word(s, len, "none")) {
        h->saw_none = true;
        return;
    }
    h->saw_item = true;
    Iron_BorrowSummary *sum = h->summary;
    if (is_word(s, len, "detaches")) {
        sum->detaches = true;
        return;
    }
    if (is_word(s, len, "touches(r)") || is_word(s, len, "touches(w)")) {
        sum->block_touches = s[8] == 'w' ? IRON_BORROW_BLOCK_WRITES : IRON_BORROW_BLOCK_READS;
        return;
    }
    if (is_word(s, len, "main-thread")) {
        char label[256];
        decl_label(&h->shape, label, sizeof(label));
        sum->main_thread = iron_arena_strdup(h->arena, label, strlen(label));
        return;
    }
    if (is_word(s, len, "calls-unfollowed")) {
        char label[256];
        decl_label(&h->shape, label, sizeof(label));
        sum->unfollowed_call = iron_arena_strdup(h->arena, label, strlen(label));
        sum->runs_any = true;
        /* The item does not say where the function is held: it may be a
         * field (#2437). */
        sum->unfollowed_field = sum->unfollowed_call;
        return;
    }
    for (int j = 0; OF_RESULT[j].word; j++)
        if (is_word(s, len, OF_RESULT[j].word)) {
            sum->result_tensors |= OF_RESULT[j].bit;
            return;
        }
    const char *open = memchr(s, '(', len);
    if (open && s[len - 1] == ')') {
        size_t name_len = (size_t)(open - s);
        const char *arg = open + 1;
        size_t arg_len = len - name_len - 2;
        const char *name = s;
        trim(&name, &name_len);
        trim(&arg, &arg_len);
        if (is_word(name, name_len, "restructures-shared")) {
            if (arg_len == 0) {
                hint_error(h, "name the element type: restructures-shared(T)",
                           "`restructures-shared()` in `//iron:summary` names no type");
                return;
            }
            add_shared_type(sum, summary_string(h->arena, arg, arg_len), h->arena);
            return;
        }
        if (is_word(name, name_len, "globals") && memchr(arg, ':', arg_len)) {
            read_named_globals(h, arg, arg_len, s, shown);
            return;
        }
        if (is_word(name, name_len, "globals") && is_word(arg, arg_len, "guarded")) {
            sum->touches_guarded = true;
            return;
        }
        if (is_word(name, name_len, "calls-local")) {
            const char *space = memchr(arg, ' ', arg_len);
            const char *pos = space ? space + 1 : arg + arg_len;
            size_t digits = (size_t)(arg + arg_len - pos);
            trim(&pos, &digits);
            int j = 0;
            for (size_t i = 0; i < digits && j < IRON_BORROW_SUMMARY_MAX_SLOTS; i++)
                j = pos[i] >= '0' && pos[i] <= '9' ? 10 * j + pos[i] - '0' : IRON_BORROW_SUMMARY_MAX_SLOTS;
            if (!space || !digits || j >= IRON_BORROW_SUMMARY_MAX_SLOTS) {
                hint_error(h, ITEMS_HELP, "invalid callback argument in `%.*s`", shown, s);
                return;
            }
            int slot = slot_of(h, arg, (size_t)(space - arg));
            if (slot >= 0) {
                sum->params[slot].calls = true;
                sum->params[slot].short_args |= UINT64_C(1) << j;
            }
            return;
        }
        if (is_word(name, name_len, "calls")) {
            if (arg_len > 5 && memcmp(arg, "self.", 5) == 0) {
                if (!sum->has_self || !is_name(arg + 5, arg_len - 5) || sum->calls_field)
                    hint_error(h, ITEMS_HELP, "invalid or repeated receiver field in `%.*s`", shown, s);
                else
                    sum->calls_field = summary_string(h->arena, arg + 5, arg_len - 5);
                return;
            }
            read_calls(h, arg, arg_len, s, shown);
            return;
        }
        if (is_word(name, name_len, "replaces")) {
            const char *mid = memchr(arg, '>', arg_len);
            const char *from = arg, *to = mid ? mid + 1 : NULL;
            size_t from_len = mid ? (size_t)(mid - arg) : 0;
            size_t to_len = mid ? arg_len - from_len - 1 : 0;
            if (mid) {
                trim(&from, &from_len);
                trim(&to, &to_len);
            }
            if (!mid || from_len == 0 || to_len == 0) {
                hint_error(h, "name what is stored and where: replaces(a>self)",
                           "invalid item `%.*s` in `//iron:summary`", shown, s);
                return;
            }
            int src = slot_of(h, from, from_len);
            int dst = src >= 0 ? slot_of(h, to, to_len) : -1;
            if (src >= 0 && dst >= 0 && dst < IRON_BORROW_SUMMARY_MAX_SLOTS)
                sum->params[src].replaces |= (uint64_t)1 << dst;
            return;
        }
        if (is_word(name, name_len, "task")) {
            for (int j = 0; j < h->shape.generic_count; j++) {
                const Iron_Ident *gp = (const Iron_Ident *)h->shape.generics[j];
                if (gp && gp->name && is_word(arg, arg_len, gp->name)) {
                    iron_borrow_add_task_fact(sum, IRON_TASK_TYPE, gp->name, false, h->span, h->arena);
                    return;
                }
            }
            int slot = slot_of(h, arg, arg_len);
            if (slot >= 0) sum->params[slot].task = h->span;
            return;
        }
        if (is_word(name, name_len, "task-field") || is_word(name, name_len, "task-interface")) {
            bool field = is_word(name, name_len, "task-field");
            if (!arg_len || (field && !memchr(arg, '.', arg_len))) {
                hint_error(h, ITEMS_HELP, "invalid task fact `%.*s`", shown, s);
                return;
            }
            iron_borrow_add_task_fact(sum, field ? IRON_TASK_FIELD : IRON_TASK_INTERFACE,
                                      summary_string(h->arena, arg, arg_len), false, h->span, h->arena);
            return;
        }
        static const struct { const char *word; Iron_TaskFactKind kind; } objects[] = {
            { "task-reads", IRON_TASK_READS }, { "task-writes", IRON_TASK_WRITES },
            { "task-locked", IRON_TASK_LOCKED }, { "result-locked", IRON_TASK_RESULT_LOCKED },
            { "result-reads", IRON_TASK_RESULT_READS }, { "result-writes", IRON_TASK_RESULT_WRITES } };
        for (size_t k = 0; k < sizeof(objects) / sizeof(objects[0]); k++) {
            if (!is_word(name, name_len, objects[k].word)) continue;
            if (!arg_len) {
                hint_error(h, ITEMS_HELP, "invalid task fact `%.*s`", shown, s);
                return;
            }
            iron_borrow_add_task_fact(sum, objects[k].kind, summary_string(h->arena, arg, arg_len), false,
                                      h->span, h->arena);
            return;
        }
        bool late = is_word(name, name_len, "reads-late"), sets = is_word(name, name_len, "sets");
        bool passes = is_word(name, name_len, "passes"), stale = is_word(name, name_len, "leaves-stale");
        bool revalues = is_word(name, name_len, "revalues"), shares = is_word(name, name_len, "shares");
        bool takes = is_word(name, name_len, "takes"), outlives = is_word(name, name_len, "outlives");
        bool stores = is_word(name, name_len, "stores"), returns = is_word(name, name_len, "returns");
        bool other = sets || stale || shares || takes || outlives || stores || returns;   /* not of what it held */
        if (late || other || sets || passes || stale || revalues || is_word(name, name_len, "reads")) {
            /* `leaves-stale(self.a>self.p)`: of the value of `a` only. */
            const char *mid = stale ? memchr(arg, '>', arg_len) : NULL, *by = NULL;
            if (mid) {
                size_t len = (size_t)(mid - arg);
                const char *at = memchr(arg, '.', len);
                size_t left = at ? len - (size_t)(at - arg) - 1 : 0;
                if (!at || !is_name(at + 1, left)) {
                    hint_error(h, "name two fields of one object: leaves-stale(self.a>self.p)",
                               "invalid item `%.*s` in `//iron:summary`", shown, s);
                    return;
                }
                by = summary_string(h->arena, at + 1, left);
                arg_len -= len + 1;
                arg = mid + 1;
            }
            const char *dot = memchr(arg, '.', arg_len);
            size_t of = dot ? (size_t)(dot - arg) : arg_len;
            size_t field = dot ? arg_len - of - 1 : 0;
            if (dot ? revalues || !is_name(dot + 1, field) : late || other || passes) {
                hint_error(h, "name a field of the receiver or of a parameter: reads(self.p)",
                           "invalid item `%.*s` in `//iron:summary`", shown, s);
                return;
            }
            int slot = slot_of(h, arg, of);
            if (slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS) return;
            sum->own_fields_known |= (uint64_t)1 << slot;
            if (revalues) sum->own_changes |= (uint64_t)1 << slot;
            if (!dot) return;
            Iron_BorrowOwnField f = { slot, summary_string(h->arena, dot + 1, field), !other, late, passes, sets, stale,
                                      shares, takes, outlives, stores, returns, by };
            iron_borrow_summary_own_field(sum, &f, h->arena);
            return;
        }
        if (is_word(name, name_len, "into")) {
            if (!read_into(h, arg, arg_len))
                hint_error(h, "name the place and what holds the pointer: into(self.a>result)",
                           "invalid item `%.*s` in `//iron:summary`", shown, s);
            return;
        }
        if (is_word(name, name_len, "releases")) {
            int slot = slot_of(h, arg, arg_len);
            if (slot >= 0) sum->params[slot].releases = true;
            return;
        }
        if (is_word(name, name_len, "consumes")) {
            int slot = slot_of(h, arg, arg_len);
            if (slot >= 0) sum->params[slot].consumes = true;
            return;
        }
        if (is_word(name, name_len, "writes")) {
            int slot = slot_of(h, arg, arg_len);
            if (slot >= 0) sum->params[slot].writes = true;
            return;
        }
        if (is_word(name, name_len, "changes")) {
            int slot = slot_of(h, arg, arg_len);
            if (slot >= 0) sum->params[slot].changes = true;
            return;
        }
        for (int j = 0; BEHIND[j].word; j++)
            if (is_word(name, name_len, BEHIND[j].word)) {
                int slot = slot_of(h, arg, arg_len);
                if (slot >= 0) sum->params[slot].behind |= BEHIND[j].bit;
                return;
            }
        if (is_word(name, name_len, "runs-field")) {
            const char *dot = memchr(arg, '.', arg_len);
            const size_t of = dot ? (size_t)(dot - arg) : 0;
            if (!dot || !is_name(dot + 1, arg_len - of - 1)) {
                hint_error(h, ITEMS_HELP, "invalid item `%.*s` in `//iron:summary`", shown, s);
                return;
            }
            const int slot = slot_of(h, arg, of);
            if (slot >= 0)
                (void)iron_borrow_summary_join_field(&sum->params[slot].runs_field, summary_string(h->arena, dot + 1, arg_len - of - 1));
            return;
        }
        int route = 0;
        while (route < ROUTES && !is_word(name, name_len, ROUTE[route])) route++;
        if (route < ROUTES) {
            const char *mid = memchr(arg, '>', arg_len);
            if (!mid) return;
            const char *to = mid + 1;
            size_t from_len = (size_t)(mid - arg), to_len = arg_len - from_len - 1;
            int from = slot_of(h, arg, from_len);
            int slot = from < 0 || is_word(to, to_len, "result") ? -1 : slot_of(h, to, to_len);
            if (from >= 0 && is_word(to, to_len, "result"))
                *param_route(&sum->params[from], route) |= IRON_BORROW_HANDS_IN_RESULT;
            else if (from >= 0 && slot >= 0)
                *param_route(&sum->params[from], route) |= hands_bit(slot);
            return;
        }
        if (is_word(name, name_len, "tensors-move")) {
            read_tensor_move(h, arg, arg_len, s, shown);
            return;
        }
        if (is_word(name, name_len, "tensors")) {
            read_tensor_global(h, arg, arg_len, s, shown);
            return;
        }
        if (is_word(name, name_len, "updates")) {
            int slot = slot_of(h, arg, arg_len);
            if (slot >= 0) sum->params[slot].updates = true;
            return;
        }
        if (is_word(name, name_len, "writes-shared") || is_word(name, name_len, "writes-within")) {
            int slot = slot_of(h, arg, arg_len);
            if (slot >= 0)
                sum->params[slot].shared_writes |= is_word(name, name_len, "writes-shared")
                                                       ? IRON_BORROW_SHARED_OWN : IRON_BORROW_SHARED_WITHIN;
            return;
        }
        if (is_word(name, name_len, "hands") || is_word(name, name_len, "hands-part")) {
            bool part = is_word(name, name_len, "hands-part");
            const char *mid = memchr(arg, '>', arg_len);
            const char *from = arg, *to = mid ? mid + 1 : arg;
            size_t from_len = mid ? (size_t)(mid - arg) : 0;
            size_t to_len = mid ? arg_len - from_len - 1 : 0;
            trim(&from, &from_len);
            trim(&to, &to_len);
            bool result = is_word(to, to_len, "result");
            /* `hands(a.part>result)`: a handle found in `a`. */
            bool out_of = !part && from_len > 5 && memcmp(from + from_len - 5, ".part", 5) == 0;
            if (out_of) from_len -= 5;
            /* `hands-part(a>self.f)`: under that field of the receiver. */
            const char *field = NULL;
            if (part && sum->has_self && to_len > 5 && memcmp(to, "self.", 5) == 0 && is_name(to + 5, to_len - 5)) {
                field = summary_string(h->arena, to + 5, to_len - 5);
                to_len = 4;
            }
            if (!from_len || !to_len || (result && !h->shape.has_result) || (!part && !result)) {
                hint_error(h, ITEMS_HELP, "invalid item `%.*s` in `//iron:summary`", shown, s);
                return;
            }
            int src = slot_of(h, from, from_len);
            int dst = src >= 0 && !result ? slot_of(h, to, to_len) : 0;
            if (src < 0 || dst < 0) return;
            if (dst >= IRON_BORROW_HANDS_SLOTS) dst = IRON_BORROW_HANDS_SLOTS - 1;
            sum->params[src].hands |= out_of ? IRON_BORROW_HANDS_OUT_OF
                                    : !part ? IRON_BORROW_HANDS_RESULT
                                    : result ? IRON_BORROW_HANDS_IN_RESULT : (uint64_t)1 << dst;
            if (part && !result && sum->has_self && dst == 0) iron_borrow_summary_hand_field(&sum->params[src], field);
            return;
        }
        if (is_word(name, name_len, "globals")) {
            bool r = is_word(arg, arg_len, "r") || is_word(arg, arg_len, "rw");
            bool w = is_word(arg, arg_len, "w") || is_word(arg, arg_len, "rw");
            if (!r && !w) {
                hint_error(h, "use globals(r), globals(w) or globals(rw)",
                           "invalid item `%.*s` in `//iron:summary`", shown, s);
                return;
            }
            sum->reads_globals |= r;
            sum->writes_globals |= w;
            return;
        }
        Iron_BorrowFact fact = is_word(name, name_len, "escapes")        ? IRON_BORROW_FACT_ESCAPES
                             : is_word(name, name_len, "restructures")   ? IRON_BORROW_FACT_RESTRUCTURES
                             : is_word(name, name_len, "resets")         ? IRON_BORROW_FACT_RESETS
                             : is_word(name, name_len, "stale")          ? IRON_BORROW_FACT_STALE
                                                                         : IRON_BORROW_FACT_COUNT;
        if (fact == IRON_BORROW_FACT_COUNT) {
            hint_error(h, ITEMS_HELP, "unknown item `%.*s` in `//iron:summary`", shown, s);
            return;
        }
        bool own = fact == IRON_BORROW_FACT_ESCAPES && take_amp(&arg, &arg_len);
        int slot = slot_of(h, arg, arg_len);
        if (slot < 0) return;
        Iron_BorrowParamSummary *p = &sum->params[slot];
        bool *flag = fact == IRON_BORROW_FACT_ESCAPES ? &p->escapes
                   : fact == IRON_BORROW_FACT_RESTRUCTURES ? &p->restructures
                   : fact == IRON_BORROW_FACT_STALE ? &p->stale : &p->resets;
        set_fact(flag, &p->cause[fact], h->span);
        if (fact == IRON_BORROW_FACT_ESCAPES && (own || p->pointer))
            p->direct |= (uint8_t)(1u << (int)fact);
        return;
    }
    const char *gt = memchr(s, '>', len);
    if (gt && !open) {
        const char *from = s, *to = gt + 1;
        size_t from_len = (size_t)(gt - s), to_len = len - from_len - 1;
        trim(&from, &from_len);
        trim(&to, &to_len);
        if (from_len == 0 || to_len == 0) {
            hint_error(h, ITEMS_HELP, "invalid item `%.*s` in `//iron:summary`", shown, s);
            return;
        }
        if (is_word(from, from_len, "result") && !is_word(to, to_len, "result")) {
            /* `result>a`: the result stands for `a`. */
            if (!h->shape.has_result) {
                char label[256];
                hint_error(h, "only a function that returns a value has a result",
                           "`//iron:summary` names `result`, but `%s` returns nothing",
                           decl_label(&h->shape, label, sizeof(label)));
                return;
            }
            int dst = slot_of(h, to, to_len);
            if (dst >= 0) sum->params[dst].lent = true;
            return;
        }
        bool own = take_amp(&from, &from_len);
        if (from_len == 0) {
            hint_error(h, ITEMS_HELP, "invalid item `%.*s` in `//iron:summary`", shown, s);
            return;
        }
        int src = slot_of(h, from, from_len);
        if (src < 0) return;
        Iron_BorrowParamSummary *p = &sum->params[src];
        own = own || p->pointer;
        if (is_word(to, to_len, "result")) {
            if (!h->shape.has_result) {
                char label[256];
                hint_error(h, "only a function that returns a value has a result",
                           "`//iron:summary` names `result`, but `%s` returns nothing",
                           decl_label(&h->shape, label, sizeof(label)));
                return;
            }
            set_fact(&p->to_result, &p->cause[IRON_BORROW_FACT_TO_RESULT], h->span);
            if (own) p->direct |= (uint8_t)(1u << (int)IRON_BORROW_FACT_TO_RESULT);
            return;
        }
        int dst = mask_slot(h, to, to_len);
        if (dst < 0) return;
        if (dst == src) {
            hint_error(h, "name the parameter, `self` or `result` that receives the loans",
                       "`%.*s` in `//iron:summary` sends a parameter into itself", shown, s);
            return;
        }
        if (!p->to_param) p->cause[IRON_BORROW_FACT_TO_PARAM] = h->span;
        p->to_param |= (uint64_t)1 << dst;
        if (own) p->direct |= (uint8_t)(1u << (int)IRON_BORROW_FACT_TO_PARAM);
        return;
    }
    hint_error(h, ITEMS_HELP, "unknown item `%.*s` in `//iron:summary`", shown, s);
}

/* The text after `summary` of an `//iron:` directive, or NULL when the
 * directive is another one. */
static const char *summary_text(const Iron_Directive *d) {
    if (!d->key || strcmp(d->key, "iron") != 0 || !d->value) return NULL;
    const char *v = d->value;
    if (strncmp(v, "summary", 7) != 0) return NULL;
    if (v[7] != '\0' && v[7] != ' ' && v[7] != '\t') return NULL;
    return v + 7;
}

static void read_line(Hint *h, const char *text) {
    size_t len = strlen(text);
    trim(&text, &len);
    if (len == 0) {
        hint_error(h, ITEMS_HELP, "`//iron:summary` states nothing");
        return;
    }
    /* Items are separated by commas; one inside brackets belongs to a type
     * (`restructures-shared(Map[String, Int])`). */
    size_t start = 0;
    int depth = 0;
    for (size_t i = 0; i <= len; i++) {
        char c = i < len ? text[i] : ',';
        if (c == '(' || c == '[') depth++;
        else if (c == ')' || c == ']') depth--;
        if (i < len && (c != ',' || depth > 0)) continue;
        read_item(h, text + start, i - start);
        start = i + 1;
    }
}

static const Iron_Directive *decl_directives(const Iron_Node *d, int *count) {
    if (d->kind == IRON_NODE_FUNC_DECL) {
        *count = ((const Iron_FuncDecl *)d)->directive_count;
        return ((const Iron_FuncDecl *)d)->directives;
    }
    if (d->kind == IRON_NODE_METHOD_DECL) {
        *count = ((const Iron_MethodDecl *)d)->directive_count;
        return ((const Iron_MethodDecl *)d)->directives;
    }
    *count = 0;
    return NULL;
}

typedef enum {
    HINT_ACCEPTED,       /* the declaration has no Iron body */
    HINT_ON_IRON_BODY,
    HINT_ON_IFACE_SIG
} HintPlace;

/* Reads the `//iron:summary` lines of one declaration into `summary` (a
 * default one). On any error the summary is left as the default. */
static void read_decl_hints(const Iron_Node *d, Iron_BorrowSummary *summary, HintPlace place,
                            Iron_Program *program, Iron_Arena *arena, Iron_DiagList *diags) {
    /* A stub of a newer format may spell its hints in a way this compiler
     * would misread: none of them is used (borrow_stub.h warns once). */
    if (iron_borrow_stub_unreadable(d->span.filename)) return;
    int count = 0;
    const Iron_Directive *dirs = decl_directives(d, &count);
    Hint h;
    memset(&h, 0, sizeof(h));
    h.arena = arena;
    h.diags = diags;
    h.decl = d;
    h.program = program;
    h.summary = summary;
    if (place == HINT_ON_IFACE_SIG) sig_shape(d, &h.shape);
    else decl_shape(d, &h.shape);
    bool is_instance = false;
    if (!h.shape.generic_count) {
        const Iron_Node *tmpl = iron_generics_instance_of(h.shape.name, NULL, NULL);
        is_instance = (tmpl != NULL && tmpl != d) ||
                      (h.shape.type_name &&
                       iron_generics_instance_of(h.shape.type_name, NULL, NULL) != NULL);
        DeclShape original;
        if (tmpl && decl_shape(tmpl, &original)) {
            h.shape.generics = original.generics;
            h.shape.generic_count = original.generic_count;
        }
    }
    bool any = false;
    Iron_Span first;
    memset(&first, 0, sizeof(first));
    for (int i = 0; i < count; i++) {
        const char *text = summary_text(&dirs[i]);
        if (!text || dirs[i].trailing) continue;
        h.span = iron_span_make(d->span.filename, dirs[i].line, 1, dirs[i].line, 1);
        if (!any) first = h.span;
        any = true;
        if (!iron_origin_may_declare_summary(d->span.filename)) {
            /* User code (#1132). An instance of a generic template carries
             * the template's lines, which are reported on the template. */
            if (!is_instance) {
                char label[256];
                decl_label(&h.shape, label, sizeof(label));
                const char *help =
                    place == HINT_ON_IFACE_SIG
                        ? "remove it; a call through the interface takes the summaries of "
                          "the methods that implement it"
                    : place == HINT_ON_IRON_BODY
                        ? "remove it; the summary is inferred from the body"
                        : IRON_SUMMARY_USER_HELP;
                hint_error(&h, help, "`//iron:summary` on `%s`: " IRON_SUMMARY_USER_REASON,
                           label);
            }
            return;
        }
        if (place != HINT_ACCEPTED && !iron_borrow_is_library_stub(d->span.filename)) {
            char label[256];
            decl_label(&h.shape, label, sizeof(label));
            if (place == HINT_ON_IFACE_SIG)
                hint_error(&h, "a call through the interface takes the summaries of the "
                               "methods that implement it",
                           "`//iron:summary` on the interface method `%s`", label);
            else
                hint_error(&h, "a summary is declared only for a runtime function of the "
                               "standard library and in a library stub; this one is "
                               "inferred from the body",
                           "`//iron:summary` on `%s`, which has an Iron body", label);
            return;
        }
        read_line(&h, text);
    }
    if (!any) return;
    if (!h.failed && h.saw_none && h.saw_item) {
        h.span = first;
        hint_error(&h, "`none` states the default: remove it or the other items",
                   "`none` in `//iron:summary` is combined with other items");
    }
    if (h.failed) {
        /* Back to the default: a half-read summary must not be relied on. */
        *summary = *summary_for_shape(&h.shape, arena);
        return;
    }
    summary->declared = true;
    summary->hint_span = first;
}

Iron_BorrowSummary *iron_borrow_summary_parse(const Iron_Node *decl, const char *text,
                                              Iron_Program *program, Iron_Arena *arena,
                                              const char **error) {
    *error = NULL;
    DeclShape shape;
    if (!decl_shape(decl, &shape)) {
        *error = "not a function or a method";
        return NULL;
    }
    Iron_BorrowSummary *summary = summary_for_shape(&shape, arena);
    Iron_DiagList scratch = iron_diaglist_create();
    Hint h;
    memset(&h, 0, sizeof(h));
    h.arena = arena;
    h.diags = &scratch;
    h.decl = decl;
    h.program = program;
    h.summary = summary;
    h.shape = shape;
    /* Facts read from a contract come from the declaration itself. */
    h.span = iron_span_make(decl->span.filename, decl->span.line, decl->span.col,
                            decl->span.line, decl->span.col);
    read_line(&h, text);
    if (!h.failed && h.saw_none && h.saw_item) {
        h.failed = true;
        *error = "`none` is combined with other items";
    }
    if (h.failed && !*error) {
        const char *m = scratch.count > 0 && scratch.items[0].message ? scratch.items[0].message
                                                                      : "malformed summary";
        *error = summary_string(arena, m, strlen(m));
    }
    iron_diaglist_free(&scratch);
    return h.failed ? NULL : summary;
}

Iron_BorrowSummaries *iron_borrow_summaries_build(Iron_Program *program, Iron_Arena *arena,
                                                  Iron_DiagList *diags) {
    Iron_BorrowSummaries *table = BORROW_ARRAY(arena, Iron_BorrowSummaries, 1);
    table->entries = NULL;
    table->methods = NULL;
    table->method_count = 0;
    table->views = NULL;
    table->caller = NULL;
    table->caller_package = 0;
    table->caller_file = NULL;
    table->codes = NULL;
    table->code_list = NULL;
    if (!program) return table;

    int total = program->decl_count + program->prelude_decl_count;
    size_t capacity = 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL) capacity++;
        else if (d->kind == IRON_NODE_INTERFACE_DECL)
            capacity += ((const Iron_InterfaceDecl *)d)->method_count;
    }
    capacity += (size_t)program->generic_template_count;
    if (capacity == 0) return table;
    if (capacity > INT_MAX) iron_oom_abort("borrow summary count");
    if (!iron_arena_on_free(arena, free_summary_index, table))
        iron_oom_abort("borrow summary index");
    for (int i = 0; i < program->generic_template_count; i++) {
        const Iron_Node *d = program->generic_templates[i];
        Iron_BorrowSummary *s = iron_borrow_summary_default(d, arena);
        if (s) {
            read_decl_hints(d, s, iron_borrow_decl_is_foreign(d) ? HINT_ACCEPTED : HINT_ON_IRON_BODY,
                            program, arena, diags);
            hmput(table->entries, d, s);
        }
    }
    table->methods = BORROW_ARRAY(arena, MethodEntry, capacity);
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL) {
            Iron_BorrowSummary *s = iron_borrow_summary_default(d, arena);
            read_decl_hints(d, s, iron_borrow_decl_is_foreign(d) ? HINT_ACCEPTED
                                                                 : HINT_ON_IRON_BODY,
                            program, arena, diags);
            int self = s && !s->declared ? iron_borrow_summary_self_slot(s) : -1;
            if (self >= 0 && iron_native_method_changes_self(d)) s->params[self].changes = true;
            hmput(table->entries, d, s);
            if (d->kind == IRON_NODE_METHOD_DECL) {
                const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
                /* (A `copy` or `drop` block is not what a call of that name
                 * runs.) */
                if (md->type_name && md->method_name && !md->is_copy && !md->is_drop)
                    table->methods[table->method_count++] = (MethodEntry){
                        md->type_name, md->method_name, d, md->is_init,
                        md->param_count - iron_method_recv_count(md) };
            }
        } else if (d->kind == IRON_NODE_INTERFACE_DECL) {
            const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)d;
            for (int m = 0; m < id->method_count; m++) {
                const Iron_Node *sig = id->method_sigs[m];
                DeclShape shape;
                if (!sig_shape(sig, &shape)) continue;
                Iron_BorrowSummary *s = summary_for_shape(&shape, arena);
                read_decl_hints(sig, s, HINT_ON_IFACE_SIG, program, arena, diags);
                hmput(table->entries, sig, s);
                const char *sig_name = ((const Iron_FuncDecl *)sig)->name;
                if (id->name && sig_name)
                    table->methods[table->method_count++] =
                        (MethodEntry){ id->name, sig_name, sig, false, 0 };
            }
        }
    }
    qsort(table->methods, (size_t)table->method_count, sizeof(MethodEntry), cmp_methods);
    for (int i = 0; i < total; i++) add_global_code(table, program, program->decls[i], arena);
    return table;
}
