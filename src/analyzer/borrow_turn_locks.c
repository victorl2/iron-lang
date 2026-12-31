/* borrow_turn_locks.c: where in a body a lock may order two threads that
 * both run it (#3811).
 *
 * Two turns of a parallel `for` run the same body. A write both make is a
 * race unless a lock orders them, and a lock orders them at a place of the
 * body only when a turn got there with it. Read off the tree, in the order
 * the code runs:
 *
 *   - a guard of a `Mutex`, or the write guard of an `RWLock`, is held from
 *     the statement that takes it to the end of its block when a binding
 *     holds it, else to the end of the statement. No guard is stored or
 *     returned (E0386), so a call never leaves one behind;
 *   - a lock made by hand (a channel, an atomic, foreign code, a flag in a
 *     `Mutex` that is asked in a loop) may be held from its first use on;
 *   - a use of a lock that is over orders nothing by itself, but what it
 *     read may decide whether the turn goes on: a place that only some runs
 *     come to is left alone after one;
 *   - with a lock made by hand anywhere in the body, so is every place that
 *     only some runs come to: the first turn may write, and then let the
 *     others go.
 *
 * A function value and a method nothing shows the body of are no lock: what
 * they could leave held is a lock made by hand that no line here shows. */
#include "analyzer/borrow_turn_locks.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_handles.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* ── What a type may hold ────────────────────────────────────────────────── */

static bool named_sync(const Iron_Type *t, const char *name) {
    return iron_sync_type(t) && strcmp(t->object.decl->name, name) == 0;
}

static unsigned kinds_in(Iron_MethodIndex *methods, const Iron_Type *t, const void ***seen, int depth);

static bool met(const void ***seen, const void *key) {
    for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
        if ((*seen)[i] == key) return true;
    arrput(*seen, key);
    return false;
}

static unsigned fields_kinds(Iron_MethodIndex *methods, const Iron_ObjectDecl *od,
                             const void ***seen, int depth) {
    unsigned k = 0;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f) k |= kinds_in(methods, f->resolved_type, seen, depth + 1);
    }
    return k;
}

/* Every value of the interface is an object of the program: what those
 * hold. */
static unsigned iface_kinds(Iron_MethodIndex *methods, const Iron_InterfaceDecl *d,
                            const void ***seen, int depth) {
    if (!methods || !d || !d->name || iron_stdlib_origin_classify(d->span.filename) != 0 ||
        iron_borrow_is_library_stub(d->span.filename))
        return IRON_LOCK_BY_HAND;
    if (met(seen, d)) return 0;
    int count = 0;
    unsigned k = 0;
    Iron_ObjectDecl **impls = iron_method_index_implementors(methods, d->name, &count);
    for (int i = 0; i < count; i++) {
        const Iron_ObjectDecl *od = impls[i];
        /* (a `patch` names its object, whose fields are elsewhere) */
        if (!od || od->is_patch || od->extends_name || od->generic_param_count > 0 ||
            iron_borrow_is_library_stub(od->span.filename))
            return k | IRON_LOCK_BY_HAND;
        k |= fields_kinds(methods, od, seen, depth);
    }
    return k;
}

static unsigned kinds_in(Iron_MethodIndex *methods, const Iron_Type *t, const void ***seen, int depth) {
    if (!t || depth > 32) return IRON_LOCK_BY_HAND;
    switch ((int)t->kind) {
        case IRON_TYPE_GENERIC_PARAM: return IRON_LOCK_BY_HAND;
        case IRON_TYPE_FUNC:      return IRON_LOCK_FUNCTION;
        case IRON_TYPE_INTERFACE: return iface_kinds(methods, t->interface.decl, seen, depth);
        case IRON_TYPE_PTR:       return kinds_in(methods, t->ptr.pointee, seen, depth + 1);
        case IRON_TYPE_VIEW:      return kinds_in(methods, t->view.elem, seen, depth + 1);
        case IRON_TYPE_RC:        return kinds_in(methods, t->rc.inner, seen, depth + 1);
        case IRON_TYPE_WEAK_RC:   return kinds_in(methods, t->weak_rc.inner, seen, depth + 1);
        case IRON_TYPE_NULLABLE:  return kinds_in(methods, t->nullable.inner, seen, depth + 1);
        case IRON_TYPE_ARRAY:     return kinds_in(methods, t->array.elem, seen, depth + 1);
        case IRON_TYPE_TUPLE: {
            unsigned k = 0;
            for (int i = 0; i < t->tuple.elem_count; i++)
                k |= kinds_in(methods, t->tuple.elem_types[i], seen, depth + 1);
            return k;
        }
        case IRON_TYPE_ENUM: {
            unsigned k = 0;
            if (!t->enu.decl || !t->enu.variant_payload_types || met(seen, t)) return 0;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int i = 0; ev && t->enu.variant_payload_types[v] && i < ev->payload_count; i++)
                    k |= kinds_in(methods, t->enu.variant_payload_types[v][i], seen, depth + 1);
            }
            return k;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return IRON_LOCK_BY_HAND;
            unsigned k = 0;
            if (iron_sync_type(t)) {
                if (!named_sync(t, "Mutex") && !named_sync(t, "RWLock") && !named_sync(t, "MutexGuard") &&
                    !named_sync(t, "RWReadGuard") && !named_sync(t, "RWWriteGuard"))
                    return IRON_LOCK_BY_HAND;
                k = IRON_LOCK_SCOPED;
            }
            if (t->object.elem) k |= kinds_in(methods, t->object.elem, seen, depth + 1);
            if (t->object.elem2) k |= kinds_in(methods, t->object.elem2, seen, depth + 1);
            return k & IRON_LOCK_SCOPED && iron_sync_type(t) ? k
                 : met(seen, od) ? k : k | fields_kinds(methods, od, seen, depth);
        }
        default:
            return ((int)t->kind >= (int)IRON_TYPE_INT && (int)t->kind <= (int)IRON_TYPE_STRING) ||
                   t->kind == IRON_TYPE_SIMD || t->kind == IRON_TYPE_VOID || t->kind == IRON_TYPE_NULL
                       ? 0 : IRON_LOCK_BY_HAND;
    }
}

