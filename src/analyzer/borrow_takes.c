/* B2: the task handles a function takes out of its parameters (#1110).
 *
 * `await` and `take()` end a task handle. When the handle is in something
 * the caller passed (`jobs[i]`, `h.job`, `self.jobs[0]`), the caller's
 * place holds an ended handle once the call returns, and its next `await`
 * panics. A function's summary lists the places it ends on every way out,
 * so that the rule in the caller (borrow_consume.c) treats the call as it
 * treats an `await` or a `take()` written there.
 *
 * A conditional take can also be named under a test of a Boolean value
 * parameter at entry. Use it only with an argument that proves the test.
 *
 * A place is listed when it is a parameter, fields of it, and at most one
 * element whose index is an integer literal or a value parameter. What the
 * function awaits or takes through a call is read off the callee's
 * summary, with its parameters replaced by the arguments.
 *
 * The fact must not claim more than the body does: a caller that goes on
 * to use a place the function filled again is correct. So a use of the
 * parameter after the take, other than another take that is followed,
 * removes what was known about it: the function may have put a new
 * handle there. A parameter that a closure mentions, or whose value goes
 * anywhere but into a call that keeps nothing of it, is not followed at
 * all: other code may reach it.
 *
 * Read off the body of that one function; not joined into an interface
 * signature and not in the text of a summary, like `consumes`. */

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"

#include <stdint.h>
#include <string.h>

typedef struct { const Iron_Node *key; int value; } NodeInt;

typedef struct {
    const Iron_Node *operand;   /* the place, over this function's parameters */
    int              root;      /* params[] index of its root */
    int              index;     /* params[] index of its index, or -1 */
    bool             awaited;
} Cand;

typedef struct { const Iron_Node *call; int cand; } CallTake;

typedef struct {
    const Iron_Node            *decl;
    Iron_Node                 **params;
    int                         param_count;
    const Iron_BorrowSummaries *table;
    const Iron_BorrowSummary   *own;
    Iron_Arena                 *arena;
    Cand                        cands[IRON_BORROW_TAKE_MAX];
    int                         count;
    NodeInt                    *direct;     /* an await or a take() -> its candidate */
    NodeInt                    *calls;      /* a call -> the first of its CallTakes */
    CallTake                   *call_takes; /* stb_ds */
    NodeInt                    *followed;   /* identifiers inside a followed operand */
    NodeInt                    *kills;      /* identifier -> params[] index it kills */
    uint64_t                    opaque;     /* parameters that are not followed */
    uint64_t                    touched;    /* parameters used other than by a followed take */
    const Iron_Node           **parents;    /* stb_ds stack, while scanning */
    int                         closures;   /* depth of lambdas, tasks and parallel loops */
    uint32_t                    must;
    bool                        reached;
    const Iron_Node            *condition;  /* entry test on a Bool value parameter */
    bool                        truth;
} Takes;

static int param_of(const Takes *t, const Iron_Node *ident) {
    const Iron_Node *d = iron_flow_ident_binding(ident).decl;
    for (int i = 0; d && i < t->param_count && i < 64; i++)
        if (t->params[i] == d) return i;
    return -1;
}

static const Iron_Node *strip_address(const Iron_Node *x) {
    while (x && x->kind == IRON_NODE_UNARY &&
           ((const Iron_UnaryExpr *)x)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        x = ((const Iron_UnaryExpr *)x)->operand;
    return x;
}

/* The handle an `await` or a `take()` ends, and which of the two. */
static const Iron_Node *ended_handle(const Iron_Node *n, bool *awaited) {
    if (n->kind == IRON_NODE_AWAIT) {
        *awaited = true;
        return ((const Iron_AwaitExpr *)n)->handle;
    }
    if (n->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)n)->is_task_take) {
        *awaited = false;
        return ((const Iron_MethodCallExpr *)n)->object;
    }
    return NULL;
}

static const Iron_Node *root_ident(const Iron_Node *x) {
    while (x && (x->kind == IRON_NODE_FIELD_ACCESS || x->kind == IRON_NODE_INDEX))
        x = x->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)x)->object
                                              : ((const Iron_IndexExpr *)x)->object;
    return x && x->kind == IRON_NODE_IDENT ? x : NULL;
}

