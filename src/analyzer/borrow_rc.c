/* One column represents the latest instance from an allocation site.
 * Its binding rows record possible membership on incoming paths. The
 * extra row represents any handle outside those bindings. Releasing a
 * definite holder ends the object only if every row is then absent. */
#include "analyzer/borrow_rc.h"
#include "analyzer/borrow_alloc.h"
#include "analyzer/borrow_places.h"
#include "analyzer/borrow_loans.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <string.h>

typedef struct { const Iron_Node *key; int value; } Index;
enum { COPY = 1, ACCESS, ARGUMENT };
enum { ABSENT = 1, PRESENT = 2 }; /* at a join a row can contain both bits */

struct Iron_RcLocals {
    Index *row, *site, *use, *captured, *copied;
    /* The rows of handles kept in a place of a local aggregate: the
     * expression stored there (borrow_places.c). */
    Index *holders;
    struct { const Iron_Node *key, *value; } *release_args; /* argument -> local identifier */
    const Iron_Node **owners;
    /* `h2 = h` between two local handles: the pairs, in order. */
    const Iron_Node **copies;
    int stride; /* one byte per holder, plus one for an escaped handle */
};

static const Iron_Node *binding(const Iron_Node *id) {
    return iron_flow_ident_binding(id).decl;
}

static bool local_handle(const Iron_Node *d) {
    if (!d) return false;
    const Iron_Type *t;
    if (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global)
        t = ((const Iron_VarDecl *)d)->declared_type;
    else if (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global &&
             !((const Iron_ValDecl *)d)->binding_count)
        t = ((const Iron_ValDecl *)d)->declared_type;
    else if (d->kind == IRON_NODE_PARAM)
        t = ((const Iron_Param *)d)->resolved_type;
    else return false;
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_RC;
}

typedef struct {
    Iron_RcLocals *rc;
    const Iron_BorrowSummaries *summaries;
    const Iron_LocalPlaces *places;
    const Iron_Node *root, *task;
    bool has_weak;
    const Iron_Node **parents;
    const Iron_Node **closures;
    struct { const Iron_Node *key, *value; } *home;
    Index *during_call; /* lambdas that run only while the call they are written in does */
} Scan;

typedef struct {
    const Iron_Node *param;
    bool mentioned;
} ParamUse;

static bool mentions_param(Iron_Visitor *v, Iron_Node *n) {
    ParamUse *use = v->ctx;
    if (binding(n) == use->param) use->mentioned = true;
    return !use->mentioned;
}

/* A fresh allocation on the right excludes self-assignment. Referring to
 * the old handle there could retain it in the newly allocated value. */
void iron_borrow_handle_replacement(const Iron_Node *decl, Iron_BorrowSummary *s) {
    if (decl->kind != IRON_NODE_FUNC_DECL || s->has_self) return;
    const Iron_FuncDecl *fn = (const Iron_FuncDecl *)decl;
    const Iron_Block *body = (const Iron_Block *)fn->body;
    if (!body || body->kind != IRON_NODE_BLOCK || body->stmt_count != 1 ||
        body->stmts[0]->kind != IRON_NODE_ASSIGN) return;
    const Iron_AssignStmt *a = (const Iron_AssignStmt *)body->stmts[0];
    if (a->op != IRON_TOK_ASSIGN || !a->value || a->value->kind != IRON_NODE_RC) return;
    for (int i = 0; i < fn->param_count; i++) {
        const Iron_Param *p = (const Iron_Param *)fn->params[i];
        if (binding(a->target) != fn->params[i] || !p->is_var || !local_handle(fn->params[i])) continue;
        ParamUse use = { fn->params[i], false };
        Iron_Visitor v = { &use, mentions_param, NULL };
        iron_ast_walk(a->value, &v);
        if (!use.mentioned) s->params[i].releases = true;
    }
}

/* `h.weak()` on the handle `h`. */
static bool takes_weak(const Iron_Node *call, const Iron_Node *h) {
    if (!call || call->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    return mc->object == h && mc->arg_count == 0 && mc->method && strcmp(mc->method, "weak") == 0;
}

static const Iron_Node *destination(const Iron_Node *n, const Iron_Node *value) {
    if (!n) return NULL;
    if (n->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)n)->init == value) return n;
    if (n->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)n)->init == value) return n;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
        if (a->op == IRON_TOK_ASSIGN && a->value == value) return binding(a->target);
    }
    return NULL;
}