unsigned iron_lock_kinds(Iron_MethodIndex *methods, const Iron_Type *t) {
    const void **seen = NULL;
    unsigned k = kinds_in(methods, t, &seen, 0);
    arrfree(seen);
    return k;
}

unsigned iron_lock_interface_kinds(Iron_MethodIndex *methods, const Iron_InterfaceDecl *d) {
    const void **seen = NULL;
    unsigned k = iface_kinds(methods, d, &seen, 0);
    arrfree(seen);
    return k;
}

Iron_MethodIndex *iron_lock_method_index(Iron_Program *program) {
    return iron_borrow_whole_program(program)
               ? iron_method_index_new(program->decls, program->decl_count) : NULL;
}

/* ── The uses of locks in a body ─────────────────────────────────────────── */

/* A use of a lock. The first time a run comes to a place, it is past the
 * use when the place is behind `first`, where its statement begins; a later
 * time, when it is behind `start`, which is the outermost loop around the
 * use when there is one: a loop comes back. */
typedef struct {
    const Iron_Node *node;        /* the call that makes it, or is given it */
    int  seq, first, start;
    bool by_hand;
    bool looped;      /* where a loop may wait for it */
    bool repeated;    /* in a loop of the body */
    bool param;       /* by a parameter: the caller knows what it was given */
} LockUse;

typedef struct {
    int start, end;
    const Iron_Node *lock;   /* the call that takes the guard */
    bool param;              /* of a lock the caller gave */
} Held;

/* Behind a `return`, a `break` or a `continue`: some runs have left. */
typedef struct { int from, to; bool leaves; } Left;

/* Whose the locks are that a binding of the body leads to. */
enum { FROM_BODY = 0, FROM_PARAM = 1, FROM_OUTSIDE = 2 };

typedef struct { int seq, binding; } Mention;

typedef struct {
    int  seq, end;
    bool some;        /* only some runs come here */
    bool later;       /* in a lambda or a deferred statement */
} Spot;

typedef struct {
    const Iron_Node *node;
    int  seq;
    bool loop, may_wait;
    int  hold_to_end; /* of a block: the first `held` that ends with it, -1 */
    int  left;        /* the exits met before this node */
    bool choice;      /* only some runs come below it */
} Frame;

struct Iron_LockPlaces {
    const Iron_BorrowSummaries *table;
    Iron_MethodIndex *methods;
    const Iron_Node  *decl;
    const Iron_Node  *body;
    bool              loop;
    bool              library;    /* the function is one of the standard library */
    Iron_Arena        arena;
    Iron_FlowBindings *inside;
    Iron_BlockReads  *reads;
    struct { const Iron_Node *key; Spot value; } *spots;
    struct { const Iron_Node *key; const Iron_Node *value; } *callees;   /* a name -> the call of it */
    const Iron_Node **lambdas;    /* outside the body, being read */
    Frame            *frames;
    LockUse          *uses;
    Held             *held;
    Left             *exits;
    Mention          *mentions;   /* of bindings of the body that lead to a lock */
    char             *whose;      /* by binding of the body: FROM_* */
    bool              grew;
    int               next, some, later;
    bool              given;      /* a function handed to code not in view */
};

static bool is_call(const Iron_Node *n) {
    return n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT;
}

static const Frame *statement_of(const Iron_LockPlaces *p) {
    for (ptrdiff_t i = arrlen(p->frames) - 1; i > 0; i--)
        if (p->frames[i - 1].node->kind == IRON_NODE_BLOCK) return &p->frames[i];
    return arrlen(p->frames) ? &p->frames[0] : NULL;
}

static const Frame *outer_loop(const Iron_LockPlaces *p) {
    for (ptrdiff_t i = 0; i < arrlen(p->frames); i++)
        if (p->frames[i].loop) return &p->frames[i];
    return NULL;
}

/* Where what happens here is behind the run, for good. */
static int behind_from(const Iron_LockPlaces *p) {
    const Frame *loop = outer_loop(p), *stmt = statement_of(p);
    return loop && (!stmt || loop->seq < stmt->seq) ? loop->seq : stmt ? stmt->seq : 0;
}

static void add_use(Iron_LockPlaces *p, const Iron_Node *n, bool by_hand, bool param) {
    const Frame *stmt = statement_of(p);
    /* A lock that is named as an argument is used by the call it is given
     * to, whose summary says how. */
    if (n->kind == IRON_NODE_IDENT) {
        for (ptrdiff_t i = arrlen(p->frames) - 1; i >= 0; i--)
            if (is_call(p->frames[i].node)) {
                n = p->frames[i].node;
                break;
            }
    }
    LockUse u = { .node = n, .seq = p->next - 1, .first = stmt ? stmt->seq : 0, .start = behind_from(p), .by_hand = by_hand,
                  .param = param, .repeated = outer_loop(p) != NULL };
    for (ptrdiff_t i = 0; i < arrlen(p->frames); i++) u.looped |= p->frames[i].may_wait;
    arrput(p->uses, u);
}