/* The one index on the way to `x`; `many` when there is more than one. */
static const Iron_Node *index_of(const Iron_Node *x, bool *many) {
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

static bool same_literal(const Iron_Node *a, const Iron_Node *b) {
    const char *x = ((const Iron_IntLit *)a)->value, *y = ((const Iron_IntLit *)b)->value;
    return x && y && strcmp(x, y) == 0;
}

/* The candidate for the place `x`, added when it is new; -1 when the
 * place is not one a summary can name. */
static int cand_of(Takes *t, const Iron_Node *x, bool awaited) {
    const Iron_Node *root = root_ident(x);
    int rp = root ? param_of(t, root) : -1;
    if (rp < 0) return -1;
    Iron_FlowPlace pl;
    if (!iron_flow_place_of(x, &pl) || pl.truncated) return -1;
    bool many;
    const Iron_Node *index = index_of(x, &many);
    int ip = -1;
    if (many) return -1;
    if (index) {
        if (!iron_type_is_integer(((const Iron_ExprNode *)index)->resolved_type)) return -1;
        if (index->kind == IRON_NODE_IDENT) {
            ip = param_of(t, index);
            if (ip < 0 || ip == rp || ((const Iron_Param *)t->params[ip])->is_var) return -1;
        } else if (index->kind != IRON_NODE_INT_LIT || !((const Iron_IntLit *)index)->value) {
            return -1;
        }
    }
    for (int i = 0; i < t->count; i++) {
        const Cand *c = &t->cands[i];
        Iron_FlowPlace other;
        if (c->root != rp || c->index != ip) continue;
        if (!iron_flow_place_of(c->operand, &other) || other.depth != pl.depth ||
            !iron_flow_place_is_prefix(&other, &pl)) continue;
        bool m;
        const Iron_Node *ci = index_of(c->operand, &m);
        if (index && ip < 0 && (!ci || !same_literal(ci, index))) continue;
        return i;
    }
    if (t->count == IRON_BORROW_TAKE_MAX) return -1;
    t->cands[t->count] = (Cand){ x, rp, ip, awaited };
    return t->count++;
}

/* The identifiers of a followed operand say nothing more about their
 * parameters than the take itself. */
static void follow_idents(Takes *t, const Iron_Node *x) {
    const Iron_Node *root = root_ident(x);
    bool many;
    const Iron_Node *index = index_of(x, &many);
    if (root) hmput(t->followed, root, 1);
    if (index && index->kind == IRON_NODE_IDENT) hmput(t->followed, index, 1);
}

/* The argument a call gives the callee's slot: the receiver for the
 * receiver's slot, as resource_operand (borrow_consume.c) reads a call. */
const Iron_Node *iron_borrow_take_arg(const Iron_BorrowSummary *s, int slot,
                                      const Iron_Node *call) {
    const Iron_Node *receiver = NULL;
    Iron_Node **args;
    int argc;
    if (call->kind == IRON_NODE_METHOD_CALL) {
        receiver = ((const Iron_MethodCallExpr *)call)->object;
        args = ((const Iron_MethodCallExpr *)call)->args;
        argc = ((const Iron_MethodCallExpr *)call)->arg_count;
    } else if (call->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)call)->args;
        argc = ((const Iron_CallExpr *)call)->arg_count;
    } else {
        return NULL;
    }
    bool explicit_self = false;
    if (receiver && receiver->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)receiver)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_TYPE) {
            explicit_self = s->has_self && argc == s->param_count;
            receiver = NULL;
        }
    }
    int first = s->has_self && !explicit_self ? 1 : 0;
    if (slot < 0 || argc + first != s->param_count || slot >= s->param_count) return NULL;
    return strip_address(slot < first ? receiver : args[slot - first]);
}

/* A local `val` or a value parameter: nothing can change it. */
static bool immutable_binding(const Iron_Node *d) {
    return d && ((d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) ||
                 (d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var));
}

/* Another argument may change the index after its evaluation. Only name
 * the conditional effect on a place stable across this call. */
static bool stable_place(const Iron_BorrowSummary *s, const Iron_BorrowTake *take,
                         const Iron_Node *call) {
    const Iron_Node *root = iron_borrow_take_arg(s, take->slot, call);
    if (!root || root->kind != IRON_NODE_IDENT) return false;
    if (take->index_slot < 0) return true;
    const Iron_Node *index = iron_borrow_take_arg(s, take->index_slot, call);
    if (!index) return false;
    if (index->kind == IRON_NODE_INT_LIT) return true;
    return immutable_binding(iron_flow_ident_binding(index).decl);
}