static bool null_test(const Iron_Node *n, const Iron_Node *id) {
    if (!n || n->kind != IRON_NODE_BINARY) return false;
    const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)n;
    if (b->op != (Iron_OpKind)IRON_TOK_EQUALS && b->op != (Iron_OpKind)IRON_TOK_NOT_EQUALS)
        return false;
    const Iron_Node *other = b->left == id ? b->right : b->left;
    return other && other->kind == IRON_NODE_NULL_LIT;
}

static bool closure(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}

/* A lambda written as an argument of a function that calls it and keeps
 * it nowhere: it runs during that call and never again, so what it does
 * to a handle it mentions is done there, by this function (the flow runs
 * its body at the call, borrow_loans.c). */
static bool runs_during_call(const Scan *s, const Iron_Node *lambda, const Iron_Node *call) {
    if (!call || lambda->kind != IRON_NODE_LAMBDA ||
        (call->kind != IRON_NODE_CALL && call->kind != IRON_NODE_METHOD_CALL)) return false;
    const Iron_Node *callee = iron_borrow_callee_of(s->summaries, call);
    const Iron_BorrowSummary *sum = callee ? iron_borrow_summary_of(s->summaries, callee) : NULL;
    for (int slot = 0; sum && slot < sum->param_count; slot++) {
        if (iron_borrow_take_arg(sum, slot, call) != lambda) continue;
        const Iron_BorrowParamSummary *p = iron_borrow_summary_param(sum, slot);
        return p->calls && !p->to_result && !p->to_param && !p->escapes;
    }
    return false;
}

/* Does a use in the innermost closure reach a binding of `home` only
 * through lambdas that run during their call? */
static bool reached_during_call(Scan *s, const Iron_Node *home) {
    for (ptrdiff_t i = arrlen(s->closures) - 1; i >= 0; i--) {
        if (s->closures[i] == home) return true;
        if (hmgeti(s->during_call, s->closures[i]) < 0) return false;
    }
    return home == s->root;
}

static void site(Scan *s, const Iron_Node *value, const Iron_Node *owner) {
    if (hmgeti(s->rc->site, value) >= 0) return;
    int i = (int)arrlen(s->rc->owners);
    hmput(s->rc->site, value, i);
    arrput(s->rc->owners, owner);
}

/* Is the identifier the value stored in a place whose aggregate holds the
 * handle until it goes out of scope? Only an access through the handle is
 * allowed: no copy of it can be made from the place. */
static bool holder_store(const Scan *s, const Iron_Node *id) {
    int slot = iron_place_store(s->places, id);
    if (slot < 0 || arrlen(s->closures)) return false;
    const Iron_Place *p = iron_place_at(s->places, slot);
    if (p->kind == IRON_PLACE_ENTRY || !p->type || p->type->kind != IRON_TYPE_RC) return false;
    return iron_place_owner_uses(s->places, p->owner) == (1u << IRON_PLACE_THROUGH) ||
           iron_place_owner_uses(s->places, p->owner) == 0;
}