static void add_kinds(Iron_LockPlaces *p, const Iron_Node *n, unsigned kinds, bool param) {
    if (kinds & (IRON_LOCK_SCOPED | IRON_LOCK_BY_HAND))
        add_use(p, n, (kinds & IRON_LOCK_BY_HAND) != 0, param);
}

static bool holds_function(Iron_LockPlaces *p, const Iron_Node *call) {
    Iron_Node **args = NULL;
    int n = 0;
    if (call->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)call)->args;
        n = ((const Iron_CallExpr *)call)->arg_count;
    } else if (call->kind == IRON_NODE_METHOD_CALL) {
        args = ((const Iron_MethodCallExpr *)call)->args;
        n = ((const Iron_MethodCallExpr *)call)->arg_count;
    } else if (call->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)call)->args;
        n = ((const Iron_ConstructExpr *)call)->arg_count;
    }
    for (int i = 0; i < n; i++)
        if (args[i] && (iron_lock_kinds(p->methods, ((const Iron_ExprNode *)args[i])->resolved_type) &
                        IRON_LOCK_FUNCTION))
            return true;
    return false;
}

static bool names_library_global(const Iron_BorrowSummary *s) {
    for (int i = 0; i < s->written_global_count; i++)
        if (!s->written_globals[i].decl) return true;
    for (int i = 0; i < s->read_global_count; i++)
        if (!s->read_globals[i].decl) return true;
    for (int i = 0; i < s->changed_global_count; i++)
        if (!s->changed_globals[i].decl) return true;
    return false;
}

/* The function `callee` runs, or may run, at `n`. A declared summary says
 * what a library chose to say: only the standard library's is taken at its
 * word. */
static void add_callee(Iron_LockPlaces *p, const Iron_Node *n, const Iron_Node *callee) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(p->table, callee);
    if (!s) {
        add_use(p, n, true, false);
        return;
    }
    bool stdlib = iron_stdlib_origin_is_stub_file(callee->span.filename);
    /* (`AtomicInt` is built on the bare operations: what orders two threads
     * there is the object, which its type shows.) */
    bool foreign = iron_borrow_callee_foreign(s, callee) && !p->library;
    bool by_hand = s->incomplete || (s->declared && !stdlib) || foreign || s->calls_foreign ||
                   s->reads_globals || s->writes_globals || s->by_hand || names_library_global(s);
    if (by_hand || s->touches_guarded || s->handle_lock || s->shared_lock) add_use(p, n, by_hand, false);
    if ((s->runs_unknown || s->unfollowed_call) && holds_function(p, n)) p->given = true;
}

static bool visit(Iron_Visitor *v, Iron_Node *n);
static void post(Iron_Visitor *v, Iron_Node *n);

static void add_ident(Iron_LockPlaces *p, const Iron_Node *n) {
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    if (!sym || sym->sym_kind == IRON_SYM_TYPE) return;
    if (sym->sym_kind == IRON_SYM_FUNCTION) {
        if (sym->decl_node && hmgeti(p->callees, n) < 0) add_callee(p, n, sym->decl_node);
        return;
    }
    Iron_FlowBinding b = iron_flow_ident_binding(n);
    bool lambda = arrlen(p->lambdas) > 0;
    int inside = b.decl && !lambda ? iron_flow_binding_index(p->inside, b) : -1;
    if (inside >= 0) {
        const Iron_Type *it = ((const Iron_ExprNode *)n)->resolved_type;
        unsigned kinds = iron_lock_kinds(p->methods, it ? it : sym->type);
        if (!(kinds & (IRON_LOCK_SCOPED | IRON_LOCK_BY_HAND))) return;
        /* A name for what came from elsewhere is one more name of it. */
        int whose = p->whose[inside];
        Mention m = { p->next - 1, inside };
        arrput(p->mentions, m);
        if (whose != FROM_BODY) add_kinds(p, n, kinds, whose == FROM_PARAM);
        return;
    }
    const Iron_Node *d = sym->decl_node;
    bool global = d && ((d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
                        (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global));
    const Iron_Type *type = ((const Iron_ExprNode *)n)->resolved_type;
    add_kinds(p, n, iron_lock_kinds(p->methods, type ? type : sym->type),
              !global && !p->loop && !lambda);
    /* A function bound outside the body: what it runs is run here. */
    const Iron_Node *fn = iron_borrow_function_value(n);
    if (!fn) return;
    if (fn->kind == IRON_NODE_FUNC_DECL) {
        add_callee(p, n, fn);
    } else if (fn->kind == IRON_NODE_LAMBDA && ((const Iron_LambdaExpr *)fn)->body) {
        for (ptrdiff_t i = 0; i < arrlen(p->lambdas); i++)
            if (p->lambdas[i] == fn) return;
        ptrdiff_t before = arrlen(p->uses);
        int seq = p->next - 1;
        arrput(p->lambdas, fn);
        Iron_Visitor lv = { p, visit, post };
        iron_ast_walk(((const Iron_LambdaExpr *)fn)->body, &lv);
        (void)arrpop(p->lambdas);
        for (ptrdiff_t i = before; i < arrlen(p->uses); i++) {
            p->uses[i].by_hand |= p->uses[i].looped;
            p->uses[i].seq = seq;
        }
    }
}

static bool exclusive_guard(const Iron_Type *t) {
    return named_sync(t, "MutexGuard") || named_sync(t, "RWWriteGuard");
}

static void add_guard(Iron_LockPlaces *p, const Iron_Node *lock) {
    const Frame *stmt = statement_of(p);
    if (!stmt || arrlen(p->lambdas)) return;
    Held h = { stmt->seq, -1, lock, false };
    ptrdiff_t at = stmt - p->frames;
    const Iron_Node *s = stmt->node;
    const Iron_Type *kept = s->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)s)->declared_type
                          : s->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)s)->declared_type : NULL;
    if (kept && exclusive_guard(kept) && at > 0) {
        if (p->frames[at - 1].hold_to_end < 0) p->frames[at - 1].hold_to_end = (int)arrlen(p->held);
    } else if (s->kind == IRON_NODE_ASSIGN) {
        /* The guard a `var` has now: from here on, wherever that ends. */
        h.start = behind_from(p);
        h.end = INT_MAX;
    } else {
        /* To the end of the statement, closed in post(). What a loop goes
         * over is an expression of its own. */
        if (s->kind == IRON_NODE_FOR && at + 1 < arrlen(p->frames)) stmt = &p->frames[at + 1];
        h.start = stmt->seq;
        h.end = -2 - stmt->seq;
    }
    arrput(p->held, h);
}