bool iron_borrow_take_applies(const Iron_BorrowSummary *s, const Iron_BorrowTake *take,
                              const Iron_Node *call) {
    if (!take->condition) return true;
    bool truth = take->condition > 0;
    int slot = (truth ? take->condition : -take->condition) - 1;
    const Iron_Node *arg = iron_borrow_take_arg(s, slot, call);
    if (!arg || arg->kind != IRON_NODE_BOOL_LIT || ((const Iron_BoolLit *)arg)->value != truth)
        return false;
    return stable_place(s, take, call);
}

const Iron_Node *iron_borrow_take_condition(const Iron_BorrowSummary *s,
                                            const Iron_BorrowTake *take,
                                            const Iron_Node *call, bool *truth) {
    if (!take->condition) return NULL;
    *truth = take->condition > 0;
    int slot = (*truth ? take->condition : -take->condition) - 1;
    const Iron_Node *arg = iron_borrow_take_arg(s, slot, call);
    if (!arg || arg->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Node *d = iron_flow_ident_binding(arg).decl;
    return immutable_binding(d) && stable_place(s, take, call) ? d : NULL;
}

static Iron_Node *clone_node(Iron_Arena *arena, const Iron_Node *n, size_t size, size_t align,
                             Iron_Span span) {
    Iron_Node *copy = iron_arena_alloc(arena, size, align);
    if (!copy) iron_oom_abort("borrow taken place");
    memcpy(copy, n, size);
    copy->span = span;
    return copy;
}

/* The place a callee's summary names, as the caller of `call` sees it:
 * `place` with its root replaced by the argument `root` and its index, when
 * it is a parameter of the callee, by the argument `index`. */
const Iron_Node *iron_borrow_take_place(const Iron_Node *place, const Iron_Node *root,
                                        const Iron_Node *index, Iron_Span span,
                                        Iron_Arena *arena) {
    if (!place || place->kind == IRON_NODE_IDENT) return root;
    if (place->kind == IRON_NODE_FIELD_ACCESS) {
        Iron_FieldAccess *fa = (Iron_FieldAccess *)clone_node(arena, place, sizeof(*fa),
                                                              _Alignof(Iron_FieldAccess), span);
        fa->object = (Iron_Node *)iron_borrow_take_place(fa->object, root, index, span, arena);
        return fa->object ? (Iron_Node *)fa : NULL;
    }
    if (place->kind != IRON_NODE_INDEX) return NULL;
    Iron_IndexExpr *ix = (Iron_IndexExpr *)clone_node(arena, place, sizeof(*ix),
                                                      _Alignof(Iron_IndexExpr), span);
    ix->object = (Iron_Node *)iron_borrow_take_place(ix->object, root, index, span, arena);
    if (index) ix->index = (Iron_Node *)index;
    return ix->object ? (Iron_Node *)ix : NULL;
}

/* A call to a function whose summary lists takes: each one whose place is
 * again a place of this function becomes a candidate. */
static void scan_call(Takes *t, const Iron_Node *call) {
    const Iron_Node *d = iron_borrow_callee_of(t->table, call);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(t->table, d) : NULL;
    int first = (int)arrlen(t->call_takes);
    for (int k = 0; s && k < s->take_count; k++) {
        const Iron_BorrowTake *e = &s->takes[k];
        if (!iron_borrow_take_applies(s, e, call)) continue;
        const Iron_Node *root = iron_borrow_take_arg(s, e->slot, call);
        const Iron_Node *index = e->index_slot >= 0 ? iron_borrow_take_arg(s, e->index_slot, call)
                                                    : NULL;
        if (!root || (e->index_slot >= 0 && !index)) continue;
        if (root->kind != IRON_NODE_IDENT && root->kind != IRON_NODE_FIELD_ACCESS &&
            root->kind != IRON_NODE_INDEX) continue;
        const Iron_Node *place = iron_borrow_take_place(e->place, root, index, call->span, t->arena);
        int cand = place ? cand_of(t, place, e->awaited) : -1;
        if (cand < 0) continue;
        CallTake ct = { call, cand };
        arrput(t->call_takes, ct);
        /* A callee that uses its parameter only to take from it does
         * nothing else to this function's place either. */
        if ((s->takes_only >> e->slot) & 1u) follow_idents(t, place);
    }
    if ((int)arrlen(t->call_takes) > first) hmput(t->calls, call, first);
}

static bool list_read(const Iron_MethodCallExpr *mc) {
    const Iron_Type *ty = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (!ty || ty->kind != IRON_TYPE_ARRAY || !mc->method) return false;
    static const char *const reads[] = { "len", "is_empty", "capacity", "contains", NULL };
    for (int i = 0; reads[i]; i++)
        if (strcmp(mc->method, reads[i]) == 0) return true;
    return false;
}

/* A built-in list operation that changes the list and keeps no other
 * name for it. */
static bool list_change(const Iron_MethodCallExpr *mc) {
    const Iron_Type *ty = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (!ty || ty->kind != IRON_TYPE_ARRAY || !mc->method) return false;
    static const char *const changes[] = { "push", "pop", "insert", "remove", "clear", "swap",
                                           "reverse", "truncate", NULL };
    for (int i = 0; changes[i]; i++)
        if (strcmp(mc->method, changes[i]) == 0) return true;
    return false;
}

/* Does the callee keep what the slot carries somewhere that outlives the
 * call? Unknown callees do. */
static bool callee_keeps(const Takes *t, const Iron_Node *call, const Iron_Node *arg) {
    const Iron_Node *d = iron_borrow_callee_of(t->table, call);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(t->table, d) : NULL;
    if (!s) return true;
    for (int slot = 0; slot < s->param_count; slot++) {
        if (iron_borrow_take_arg(s, slot, call) != arg) continue;
        const Iron_BorrowParamSummary *p = iron_borrow_summary_param(s, slot);
        return p->to_result || p->to_param || p->escapes || p->lent;
    }
    return true;
}

/* A value that names no storage: reading it gives nothing a later write
 * could go through. */
static bool plain_value(const Iron_Type *ty) {
    return ty && (iron_type_is_numeric(ty) || ty->kind == IRON_TYPE_BOOL ||
                  ty->kind == IRON_TYPE_STRING || ty->kind == IRON_TYPE_ENUM);
}

/* An identifier that names a parameter, outside a followed operand: what
 * the expression around it can do to the parameter's places. Nothing (a
 * plain value is read), forget what was taken (the place may be filled
 * again), or stop following the parameter (its value goes somewhere this
 * summary does not see). */
static void classify(Takes *t, const Iron_Node *ident, int param) {
    const Iron_Node *p = ident;
    int at = (int)arrlen(t->parents) - 1;
    /* The place the identifier is the root of. */
    for (; at >= 0; at--) {
        const Iron_Node *up = t->parents[at];
        if (up->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)up)->object == p) p = up;
        else if (up->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)up)->object == p) p = up;
        else break;
    }
    if (at >= 0 && t->parents[at]->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)t->parents[at])->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        at--;
    const Iron_Node *user = at >= 0 ? t->parents[at] : NULL;
    bool assigned = user && user->kind == IRON_NODE_ASSIGN &&
                    ((const Iron_AssignStmt *)user)->target == p;
    if (!assigned && plain_value(((const Iron_ExprNode *)p)->resolved_type)) return;
    bool awaited;
    bool kill = false;
    if (!user) {
        kill = false;
    } else if (ended_handle(user, &awaited) == p) {
        kill = true;                        /* an element this summary cannot name */
    } else if (user->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)user)->object == p) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)user;
        const Iron_Node *d = iron_borrow_callee_of(t->table, user);
        if (!d && list_read(mc)) return;
        kill = d ? !callee_keeps(t, user, p) : list_change(mc);
    } else if (user->kind == IRON_NODE_CALL || user->kind == IRON_NODE_METHOD_CALL) {
        kill = !callee_keeps(t, user, p);
    } else if (assigned) {
        kill = true;                        /* the parameter, a field or an element is assigned */
    }
    t->touched |= UINT64_C(1) << param;
    if (kill) hmput(t->kills, ident, param);
    else t->opaque |= UINT64_C(1) << param;
}