static bool visit(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    Iron_RcLocals *rc = s->rc;
    const Iron_Node *parent = arrlen(s->parents) ? arrlast(s->parents) : NULL;
    if (n != s->root && closure(n)) {
        if (!s->task && runs_during_call(s, n, parent)) hmput(s->during_call, (const Iron_Node *)n, 1);
        arrput(s->closures, (const Iron_Node *)n);
    }
    const Iron_Node *scope = arrlen(s->closures) ? arrlast(s->closures) : s->root;
    if (local_handle(n) && hmgeti(rc->row, n) < 0) {
        int row = (int)hmlen(rc->row);
        hmput(rc->row, n, row);
        hmput(s->home, n, scope);
        /* A parameter's caller may own another handle. It supplies identity
         * for a task, never a last-handle proof. A var parameter aliases caller storage. */
        if (n->kind == IRON_NODE_PARAM) {
            const Iron_Param *param = (const Iron_Param *)n;
            if (param->is_var) hmput(rc->captured, n, 1);
            else if (s->task && scope == s->root && param->resolved_type->kind == IRON_TYPE_RC)
                site(s, n, n);
        }
    }
    const Iron_Node *owner = destination(parent, n);
    bool local = local_handle(owner);
    if (local && owner->kind != IRON_NODE_PARAM &&
        (n->kind == IRON_NODE_RC || (s->task && iron_loan_rc_factory(s->summaries, n))))
        site(s, n, owner);
    if (!s->task && n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)n;
        const Iron_Node *callee = iron_borrow_callee_of(s->summaries, n);
        const Iron_BorrowSummary *sum = iron_borrow_summary_of(s->summaries, callee);
        for (int i = 0; sum && !sum->has_self && call->arg_count == sum->param_count &&
                        i < call->arg_count; i++) {
            const Iron_Node *arg = call->args[i];
            const Iron_Node *id = arg;
            if (arg->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)arg)->op == IRON_OP_IMPLICIT_ADDRESS)
                id = ((const Iron_UnaryExpr *)arg)->operand;
            if (sum->params[i].releases && local_handle(binding(id)))
                hmput(rc->release_args, arg, id);
        }
    }
    if (n->kind == IRON_NODE_IDENT && local_handle(binding(n))) {
        const Iron_Node *d = binding(n);
        bool release = hmgeti(rc->release_args, n) >= 0 ||
                       (parent && hmget(rc->release_args, parent) == n);
        if (takes_weak(parent, n)) s->has_weak = true;
        int use = 0;
        bool held = !s->task && s->places && holder_store(s, n) &&
                    hmgeti(rc->row, (const Iron_Node *)n) < 0;
        if (held) {
            /* A copy into a place that keeps it to itself until the
             * aggregate goes out of scope, as a copy into a local would. */
            int row = (int)hmlen(rc->row);
            hmput(rc->row, (const Iron_Node *)n, row);
            hmput(rc->holders, (const Iron_Node *)n, 1);
            arrput(rc->copies, d);
            arrput(rc->copies, (const Iron_Node *)n);
            use = COPY;
        } else if (null_test(parent, n) || local ||
            (parent && parent->kind == IRON_NODE_ASSIGN &&
             ((const Iron_AssignStmt *)parent)->target == n))
            use = COPY;
        else if (parent && ((parent->kind == IRON_NODE_FIELD_ACCESS &&
                             ((const Iron_FieldAccess *)parent)->object == n) ||
                            (parent->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)parent)->object == n)))
            use = ACCESS;
        else if (release || takes_weak(parent, n))
            /* A weak handle keeps nothing alive. A strong handle made from
             * it later is not counted as a holder: the object may then be
             * reported released while that handle still keeps it, a
             * rejection on the safe side. */
            use = ARGUMENT;
        else if (parent && (parent->kind == IRON_NODE_CALL || parent->kind == IRON_NODE_METHOD_CALL) &&
                 iron_loan_rc_local_call(s->summaries, parent, n))
            /* A non-keeping call preserves the handle. Its summary says
             * what it may do, so it cannot establish a payload access;
             * a method called on the handle does reach the object, as
             * `self`. */
            use = parent->kind == IRON_NODE_METHOD_CALL &&
                          ((const Iron_MethodCallExpr *)parent)->object == n
                      ? ACCESS : ARGUMENT;
        if (!held && owner && local && use == COPY && owner != d) {
            arrput(rc->copies, d);
            arrput(rc->copies, owner);
        } else if (!held && (!use || owner)) {
            hmput(rc->copied, d, 1);
        }
        if (use) hmput(rc->use, (const Iron_Node *)n, use);
        /* A closure can read a cell after a later assignment, even when it
         * held another object at capture. The task under examination may
         * access the object, but may not move its handle elsewhere. */
        /* A task the task starts (#1263) is checked with it: its accesses
         * count as the task's own. */
        bool in_task = false;
        for (ptrdiff_t c = arrlen(s->closures) - 1; s->task && c >= 0; c--) {
            if (s->closures[c] == s->task) { in_task = true; break; }
            if (s->closures[c]->kind != IRON_NODE_SPAWN) break;
        }
        if (scope != s->root && hmget(s->home, d) != scope &&
            !(in_task && (use == ACCESS || use == ARGUMENT)) &&
            !reached_during_call(s, hmget(s->home, d)))
            hmput(rc->captured, d, 1);
        if (!release && parent && parent->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)parent)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
            hmput(rc->captured, d, 1);
    }
    arrput(s->parents, (const Iron_Node *)n);
    return true;
}