/* Is what this loop goes over the same for every turn, and not empty as
 * far as a turn decides? A number written there, a `val` global; in the body
 * of the loop itself, a local from outside it too. */
typedef struct { const Iron_LockPlaces *p; bool same; } Same;

static bool same_visit(Iron_Visitor *v, Iron_Node *n) {
    Same *x = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_BINARY: case IRON_NODE_UNARY:
            break;
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
            x->same &= !iron_borrow_call_target(x->p->table, n) && mc->method && strcmp(mc->method, "len") == 0;
            break;
        }
        case IRON_NODE_CALL:
            x->same &= !iron_borrow_call_target(x->p->table, n) &&
                       !iron_borrow_call_runs_unknown(x->p->table, n, NULL);
            break;
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
            if (sym && sym->sym_kind == IRON_SYM_FUNCTION) break;
            Iron_FlowBinding b = iron_flow_ident_binding(n);
            const Iron_Node *d = b.decl;
            bool global = d && ((d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
                                (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global));
            if (!d && sym && !sym->decl_node) break;   /* `range` */
            /* (A `val` list cannot grow or shrink.) */
            const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
            if (global && d->kind == IRON_NODE_VAL_DECL && t &&
                (t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_INT))
                break;
            x->same &= x->p->loop && d && !global && d->kind != IRON_NODE_FOR &&
                       iron_flow_binding_index(x->p->inside, b) < 0;
            break;
        }
        default: x->same = false;
    }
    return x->same;
}

static bool each_turn_enters(const Iron_LockPlaces *p, const Iron_Node *loop) {
    Same x = { p, true };
    Iron_Visitor v = { &x, same_visit, NULL };
    iron_ast_walk(((const Iron_ForStmt *)loop)->iterable, &v);
    return x.same;
}

static bool is_choice(const Iron_Node *n) {
    switch ((int)n->kind) {
        case IRON_NODE_IF: case IRON_NODE_WHILE: case IRON_NODE_MATCH: case IRON_NODE_MATCH_EXPR:
            return true;
        case IRON_NODE_BINARY: {
            Iron_OpKind op = ((const Iron_BinaryExpr *)n)->op;
            return op == (Iron_OpKind)IRON_TOK_AND || op == (Iron_OpKind)IRON_TOK_OR;
        }
        default: return false;
    }
}

/* May a round of this loop be the last one because of what it read? */
typedef struct { int loops; bool leaves; } Leaves;

static bool leaves_visit(Iron_Visitor *v, Iron_Node *n) {
    Leaves *x = v->ctx;
    /* What a task or a lambda returns from is itself. */
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) return false;
    if (n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_WHILE) x->loops++;
    x->leaves |= n->kind == IRON_NODE_RETURN || (n->kind == IRON_NODE_BREAK && x->loops == 0);
    return true;
}

static void leaves_post(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_WHILE) ((Leaves *)v->ctx)->loops--;
}

static bool may_wait(const Iron_Node *n) {
    if (n->kind == IRON_NODE_WHILE) return true;
    if (n->kind != IRON_NODE_FOR) return false;
    Leaves x = { 0, false };
    Iron_Visitor v = { &x, leaves_visit, leaves_post };
    iron_ast_walk(((const Iron_ForStmt *)n)->body, &v);
    return x.leaves;
}