static bool scan_visit(Iron_Visitor *v, Iron_Node *n) {
    Takes *t = v->ctx;
    if (n->kind == IRON_NODE_IDENT) {
        int p = param_of(t, n);
        if (p >= 0) {
            if (t->closures > 0) t->opaque |= UINT64_C(1) << p;
            else if (hmgeti(t->followed, (const Iron_Node *)n) < 0) classify(t, n, p);
        }
    } else if (t->closures == 0) {
        bool awaited;
        const Iron_Node *x = ended_handle(n, &awaited);
        int cand = x ? cand_of(t, x, awaited) : -1;
        if (cand >= 0) {
            hmput(t->direct, (const Iron_Node *)n, cand);
            follow_idents(t, x);
        } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
            scan_call(t, n);
        }
    }
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
        (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel))
        t->closures++;
    arrput(t->parents, (const Iron_Node *)n);
    return true;
}

static void scan_leave(Iron_Visitor *v, Iron_Node *n) {
    Takes *t = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
        (n->kind == IRON_NODE_FOR && ((Iron_ForStmt *)n)->is_parallel))
        t->closures--;
    if (arrlen(t->parents) > 0) (void)arrpop(t->parents);
}

/* ── The flow: which candidates are ended at each point ──────────────────── */

/* The candidates ended on every path to a point. */
typedef struct { uint32_t must; bool excluded; } TakeState;