static void leave(Iron_Visitor *v, Iron_Node *n) {
    Scan *s = v->ctx;
    (void)arrpop(s->parents);
    if (n != s->root && closure(n)) (void)arrpop(s->closures);
}

static void dispose(void *data) {
    Iron_RcLocals *rc = data;
    hmfree(rc->release_args);
    hmfree(rc->row);
    hmfree(rc->site);
    hmfree(rc->captured);
    hmfree(rc->copied);
    hmfree(rc->holders);
    arrfree(rc->copies);
    hmfree(rc->use);
    arrfree(rc->owners);
}

Iron_RcLocals *iron_rc_locals(Iron_Node *root, const Iron_Node *task,
                              const Iron_BorrowSummaries *summaries,
                              const Iron_LocalPlaces *places, Iron_Arena *arena) {
    Iron_RcLocals *rc = BORROW_ARRAY(arena, Iron_RcLocals, 1);
    Scan s = { .rc = rc, .summaries = summaries, .places = places, .root = root, .task = task };
    Iron_Visitor v = { &s, visit, leave };
    iron_ast_walk(root, &v);
    /* A weak upgrade can keep the old allocation alive across a releasing
     * call. Without its identity, give up the last-holder proof. */
    if (s.has_weak) {
        for (ptrdiff_t i = 0; i < hmlen(rc->release_args); i++)
            hmput(rc->captured, binding(rc->release_args[i].value), 1);
        /* A strong handle made from a weak one is no holder in view. */
        for (ptrdiff_t i = 0; i < hmlen(rc->holders); i++)
            hmput(rc->captured, rc->holders[i].key, 1);
    }
    arrfree(s.parents);
    arrfree(s.closures);
    hmfree(s.home);
    hmfree(s.during_call);
    if (!iron_arena_on_free(arena, dispose, rc)) iron_oom_abort("borrow rc locals");
    if (hmlen(rc->row) >= INT_MAX || arrlenu(rc->owners) > INT_MAX)
        iron_oom_abort("borrow rc holder sets");
    rc->stride = (int)hmlen(rc->row) + 1;
    if (arrlenu(rc->owners) > (SIZE_MAX - sizeof(uint64_t)) / (size_t)rc->stride)
        iron_oom_abort("borrow rc holder sets");
    return rc;
}

int iron_rc_rows(const Iron_RcLocals *rc) { return rc ? (int)hmlen(rc->row) : 0; }
const Iron_Node *iron_rc_row_decl(const Iron_RcLocals *rc, int row) { return rc->row[row].key; }
int iron_rc_sites(const Iron_RcLocals *rc) { return rc ? (int)arrlen(rc->owners) : 0; }
const Iron_Node *iron_rc_owner(const Iron_RcLocals *rc, int i) { return rc->owners[i]; }
size_t iron_rc_bytes(const Iron_RcLocals *rc) {
    return rc ? (size_t)rc->stride * iron_rc_sites(rc) : 0;
}
void iron_rc_init(const Iron_RcLocals *rc, void *state) {
    memset(state, ABSENT, iron_rc_bytes(rc));
}
bool iron_rc_join(const Iron_RcLocals *rc, void *dst, const void *src) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    bool changed = false;
    size_t bytes = iron_rc_bytes(rc);
    for (size_t i = 0; i < bytes; i++) {
        unsigned char either = d[i] | s[i];
        if (either != d[i]) { d[i] = either; changed = true; }
    }
    return changed;
}

static int index_of(Index *map, const Iron_Node *key) {
    if (!map || !key) return -1;
    ptrdiff_t at = hmgeti(map, key);
    return at < 0 ? -1 : map[at].value;
}

int iron_rc_row(Iron_RcLocals *rc, const Iron_Node *d) { return rc ? index_of(rc->row, d) : -1; }