static bool visit(Iron_Visitor *v, Iron_Node *n) {
    Iron_LockPlaces *p = v->ctx;
    int seq = p->next++;
    bool lambda = arrlen(p->lambdas) > 0;
    Frame f = { .node = n, .seq = seq, .hold_to_end = -1, .left = (int)arrlen(p->exits),
                .choice = is_choice(n) || (n->kind == IRON_NODE_FOR && !each_turn_enters(p, n)),
                .loop = n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_WHILE };
    f.may_wait = f.loop && may_wait(n);
    arrput(p->frames, f);
    if (!lambda) {
        Spot s = { seq, seq, p->some > 0, p->later > 0 };
        hmput(p->spots, (const Iron_Node *)n, s);
    }
    if (f.choice) p->some++;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_DEFER) p->later++;

    iron_borrow_blocks_note(p->table, n, &p->reads);
    if (iron_borrow_operand_any_blocks()) {
        const Iron_Node **blocks = NULL;
        iron_borrow_shown_blocks_at(n, p->reads, &blocks);
        for (int i = 0; i < (int)arrlen(blocks); i++)
            if (blocks[i] != p->decl) add_callee(p, n, blocks[i]);
        arrfree(blocks);
    }
    switch ((int)n->kind) {
        case IRON_NODE_RETURN: case IRON_NODE_BREAK: case IRON_NODE_CONTINUE:
            if (!lambda && !p->later) {
                Left l = { behind_from(p), INT_MAX, n->kind == IRON_NODE_RETURN };
                arrput(p->exits, l);
            }
            break;
        case IRON_NODE_IDENT:
            add_ident(p, n);
            break;
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT: {
            const Iron_Node *callee = iron_borrow_call_target(p->table, n);
            const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
            if (n->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)n)->callee)
                hmput(p->callees, (const Iron_Node *)((const Iron_CallExpr *)n)->callee, (const Iron_Node *)n);
            if (exclusive_guard(t)) add_guard(p, n);
            if (callee) {
                add_callee(p, n, callee);
            } else if (iron_borrow_call_runs_unknown(p->table, n, NULL)) {
                /* What it gives may be a lock that others have too. */
                if (t) add_kinds(p, n, iron_lock_kinds(p->methods, t), false);
                if (holds_function(p, n)) p->given = true;
            } else if (n->kind == IRON_NODE_METHOD_CALL) {
                /* No one method: the one that runs is not in view. */
                const Iron_Node *recv = ((const Iron_MethodCallExpr *)n)->object;
                const Iron_Type *rt = recv ? ((const Iron_ExprNode *)recv)->resolved_type : NULL;
                while (rt && rt->kind == IRON_TYPE_NULLABLE) rt = rt->nullable.inner;
                /* (`copy()` of an interface value runs the `copy` blocks of the
                 * implementors, which are asked above.) */
                bool copy = ((const Iron_MethodCallExpr *)n)->is_builtin_copy && rt &&
                            rt->kind == IRON_TYPE_INTERFACE;
                if (!copy && (!rt || rt->kind == IRON_TYPE_INTERFACE || rt->kind == IRON_TYPE_GENERIC_PARAM))
                    add_use(p, n, true, false);
            }
            break;
        }
        default: break;
    }
    return true;
}

static void comes_from(Iron_LockPlaces *p, int binding, int whose) {
    if (binding < 0 || p->whose[binding] >= whose) return;
    p->whose[binding] = (char)whose;
    p->grew = true;
}

/* Whose the locks are that the nodes from `seq` to `end` name. */
static int whose_in(const Iron_LockPlaces *p, int seq, int end) {
    int whose = FROM_BODY;
    for (ptrdiff_t i = arrlen(p->uses) - 1; i >= 0 && whose < FROM_OUTSIDE; i--)
        if (p->uses[i].seq >= seq && p->uses[i].seq <= end)
            whose = p->uses[i].param ? FROM_PARAM : FROM_OUTSIDE;
    return whose;
}

/* The binding stands for what the nodes from `seq` to `end` name: each
 * leads to the locks the others lead to, those put under one of them later
 * too. */
static void one_with(Iron_LockPlaces *p, Iron_FlowBinding b, int seq, int end) {
    int binding = iron_flow_binding_index(p->inside, b);
    if (binding < 0) return;
    comes_from(p, binding, whose_in(p, seq, end));
    for (ptrdiff_t i = arrlen(p->mentions) - 1; i >= 0; i--)
        if (p->mentions[i].seq >= seq && p->mentions[i].seq <= end)
            comes_from(p, p->mentions[i].binding, p->whose[binding]);
}

/* The node `n` is read: a binding it gives a value, or lets a call put one
 * under, leads to the locks that value leads to. */
static void settle(Iron_LockPlaces *p, const Iron_Node *n, int seq, int end) {
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *d = (const Iron_ValDecl *)n;
            for (int i = 0; i < d->binding_count; i++)
                one_with(p, (Iron_FlowBinding){ n, d->binding_names[i] }, seq, end);
            if (d->binding_count == 0) one_with(p, (Iron_FlowBinding){ n, d->name }, seq, end);
            return;
        }
        case IRON_NODE_VAR_DECL:
            one_with(p, (Iron_FlowBinding){ n, ((const Iron_VarDecl *)n)->name }, seq, end);
            return;
        case IRON_NODE_FOR: {
            const Iron_ForStmt *f = (const Iron_ForStmt *)n;
            ptrdiff_t at = f->iterable ? hmgeti(p->spots, (const Iron_Node *)f->iterable) : -1;
            if (at < 0) return;
            Spot over = p->spots[at].value;
            one_with(p, (Iron_FlowBinding){ n, f->var_name }, over.seq, over.end);
            if (f->var_name2) one_with(p, (Iron_FlowBinding){ n, f->var_name2 }, over.seq, over.end);
            return;
        }
        case IRON_NODE_MATCH: {
            /* What an arm binds is a part of the subject. */
            const Iron_Node *subject = ((const Iron_MatchStmt *)n)->subject;
            ptrdiff_t at = subject ? hmgeti(p->spots, subject) : -1;
            if (at < 0) return;
            Spot of = p->spots[at].value;
            for (int i = 0; i < iron_flow_binding_count(p->inside); i++) {
                Iron_FlowBinding b = iron_flow_binding_at(p->inside, i);
                ptrdiff_t d = b.decl && b.decl->kind == IRON_NODE_PATTERN ? hmgeti(p->spots, b.decl) : -1;
                if (d >= 0 && p->spots[d].value.seq > seq) one_with(p, b, of.seq, of.end);
            }
            return;
        }
        case IRON_NODE_ASSIGN: case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT: {
            int whose = whose_in(p, seq, end);
            for (ptrdiff_t i = arrlen(p->mentions) - 1; whose && i >= 0 && p->mentions[i].seq >= seq; i--)
                comes_from(p, p->mentions[i].binding, whose);
            for (ptrdiff_t i = arrlen(p->held) - 1; i >= 0; i--) {
                if (p->held[i].lock != n) continue;
                p->held[i].param = whose == FROM_PARAM;
                if (whose == FROM_BODY) p->held[i].lock = NULL;   /* a lock of the turn's own */
            }
            return;
        }
        default: return;
    }
}