static void tk_init(Iron_Flow *f, void *state) {
    (void)f;
    *(TakeState *)state = (TakeState){ 0 };
}

static void tk_copy(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    *(TakeState *)dst = *(const TakeState *)src;
}

static bool tk_join(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    TakeState *d = dst;
    const TakeState *s = src;
    if (s->excluded) return false;
    if (d->excluded) {
        *d = *s;
        return true;
    }
    uint32_t next = d->must & s->must;
    bool changed = next != d->must;
    d->must = next;
    return changed;
}

static void forget_param(const Takes *t, TakeState *st, int param) {
    for (int i = 0; i < t->count; i++)
        if (t->cands[i].root == param || t->cands[i].index == param)
            st->must &= ~(UINT32_C(1) << i);
}

static void tk_expr(Iron_Flow *f, void *state, Iron_Node *e) {
    Takes *t = iron_flow_ctx(f);
    TakeState *st = state;
    if (e->kind == IRON_NODE_IDENT) {
        ptrdiff_t k = hmgeti(t->kills, (const Iron_Node *)e);
        if (k >= 0) forget_param(t, st, t->kills[k].value);
        return;
    }
    ptrdiff_t d = hmgeti(t->direct, (const Iron_Node *)e);
    if (d >= 0) {
        st->must |= UINT32_C(1) << t->direct[d].value;
        return;
    }
    ptrdiff_t c = hmgeti(t->calls, (const Iron_Node *)e);
    for (int i = c >= 0 ? t->calls[c].value : (int)arrlen(t->call_takes);
         i < (int)arrlen(t->call_takes) && t->call_takes[i].call == e; i++)
        st->must |= UINT32_C(1) << t->call_takes[i].cand;
}

static void tk_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    Takes *t = iron_flow_ctx(f);
    if (n->kind != IRON_NODE_ASSIGN) return;
    const Iron_Node *target = ((const Iron_AssignStmt *)n)->target;
    int p = target && target->kind == IRON_NODE_IDENT ? param_of(t, target) : -1;
    if (p >= 0) forget_param(t, state, p);
}

static void tk_exit(Iron_Flow *f, const void *state) {
    Takes *t = iron_flow_ctx(f);
    if (((const TakeState *)state)->excluded) return;
    uint32_t must = ((const TakeState *)state)->must;
    t->must = t->reached ? (t->must & must) : must;
    t->reached = true;
}

static void tk_assume(Iron_Flow *f, void *state, const Iron_Node *condition, bool truth) {
    Takes *t = iron_flow_ctx(f);
    if (condition == t->condition && truth != t->truth)
        ((TakeState *)state)->excluded = true;
}

/* A test at function entry reads the argument as passed, before any
 * alias or call could change it. Specialize only that occurrence. */