bool iron_rc_single(Iron_RcLocals *rc, int site) {
    /* Every local the handle is copied into, the owner's copies included,
     * keeps it to itself: the object dies with them. */
    const Iron_Node **seen = NULL;
    arrput(seen, iron_rc_owner(rc, site));
    bool single = true;
    for (ptrdiff_t i = 0; single && i < arrlen(seen); i++) {
        const Iron_Node *d = seen[i];
        if (index_of(rc->copied, d) >= 0 || index_of(rc->captured, d) >= 0) single = false;
        for (ptrdiff_t e = 0; single && e + 1 < arrlen(rc->copies); e += 2) {
            if (rc->copies[e] != d) continue;
            bool known = false;
            for (ptrdiff_t j = 0; j < arrlen(seen); j++) known |= seen[j] == rc->copies[e + 1];
            if (!known) arrput(seen, rc->copies[e + 1]);
        }
    }
    arrfree(seen);
    return single;
}
int iron_rc_site(Iron_RcLocals *rc, const Iron_Node *value) {
    return rc ? index_of(rc->site, value) : -1;
}

const Iron_Node *iron_rc_release_arg(Iron_RcLocals *rc, const Iron_Node *arg) {
    return rc && rc->release_args ? hmget(rc->release_args, arg) : NULL;
}

bool iron_rc_copy(Iron_RcLocals *rc, const Iron_Node *id) {
    return rc && index_of(rc->use, id) == COPY;
}

bool iron_rc_access(Iron_RcLocals *rc, const Iron_Node *id) {
    return rc && index_of(rc->use, id) == ACCESS;
}
void iron_rc_use(Iron_RcLocals *rc, void *state, const Iron_Node *id) {
    if (!rc || !id || id->kind != IRON_NODE_IDENT) return;
    int row = index_of(rc->row, binding(id));
    if (row < 0 || index_of(rc->use, id) >= 0) return;
    unsigned char *set = state;
    for (int i = 0; i < iron_rc_sites(rc); i++, set += rc->stride)
        if (set[row] & PRESENT) set[rc->stride - 1] = PRESENT;
}

bool iron_rc_holder(Iron_RcLocals *rc, const Iron_Node *store) {
    return rc && index_of(rc->holders, store) >= 0;
}

int iron_rc_identity(Iron_RcLocals *rc, void *state, const Iron_Node *d) {
    int row = rc ? index_of(rc->row, d) : -1;
    if (row < 0) return -1;
    unsigned char *set = state;
    for (int i = 0; i < iron_rc_sites(rc); i++, set += rc->stride)
        if (set[row] == PRESENT && set[rc->stride - 1] == ABSENT) return i;
    return -1;
}

bool iron_rc_may_same(Iron_RcLocals *rc, void *state, const Iron_Node *a, const Iron_Node *b) {
    int ra = rc ? index_of(rc->row, a) : -1, rb = rc ? index_of(rc->row, b) : -1;
    if (ra < 0 || rb < 0) return false;
    unsigned char *set = state;
    for (int i = 0; i < iron_rc_sites(rc); i++, set += rc->stride)
        if ((set[ra] & PRESENT) && (set[rb] & PRESENT)) return true;
    return false;
}

int iron_rc_bind(Iron_RcLocals *rc, void *state, const Iron_Node *d, const Iron_Node *value) {
    int row = rc ? index_of(rc->row, d) : -1;
    if (row < 0) return -1;
    int source = index_of(rc->row, binding(value));
    int fresh = index_of(rc->site, value);
    bool hidden = index_of(rc->captured, d) >= 0;
    unsigned char *set = state;
    int last = -1;
    for (int i = 0; i < iron_rc_sites(rc); i++, set += rc->stride) {
        /* A loop can allocate again at this same site. All its surviving
         * older instances cease to stand for the newly allocated object. */
        if (fresh == i) memset(set, ABSENT, rc->stride);
        unsigned char old = set[row];
        unsigned char next = fresh == i ? PRESENT : ABSENT;
        if (source >= 0) next = set[source];
        set[row] = next;
        if (hidden && (set[row] & PRESENT)) set[rc->stride - 1] = PRESENT;
        if (old == PRESENT && !memchr(set, PRESENT, rc->stride) &&
            !memchr(set, ABSENT | PRESENT, rc->stride)) last = i;
    }
    return last;
}