/* Whoever runs a lambda gives it its values: a lock of any that the body
 * leads to, or one from code not in view. */
static void settle_lambdas(Iron_LockPlaces *p) {
    int whose = p->given ? FROM_OUTSIDE : whose_in(p, 0, p->next);
    for (int i = 0; whose && i < iron_flow_binding_count(p->inside); i++) {
        const Iron_Node *d = iron_flow_binding_at(p->inside, i).decl;
        if (d && d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL &&
            d->kind != IRON_NODE_FOR && d->kind != IRON_NODE_PATTERN)
            comes_from(p, i, whose);
    }
}

static void post(Iron_Visitor *v, Iron_Node *n) {
    Iron_LockPlaces *p = v->ctx;
    Frame f = arrpop(p->frames);
    int end = p->next - 1;
    if (f.choice) p->some--;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_DEFER) p->later--;
    /* A `break` leaves its own loop, and a `return` the task it is in. */
    /* What a `return` gives is worked out before it leaves. */
    if (n->kind == IRON_NODE_RETURN && f.left < arrlen(p->exits) && !outer_loop(p))
        p->exits[f.left].from = end + 1;
    for (ptrdiff_t i = f.left; i < arrlen(p->exits); i++)
        if (p->exits[i].to == INT_MAX &&
            (n->kind == IRON_NODE_SPAWN || (f.loop && !p->exits[i].leaves)))
            p->exits[i].to = end;
    if (!arrlen(p->lambdas)) settle(p, n, f.seq, end);
    ptrdiff_t at = hmgeti(p->spots, (const Iron_Node *)n);
    if (at >= 0 && p->spots[at].value.seq == f.seq) p->spots[at].value.end = end;
    for (ptrdiff_t i = arrlen(p->held) - 1; i >= 0; i--) {
        if (p->held[i].end == -2 - f.seq) p->held[i].end = end;
        else if (p->held[i].end == -1 && f.hold_to_end >= 0 && i >= f.hold_to_end) p->held[i].end = end;
    }
}

Iron_LockPlaces *iron_lock_places(const Iron_BorrowSummaries *table, Iron_MethodIndex *methods,
                                  const Iron_Node *decl, Iron_Node *body, bool loop) {
    Iron_LockPlaces *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->table = table;
    p->methods = methods;
    p->decl = decl;
    p->body = body;
    p->loop = loop;
    p->library = !loop && decl && iron_stdlib_origin_is_stub_file(decl->span.filename);
    p->arena = iron_arena_create(4096);
    p->inside = iron_flow_bindings(body, &p->arena);
    p->whose = iron_arena_alloc(&p->arena, (size_t)iron_flow_binding_count(p->inside) + 1, 1);
    memset(p->whose, 0, (size_t)iron_flow_binding_count(p->inside) + 1);
    /* Again while a binding turned out to lead to a lock from elsewhere:
     * each time one does for good. */
    do {
        p->grew = false;
        p->next = p->some = p->later = 0;
        arrsetlen(p->uses, 0);
        arrsetlen(p->held, 0);
        arrsetlen(p->exits, 0);
        arrsetlen(p->mentions, 0);
        Iron_Visitor v = { p, visit, post };
        iron_ast_walk(body, &v);
        settle_lambdas(p);
    } while (p->grew);
    for (ptrdiff_t i = 0; i < arrlen(p->uses); i++)
        if (p->uses[i].looped) p->uses[i].by_hand = true;
    return p;
}

void iron_lock_places_free(Iron_LockPlaces *p) {
    if (!p) return;
    hmfree(p->reads);
    hmfree(p->spots);
    hmfree(p->callees);
    arrfree(p->lambdas);
    arrfree(p->frames);
    arrfree(p->uses);
    arrfree(p->held);
    arrfree(p->exits);
    arrfree(p->mentions);
    iron_arena_free(&p->arena);
    free(p);
}

bool iron_lock_places_any(const Iron_LockPlaces *p) {
    return !p || arrlen(p->uses) > 0;
}

bool iron_lock_places_by_hand(const Iron_LockPlaces *p) {
    for (ptrdiff_t i = 0; p && i < arrlen(p->uses); i++)
        if (p->uses[i].by_hand) return true;
    return !p;
}