static int entry_test(Takes *t, const Iron_Node *body) {
    const Iron_Type *ret = t->decl->kind == IRON_NODE_FUNC_DECL
        ? ((const Iron_FuncDecl *)t->decl)->resolved_return_type
        : ((const Iron_MethodDecl *)t->decl)->resolved_return_type;
    /* A Bool result can make the caller's use unreachable, even for a
     * literal argument. Its relationship to the argument and to later
     * tests is not represented by a take on the argument alone. */
    if (ret && ret->kind == IRON_TYPE_BOOL) return -1;
    if (body->kind != IRON_NODE_BLOCK) return -1;
    const Iron_Block *b = (const Iron_Block *)body;
    if (!b->stmt_count || b->stmts[0]->kind != IRON_NODE_IF) return -1;
    const Iron_Node *cond = ((const Iron_IfStmt *)b->stmts[0])->condition;
    if (!cond || cond->kind != IRON_NODE_IDENT) return -1;
    int p = param_of(t, cond);
    if (p < 0) return -1;
    const Iron_Param *param = (const Iron_Param *)t->params[p];
    if (param->is_var || !param->resolved_type || param->resolved_type->kind != IRON_TYPE_BOOL)
        return -1;
    t->condition = cond;
    return iron_borrow_summary_slot(t->own, t->decl, p);
}

void iron_borrow_takes_infer(const Iron_Node *decl, Iron_BorrowSummary *s,
                             const Iron_BorrowSummaries *table, Iron_Arena *arena,
                             const _Atomic bool *cancel) {
    Takes t;
    memset(&t, 0, sizeof(t));
    s->take_count = 0;
    s->takes_only = 0;
    t.decl = decl;
    t.table = table;
    t.own = s;
    t.arena = arena;
    Iron_Node *body;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        t.params = ((const Iron_FuncDecl *)decl)->params;
        t.param_count = ((const Iron_FuncDecl *)decl)->param_count;
        body = ((const Iron_FuncDecl *)decl)->body;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        t.params = ((const Iron_MethodDecl *)decl)->params;
        t.param_count = ((const Iron_MethodDecl *)decl)->param_count;
        body = ((const Iron_MethodDecl *)decl)->body;
    } else {
        return;
    }
    if (!body || t.param_count == 0) return;
    Iron_Visitor scan = { &t, scan_visit, scan_leave };
    iron_ast_walk(body, &scan);
    arrfree(t.parents);
    if (t.count > 0) {
        Iron_Arena scratch = iron_arena_create(4096);
        Iron_FlowClient flow = { .ctx = &t, .state_size = sizeof(TakeState),
            .init = tk_init, .copy = tk_copy, .join = tk_join,
            .expr = tk_expr, .stmt = tk_stmt, .func_exit = tk_exit };
        int guard = entry_test(&t, body);
        uint32_t ended[2] = {0, 0};
        bool ok = true;
        int cases = guard >= 0 ? 2 : 1;
        for (int truth = 0; truth < cases; truth++) {
            t.truth = truth != 0;
            t.reached = false;
            t.must = 0;
            ok = iron_flow_run_assuming(&flow, (Iron_Node *)decl, &scratch, cancel,
                                        guard >= 0 ? tk_assume : NULL);
            if (!ok) break;
            ended[truth] = t.must;
        }
        if (guard < 0) ended[1] = ended[0];
        iron_arena_free(&scratch);
        for (int i = 0; ok && i < t.count; i++) {
            const Cand *c = &t.cands[i];
            bool on_false = (ended[0] >> i) & 1u, on_true = (ended[1] >> i) & 1u;
            if ((!on_false && !on_true) || ((t.opaque >> c->root) & 1u)) continue;
            int slot = iron_borrow_summary_slot(s, decl, c->root);
            int index_slot = c->index >= 0 ? iron_borrow_summary_slot(s, decl, c->index) : -1;
            if (slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS || (c->index >= 0 && index_slot < 0))
                continue;
            s->takes[s->take_count++] = (Iron_BorrowTake){
                .place = c->operand, .slot = slot, .index_slot = index_slot,
                .condition = on_false == on_true ? 0 : (on_true ? guard + 1 : -(guard + 1)),
                .awaited = c->awaited };
            if (!((t.touched >> c->root) & 1u)) s->takes_only |= UINT64_C(1) << slot;
        }
    }
    hmfree(t.direct);
    hmfree(t.calls);
    arrfree(t.call_takes);
    hmfree(t.followed);
    hmfree(t.kills);
}