/* `own`: the parameters lead to no lock another thread can reach. */
static unsigned open_at(const Iron_LockPlaces *p, const Spot *s, const Iron_Node *at, unsigned bits,
                        bool own) {
    bool any = false, any_by_hand = false, behind = false, given = false;
    bool first_by_hand = false;
    for (ptrdiff_t i = 0; i < arrlen(p->uses); i++) {
        const LockUse *u = &p->uses[i];
        if (own && u->param) continue;
        any = true;
        any_by_hand |= u->by_hand;
        if (!s) continue;
        /* What the call at `at` does itself is in its bits. */
        bool itself = u->node == at;
        if (u->seq != s->seq && u->seq >= s->seq && u->seq <= s->end) given = true;
        first_by_hand |= u->by_hand && !itself && u->first <= s->seq;
        if (u->start > s->seq || (itself && !u->repeated)) continue;
        behind = true;
    }
    /* A call that is given no lock is judged as one of a function whose
     * parameters lead to none. */
    bits = given ? bits & 3u : bits | (bits >> 2);
    bits &= 3u;
    if (!s || s->later) return any || p->given ? 0 : bits & IRON_OPEN;
    if (first_by_hand) return 0;
    for (ptrdiff_t i = 0; i < arrlen(p->held); i++)
        if (p->held[i].lock && !(own && p->held[i].param) && p->held[i].start <= s->seq &&
            s->seq <= p->held[i].end)
            return 0;
    bool some = s->some;
    for (ptrdiff_t i = 0; !some && i < arrlen(p->exits); i++)
        some = p->exits[i].from <= s->seq && s->seq <= p->exits[i].to;
    if (!some && (bits & IRON_OPEN_ALWAYS)) return IRON_OPEN | IRON_OPEN_ALWAYS;
    return behind || any_by_hand ? 0 : bits & IRON_OPEN;
}

static unsigned open_both(const Iron_LockPlaces *p, const Spot *s, const Iron_Node *at, unsigned bits) {
    if (!p) return 0;
    return open_at(p, s, at, bits, false) | IRON_OPEN_OWN(open_at(p, s, at, bits, true));
}

unsigned iron_lock_places_open(const Iron_LockPlaces *p, const Iron_Node *at, unsigned bits) {
    if (!p) return 0;
    ptrdiff_t call = hmgeti(((Iron_LockPlaces *)p)->callees, at);
    if (call >= 0) at = p->callees[call].value;
    ptrdiff_t i = hmgeti(((Iron_LockPlaces *)p)->spots, at);
    return open_both(p, i >= 0 ? &p->spots[i].value : NULL, at, bits);
}

unsigned iron_lock_places_open_later(const Iron_LockPlaces *p, unsigned bits) {
    return open_both(p, NULL, NULL, bits);
}

unsigned iron_lock_places_open_block(const Iron_LockPlaces *p, const Iron_Node *at,
                                     const Iron_BlockReads *reads, const Iron_Node *block,
                                     unsigned bits) {
    Iron_CopyTime when = iron_borrow_copy_time(at, reads, block);
    if (when == IRON_COPY_NOT_SHOWN) return iron_lock_places_open_later(p, bits);
    if (when == IRON_COPY_MAYBE_HERE) bits &= ~(IRON_OPEN_ALWAYS | IRON_OPEN_OWN(IRON_OPEN_ALWAYS));
    return iron_lock_places_open(p, at, bits);
}

/* ── The facts of a summary ──────────────────────────────────────────────── */

bool iron_lock_uses_infer(const Iron_Node *decl, Iron_Node *body, const Iron_BorrowSummaries *table,
                          Iron_MethodIndex *methods, Iron_BorrowSummary *own) {
    if (own->locks && own->by_hand && own->shared_lock) return false;
    Iron_LockPlaces *p = iron_lock_places(table, methods, decl, body, false);
    bool locks = iron_lock_places_any(p), by_hand = !p, shared = !p;
    /* A channel or an atomic it was given is the caller's to see. */
    for (ptrdiff_t i = 0; p && i < arrlen(p->uses); i++) {
        by_hand |= p->uses[i].by_hand && (!p->uses[i].param || p->uses[i].looped);
        shared |= !p->uses[i].param;
    }
    iron_lock_places_free(p);
    bool grew = (locks && !own->locks) || (by_hand && !own->by_hand) || (shared && !own->shared_lock);
    own->locks |= locks;
    own->by_hand |= by_hand;
    own->shared_lock |= shared;
    return grew;
}

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_LockPlaces *p;
    Iron_BorrowSummary *own;
    Iron_BlockReads *reads;
    const Iron_Node *at;
    const Iron_Node *decl;
    bool grew;
} OpenScan;

static bool mark_in(const Iron_BorrowGlobal *set, int count, const Iron_Node *decl, const char *name,
                    unsigned bits) {
    for (int i = 0; i < count; i++) {
        if (set[i].decl != decl || strcmp(set[i].name, name) != 0) continue;
        if (!(bits & ~(unsigned)set[i].open)) return false;
        /* The set is the summary's own, as in add_global(). */
        ((Iron_BorrowGlobal *)set)[i].open |= (uint8_t)bits;
        return true;
    }
    return false;
}

static void mark(OpenScan *x, const Iron_Node *decl, const char *name, bool write, unsigned bits) {
    if (!bits || !decl || !name) return;
    Iron_BorrowSummary *s = x->own;
    if (!write) {
        x->grew |= mark_in(s->read_globals, s->read_global_count, decl, name, bits);
        return;
    }
    x->grew |= mark_in(s->written_globals, s->written_global_count, decl, name, bits);
    x->grew |= mark_in(s->changed_globals, s->changed_global_count, decl, name, bits);
}

/* The call at `n` changes a place it is given: it may do so under a lock of
 * its own. */
static unsigned changes_open(const OpenScan *x, const Iron_Node *n) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(x->table, iron_borrow_call_target(x->table, n));
    return s && s->locks ? 0 : IRON_OPEN_ALL;
}

static void scan_write(void *ctx, const Iron_Node *global, const char *name) {
    OpenScan *x = ctx;
    mark(x, global, name, true, iron_lock_places_open(x->p, x->at, changes_open(x, x->at)));
}

static void scan_renamed(void *ctx, const Iron_Node *at, const Iron_Node *global, const char *name,
                         bool fixed) {
    (void)fixed;
    OpenScan *x = ctx;
    mark(x, global, name, true, iron_lock_places_open(x->p, at, changes_open(x, at)));
}

typedef enum { RUNS_THERE, RUNS_LATER, RUNS_AS_BLOCK } RunsWhen;

static void scan_callee(OpenScan *x, const Iron_Node *n, const Iron_Node *callee, RunsWhen when) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(x->table, callee);
    if (!s || s == x->own) return;
    for (int set = 0; set < 3; set++) {
        const Iron_BorrowGlobal *g = set == 0 ? s->written_globals : set == 1 ? s->changed_globals
                                                                              : s->read_globals;
        int count = set == 0 ? s->written_global_count : set == 1 ? s->changed_global_count
                                                                  : s->read_global_count;
        for (int i = 0; i < count; i++) {
            unsigned bits = s->declared ? IRON_OPEN_ALL : g[i].open;
            mark(x, g[i].decl, g[i].name, set != 2,
                 when == RUNS_LATER ? iron_lock_places_open_later(x->p, bits)
                 : when == RUNS_AS_BLOCK ? iron_lock_places_open_block(x->p, n, x->reads, callee, bits)
                                         : iron_lock_places_open(x->p, n, bits));
        }
    }
}

static bool scan_visit(Iron_Visitor *v, Iron_Node *n) {
    OpenScan *x = v->ctx;
    x->at = n;
    iron_borrow_global_writes_at(x->table, n, scan_write, x);
    iron_borrow_blocks_note(x->table, n, &x->reads);
    if (iron_borrow_operand_any_blocks()) {
        const Iron_Node **blocks = NULL;
        iron_borrow_shown_blocks_at(n, x->reads, &blocks);
        for (int i = 0; i < (int)arrlen(blocks); i++)
            if (blocks[i] != x->decl) scan_callee(x, n, blocks[i], RUNS_AS_BLOCK);
        arrfree(blocks);
    }
    if (is_call(n)) {
        scan_callee(x, n, iron_borrow_call_target(x->table, n), RUNS_THERE);
    } else if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node &&
            hmgeti(((Iron_LockPlaces *)x->p)->callees, (const Iron_Node *)n) < 0)
            scan_callee(x, n, sym->decl_node, RUNS_LATER);
        else if (sym && sym->sym_kind == IRON_SYM_VARIABLE)
            mark(x, sym->decl_node, sym->name, false, iron_lock_places_open(x->p, n, IRON_OPEN_ALL));
    }
    return true;
}

/* A function that uses no lock, itself or through what it calls, touches
 * every global of its lists with none. */
static bool mark_all(const Iron_BorrowGlobal *set, int count) {
    bool grew = false;
    for (int i = 0; i < count; i++)
        if ((set[i].open & (IRON_OPEN | IRON_OPEN_OWN(IRON_OPEN))) !=
            (IRON_OPEN | IRON_OPEN_OWN(IRON_OPEN))) {
            ((Iron_BorrowGlobal *)set)[i].open |= IRON_OPEN | IRON_OPEN_OWN(IRON_OPEN);
            grew = true;
        }
    return grew;
}

bool iron_lock_open_infer(const Iron_Node *decl, Iron_Node *body, const Iron_BorrowSummaries *table,
                          Iron_MethodIndex *methods, Iron_BorrowSummary *own) {
    if (own->incomplete || own->declared ||
        own->written_global_count + own->changed_global_count + own->read_global_count == 0)
        return false;
    OpenScan x = { .table = table, .own = own, .decl = decl,
                   .p = iron_lock_places(table, methods, decl, body, false) };
    if (!x.p) return false;
    if (!own->locks && !x.p->given) {
        x.grew |= mark_all(own->written_globals, own->written_global_count);
        x.grew |= mark_all(own->changed_globals, own->changed_global_count);
        x.grew |= mark_all(own->read_globals, own->read_global_count);
    }
    Iron_Visitor v = { &x, scan_visit, NULL };
    iron_ast_walk(body, &v);
    if (own->changed_global_count) iron_borrow_handle_writes(decl, table, scan_renamed, &x);
    hmfree(x.reads);
    iron_lock_places_free((Iron_LockPlaces *)x.p);
    return x.grew;
}

bool iron_lock_facts_join(Iron_BorrowSummary *dst, const Iron_BorrowSummary *src) {
    if (!dst || !src || dst == src) return false;
    OpenScan x = { .own = dst, .grew = (src->locks && !dst->locks) || (src->by_hand && !dst->by_hand) ||
                              (src->shared_lock && !dst->shared_lock) };
    dst->locks |= src->locks;
    dst->by_hand |= src->by_hand;
    dst->shared_lock |= src->shared_lock;
    for (int i = 0; i < src->written_global_count; i++)
        x.grew |= mark_in(dst->written_globals, dst->written_global_count, src->written_globals[i].decl,
                          src->written_globals[i].name, src->written_globals[i].open);
    for (int i = 0; i < src->changed_global_count; i++)
        x.grew |= mark_in(dst->changed_globals, dst->changed_global_count, src->changed_globals[i].decl,
                          src->changed_globals[i].name, src->changed_globals[i].open);
    for (int i = 0; i < src->read_global_count; i++)
        x.grew |= mark_in(dst->read_globals, dst->read_global_count, src->read_globals[i].decl,
                          src->read_globals[i].name, src->read_globals[i].open);
    return x.grew;
}
