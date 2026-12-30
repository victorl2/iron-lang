/* B7: what may cross a thread boundary
 * (docs/plans/2026-12-05-borrow-checker-design.md, "Threads").
 *
 * A task is the body of a `spawn` or of a parallel `for`. Three checks:
 *
 *   E0379  a value the task captures, or a value sent on a channel, must be
 *          sendable; and a captured `var` may not be written by one thread
 *          while the other may use it.
 *   E0380  a task may not write a global, or read one that some function
 *          writes, unless the global is itself a lock, a channel or an
 *          atomic.
 *
 * Sendable is a property of the type, computed from its fields. A checked
 * pointer and a view point into storage another thread owns. An `rc`
 * handle shares one object between threads with nothing ordering their
 * writes (the count itself is atomic, runtime/iron_rc.c), so it is sendable
 * when the object cannot be written at all: every field a `val`, all the
 * way down. `Mutex`, `RWLock`, `Channel`, `Arena`, `Pool` and the atomic
 * types are what tasks share on purpose, and a `Mutex` or `RWLock` guards
 * what it holds and everything that reaches through `shared` and `weak`
 * handles (the guard rule keeps those handles in the lock, #1299, #1324).
 *
 * The type alone would reject programs that are correct, so three cases
 * also look at when the task runs. The flow engine opens the window at a spawn
 * and closes it when the matching await runs on that path, unless the task
 * may leave another task running (task_unended):
 *
 *   - a read-only pointer is let through when the task is a spawn that
 *     is surely awaited (not in a parallel `for`: it waits for its body,
 *     and its turns run beside each other, #2329);
 *   - a handle to an object that can be written is reported only when the
 *     code around the spawn uses the same binding inside the window, and a
 *     handle sent on a channel only when the sender uses its binding again;
 *   - a captured `var` is reported when one thread writes it and the other
 *     uses it inside the window.
 *
 * Strong handles held directly in locals follow the holder sets in
 * borrow_rc.c. For a handle sent on a channel or carried in an aggregate,
 * a second binding made by name is followed if neither is reassigned. What the
 * type does not show is left alone: a closure (its captures are not in its
 * type) and an interface value (its implementors are not known here)
 * count as sendable here and are followed by the hidden-reach table. A
 * generic function is checked once per instantiation, where a value of a
 * type parameter has the type it was given (#1323); a template that is
 * never instantiated is never run.
 *
 * A call made by a task is read through the callee's summary, which lists
 * the globals it may write and may read, itself or through its callees.
 *
 * The capture sets come from capture.c, and which captures must be awaited
 * (lists, `nocopy` values: E0328, E0286) stays with the passes that already
 * check it. The flow engine follows the window from the spawn to its await. */

#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_runs.h"
#include "analyzer/borrow_sent_turns.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_lent.h"
#include "analyzer/borrow_loans.h"
#include "analyzer/channel_methods.h"
#include "analyzer/borrow_rc.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/concurrency.h"
#include "analyzer/intrinsics.h"
#include "analyzer/list_ownership.h"
#include "analyzer/method_index.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/borrow_handles.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <limits.h>
#include <string.h>

/* ── Sendable ────────────────────────────────────────────────────────────── */

typedef struct { const Iron_Node *key; int value; } NodeSet;

typedef struct {
    const Iron_Node *key;     /* the global (global_key) */
    Iron_Span        span;    /* where it is written */
    const char      *writer;  /* the function that writes it */
} GlobalWrite;

typedef struct { const Iron_Node *key; GlobalWrite value; } WriteMap;

/* A lock global. `as` is what names it as the lock of a callee's access:
 * its declaration, or for a name of a destructuring a declaration of that
 * name alone, made here (lock_global_node). */
typedef struct {
    const Iron_Node *decl;
    const char      *name;
    const Iron_Node *as;
    /* The lock is inside an interface or a function value it holds: no
     * summary says who uses it (uses_lock_global). */
    bool             hidden;
} LockGlobal;

struct BoundDone { const Iron_Node *lambda; const Iron_Node *task; bool called; };

/* What a turn of a parallel `for` does to a global through code that is
 * not a statement of the body: an error on every build when nothing could
 * order the turns (#2325, turn_globals). */
typedef struct {
    const Iron_Node *key;         /* the global (global_key) */
    Iron_Span        span, related;
    const char      *msg, *label, *related_label, *help;
} TurnFinding;

typedef struct { const Iron_Node *key; Iron_Span value; } SpanMap;

/* A write of the object of a global under another name. */
typedef struct { const Iron_Node *global; const char *name; } RenamedWrite;

typedef struct TurnPass {
    const Iron_Node *loop;
    /* A lock could order the turns: the loop stays with the checked modes. */
    bool             ordered;
    /* The reading asks only whether code the turns run may reach a global
     * whose own element they write (own_element_globals): a lock settles
     * nothing there, and `ordered` is set by code that is not in view. */
    bool             reach_only;
    struct Iron_FlowBindings *inside;   /* the bindings declared in the body */
    SpanMap         *own;         /* global -> where a turn writes its own element of it */
    TurnFinding     *found;       /* stb_ds */
} TurnPass;

/* A type with an object that a lock holds and something else may lead to,
 * and the declaration that puts it there: with a guard's `set`, or by making
 * the lock (stores_mixed). */
typedef struct { const void *type; const Iron_Node *decl; bool set; } MixedAt;

typedef struct {
    Iron_BorrowFunc            *fn;
    Iron_Program               *program;
    const Iron_BorrowSummaries *summaries;
    Iron_Arena                 *arena;
    Iron_DiagList              *diags;
    /* The tasks around the node being visited, innermost last, and the
     * blocks around it. */
    Iron_Node **tasks;
    /* Lambdas around the node, and how many there were when each task
     * began: a call in a lambda the task only builds is not made by it. */
    int        lambdas;
    int       *task_lambdas;
    Iron_Node **scopes;
    /* Local declaration -> the innermost spawn, lambda or parallel `for`
     * it is declared in, built once per context by build_homes(). */
    struct { const Iron_Node *key; Iron_Node *value; } *decl_home;
    bool       homes_built;
    const _Atomic bool *cancel;

    WriteMap  *written;        /* globals written after initialization */
    bool       written_built;
    NodeSet   *seen_idents;    /* identifiers an enclosing node reported on */
    NodeSet   *reported;       /* one report per global or binding */
    /* While a shared handle is looked for: the other bindings that hold
     * it (their declarations). */
    const Iron_Node **also;
    const Iron_Node **rc_also;   /* the same for a `shared` capture's window */
    NodeSet   *unended;        /* spawn -> its await does not end its window */
    struct { const Iron_Node *key; const Iron_Node *value; } *if_of;  /* block -> its `if` */
    bool       if_built;
    /* Lock globals of the program whose contents hold a handle (their
     * declarations), found once. */
    LockGlobal *lock_globals;
    bool       lock_globals_built;
    /* The objects that more than one lock, or a name outside one, may lead
     * to (lone_object), found once. */
    const void **mixed;
    MixedAt   *mixed_at;       /* stb_ds: and where (construction_mixes) */
    bool       mixed_any, mixed_built;
    int        read_depth;     /* iron_borrow_param_only_read in progress */
    bool       blocks;         /* the program has `drop` or `copy` blocks */
    Iron_BlockReads *block_reads; /* expressions that only look into a value */
    /* Lambda -> the innermost task it is written in, and the lambdas bound
     * to a `val` whose bodies are being read for a task that names the
     * `val` (#1763). */
    struct { const Iron_Node *key; const Iron_Node *value; } *lambda_task;
    const Iron_Node **bound_active;
    /* The readings made: the lambda, the task, and whether the task was
     * taken to call it. */
    struct BoundDone *bound_done;
    /* The names a call in a task calls, and whether the function value
     * being read is only named: it need not run on the task's thread. */
    NodeSet   *called_idents;
    int        only_named;
    /* The program's methods by type, built when an interface method with
     * no tier is called on a local (iface_call_mutates). */
    Iron_MethodIndex *methods;
    NodeSet   *promises;       /* values made `threadsafe func` in this function */
    /* Assignment or call -> the globals it writes under another name
     * (borrow_handles.c), built when a task's own body is read. */
    struct { const Iron_Node *key; RenamedWrite *value; } *renamed;
    bool       renamed_built;
    /* The parallel `for` whose turns are being read for what they do to
     * globals in every build, NULL outside that reading (#2325). */
    TurnPass  *turn;
    NodeSet   *turn_reported;  /* one such report per global */
    /* The globals of which the turns of the parallel `for` being read only
     * use what is theirs (#3284), and where the program may give a global
     * another name (collect_aliased). */
    NodeSet   *turn_owned;
    SpanMap   *turn_named_twice;  /* the same, but for another name of it: where */
    SpanMap   *aliased;
    bool       aliased_built;
    const void *holder_hit;    /* the HolderUse a holder window matched */
    /* A handle read out of a container made in the statement before it:
     * the initializer -> the name the container was given (#2553). */
    struct { const Iron_Node *key; const Iron_Node *value; } *sources;
    bool       sources_built;
    /* While such a handle's window is followed: the names of its object
     * that only reach a plain field the task does not touch. */
    NodeSet   *apart;
    NodeSet   *callee_names;   /* identifiers that name what a call calls */
    const char *own_name;      /* own_root asks about the objects of this type */
    bool        own_locks;     /* own_under_lock: a new lock around new values is new */
    /* The answers of deep_root so far: each is a walk of the function, asked
     * again for every access in every window. */
    struct { struct RootKey { const void *sym, *start, *name; } key; int value; } *roots;
    const char *holder_starter; /* how the starter reached it, when that is the unknown side */
    /* The runs of `drop` and `copy` blocks in the function (borrow_runs.c),
     * read when the first is asked for, and what each block touches. */
    bool       runs, runs_asked;
    struct { const Iron_Node *key; struct CallAccess *value; } *block_touches;
    const Iron_Node **blocks_open;   /* stb_ds: the blocks being read */
    struct { const Iron_Symbol *key; bool value; } *stays_here;   /* channel_stays_here */
    struct { const Iron_Symbol *key; bool value; } *only_new;     /* holds_only_new */
    struct { const Iron_Node *key; bool value; } *repeats;        /* runs_again: the sends in a loop or a lambda */
    bool repeats_known, sent_asked;
    int sent_steps;   /* what is left for iron_borrow_sent_turns */
    /* No two turns send one object here: the send, reached again, is no use of
     * what it sent, and neither is the name it sends. */
    const Iron_Node *apart_send, *apart_arg, *refilled_send;
    /* The local that the send names is given new objects alone and keeps each to
     * itself: `ch.send(o)`, `o = shared Cell(i)`. The targets of those. */
    struct { const Iron_Node *key; bool value; } *refills_sent;
} Ctx;

/* The blocks that run at `n` (stb_ds, not the caller's). */
static const Iron_BlockRun *runs_of(Ctx *c, const Iron_Node *n) {
    if (!c->runs_asked) {
        c->runs_asked = true;
        c->runs = c->summaries && iron_borrow_runs_any(c->summaries);
        if (c->runs && c->fn && c->fn->decl) iron_borrow_runs_read(c->summaries, c->fn->decl);
    }
    return c->runs ? iron_borrow_runs_of(n) : NULL;
}

/* Everything a context may have built, lazily or not. */
static void ctx_release(Ctx *c) {
    for (ptrdiff_t i = 0; i < hmlen(c->renamed); i++) arrfree(c->renamed[i].value);
    hmfree(c->renamed);
    hmfree(c->block_reads);
    hmfree(c->written);
    hmfree(c->seen_idents);
    hmfree(c->lambda_task);
    arrfree(c->bound_active);
    arrfree(c->bound_done);
    hmfree(c->called_idents);
    hmfree(c->callee_names);
    hmfree(c->roots);
    hmfree(c->sources);
    hmfree(c->apart);
    hmfree(c->reported);
    hmfree(c->turn_reported);
    hmfree(c->turn_owned);
    hmfree(c->turn_named_twice);
    hmfree(c->aliased);
    hmfree(c->promises);
    arrfree(c->tasks);
    arrfree(c->task_lambdas);
    arrfree(c->scopes);
    hmfree(c->decl_home);
    arrfree(c->also);
    arrfree(c->rc_also);
    hmfree(c->unended);
    hmfree(c->if_of);
    arrfree(c->lock_globals);
    arrfree(c->mixed);
    arrfree(c->mixed_at);
    iron_method_index_free(c->methods);
    for (ptrdiff_t i = 0; i < hmlen(c->block_touches); i++) arrfree(c->block_touches[i].value);
    hmfree(c->block_touches);
    arrfree(c->blocks_open);
    hmfree(c->stays_here);
    hmfree(c->only_new);
    hmfree(c->repeats);
    hmfree(c->refills_sent);
}

/* A `shared` handle to a lock, a channel or an atomic names that object:
 * its methods are the object's, called through the handle (#1405). */
static const Iron_Type *through_sync_handle(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_RC && iron_sync_handle_target(t->rc.inner)) return t->rc.inner;
    return t;
}

static bool is_named_object(const Iron_Type *t, const char *name) {
    t = through_sync_handle(t);
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, name) == 0;
}

static bool is_guard(const Iron_Type *t) {
    return is_named_object(t, "MutexGuard") || is_named_object(t, "RWWriteGuard") ||
           is_named_object(t, "RWReadGuard");
}

/* The value is a `func`, and its type is all that is held against it. */
static bool hidden_func_itself(const Iron_Type *t, const Iron_ThreadPart *part) {
    return t && t->kind == IRON_TYPE_FUNC && part->kind == IRON_THREAD_PART_HIDDEN && !part->depth;
}

static const char *part_hint(const Iron_ThreadPart *p) {
    switch (p->kind) {
        case IRON_THREAD_PART_RC:
        case IRON_THREAD_PART_WEAK:
            return "nothing orders the writes of the two threads: share it as "
                   "`Mutex(shared ...)`, or give the task a copy";
        case IRON_THREAD_PART_VIEW:
            return "a view borrows elements another thread owns: give the task a copy of them";
        case IRON_THREAD_PART_HIDDEN:
            return "the type does not show what such a value holds, and nothing orders the two "
                   "threads' uses of it: keep the state in a `Mutex` or an atomic the closure "
                   "captures, or declare the type `threadsafe`";
        case IRON_THREAD_PART_POINTER:
        case IRON_THREAD_PART_OPAQUE:
        case IRON_THREAD_PART_NONE:
        default:
            return "the pointer refers to storage another thread owns: give the task a copy "
                   "of the value, or share it as `shared` inside a `Mutex`";
    }
}

/* ── Reporting ───────────────────────────────────────────────────────────── */

static bool report_once(Ctx *c, const Iron_Node *key) {
    if (key && hmgeti(c->reported, key) >= 0) return false;
    if (key) hmput(c->reported, key, 1);
    return true;
}

static const char *task_name(const Iron_Node *task, char *buf, size_t n) {
    if (task->kind == IRON_NODE_SPAWN) {
        const Iron_SpawnStmt *s = (const Iron_SpawnStmt *)task;
        snprintf(buf, n, "task `%s`", s->name ? s->name : "?");
    } else if (task->kind == IRON_NODE_FOR) {
        snprintf(buf, n, "the parallel `for`");
    } else {
        /* A value made a `threadsafe func` (check_promise). */
        snprintf(buf, n, "a `threadsafe func` may run on any thread, and this one");
    }
    return buf;
}

/* The innermost thing being read is a value made a `threadsafe func`, not
 * a task (#2175). */
static bool in_promise(const Ctx *c) {
    const Iron_Node *task = c->tasks[arrlen(c->tasks) - 1];
    return task->kind != IRON_NODE_SPAWN && task->kind != IRON_NODE_FOR;
}

/* ── Globals ─────────────────────────────────────────────────────────────── */

/* The collection of a `get` or a `get_unchecked` that lends its result
 * where the collection keeps it (iron_ast_get_lends), NULL for any other
 * node. What such a call lends is a part of the collection, as `xs[i]`
 * is: a method that changes it writes the collection (#2410). A lookup
 * that hands out a copy is a call like any other. */
static const Iron_Node *lent_lookup_object(const Iron_Node *n) {
    return iron_ast_get_lends(n) ? ((const Iron_MethodCallExpr *)n)->object : NULL;
}

/* The root identifier of a place expression: `g`, `g.f`, `g[i].f`, and
 * what a `get` lends of one, `g.get(k).f`. */
static const Iron_Ident *place_root(const Iron_Node *n) {
    while (n) {
        switch ((int)n->kind) {
            case IRON_NODE_IDENT:        return (const Iron_Ident *)n;
            case IRON_NODE_FIELD_ACCESS: n = ((const Iron_FieldAccess *)n)->object; break;
            case IRON_NODE_INDEX:        n = ((const Iron_IndexExpr *)n)->object; break;
            case IRON_NODE_METHOD_CALL:  n = lent_lookup_object(n); break;
            default:                     return NULL;
        }
    }
    return NULL;
}

/* The declaration of the global `id` names, or NULL. */
static const Iron_Node *global_of(const Iron_Ident *id) {
    if (!id || !id->resolved_sym || id->resolved_sym->sym_kind != IRON_SYM_VARIABLE) return NULL;
    const Iron_Node *d = id->resolved_sym->decl_node;
    if (!d) return NULL;
    if (d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->is_global ? d : NULL;
    if (d->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)d)->is_global ? d : NULL;
    return NULL;
}

/* The position of the global `name` among the names of its declaration:
 * 0 for a declaration of one name, -1 when it does not declare it. A
 * destructuring `val (a, b) = e` is one declaration of several globals,
 * and each is a global of its own: its type, whether it is a lock and
 * who writes it are asked of the name, never of the declaration (#1722). */
static int global_index(const Iron_Node *g, const char *name) {
    if (!g || g->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)g)->binding_count == 0)
        return 0;
    const Iron_ValDecl *v = (const Iron_ValDecl *)g;
    for (int i = 0; name && i < v->binding_count; i++)
        if (v->binding_names[i] && strcmp(v->binding_names[i], name) == 0) return i;
    return -1;
}

static bool global_destructured(const Iron_Node *g) {
    return g && g->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)g)->binding_count > 0;
}

/* What tells one global from every other: its declaration, or its place
 * in the names of a destructuring one. Compared, never read. */
static const Iron_Node *global_key(const Iron_Node *g, const char *name) {
    if (!global_destructured(g)) return g;
    int i = global_index(g, name);
    return i < 0 ? g : (const Iron_Node *)(const void *)&((const Iron_ValDecl *)g)->binding_names[i];
}

/* A place given to a `var` parameter: the callee writes it back, and a
 * `take()` of an optional place is such a call (#1473, #2168). */
static bool is_var_argument(const Iron_Node *n) {
    if (!n) return false;
    if (n->kind == IRON_NODE_IDENT) return ((const Iron_Ident *)n)->is_var_arg;
    if (n->kind == IRON_NODE_FIELD_ACCESS) return ((const Iron_FieldAccess *)n)->is_var_arg;
    if (n->kind == IRON_NODE_INDEX) return ((const Iron_IndexExpr *)n)->is_var_arg;
    return false;
}

static bool is_handle(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
}

/* The place a statement or call writes, when that is certain from the node
 * alone: an assignment's target, or the receiver of a built-in method that
 * changes a list, a map, a set or a StringBuilder. A handle is not the
 * place such a method writes: that is the object it shares, which
 * call_accesses has. */
static const Iron_Node *written_place(const Iron_Node *node) {
    if (node->kind == IRON_NODE_ASSIGN) return ((const Iron_AssignStmt *)node)->target;
    if (node->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)node;
    const Iron_Type *t = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    return !is_handle(t) && iron_builtin_receiver_use(t, mc->method) == IRON_RECEIVER_CHANGED
               ? mc->object : NULL;
}

/* An assignment or receiver mutation, the receiver of a method that
 * changes or stores into it, and every place to which a var parameter is
 * written back. Use the same enumeration for the rule, the program-wide
 * writer index, and its cache key. */
typedef struct {
    const Iron_Node *decl;
    Iron_Node **params, **args;
    int first, count;
} CallArgs;

static CallArgs call_args(const Iron_BorrowSummaries *table, const Iron_Node *n) {
    CallArgs args = { 0 };
    const Iron_Node *d = iron_borrow_call_target(table, n);
    if (!d) return args;
    args.decl = d;
    int argc;
    if (n->kind == IRON_NODE_CALL) {
        args.args = ((const Iron_CallExpr *)n)->args;
        argc = ((const Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        args.args = ((const Iron_MethodCallExpr *)n)->args;
        argc = ((const Iron_MethodCallExpr *)n)->arg_count;
        /* `T.m(x, a)`: the first argument is the receiver. A static
         * method has none. */
        const Iron_Node *recv = iron_call_receiver(n, d);
        if (recv && recv != ((const Iron_MethodCallExpr *)n)->object) {
            args.args++;
            argc--;
        }
    } else {
        args.args = ((const Iron_ConstructExpr *)n)->args;
        argc = ((const Iron_ConstructExpr *)n)->arg_count;
    }
    if (d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fn = (const Iron_FuncDecl *)d;
        args.params = fn->params;
        args.count = fn->param_count;
    } else {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        int recv = iron_method_recv_count(md);
        if (md->param_count <= recv) return args;
        args.first = recv;
        args.params = md->params + recv;
        args.count = md->param_count - recv;
    }
    if (args.count > argc) args.count = argc;
    return args;
}

typedef struct {
    const Iron_Node *direct;
    const Iron_Node *receiver;
    CallArgs call;
    int index;
} Writes;

/* The globals a summary lists: 0 the ones it writes, 1 the ones it reads,
 * 2 the ones in which a list, a map or a set is changed where it is,
 * which are writes here and nowhere else (#2435). */
static const Iron_BorrowGlobal *summary_globals(const Iron_BorrowSummary *s, int pass) {
    return pass == 0 ? s->written_globals : pass == 1 ? s->read_globals : s->changed_globals;
}

static int summary_global_count(const Iron_BorrowSummary *s, int pass) {
    return pass == 0 ? s->written_global_count
                     : pass == 1 ? s->read_global_count : s->changed_global_count;
}

static bool summary_writes_too(const Iron_BorrowSummary *s, const Iron_BorrowGlobal *g) {
    for (int i = 0; i < s->written_global_count; i++)
        if (s->written_globals[i].decl == g->decl && strcmp(s->written_globals[i].name, g->name) == 0)
            return true;
    return false;
}

/* The receiver of a call of a method that may change the value it is
 * called on (iron_call_may_change_receiver: what E0235 asks a `var`
 * receiver for). Without `c` an interface method with no tier counts as
 * one that may. */
static const Iron_Node *changed_receiver(Ctx *c, const Iron_Node *n, const Iron_Node *target) {
    const Iron_Node *recv = iron_call_receiver(n, target);
    const Iron_Type *t = recv ? iron_receiver_type(((const Iron_ExprNode *)recv)->resolved_type) : NULL;
    if (t && t->kind == IRON_TYPE_INTERFACE && c && c->program && !c->methods)
        c->methods = iron_method_index_new(c->program->decls, c->program->decl_count);
    return iron_call_may_change_receiver(c ? c->methods : NULL, n, target)
               ? recv : NULL;
}

/* That receiver, when the value is a local's own storage. A receiver
 * reached through a handle or a pointer is another object: writing it does
 * not write the binding the path starts at (handle_writes has it). */
static const Iron_Node *mutated_receiver(Ctx *c, const Iron_Node *n, const Iron_Node *target) {
    const Iron_Node *recv = changed_receiver(c, n, target);
    for (const Iron_Node *x = recv; x;) {
        const Iron_Type *t = ((const Iron_ExprNode *)x)->resolved_type;
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (!t || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_PTR)
            return NULL;
        if (x->kind == IRON_NODE_FIELD_ACCESS) x = ((const Iron_FieldAccess *)x)->object;
        else if (x->kind == IRON_NODE_INDEX) x = ((const Iron_IndexExpr *)x)->object;
        else if (lent_lookup_object(x)) x = lent_lookup_object(x);
        else if (x->kind != IRON_NODE_IDENT) return NULL;
        else break;
    }
    return recv;
}

/* `c` is the context of the function being checked, or NULL where only
 * the writes of globals are read. */
static Writes writes_of(Ctx *c, const Iron_BorrowSummaries *table, const Iron_Node *n) {
    Writes w = { written_place(n), NULL, call_args(table, n), 0 };
    if (w.direct || n->kind != IRON_NODE_METHOD_CALL) return w;
    /* A global is written when the call changes what it is made on, as the
     * summary of a function that makes the call has it (#1725, #2453); a
     * local, such as a `var` a task captures, when the method may (#1829).
     * What a method does to a local otherwise is followed as a call on that
     * local. */
    const Iron_Node *recv = iron_call_receiver(n, w.call.decl);
    if (!recv) return w;
    if (!global_of(place_root(recv))) w.receiver = mutated_receiver(c, n, w.call.decl);
    else if (iron_call_changes_receiver(table, n, w.call.decl)) w.receiver = recv;
    return w;
}

static const Iron_Node *next_write(Writes *w) {
    if (w->direct) {
        const Iron_Node *n = w->direct;
        w->direct = NULL;
        return n;
    }
    if (w->receiver) {
        const Iron_Node *n = w->receiver;
        w->receiver = NULL;
        return n;
    }
    while (w->index < w->call.count) {
        int i = w->index++;
        const Iron_Param *p = (const Iron_Param *)w->call.params[i];
        if (p && p->kind == IRON_NODE_PARAM && p->is_var && w->call.args[i]) return w->call.args[i];
    }
    return NULL;
}

/* The `shared` handle whose object holds the place `place`: the nearest
 * one on the way in from it (`h` for `h.f`, `h.part.f`, `h.items[i]`; `a.h`
 * for `a.h.f`). A write of the place writes that object and no object
 * further out, which is only read to reach it. The place itself may hold
 * a handle: assigning it writes where it is stored, not what it shares. A
 * pointer on the way is the storage of the object that holds it. NULL when
 * no handle is on the way: the place is a binding's own storage. */
static const Iron_Node *written_handle(const Iron_Node *place) {
    for (const Iron_Node *x = place; x;) {
        if (x->kind == IRON_NODE_FIELD_ACCESS) x = ((const Iron_FieldAccess *)x)->object;
        else if (x->kind == IRON_NODE_INDEX) x = ((const Iron_IndexExpr *)x)->object;
        else if (lent_lookup_object(x)) x = lent_lookup_object(x);
        else return NULL;
        const Iron_Type *t = x ? ((const Iron_ExprNode *)x)->resolved_type : NULL;
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC)) return x;
    }
    return NULL;
}

static bool holds_place(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind != IRON_TYPE_RC && t->kind != IRON_TYPE_WEAK_RC && t->kind != IRON_TYPE_PTR;
}

/* The place a method call may change by running its method on it, when
 * the place holds the value itself (`h.part.bump()`, `Part.bump(h.part)`).
 * A method called on a handle changes the object the handle shares, which
 * call_accesses has. */
static const Iron_Node *changed_part(Ctx *c, const Iron_Node *n, const Iron_Node *target) {
    if (n->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_Node *recv = changed_receiver(c, n, target);
    return recv && holds_place(((const Iron_ExprNode *)recv)->resolved_type) ? recv : NULL;
}

/* Every handle through which the node itself writes, or may write, the
 * object the handle shares (#2168): the object holds the target of an
 * assignment, a place given to a `var` parameter, a list, a map or a set
 * that a method changes, or a value that a method which is not `readonly`
 * or `pure` is called on, at any depth below the handle. One enumeration
 * for the code beside a task, the task itself, a second binding of a
 * captured handle and a function asked whether it only reads.
 *
 * A place given to a `var` parameter is written by the call, when every
 * argument has been evaluated (`keep(h.v, await t)` writes after the
 * task is over), so a walk in the order of execution lists it at the
 * call. With `at_place` it is listed where the place itself is met
 * instead, for a scan whose order does not matter and whose report
 * points at the place. The argument is known by the callee's parameter
 * and by its own mark: a `take()` of an optional place is a call with
 * such an argument (#1473). */
static void handle_writes(Ctx *c, const Iron_BorrowSummaries *table, const Iron_Node *n,
                          bool at_place, const Iron_Node ***out) {
    if (at_place && is_var_argument(n)) {
        const Iron_Node *x = written_handle(n);
        if (x) arrput(*out, x);
    }
    Iron_Node **args = NULL;
    int argc = 0;
    if (n->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)n)->args;
        argc = ((const Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        args = ((const Iron_MethodCallExpr *)n)->args;
        argc = ((const Iron_MethodCallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)n)->args;
        argc = ((const Iron_ConstructExpr *)n)->arg_count;
    } else if (n->kind != IRON_NODE_ASSIGN) {
        return;
    }
    Writes w = writes_of(c, table, n);
    const Iron_Node *part = changed_part(c, n, w.call.decl), *place;
    while ((place = next_write(&w))) {
        if (place == part) part = NULL;
        if (is_var_argument(place)) continue;
        const Iron_Node *x = written_handle(place);
        if (x) arrput(*out, x);
    }
    for (int i = 0; !at_place && i < argc; i++) {
        const Iron_Node *x = is_var_argument(args[i]) ? written_handle(args[i]) : NULL;
        if (x) arrput(*out, x);
    }
    const Iron_Node *x = part ? written_handle(part) : NULL;
    if (x) arrput(*out, x);
}

typedef struct {
    Ctx        *c;
    const char *writer;
} WriteScan;

static bool scan_writes_visit(Iron_Visitor *v, Iron_Node *node) {
    WriteScan *s = (WriteScan *)v->ctx;
    Writes writes = writes_of(NULL, s->c->summaries, node);
    const Iron_Node *place;
    while ((place = next_write(&writes))) {
        const Iron_Ident *root = place_root(place);
        const Iron_Node *g = global_of(root);
        if (!g) continue;
        const Iron_Node *key = global_key(g, root->name);
        if (hmgeti(s->c->written, key) < 0) {
            GlobalWrite w = { key, node->span, s->writer };
            hmput(s->c->written, key, w);
        }
    }
    return true;
}

static const char *decl_name(const Iron_Node *d) {
    if (d->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)d)->name;
    if (d->kind == IRON_NODE_METHOD_DECL) return ((const Iron_MethodDecl *)d)->method_name;
    if (d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->name;
    if (d->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)d)->name;
    return NULL;
}

typedef struct {
    uint64_t    h;
    const char *writer;
    const Iron_BorrowSummaries *summaries;
} WriteHash;

static uint64_t wh_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

static uint64_t wh_str(uint64_t h, const char *s) {
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) h = wh_mix(h, *p);
    return wh_mix(h, 0x7c);
}

static const char *decl_name(const Iron_Node *d);

static bool hash_writes_visit(Iron_Visitor *v, Iron_Node *node) {
    WriteHash *s = (WriteHash *)v->ctx;
    Writes writes = writes_of(NULL, s->summaries, node);
    const Iron_Node *place;
    while ((place = next_write(&writes))) {
        const Iron_Node *g = global_of(place_root(place));
        if (!g) continue;
        s->h = wh_str(s->h, place_root(place)->name);
        s->h = wh_str(s->h, s->writer);
        s->h = wh_str(s->h, node->span.filename);
        s->h = wh_mix(s->h, ((uint64_t)node->span.line << 32) | node->span.col);
        s->h = wh_mix(s->h, ((uint64_t)node->span.end_line << 32) | node->span.end_col);
    }
    return true;
}

static bool type_inert(const Iron_Type *t);
static const Iron_Type *global_type(const Iron_Node *g, const char *name);

/* A global a library's stub declares (#1612) that the library may write
 * where the program cannot see, in a function with no summary too: it
 * counts as written whatever the program does with it. A `var` is one, and
 * so is a `val` that holds a handle, a pointer, a closure or an interface
 * value at any depth, through which the object it reaches is written. A
 * `val` of numbers, text and objects, tuples, lists and enums of those is
 * never written. A stub declares no global by destructuring; one that did
 * would say nothing of its names, so each counts as written. */
static bool library_var(const Iron_Node *d) {
    if (!d || !d->span.filename || !iron_borrow_is_library_stub(d->span.filename)) return false;
    if (d->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)d)->is_global;
    if (d->kind != IRON_NODE_VAL_DECL || !((const Iron_ValDecl *)d)->is_global) return false;
    if (global_destructured(d)) return true;
    return !type_inert(global_type(d, NULL));
}

/* The lambdas in the initializer of a global: a task or the code beside it
 * may run them, unlike the rest of an initializer (#3673). */
static bool held_lambdas_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind != IRON_NODE_LAMBDA) return true;
    iron_ast_walk(((Iron_LambdaExpr *)n)->body, v->ctx);
    return false;
}

static void walk_held_lambdas(Iron_Node *d, Iron_Visitor *scan) {
    if (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL)) return;
    Iron_Visitor v = { scan, held_lambdas_visit, NULL };
    iron_ast_walk(d, &v);
}

/* ── Other names of a global (#3284) ─────────────────────────────────────── */

/* The thread rule finds the uses of a global by its name. A pointer to it,
 * a parameter that borrows it and an element of it bound in place reach
 * the same storage under another name, and a task may be given one: a
 * checked pointer and a list are lent to a task that is awaited. The scan
 * below lists every global the program may use under another name while a
 * function that writes it runs. What is not an alias:
 *
 *   - a number, a `Bool` or a `String` read out of it: a copy;
 *   - the target of an assignment, a part of an interpolated string;
 *   - an operation of a list or a string whose result is one of those or
 *     a view, or any value when the list holds copies: a view never
 *     crosses to another thread (E0379);
 *   - the receiver or an argument of a call in view that does not write
 *     the global, itself or through what it calls, and does not keep or
 *     return what it was given: the other name ends before the global can
 *     be written;
 *   - what a `for` goes over, when its elements are copies, or when its
 *     body starts no task and makes no call that writes the global.
 *
 * Everything else is one, whether or not a task is ever given it. */
typedef struct {
    const Iron_BorrowSummaries *summaries;
    SpanMap **out;
    /* Place -> 1: its use is no alias; 2: it is one; 3: a part of a place
     * that was judged. */
    NodeSet *judged;
} NameScan;

static bool type_copied_out(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && (((int)t->kind >= (int)IRON_TYPE_INT && (int)t->kind <= (int)IRON_TYPE_STRING) ||
                 t->kind == IRON_TYPE_VOID);
}

static const Iron_Type *expr_type(const Iron_Node *n) {
    return n ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
}

/* May the function `s` describes write the global, itself or through what
 * it calls? */
static bool summary_may_write(const Iron_BorrowSummary *s, const Iron_Node *key) {
    if (!s || s->incomplete || s->runs_unknown || s->unfollowed_call || s->writes_globals ||
        s->detaches || s->calls_field)
        return true;
    /* It runs a function it is given, which may be one that does. */
    for (int i = 0; i < s->param_count; i++)
        if (s->params[i].calls) return true;
    for (int pass = 0; pass < 3; pass += 2) {
        const Iron_BorrowGlobal *set = summary_globals(s, pass);
        int count = summary_global_count(s, pass);
        for (int i = 0; i < count; i++)
            if (set[i].decl && global_key(set[i].decl, set[i].name) == key) return true;
    }
    return false;
}

typedef struct {
    const Iron_BorrowSummaries *summaries;
    const Iron_Node *key;
    bool found;
} WriteReach;

static bool write_reach_visit(Iron_Visitor *v, Iron_Node *n) {
    WriteReach *r = v->ctx;
    if (r->found) return false;
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_DEFER ||
        (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel)) {
        r->found = true;
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
               n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node *callee = iron_borrow_call_target(r->summaries, n);
        r->found = callee ? summary_may_write(iron_borrow_summary_of(r->summaries, callee), r->key)
                          : iron_borrow_call_unfollowed(r->summaries, n, NULL, NULL) ||
                                iron_borrow_call_runs_unknown(r->summaries, n, NULL);
    }
    return !r->found;
}

/* The place in an operand, through the address a pointer parameter takes. */
static const Iron_Node *name_operand(const Iron_Node *n) {
    while (n && n->kind == IRON_NODE_UNARY &&
           (int)((const Iron_UnaryExpr *)n)->op == IRON_OP_IMPLICIT_ADDRESS)
        n = ((const Iron_UnaryExpr *)n)->operand;
    return n;
}

static const Iron_Node *name_key(const Iron_Node *place) {
    const Iron_Ident *root = place_root(place);
    const Iron_Node *g = global_of(root);
    return g ? global_key(g, root->name) : NULL;
}

static void name_judge(NameScan *a, const Iron_Node *place, int verdict) {
    if (place) hmput(a->judged, place, verdict);
}

/* An operand of a call: the receiver, or what is given for `param`. */
static void name_call_operand(NameScan *a, const Iron_Node *call, const Iron_Node *callee,
                               const Iron_Node *operand, int slot, const Iron_Param *param) {
    const Iron_Node *place = name_operand(operand);
    const Iron_Node *key = place ? name_key(place) : NULL;
    if (!key) return;
    if (param && place == operand && !param->is_var && type_copied_out(expr_type(place))) return;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(a->summaries, callee);
    const Iron_BorrowParamSummary *p = s && slot >= 0 ? iron_borrow_summary_param(s, slot) : NULL;
    bool ends = p && !summary_may_write(s, key) && !p->escapes && !p->to_param &&
                (!p->to_result || type_copied_out(expr_type(call)));
    name_judge(a, place, ends ? 1 : 2);
}

/* An operation of the language on a list, a map, a set or a string, with
 * no declaration in the program. */
static void name_builtin_call(NameScan *a, const Iron_MethodCallExpr *mc) {
    const Iron_Node *place = name_operand(mc->object);
    if (!place || !name_key(place)) return;
    const Iron_Type *t = expr_type(place), *result = mc->resolved_type;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    bool known = t && (t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_STRING);
    for (int i = 0; known && i < mc->arg_count; i++) {
        const Iron_Type *at = expr_type(mc->args[i]);
        /* The function is given the elements. */
        if (!at || (!type_copied_out(at) && at->kind == IRON_TYPE_FUNC &&
                    !(t->kind == IRON_TYPE_ARRAY && type_copied_out(t->array.elem))))
            known = false;
    }
    /* A list of copies holds no part that could be handed out, and
     * `copy()` makes a list of its own. */
    bool out = type_copied_out(result) || (result && result->kind == IRON_TYPE_VIEW) ||
               (t && t->kind == IRON_TYPE_ARRAY && type_copied_out(t->array.elem) &&
                type_inert(result)) ||
               (t && t->kind == IRON_TYPE_ARRAY && mc->method && strcmp(mc->method, "copy") == 0 &&
                type_inert(result));
    name_judge(a, place, known && out ? 1 : 2);
}

static bool name_visit(Iron_Visitor *v, Iron_Node *n) {
    NameScan *a = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_ASSIGN:
            name_judge(a, ((const Iron_AssignStmt *)n)->target, 1);
            break;
        case IRON_NODE_INTERP_STRING: {
            const Iron_InterpString *is = (const Iron_InterpString *)n;
            for (int i = 0; i < is->part_count; i++) name_judge(a, is->parts[i], 1);
            break;
        }
        case IRON_NODE_FOR: {
            const Iron_ForStmt *f = (const Iron_ForStmt *)n;
            const Iron_Node *key = f->iterable ? name_key(f->iterable) : NULL;
            const Iron_Type *t = key ? expr_type(f->iterable) : NULL;
            if (!key) break;
            bool copies = t && t->kind == IRON_TYPE_ARRAY && type_copied_out(t->array.elem);
            WriteReach r = { a->summaries, key, f->is_parallel && !copies };
            if (!copies && f->body) {
                Iron_Visitor w = { &r, write_reach_visit, NULL };
                iron_ast_walk(f->body, &w);
            }
            name_judge(a, f->iterable, r.found ? 2 : 1);
            break;
        }
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
        case IRON_NODE_CONSTRUCT: {
            const Iron_Node *callee = iron_borrow_call_target(a->summaries, n);
            if (!callee) {
                /* What a lookup lends is a part of the place it is in. */
                if (n->kind == IRON_NODE_METHOD_CALL && !lent_lookup_object(n))
                    name_builtin_call(a, (const Iron_MethodCallExpr *)n);
                break;
            }
            const Iron_BorrowSummary *s = iron_borrow_summary_of(a->summaries, callee);
            CallArgs args = call_args(a->summaries, n);
            for (int i = 0; i < args.count; i++)
                name_call_operand(a, n, callee, args.args[i],
                                   iron_borrow_summary_slot(s, callee, args.first + i),
                                   (const Iron_Param *)args.params[i]);
            const Iron_Node *recv = n->kind == IRON_NODE_METHOD_CALL ? iron_call_receiver(n, callee) : NULL;
            if (recv && !lent_lookup_object(n))
                name_call_operand(a, n, callee, recv, s ? iron_borrow_summary_self_slot(s) : -1, NULL);
            break;
        }
        default:
            break;
    }
    if (n->kind == IRON_NODE_UNARY &&
        (int)((const Iron_UnaryExpr *)n)->op == IRON_OP_IMPLICIT_ADDRESS) {
        const Iron_Node *place = name_operand(n);
        if (place && hmgeti(a->judged, place) < 0) name_judge(a, place, 2);
    }
    if (n->kind != IRON_NODE_IDENT && n->kind != IRON_NODE_INDEX &&
        n->kind != IRON_NODE_FIELD_ACCESS && !lent_lookup_object(n))
        return true;
    const Iron_Node *key = name_key(n);
    if (!key) return true;
    ptrdiff_t at = hmgeti(a->judged, n);
    int verdict = at >= 0 ? a->judged[at].value : type_copied_out(expr_type(n)) ? 1 : 2;
    if (verdict == 2 && hmgeti(*a->out, key) < 0) hmput(*a->out, key, n->span);
    const Iron_Node *inner = n->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)n)->object
                             : n->kind == IRON_NODE_FIELD_ACCESS
                                 ? ((const Iron_FieldAccess *)n)->object
                                 : lent_lookup_object(n);
    name_judge(a, inner, 3);
    return true;
}

/* Every global the program may use under another name, with a place. The
 * whole program is read: an initializer too makes a pointer. */
static void collect_aliased(Iron_Program *program, const Iron_BorrowSummaries *summaries,
                            SpanMap **out) {
    NameScan a = { summaries, out, NULL };
    Iron_Visitor v = { &a, name_visit, NULL };
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++)
        if (program->decls[i]) iron_ast_walk(program->decls[i], &v);
    hmfree(a.judged);
}

/* Where the program may give the global another name, or NULL. */
static const Iron_Span *global_aliased(Ctx *c, const Iron_Node *key) {
    if (!c->aliased_built) collect_aliased(c->program, c->summaries, &c->aliased);
    c->aliased_built = true;
    ptrdiff_t at = hmgeti(c->aliased, key);
    return at >= 0 ? &c->aliased[at].value : NULL;
}

/* What build_written and collect_aliased read, as one number: the result
 * cache keys every function that starts a task on it. */
uint64_t iron_borrow_global_writes_hash(Iron_Program *program, const Iron_BorrowSummaries *summaries) {
    WriteHash s = { 0x676c6f62, NULL, summaries };
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        s.writer = decl_name(d);
        Iron_Visitor v = { &s, hash_writes_visit, NULL };
        if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL) iron_ast_walk(d, &v);
        else walk_held_lambdas(d, &v);
    }
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!library_var(d)) continue;
        s.h = wh_mix(s.h, 0x6c6962);
        if (d->kind == IRON_NODE_VAR_DECL) {
            s.h = wh_str(s.h, ((const Iron_VarDecl *)d)->name);
            continue;
        }
        const Iron_ValDecl *v = (const Iron_ValDecl *)d;
        if (v->binding_count == 0) s.h = wh_str(s.h, v->name);
        for (int k = 0; k < v->binding_count; k++) s.h = wh_str(s.h, v->binding_names[k]);
    }
    SpanMap *aliased = NULL;
    collect_aliased(program, summaries, &aliased);
    /* In the order they were found, which is the order of the program. */
    for (ptrdiff_t i = 0; i < hmlen(aliased); i++) {
        Iron_Span at = aliased[i].value;
        s.h = wh_str(s.h, at.filename);
        s.h = wh_mix(s.h, ((uint64_t)at.line << 32) | at.col);
        s.h = wh_mix(s.h, ((uint64_t)at.end_line << 32) | at.end_col);
    }
    hmfree(aliased);
    return s.h;
}

/* Every global some function or method writes, or a lambda a global holds.
 * The rest of an initializer is not counted: it runs before any task
 * exists. */
static void build_written(Ctx *c) {
    if (c->written_built) return;
    c->written_built = true;
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = c->program->decls[i];
        if (!d) continue;
        WriteScan s = { c, decl_name(d) };
        Iron_Visitor v = { &s, scan_writes_visit, NULL };
        if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL) iron_ast_walk(d, &v);
        else walk_held_lambdas(d, &v);
    }
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = c->program->decls[i];
        if (!library_var(d)) continue;
        int names = global_destructured(d) ? ((const Iron_ValDecl *)d)->binding_count : 1;
        for (int k = 0; k < names; k++) {
            const Iron_Node *key =
                global_destructured(d) ? global_key(d, ((const Iron_ValDecl *)d)->binding_names[k]) : d;
            if (hmgeti(c->written, key) >= 0) continue;
            GlobalWrite w = { key, d->span, NULL };
            hmput(c->written, key, w);
        }
    }
}

/* The type of the global `name` of the declaration `g`: the one written,
 * else its first value's; for a name of a destructuring, its part of that
 * tuple. NULL when it is not known. */
static const Iron_Type *global_type(const Iron_Node *g, const char *name) {
    const Iron_Type *t = NULL;
    const Iron_Node *init = NULL;
    if (g->kind == IRON_NODE_VAL_DECL) {
        t = ((const Iron_ValDecl *)g)->declared_type;
        init = ((const Iron_ValDecl *)g)->init;
    } else if (g->kind == IRON_NODE_VAR_DECL) {
        t = ((const Iron_VarDecl *)g)->declared_type;
        init = ((const Iron_VarDecl *)g)->init;
    }
    if (!t && init) t = ((const Iron_ExprNode *)init)->resolved_type;
    if (!global_destructured(g)) return t;
    int i = global_index(g, name);
    if (i < 0 || !t || t->kind != IRON_TYPE_TUPLE || i >= t->tuple.elem_count) return NULL;
    return t->tuple.elem_types[i];
}

/* A global every thread may use as it is. */
static bool global_is_guarded(const Iron_Node *g, const char *name) {
    const Iron_Type *t = NULL;
    if (global_destructured(g)) t = global_type(g, name);
    else if (g->kind == IRON_NODE_VAL_DECL) t = ((const Iron_ValDecl *)g)->declared_type;
    else if (g->kind == IRON_NODE_VAR_DECL) t = ((const Iron_VarDecl *)g)->declared_type;
    return iron_sync_type(through_sync_handle(t));
}

bool iron_borrow_global_is_guarded(const Iron_Node *global_decl, const char *name) {
    return global_decl && global_is_guarded(global_decl, name);
}

const Iron_Type *iron_borrow_type_of_global(const Iron_Node *global_decl, const char *name) {
    return global_decl ? global_type(global_decl, name) : NULL;
}

bool iron_borrow_type_inert(const Iron_Type *t) { return type_inert(t); }

static bool value_may_hold(const Iron_Type *t, const void *type, const Iron_Type *table);
bool iron_borrow_type_may_hold(const Iron_Type *t, const void *object) {
    return value_may_hold(t, object, NULL);
}

/* A global that holds a function or interface value which may hide state
 * one thread owns (#1467): every thread that reads the global runs the
 * same closure, over the same state, and no lock orders them. */
static bool global_hides(Ctx *c, const Iron_Node *g, const char *name, char *why, size_t size) {
    Iron_ThreadPart part;
    if (!g || !iron_thread_unsafe_type(global_type(g, name), false, false, &part) ||
        part.kind != IRON_THREAD_PART_HIDDEN)
        return false;
    iron_describe_thread_part(c->arena, &part, why, size);
    return true;
}

/* `name` is the global as the program names it: a destructuring
 * `val (a, b) = e` is one declaration `g` of several (#1722). */
static bool report_hidden_global(Ctx *c, const Iron_Node *g, const char *name, Iron_Span span,
                                 const char *who, const char *via) {
    char why[400], msg[800];
    if (!global_hides(c, g, name, why, sizeof(why))) return false;
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    snprintf(msg, sizeof(msg), "%s %s the global `%s`, which cannot be shared between threads: %s",
             who, via, name, why);
    iron_borrow_violation_labeled(
        c->fn, c->arena, c->diags, IRON_ERR_BORROW_GLOBAL_RACE, span, msg,
        in_promise(c) ? "used here" : "used by the task here", g->span, "declared here",
        in_promise(c) ? "keep the state in a `Mutex` or an atomic the closure captures"
                      : "keep the state in a `Mutex` or an atomic the closure captures, or pass "
                        "the task the value it needs");
    return true;
}

static void turn_global(Ctx *c, const Iron_Node *g, const char *name, Iron_Span span,
                        bool is_write);

#define READ_HELP_TASK "keep it in a `Mutex` or an atomic, or pass the task the value it needs"
#define READ_HELP_PROMISE \
    "keep it in a `Mutex` or an atomic, or let the function capture the value it needs"

static void report_global(Ctx *c, const Iron_Node *g, const char *name, Iron_Span span,
                          bool is_write) {
    const Iron_Node *key = global_key(g, name);
    if (c->turn) {
        turn_global(c, g, name, span, is_write);
        return;
    }
    if (global_is_guarded(g, name)) return;
    /* A statement of the body itself, not of a task, a lambda or a
     * function in it: those are read by name, as in any task. */
    if (hmgeti(c->turn_owned, key) >= 0 && arrlen(c->tasks) == 1 && !arrlen(c->bound_active) &&
        c->lambdas == c->task_lambdas[0])
        return;
    if (!report_once(c, key)) return;
    const Iron_Node *task = c->tasks[arrlen(c->tasks) - 1];
    char who[160], msg[400], related[200];
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    task_name(task, who, sizeof(who));
    if (!is_write && report_hidden_global(c, g, name, span, who, "reads")) return;
    if (is_write) {
        snprintf(msg, sizeof(msg), "%s writes the global `%s` without a lock", who, name);
        ptrdiff_t at = hmgeti(c->turn_named_twice, key);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_GLOBAL_RACE, span, msg, "written here",
            at >= 0 ? c->turn_named_twice[at].value : none,
            at >= 0 ? "each turn writes its own element, but the list has another name from here, "
                      "and a task may use it by that name"
                    : NULL,
            "keep it in a `Mutex` or an atomic, or send the value on a `Channel`");
        return;
    }
    build_written(c);
    ptrdiff_t at = hmgeti(c->written, key);
    if (at < 0) return;
    const GlobalWrite *w = &c->written[at].value;
    snprintf(msg, sizeof(msg), "%s reads the global `%s`, which is written without a lock", who,
             name);
    if (!w->writer && library_var(g))
        snprintf(related, sizeof(related), "a global of a library, which the library may write");
    else
        snprintf(related, sizeof(related), "written here%s%s%s", w->writer ? ", in `" : "",
                 w->writer ? w->writer : "", w->writer ? "`" : "");
    iron_borrow_violation_labeled(
        c->fn, c->arena, c->diags, IRON_ERR_BORROW_GLOBAL_RACE, span, msg, "read here", w->span,
        related, in_promise(c) ? READ_HELP_PROMISE : READ_HELP_TASK);
}

/* The writes at a node of the function of what a global shares, by another
 * name: `poke(g)`, `val n = g` and then `n.v = 3` (#3664). */
static void add_renamed(void *ctx, const Iron_Node *at, const Iron_Node *global, const char *name) {
    Ctx *c = ctx;
    ptrdiff_t i = hmgeti(c->renamed, at);
    if (i < 0) {
        hmput(c->renamed, at, NULL);
        i = hmgeti(c->renamed, at);
    }
    arrput(c->renamed[i].value, ((RenamedWrite){ global, name }));
}

static const RenamedWrite *renamed_writes(Ctx *c, const Iron_Node *node) {
    if (!c->renamed_built) {
        c->renamed_built = true;
        if (iron_borrow_handles_matter(c->program))
            iron_borrow_handle_writes(c->fn->decl, c->summaries, add_renamed, c);
    }
    ptrdiff_t i = hmgeti(c->renamed, node);
    return i >= 0 ? c->renamed[i].value : NULL;
}

/* ── Uses while a task may run ───────────────────────────────────────────── */

/* Follow one spawn (or a send) in the flow of the body that executes it.
 * The bit is set at the operation, cleared at the matching join, and
 * unioned across paths. Defers and argument evaluation come from flow. */
/* A local whose end runs a block (borrow_runs.c). */
typedef struct { const Iron_Node *decl; const char *name; } Owner;

typedef struct Window {
    const struct Window *parent;
    const Iron_Node *root;
    Ctx *c;
    const Iron_Node *start;
    const Iron_Symbol *sym;
    bool writes_only, outstanding, active_on_entry;
    const Iron_Node *found;
    bool local_handles, measuring;
    /* The task may write the binding: two of its tasks that overlap race
     * with each other (#1199). */
    bool task_writes;
    unsigned access;    /* object accesses common to every task exit */
    Iron_RcLocals *rc;
    const struct Publication *pub;   /* the task publishes the object (#1169) */
    /* A new binding of `sym` on a later turn holds a new object (or, for a
     * captured `var`, is a new cell) that nothing else holds: the earlier
     * task's window does not reach it (#1263). */
    bool renews;
    /* An `await` of the task does not end it: its body may leave a task
     * running, or hand a handle to another thread (#1263). */
    bool unended;
    /* The objects the task reaches with no identity (#1268). */
    const struct Holders *holders;
    /* Count what a call may write through the binding it is given, or a
     * method through its receiver, as a write (task_may_write). */
    bool may_writes;
    /* The lambdas the spawn is written in, innermost first, up to the body
     * the window is followed in: a task one of them leaves running runs on
     * after the lambda returns (#2353). */
    const struct Via *via;   /* stb_ds */
    /* The start is a call (or the name of a function used as a value) whose
     * callee leaves tasks running (#2555), and whether an `await` of what
     * the call returns ends them. */
    bool callee, ends_by_result;
    /* The local all the objects of the callee's task are reached from, and
     * from nothing else (own_root), or NULL. */
    const Iron_Symbol *own;
    /* A `return` of the task's handle ends the window, and did so. */
    bool hands_back, handed;
    /* Collect the nodes that run while the task may, and compare nothing
     * (iron_borrow_spawn_window). */
    Iron_Node ***beside;     /* stb_ds */
    /* (With `own`.) Nothing else holds the object: a new value given to the
     * binding ends the window. */
    bool rebinds;
    /* The start is a call that sends, on this channel or on one in it (NULL: on
     * that of a global). */
    bool by_call;
    /* It put a new object in the place of what it sent: what is reached from
     * this local is that one (replaces_sent). */
    const Iron_Symbol *replaced_in;
    const Iron_Node *sent_on;
    /* (With `beside`.) Set when the start is reached again while the window is
     * open. */
    bool *again;
    /* What was sent is an object that a global leads to. */
    bool from_global;
    /* (With `holders`.) Only what is reached from this local counts. */
    const Iron_Symbol *only_from;
    /* The start is a store in a lock: the `await` of the task that made it
     * takes nothing out again. */
    bool stored;
    /* (With `stored`.) A new object put in this place ends the window. */
    const Iron_Node *refilled;
    /* (With `stored`.) The object is in the lock of that store: another one
     * put there in its place ends the window. */
    struct Names *names;
    const struct Store *emptied;
    /* The locals whose end runs a block. A byte of the state says whether
     * one holds a value: it holds none once that was moved out. */
    Owner *owners;           /* stb_ds */
    /* The bindings that name the locks of `holders` (renewals_of), one for
     * each use, and what the window around this one knows of them. */
    const struct Renewal *renewals;   /* stb_ds */
    const unsigned char *renewed_in;
    /* (With `again`.) The place that the start sends: the window ends where
     * another object may be put there. */
    struct SentPlace *place;
    /* (With `holders`.) What was sent came out of a channel, and this local
     * alone has it: declared again, it has another object. */
    const Iron_Symbol *received;
} Window;

/* A place that a function sends on every turn of a loop (sent_every_turn). */
typedef struct SentPlace {
    Ctx *c;
    const Iron_Node *value;
    bool part;                       /* the callee sends something out of it */
    bool counted;                    /* its numbers come back (iron_borrow_sent_turns): they are not named */
    bool by_length;                  /* an element is counted from the end of its list */
    signed char only_own;            /* nothing puts another object there, 0 before it is asked */
    int  at;                         /* how deep place_names is in `value`, by fields alone */
    /* What the place is named by. A binding that is declared again on the next
     * turn has another value, unless it is read (`from`) where nothing was
     * changed since. */
    struct {
        const Iron_Node *decl;
        const char *name;
        const Iron_Node *from;
        bool source;                 /* named by a `from`: another value of it matters when that is read again */
    } *names;                        /* stb_ds */
    const Iron_Node *list;           /* the list whose number is being named */
    const Iron_Type **lists;         /* stb_ds: the lists it takes an element of */
    struct { const Iron_Node *key; int value; } *changes;   /* what a node changes: 1 the place, 2 a `from` */
} SentPlace;
static int place_changes(SentPlace *p, Iron_Node *n);

/* The name of a lock is another lock once its binding is declared again: a
 * `val` of a loop's turn, a parameter of a lambda called twice (#3703). */
typedef struct Renewal {
    const Iron_Node *decl;       /* of the lock of the use, NULL: it is one lock for good */
    const char *name;
} Renewal;

/* A lambda around the spawn. One held by a local `val` that is only
 * called runs at its calls, and its body is followed there; any other
 * may run from where it is written on. */
typedef struct Via {
    Iron_Node *lambda;
    bool       only_called;
} Via;

static const Via *via_of(const Window *w, const Iron_Node *lambda) {
    for (ptrdiff_t i = 0; lambda && i < arrlen(w->via); i++)
        if (w->via[i].lambda == lambda) return &w->via[i];
    return NULL;
}

typedef struct {
    const Via *via;   /* stb_ds */
    bool named;
} ViaNamed;

static bool via_named_visit(Iron_Visitor *v, Iron_Node *n) {
    ViaNamed *k = v->ctx;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = iron_flow_ident_binding(n).decl;
        const Iron_Node *init = d && d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init : NULL;
        for (ptrdiff_t i = 0; init && i < arrlen(k->via); i++) k->named |= k->via[i].lambda == init;
    }
    return !k->named;
}

/* Does the code under `n` (a lambda, a task) name the `val` of a lambda
 * that may run the spawn? */
static bool via_named_in(const Window *w, Iron_Node *n) {
    ViaNamed k = { w->via, false };
    Iron_Visitor v = { &k, via_named_visit, NULL };
    iron_ast_walk(n, &v);
    return k.named;
}

typedef struct {
    bool active;
    /* The spawn ran again while its earlier task might still run: that
     * task has no handle left, and no later `await` ends it (#1198). */
    bool lost;
    unsigned access;
    int captured;    /* object held at spawn, -1 when uncertain */
    /* The handle of the task ended, and that waits for the task (7.1). To
     * the rule it is no `await`, so the window goes on; but a lock's name
     * that is declared again from there on is no matter (#3703). */
    bool waited;
    /* Since the start, on every way here: a place that a name of `place` is
     * read from was changed, or `received` was declared again. */
    bool moved;
    /* The handle sets of borrow_rc.c, then one byte per local handle: may
     * it hold the object the task was given? Set when the task starts and
     * carried by copies from there on, so it outlives the capture's own
     * scope and a new object made at the same place on the next turn of a
     * loop (#2554, #2556). Then one byte per local whose end runs a block,
     * and one per use of `holders`: was the binding that names its lock
     * declared again while the task may run (#3703)? */
    unsigned char holders[];
} WindowState;

static size_t window_bytes(const Window *w) {
    return iron_rc_bytes(w->rc) + (size_t)iron_rc_rows(w->rc) + (size_t)arrlen(w->owners) +
           (size_t)arrlen(w->renewals);
}

static unsigned char *window_owns(const Window *w, WindowState *s) {
    return s->holders + iron_rc_bytes(w->rc) + iron_rc_rows(w->rc);
}

static unsigned char *window_renewed(const Window *w, WindowState *s) {
    return window_owns(w, s) + arrlen(w->owners);
}

static unsigned char *window_held(const Window *w, WindowState *s) {
    return s->holders + iron_rc_bytes(w->rc);
}

/* `d` is given `value`: it holds the task's object when `value` names a
 * binding that may, and no longer does otherwise. */
static void window_hold(const Window *w, WindowState *s, const Iron_Node *d, const Iron_Node *value) {
    int row = iron_rc_row(w->rc, d);
    if (row < 0) return;
    int from = iron_rc_row(w->rc, iron_flow_ident_binding(value).decl);
    window_held(w, s)[row] = from >= 0 ? window_held(w, s)[from] : 0;
}

static bool matches(Window *w, const Iron_Ident *id) {
    if (!w->sym || !id || !id->resolved_sym) return false;
    if (id->resolved_sym == w->sym) return true;
    for (int i = 0; !w->writes_only && i < (int)arrlen(w->c->also); i++)
        if (id->resolved_sym->decl_node == w->c->also[i]) return true;
    return false;
}

static void window_init(Iron_Flow *f, void *state) {
    Window *w = iron_flow_ctx(f);
    WindowState *s = state;
    s->active = w->active_on_entry;
    s->lost = false;
    s->captured = -1;
    s->access = 0;
    iron_rc_init(w->rc, s->holders);
    if (w->rc) memset(window_held(w, s), 0, (size_t)iron_rc_rows(w->rc));
    if (arrlen(w->owners)) memset(window_owns(w, s), 0, (size_t)arrlen(w->owners));
    s->waited = s->moved = false;
    for (ptrdiff_t i = 0; i < arrlen(w->renewals); i++)
        window_renewed(w, s)[i] = w->renewed_in ? w->renewed_in[i] : 0;
}

static void window_copy(Iron_Flow *f, void *dst, const void *src) {
    Window *w = iron_flow_ctx(f);
    memcpy(dst, src, sizeof(WindowState) + window_bytes(w));
}

static bool window_join(Iron_Flow *f, void *dst, const void *src) {
    Window *w = iron_flow_ctx(f);
    WindowState *d = dst;
    const WindowState *s = src;
    bool changed = iron_rc_join(w->rc, d->holders, s->holders);
    for (int i = 0; i < iron_rc_rows(w->rc); i++) {
        if (!window_held(w, (WindowState *)s)[i] || window_held(w, d)[i]) continue;
        window_held(w, d)[i] = 1;
        changed = true;
    }
    for (ptrdiff_t i = 0; i < arrlen(w->owners); i++) {
        if (!window_owns(w, (WindowState *)s)[i] || window_owns(w, d)[i]) continue;
        window_owns(w, d)[i] = 1;
        changed = true;
    }
    /* (A path on which no task may run has nothing to say.) */
    for (ptrdiff_t i = 0; s->active && i < arrlen(w->renewals); i++) {
        unsigned char *to = &window_renewed(w, d)[i];
        unsigned char is = window_renewed(w, (WindowState *)s)[i] | (d->active ? *to : 0);
        changed |= is != *to;
        *to = is;
    }
    bool waited = s->active ? s->waited && (d->waited || !d->active) : d->waited;
    changed |= waited != d->waited;
    d->waited = waited;
    bool moved = s->active ? s->moved && (d->moved || !d->active) : d->moved;
    changed |= moved != d->moved;
    d->moved = moved;
    unsigned access = d->access & s->access;
    changed |= access != d->access;
    d->access = access;
    /* The original window follows any possible overlap. Across bindings
     * require the same outstanding capture on both incoming paths. */
    int captured = d->active && s->active && d->captured == s->captured ? d->captured : -1;
    changed |= (!d->active && s->active) || d->captured != captured || (!d->lost && s->lost);
    d->active |= s->active;
    d->lost |= s->lost;
    d->captured = captured;
    return changed;
}

static Window run_window(Window w, Iron_Node *root);
static bool lock_emptied(struct Names *k, const struct Store *p, const Iron_Node *n);
static bool refills(Ctx *c, const Iron_Node *n, const Iron_Node *place);
static bool gives_another(Ctx *c, const Iron_AssignStmt *a);

static Iron_Node *lambda_value(Iron_Node *n) {
    Iron_FlowBinding b = iron_flow_ident_binding(n);
    if (b.decl && b.decl->kind == IRON_NODE_VAL_DECL) n = ((const Iron_ValDecl *)b.decl)->init;
    return n && n->kind == IRON_NODE_LAMBDA ? n : NULL;
}

/* At invocation the arguments have finished evaluating. A lambda in an
 * unused parameter never runs. A callback that reaches the matching join
 * uses the same handle identity and execution order as its caller. */
static void body_access(Window *w, const WindowState *s, Iron_Node *body) {
    if (!body || w->found) return;
    for (const Window *frame = w; frame; frame = frame->parent)
        if (frame->root == body) return;
    Window nested = *w;
    nested.active_on_entry = true;
    nested.parent = w;
    nested.local_handles = false;
    nested.rc = NULL;
    nested.renewed_in = s && arrlen(w->renewals) ? window_renewed(w, (WindowState *)s) : NULL;
    /* The body names the bindings of the code around it: those that may
     * hold the task's object now are followed there by their names. */
    const Iron_Node **outer = w->c->rc_also, **also = NULL;
    for (ptrdiff_t i = 0; i < arrlen(outer); i++) arrput(also, outer[i]);
    for (int i = 0; s && w->sym && i < iron_rc_rows(w->rc); i++)
        if (window_held(w, (WindowState *)s)[i]) arrput(also, iron_rc_row_decl(w->rc, i));
    w->c->rc_also = also;
    w->found = run_window(nested, body).found;
    w->c->rc_also = outer;
    arrfree(also);
}

static void callback_access(Window *w, const WindowState *s, Iron_Node *call,
                            const CallArgs *actuals) {
    if (call->kind == IRON_NODE_CALL) {
        Iron_Node *body = lambda_value(((Iron_CallExpr *)call)->callee);
        /* (The flow itself runs a lambda around the spawn at its calls.) */
        if (body) { if (!via_of(w, body)) body_access(w, s, body); return; }
    }
    if (!actuals->decl) return;
    const Iron_BorrowSummary *sum = iron_borrow_summary_of(w->c->summaries, actuals->decl);
    for (int i = 0; i < actuals->count && !w->found; i++) {
        int slot = iron_borrow_summary_slot(sum, actuals->decl, actuals->first + i);
        if (iron_borrow_summary_param(sum, slot)->calls)
            body_access(w, s, lambda_value(actuals->args[i]));
    }
}

enum { RC_READ = 1, RC_WRITE = 2 };

/* A conditional task access and a conditional starter access can exclude
 * one another. For a second binding, require the task's access on every
 * way out of its body. A handle copy alone never touches the object. */
static unsigned task_access(Window *w, Iron_Node *n) {
    const Iron_Node *place = NULL;
    unsigned access = RC_READ;
    if (n->kind == IRON_NODE_FIELD_ACCESS) place = ((Iron_FieldAccess *)n)->object;
    else if (n->kind == IRON_NODE_INDEX) place = ((Iron_IndexExpr *)n)->object;
    if (place && is_var_argument(n)) access = RC_WRITE;
    if (place) {
    } else if (n->kind == IRON_NODE_ASSIGN) {
        place = ((Iron_AssignStmt *)n)->target;
        if (!place || place->kind == IRON_NODE_IDENT) return 0;
        access = RC_WRITE;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        /* A method reaches the object as `self`. Only a change of a list,
         * a map or a set receiver is a certain write; what a method body
         * may write is a "may" fact, counted as a read. */
        place = ((Iron_MethodCallExpr *)n)->object;
        if (written_place(n) == place) access = RC_WRITE;
    }
    return matches(w, place_root(place)) ? access : 0;
}

typedef struct Publication {
    const Iron_Node *flag;      /* the `val` that declares the flag, or the channel */
    long long initial, stored;
    bool is_bool;
    /* A channel the task sends on once: the `recv` that takes the value
     * happens after the send (#1264). */
    bool is_channel;
} Publication;

static bool is_flag_call(const Iron_Node *n, const Iron_Node *flag, const char *method);
static bool block_after_store(const Window *w, const Iron_Node *block);

/* ── Holders of unknown identity (#1268) ─────────────────────────────────── */

/* The thread rule follows an object through direct local strong handles.
 * One the task reaches through a field (`b.c.v`), a list element
 * (`l[0].v`), a part of a tuple it takes apart, a handle it makes from a
 * `weak` one, or any other binding of its own has no identity: it may be
 * any object of its type. Such an access conflicts with the starter's
 * access, in the window, to an object of the same type (a task write with
 * any access, a task read with a write), unless that object is a local
 * that holds a new object no one else ever holds (binding_renews). */
typedef struct {
    const void *type;            /* the object's declaration, or NULL: */
    const char *type_name;       /* its name, for a task of a callee (#2555) */
    const Iron_Node *at;         /* the task's access */
    const char *how;             /* the unknown path, or NULL for a capture */
    /* The lock whose guard is held across the access (lock_place), or
     * NULL: two accesses under guards of one lock are ordered (#1296). */
    const Iron_Node *lock;
    bool write;
    /* The channel whose `recv()` gave the task the handle, or NULL: the
     * send that hands it the object is no access beside its own. */
    const Iron_Node *from;
    /* The capture it goes through: the starter's use of the same binding is
     * compared by the rule for captures, whatever the binding holds. */
    const Iron_Symbol *sym;
    /* The table it is an access of (table_of_handle), or NULL. */
    const Iron_Type *table;
    bool shut, alone;            /* (CallAccess) */
    /* The capture that keeps the object to itself, or NULL: only the
     * starter's uses of that binding can meet this one. */
    const Iron_Symbol *through;
    int role;                    /* HolderRole */
} HolderUse;

/* How a call uses the objects of a lock it reaches (#3866). It makes the
 * object itself, puts it there and goes on using it (ROLE_BESIDE), or it
 * takes nothing out of the lock and only puts another object there
 * (ROLE_STORES). Two such calls never have one object: each has its own, and
 * neither has what the lock holds. */
typedef enum { ROLE_ANY, ROLE_BESIDE, ROLE_STORES } HolderRole;

static bool roles_apart(int a, int b) {
    return (a == ROLE_BESIDE && b != ROLE_ANY) || (b == ROLE_BESIDE && a != ROLE_ANY);
}

typedef struct Holders {
    HolderUse *uses;             /* stb_ds */
} Holders;

static _Thread_local bool g_hidden_on;

/* What a handle to `in` shares, by its declaration: an object, or for a
 * handle to an interface value the interface, which stands for an object of
 * any type that implements it (objects_meet, #3685). The second needs the
 * program's types: only while the hidden-reach table is on. */
static const void *shared_decl(const Iron_Type *in) {
    if (!in || iron_sync_type(in)) return NULL;
    if (in->kind == IRON_TYPE_OBJECT) return in->object.decl;
    return in->kind == IRON_TYPE_INTERFACE && g_hidden_on ? (const void *)in->interface.decl : NULL;
}

/* The object a `shared` handle (or an optional one) shares, when it can be
 * written: not a lock, a channel or an atomic, and not an object whose
 * every field is a `val` all the way down. */
static const void *object_of_type(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_RC) return NULL;
    const void *decl = shared_decl(t->rc.inner);
    Iron_ThreadPart part;
    return decl && iron_thread_unsafe_type(t, false, false, &part) ? decl : NULL;
}

/* A map and a set are one declaration for every type they hold: the type of
 * the table the handle `x` shares. NULL for an object, whose declaration
 * says it all (each instance of a generic one has its own), and when no
 * handle is in view. */
static const Iron_Type *table_of_handle(const Iron_Node *x) {
    const Iron_Type *t = x ? ((const Iron_ExprNode *)x)->resolved_type : NULL;
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    const Iron_Type *in = t && t->kind == IRON_TYPE_RC ? t->rc.inner : NULL;
    return is_named_object(in, "Map") || is_named_object(in, "Set") ? in : NULL;
}

/* Two tables that differ in what they hold are not one object (#2439). */
static bool tables_differ(const Iron_Type *a, const Iron_Type *b) {
    return a && b && !iron_type_equals(a, b);
}

static const void *object_of_handle(const Iron_Node *x) {
    return x ? object_of_type(((const Iron_ExprNode *)x)->resolved_type) : NULL;
}

/* Whether a walk over the parts of a type meets the enum `t` again; it is
 * kept in `seen` otherwise. An enum that holds two of itself
 * (`Node(Tree, Tree)`) doubles a walk that does not ask at every level down
 * to its depth limit, and the check did not end (#2303). An instance of a
 * generic enum has payload types of its own, and is known by them. */
static bool enum_met(const Iron_Type *t, const void ***seen) {
    const void *key = t->enu.type_arg_count > 0 ? (const void *)t->enu.variant_payload_types
                                                : (const void *)t->enu.decl;
    for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
        if ((*seen)[i] == key) return true;
    arrput(*seen, key);
    return false;
}

/* The objects a value of type `t` reaches through the `shared` and `weak`
 * handles it holds, in its fields, elements, tuple parts and payloads and
 * through the objects those handles share, that can be written: what a
 * method called on it, or a function it is given, may write (#1296). A
 * closure and an interface value show nothing here (the hidden-reach
 * table below follows them); a type parameter does not occur, since each
 * instantiation is checked with its own types. `locks` says which locks are
 * looked into:
 *
 *   - LOCKS_CLOSED: none;
 *   - LOCKS_OWN: those the value holds itself. What such a lock holds is
 *     reached under it, and so is what a lock inside it holds;
 *   - LOCKS_ALL: also those of an object behind a handle that threads may
 *     share as it is, since all that can be written in it is behind its
 *     locks (`shared Bx`, `Bx { val m: Mutex[D] }`). What they hold may be
 *     named outside them (#3700);
 *   - LOCKS_ITEMS: also those of the items of a channel, which threads may
 *     share: what a function that takes one reaches (#3707). */
enum { LOCKS_CLOSED, LOCKS_OWN, LOCKS_ALL, LOCKS_ITEMS };
static void reach_types_in(const Iron_Type *t, const void ***out, const void ***seen, int locks,
                           int depth);

static void reach_types(const Iron_Type *t, const void ***out, const void ***seen, int depth) {
    reach_types_in(t, out, seen, LOCKS_CLOSED, depth);
}

/* ── What a value hides (#1318) ────────────────────────────────────────────
 *
 * The type of an interface value or of a closure does not show the objects
 * it reaches. The program does: an interface value is an object of a type
 * that implements the interface, and a closure is one of the program's
 * lambdas of that signature. So an interface value reaches what the fields
 * of its implementors reach, and a `func` value what the captures of those
 * lambdas reach. The table is made when the thread rule starts on a
 * function and is off everywhere else (the guard rule, the facts the cache
 * keys on); the cache keys every function with a task or a send on
 * iron_borrow_hidden_reach_hash.
 *
 * What only the locks of such a value lead to is listed apart (`held`,
 * #3702). `one`: whichever implementor or lambda the value is, it reaches
 * the object through one lock, the same one every time. Then the value
 * names the lock (lock_path_in). */
typedef struct {
    const void *type;
    bool one;
    bool alone;               /* each_lock_alone of whichever it is (#3700) */
} HeldType;

typedef struct {
    const char *iface;        /* an interface, by name; or */
    const Iron_Type *fn;      /* a function type, */
    bool promised;            /* `threadsafe` or not */
    const void **types;       /* stb_ds: object declarations reached */
    HeldType *held;           /* stb_ds: those reached under locks only */
    const void **items;       /* stb_ds: those only the items of a channel lead to */
} HiddenRow;

static _Thread_local HiddenRow *g_hidden;   /* stb_ds */
/* What a function value of any type may reach, when a library has closures
 * its stub does not describe: everything (#3712). */
static _Thread_local HiddenRow g_hidden_any;
static _Thread_local bool g_hidden_any_on;

/* Which object types implement which interfaces, by name. */
typedef struct { const char *iface, *type; const Iron_ObjectDecl *decl; } ImplRow;
static _Thread_local ImplRow *g_impls;      /* stb_ds */

static bool implements(const char *type, const char *iface) {
    for (ptrdiff_t i = 0; i < arrlen(g_impls); i++)
        if (strcmp(g_impls[i].type, type) == 0 && strcmp(g_impls[i].iface, iface) == 0) return true;
    return false;
}

/* May a handle to a `a` and one to a `b` share one object? When they are
 * one type, when one is an interface the other implements, and when a type
 * implements both. */
static bool names_meet(const char *a, const char *b) {
    if (strcmp(a, b) == 0 || implements(a, b) || implements(b, a)) return true;
    for (ptrdiff_t i = 0; i < arrlen(g_impls); i++)
        if (strcmp(g_impls[i].iface, a) == 0 && implements(g_impls[i].type, b)) return true;
    return false;
}

static const char *type_name_of(const void *decl);

static bool objects_meet(const void *a, const void *b) {
    if (a == b) return true;
    const Iron_Node *x = a, *y = b;
    /* (Two maps of different types are one declaration: tables_differ.) */
    if (x->kind != IRON_NODE_INTERFACE_DECL && y->kind != IRON_NODE_INTERFACE_DECL) return false;
    return names_meet(type_name_of(a), type_name_of(b));
}

bool iron_borrow_objects_meet(const void *a, const void *b) { return a && b && objects_meet(a, b); }

static HiddenRow *hidden_row(const char *iface, const Iron_Type *fn, bool promised, bool make) {
    for (ptrdiff_t i = 0; i < arrlen(g_hidden); i++) {
        HiddenRow *r = &g_hidden[i];
        if (iface ? (r->iface && strcmp(r->iface, iface) == 0)
                  : (r->fn && r->promised == promised && (r->fn == fn || iron_type_same_value(r->fn, fn))))
            return r;
    }
    if (!make) return NULL;
    HiddenRow r = { iface, iface ? NULL : fn, promised, NULL, NULL, NULL };
    arrput(g_hidden, r);
    return &g_hidden[arrlen(g_hidden) - 1];
}

/* The row of an interface or a function type, NULL when it hides nothing. */
static const HiddenRow *hidden_row_of(const Iron_Type *t) {
    if (!g_hidden_on || !t) return NULL;
    if (t->kind == IRON_TYPE_INTERFACE)
        return t->interface.decl ? hidden_row(t->interface.decl->name, NULL, false, false) : NULL;
    if (t->kind == IRON_TYPE_FUNC && g_hidden_any_on) return &g_hidden_any;
    return t->kind == IRON_TYPE_FUNC ? hidden_row(NULL, t, t->func.is_threadsafe, false) : NULL;
}

static void lock_stores(Ctx *c);

static HeldType *held_type(const HiddenRow *r, const void *type) {
    for (ptrdiff_t i = 0; r && i < arrlen(r->held); i++)
        if (r->held[i].type == type) return &r->held[i];
    return NULL;
}

static bool in_types(const void *const *types, const void *type) {
    for (ptrdiff_t i = 0; i < arrlen(types); i++)
        if (types[i] == type) return true;
    return false;
}

/* A reading of the program for the table: what the implementors and the
 * lambdas reach, then what their locks hold, then through how many locks. */
enum { HIDDEN_OPEN, HIDDEN_HELD, HIDDEN_COUNT };
typedef struct {
    int stage;
    bool changed;
} HiddenPass;

/* The type of part `i`, a field or a capture, of what a hidden value may be.
 * `var`: the part may be another value later. */
typedef const Iron_Type *(*HiddenPart)(const Iron_Node *from, int i, bool *var);

static const Iron_Type *hidden_field(const Iron_Node *from, int i, bool *var) {
    const Iron_Field *f = (const Iron_Field *)((const Iron_ObjectDecl *)from)->fields[i];
    if (f) *var = f->is_var;
    return f ? f->resolved_type : NULL;
}

static const Iron_Type *hidden_capture(const Iron_Node *from, int i, bool *var) {
    const Iron_CaptureEntry *e = &((const Iron_LambdaExpr *)from)->captures[i];
    *var = e->is_mutable;
    return e->type ? e->type : e->sym ? e->sym->type : NULL;
}

/* ... of a closure of a library, as its stub states them (#3712). */
static const Iron_Type *hidden_stub_part(const Iron_Node *from, int i, bool *var) {
    bool heap;
    return iron_borrow_stub_capture(from, i, var, &heap);
}

static int locks_to(const Iron_Type *t, const void *want);
static bool each_lock_alone(const Iron_Type *t, const void *want, const void ***seen, int depth);
static bool takes_an_item(const Iron_Node *body);

static void hidden_note(HiddenPass *p, const char *iface, const Iron_Type *fn, bool promised,
                        const Iron_Node *from, int n, HiddenPart part) {
    const void **types = NULL, **seen = NULL;
    bool var = false;
    for (int i = 0; i < n; i++) reach_types_in(part(from, i, &var), &types, &seen, LOCKS_CLOSED, 0);
    arrfree(seen);
    /* A lambda that reaches an object with no lock is no `threadsafe func`
     * (E0840), and often one of the same signature is. */
    if (promised && !fn->func.is_threadsafe && arrlen(types)) {
        arrfree(types);
        return;
    }
    if (p->stage == HIDDEN_OPEN) {
        HiddenRow *r = arrlen(types) ? hidden_row(iface, fn, promised, true) : NULL;
        for (ptrdiff_t k = 0; k < arrlen(types); k++)
            if (!in_types(r->types, types[k])) { arrput(r->types, types[k]); p->changed = true; }
    } else if (p->stage == HIDDEN_HELD) {
        const void **held = NULL;
        for (int i = 0; i < n; i++) reach_types_in(part(from, i, &var), &held, &seen, LOCKS_ALL, 0);
        HiddenRow *r = arrlen(held) ? hidden_row(iface, fn, promised, true) : NULL;
        for (ptrdiff_t k = 0; k < arrlen(held); k++)
            if (!in_types(r->types, held[k]) && !held_type(r, held[k])) {
                arrput(r->held, ((HeldType){ held[k], true, true }));
                p->changed = true;
            }
        /* (A lambda that takes nothing hands on, or fills, the channel.) */
        const void **taken = NULL;
        arrfree(seen);
        seen = NULL;
        bool takes = from->kind != IRON_NODE_LAMBDA || takes_an_item(((const Iron_LambdaExpr *)from)->body);
        for (int i = 0; takes && i < n; i++) reach_types_in(part(from, i, &var), &taken, &seen, LOCKS_ITEMS, 0);
        for (ptrdiff_t k = 0; k < arrlen(taken); k++) {
            if (in_types(held, taken[k])) continue;
            r = hidden_row(iface, fn, promised, true);
            if (in_types(r->items, taken[k])) continue;
            arrput(r->items, taken[k]);
            p->changed = true;
        }
        arrfree(taken);
        arrfree(held);
        arrfree(seen);
    } else {
        HiddenRow *r = hidden_row(iface, fn, promised, false);
        for (ptrdiff_t k = 0; r && k < arrlen(r->held); k++) {
            int locks = 0;
            for (int i = 0; i < n && locks < 2 && r->held[k].one; i++) {
                var = false;
                const Iron_Type *t = part(from, i, &var);
                int more = locks_to(t, r->held[k].type);
                locks += var && more ? 2 : more;
            }
            if (locks > 1) { r->held[k].one = false; p->changed = true; }
            for (int i = 0; i < n && r->held[k].alone; i++) {
                const void **met = NULL;
                if (!each_lock_alone(part(from, i, &var), r->held[k].type, &met, 0)) {
                    r->held[k].alone = false;
                    p->changed = true;
                }
                arrfree(met);
            }
        }
    }
    arrfree(types);
}

/* What a hidden value may be: the objects that implement an interface and
 * the lambdas that capture something. */
static bool hidden_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    const Iron_Node ***sources = v->ctx;
    const Iron_LambdaExpr *le = n->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)n : NULL;
    if (le && le->capture_count > 0 && le->resolved_type && le->resolved_type->kind == IRON_TYPE_FUNC)
        arrput(*sources, (const Iron_Node *)n);
    return true;
}

static const Iron_Node **hidden_sources(const Iron_Program *program) {
    const Iron_Node **sources = NULL;
    Iron_Visitor v = { &sources, hidden_lambda_visit, NULL };
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_OBJECT_DECL && ((const Iron_ObjectDecl *)d)->implements_count > 0)
            arrput(sources, (const Iron_Node *)d);
        else if (iron_borrow_stub_closure(d) == IRON_STUB_ONE_CLOSURE)
            arrput(sources, (const Iron_Node *)d);
        else if (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL)
            iron_ast_walk(d, &v);
    }
    return sources;
}

/* ── May a function value leave a task running? (#3702) ─────────────────────
 *
 * `await t` ends what `t` did only when nothing it called left a task
 * running (task_unended). A call through a function value whose body is not
 * in view may run any lambda, and any function named as a value, of that
 * type. It leaves none when no task is started in the bodies of those, nor
 * in those of what they may call, awaited or not. The bodies are read, not
 * their summaries, which are not final while they are made; a declaration
 * without its body (of the standard library) has a summary of its own.
 * With the stub of a library in the program the answer is that it may: the
 * library's lambdas are not in it. */
typedef struct {
    const Iron_Type *type;
    bool may;
} FnLeaves;

static _Thread_local FnLeaves *g_fn_leaves;            /* stb_ds */
static _Thread_local const Iron_Node **g_fn_values;    /* stb_ds: lambdas, names of functions */
static _Thread_local bool g_fn_values_read;
static _Thread_local bool g_fn_unknown;                /* a library, or a block that starts a task */

static void fn_leaves_free(void) {
    arrfree(g_fn_leaves);
    arrfree(g_fn_values);
    g_fn_leaves = NULL;
    g_fn_values = NULL;
    g_fn_values_read = g_fn_unknown = false;
}

typedef struct {
    const Iron_Program *program;
    const Iron_BorrowSummaries *summaries;
    struct { const void *key; char value; } *seen;     /* declarations read */
    struct { char *key; char value; } *names;          /* method names read */
    const Iron_Type **types;                           /* stb_ds: function types called */
    bool may;
} FnScan;

static void fn_scan_decl(FnScan *k, const Iron_Node *d);
static bool sends_handle(const Iron_Type *t, Iron_ThreadPart *part);

static bool type_is_open(const Iron_Type *t, int depth) {
    if (!t || depth > 32) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_GENERIC_PARAM: case IRON_TYPE_ERROR: return true;
        case IRON_TYPE_NULLABLE: return type_is_open(t->nullable.inner, depth + 1);
        case IRON_TYPE_RC:       return type_is_open(t->rc.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:  return type_is_open(t->weak_rc.inner, depth + 1);
        case IRON_TYPE_PTR:      return type_is_open(t->ptr.pointee, depth + 1);
        case IRON_TYPE_ARRAY:    return type_is_open(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (type_is_open(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_FUNC:
            for (int i = 0; i < t->func.param_count; i++)
                if (type_is_open(t->func.param_types[i], depth + 1)) return true;
            return t->func.return_type && type_is_open(t->func.return_type, depth + 1);
        case IRON_TYPE_INT: case IRON_TYPE_FLOAT: case IRON_TYPE_BOOL: case IRON_TYPE_STRING:
        case IRON_TYPE_VOID: case IRON_TYPE_INTERFACE:
            return false;
        case IRON_TYPE_OBJECT:
            /* (Of a generic object: an element type that is one.) */
            return (t->object.elem && type_is_open(t->object.elem, depth + 1)) ||
                   (t->object.elem2 && type_is_open(t->object.elem2, depth + 1)) ||
                   (t->object.decl && t->object.decl->generic_param_count > 0 && !t->object.elem);
        case IRON_TYPE_ENUM:
            return t->enu.decl && t->enu.decl->generic_param_count > 0;
        default:
            return iron_type_is_numeric(t) ? false : true;
    }
}

/* May a value of type `value` be what a call through one of type `called`
 * runs? Of one type, or of as many parameters when a type parameter in one
 * of them hides what it is. */
static bool may_be_called_as(const Iron_Type *value, const Iron_Type *called) {
    if (!value || !called || value->kind != IRON_TYPE_FUNC) return true;
    if (value->func.param_count != called->func.param_count) return false;
    return iron_type_same_value(value, called) || type_is_open(value, 0) || type_is_open(called, 0);
}

static const char *sig_name(const Iron_Node *sig) {
    return !sig ? NULL
        : sig->kind == IRON_NODE_FUNC_DECL   ? ((const Iron_FuncDecl *)sig)->name
        : sig->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)sig)->method_name : NULL;
}

/* Every method of the name, on whatever type, and every field that holds a
 * function under it; or every `init` of the type `name`. */
static void fn_scan_methods(FnScan *k, const char *name, bool init_of) {
    char key[256];
    int n = snprintf(key, sizeof(key), "%s%s", init_of ? "=" : "", name ? name : "");
    if (!name || n < 0 || n >= (int)sizeof(key)) { k->may = true; return; }
    if (shgeti(k->names, key) >= 0) return;
    shput(k->names, key, 1);
    int total = k->program->decl_count + k->program->prelude_decl_count;
    for (int i = 0; i < total && !k->may; i++) {
        const Iron_Node *d = k->program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_METHOD_DECL) {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
            const char *own = init_of ? (md->is_init ? md->type_name : NULL) : md->method_name;
            if (own && strcmp(own, name) == 0) fn_scan_decl(k, d);
        } else if (d->kind == IRON_NODE_INTERFACE_DECL && !init_of) {
            /* (A body an interface gives is a method of each implementor, or
             * is read here.) */
            const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)d;
            for (int m = 0; m < id->method_count; m++) {
                const char *own = sig_name(id->method_sigs[m]);
                if (own && strcmp(own, name) == 0) fn_scan_decl(k, id->method_sigs[m]);
            }
        } else if (d->kind == IRON_NODE_OBJECT_DECL) {
            /* `h.f()`: a field that holds a function. */
            const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
            if (init_of) {
                if (od->name && strcmp(od->name, name) == 0) fn_scan_decl(k, d);
                continue;
            }
            for (int f = 0; f < od->field_count; f++) {
                const Iron_Field *fd = (const Iron_Field *)od->fields[f];
                const Iron_Type *t = fd && fd->name && strcmp(fd->name, name) == 0 ? fd->resolved_type : NULL;
                while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
                if (t && t->kind == IRON_TYPE_FUNC) arrput(k->types, t);
                else if (t && type_is_open(t, 0)) k->may = true;
            }
        }
    }
}

static bool fn_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    FnScan *k = v->ctx;
    if (k->may) return false;
    if (n->kind == IRON_NODE_SPAWN) {
        k->may = true;
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        fn_scan_methods(k, ((const Iron_ConstructExpr *)n)->type_name, true);
    } else if (n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        if (ce->is_primitive_cast) return true;
        /* `Map[String, Int]()`: a type of the language has no symbol. */
        const Iron_Node *named = ce->callee && ce->callee->kind == IRON_NODE_INDEX
                                     ? ((const Iron_IndexExpr *)ce->callee)->object : ce->callee;
        const char *name = named && named->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)named)->name : NULL;
        const Iron_Symbol *sym = name && named == ce->callee ? ((const Iron_Ident *)named)->resolved_sym : NULL;
        const Iron_Type *made = ce->resolved_type;
        bool makes = name && !sym && made && made->kind == IRON_TYPE_OBJECT && made->object.decl &&
                     made->object.decl->name && strcmp(made->object.decl->name, name) == 0;
        const Iron_Type *t = ce->callee ? ((const Iron_ExprNode *)ce->callee)->resolved_type : NULL;
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (makes || (sym && sym->sym_kind == IRON_SYM_TYPE)) {
            fn_scan_methods(k, name, true);
        } else if (sym && sym->sym_kind == IRON_SYM_FUNCTION) {
            if (sym->decl_node) fn_scan_decl(k, sym->decl_node);
            else for (int i = 0; i < ce->arg_count; i++) {
                /* A function of the language that is given another one. */
                const Iron_Type *at = ce->args[i] ? ((const Iron_ExprNode *)ce->args[i])->resolved_type : NULL;
                if (!at || at->kind == IRON_TYPE_FUNC) k->may = true;
            }
        } else if (sym && sym->sym_kind == IRON_SYM_METHOD) {
            fn_scan_methods(k, sym->name, false);
        } else if (t && t->kind == IRON_TYPE_FUNC) {
            arrput(k->types, t);
        } else {
            k->may = true;
        }
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Type *ot = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
        while (ot && (ot->kind == IRON_TYPE_NULLABLE || ot->kind == IRON_TYPE_RC))
            ot = ot->kind == IRON_TYPE_RC ? ot->rc.inner : ot->nullable.inner;
        const Iron_Node *d = ot && ot->kind == IRON_TYPE_OBJECT ? iron_borrow_call_target(k->summaries, n) : NULL;
        if (d) fn_scan_decl(k, d);
        else fn_scan_methods(k, mc->method, false);
        /* A handle given to another task is used there (sends_handle). */
        Iron_ThreadPart part;
        if (mc->method && strcmp(mc->method, "send") == 0)
            for (int i = 0; i < mc->arg_count; i++)
                k->may |= !mc->args[i] || sends_handle(((const Iron_ExprNode *)mc->args[i])->resolved_type, &part);
    }
    return !k->may;
}

static void fn_scan_decl(FnScan *k, const Iron_Node *d) {
    if (k->may || hmgeti(k->seen, (const void *)d) >= 0) return;
    hmput(k->seen, (const void *)d, 1);
    const Iron_FuncDecl *fd = d->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)d : NULL;
    const Iron_MethodDecl *md = d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    bool elided = fd ? fd->body_elided : md && md->body_elided;
    if (elided) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(k->summaries, d);
        if (!s || s->detaches || s->incomplete) { k->may = true; return; }
    }
    if (elided || iron_borrow_decl_is_foreign(d)) {
        /* It may call what it is given. */
        Iron_Node *const *params = fd ? fd->params : md ? md->params : NULL;
        int count = fd ? fd->param_count : md ? md->param_count : 0;
        for (int i = 0; i < count; i++) {
            const Iron_Type *t = params[i] ? ((const Iron_Param *)params[i])->resolved_type : NULL;
            while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
            if (t && t->kind == IRON_TYPE_FUNC) arrput(k->types, t);
            if (t && t->kind == IRON_TYPE_GENERIC_PARAM) t = t->generic_param.constraint;
            else if (!t || t->kind == IRON_TYPE_ERROR) k->may = true;
            const Iron_InterfaceDecl *id = t && t->kind == IRON_TYPE_INTERFACE ? t->interface.decl : NULL;
            for (int m = 0; id && m < id->method_count; m++)
                fn_scan_methods(k, sig_name(id->method_sigs[m]), false);
        }
        return;
    }
    Iron_Visitor v = { k, fn_scan_visit, NULL };
    iron_ast_walk((Iron_Node *)d, &v);
}

/* Every lambda and every function named as a value: a name that is not what
 * a call calls. */
static bool fn_values_visit(Iron_Visitor *v, Iron_Node *n) {
    const Iron_Node ***callees = v->ctx;
    if (n->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)n)->callee)
        arrput(*callees, (const Iron_Node *)((const Iron_CallExpr *)n)->callee);
    if (n->kind == IRON_NODE_LAMBDA) arrput(g_fn_values, (const Iron_Node *)n);
    if (n->kind != IRON_NODE_IDENT) return true;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    if (!sym || sym->sym_kind != IRON_SYM_FUNCTION || !sym->decl_node) return true;
    bool called = arrlen(*callees) && arrlast(*callees) == n;
    if (!called) arrput(g_fn_values, (const Iron_Node *)n);
    return true;
}

static bool fn_leaves(const Iron_Program *program, const Iron_BorrowSummaries *summaries,
                      const Iron_Type *called) {
    if (!program) return true;
    int total = program->decl_count + program->prelude_decl_count;
    if (!g_fn_values_read) {
        g_fn_values_read = true;
        FnScan blocks = { .program = program, .summaries = summaries };
        sh_new_strdup(blocks.names);
        for (int i = 0; i < total; i++) {   /* (all of them: function_takes_global) */
            Iron_Node *d = program->decls[i];
            if (!d) continue;
            if (d->span.filename && iron_borrow_is_library_stub(d->span.filename)) g_fn_unknown = true;
            const Iron_Node **callees = NULL;
            Iron_Visitor v = { &callees, fn_values_visit, NULL };
            iron_ast_walk(d, &v);
            arrfree(callees);
            const Iron_MethodDecl *md = d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
            /* What runs with no call written for it. */
            static const char *const unwritten[] = { "hash", "equals", "compare", "clone", "to_string" };
            bool runs = md && (md->is_drop || md->is_copy);
            for (size_t u = 0; md && md->method_name && u < sizeof(unwritten) / sizeof(unwritten[0]); u++)
                runs |= strcmp(md->method_name, unwritten[u]) == 0;
            if (runs && !g_fn_unknown) fn_scan_decl(&blocks, d);
            g_fn_unknown |= blocks.may || arrlen(blocks.types) > 0;
        }
        hmfree(blocks.seen);
        shfree(blocks.names);
        arrfree(blocks.types);
    }
    if (g_fn_unknown || !called || called->kind != IRON_TYPE_FUNC) return true;
    for (ptrdiff_t i = 0; i < arrlen(g_fn_leaves); i++)
        if (g_fn_leaves[i].type == called || iron_type_same_value(g_fn_leaves[i].type, called))
            return g_fn_leaves[i].may;
    FnScan k = { .program = program, .summaries = summaries };
    sh_new_strdup(k.names);
    arrput(k.types, called);
    for (ptrdiff_t at = 0; at < arrlen(k.types) && !k.may; at++) {
        bool any = false, again = false;
        for (ptrdiff_t j = 0; j < at && !again; j++)
            again = k.types[j] == k.types[at] || iron_type_same_value(k.types[j], k.types[at]);
        if (again) continue;
        for (ptrdiff_t i = 0; i < arrlen(g_fn_values) && !k.may; i++) {
            const Iron_Node *f = g_fn_values[i];
            if (!may_be_called_as(((const Iron_ExprNode *)f)->resolved_type, k.types[at])) continue;
            any = true;
            fn_scan_decl(&k, f->kind == IRON_NODE_LAMBDA ? f : ((const Iron_Ident *)f)->resolved_sym->decl_node);
        }
        /* A value that nothing in the program makes comes from elsewhere. */
        if (!any) k.may = true;
    }
    bool may = k.may;
    hmfree(k.seen);
    shfree(k.names);
    arrfree(k.types);
    arrput(g_fn_leaves, ((FnLeaves){ called, may }));
    return may;
}

static void hidden_free(void) {
    fn_leaves_free();
    for (ptrdiff_t i = 0; i < arrlen(g_hidden); i++) {
        arrfree(g_hidden[i].types);
        arrfree(g_hidden[i].held);
        arrfree(g_hidden[i].items);
    }
    arrfree(g_hidden);
    g_hidden = NULL;
    arrfree(g_hidden_any.types);
    g_hidden_any.types = NULL;
    g_hidden_any_on = false;
    arrfree(g_impls);
    g_impls = NULL;
    g_hidden_on = false;
}

/* What a handle written in the program shares: a `shared [T]` is an object
 * no declaration of the program shows. */
static bool hidden_any_visit(Iron_Visitor *v, Iron_Node *n) {
    (void)v;
    const Iron_Type *t = n->kind == IRON_NODE_IDENT || n->kind == IRON_NODE_FIELD_ACCESS || n->kind == IRON_NODE_CALL ||
                                 n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_RC
                             ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    const void *decl = t && t->kind == IRON_TYPE_RC ? shared_decl(t->rc.inner) : NULL;
    if (decl && !in_types(g_hidden_any.types, decl)) arrput(g_hidden_any.types, decl);
    return true;
}

static bool hidden_any_wanted(const Iron_Program *program) {
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++)
        if (iron_borrow_stub_closure(program->decls[i]) == IRON_STUB_ANY_CLOSURE) return true;
    return false;
}

/* Every object of the program. */
static void hidden_any_fill(const Iron_Program *program) {
    if (!program || arrlen(g_hidden_any.types)) return;
    int total = program->decl_count + program->prelude_decl_count;
    Iron_Visitor v = { NULL, hidden_any_visit, NULL };
    for (int i = 0; i < total; i++) {
        Iron_Node *d = program->decls[i];
        if (d && d->kind == IRON_NODE_OBJECT_DECL && !in_types(g_hidden_any.types, d))
            arrput(g_hidden_any.types, (const void *)d);
        if (d) iron_ast_walk(d, &v);
    }
}

/* Every implementor and every lambda, once. */
static bool hidden_pass(const Iron_Node *const *sources, int stage) {
    HiddenPass p = { stage, false };
    for (ptrdiff_t i = 0; i < arrlen(sources); i++) {
        const Iron_Node *n = sources[i];
        if (n->kind == IRON_NODE_LAMBDA) {
            /* A `threadsafe func` is a `func` too. */
            const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)n;
            for (int promised = 0; promised < 2; promised++)
                hidden_note(&p, NULL, le->resolved_type, promised, n, le->capture_count, hidden_capture);
            continue;
        }
        if (n->kind == IRON_NODE_FUNC_DECL) {
            const Iron_FuncDecl *fd = (const Iron_FuncDecl *)n;
            for (int promised = 0; promised < 2; promised++)
                hidden_note(&p, NULL, ((const Iron_Param *)fd->params[0])->resolved_type, promised, n,
                            fd->param_count - 1, hidden_stub_part);
            continue;
        }
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)n;
        for (int k = 0; k < od->implements_count; k++)
            if (od->implements_names[k])
                hidden_note(&p, od->implements_names[k], NULL, false, n, od->field_count, hidden_field);
    }
    return p.changed;
}

static void hidden_build(const Iron_Program *program) {
    hidden_free();
    if (!program) return;
    g_hidden_on = true;
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)program->decls[i];
        if (!od || od->kind != IRON_NODE_OBJECT_DECL || !od->name) continue;
        for (int k = 0; k < od->implements_count; k++)
            if (od->implements_names[k]) arrput(g_impls, ((ImplRow){ od->implements_names[k], od->name, od }));
    }
    /* A field of an implementor may itself be an interface value, and a
     * capture a closure: until nothing is added. The third stage starts
     * from one lock for all: a value that holds another such value has the
     * lock of that one, and since a value is made of finite parts, `one`
     * stands until a part of some implementor shows two. */
    g_hidden_any_on = hidden_any_wanted(program);
    if (g_hidden_any_on) hidden_any_fill(program);
    const Iron_Node **sources = hidden_sources(program);
    for (int stage = HIDDEN_OPEN; stage <= HIDDEN_COUNT; stage++)
        while (hidden_pass(sources, stage)) {}
    arrfree(sources);
}

static uint64_t hidden_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

static uint64_t hidden_str(uint64_t h, const char *s) {
    for (; s && *s; s++) h = hidden_mix(h, (unsigned char)*s);
    return hidden_mix(h, 0xff);
}

static uint64_t hidden_sig(const Iron_Type *t, int depth) {
    if (!t || depth > 16) return 7;
    uint64_t h = hidden_mix(0x51, (uint64_t)t->kind);
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC:
            for (int i = 0; i < t->func.param_count; i++)
                h = hidden_mix(h, hidden_sig(t->func.param_types[i], depth + 1));
            return hidden_mix(h, hidden_sig(t->func.return_type, depth + 1));
        case IRON_TYPE_RC:       return hidden_mix(h, hidden_sig(t->rc.inner, depth + 1));
        case IRON_TYPE_WEAK_RC:  return hidden_mix(h, hidden_sig(t->weak_rc.inner, depth + 1));
        case IRON_TYPE_NULLABLE: return hidden_mix(h, hidden_sig(t->nullable.inner, depth + 1));
        case IRON_TYPE_ARRAY:    return hidden_mix(h, hidden_sig(t->array.elem, depth + 1));
        case IRON_TYPE_OBJECT:
            h = hidden_str(h, t->object.decl ? t->object.decl->name : NULL);
            h = hidden_mix(h, hidden_sig(t->object.elem, depth + 1));
            return hidden_mix(h, hidden_sig(t->object.elem2, depth + 1));
        case IRON_TYPE_INTERFACE:
            return hidden_str(h, t->interface.decl ? t->interface.decl->name : NULL);
        default:
            return h;
    }
}

static bool function_locks_given(const Iron_BorrowSummary *s);

/* The declarations of the program, then the functions its globals hold. */
static int functions_count(const Ctx *c) {
    int codes = 0;
    (void)iron_borrow_global_codes(c->summaries, &codes);
    return c->program ? c->program->decl_count + c->program->prelude_decl_count + codes : 0;
}

static const Iron_Node *functions_at(const Ctx *c, int i) {
    int total = c->program->decl_count + c->program->prelude_decl_count, codes = 0;
    return i < total ? c->program->decls[i] : iron_borrow_global_codes(c->summaries, &codes)[i - total];
}
static uint64_t global_items_hash(const Iron_Program *program, uint64_t h);
static bool type_takes_global(Iron_Program *program, const Iron_BorrowSummaries *summaries, const Iron_Type *t);

uint64_t iron_borrow_hidden_reach_hash(Iron_Program *program, const Iron_BorrowSummaries *summaries) {
    hidden_build(program);
    uint64_t h = 0x68696464;
    /* Which function and interface values may hide state (#1467). */
    iron_thread_hidden_build(program, NULL);
    h = hidden_mix(h, iron_thread_hidden_hash());
    iron_thread_hidden_free();
    for (ptrdiff_t i = 0; i < arrlen(g_hidden_any.types); i++)
        h = hidden_str(hidden_mix(h, 0xa17), type_name_of(g_hidden_any.types[i]));
    for (ptrdiff_t i = 0; i < arrlen(g_hidden); i++) {
        const HiddenRow *r = &g_hidden[i];
        h = r->iface ? hidden_str(h, r->iface) : hidden_mix(h, hidden_sig(r->fn, 0) + r->promised);
        for (ptrdiff_t k = 0; k < arrlen(r->types); k++)
            h = hidden_str(h, type_name_of(r->types[k]));
        for (ptrdiff_t k = 0; k < arrlen(r->held); k++)
            h = hidden_mix(hidden_str(h, type_name_of(r->held[k].type)), (r->held[k].one ? 3 : 5) + (r->held[k].alone ? 8 : 0));
        for (ptrdiff_t k = 0; k < arrlen(r->items); k++)
            h = hidden_mix(hidden_str(h, type_name_of(r->items[k])), 7);
    }
    for (ptrdiff_t i = 0; i < arrlen(g_impls); i++)
        h = hidden_str(hidden_str(h, g_impls[i].iface), g_impls[i].type);
    /* Which objects may be in two locks (lone_object). */
    Ctx locks = { .program = program, .summaries = summaries };
    lock_stores(&locks);
    h = hidden_mix(h, locks.mixed_any ? 11 : 13);
    for (ptrdiff_t i = 0; i < arrlen(locks.mixed_at); i++) {
        const MixedAt *at = &locks.mixed_at[i];
        h = hidden_str(hidden_mix(h, at->set ? 17 : 19), type_name_of(at->type));
        h = hidden_mix(h, at->decl->kind);
        if (at->decl->kind == IRON_NODE_FUNC_DECL) h = hidden_str(h, ((const Iron_FuncDecl *)at->decl)->name);
        if (at->decl->kind == IRON_NODE_METHOD_DECL)
            h = hidden_str(hidden_str(h, ((const Iron_MethodDecl *)at->decl)->type_name),
                           ((const Iron_MethodDecl *)at->decl)->method_name);
    }
    ctx_release(&locks);
    /* What a function value may do beside a lock (beside_of_values). */
    const Ctx all = { .program = program, .summaries = summaries };
    for (int i = 0; i < functions_count(&all); i++) {
        const Iron_Node *of = functions_at(&all, i);
        const Iron_BorrowSummary *s = of ? iron_borrow_summary_of(summaries, of) : NULL;
        for (int k = 0; s && k < s->beside_count; k++)
            h = hidden_mix(hidden_str(h, s->beside[k].name), (s->beside[k].write ? 23 : 29) + (s->beside[k].given ? 8 : 0));
        if (s && function_locks_given(s)) h = hidden_mix(h, 41);
    }
    /* What the global channels hand to a function that takes from one. */
    h = global_items_hash(program, h);
    /* Which types of function may leave a task running. (A type that no
     * value has is one that may.) */
    (void)fn_leaves(program, summaries, NULL);
    for (ptrdiff_t i = 0; i < arrlen(g_fn_values); i++) {
        const Iron_Type *t = ((const Iron_ExprNode *)g_fn_values[i])->resolved_type;
        if (!fn_leaves(program, summaries, t)) h = hidden_mix(h, hidden_sig(t, 0));
        if (type_takes_global(program, summaries, t)) h = hidden_mix(h, hidden_sig(t, 1) + 13);
    }
    hidden_free();
    return h;
}

/* The tables a walk of a type meets, for the walks that ask (reached_of):
 * the declaration of `Map` or `Set` does not say which. NULL for one that
 * only the hidden-reach table knows, which keeps declarations. */
static _Thread_local const Iron_Type ***g_reach_tables;   /* stb_ds */

static bool is_table_decl(const void *decl) {
    const Iron_ObjectDecl *od = decl;
    return od && od->kind == IRON_NODE_OBJECT_DECL && od->name && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0);
}

static void reach_table(const Iron_Type *table) {
    if (!g_reach_tables) return;
    for (ptrdiff_t i = 0; i < arrlen(*g_reach_tables); i++) {
        const Iron_Type *had = (*g_reach_tables)[i];
        if (had == table || (had && table && iron_type_equals(had, table))) return;
    }
    arrput(*g_reach_tables, table);
}

/* What a value of the row reaches; with `held`, what its locks hold too. */
static void reach_hidden(const HiddenRow *r, const void ***out, int locks) {
    bool held = locks >= LOCKS_ALL;
    ptrdiff_t open = r ? arrlen(r->types) : 0;
    for (ptrdiff_t k = 0; r && locks == LOCKS_ITEMS && k < arrlen(r->items); k++)
        if (!in_types(*out, r->items[k])) arrput(*out, r->items[k]);
    for (ptrdiff_t k = 0; r && k < open + (held ? arrlen(r->held) : 0); k++) {
        const void *type = k < open ? r->types[k] : r->held[k - open].type;
        if (!in_types(*out, type)) arrput(*out, type);
        if (is_table_decl(type)) reach_table(NULL);
    }
}

/* The handles a walk stops at, for the walk that asks (only_under): each is to
 * something with a lock of its own.
 * And the interface and function values it meets, which may hide one. */
static _Thread_local const Iron_Type ***g_reach_inner;   /* stb_ds */
/* And at every lock: the walk is of what several readers hold at once. */
static _Thread_local bool g_reach_shared;

static void reach_types_in(const Iron_Type *t, const void ***out, const void ***seen, int locks,
                           int depth) {
    if (!t || depth > 64) return;
    switch ((int)t->kind) {
        /* (Such a value does not say whether its locks are its own.) */
        case IRON_TYPE_INTERFACE:
        case IRON_TYPE_FUNC:
            if (g_reach_inner) arrput(*g_reach_inner, t);
            reach_hidden(hidden_row_of(t), out, locks);
            return;
        case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC: {
            const Iron_Type *in = t->kind == IRON_TYPE_RC ? t->rc.inner : t->weak_rc.inner;
            Iron_ThreadPart part;
            if (!in) return;
            /* A handle to a lock is sendable, and what the lock holds is
             * still reached through it. */
            bool safe = !iron_sync_handle_target(in) && !iron_thread_unsafe_type(t, false, false, &part);
            if (g_reach_inner && (safe || iron_sync_handle_target(in))) {
                arrput(*g_reach_inner, in);
                return;
            }
            if (safe && locks < LOCKS_ALL) return;
            /* (Nothing of the object itself can be written.) */
            const void *decl = safe ? NULL : shared_decl(in);
            if (decl) {
                bool had = false;
                for (ptrdiff_t i = 0; !had && i < arrlen(*out); i++) had = (*out)[i] == decl;
                /* A table inside another is of the same declaration, and
                 * what it holds is not what the outer one does. */
                if (is_table_decl(decl)) reach_table(in);
                else if (had) return;
                if (!had) arrput(*out, decl);
            }
            reach_types_in(in, out, seen, locks, depth + 1);
            return;
        }
        /* A checked pointer (`h: *Holder`) lends the value it points to. */
        case IRON_TYPE_PTR: if (!t->ptr.is_unchecked) reach_types_in(t->ptr.pointee, out, seen, locks, depth + 1); return;
        case IRON_TYPE_NULLABLE: reach_types_in(t->nullable.inner, out, seen, locks, depth + 1); return;
        case IRON_TYPE_ARRAY:    reach_types_in(t->array.elem, out, seen, locks, depth + 1); return;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                reach_types_in(t->tuple.elem_types[i], out, seen, locks, depth + 1);
            return;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return;
            /* A tree (`Fork(Tree, Tree)`) is walked once. */
            if (enum_met(t, seen)) return;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    reach_types_in(t->enu.variant_payload_types[v][k], out, seen, locks, depth + 1);
            }
            return;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return;
            /* A lock holds its value; a channel's items are handed over. */
            if (iron_sync_type(t)) {
                if (g_reach_inner && g_reach_shared && (is_named_object(t, "Mutex") || is_named_object(t, "RWLock"))) {
                    arrput(*g_reach_inner, t);
                    return;
                }
                if (locks && (is_named_object(t, "Mutex") || is_named_object(t, "RWLock") || is_guard(t)))
                    reach_types_in(t->object.elem, out, seen, locks, depth + 1);
                if (locks == LOCKS_ITEMS && is_named_object(t, "Channel") && t->object.elem) {
                    /* (One that needs no lock to be shared, or has it. A handle
                     * that may not be shared is not sent at all.) */
                    Iron_ThreadPart part;
                    if (!iron_thread_unsafe_type(t->object.elem, false, false, &part))
                        reach_types_in(t->object.elem, out, seen, locks, depth + 1);
                }
                return;
            }
            reach_types_in(t->object.elem, out, seen, locks, depth + 1);
            reach_types_in(t->object.elem2, out, seen, locks, depth + 1);
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return;
            arrput(*seen, (const void *)od);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f) reach_types_in(f->resolved_type, out, seen, locks, depth + 1);
            }
            return;
        }
        default:
            return;
    }
}

/* A value lent to a `*T` parameter stands in the tree as the address of
 * its place: the place itself, or `n`. */
static const Iron_Node *lent_place(const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_UNARY) return n;
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    return t && t->kind == IRON_TYPE_PTR && !t->ptr.is_unchecked ? ((const Iron_UnaryExpr *)n)->operand : n;
}

static bool keeps_value(Ctx *c, const Iron_Node *var);

/* Is a copy of a value of this type another name for what it reaches? A
 * handle is, and so is a function value: its captures are made once. */
static bool copy_is_same(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return is_handle(t) || (t && t->kind == IRON_TYPE_FUNC);
}

static const Iron_Node *steady_place(Ctx *c, const Iron_Node *n, int depth);

/* What the `val` field `name` of the local `base` was given: `m` for the
 * field of `val f = Fin(m)`, when the object has no `init` of its own, so
 * that its fields are its arguments in order. NULL when that is not so. */
static const Iron_Node *field_given(Ctx *c, const Iron_Node *base, const char *name) {
    const Iron_Symbol *sym = base->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)base)->resolved_sym : NULL;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count ||
        ((const Iron_ValDecl *)d)->is_global)
        return NULL;
    const Iron_Node *made = ((const Iron_ValDecl *)d)->init;
    if (made && made->kind == IRON_NODE_RC) made = ((const Iron_RcExpr *)made)->inner;
    if (!made || (made->kind != IRON_NODE_CONSTRUCT && made->kind != IRON_NODE_CALL) ||
        iron_borrow_call_target(c->summaries, made))
        return NULL;
    Iron_Node *const *args = NULL;
    int count = 0;
    if (made->kind == IRON_NODE_CONSTRUCT) {
        if (((const Iron_ConstructExpr *)made)->desugared) return NULL;
        args = ((const Iron_ConstructExpr *)made)->args;
        count = ((const Iron_ConstructExpr *)made)->arg_count;
    } else {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)made;
        const Iron_Symbol *type = ce->callee && ce->callee->kind == IRON_NODE_IDENT
                                      ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
        if (ce->desugared || ce->is_primitive_cast || !type || type->sym_kind != IRON_SYM_TYPE) return NULL;
        args = ce->args;
        count = ce->arg_count;
    }
    const Iron_Type *t = ((const Iron_ExprNode *)made)->resolved_type;
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT && !iron_sync_type(t) ? t->object.decl : NULL;
    if (!od || od->field_count != count) return NULL;
    for (int i = 0; i < count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, name) == 0) return f->is_var ? NULL : args[i];
    }
    return NULL;
}

/* ... when that is another name for one object. (An object is copied.) */
static const Iron_Node *made_from(Ctx *c, const Iron_Node *base, const char *name) {
    const Iron_Node *given = field_given(c, base, name);
    return given && copy_is_same(((const Iron_ExprNode *)given)->resolved_type) ? given : NULL;
}

/* `o` for the local `base` declared as `val z = o`, an object that is copied,
 * when its field `name` is a handle or a function value and no `copy` block
 * of the program runs.
 * NULL otherwise. */
static const Iron_Node *copied_from(const Iron_Node *base, const char *name) {
    const Iron_Symbol *sym = base->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)base)->resolved_sym : NULL;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count ||
        ((const Iron_ValDecl *)d)->is_global)
        return NULL;
    const Iron_Node *from = ((const Iron_ValDecl *)d)->init;
    if (!from || (from->kind != IRON_NODE_IDENT && from->kind != IRON_NODE_FIELD_ACCESS)) return NULL;
    const Iron_Type *t = ((const Iron_ExprNode *)from)->resolved_type;
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT && !iron_sync_type(t) ? t->object.decl : NULL;
    if (!od || iron_borrow_copy_block_in(t)) return NULL;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, name) == 0) return !f->is_var && copy_is_same(f->resolved_type) ? from : NULL;
    }
    return NULL;
}

/* The `val` field `name` of the value a steady place names. */
static const Iron_Node *steady_field(Ctx *c, const Iron_Node *base, const char *name, int depth) {
    const Iron_Node *from = depth <= 32 ? made_from(c, base, name) : NULL;
    if (from) from = steady_place(c, from, depth + 1);
    if (from) return from;
    /* A `val` handle in a copy of an object is to the same object. */
    from = depth <= 32 ? copied_from(base, name) : NULL;
    const Iron_Node *whole = from ? steady_place(c, from, depth + 1) : NULL;
    if (whole) return steady_field(c, whole, name, depth + 1);
    Iron_FieldAccess *at = c->arena ? ARENA_ALLOC(c->arena, Iron_FieldAccess) : NULL;
    if (!at) return NULL;
    memset(at, 0, sizeof(*at));
    at->span = base->span;
    at->kind = IRON_NODE_FIELD_ACCESS;
    at->object = (Iron_Node *)base;
    at->field = name;
    return (const Iron_Node *)at;
}

/* `h` of `h.weak()` and `h.shared()`: another handle to the same object. */
static const Iron_Node *same_handle(Ctx *c, const Iron_Node *n) {
    if (n->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    const Iron_Type *ot = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (mc->arg_count || !mc->method || !is_handle(ot) || iron_borrow_call_target(c->summaries, n) ||
        (strcmp(mc->method, "weak") != 0 && strcmp(mc->method, "shared") != 0))
        return NULL;
    return mc->object;
}

/* The place `n` names, when it names one object wherever it is written: a
 * `val`, a parameter, a `var` that is never given another value, or a
 * chain of `val` fields of one. A local copy of a handle or of a function
 * value stands for the place it was copied from (`val m2 = m`, #1405; `val d = app.b`; what a
 * `weak` handle gives back), so that both names are one. NULL otherwise. */
static const Iron_Node *steady_place(Ctx *c, const Iron_Node *n, int depth) {
    n = lent_place(n);
    if (!n || depth > 32) return NULL;
    const Iron_Node *same = same_handle(c, n);
    if (same) return steady_place(c, same, depth + 1);
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)n;
        const Iron_Field *f = iron_thread_field(fa, NULL);
        if (!f || f->is_var) return NULL;
        const Iron_Node *base = steady_place(c, fa->object, depth + 1);
        return base ? steady_field(c, base, fa->field, depth + 1) : NULL;
    }
    if (n->kind != IRON_NODE_IDENT || !((const Iron_Ident *)n)->resolved_sym) return NULL;
    const Iron_Node *d = ((const Iron_Ident *)n)->resolved_sym->decl_node;
    if (!d) return NULL;
    if (d->kind == IRON_NODE_PARAM) return ((const Iron_Param *)d)->is_var ? NULL : n;
    if (d->kind == IRON_NODE_PATTERN) return n;
    const Iron_Node *init = NULL;
    if (d->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        /* A name of a destructuring is a binding of its own (#1722): the
         * names of one share its declaration (same_place). */
        if (vd->binding_count > 0 || vd->is_global) return n;
        init = vd->init;
    } else if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        if (vd->is_global || !vd->init || !keeps_value(c, d)) return NULL;
        init = vd->init;
    } else {
        return NULL;
    }
    if (init && init->kind == IRON_NODE_METHOD_CALL) {
        init = same_handle(c, init);
        if (!init) return n;
    }
    const Iron_Type *it = init && (init->kind == IRON_NODE_IDENT || init->kind == IRON_NODE_FIELD_ACCESS)
                              ? ((const Iron_ExprNode *)init)->resolved_type : NULL;
    const Iron_Node *from = copy_is_same(it) ? steady_place(c, init, depth + 1) : NULL;
    return from ? from : n;
}

/* `l`, `p.l`, `p.q.l`: a lock that is named (steady_place). */
static const Iron_Node *lock_place(Ctx *c, const Iron_Node *n) {
    const Iron_Type *t = n ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!is_named_object(t, "Mutex") && !is_named_object(t, "RWLock")) return NULL;
    return steady_place(c, n, 0);
}

/* ── The lock inside a value (#3700) ─────────────────────────────────────────
 *
 * `b.put()` reaches what the lock of `b` holds, under that lock. Two such
 * calls are ordered when they mean one lock, which `b` names when the
 * object is reached from it through one lock and no other: by a chain of
 * `val` fields, behind handles or not. Then the lock is that chain written
 * after `b`, as the code of `put` would write it after `self`.
 *
 * An interface or a function value on the way does not show the rest of
 * the chain. When the table says it is one lock whatever the value is
 * (HeldType), the value and the object it is asked for stand for it: the
 * chain ends in the name of that type, which no field of such a value has
 * (#3702). */
enum { LOCK_PATH_MAX = 16 };

typedef struct {
    const void *want;                     /* the object asked about */
    const char *at[LOCK_PATH_MAX];        /* the fields to the type walked */
    int         depth;
    const char *found[LOCK_PATH_MAX];
    int         found_depth;
    bool        hidden;                   /* the last of `found` is a HeldType, */
    bool        many;                     /* and not of one lock for every value */
    int         locks;                    /* locks it is reached through: 2 is many */
    const void *open[LOCK_PATH_MAX];      /* the object types around */
    int         open_count;
} LockPath;

static bool type_reaches(const Iron_Type *t, const void *want, int locks) {
    const void **types = NULL, **seen = NULL;
    reach_types_in(t, &types, &seen, locks, 0);
    bool found = false;
    for (ptrdiff_t i = 0; !found && i < arrlen(types); i++) found = types[i] == want;
    arrfree(types);
    arrfree(seen);
    return found;
}

/* Is `want` reached from what `lock` holds, and only with that lock held?
 * A handle inside it to another lock, or to an object with one, is copied
 * out and used when this one is released (`val m = pool.lock().get()[i]`), so
 * what lies behind such a handle is not guarded by `lock`. Nor is what any
 * lock inside an `RWLock` holds: with that lock a reader may write, beside the
 * other readers (`l.read().get().tab.put()`). */
static bool reached_open(const Iron_Node *x, const void *want);

static bool type_hides(const Iron_Type *t, int depth);

static bool only_under(const Iron_Type *lock, const void *want) {
    const Iron_Type **inner = NULL, ***outer = g_reach_inner;
    bool shared = g_reach_shared;
    g_reach_inner = &inner;
    g_reach_shared = is_named_object(lock, "RWLock") || is_named_object(lock, "RWReadGuard");
    bool only = type_reaches(lock->object.elem, want, LOCKS_OWN);
    g_reach_inner = outer;
    g_reach_shared = shared;
    for (ptrdiff_t i = 0; only && i < arrlen(inner); i++) {
        bool hides = inner[i]->kind == IRON_TYPE_INTERFACE || inner[i]->kind == IRON_TYPE_FUNC;
        only = hides ? !held_type(hidden_row_of(inner[i]), want) : !type_reaches(inner[i], want, LOCKS_ALL);
    }
    arrfree(inner);
    return only;
}

/* The same, and what the lock holds stays in it: the guard rule follows a
 * handle taken from the guard, but not one that a method of an interface or
 * a function value gives out, or puts in (`g.get().link(x)` on a `shared Sh`). */
static bool keeps_under(const Iron_Type *lock, const void *want) {
    return only_under(lock, want) && !type_hides(lock->object.elem, 0);
}

static void lock_path_in(LockPath *p, const Iron_Type *t);

/* A part of the value with no field name: `name` stands for it. The path is
 * the type's, so it is the same part wherever the value is used. */
static void lock_path_part(LockPath *p, const Iron_Type *t, const char *name) {
    p->at[p->depth++] = name;
    lock_path_in(p, t);
    p->depth--;
}

static void lock_path_in(LockPath *p, const Iron_Type *t) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC ||
                 (t->kind == IRON_TYPE_PTR && !t->ptr.is_unchecked)))
        t = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner
          : t->kind == IRON_TYPE_RC       ? t->rc.inner
          : t->kind == IRON_TYPE_WEAK_RC  ? t->weak_rc.inner : t->ptr.pointee;
    if (!t || p->locks > 1 || !type_reaches(t, p->want, LOCKS_ALL)) return;
    const HeldType *hidden = held_type(hidden_row_of(t), p->want);
    if (hidden) {
        if (p->depth == LOCK_PATH_MAX) { p->locks = 2; return; }
        p->locks++;
        p->many = !hidden->one;
        p->at[p->depth] = type_name_of(p->want);
        p->found_depth = p->depth + 1;
        p->hidden = true;
        memcpy(p->found, p->at, sizeof(p->found));
        return;
    }
    const Iron_ObjectDecl *od = t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (od && iron_sync_type(t)) {
        if (only_under(t, p->want)) p->locks++;
        else p->locks = 2;
        p->found_depth = p->depth;
        p->hidden = p->many = false;
        memcpy(p->found, p->at, sizeof(p->found));
        return;
    }
    bool full = p->depth == LOCK_PATH_MAX || p->open_count == LOCK_PATH_MAX;
    if (t->kind == IRON_TYPE_TUPLE && !full) {
        for (int i = 0; i < t->tuple.elem_count && p->locks < 2; i++)
            lock_path_part(p, t->tuple.elem_types[i], "(part)");
        return;
    }
    if (t->kind == IRON_TYPE_ENUM && !full && t->enu.decl && t->enu.variant_payload_types) {
        for (int i = 0; i < p->open_count; i++) full |= p->open[i] == (const void *)t->enu.decl;
        if (full) { p->locks = 2; return; }
        p->open[p->open_count++] = t->enu.decl;
        for (int v = 0; v < t->enu.decl->variant_count; v++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
            for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count && p->locks < 2; k++)
                lock_path_part(p, t->enu.variant_payload_types[v][k], "(payload)");
        }
        p->open_count--;
        return;
    }
    /* An element has no name, and an object that holds another of its type
     * has a lock at every depth. */
    bool many = !od || type_reaches(t->object.elem, p->want, LOCKS_ALL) ||
                type_reaches(t->object.elem2, p->want, LOCKS_ALL) || full;
    for (int i = 0; i < p->open_count; i++) many |= p->open[i] == (const void *)od;
    if (many) { p->locks = 2; return; }
    p->open[p->open_count++] = od;
    for (int i = 0; i < od->field_count && p->locks < 2; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || !f->resolved_type) continue;
        int before = p->locks;
        p->at[p->depth++] = f->name;
        lock_path_in(p, f->resolved_type);
        p->depth--;
        /* Another lock may be there at the next access. */
        if (f->is_var && p->locks > before) p->locks = 2;
    }
    p->open_count--;
}

/* How many locks lead from a value of type `t` to the object: 0, 1 or 2
 * for many. */
static int locks_to(const Iron_Type *t, const void *want) {
    LockPath p = { .want = want };
    lock_path_in(&p, t);
    return p.many ? 2 : p.locks;
}

static const Iron_Node *lock_behind(Ctx *c, const Iron_Node *place, const Iron_Type *t, const void *want, int depth);

/* The lock that the interface or function value `place` hides. Where the
 * code shows which value it is, the lock has the name it has there: `b.m`
 * for `val f = func() { b.put() }` and for `val s: shared Sv = b`. Elsewhere
 * the value names it, unless a value of its type may hide `many`. */
static const Iron_Node *hidden_lock(Ctx *c, const Iron_Node *place, const void *want, bool many, int depth) {
    const Iron_Node *made = place->kind == IRON_NODE_LAMBDA ? place : NULL;
    if (place->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)place)->resolved_sym;
        const Iron_Type *t = sym ? sym->type : NULL;
        while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
            t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
        if (t && t->kind == IRON_TYPE_OBJECT) return lock_behind(c, place, t, want, depth + 1);
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count)
            made = ((const Iron_ValDecl *)d)->init;
    } else if (place->kind == IRON_NODE_FIELD_ACCESS) {
        made = field_given(c, ((const Iron_FieldAccess *)place)->object, ((const Iron_FieldAccess *)place)->field);
    }
    const Iron_LambdaExpr *le = made && made->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)made : NULL;
    /* The one capture that reaches the object. (A `copy` block may give the
     * lambda's own copy of an object another lock.) */
    int reaching = 0, at = 0;
    for (int i = 0; le && i < le->capture_count; i++) {
        bool var = false;
        const Iron_Type *t = hidden_capture(made, i, &var);
        if (!t || !type_reaches(t, want, LOCKS_ALL)) continue;
        reaching += var || !le->captures[i].sym || iron_borrow_copy_block_in(t) ? 2 : 1;
        at = i;
    }
    if (reaching == 1) {
        Iron_Symbol *sym = le->captures[at].sym;
        bool var = false;
        const Iron_Type *t = hidden_capture(made, at, &var);
        Iron_Ident *id = ARENA_ALLOC(c->arena, Iron_Ident);
        if (!id) return NULL;
        memset(id, 0, sizeof(*id));
        id->span = made->span;
        id->kind = IRON_NODE_IDENT;
        id->name = sym->name;
        id->resolved_sym = sym;
        id->resolved_type = (struct Iron_Type *)t;
        const Iron_Node *lock = lock_behind(c, steady_place(c, (const Iron_Node *)id, 0), t, want, depth + 1);
        if (lock) return lock;
    }
    if (many) return NULL;
    return made == place ? NULL : steady_field(c, place, type_name_of(want), 0);
}

/* The lock under which the object `want` is reached from the value of type
 * `t` that `place` names (steady_place), and only under it; NULL when that
 * is not one lock with a name. */
static const Iron_Node *lock_behind(Ctx *c, const Iron_Node *place, const Iron_Type *t, const void *want, int depth) {
    /* (A closure may hold itself.) */
    if (!place || !c->arena || depth > 16) return NULL;
    LockPath p = { .want = want };
    lock_path_in(&p, t);
    if (p.locks != 1) return NULL;
    for (int i = 0; place && i < p.found_depth; i++)
        place = p.hidden && i == p.found_depth - 1 ? hidden_lock(c, place, want, p.many, depth)
                                                       : steady_field(c, place, p.found[i], 0);
    return place;
}

static const Iron_Node *lock_beyond(Ctx *c, const Iron_Node *place, const Iron_Type *t, const void *want) {
    return lock_behind(c, place, t, want, 0);
}

static bool same_place(const Iron_Node *a, const Iron_Node *b) {
    if (!a || !b) return false;
    /* A lock global a callee uses is named by its declaration. */
    if (a->kind == IRON_NODE_VAL_DECL || b->kind == IRON_NODE_VAL_DECL) {
        const Iron_Node *da = a->kind == IRON_NODE_IDENT && ((const Iron_Ident *)a)->resolved_sym
                                  ? ((const Iron_Ident *)a)->resolved_sym->decl_node : a;
        const Iron_Node *db = b->kind == IRON_NODE_IDENT && ((const Iron_Ident *)b)->resolved_sym
                                  ? ((const Iron_Ident *)b)->resolved_sym->decl_node : b;
        if (da == db) return da->kind == IRON_NODE_VAL_DECL;
        /* A lock declared by destructuring: the callee's lock is the
         * declaration of that name alone (lock_global_node), the other
         * side the name itself. */
        const Iron_Node *one = a->kind == IRON_NODE_VAL_DECL ? a : b;
        const Iron_Node *id = one == a ? b : a;
        if (id->kind != IRON_NODE_IDENT || !((const Iron_Ident *)id)->resolved_sym) return false;
        const Iron_Symbol *sym = ((const Iron_Ident *)id)->resolved_sym;
        const Iron_ValDecl *v = (const Iron_ValDecl *)one;
        const Iron_Node *whole = sym->decl_node;
        return v->is_global && v->binding_count == 0 && v->name && sym->name && whole &&
               global_destructured(whole) && ((const Iron_ValDecl *)whole)->is_global &&
               whole->span.filename == one->span.filename &&
               whole->span.line == one->span.line && whole->span.col == one->span.col &&
               strcmp(v->name, sym->name) == 0;
    }
    if (a->kind != b->kind) return false;
    if (a->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *x = ((const Iron_Ident *)a)->resolved_sym;
        const Iron_Symbol *y = ((const Iron_Ident *)b)->resolved_sym;
        /* The names of one destructuring share its declaration. */
        return x && y && x->decl_node && x->decl_node == y->decl_node &&
               (x == y || (x->name && y->name && strcmp(x->name, y->name) == 0));
    }
    if (a->kind != IRON_NODE_FIELD_ACCESS) return false;
    const Iron_FieldAccess *fa = (const Iron_FieldAccess *)a, *fb = (const Iron_FieldAccess *)b;
    return fa->field && fb->field && strcmp(fa->field, fb->field) == 0 &&
           same_place(fa->object, fb->object);
}

/* Is the lock a place names the same lock on every turn that starts the
 * task `spawn`? Not when it is declared in a loop or a closure the spawn
 * is in too, or in the task itself: then each task has a lock of its own,
 * which orders it with no other. */
typedef struct {
    const Iron_Node *decl, *spawn;
    const Iron_Node **open;       /* stb_ds: the loops, closures and tasks around the walk */
    const Iron_Node **of_decl;    /* stb_ds */
    const Iron_Node **of_spawn;   /* stb_ds */
} TurnLock;

static bool turn_scope(const Iron_Node *n) {
    return n->kind == IRON_NODE_WHILE || n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_LAMBDA ||
           n->kind == IRON_NODE_SPAWN;
}

static bool turn_lock_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnLock *k = v->ctx;
    if (turn_scope(n)) arrput(k->open, (const Iron_Node *)n);
    if (n == k->decl)
        for (ptrdiff_t i = 0; i < arrlen(k->open); i++) arrput(k->of_decl, k->open[i]);
    if (n == k->spawn)
        for (ptrdiff_t i = 0; i < arrlen(k->open); i++) arrput(k->of_spawn, k->open[i]);
    return true;
}

static void turn_lock_post(Iron_Visitor *v, Iron_Node *n) {
    TurnLock *k = v->ctx;
    if (turn_scope(n) && arrlen(k->open) && arrlast(k->open) == n) (void)arrpop(k->open);
}

static bool lock_same_each_turn(const Ctx *c, const Iron_Node *place, const Iron_Node *spawn) {
    while (place && place->kind == IRON_NODE_FIELD_ACCESS) place = ((const Iron_FieldAccess *)place)->object;
    if (!place) return false;
    const Iron_Node *d = place;
    if (place->kind == IRON_NODE_IDENT)
        d = ((const Iron_Ident *)place)->resolved_sym ? ((const Iron_Ident *)place)->resolved_sym->decl_node : NULL;
    if (!d || !c->fn || !c->fn->decl) return false;
    if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) return true;
    TurnLock k = { .decl = d, .spawn = spawn };
    Iron_Visitor v = { &k, turn_lock_visit, turn_lock_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    bool shared_scope = false;
    for (ptrdiff_t i = 0; !shared_scope && i < arrlen(k.of_decl); i++)
        for (ptrdiff_t j = 0; !shared_scope && j < arrlen(k.of_spawn); j++)
            shared_scope = k.of_decl[i] == k.of_spawn[j];
    arrfree(k.open);
    arrfree(k.of_decl);
    arrfree(k.of_spawn);
    return !shared_scope;
}

/* A task access the starter's access of `type` conflicts with: one of the
 * two writes, one of the two has no identity, and they are not both made
 * under guards of one lock. */
static const char *use_type_name(const HolderUse *u) {
    return u->type ? type_name_of(u->type) : u->type_name;
}

static bool lone_object(Ctx *c, const void *type);

/* `alone`: the starter's access is made with the lock of the object held. */
static const Iron_Ident *place_root(const Iron_Node *n);

static const Iron_Symbol *root_symbol(const Iron_Node *n) {
    const Iron_Ident *id = n ? place_root(n) : NULL;
    return id ? id->resolved_sym : NULL;
}

static const HolderUse *holder_match(const Holders *h, const void *type, const Iron_Type *table,
                                     bool starter_writes,
                                     bool starter_unknown, const Iron_Symbol *starter_sym,
                                     const Iron_Node *starter_lock, const Iron_Node *sent_on,
                                     Ctx *alone, const Iron_Symbol *starter_root, int role, const unsigned char *renewed) {
    const HolderUse *hit = NULL;
    for (ptrdiff_t i = 0; h && i < arrlen(h->uses); i++) {
        const HolderUse *u = &h->uses[i];
        if (!(u->write || starter_writes)) continue;
        if (u->type ? !objects_meet(u->type, type) : !names_meet(u->type_name, type_name_of(type))) continue;
        if (tables_differ(u->table, table)) continue;
        if (u->sym && u->sym == starter_sym) continue;
        if (roles_apart(u->role, role)) continue;
        if (u->through && u->through != starter_root) continue;
        if (u->from && sent_on && same_place(u->from, sent_on)) continue;
        /* (One name, and another lock since the task started: `renewed`.) */
        if (u->lock && starter_lock && same_place(u->lock, starter_lock) && !(renewed && renewed[i])) continue;
        if (alone && u->alone && u->type && lone_object(alone, u->type) && lone_object(alone, type)) continue;
        if (u->how) return u;
        if (starter_unknown && !hit) hit = u;
    }
    return hit;
}

/* One access of an object that a call makes, for the holder windows: the
 * handle expression it goes through, or NULL for an object it reaches
 * beyond that handle, which has no identity. */
typedef struct CallAccess {
    const Iron_Node *x;
    const void *type;
    /* The lock the call is given, when the object is what that lock holds:
     * the callee reaches it under the lock's guards (6.9.8, guard rule). */
    const Iron_Node *lock;
    /* The receiver of a `readonly` or `pure` method: it assigns no field
     * of the object it is called on. */
    bool reads;
    /* For an object reached beyond a handle: the value it is reached
     * from (the receiver, the argument). */
    const Iron_Node *root;
    /* The table such an object is, NULL when it is none or not known. */
    const Iron_Type *table;
    /* The callee reaches it only under a lock of that value: `lock` when
     * it has a name, another lock each time otherwise. */
    bool under;
    /* ... and that value shows no more than a guard, or a handle that
     * threads may share as it is, on the way to the lock. */
    bool shut;
    /* Made with the lock held that holds the object, whichever it is, and
     * behind no other lock in it (only_under). */
    bool alone;
    /* The type of the value whose locks it is reached through, and whether
     * the call only replaces what they hold (replaced_only). */
    const Iron_Type *held;
    bool idle;
    /* That value, NULL for a global. */
    const Iron_Node *of;
    /* The callee makes it by a name of its own, with no lock held, after the
     * object was put in the lock (Iron_BesideUse), or may be if a function
     * this function is given puts it there. */
    bool beside, given;
    /* The callee takes nothing out of the lock (replaced_only). */
    bool stores;
    /* The lock global that has the object, and its name in it. */
    const Iron_Node *in_global;
    const char *global_name;
} CallAccess;

static int access_role(const CallAccess *a) {
    return a->beside ? ROLE_BESIDE : a->stores ? ROLE_STORES : ROLE_ANY;
}

static const Iron_Type *table_of_access(const CallAccess *a) { return a->x ? table_of_handle(a->x) : a->table; }

typedef struct {
    const void *type;
    const Iron_Type *table;
} Reached;

/* The objects `t` reaches (reach_types_in), each table with its type. */
static void reached_of(const Iron_Type *t, int locks, Reached **out) {
    const void **types = NULL, **seen = NULL;
    const Iron_Type **tables = NULL;
    g_reach_tables = &tables;
    reach_types_in(t, &types, &seen, locks, 0);
    g_reach_tables = NULL;
    for (ptrdiff_t i = 0; i < arrlen(types); i++) {
        if (!is_table_decl(types[i])) arrput(*out, ((Reached){ types[i], NULL }));
        for (ptrdiff_t k = 0; is_table_decl(types[i]) && k < arrlen(tables); k++)
            if (!tables[k] || (const void *)tables[k]->object.decl == types[i])
                arrput(*out, ((Reached){ types[i], tables[k] }));
    }
    arrfree(types);
    arrfree(seen);
    arrfree(tables);
}

static bool reached_same(const Reached *a, const Reached *b) {
    return a->type == b->type && !a->table == !b->table && !tables_differ(a->table, b->table);
}

static bool param_only_calls_reads(const Iron_BorrowSummaries *table, const Iron_Node *decl, const Iron_Node *param);
static bool param_only_read(const Ctx *c, const Iron_Node *decl, const Iron_Node *param);

static const Iron_Node *guard_of(Ctx *c, const Iron_Node *v);

/* What a callee reaches under the locks of a value of type `t` it is given
 * (`v`, NULL for a global) and not without them. `place` names the value,
 * NULL when nothing does.
 *
 * A lock, or a guard of one: the callee reaches what it holds, under its
 * guards. That orders the call against the lock's other users and against
 * nothing else: a handle to the object may be held outside. A lock in a
 * field (an element, a part) of the value, or in an object behind a handle
 * in it: the callee reaches what that holds too, under a lock the value may
 * name (#1318, #3700). */
static void held_accesses(Ctx *c, const Iron_Node *v, const Iron_Type *t, const Iron_Node *place,
                          CallAccess **out) {
    const Iron_Type *ot = t && t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t;
    const Iron_Type *beyond = object_of_type(t) ? ot->rc.inner : t;
    bool is_lock = is_named_object(ot, "Mutex") || is_named_object(ot, "RWLock"), guard = is_guard(ot);
    Reached *known = NULL, *deep = NULL, *seen = NULL;
    reached_of(beyond, LOCKS_ALL, &deep);
    if (arrlen(deep)) reached_of(beyond, LOCKS_OWN, &seen);
    if (arrlen(deep)) reached_of(beyond, is_lock || guard ? LOCKS_OWN : LOCKS_CLOSED, &known);
    if ((is_lock || guard) && arrlen(known)) {
        const Iron_Node *lock = is_lock ? place : guard_of(c, v);
        /* (No callee writes through a read guard: guard_scan_visit.) */
        bool reads = is_named_object(ot, "RWReadGuard");
        const Iron_Type *own = ot->kind == IRON_TYPE_RC ? ot->rc.inner : ot;
        for (ptrdiff_t i = 0; i < arrlen(known); i++) {
            bool only = only_under(own, known[i].type);
            arrput(*out, ((CallAccess){ .type = known[i].type, .lock = only ? lock : NULL, .reads = reads && only,
                                        .table = known[i].table, .shut = guard || !only, .alone = only && keeps_under(own, known[i].type), .held = t, .of = v }));
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(deep); i++) {
        bool had = false;
        for (ptrdiff_t j = 0; !had && j < arrlen(known); j++) had = reached_same(&known[j], &deep[i]);
        if (had) continue;
        bool shown = false;
        for (ptrdiff_t j = 0; !shown && j < arrlen(seen); j++) shown = reached_same(&seen[j], &deep[i]);
        const void **met = NULL;
        bool alone = each_lock_alone(t, deep[i].type, &met, 0);
        arrfree(met);
        arrput(*out, ((CallAccess){ .type = deep[i].type, .root = v, .table = deep[i].table, .under = true,
                                    .shut = guard || !shown, .lock = lock_beyond(c, place, t, deep[i].type),
                                    .alone = alone, .held = t, .of = v }));
    }
    arrfree(seen);
    arrfree(known);
    arrfree(deep);
}

static void value_accesses(const Ctx *cc, const Iron_Node *v, CallAccess **out) {
    Ctx *c = (Ctx *)cc;
    v = lent_place(v);
    const Iron_Type *t = v ? ((const Iron_ExprNode *)v)->resolved_type : NULL;
    if (!t) return;
    const void *own = object_of_type(t);
    if (own) arrput(*out, ((CallAccess){ .x = v, .type = own }));
    const Iron_Type *ot = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t;
    /* Beyond the object `v` is a handle to: what that object holds, which
     * may be another of its own type. */
    Reached *plain = NULL;
    reached_of(own ? ot->rc.inner : t, LOCKS_CLOSED, &plain);
    for (ptrdiff_t i = 0; i < arrlen(plain); i++)
        arrput(*out, ((CallAccess){ .type = plain[i].type, .root = v, .table = plain[i].table }));
    arrfree(plain);
    /* (A lambda written here is known without a name: hidden_lock.) */
    held_accesses(c, v, t, v->kind == IRON_NODE_LAMBDA ? v : steady_place(c, v, 0), out);
}

/* A lock, or a value with a lock in it, that holds such a handle: what a
 * function does with it is done under that lock. */
bool iron_borrow_global_holds_handle(const Iron_Node *d, const char *name) {
    if (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL)) return false;
    const Iron_Type *t = global_type(d, name);
    if (!t) return false;
    Reached *plain = NULL, *held = NULL;
    reached_of(t, LOCKS_ALL, &held);
    if (arrlen(held)) reached_of(t, LOCKS_CLOSED, &plain);
    bool any = arrlen(held) > arrlen(plain);
    arrfree(plain);
    arrfree(held);
    return any;
}

/* What names the lock global `name` of `vd` as a callee's lock: the
 * declaration, or for a destructuring a declaration of `name` alone at
 * the same place, with the type of that name (same_place tells it from
 * the other names by it). */
static const Iron_Node *lock_global_node(Ctx *c, const Iron_ValDecl *vd, const char *name) {
    if (vd->binding_count == 0) return (const Iron_Node *)vd;
    Iron_ValDecl *one = ARENA_ALLOC(c->arena, Iron_ValDecl);
    if (!one) return NULL;
    memset(one, 0, sizeof(*one));
    one->span = vd->span;
    one->kind = IRON_NODE_VAL_DECL;
    one->name = name;
    one->declared_type = (struct Iron_Type *)global_type((const Iron_Node *)vd, name);
    one->is_global = true;
    one->is_pub = vd->is_pub;
    return (const Iron_Node *)one;
}

static bool only_hidden_lock(const Iron_Node *d, const char *name) {
    bool on = g_hidden_on;
    g_hidden_on = false;
    bool plain = iron_borrow_global_holds_handle(d, name);
    g_hidden_on = on;
    return !plain;
}

/* The lock globals of the program that hold a handle to an object that can
 * be written: each with its declaration, which a destructuring one shares
 * with the other names it declares. */
static const LockGlobal *lock_globals(const Ctx *cc) {
    Ctx *c = (Ctx *)cc;
    if (c->lock_globals_built || !c->program) return c->lock_globals;
    c->lock_globals_built = true;
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = c->program->decls[i];
        if (d && d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global) {
            /* (What it holds at the next access may be another object.) */
            const char *name = ((const Iron_VarDecl *)d)->name;
            if (name && iron_borrow_global_holds_handle(d, name))
                arrput(c->lock_globals, ((LockGlobal){ d, name, NULL, only_hidden_lock(d, name) }));
            continue;
        }
        if (!d || d->kind != IRON_NODE_VAL_DECL || !((const Iron_ValDecl *)d)->is_global) continue;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        for (int k = 0; k < (vd->binding_count ? vd->binding_count : 1); k++) {
            const char *name = vd->binding_count ? vd->binding_names[k] : vd->name;
            if (name && iron_borrow_global_holds_handle(d, name))
                arrput(c->lock_globals, ((LockGlobal){ d, name, lock_global_node(c, vd, name), only_hidden_lock(d, name) }));
        }
    }
    return c->lock_globals;
}

/* May the call use what a lock global holds (#1318)? Its callee does when
 * its summary says so (`handle_lock`). A function value does when the
 * function it is does (#1763): a named function behind a `val`, a lambda
 * whose body makes such a call, and any value nothing shows the function
 * of, whatever its type: a parameter, a field, an element, the result of
 * a call. So does a callee that runs such a value itself (`runs_unknown`
 * in its summary), and a call that is given a function which does, since
 * nothing says the callee does not run it.
 *
 * `g` is the global asked about. A summary is made without the hidden-reach
 * table and does not say that a lock in an interface value is used: it says
 * that the global is read, or that some global `Mutex` is touched (#3702). */
static bool call_uses_lock_global(const Ctx *c, const Iron_Node *call, const LockGlobal *g, int depth);

static bool uses_lock_global(const Iron_BorrowSummary *s, const LockGlobal *g) {
    if (!s || s->runs_unknown || !g->hidden) return s && (s->runs_unknown || s->handle_lock);
    if (s->reads_globals || (s->touches_guarded && global_is_guarded(g->decl, g->name))) return true;
    for (int i = 0; i < s->read_global_count; i++)
        if (s->read_globals[i].decl == g->decl && s->read_globals[i].name && strcmp(s->read_globals[i].name, g->name) == 0)
            return true;
    return false;
}

typedef struct {
    const Ctx *c;
    const LockGlobal *g;
    int depth;
    bool found;
} LockCalls;

static bool lock_calls_visit(Iron_Visitor *v, Iron_Node *n) {
    LockCalls *k = v->ctx;
    if (k->found) return false;
    if ((n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
         n->kind == IRON_NODE_CONSTRUCT) && call_uses_lock_global(k->c, n, k->g, k->depth + 1))
        k->found = true;
    return !k->found;
}

/* `f`: what iron_borrow_function_value says a function-typed value is. */
static bool function_uses_lock_global(const Ctx *c, const Iron_Node *f, const LockGlobal *g, int depth) {
    if (!f || f->kind == IRON_NODE_PARAM || depth > 8) return true;
    if (f->kind == IRON_NODE_FUNC_DECL) return uses_lock_global(iron_borrow_summary_of(c->summaries, f), g);
    if (f->kind != IRON_NODE_LAMBDA) return true;
    if (!((const Iron_LambdaExpr *)f)->body) return false;
    LockCalls k = { c, g, depth, false };
    Iron_Visitor v = { &k, lock_calls_visit, NULL };
    iron_ast_walk(((const Iron_LambdaExpr *)f)->body, &v);
    return k.found;
}

static bool call_uses_lock_global(const Ctx *c, const Iron_Node *call, const LockGlobal *g, int depth) {
    const Iron_Node *d = iron_borrow_call_target(c->summaries, call);
    if (uses_lock_global(d ? iron_borrow_summary_of(c->summaries, d) : NULL, g)) return true;
    const Iron_Node *held = NULL;
    if (iron_borrow_value_call(c->summaries, call, &held) &&
        function_uses_lock_global(c, held, g, depth))
        return true;
    Iron_Node **args = NULL;
    int argc = 0;
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        if (ce->desugared || ce->is_primitive_cast) return false;
        args = ce->args;
        argc = ce->arg_count;
    } else if (call->kind == IRON_NODE_METHOD_CALL) {
        args = ((const Iron_MethodCallExpr *)call)->args;
        argc = ((const Iron_MethodCallExpr *)call)->arg_count;
    } else if (call->kind == IRON_NODE_CONSTRUCT) {
        if (((const Iron_ConstructExpr *)call)->desugared) return false;
        args = ((const Iron_ConstructExpr *)call)->args;
        argc = ((const Iron_ConstructExpr *)call)->arg_count;
    }
    for (int i = 0; i < argc; i++) {
        const Iron_Type *t = args[i] ? ((const Iron_ExprNode *)args[i])->resolved_type : NULL;
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (!t || t->kind != IRON_TYPE_FUNC) continue;
        if (args[i]->kind == IRON_NODE_IDENT) {
            /* A name that is no binding is a function of the program or a
             * built-in one. */
            const Iron_Symbol *sym = ((const Iron_Ident *)args[i])->resolved_sym;
            const Iron_Node *fd = sym ? sym->decl_node : NULL;
            if (!sym) continue;
            if (sym->sym_kind == IRON_SYM_FUNCTION) {
                if (fd && fd->kind == IRON_NODE_FUNC_DECL &&
                    function_uses_lock_global(c, fd, g, depth))
                    return true;
                continue;
            }
        }
        if (function_uses_lock_global(c, iron_borrow_function_value(args[i]), g, depth)) return true;
    }
    return false;
}

/* A callee that reaches a guarded global may use what any lock global
 * holds, under that lock: a handle to the same object may be held outside
 * the lock (`store.lock().set(cell)`), and nothing else shows the callee's
 * access (#1318). */
static void global_lock_accesses(const Ctx *c, const Iron_Node *call, CallAccess **out) {
    const LockGlobal *locks = lock_globals(c);
    int plain = -1;                          /* (one answer for all that hide nothing) */
    for (ptrdiff_t g = 0; g < arrlen(locks); g++) {
        bool uses = locks[g].hidden || plain < 0 ? call_uses_lock_global(c, call, &locks[g], 0) : plain;
        if (!locks[g].hidden) plain = uses;
        if (!uses) continue;
        const Iron_Type *t = global_type(locks[g].decl, locks[g].name);
        ptrdiff_t first = arrlen(*out);
        held_accesses((Ctx *)c, NULL, t, locks[g].as, out);
        for (ptrdiff_t i = first; i < arrlen(*out); i++) {
            (*out)[i].in_global = locks[g].decl;
            (*out)[i].global_name = locks[g].name;
        }
        /* (A default build does not say which lock of a value is taken.) */
        const Iron_Type *own = t && t->kind == IRON_TYPE_RC ? t->rc.inner : t;
        if (!is_named_object(own, "Mutex") && !is_named_object(own, "RWLock"))
            for (ptrdiff_t i = first; i < arrlen(*out); i++) (*out)[i].shut = true;
    }
}

static void functions_reach(const Iron_Type *t, const void ***out, const void ***seen, int depth);

/* ... of an object: those its fields hold. */
static void object_functions_reach(const Iron_ObjectDecl *od, const void ***out, const void ***seen, int depth) {
    for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
        if ((*seen)[i] == (const void *)od) return;
    arrput(*seen, (const void *)od);
    for (int i = 0; od && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f) functions_reach(f->resolved_type, out, seen, depth + 1);
    }
}

/* What the functions a value of type `t` holds captured (hidden_row), and
 * nothing else the value reaches. An interface value is an object of any type
 * that implements the interface (#3856). */
static void functions_reach(const Iron_Type *t, const void ***out, const void ***seen, int depth) {
    if (!t || depth > 64) return;
    switch ((int)t->kind) {
        case IRON_TYPE_INTERFACE:
            for (ptrdiff_t i = 0; t->interface.decl && t->interface.decl->name && i < arrlen(g_impls); i++)
                if (strcmp(g_impls[i].iface, t->interface.decl->name) == 0)
                    object_functions_reach(g_impls[i].decl, out, seen, depth + 1);
            return;
        case IRON_TYPE_FUNC:     reach_types_in(t, out, seen, LOCKS_CLOSED, depth); return;
        case IRON_TYPE_NULLABLE: functions_reach(t->nullable.inner, out, seen, depth + 1); return;
        case IRON_TYPE_RC:       functions_reach(t->rc.inner, out, seen, depth + 1); return;
        case IRON_TYPE_WEAK_RC:  functions_reach(t->weak_rc.inner, out, seen, depth + 1); return;
        case IRON_TYPE_PTR:      functions_reach(t->ptr.pointee, out, seen, depth + 1); return;
        case IRON_TYPE_ARRAY:    functions_reach(t->array.elem, out, seen, depth + 1); return;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                functions_reach(t->tuple.elem_types[i], out, seen, depth + 1);
            return;
        case IRON_TYPE_ENUM:
            for (int v = 0; t->enu.decl && t->enu.variant_payload_types && v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    functions_reach(t->enu.variant_payload_types[v][k], out, seen, depth + 1);
            }
            return;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            functions_reach(t->object.elem, out, seen, depth + 1);
            functions_reach(t->object.elem2, out, seen, depth + 1);
            object_functions_reach(od, out, seen, depth);
            return;
        }
        default: return;
    }
}

/* The same of a global a library's stub names and does not declare: the stub
 * gives its type when it holds a function (#3712). One of an older format
 * does not, and the function may reach anything. */
static void private_global_reach(const char *name, const void ***out, const void ***seen) {
    const Iron_Program *program = iron_borrow_structural_program();
    const Iron_Type *t = NULL;
    bool any = false;
    for (int at = 0; (at = iron_borrow_stub_held(program, name, at, &t)) >= 0;) {
        if (t) functions_reach(t, out, seen, 0);
        else any = true;
    }
    if (!any && !iron_borrow_stub_held_unsaid(program)) return;
    hidden_any_fill(program);
    for (ptrdiff_t i = 0; i < arrlen(g_hidden_any.types); i++)
        if (!in_types(*out, g_hidden_any.types[i])) arrput(*out, g_hidden_any.types[i]);
}

/* A callee that runs a function value nothing names may have it from a
 * global it reads, a list of handlers say: the function reaches what it
 * captured where it was made (#3673). */
static void global_function_accesses(const Ctx *c, const Iron_Node *call, CallAccess **out) {
    const Iron_Node *d = iron_borrow_call_target(c->summaries, call);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    if (!s || !s->runs_any || !g_hidden_on) return;
    const void **types = NULL, **seen = NULL;
    for (int i = 0; i < s->read_global_count; i++)
        if (s->read_globals[i].decl)
            functions_reach(global_type(s->read_globals[i].decl, s->read_globals[i].name), &types, &seen, 0);
        else private_global_reach(s->read_globals[i].name, &types, &seen);
    for (ptrdiff_t i = 0; i < arrlen(types); i++)
        arrput(*out, ((CallAccess){ .type = types[i] }));
    arrfree(types);
    arrfree(seen);
}

/* A `readonly` or `pure` method, or a signature of an interface that asks
 * for one: it assigns no field of the object it is called on. */
static bool reading_method(const Iron_Node *d) {
    if (d && d->kind == IRON_NODE_METHOD_DECL)
        return ((const Iron_MethodDecl *)d)->is_readonly || ((const Iron_MethodDecl *)d)->is_pure;
    return d && d->kind == IRON_NODE_FUNC_DECL &&
           (((const Iron_FuncDecl *)d)->is_readonly || ((const Iron_FuncDecl *)d)->is_pure);
}

/* What a `drop` or `copy` block touches of what its value reaches, by the
 * types of the objects: read off its body, since no code gives it anything
 * but the value. The body of a task it starts is read with it. */
typedef struct {
    Ctx        *c;       /* of the block */
    CallAccess *found;   /* stb_ds */
} BlockScan;

static void call_accesses(const Ctx *c, const Iron_Node *n, CallAccess **out);
static void run_accesses(const Ctx *c, const Iron_Node *run, CallAccess **out);
static const Iron_Node *reach_lock(Ctx *c, const Iron_Node *v, bool *read_guard);
static bool fresh_in(Ctx *c, const Iron_Node *n, int depth, bool deep);
static bool is_closure_node(const Iron_Node *n);

static void block_touch(BlockScan *b, const Iron_Node *y, const CallAccess *a) {
    CallAccess t = *a;
    const Iron_Node *from = y ? y : a->root;
    /* An object the block made for itself. */
    const Iron_Ident *id = from ? place_root(from) : NULL;
    const Iron_Node *d = id ? iron_flow_ident_binding((const Iron_Node *)id).decl : NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global &&
        ((const Iron_ValDecl *)d)->init && ((const Iron_ValDecl *)d)->init->kind == IRON_NODE_RC && y)
        return;
    bool read_guard = false;
    if (!t.lock && from) t.lock = reach_lock(b->c, from, &read_guard);
    if (read_guard && !t.reads) t.lock = NULL;
    t.table = table_of_access(a);
    t.x = t.root = NULL;
    for (ptrdiff_t i = 0; i < arrlen(b->found); i++) {
        CallAccess *o = &b->found[i];
        if (o->type != t.type || (o->lock != t.lock && !same_place(o->lock, t.lock)) || o->table != t.table) continue;
        if (!t.reads) o->reads = false;
        return;
    }
    arrput(b->found, t);
}

static bool block_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    BlockScan *b = v->ctx;
    CallAccess *acc = NULL;
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_Node *y = ((const Iron_FieldAccess *)n)->object;
        const void *type = object_of_handle(y);
        if (type) arrput(acc, ((CallAccess){ .x = y, .type = type, .reads = true }));
    }
    const Iron_Node **through = NULL;
    handle_writes(b->c, b->c->summaries, n, true, &through);
    for (ptrdiff_t i = 0; i < arrlen(through); i++) {
        const void *type = object_of_handle(through[i]);
        if (type) arrput(acc, ((CallAccess){ .x = through[i], .type = type }));
    }
    arrfree(through);
    call_accesses(b->c, n, &acc);
    const Iron_BlockRun *runs = runs_of(b->c, n);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) run_accesses(b->c, runs[i].run, &acc);
    for (ptrdiff_t i = 0; i < arrlen(acc); i++) block_touch(b, acc[i].x, &acc[i]);
    arrfree(acc);
    return true;
}

/* Does the expression `n`, which makes `value` and uses it, leave what the
 * value reaches where it is? No call in it starts a task, stores what it is
 * given or runs what nothing shows. */
static bool inert(const Ctx *c, const Iron_Type *t);

typedef struct {
    Ctx             *c;
    const Iron_Node *value;
    bool             bad;
} KeepsToItself;

static bool keeps_visit(Iron_Visitor *v, Iron_Node *n) {
    KeepsToItself *k = v->ctx;
    if (n == k->value) return false;   /* (made of nothing but new values) */
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) k->bad = true;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node *d = iron_borrow_call_target(k->c->summaries, n);
        const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(k->c->summaries, d) : NULL;
        const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
        if (!s || s->incomplete || s->detaches || s->task_fact_count || s->writes_globals ||
            s->written_global_count || s->changed_global_count || s->handed_global_count ||
            s->runs_any || s->runs_unknown || s->unfollowed_call || !inert(k->c, t))
            k->bad = true;
        for (int i = 0; s && i < s->param_count; i++)
            if (s->params[i].hands || s->params[i].to_param || s->params[i].escapes) k->bad = true;
    }
    return !k->bad;
}

static bool leaves_task(Ctx *c, const Iron_Type *t);

static bool keeps_to_itself(Ctx *c, const Iron_Node *n, const Iron_Node *value) {
    if (!n) return false;
    KeepsToItself k = { c, value, false };
    Iron_Visitor v = { &k, keeps_visit, NULL };
    iron_ast_walk((Iron_Node *)n, &v);
    return !k.bad;
}

/* The part of a value whose `drop` or `copy` block runs, when the value has one
 * part of that type and it has a name: a chain of `val` fields it holds by
 * value. An element or a payload has no name, and an object behind a handle
 * ends with its last handle. */
typedef struct {
    const Iron_ObjectDecl *want;
    const char *at[LOCK_PATH_MAX];
    int         depth;
    const char *found[LOCK_PATH_MAX];
    int         found_depth;
    int         parts;                    /* 2 is many, or one with no name */
    const void **seen;                    /* stb_ds */
} BlockPart;

static void block_part_in(BlockPart *p, const Iron_Type *t, bool named) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || p->parts > 1) return;
    switch ((int)t->kind) {
        case IRON_TYPE_INTERFACE:
        case IRON_TYPE_FUNC: p->parts = 2; return;
        case IRON_TYPE_RC:    block_part_in(p, t->rc.inner, false); return;
        case IRON_TYPE_ARRAY: block_part_in(p, t->array.elem, false); return;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++) block_part_in(p, t->tuple.elem_types[i], false);
            return;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types || enum_met(t, &p->seen)) return;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    block_part_in(p, t->enu.variant_payload_types[v][k], false);
            }
            return;
        case IRON_TYPE_OBJECT: break;
        default: return;
    }
    const Iron_ObjectDecl *od = t->object.decl;
    if (!od) return;
    block_part_in(p, t->object.elem, false);
    block_part_in(p, t->object.elem2, false);
    if (od == p->want) {
        p->parts = named ? p->parts + 1 : 2;
        p->found_depth = p->depth;
        memcpy(p->found, p->at, sizeof(p->found));
    }
    if (iron_sync_type(t)) return;
    for (ptrdiff_t i = 0; i < arrlen(p->seen); i++) {
        if (p->seen[i] != (const void *)od) continue;
        /* (What it holds was counted once, and is here again.) */
        if (p->parts) p->parts = 2;
        return;
    }
    arrput(p->seen, (const void *)od);
    if (p->depth == LOCK_PATH_MAX) { p->parts = 2; return; }
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f) continue;
        p->at[p->depth++] = f->name;
        block_part_in(p, f->resolved_type, named && !f->is_var);
        p->depth--;
    }
}

/* The place the block's `self` is, when `value` ends or is copied. */
static const Iron_Node *block_self(Ctx *c, const Iron_Node *block, const Iron_Node *value) {
    const Iron_Symbol *type = block && block->kind == IRON_NODE_METHOD_DECL
                                  ? ((const Iron_MethodDecl *)block)->owner_sym : NULL;
    const Iron_ObjectDecl *own = type && type->decl_node && type->decl_node->kind == IRON_NODE_OBJECT_DECL
                                     ? (const Iron_ObjectDecl *)type->decl_node : NULL;
    const Iron_Node *place = own ? steady_place(c, value, 0) : NULL;
    if (!place) return NULL;
    const Iron_Type *t = ((const Iron_ExprNode *)value)->resolved_type;
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    BlockPart p = { .want = own };
    block_part_in(&p, t, true);
    arrfree(p.seen);
    if (p.parts != 1) return NULL;
    for (int i = 0; place && i < p.found_depth; i++) place = steady_field(c, place, p.found[i], 0);
    return place;
}

/* The lock a block names, as the code that the value ends in would: a global
 * is itself, `self.m` is the field of that value (`self`), and a local of the block
 * is a name nothing else has. */
static const Iron_Node *block_lock(Ctx *c, const Iron_Node *lock, const Iron_Node *self) {
    if (!lock || lock->kind == IRON_NODE_VAL_DECL) return lock;
    if (lock->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)lock;
        const Iron_Node *base = block_lock(c, fa->object, self);
        return base ? steady_field(c, base, fa->field, 0) : NULL;
    }
    const Iron_Ident *id = lock->kind == IRON_NODE_IDENT ? (const Iron_Ident *)lock : NULL;
    const Iron_Node *d = id && id->resolved_sym ? id->resolved_sym->decl_node : NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) return lock;
    return id && id->name && strcmp(id->name, "self") == 0 ? self : NULL;
}

/* What a block touches, where it is run on `value`. */
static void touch_from_block(Ctx *c, const Iron_Node *block, const Iron_Node *value, CallAccess a, CallAccess **out) {
    a.root = value;
    if (a.lock) {
        a.lock = block_lock(c, a.lock, block_self(c, block, value));
        /* (Some lock is held, and nothing here says which.) */
        if (!a.lock) a.shut = true;
    }
    arrput(*out, a);
}

/* What the block touches of what its value reaches, found once; not `kept`
 * when it was asked for from inside another block. */
static CallAccess *block_touched(Ctx *c, const Iron_Node *block, const Iron_Node *body, bool *kept) {
    ptrdiff_t at = hmgeti(c->block_touches, block);
    if (at >= 0) return c->block_touches[at].value;
    Iron_BorrowFunc fn;
    memset(&fn, 0, sizeof(fn));
    fn.decl = (Iron_Node *)block;
    Ctx k = { .fn = &fn, .program = c->program, .summaries = c->summaries, .arena = c->arena,
              .cancel = c->cancel, .blocks_open = c->blocks_open };
    arrput(k.blocks_open, block);
    BlockScan b = { &k, NULL };
    Iron_Visitor v = { &b, block_scan_visit, NULL };
    iron_ast_walk((Iron_Node *)body, &v);
    (void)arrpop(k.blocks_open);
    c->blocks_open = k.blocks_open;
    k.blocks_open = NULL;
    ctx_release(&k);
    /* (What a block that is open here runs again is left out of the
     * answer: it is asked for once more from outside.) */
    *kept = arrlen(c->blocks_open) == 0;
    if (*kept) hmput(c->block_touches, block, b.found);
    return b.found;
}

static bool type_hides(const Iron_Type *t, int depth);

/* What a run of a block may touch: `root` is the value it is run on. */
static void run_accesses(const Ctx *cc, const Iron_Node *run, CallAccess **out) {
    Ctx *c = (Ctx *)cc;
    const Iron_Node *block = iron_borrow_run_block(run);
    const Iron_Node *value = ((const Iron_MethodCallExpr *)run)->object;
    const Iron_Node *body = block->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)block)->body : NULL;
    /* A temporary that is new at every depth, and that nothing it is given
     * to can have left with another thread. */
    if (value->kind != IRON_NODE_IDENT && fresh_in(c, value, 0, true) &&
        keeps_to_itself(c, iron_borrow_run_site(run), value) &&
        !leaves_task(c, ((const Iron_ExprNode *)value)->resolved_type))
        return;
    if (!body || iron_borrow_decl_is_foreign(block)) {
        /* Of a library: any object the value reaches, but the one the value
         * is a handle to: it ends here, so no other thread holds it. */
        uint8_t touches = iron_borrow_block_touches(c->summaries, block);
        if (!touches) return;
        CallAccess *reached = NULL;
        value_accesses(c, value, &reached);
        for (ptrdiff_t i = 0; i < arrlen(reached); i++) {
            if (reached[i].x) continue;
            reached[i].reads = touches == IRON_BORROW_BLOCK_READS;
            arrput(*out, reached[i]);
        }
        arrfree(reached);
        return;
    }
    for (ptrdiff_t i = 0; i < arrlen(c->blocks_open); i++)
        if (c->blocks_open[i] == block) return;
    bool kept = true;
    CallAccess *touched = block_touched(c, block, body, &kept);
    for (ptrdiff_t i = 0; i < arrlen(touched); i++) touch_from_block(c, block, value, touched[i], out);
    if (!kept) arrfree(touched);
}

static bool callee_mixes(Ctx *c, const Iron_Node *d, const void *type);

/* Do the `drop` and `copy` blocks that a value of the type may run leave
 * alone every object it reaches through a handle? */
static bool blocks_quiet(Ctx *c, const Iron_Type *t) {
    if (type_hides(t, 0)) return false;
    const Iron_Node **blocks = iron_borrow_operand_blocks_of(t);
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) {
        const Iron_Node *body = blocks[i]->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)blocks[i])->body : NULL;
        if (!body || iron_borrow_decl_is_foreign(blocks[i])) {
            if (iron_borrow_block_touches(c->summaries, blocks[i])) return false;
            continue;
        }
        if (arrlen(c->blocks_open)) return false;
        bool kept = true;
        if (arrlen(block_touched(c, blocks[i], body, &kept))) return false;
    }
    return true;
}

/* The call `n` has a callee that takes nothing out of a guard, itself or
 * through what it calls: it may put another value in a lock it reaches, and
 * uses none of the objects the lock holds, nor the one it puts there once
 * that is in the lock (callee_mixes). One whose last handle ends there is
 * reached by no other thread. */
static void replaced_only(Ctx *c, const Iron_Node *n, const Iron_Node *d, Iron_Node *const *args, int argc,
                          CallAccess *acc, ptrdiff_t count) {
    bool any = false;
    for (ptrdiff_t i = 0; !any && i < count; i++) any = acc[i].held != NULL;
    if (!any) return;
    const Iron_BorrowSummary *s = d && !iron_borrow_decl_is_foreign(d) ? iron_borrow_summary_of(c->summaries, d) : NULL;
    if (!s || s->incomplete || s->runs_unknown || s->runs_any || s->takes_held) return;
    /* (What it is given may be a function that does.) */
    for (int i = 0; i < argc; i++)
        if (!args[i] || type_hides(((const Iron_ExprNode *)args[i])->resolved_type, 0)) return;
    const Iron_Node *self = n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->object : NULL;
    if (self && type_hides(((const Iron_ExprNode *)self)->resolved_type, 0)) return;
    for (ptrdiff_t i = 0; i < count; i++)
    {
        acc[i].stores = acc[i].held && blocks_quiet(c, acc[i].held);
        acc[i].idle = acc[i].stores && !callee_mixes(c, d, acc[i].type);
    }
}

/* What a call may write (#1296): the object a `shared` receiver or
 * argument shares, and every object a receiver or an argument reaches
 * through the handles it holds (reach_types), since the method or the
 * callee may write any of them. A method of a list, a map or a set moves
 * elements and writes none of them, the methods of a lock, a channel or an
 * atomic touch only what it holds under its own synchronization, and a
 * built-in function writes nothing it is given. */
static void beside_accesses(Ctx *c, const Iron_Node *n, CallAccess **out, ptrdiff_t from);

/* Does the function leave alone what it is given in that parameter, but for
 * reading it? One that holds no handle leads to no object. */
static bool given_only_read(const Ctx *c, const Iron_Node *decl, const Iron_Node *param) {
    const Iron_Type *t = param && param->kind == IRON_NODE_PARAM ? ((const Iron_Param *)param)->resolved_type : NULL;
    return type_inert(t) || param_only_read(c, decl, param) ||
           param_only_calls_reads(c->summaries, decl, param);
}

typedef struct { const Iron_FuncDecl *f; bool found; } Named;

static bool named_visit(Iron_Visitor *v, Iron_Node *n) {
    Named *k = v->ctx;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    for (int i = 0; sym && i < k->f->param_count; i++) k->found |= sym->decl_node == k->f->params[i];
    return !k->found;
}

/* Does the body never name what the function is given? */
static bool leaves_unnamed(const Iron_FuncDecl *f) {
    if (!f->body || iron_borrow_decl_is_foreign((const Iron_Node *)f)) return false;
    Named k = { f, false };
    Iron_Visitor v = { &k, named_visit, NULL };
    iron_ast_walk(f->body, &v);
    return !k.found;
}

/* `xs.forEach(f)`, `map`, `filter`, `reduce`: the runtime gives each element
 * to the function, so the call uses what the elements reach as `f(x)` in a
 * loop over the list does (#3897). The body of a lambda says that itself,
 * where it is written. `reduce` gives the function what it returned for the
 * element before too, which may be that element. */
static void element_accesses(const Ctx *c, const Iron_MethodCallExpr *mc, CallAccess **out) {
    for (int i = 0; i < mc->arg_count; i++) {
        const Iron_Node *f = mc->args[i];
        const Iron_Type *ft = f ? ((const Iron_ExprNode *)f)->resolved_type : NULL;
        while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
        if (!ft || ft->kind != IRON_TYPE_FUNC) continue;
        const Iron_Node *fn = iron_borrow_function_value(f);
        if (!fn) fn = iron_borrow_global_callee(c->summaries, f);
        if (fn && fn->kind == IRON_NODE_LAMBDA) continue;
        bool reads = fn && fn->kind == IRON_NODE_FUNC_DECL;
        if (reads && leaves_unnamed((const Iron_FuncDecl *)fn)) return;
        for (int k = 0; reads && k < ((const Iron_FuncDecl *)fn)->param_count; k++)
            reads = given_only_read(c, fn, ((const Iron_FuncDecl *)fn)->params[k]);
        /* (A value that holds a handle, or an optional one: `for a in b.l { look(a) }`.) */
        if (!reads && fn && fn->kind == IRON_NODE_FUNC_DECL) reads = iron_borrow_function_leaves_shared(c->summaries, fn);
        ptrdiff_t first = arrlen(*out);
        value_accesses(c, mc->object, out);
        /* (A `readonly` method it calls may write what a lock holds.) */
        for (ptrdiff_t k = first; reads && k < arrlen(*out); k++) (*out)[k].reads |= !(*out)[k].under;
        if (fn && fn->kind == IRON_NODE_FUNC_DECL) {
            Iron_Node *const *other = mc->arg_count == 2 && i == 1 ? mc->args : NULL;   /* (what `reduce` starts with) */
            replaced_only((Ctx *)c, (const Iron_Node *)mc, fn, other, other ? 1 : 0, *out + first, arrlen(*out) - first);
        }
        return;
    }
}
static void item_accesses(const Ctx *c, const Iron_Node *call, const Iron_Node *v, int slot, CallAccess **out);
static void global_item_accesses(const Ctx *c, const Iron_Node *call, CallAccess **out);
static void block_item_accesses(const Ctx *c, const Iron_Node *run, CallAccess **out);

static void received_accesses(Ctx *c, const Iron_Node *n, CallAccess **out);

static void call_accesses(const Ctx *c, const Iron_Node *n, CallAccess **out) {
    ptrdiff_t from = arrlen(*out);
    if (iron_borrow_run_block(n)) {
        run_accesses(c, n, out);
        block_item_accesses(c, n, out);
        global_lock_accesses(c, n, out);
        beside_accesses((Ctx *)c, n, out, from);
        global_function_accesses(c, n, out);
        return;
    }
    /* `for v in h` over a map or a set that is shared reads the table on
     * every round. */
    if (n->kind == IRON_NODE_FOR) {
        const Iron_Node *over = ((const Iron_ForStmt *)n)->iterable;
        const void *shared = table_of_handle(over) ? object_of_handle(over) : NULL;
        if (shared) arrput(*out, ((CallAccess){ .x = over, .type = shared, .reads = true }));
        return;
    }
    Iron_Node **args = NULL;
    int argc = 0;
    const Iron_Node *recv = NULL;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Type *rt = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
        if (rt && rt->kind == IRON_TYPE_NULLABLE) rt = rt->nullable.inner;
        if (iron_sync_type(through_sync_handle(rt))) return;
        /* `h.put(k, v)` on a handle to a map or a set: the table it shares
         * is changed, or read, and no element is (#2439). */
        Iron_ReceiverUse table = is_handle(rt) ? iron_builtin_receiver_use(rt, mc->method)
                                               : IRON_RECEIVER_UNKNOWN;
        const void *shared = table != IRON_RECEIVER_UNKNOWN ? object_of_type(rt) : NULL;
        if (shared)
            arrput(*out, ((CallAccess){ .x = mc->object, .type = shared, .reads = table == IRON_RECEIVER_READ }));
        bool type_name = mc->object && mc->object->kind == IRON_NODE_IDENT &&
                         ((const Iron_Ident *)mc->object)->resolved_sym &&
                         ((const Iron_Ident *)mc->object)->resolved_sym->sym_kind == IRON_SYM_TYPE;
        bool container = rt && (rt->kind == IRON_TYPE_ARRAY || is_named_object(rt, "Map") ||
                                is_named_object(rt, "Set"));
        /* A method with no declaration is built in (`h.weak()`,
         * `w.shared()`): it makes or drops a handle and touches no field. */
        if (!type_name && !container && !mc->intrinsic && !mc->is_builtin_copy &&
            !mc->is_builtin_to_string && iron_borrow_call_target(c->summaries, n))
            recv = mc->object;
        /* `b.f()` runs the function the field holds: what that captured is
         * what the value shows of it (#2553). */
        const Iron_Node *held = NULL;
        if (!recv && !type_name && !container && iron_borrow_value_call(c->summaries, n, &held)) recv = mc->object;
        if (rt && (rt->kind == IRON_TYPE_RC ? rt->rc.inner : rt)->kind == IRON_TYPE_ARRAY) element_accesses(c, mc, out);
        args = mc->args;
        argc = mc->arg_count;
    } else if (n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        if (ce->desugared || ce->is_primitive_cast) return;
        if (!iron_borrow_call_target(c->summaries, n)) {
            /* Only a function value has a body that is not in view. */
            const Iron_Node *callee = ce->callee;
            const Iron_Type *ft = callee ? ((const Iron_ExprNode *)callee)->resolved_type : NULL;
            const Iron_Symbol *sym = callee && callee->kind == IRON_NODE_IDENT
                                         ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
            bool value = callee && (callee->kind != IRON_NODE_IDENT ||
                                    (sym && (sym->sym_kind == IRON_SYM_VARIABLE ||
                                             sym->sym_kind == IRON_SYM_PARAM)));
            if (!value || !ft || ft->kind != IRON_TYPE_FUNC) return;
            /* What the closure captured is what running it reaches. */
            value_accesses(c, callee, out);
            item_accesses(c, n, callee, -1, out);
        }
        args = ce->args;
        argc = ce->arg_count;
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)n;
        if (ce->desugared) return;
        args = ce->args;
        argc = ce->arg_count;
    } else {
        return;
    }
    if (recv) {
        ptrdiff_t first = arrlen(*out);
        value_accesses(c, recv, out);
        const Iron_Node *d = iron_borrow_call_target(c->summaries, n);
        if (reading_method(d) && arrlen(*out) > first && (*out)[first].x == recv)
            (*out)[first].reads = true;
        const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
        item_accesses(c, n, recv, s ? iron_borrow_summary_self_slot(s) : -1, out);
    }
    CallArgs ca = call_args(c->summaries, n);
    const Iron_BorrowSummary *callee_says = ca.decl ? iron_borrow_summary_of(c->summaries, ca.decl) : NULL;
    for (int i = 0; i < argc; i++) {
        ptrdiff_t first = arrlen(*out);
        value_accesses(c, args[i], out);
        /* A function that only reads through its `shared` parameter. */
        if (ca.decl && i < ca.count && arrlen(*out) > first &&
            param_only_read(c, ca.decl, ca.params[i]))
            /* (A `readonly` method it calls may write what a lock holds.) */
            for (ptrdiff_t k = first; k < arrlen(*out); k++) (*out)[k].reads |= !(*out)[k].under;
        else if (ca.decl && i < ca.count && arrlen(*out) > first && (*out)[first].x &&
                 param_only_calls_reads(c->summaries, ca.decl, ca.params[i]))
            (*out)[first].reads = true;
        item_accesses(c, n, args[i], callee_says && i < ca.count
                                         ? iron_borrow_summary_slot(callee_says, ca.decl, ca.first + i) : -1, out);
    }
    global_item_accesses(c, n, out);
    global_lock_accesses(c, n, out);
    replaced_only((Ctx *)c, n, iron_borrow_call_target(c->summaries, n), args, argc, *out + from, arrlen(*out) - from);
    beside_accesses((Ctx *)c, n, out, from);
    global_function_accesses(c, n, out);
    received_accesses((Ctx *)c, n, out);
}

static bool rebound(Ctx *c, const Iron_Node *decl);
static const Iron_Node *guard_lock(Ctx *c, const Iron_Node *x, bool *read_guard);
static const Iron_Node *guard_taken(Ctx *c, const Iron_Node *x);
static bool guard_alone(Ctx *c, const Iron_Node *v, const void *type, bool write);
static bool both_alone(Ctx *c, const HolderUse *a, const HolderUse *b);
static const Iron_Node *reach_lock(Ctx *c, const Iron_Node *v, bool *read_guard);
static bool fresh_in(Ctx *c, const Iron_Node *n, int depth, bool deep);
static bool fresh_value(Ctx *c, const Iron_Node *n) { return fresh_in(c, n, 0, false); }

typedef struct {
    const Iron_Node *decl;
    const Iron_Node **values;   /* stb_ds */
    const Iron_Node **closures; /* stb_ds: lambdas and tasks around the node */
    const Iron_Node *home;      /* the one the `var` is declared in */
    /* Given a value the statements around it do not show: by a closure
     * that runs at some other time, or by a callee's `var` parameter. */
    bool elsewhere;
} VarValues;

static void var_values_post(Iron_Visitor *v, Iron_Node *n) {
    VarValues *vv = v->ctx;
    if (arrlen(vv->closures) && arrlast(vv->closures) == n) (void)arrpop(vv->closures);
}

static bool var_values_visit(Iron_Visitor *v, Iron_Node *n) {
    VarValues *vv = v->ctx;
    const Iron_Node *in = arrlen(vv->closures) ? arrlast(vv->closures) : NULL;
    if (n == vv->decl) vv->home = in;
    if (n->kind == IRON_NODE_IDENT && is_var_argument(n) && iron_flow_ident_binding(n).decl == vv->decl)
        vv->elsewhere = true;
    if (n->kind == IRON_NODE_ASSIGN && in != vv->home) {
        const Iron_Node *t = ((const Iron_AssignStmt *)n)->target;
        if (t && t->kind == IRON_NODE_IDENT && iron_flow_ident_binding(t).decl == vv->decl)
            vv->elsewhere = true;
    }
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) arrput(vv->closures, (const Iron_Node *)n);
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
        if (a->target && a->target->kind == IRON_NODE_IDENT &&
            iron_flow_ident_binding(a->target).decl == vv->decl && a->value)
            arrput(vv->values, a->value);
    }
    return true;
}

/* Is the local `var` never given a value but its first? */
static bool keeps_value(Ctx *c, const Iron_Node *var) {
    if (!c->fn || !c->fn->decl) return false;
    VarValues vv = { .decl = var };
    Iron_Visitor v = { &vv, var_values_visit, var_values_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    bool once = !vv.elsewhere && !arrlen(vv.values);
    arrfree(vv.values);
    arrfree(vv.closures);
    return once;
}

/* How the function reached the object `y` names, when its identity is not
 * known: NULL for a local that holds a new object or a copy of such a
 * local. The same question for both sides: the code that starts a task,
 * and what the task captures (#2553). */
static const Iron_Node *handle_source(Ctx *c, const Iron_Node *init);

static const char *starter_how(Ctx *c, const Iron_Node *y, int depth) {
    if (!y || depth > 16) return "another binding";
    if (y->kind == IRON_NODE_FIELD_ACCESS) return "a field";
    if (y->kind == IRON_NODE_INDEX) return "a list element";
    if (y->kind != IRON_NODE_IDENT) return "a call";
    const Iron_Symbol *sym = ((const Iron_Ident *)y)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d) return "another binding";
    if (d->kind == IRON_NODE_PARAM) return "a parameter";
    const Iron_Node *init = NULL;
    if (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) {
        if (((const Iron_ValDecl *)d)->binding_count) return "a tuple part";
        init = ((const Iron_ValDecl *)d)->init;
    } else if (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global) {
        /* Every value the `var` is given must be known, not just its first. */
        VarValues vv = { .decl = d };
        Iron_Visitor vis = { &vv, var_values_visit, var_values_post };
        iron_ast_walk((Iron_Node *)c->fn->decl, &vis);
        arrfree(vv.closures);
        if (vv.elsewhere) { arrfree(vv.values); return "a `var` given other values"; }
        for (ptrdiff_t i = 0; i < arrlen(vv.values); i++) {
            const Iron_Node *x = vv.values[i];
            if (x->kind == IRON_NODE_IDENT && iron_flow_ident_binding(x).decl == d) continue;
            const char *how = fresh_value(c, x) ? NULL
                            : x->kind == IRON_NODE_IDENT ? starter_how(c, x, depth + 1)
                            : "a `var` given other values";
            if (how) { arrfree(vv.values); return how; }
        }
        arrfree(vv.values);
        init = ((const Iron_VarDecl *)d)->init;
    } else if (d->kind == IRON_NODE_FOR) {
        return "a loop variable";
    } else {
        return "another binding";
    }
    if (!init) return "another binding";
    if (fresh_value(c, init)) return NULL;
    if (init->kind == IRON_NODE_IDENT) return starter_how(c, init, depth + 1);
    const Iron_Node *source = handle_source(c, init);
    if (source) return starter_how(c, source, depth + 1);
    if (init->kind == IRON_NODE_FIELD_ACCESS) return "a field";
    if (init->kind == IRON_NODE_INDEX) return "a list element";
    if (init->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)init)->method &&
        strcmp(((const Iron_MethodCallExpr *)init)->method, "shared") == 0)
        return "a weak upgrade";
    if (init->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)init)->method &&
        iron_channel_receives(((const Iron_MethodCallExpr *)init)->method))
        return "a channel";
    return "a call";
}

static bool binding_renews(Ctx *c, const Iron_Symbol *sym, const Iron_Node *start);
static bool binding_confined(Ctx *c, const Iron_Symbol *sym, const Iron_Node *start, bool sends);
static bool reached_privately(Ctx *c, const Iron_Node *v, const Iron_Node *start);
static bool private_root(Ctx *c, const Iron_Symbol *sym, const Iron_Node *start);
static bool own_root(Ctx *c, const Iron_Symbol *sym, const char *name);
static bool names_symbol(const Iron_Node *n, const Iron_Symbol *sym);

static bool channel_stays_local(Ctx *c, const Iron_Node *receiver);
static bool turn_local_private(Ctx *c, const Iron_Node *d);
static const char *holder_how(const Iron_Node *x);
static const char *type_name_of(const void *decl);

/* `ch.send(x)` on a channel another thread can reach: `x`. Whoever takes
 * the value may write what it shares, ordered with nothing the sender does
 * next. */
static const Iron_Node *sent_value(Ctx *c, const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    const Iron_Type *recv = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (!is_named_object(recv, "Channel") || !mc->method || !iron_channel_sends(mc->method) ||
        mc->arg_count < 1 || !mc->args[0] || channel_stays_local(c, mc->object))
        return NULL;
    return mc->args[0];
}

/* The value a send hands to the thread that takes it, as an access of the
 * sender: NULL when the value is made in the send and new at every depth
 * (not a binding, fresh_in with `deep`). Nothing but the channel names
 * such an object, so the sender never reaches it, and whoever takes it
 * holds the only handle (#1408, #1505). What the send reads to make it
 * (`shared Cell(other.v)`) is an operand, met as an access of its own. */
static const Iron_Node *sent_access(Ctx *c, const Iron_Node *n) {
    const Iron_Node *sent = sent_value(c, n);
    if (sent && sent->kind != IRON_NODE_IDENT && fresh_in(c, sent, 0, true)) return NULL;
    return sent;
}

static void callee_sent_accesses(Ctx *c, const Iron_Node *n, CallAccess **out);
static bool made_of_new(Ctx *c, const Iron_Node *e);
static bool holds_only_new(Ctx *c, const Iron_Symbol *sym);

/* In the window of a captured `shared` handle: does the binding `id` names,
 * another one than the capture, hold the object the task captured? It does
 * when it may hold the object of one allocation the capture may hold, and
 * when it is the capture's copy by name, neither assigned again. */
#define BESIDE_HOW "a name kept beside the lock it was put in"

static bool window_alias(Window *w, WindowState *s, const Iron_Node *id) {
    if (!w->sym || !id || id->kind != IRON_NODE_IDENT) return false;
    if (hmgeti(w->c->apart, id) >= 0) return false;
    const Iron_Node *d = iron_flow_ident_binding(id).decl;
    if (!d || d == w->sym->decl_node) return false;
    for (ptrdiff_t i = 0; i < arrlen(w->c->rc_also); i++)
        if (w->c->rc_also[i] == d) return true;
    if (!w->rc) return false;
    if (s->captured >= 0 && iron_rc_identity(w->rc, s->holders, d) == s->captured) return true;
    int row = iron_rc_row(w->rc, d);
    if (s->active && row >= 0 && window_held(w, s)[row]) return true;
    return iron_rc_may_same(w->rc, s->holders, d, w->sym->decl_node);
}

static bool task_may_write(Ctx *c, Iron_Node *task, const Iron_Symbol *sym);

static void window_step(Iron_Flow *f, void *state, Iron_Node *n);

static void window_own(const Window *w, WindowState *s, const Iron_Node *x, bool holds) {
    if (!arrlen(w->owners) || !x || x->kind != IRON_NODE_IDENT) return;
    Iron_FlowBinding b = iron_flow_ident_binding(x);
    for (ptrdiff_t i = 0; b.decl && i < arrlen(w->owners); i++)
        if (w->owners[i].decl == b.decl && b.name && w->owners[i].name && strcmp(w->owners[i].name, b.name) == 0)
            window_owns(w, s)[i] = holds;
}

/* An initializer or a value that leaves nothing to end. */
static bool holds_nothing(const Iron_Node *e) {
    return !e || e->kind == IRON_NODE_NULL_LIT ||
           (e->kind == IRON_NODE_ARRAY_LIT && !((const Iron_ArrayLit *)e)->size &&
            ((const Iron_ArrayLit *)e)->element_count == 0);
}

/* What the node does to the locals whose end runs a block. */
/* Is every object of the declaration `type` that `e` is or leads to the
 * function's own, and never where a global leads to? */
static bool global_never_had(Ctx *c, const Iron_Node *e, const void *type) {
    const Iron_Symbol *of = e ? root_symbol(e) : NULL;
    return e && iron_borrow_reach_stays(c->fn, c->program, c->summaries, c->arena, of, of ? NULL : e, type, NULL, NULL);
}

static void window_owners(const Window *w, WindowState *s, const Iron_Node *n) {
    if (!arrlen(w->owners)) return;
    if (n->kind == IRON_NODE_RETURN) {
        window_own(w, s, ((const Iron_ReturnStmt *)n)->value, false);
    } else if (n->kind == IRON_NODE_ASSIGN) {
        window_own(w, s, ((const Iron_AssignStmt *)n)->target, !holds_nothing(((const Iron_AssignStmt *)n)->value));
    } else if (n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
        Iron_Node **args = mc ? mc->args : n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->args
                                                                     : ((const Iron_ConstructExpr *)n)->args;
        int argc = mc ? mc->arg_count : n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->arg_count
                                                                  : ((const Iron_ConstructExpr *)n)->arg_count;
        for (int i = 0; i < argc; i++) window_own(w, s, (const Iron_Node *)place_root(args[i]), true);
        if (!mc || !mc->object) return;
        bool empties = mc->moves_binding ||
                       (mc->method && !argc && !iron_borrow_call_target(w->c->summaries, n) &&
                        (strcmp(mc->method, "take") == 0 || strcmp(mc->method, "clear") == 0));
        if (empties) window_own(w, s, mc->object, false);
        else window_own(w, s, (const Iron_Node *)place_root(mc->object), true);
    }
}

/* The blocks that run at `n` then. When the window starts at one of them,
 * those that cannot follow it (a part that ends sooner, another closure the
 * value may be) go before it: they meet a task of an earlier round only. */
static bool runs_on_what_is_left(const Window *w, const Iron_Node *n);
static bool sends_after_use(const Window *w, const Iron_Node *n);
static bool hands_a_global(const Ctx *c, const Iron_Node *n);

static void window_runs(Iron_Flow *f, void *state, const Iron_Node *n, Iron_RunWhen when, const char *name) {
    const Window *w = iron_flow_ctx(f);
    if (w->measuring) return;
    const Iron_BlockRun *runs = runs_of(w->c, n);
    const Iron_BlockRun *start = NULL;
    for (ptrdiff_t i = 0; !start && i < arrlen(runs); i++)
        if (runs[i].run == w->start) start = &runs[i];
    if (w->sym && !start) return;
    enum { BEFORE, START, AFTER };
    for (int part = start ? BEFORE : AFTER; part <= AFTER; part++)
        for (ptrdiff_t i = 0; i < arrlen(runs); i++) {
            if (runs[i].when != when) continue;
            if (when == IRON_RUN_SCOPE &&
                (!name != !runs[i].name || (name && strcmp(name, runs[i].name) != 0)))
                continue;
            if (start && part != (&runs[i] == start                       ? START
                                  : iron_borrow_runs_then(start, &runs[i]) ? AFTER : BEFORE))
                continue;
            if (w->sym && &runs[i] != start) continue;
            window_step(f, state, (Iron_Node *)runs[i].run);
        }
}

/* A call of a lambda the spawn is written in runs the spawn: the body is
 * followed from the state at the call, and what it leaves (a task still
 * running, or one it awaited) is the state after the call (#2353). */
static void window_node(Iron_Flow *f, void *state, Iron_Node *n) {
    Window *w = iron_flow_ctx(f);
    /* (What a task captures is copied before it starts.) */
    if (n->kind == IRON_NODE_SPAWN) window_runs(f, state, n, IRON_RUN_AT, NULL);
    window_step(f, state, n);
    window_owners(w, state, n);
    if (n->kind != IRON_NODE_SPAWN && n->kind != IRON_NODE_LAMBDA) window_runs(f, state, n, IRON_RUN_AT, NULL);
    if (w->measuring || !w->via || n->kind != IRON_NODE_CALL) return;
    const Via *via = via_of(w, lambda_value(((Iron_CallExpr *)n)->callee));
    if (via) iron_flow_call_lambda_once(f, state, via->lambda);
}

/* `for v in h` over a table that is shared: read when the loop starts, and
 * on every round to the last. */
static void window_loop_over(Iron_Flow *f, void *state, Iron_Node *stmt, Iron_Node *expr, bool left) {
    window_runs(f, state, expr, left ? IRON_RUN_LEFT : IRON_RUN_AFTER, NULL);
    const Window *w = iron_flow_ctx(f);
    if (stmt->kind == IRON_NODE_FOR && stmt != w->start && !w->measuring && table_of_handle(expr))
        window_step(f, state, stmt);
}

/* What a call reaches. A call of a lambda the spawn is written in is
 * followed in its body, which window_node runs after this: the call
 * itself reaches only what it is given. */
static void window_call_accesses(const Window *w, const Iron_Node *n, CallAccess **out) {
    if (n->kind == IRON_NODE_CALL && w->via &&
        via_of(w, lambda_value(((Iron_CallExpr *)n)->callee))) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        for (int i = 0; i < ce->arg_count; i++) value_accesses(w->c, ce->args[i], out);
        return;
    }
    call_accesses(w->c, n, out);
}

/* `t`, or `t.take()`, which is how a named handle is handed on. */
static const Iron_Node *handed_handle(const Iron_Node *x) {
    if (x && x->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)x;
        if (mc->method && strcmp(mc->method, "take") == 0 && mc->arg_count == 0) return mc->object;
    }
    return x;
}

/* The spawn or the call that made the task a handle is of, through locals
 * bound once (`val t = go(h)`, `val u = t.take()`); another node when that
 * is not known. */
static const Iron_Node *handle_origin(Ctx *c, const Iron_Node *x) {
    for (int depth = 0; x && depth < 16; depth++) {
        x = handed_handle(x);
        const Iron_Node *d = x ? iron_flow_ident_binding(x).decl : NULL;
        if (!d) return x;
        if (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global &&
            !((const Iron_ValDecl *)d)->binding_count) {
            x = ((const Iron_ValDecl *)d)->init;
        } else if (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global) {
            VarValues vv = { .decl = d };
            Iron_Visitor v = { &vv, var_values_visit, var_values_post };
            iron_ast_walk((Iron_Node *)c->fn->decl, &v);
            bool once = !vv.elsewhere && !arrlen(vv.values);
            arrfree(vv.closures);
            arrfree(vv.values);
            if (!once) return NULL;
            x = ((const Iron_VarDecl *)d)->init;
        } else {
            return d;
        }
    }
    return NULL;
}

static void window_step(Iron_Flow *f, void *state, Iron_Node *n) {
    Window *w = iron_flow_ctx(f);
    WindowState *s = state;
    if (w->measuring) {
        s->access |= task_access(w, n);
        return;
    }
    iron_rc_use(w->rc, s->holders, n);
    if (s->captured >= 0 && (n->kind == IRON_NODE_RC || n->kind == IRON_NODE_CALL) &&
        iron_rc_site(w->rc, n) == s->captured)
        s->captured = -1;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
        const Iron_Node *d = iron_flow_ident_binding(a->target).decl;
        iron_rc_bind(w->rc, s->holders, d, a->value);
        window_hold(w, s, d, a->value);
    }
    bool again_sends = false, moved = s->moved;
    if (s->active && w->start && w->start == w->c->apart_send && (n == w->start || n == w->c->apart_arg)) return;
    if (w->start && w->start == w->c->refilled_send) {
        const Iron_Node *to = n->kind == IRON_NODE_ASSIGN ? ((const Iron_AssignStmt *)n)->target : n;
        if (hmgeti(w->c->refills_sent, to) >= 0) {
            if (to != n) s->active = s->lost = false;
            return;
        }
    }
    if (n == w->start) {
        /* Reached again while the task of an earlier turn may still run. */
        if (s->active && w->task_writes && w->sym && !w->found && iron_flow_final(f)) w->found = n;
        /* Both tasks write an object neither has an identity for, and no
         * lock orders them. */
        bool again = w->holders && s->active && iron_flow_final(f) &&
                     (n->kind == IRON_NODE_SPAWN || w->callee);
        for (ptrdiff_t i = 0; again && !w->found && i < arrlen(w->holders->uses); i++) {
            for (ptrdiff_t j = i; !w->found && j < arrlen(w->holders->uses); j++) {
                const HolderUse *a = &w->holders->uses[i], *b = &w->holders->uses[j];
                if (!names_meet(use_type_name(a), use_type_name(b))) continue;
                if (!(a->write || b->write) || !(a->how || b->how)) continue;
                if (a->sym && a->sym == b->sym) continue;
                if (a->through || b->through) continue;
                if (tables_differ(a->table, b->table)) continue;
                if (a->lock && b->lock && same_place(a->lock, b->lock) &&
                    lock_same_each_turn(w->c, a->lock, n))
                    continue;
                if (both_alone(w->c, a, b) || roles_apart(a->role, b->role)) continue;
                w->found = n;
                w->c->holder_hit = a->how ? a : b;
                w->c->holder_starter = NULL;
            }
        }
        /* What the callee does before it sends, it does while the thread that
         * took what an earlier turn sent may be running. */
        again_sends = w->by_call && s->active && !w->found && iron_flow_final(f) && sends_after_use(w, n);
        if (w->again && s->active && iron_flow_final(f)) *w->again = true;
        if (s->active) s->lost = true;
        else if (arrlen(w->renewals)) memset(window_renewed(w, s), 0, (size_t)arrlen(w->renewals));
        s->waited = s->moved = false;
        if (w->rc) {
            unsigned char *held = window_held(w, s);
            const Iron_Node *own = w->sym->decl_node;
            for (int i = 0; i < iron_rc_rows(w->rc); i++) {
                const Iron_Node *d = iron_rc_row_decl(w->rc, i);
                if (!s->active) held[i] = 0;
                if (d == own || iron_rc_may_same(w->rc, s->holders, d, own)) held[i] = 1;
            }
            s->captured = iron_rc_identity(w->rc, s->holders, own);
        }
        s->active = true;
        if (!again_sends) return;
    }
    if (!s->active) return;
    if (w->place) {
        int changes = place_changes(w->place, n);
        if (changes & 1) s->active = s->lost = false;
        if (changes & 2) s->moved = true;
        return;
    }
    if (n->kind == IRON_NODE_AWAIT && w->start && !w->stored && (w->start->kind == IRON_NODE_SPAWN || w->ends_by_result)) {
        if (handle_origin(w->c, ((Iron_AwaitExpr *)n)->handle) == w->start && !s->lost && !w->unended)
            s->active = false;
    }
    /* The caller has the handle from here on, and awaits it or not. */
    if (w->hands_back && n->kind == IRON_NODE_RETURN && !s->lost && !w->unended &&
        handle_origin(w->c, ((const Iron_ReturnStmt *)n)->value) == w->start) {
        s->active = false;
        w->handed = true;
    }
    /* The `recv` that takes the task's one send (#1264). */
    if (w->pub && w->pub->is_channel && !s->lost && !w->unended &&
        is_flag_call(n, w->pub->flag, "recv"))
        s->active = false;
    if (w->beside) {
        if (w->rebinds && n->kind == IRON_NODE_ASSIGN &&
            iron_flow_ident_binding(((const Iron_AssignStmt *)n)->target).decl == w->own->decl_node &&
            gives_another(w->c, (const Iron_AssignStmt *)n))
            s->active = false;
        if (w->refilled && refills(w->c, n, w->refilled)) s->active = false;
        if (w->emptied && n != w->start && lock_emptied(w->names, w->emptied, n)) s->active = false;
        if (!s->active || !iron_flow_final(f)) return;
        arrput(*w->beside, n);
        if (iron_borrow_run_block(n)) return;
        CallArgs called = call_args(w->c->summaries, n);
        callback_access(w, s, n, &called);
        return;
    }
    if (w->holders && s->active && iron_flow_final(f) && !w->found && !runs_on_what_is_left(w, n)) {
        /* A field read or written through a handle, and what a call may
         * write: a method does with `self`, and a callee with what it is
         * given, what its body says, a "may" fact counted as a write. */
        CallAccess *acc = NULL;
        const Iron_Node *sent_on = NULL;
        if (n->kind == IRON_NODE_FIELD_ACCESS) {
            const Iron_Node *y = ((const Iron_FieldAccess *)n)->object;
            const void *type = object_of_handle(y);
            if (type) arrput(acc, ((CallAccess){ .x = y, .type = type, .reads = true }));
        } else if (n->kind != IRON_NODE_ASSIGN) {
            window_call_accesses(w, n, &acc);
            /* A send by the code beside the task: what is sent, unless it
             * is a new object made in the send (#1505). */
            const Iron_Node *sent = sent_access(w->c, n);
            if (sent) {
                value_accesses(w->c, sent, &acc);
                sent_on = ((const Iron_MethodCallExpr *)n)->object;
            }
            /* (`k = K(new, ch)` ended one value, and the next one ends later:
             * what that has is not what the first one sent.) */
            const Iron_Node *of = iron_borrow_run_block(n) && iron_borrow_run_block(w->start)
                                      ? ((const Iron_MethodCallExpr *)n)->object : NULL;
            if (!of || !root_symbol(of) || root_symbol(of) != root_symbol(((const Iron_MethodCallExpr *)w->start)->object) ||
                !holds_only_new(w->c, root_symbol(of)))
                callee_sent_accesses(w->c, n, &acc);
        }
        /* The object that holds a place the node writes, however deep the
         * place is in it and whether it is assigned, given to a `var`
         * parameter or changed by a method (#2168). */
        const Iron_Node **through = NULL;
        handle_writes(w->c, w->c->summaries, n, false, &through);
        for (ptrdiff_t i = 0; i < arrlen(through); i++) {
            const void *type = object_of_handle(through[i]);
            if (type) arrput(acc, ((CallAccess){ .x = through[i], .type = type }));
        }
        arrfree(through);
        /* The task that runs the code being walked, when that is another
         * task started in the window: a capture it keeps to itself is its
         * own. */
        const Iron_Node *runner = NULL;
        for (const Window *frame = w; frame && !runner; frame = frame->parent)
            if (frame->root && frame->root->kind == IRON_NODE_SPAWN) runner = frame->root;
        for (ptrdiff_t i = 0; i < arrlen(acc) && !w->found; i++) {
            if (acc[i].idle) continue;
            const Iron_Node *y = acc[i].x;
            if (w->only_from && root_symbol(y ? y : acc[i].root) != w->only_from) continue;
            if (w->replaced_in && root_symbol(y ? y : acc[i].root) == w->replaced_in && !hands_a_global(w->c, n)) continue;
            if (w->received && moved && root_symbol(y ? y : acc[i].root) == w->received) continue;
            bool read_guard = false;
            const Iron_Node *lock = y ? reach_lock(w->c, y, &read_guard)
                                    : acc[i].lock ? acc[i].lock
                                    : reach_lock(w->c, acc[i].root, &read_guard);
            /* Reached from a local that keeps everything it reaches to
             * itself: not what the task reaches. */
            const Iron_Node *from_value = y ? (y->kind != IRON_NODE_IDENT ? y : NULL) : acc[i].root;
            if (from_value && (!lock || acc[i].under) && reached_privately(w->c, from_value, runner)) continue;
            /* A write through what a read guard hands out is not ordered
             * against the other readers. */
            bool wr = !acc[i].reads;
            if (lock && read_guard && wr) lock = NULL;
            const char *how = lock && !acc[i].under ? "a lock guard"
                                 : acc[i].beside ? BESIDE_HOW
                                 : !y && iron_borrow_run_block(n) ? "the value a block runs on"
                                 : !y ? "what a call is given"
                                 : starter_how(w->c, y, 0);
            const Iron_Symbol *ysym = y && y->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)y)->resolved_sym : NULL;
            const HolderUse *u = holder_match(w->holders, acc[i].type, table_of_access(&acc[i]), wr,
                                              how != NULL, ysym, lock, sent_on,
                                              acc[i].alone || guard_alone(w->c, y ? y : acc[i].root, acc[i].type, wr) ? w->c : NULL,
                                              root_symbol(y ? y : acc[i].root), access_role(&acc[i]),
                                              arrlen(w->renewals) ? window_renewed(w, s) : NULL);
            /* A local that holds a new object no one else holds is not the
             * object the task reaches some other way. */
            if (u && u->how && !how && y->kind == IRON_NODE_IDENT &&
                binding_confined(w->c, ((const Iron_Ident *)y)->resolved_sym, runner, true))
                u = NULL;
            /* Nor is one made for this very access (`Svc(shared Cell(0))`,
             * as in sent_access). A run of a block was asked in run_accesses. */
            if (u && from_value && (!lock || acc[i].under) && !iron_borrow_run_block(n) &&
                (fresh_in(w->c, from_value, 0, true) || (w->by_call && made_of_new(w->c, from_value))))
                u = NULL;
            /* What was sent is what a global leads to, and this never was. */
            if (u && w->from_global && global_never_had(w->c, y ? y : acc[i].root, acc[i].type)) u = NULL;
            /* The callee's task has its objects from one value that keeps
             * them, or this access is made through another such value: two
             * services, each with objects of its own (#2555). */
            const Iron_Ident *rid = u && w->callee ? place_root(y ? y : acc[i].root) : NULL;
            const Iron_Symbol *rsym = rid ? rid->resolved_sym : NULL;
            if (rsym && ((w->own && rsym != w->own) || (!names_symbol(w->start, rsym) &&
                                                       own_root(w->c, rsym, type_name_of(acc[i].type)))))
                u = NULL;
            if (u) {
                w->found = n;
                w->c->holder_hit = u;
                w->c->holder_starter = u->how && !u->sym ? NULL : how;
            }
        }
        arrfree(acc);
    }
    if (!iron_flow_final(f) || w->found) return;
    if (iron_borrow_run_block(n)) return;
    if (!w->sym) {
        /* A closure the starter calls makes its accesses too. */
        if (w->holders) {
            Writes called = writes_of(w->c, w->c->summaries, n);
            callback_access(w, s, n, &called.call);
        }
        return;
    }
    if (!w->writes_only && n->kind == IRON_NODE_IDENT &&
        ((matches(w, (Iron_Ident *)n) && !iron_rc_copy(w->rc, n)) ||
         (w->task_writes && !iron_rc_copy(w->rc, n) && window_alias(w, s, n))))
        w->found = n;
    Writes writes = writes_of(w->c, w->c->summaries, n);
    const Iron_Node *place;
    while (!w->found && (place = next_write(&writes))) {
        const Iron_Ident *id = place_root(place);
        if (matches(w, id)) w->found = n;
        else if (id && (const Iron_Node *)id != place && window_alias(w, s, (const Iron_Node *)id))
            w->found = (const Iron_Node *)id;
    }
    /* A global the task uses, written under another name. */
    const RenamedWrite *renamed = w->found || !w->sym || !w->sym->decl_node ? NULL : renamed_writes(w->c, n);
    for (ptrdiff_t i = 0; i < arrlen(renamed); i++)
        if (renamed[i].global == w->sym->decl_node && w->sym->name && strcmp(renamed[i].name, w->sym->name) == 0)
            w->found = n;
    /* What a call may write: the object its `shared` receiver or argument
     * shares. A handle the task sends is written by whoever takes it. */
    if (!w->found && w->may_writes) {
        const Iron_Node *sent = sent_value(w->c, n);
        if (sent && sent->kind == IRON_NODE_IDENT && matches(w, (const Iron_Ident *)sent)) w->found = n;
    }
    if (!w->found && (w->may_writes || w->rc || arrlen(w->c->rc_also))) {
        CallAccess *acc = NULL;
        window_call_accesses(w, n, &acc);
        if (!w->may_writes) value_accesses(w->c, sent_value(w->c, n), &acc);
        /* A method that may change a part of the object (`h.part.bump()`):
         * the other places a node writes are followed from their root
         * above. */
        const Iron_Node **through = NULL;
        handle_writes(w->c, w->c->summaries, n, false, &through);
        for (ptrdiff_t i = 0; i < arrlen(through); i++)
            arrput(acc, ((CallAccess){ .x = through[i] }));
        arrfree(through);
        for (ptrdiff_t i = 0; i < arrlen(acc) && !w->found; i++) {
            const Iron_Node *x = acc[i].x;
            if (!x || x->kind != IRON_NODE_IDENT || (acc[i].reads && (w->may_writes || !w->task_writes)))
                continue;
            if (w->may_writes ? matches(w, (const Iron_Ident *)x) : window_alias(w, s, x))
                w->found = w->may_writes ? n : x;
        }
        arrfree(acc);
    }
    if (!w->found) callback_access(w, s, n, &writes.call);
}

static void window_declare(Iron_Flow *f, void *state, Iron_FlowBinding b, const Iron_Node *init) {
    Window *w = iron_flow_ctx(f);
    WindowState *s = state;
    for (ptrdiff_t i = 0; i < arrlen(w->owners); i++)
        if (w->owners[i].decl == b.decl && (!b.name || !w->owners[i].name || strcmp(w->owners[i].name, b.name) == 0))
            window_owns(w, s)[i] = b.decl->kind == IRON_NODE_FOR || b.decl->kind == IRON_NODE_PATTERN ||
                                   !holds_nothing(init);
    const Iron_Node *source = w->rc ? handle_source(w->c, init) : NULL;
    if (source) init = source;
    iron_rc_bind(w->rc, s->holders, b.decl, init ? init : b.decl);
    window_hold(w, s, b.decl, init);
    /* A new cell, or a new object no one else holds, on the next turn is
     * not what the earlier task uses. A copy of an outer handle is. */
    if (w->start && w->sym && w->renews && b.decl == w->sym->decl_node) s->active = s->lost = false;
    if (w->received && b.decl == w->received->decl_node) s->moved = true;
    for (ptrdiff_t i = 0; w->place && i < arrlen(w->place->names); i++) {
        if (w->place->names[i].decl != b.decl || (b.name && w->place->names[i].name && strcmp(b.name, w->place->names[i].name) != 0) ||
            (w->place->names[i].from && !s->moved))
            continue;
        if (w->place->names[i].source) s->moved = true;
        else s->active = s->lost = false;
    }
    /* So is a new value whose own objects are all the callee's task has. */
    if (w->own && b.decl == w->own->decl_node) s->active = s->lost = false;
    for (ptrdiff_t i = 0; s->active && !s->waited && i < arrlen(w->renewals); i++) {
        const Renewal *r = &w->renewals[i];
        if (r->decl && r->decl == b.decl && (!r->name || !b.name || strcmp(r->name, b.name) == 0))
            window_renewed(w, s)[i] = 1;
    }
}

static Iron_FlowClosureAction window_closure(Iron_Flow *f, void *state, Iron_Node *n,
                                              Iron_FlowClosureKind kind) {
    Window *w = iron_flow_ctx(f);
    if (w->measuring) {
        /* A task the task starts makes its accesses too. */
        if (kind == IRON_FLOW_CLOSURE_SPAWN) {
            Window m = { .c = w->c, .sym = w->sym, .measuring = true, .parent = w };
            for (const Window *frame = w; frame; frame = frame->parent)
                if (frame->root == n) return IRON_FLOW_CLOSURE_SKIP;
            ((WindowState *)state)->access |= run_window(m, n).access;
        }
        return IRON_FLOW_CLOSURE_SKIP;
    }
    if (kind == IRON_FLOW_CLOSURE_PARALLEL_FOR) return IRON_FLOW_CLOSURE_INLINE;
    /* A lambda around the spawn that is not only called (it is given to a
     * function, stored, returned, named by another closure) may run from
     * here on, any number of times. */
    if (kind == IRON_FLOW_CLOSURE_LAMBDA) {
        window_runs(f, state, n, IRON_RUN_AT, NULL);
        const Via *via = via_of(w, n);
        return via && !via->only_called ? IRON_FLOW_CLOSURE_INLINE : IRON_FLOW_CLOSURE_SKIP;
    }
    /* Another task that may run a lambda around the spawn starts the task
     * at a time of its own, and its `await` does not end what it started. */
    if (kind == IRON_FLOW_CLOSURE_SPAWN && n != w->start && w->via && via_named_in(w, n)) {
        WindowState *s = state;
        s->active = s->lost = true;
        s->captured = -1;
    }
    if (kind == IRON_FLOW_CLOSURE_SPAWN && n != w->start) window_runs(f, state, n, IRON_RUN_TASK, NULL);
    bool other_task = n != w->start && ((WindowState *)state)->active && !w->found &&
                      iron_flow_final(f) && kind == IRON_FLOW_CLOSURE_SPAWN;
    if (other_task && w->sym) {
        const Iron_SpawnStmt *sp = (const Iron_SpawnStmt *)n;
        for (int i = 0; i < sp->capture_count && !w->found; i++) {
            const Iron_CaptureEntry *cap = &sp->captures[i];
            if (cap->sym == w->sym) {
                if (w->writes_only) body_access(w, state, n);
                else w->found = n;
                break;
            }
            /* Another task that holds the object through a second binding. */
            if (w->writes_only || !cap->sym || !cap->sym->decl_node) continue;
            const Iron_Node *d = cap->sym->decl_node;
            bool same = false;
            for (ptrdiff_t k = 0; k < arrlen(w->c->rc_also); k++) same |= w->c->rc_also[k] == d;
            WindowState *s = state;
            int row = iron_rc_row(w->rc, d);
            if (row >= 0 && window_held(w, s)[row]) same = true;
            if (!same && w->rc)
                same = (s->captured >= 0 && iron_rc_identity(w->rc, s->holders, d) == s->captured) ||
                       iron_rc_may_same(w->rc, s->holders, d, w->sym->decl_node);
            if (same && (w->task_writes || task_may_write(w->c, n, cap->sym))) w->found = n;
        }
    }
    /* What another task started in the window does, the starter does as far
     * as the objects without an identity go: both run beside the task. */
    if (other_task && !w->sym && (w->holders || w->beside)) body_access(w, state, n);
    return IRON_FLOW_CLOSURE_SKIP;
}

static void window_exit(Iron_Flow *f, const void *state) {
    Window *w = iron_flow_ctx(f);
    w->outstanding = ((const WindowState *)state)->active;
    if (w->measuring) w->access = ((const WindowState *)state)->access;
}

typedef struct {
    const Iron_Node *decl;
    const Iron_Node *awaited;
    bool             moved;
} HandleUses;

static bool handle_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    HandleUses *u = v->ctx;
    if (n->kind == IRON_NODE_AWAIT) u->awaited = ((const Iron_AwaitExpr *)n)->handle;
    if (n->kind == IRON_NODE_IDENT && n != u->awaited && iron_flow_ident_binding(n).decl == u->decl) u->moved = true;
    return !u->moved;
}

/* Does the end of the local wait for the task of the window? It holds the
 * task's handle, which is used for nothing but an `await`. */
static bool waits_for_task(const Window *w, const Iron_FlowBinding *b) {
    const Iron_Node *d = b->decl;
    if (!w->start || w->unended || !b->name || strcmp(b->name, "_") == 0) return false;
    if (w->start->kind != IRON_NODE_SPAWN && !w->ends_by_result) return false;
    if (d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->init != w->start ||
        ((const Iron_ValDecl *)d)->binding_count)
        return false;
    HandleUses u = { d, NULL, false };
    Iron_Visitor v = { &u, handle_uses_visit, NULL };
    iron_ast_walk((Iron_Node *)w->c->fn->decl, &v);
    return !u.moved;
}

static void window_scope_exit(Iron_Flow *f, void *state, const Iron_Node *scope,
                              const Iron_FlowBinding *locals, int count, Iron_FlowExitKind kind) {
    Window *w = iron_flow_ctx(f);
    (void)scope;
    (void)kind;
    for (int i = 0; arrlen(w->owners) && i < count; i++) {
        bool holds = false;
        for (ptrdiff_t k = 0; !holds && k < arrlen(w->owners); k++)
            holds = w->owners[k].decl == locals[i].decl && window_owns(w, state)[k] &&
                    (!locals[i].name || !w->owners[k].name || strcmp(w->owners[k].name, locals[i].name) == 0);
        if (holds) window_runs(f, state, locals[i].decl, IRON_RUN_SCOPE, locals[i].name);
    }
    for (int i = 0; w->rc && i < count; i++) {
        iron_rc_bind(w->rc, ((WindowState *)state)->holders, locals[i].decl, NULL);
        window_hold(w, state, locals[i].decl, NULL);
    }
    WindowState *s = state;
    for (int i = 0; arrlen(w->renewals) && s->active && !s->waited && i < count; i++)
        s->waited = waits_for_task(w, &locals[i]);
    if (w->pub && s->active && !s->lost && !w->unended && !w->measuring &&
        block_after_store(w, scope))
        s->active = false;
}

/* ── Publication through an atomic flag (#1169) ───────────────────────────── */

/* Manual 7.5.2: atomic operations are sequentially consistent, and a store
 * happens before each load that reads its value. A task that does all its
 * accesses to an object and then stores a value no one else stores into a
 * flag publishes the object: once the code that started it has loaded that
 * value, every access of the task happens before what it does next, and
 * the task makes no more. The shape followed, and nothing else:
 *
 *   - the flag is a local `val` of the function, `AtomicInt.new(i)` or
 *     `AtomicBool.new(i)` with a literal `i`, used only by `get()` (in any
 *     thread) and by one `set(v)`, with a literal `v` other than `i`: the
 *     flag holds `i` until that store and `v` after it;
 *   - that `set(v)` is a statement of the task's own body, not nested in
 *     anything, and the spawn runs at most once per flag (no loop or
 *     closure between the flag's block and the spawn);
 *   - before it, the task reaches the object only as `h.f`, where `h` is
 *     the captured handle and `f` a field of a scalar or `String` type, not
 *     in a closure, a nested task or a `defer`; after it, the task names
 *     neither the handle nor any other captured `shared` or `weak` handle;
 *   - the code that started the task leaves a `while` whose condition is
 *     `flag.get() != v` or `flag.get() == i` (either side), or for an
 *     `AtomicBool` `not flag.get()` or `flag.get()`: leaving it by its
 *     condition, not by `break`, means the load read `v`; or it leaves the
 *     block of an `if` whose condition shows the flag holds `v` (the then
 *     block when it is true, the `else` when it is false), which is how
 *     `while true { if flag.get() == v { break } }` waits (#1264).
 *
 * A channel takes the flag's place the same way (#1264): one `send` in the
 * task's top-level statements, `recv()` as its only other use; a `send`
 * happens before the `recv` that takes its value, and the `recv` that
 * returns took that one.
 *
 * From there on the task's accesses are over and ordered before the
 * starter's, so its window closes as at an `await`. */

static bool literal_of(const Iron_Node *n, long long *out) {
    if (!n) return false;
    if (n->kind == IRON_NODE_BOOL_LIT) { *out = ((const Iron_BoolLit *)n)->value ? 1 : 0; return true; }
    bool neg = false;
    if (n->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)n)->op == IRON_TOK_MINUS) {
        neg = true;
        n = ((const Iron_UnaryExpr *)n)->operand;
    }
    if (!n || n->kind != IRON_NODE_INT_LIT || !((const Iron_IntLit *)n)->value) return false;
    const char *v = ((const Iron_IntLit *)n)->value;
    long long x = 0;
    if (!*v) return false;
    for (const char *p = v; *p; p++) {
        if (*p < '0' || *p > '9' || x > 100000000000000LL) return false;
        x = x * 10 + (*p - '0');
    }
    *out = neg ? -x : x;
    return true;
}

/* The `val` a flag identifier names, with its initial value. */
/* `shared X(...)` makes the object and the first handle to it at once: the
 * `X(...)` in it, and any other value as it is (#1405). */
static const Iron_Node *new_behind_handle(const Iron_Node *init) {
    return init->kind == IRON_NODE_RC && ((const Iron_RcExpr *)init)->inner
               ? ((const Iron_RcExpr *)init)->inner : init;
}

static const Iron_Node *flag_decl(const Iron_Node *id, long long *initial, bool *is_bool) {
    if (!id || id->kind != IRON_NODE_IDENT || !((const Iron_Ident *)id)->resolved_sym) return NULL;
    const Iron_Node *d = ((const Iron_Ident *)id)->resolved_sym->decl_node;
    if (!d || d->kind != IRON_NODE_VAL_DECL) return NULL;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
    const Iron_Node *made = vd->init ? new_behind_handle(vd->init) : NULL;
    if (vd->is_global || vd->binding_count > 0 || !made || made->kind != IRON_NODE_METHOD_CALL)
        return NULL;
    const Iron_Type *t = vd->declared_type ? vd->declared_type : ((const Iron_Ident *)id)->resolved_type;
    if (!iron_sync_type(through_sync_handle(t))) return NULL;
    bool b = is_named_object(t, "AtomicBool");
    if (!b && !is_named_object(t, "AtomicInt")) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)made;
    if (!mc->method || strcmp(mc->method, "new") != 0 || mc->arg_count != 1 || !mc->object ||
        mc->object->kind != IRON_NODE_IDENT || !((const Iron_Ident *)mc->object)->name ||
        strcmp(((const Iron_Ident *)mc->object)->name, b ? "AtomicBool" : "AtomicInt") != 0)
        return NULL;
    if (!literal_of(mc->args[0], initial)) return NULL;
    *is_bool = b;
    return d;
}

/* `Channel[T](n)`, or a handle to one that is made there. */
static bool makes_channel(const Iron_Node *e) {
    const Iron_Node *made = new_behind_handle(e);
    int k = (int)made->kind;
    if (k == IRON_NODE_CONSTRUCT) return true;
    const Iron_Node *callee = k == IRON_NODE_CALL ? ((const Iron_CallExpr *)made)->callee : NULL;
    if (!callee || (callee->kind != IRON_NODE_INDEX && callee->kind != IRON_NODE_IDENT)) return false;
    const Iron_Node *base = callee->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)callee)->object : callee;
    return base && base->kind == IRON_NODE_IDENT && ((const Iron_Ident *)base)->name &&
           strcmp(((const Iron_Ident *)base)->name, "Channel") == 0;
}

/* The `val` a channel identifier names, made by `Channel[T](n)` in this
 * function. */
static const Iron_Node *channel_decl(const Iron_Node *id) {
    if (!id || id->kind != IRON_NODE_IDENT || !((const Iron_Ident *)id)->resolved_sym) return NULL;
    const Iron_Node *d = ((const Iron_Ident *)id)->resolved_sym->decl_node;
    if (!d || d->kind != IRON_NODE_VAL_DECL) return NULL;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
    if (vd->is_global || vd->binding_count > 0 || !vd->init) return NULL;
    /* A new channel, not one taken from another place. */
    if (!makes_channel(vd->init)) return NULL;
    if (!is_named_object(((const Iron_Ident *)id)->resolved_type, "Channel")) return NULL;
    return d;
}

static bool names_decl(const Iron_Node *n, const Iron_Node *decl) {
    return n && n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym &&
           ((const Iron_Ident *)n)->resolved_sym->decl_node == decl;
}

static bool is_flag_call(const Iron_Node *n, const Iron_Node *flag, const char *method) {
    if (!n || n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    return names_decl(mc->object, flag) && mc->method && strcmp(mc->method, method) == 0;
}

typedef struct {
    const Iron_Node *flag, *store;
    const char *load;            /* `get` for a flag, `recv` for a channel */
    const Iron_Node **ok;        /* stb_ds: flag identifiers used as a receiver */
    bool bad;
} FlagUses;

static bool flag_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    FlagUses *u = v->ctx;
    if (u->bad) return false;
    if (n->kind == IRON_NODE_METHOD_CALL && names_decl(((Iron_MethodCallExpr *)n)->object, u->flag)) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        if (n == u->store || (is_flag_call(n, u->flag, u->load) && mc->arg_count == 0))
            arrput(u->ok, mc->object);
        else u->bad = true;
    } else if (n->kind == IRON_NODE_IDENT && names_decl(n, u->flag)) {
        bool ok = false;
        for (ptrdiff_t i = 0; i < arrlen(u->ok); i++) if (u->ok[i] == n) { ok = true; break; }
        if (!ok) u->bad = true;
    }
    return !u->bad;
}

/* The path from the function's root to the spawn: no loop or closure may
 * lie between the block that declares the flag and the spawn. */
typedef struct {
    const Iron_Node *spawn, *flag;
    const Iron_Node **path;     /* stb_ds */
    bool found, once;
} SpawnPath;

static bool spawn_path_visit(Iron_Visitor *v, Iron_Node *n) {
    SpawnPath *sp = v->ctx;
    if (sp->found) return false;
    if (n == sp->spawn) {
        sp->found = true;
        for (ptrdiff_t i = arrlen(sp->path) - 1; i >= 0; i--) {
            const Iron_Node *a = sp->path[i];
            if (a->kind == IRON_NODE_BLOCK) {
                const Iron_Block *b = (const Iron_Block *)a;
                for (int k = 0; k < b->stmt_count; k++)
                    if (b->stmts[k] == sp->flag) { sp->once = true; return false; }
            }
            if (a->kind == IRON_NODE_WHILE || a->kind == IRON_NODE_FOR ||
                a->kind == IRON_NODE_LAMBDA || a->kind == IRON_NODE_SPAWN)
                return false;
        }
        return false;
    }
    arrput(sp->path, n);
    return true;
}

static void spawn_path_post(Iron_Visitor *v, Iron_Node *n) {
    SpawnPath *sp = v->ctx;
    if (!sp->found && arrlen(sp->path) && arrlast(sp->path) == n) (void)arrpop(sp->path);
}

/* How the task reaches the handle: only `h.f` of a scalar or `String`
 * field, outside closures, nested tasks and `defer`s. After the store (and
 * in a closure, a nested task or a `defer`, which may run after it) the
 * task names no binding that may reach the object (#1296). */
typedef struct {
    Ctx *c;
    const Iron_SpawnStmt *task;
    const Iron_Symbol *sym;
    bool after;                 /* in or after the store */
    int nested;                 /* inside a closure, a task or a defer */
    const Iron_Node **ok;       /* stb_ds */
    NodeSet *declared_after;    /* nodes of the statements from the store on */
    bool bad;
} TaskUses;

static bool plain_field(const Iron_Type *t) {
    return t && (int)t->kind >= (int)IRON_TYPE_INT && (int)t->kind <= (int)IRON_TYPE_STRING;
}

static bool is_nesting(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_DEFER ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}

/* Can a binding of type `t` reach a `shared` object that can be written:
 * a `shared` or `weak` handle to one in it at any depth, or a closure, an
 * interface value or a generic value, which may hold anything, or a lock
 * that holds such a handle (thread_safety.c, with proof required). */
static bool may_reach_object(const Iron_Type *t) {
    Iron_ThreadPart part;
    if (iron_thread_unsafe_type(t, false, true, &part)) return true;
    const void **types = NULL, **seen = NULL;
    reach_types_in(t, &types, &seen, LOCKS_ALL, 0);
    bool any = arrlen(types) > 0;
    arrfree(types);
    arrfree(seen);
    return any;
}

static bool task_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    TaskUses *u = v->ctx;
    if (u->bad) return false;
    if (is_nesting(n)) u->nested++;
    if (u->after) hmput(u->declared_after, (const Iron_Node *)n, 1);
    if ((u->after || u->nested) && (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL)) {
        /* A function that uses what a lock global holds: a handle to that
         * object may be held outside the lock (#1318). */
        const LockGlobal *locks = lock_globals(u->c);
        for (ptrdiff_t g = 0; !u->bad && g < arrlen(locks); g++) u->bad = call_uses_lock_global(u->c, n, &locks[g], 0);
    }
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)n;
        if (fa->object && fa->object->kind == IRON_NODE_IDENT &&
            ((const Iron_Ident *)fa->object)->resolved_sym == u->sym && plain_field(fa->resolved_type))
            arrput(u->ok, fa->object);
    }
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym == u->sym) {
            bool ok = !u->after && u->nested == 0;
            if (ok) {
                ok = false;
                for (ptrdiff_t i = 0; i < arrlen(u->ok); i++) if (u->ok[i] == n) { ok = true; break; }
            }
            if (!ok) u->bad = true;
        } else if ((u->after || u->nested) &&
                   (sym->sym_kind == IRON_SYM_VARIABLE || sym->sym_kind == IRON_SYM_PARAM) &&
                   !(sym->decl_node && hmgeti(u->declared_after, sym->decl_node) >= 0)) {
            /* A capture or a binding the task made before the store: an
             * object, a tuple, an enum or a list holding a handle, a
             * closure or an interface value may reach the object, and so
             * may a method called on it or a function it is given. A
             * binding made from the store on gets its value from what is
             * named there, which this checks. */
            const Iron_Type *t = ((const Iron_Ident *)n)->resolved_type;
            if (!t) t = sym->type;
            if (!t || may_reach_object(t)) {
                /* Unless it is another object altogether: a local that
                 * holds new objects and keeps all it reaches to itself and
                 * to this task (#1324). The starter's uses of it are for
                 * that capture's own window. */
                bool captured = false;
                for (int i = 0; u->task && i < u->task->capture_count; i++)
                    captured |= u->task->captures[i].sym == sym;
                if (u->nested || !private_root(u->c, sym, captured ? (const Iron_Node *)u->task : NULL))
                    u->bad = true;
            }
        }
    }
    return !u->bad;
}

static void task_uses_post(Iron_Visitor *v, Iron_Node *n) {
    TaskUses *u = v->ctx;
    if (is_nesting(n)) u->nested--;
}

/* Does the task publish what `cap` holds? Fills `out` when it does. */
static bool publication(Ctx *c, const Iron_SpawnStmt *task, const Iron_CaptureEntry *cap,
                        Publication *out) {
    if (!task->body || task->body->kind != IRON_NODE_BLOCK || !cap->sym) return false;
    const Iron_Block *body = (const Iron_Block *)task->body;
    for (int k = 0; k < body->stmt_count; k++) {
        const Iron_Node *st = body->stmts[k];
        if (!st || st->kind != IRON_NODE_METHOD_CALL) continue;
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)st;
        Publication p = { 0 };
        if (!mc->method || mc->arg_count != 1) continue;
        if (strcmp(mc->method, "set") == 0) {
            p.flag = flag_decl(mc->object, &p.initial, &p.is_bool);
            if (!p.flag || !literal_of(mc->args[0], &p.stored) || p.stored == p.initial) continue;
        } else if (strcmp(mc->method, "send") == 0) {
            p.flag = channel_decl(mc->object);
            if (!p.flag) continue;
            p.is_channel = true;
        } else {
            continue;
        }
        /* The flag: `get()` anywhere, this one store and nothing else; the
         * channel: `recv()` anywhere, this one send and nothing else. */
        FlagUses fu = { .flag = p.flag, .store = st, .load = p.is_channel ? "recv" : "get" };
        Iron_Visitor fv = { &fu, flag_uses_visit, NULL };
        iron_ast_walk((Iron_Node *)c->fn->decl, &fv);
        arrfree(fu.ok);
        if (fu.bad) continue;
        /* One task per flag. */
        SpawnPath sp = { .spawn = (const Iron_Node *)task, .flag = p.flag };
        Iron_Visitor pv = { &sp, spawn_path_visit, spawn_path_post };
        iron_ast_walk((Iron_Node *)c->fn->decl, &pv);
        arrfree(sp.path);
        if (!sp.once) continue;
        /* The task: plain field accesses before the store, none after. */
        TaskUses tu = { .c = c, .task = task, .sym = cap->sym };
        Iron_Visitor tv = { &tu, task_uses_visit, task_uses_post };
        for (int i = 0; i < body->stmt_count && !tu.bad; i++) {
            if (i == k) tu.after = true;
            if (body->stmts[i]) iron_ast_walk(body->stmts[i], &tv);
        }
        arrfree(tu.ok);
        hmfree(tu.declared_after);
        if (tu.bad) continue;
        *out = p;
        return true;
    }
    return false;
}

/* Does leaving `while cond` by its condition mean the flag holds `stored`? */
static bool waits_for(const Publication *p, const Iron_Node *cond) {
    if (!cond) return false;
    if (is_flag_call(cond, p->flag, "get"))     /* `while flag.get()` ends at false */
        return p->is_bool && p->stored == 0;
    if (cond->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)cond)->op == IRON_TOK_NOT)
        return p->is_bool && p->stored == 1 &&
               is_flag_call(((const Iron_UnaryExpr *)cond)->operand, p->flag, "get");
    if (cond->kind != IRON_NODE_BINARY) return false;
    const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)cond;
    const Iron_Node *lit = NULL;
    if (is_flag_call(b->left, p->flag, "get")) lit = b->right;
    else if (is_flag_call(b->right, p->flag, "get")) lit = b->left;
    long long x;
    if (!lit || !literal_of(lit, &x)) return false;
    if (b->op == IRON_TOK_NOT_EQUALS) return x == p->stored;
    if (b->op == IRON_TOK_EQUALS) return x == p->initial;
    return false;
}

/* Does `cond` being true mean the flag holds `stored`? */
static bool sees_store(const Publication *p, const Iron_Node *cond) {
    if (!cond || p->is_channel) return false;
    if (is_flag_call(cond, p->flag, "get"))     /* `if flag.get()` */
        return p->is_bool && p->stored == 1;
    if (cond->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)cond)->op == IRON_TOK_NOT)
        return waits_for(p, ((const Iron_UnaryExpr *)cond)->operand);
    if (cond->kind != IRON_NODE_BINARY) return false;
    const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)cond;
    const Iron_Node *lit = NULL;
    if (is_flag_call(b->left, p->flag, "get")) lit = b->right;
    else if (is_flag_call(b->right, p->flag, "get")) lit = b->left;
    long long x;
    if (!lit || !literal_of(lit, &x)) return false;
    if (b->op == IRON_TOK_EQUALS) return x == p->stored;
    if (b->op == IRON_TOK_NOT_EQUALS) return x == p->initial;
    return false;
}

/* A block left on any path after its `if` saw the store: the then-block
 * of `if flag.get() == v`, or the `else` of `if flag.get() != v`. What
 * follows the block on that path happens after the load (#1264), which is
 * how `while true { if flag.get() == v { break } }` waits. */
static bool block_after_store(const Window *w, const Iron_Node *block) {
    ptrdiff_t at = hmgeti(w->c->if_of, block);
    if (at < 0) return false;
    const Iron_IfStmt *ifs = (const Iron_IfStmt *)w->c->if_of[at].value;
    if (ifs->body == block) return sees_store(w->pub, ifs->condition);
    if (ifs->else_body == block && ifs->elif_count == 0) return waits_for(w->pub, ifs->condition);
    return false;
}

static bool if_map_visit(Iron_Visitor *v, Iron_Node *n) {
    Ctx *c = v->ctx;
    if (n->kind == IRON_NODE_IF) {
        const Iron_IfStmt *ifs = (const Iron_IfStmt *)n;
        if (ifs->body) hmput(c->if_of, ifs->body, n);
        if (ifs->else_body) hmput(c->if_of, ifs->else_body, n);
    }
    return true;
}

static void window_loop_exit(Iron_Flow *f, void *state, Iron_Node *loop) {
    Window *w = iron_flow_ctx(f);
    WindowState *s = state;
    if (w->pub && s->active && !s->lost && !w->unended && loop->kind == IRON_NODE_WHILE &&
        waits_for(w->pub, ((const Iron_WhileStmt *)loop)->condition))
        s->active = false;
}

/* ── New object, or the same one (#1263) ──────────────────────────────────── */

/* A value that is a new object, and holds no handle to an old one: a
 * literal, `null`, `shared T(...)`, a construction or a list of such
 * values, a factory call, or anything whose type holds no handle. */
/* A value that holds nothing another thread could use to reach an object:
 * numbers, text, and objects, tuples, lists and enums of those. No handle,
 * pointer, view, closure, interface value or generic value, and no lock,
 * channel or other shared primitive, at any depth. */
static bool type_inert_in(const Iron_Type *t, const void ***seen, int depth) {
    if (!t) return false;
    if (depth > 32) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_PTR: case IRON_TYPE_VIEW: case IRON_TYPE_FUNC:
        case IRON_TYPE_INTERFACE: case IRON_TYPE_GENERIC_PARAM:
        case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC:
            return false;
        case IRON_TYPE_NULLABLE: return type_inert_in(t->nullable.inner, seen, depth + 1);
        case IRON_TYPE_ARRAY:    return type_inert_in(t->array.elem, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (!type_inert_in(t->tuple.elem_types[i], seen, depth + 1)) return false;
            return true;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return true;
            if (enum_met(t, seen)) return true;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (!type_inert_in(t->enu.variant_payload_types[v][k], seen, depth + 1))
                        return false;
            }
            return true;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || iron_sync_type(t)) return false;
            if (t->object.elem && !type_inert_in(t->object.elem, seen, depth + 1)) return false;
            if (t->object.elem2 && !type_inert_in(t->object.elem2, seen, depth + 1)) return false;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return true;
            arrput(*seen, (const void *)od);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && !type_inert_in(f->resolved_type, seen, depth + 1)) return false;
            }
            return true;
        }
        default:
            return ((int)t->kind >= (int)IRON_TYPE_INT && (int)t->kind <= (int)IRON_TYPE_STRING) ||
                   t->kind == IRON_TYPE_SIMD || t->kind == IRON_TYPE_VOID || t->kind == IRON_TYPE_NULL;
    }
}

static bool type_inert(const Iron_Type *t);
static bool type_brings(const Iron_Type *t, const char *name);

/* Nothing a value of the type holds matters for the question asked: no
 * handle at all, or, when it is about the objects of one type (own_root),
 * none that could be such an object. */
static bool inert(const Ctx *c, const Iron_Type *t) {
    return type_inert(t) || (c->own_name && t && !type_brings(t, c->own_name));
}

static bool type_inert(const Iron_Type *t) {
    const void **seen = NULL;
    bool ok = type_inert_in(t, &seen, 0);
    arrfree(seen);
    return ok;
}

/* The one mention of a local in the function, and whether it runs as often
 * as the declaration: no loop and no closure begins between the two. */
typedef struct {
    const Iron_Node *decl;
    const Iron_Node **nest;       /* stb_ds: loops and closures around the node */
    const Iron_Node *decl_nest, *use_nest, *use;
    int uses;
    bool declared;
} OneUse;

static bool one_use_visit(Iron_Visitor *v, Iron_Node *n) {
    OneUse *u = v->ctx;
    const Iron_Node *top = arrlen(u->nest) ? arrlast(u->nest) : NULL;
    if (n == u->decl) { u->declared = true; u->decl_nest = top; }
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == u->decl) {
        u->uses++;
        u->use = n;
        u->use_nest = top;
    }
    if (n->kind == IRON_NODE_WHILE || n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_LAMBDA ||
        n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_DEFER)
        arrput(u->nest, (const Iron_Node *)n);
    return true;
}

static void one_use_post(Iron_Visitor *v, Iron_Node *n) {
    OneUse *u = v->ctx;
    if (arrlen(u->nest) && arrlast(u->nest) == n) (void)arrpop(u->nest);
}

typedef struct {
    const Iron_Node *decl, *task;
    const Iron_Node **nest;       /* stb_ds: loops and closures around the node */
    ptrdiff_t decl_depth;
    bool decl_seen, task_seen, once;
} OncePer;

static bool once_per_visit(Iron_Visitor *v, Iron_Node *n) {
    OncePer *t = v->ctx;
    if (n == t->decl) { t->decl_seen = true; t->decl_depth = arrlen(t->nest); }
    if (n == t->task && t->decl_seen && !t->task_seen) {
        t->task_seen = true;
        /* What lies between the declaration and the spawn: tasks only,
         * and no loop inside the innermost of them. */
        t->once = t->decl_depth <= arrlen(t->nest);
        for (ptrdiff_t i = t->decl_depth; t->once && i < arrlen(t->nest); i++) {
            const Iron_Node *x = t->nest[i];
            if (x->kind == IRON_NODE_SPAWN) continue;
            bool loop = x->kind == IRON_NODE_WHILE ||
                        (x->kind == IRON_NODE_FOR && !((const Iron_ForStmt *)x)->is_parallel);
            bool spawn_after = false;
            for (ptrdiff_t k = i + 1; k < arrlen(t->nest); k++)
                spawn_after |= t->nest[k]->kind == IRON_NODE_SPAWN;
            if (!loop || !spawn_after) t->once = false;
        }
    }
    if (n->kind == IRON_NODE_WHILE || n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_LAMBDA ||
        n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_DEFER)
        arrput(t->nest, (const Iron_Node *)n);
    return true;
}

static void once_per_post(Iron_Visitor *v, Iron_Node *n) {
    OncePer *t = v->ctx;
    if (arrlen(t->nest) && arrlast(t->nest) == n) (void)arrpop(t->nest);
}

/* Is the task of `task` started at most once, in the body that starts it,
 * for each time `decl` is declared? Then the tasks of that spawn that are
 * running at one time, in one run of that body, hold different objects
 * through it. A loop around an enclosing task starts that task again,
 * which is for the check of that task; a closure or a parallel `for` in
 * between runs at times nothing here follows. */
static bool once_per(Ctx *c, const Iron_Node *decl, const Iron_Node *task) {
    OncePer t = { .decl = decl, .task = task };
    Iron_Visitor v = { &t, once_per_visit, once_per_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(t.nest);
    return t.task_seen && t.once;
}

/* `x`, a local `val` of the function that is mentioned nowhere else: the
 * value it was declared with moves to where it is named. */
static const Iron_Node *moved_local(Ctx *c, const Iron_Node *x) {
    if (!c || !c->fn || !x || x->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Node *d = iron_flow_ident_binding(x).decl;
    if (!d || d->kind != IRON_NODE_VAL_DECL) return NULL;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
    if (vd->is_global || vd->binding_count || !vd->init) return NULL;
    OneUse u = { .decl = d };
    Iron_Visitor v = { &u, one_use_visit, one_use_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(u.nest);
    return u.declared && u.uses == 1 && u.use == x && u.decl_nest == u.use_nest ? vd->init : NULL;
}

/* `ch.recv()` on a channel that only ever carries new objects (#1408):
 * `ch` is a local `val` made here (channel_decl), used in this function,
 * its closures and tasks included, only as the receiver of `send` and
 * `recv`, and every value sent on it is made in the send and new at every
 * depth. Nothing names such a value but the channel, so whoever takes it
 * holds the only handle to a new object. */
typedef struct {
    Ctx *c;
    const Iron_Node *decl;
    const Iron_Node *receiver;
    int depth;
    bool bad;
} NewOnly;

static bool new_only_visit(Iron_Visitor *v, Iron_Node *n) {
    NewOnly *k = v->ctx;
    if (k->bad) return false;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Node *o = mc->object;
        if (o && o->kind == IRON_NODE_IDENT && ((const Iron_Ident *)o)->resolved_sym &&
            ((const Iron_Ident *)o)->resolved_sym->decl_node == k->decl && mc->method) {
            bool send = iron_channel_sends(mc->method) && mc->arg_count == 1 && mc->args[0];
            bool recv = iron_channel_receives(mc->method) &&
                        mc->arg_count == (strcmp(mc->method, "recv_timeout") == 0 ? 1 : 0);
            if (send && (mc->args[0]->kind == IRON_NODE_IDENT ||
                         !fresh_in(k->c, mc->args[0], k->depth + 1, true)))
                k->bad = true;
            if (send || recv || (strcmp(mc->method, "close") == 0 && mc->arg_count == 0))
                k->receiver = o;
        }
    }
    if (n->kind == IRON_NODE_IDENT && n != k->receiver && ((const Iron_Ident *)n)->resolved_sym &&
        ((const Iron_Ident *)n)->resolved_sym->decl_node == k->decl)
        k->bad = true;
    return !k->bad;
}

static bool recv_of_new(Ctx *c, const Iron_Node *n, int depth) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (!mc->method || strcmp(mc->method, "recv") != 0 || mc->arg_count != 0 || !mc->object ||
        !c->fn || !c->fn->decl)
        return false;
    const Iron_Node *d = channel_decl(mc->object);
    if (!d) return false;
    NewOnly k = { .c = c, .decl = d, .depth = depth };
    Iron_Visitor v = { &k, new_only_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    return !k.bad;
}

/* The globals it reads hold no handle: none leads to an object (a table of
 * numbers, a text). */
static bool reads_plain_globals(const Iron_BorrowSummary *s) {
    bool plain = !s->reads_globals;
    for (int i = 0; plain && i < s->read_global_count; i++) {
        /* (One of a library may have no declaration here.) */
        const Iron_Node *d = s->read_globals[i].decl;
        const Iron_Type *t = d ? global_type(d, s->read_globals[i].name) : NULL;
        plain = t && type_inert(t);
    }
    return plain;
}

/* `T.f(...)` with `f` a `static func` of the type `T` named there, or
 * `f(...)` with `f` a function of the program: is everything the result
 * reaches made by the call (#2214)? Yes when the callee has an Iron body
 * with a complete summary, writes no global and reads none that holds a
 * handle, leaves no task
 * running, and is given only inert values: it has nothing to reach an
 * older object through, and nowhere to keep one it makes. */
static bool call_makes_new(Ctx *c, const Iron_Node *n) {
    Iron_Node *const *args;
    int argc;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Symbol *type = mc->object && mc->object->kind == IRON_NODE_IDENT
                                      ? ((const Iron_Ident *)mc->object)->resolved_sym : NULL;
        if (!type || type->sym_kind != IRON_SYM_TYPE) return false;
        args = mc->args;
        argc = mc->arg_count;
    } else if (n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        const Iron_Symbol *f = !ce->desugared && !ce->is_primitive_cast && ce->callee &&
                               ce->callee->kind == IRON_NODE_IDENT
                                   ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
        if (!f || f->sym_kind != IRON_SYM_FUNCTION) return false;
        args = ce->args;
        argc = ce->arg_count;
    } else {
        return false;
    }
    const Iron_Node *d = iron_borrow_call_target(c->summaries, n);
    if (!d || iron_borrow_decl_is_foreign(d)) return false;
    if (n->kind == IRON_NODE_METHOD_CALL
            ? d->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)d)->is_static
            : d->kind != IRON_NODE_FUNC_DECL)
        return false;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, d);
    if (!s || s->incomplete || s->detaches || !reads_plain_globals(s) || s->writes_globals ||
        s->written_global_count || s->changed_global_count || s->touches_guarded)
        return false;
    for (int i = 0; i < argc; i++)
        if (!args[i] || !inert(c, ((const Iron_ExprNode *)args[i])->resolved_type)) return false;
    return true;
}

/* An `init` that leaves in a global lock an object the new value leads to. */
static bool init_shares(const Iron_BorrowSummary *s) {
    int self = iron_borrow_summary_self_slot(s);
    return s->touches_guarded && self >= 0 && self < s->param_count && s->params[self].locked;
}

/* With `deep`, the value also brings nothing that could carry a handle
 * out later: what is not new is inert (type_inert), not merely free of
 * handles (a channel is neither). */
static bool fresh_in(Ctx *c, const Iron_Node *n, int depth, bool deep) {
    /* (`val t = spawn(..)`: a statement, with no type of its own.) */
    if (!n || n->kind == IRON_NODE_SPAWN || depth > 32) return false;
    const Iron_BorrowSummaries *summaries = c->summaries;
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    Iron_ThreadPart part;
    if (n->kind == IRON_NODE_NULL_LIT || n->kind == IRON_NODE_INT_LIT ||
        n->kind == IRON_NODE_FLOAT_LIT || n->kind == IRON_NODE_STRING_LIT ||
        n->kind == IRON_NODE_BOOL_LIT)
        return true;
    if (deep ? inert(c, t) : (t && !iron_thread_unsafe_type(t, false, false, &part))) return true;
    switch ((int)n->kind) {
        case IRON_NODE_RC:
            return fresh_in(c, ((const Iron_RcExpr *)n)->inner, depth + 1, deep);
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)n;
            if (ce->desugared) return false;
            for (int i = 0; i < ce->arg_count; i++)
                if (!fresh_in(c, ce->args[i], depth + 1, deep)) return false;
            /* A constructor may keep a handle it reaches some other way. */
            const Iron_Node *d = iron_borrow_call_target(summaries, n);
            const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(summaries, d) : NULL;
            return !d || (s && !s->incomplete && !s->detaches && reads_plain_globals(s) &&
                          !s->writes_globals && !s->written_global_count &&
                          !s->changed_global_count && !init_shares(s));
        }
        case IRON_NODE_ARRAY_LIT: {
            const Iron_ArrayLit *a = (const Iron_ArrayLit *)n;
            for (int i = 0; i < a->element_count; i++)
                if (!fresh_in(c, a->elements[i], depth + 1, deep)) return false;
            return true;
        }
        case IRON_NODE_CALL: {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
            const Iron_Symbol *type = !ce->desugared && !ce->is_primitive_cast && ce->callee &&
                                      ce->callee->kind == IRON_NODE_IDENT
                                          ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
            if (type && type->sym_kind == IRON_SYM_TYPE) {
                /* `T(...)`: a construction, like IRON_NODE_CONSTRUCT. */
                for (int i = 0; i < ce->arg_count; i++)
                    if (!fresh_in(c, ce->args[i], depth + 1, deep)) return false;
                const Iron_Node *d = iron_borrow_call_target(summaries, n);
                const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(summaries, d) : NULL;
                return !d || (s && !s->incomplete && !s->detaches && reads_plain_globals(s) &&
                              !s->writes_globals && !s->written_global_count &&
                              !s->changed_global_count && !init_shares(s));
            }
            if (c->own_locks && ce->desugared && (is_named_object(t, "Mutex") || is_named_object(t, "RWLock"))) {
                for (int i = 0; i < ce->arg_count; i++)
                    if (!fresh_in(c, ce->args[i], depth + 1, deep)) return false;
                return true;
            }
            if (call_makes_new(c, n)) return true;
            const Iron_Node *f = iron_borrow_call_target(summaries, n);
            const Iron_BorrowSummary *fs = f ? iron_borrow_summary_of(summaries, f) : NULL;
            /* (`c` of `G.lock().set(c)`, given back, #3866.) */
            if ((fs && fs->result_locked) || !iron_loan_rc_factory(summaries, n)) return false;
            for (int i = 0; deep && i < ce->arg_count; i++)
                if (!ce->args[i] || !inert(c, ((const Iron_ExprNode *)ce->args[i])->resolved_type))
                    return false;
            return true;
        }
        case IRON_NODE_IDENT: {
            /* A local named this once: its new object is now held here. */
            const Iron_Node *init = moved_local(c, n);
            return init && fresh_in(c, init, depth + 1, deep);
        }
        case IRON_NODE_METHOD_CALL:
            return call_makes_new(c, n) || recv_of_new(c, n, depth);
        default:
            return false;
    }
}

/* What a call sends of what it is given, and on which channel (call_sends): on
 * what it is given as `channel`, or NULL, the channel of a global. `returned`:
 * it may return it too. `slot`: the parameter, -1 when that is not said.
 * `value` NULL: an object that `callee` finds in a global (global_sends_of). */
typedef struct { const Iron_Node *value, *channel, *callee; bool returned; int slot; } CallSend;
static void call_sends(const Ctx *c, const Iron_Node *n, CallSend **out);
static void global_sends_of(const Ctx *c, const Iron_Node *n, CallSend **out);

/* Every use of one binding keeps its object to itself. */
typedef struct {
    Ctx *c;
    const Iron_Node *decl, *start;
    const Iron_Node **parents;    /* stb_ds */
    const Iron_Node **closures;   /* stb_ds: lambdas and tasks around the node */
    const Iron_Node *home;        /* the closure the binding is declared in */
    bool homed, escapes;
    bool sends;                   /* a send on a channel hands the object over */
    bool by_callees;              /* ... and so does a call that sends it (only_sent) */
    /* Everything the binding reaches stays with it too (private_root). */
    bool deep;
    /* A task or a parallel `for` inside the closure the binding is
     * declared in uses it with that closure (turn_local_private). */
    bool nested;
    /* A use in any task or parallel `for` of the function is a use by the
     * binding (binding_sole): only a lambda keeps the handle. */
    bool anywhere;
    /* ... and the lambda that declares the binding is not one around it. */
    bool in_lambda;
    /* A callee may leave a task running that holds what the binding
     * reaches: that task is one more user of the same objects, which are
     * still reached through nothing else (own_root). */
    bool tasks;
    /* The use that hands the object over, which is not asked about
     * (named_before). */
    const Iron_Node *handed;
    /* It is asked where the locks that the binding leads to go (lock_leaves):
     * `b.send(l.b)` hands one on, though a lock is no handle to an object. */
    bool locks;
    /* Whatever else it is given is made of new objects, and channels
     * (holds_only_new). */
    bool only_new;
} Confine;

static bool made_of_new(Ctx *c, const Iron_Node *e);

/* A value put into what the binding reaches, or given to a call beside
 * it: nothing through which a handle could come in or go out. */
static bool deep_value_ok(Confine *k, const Iron_Node *v) {
    if (!v) return false;
    return inert(k->c, ((const Iron_ExprNode *)v)->resolved_type) || fresh_in(k->c, v, 0, true) ||
           (k->only_new && made_of_new(k->c, v));
}

/* A call on the binding, or given it: the callee keeps nothing of what it
 * reaches. It touches no global and leaves no task, its result is inert,
 * and so is everything else it is given. */
static bool deep_call_ok(Confine *k, const Iron_Node *call, const Iron_Node *child) {
    const Iron_Node *d = iron_borrow_call_target(k->c->summaries, call);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(k->c->summaries, d) : NULL;
    if (!iron_loan_rc_table_call(call, child) &&
        (!s || s->incomplete || (s->detaches && !k->tasks) || s->reads_globals || s->writes_globals ||
         s->written_global_count || s->changed_global_count || s->read_global_count ||
         s->touches_guarded || s->handle_lock || (s->runs_unknown && k->tasks)))
        return false;
    if (!inert(k->c, ((const Iron_ExprNode *)call)->resolved_type)) return false;
    Iron_Node **args = NULL;
    int argc = 0;
    if (call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        if (mc->object != child && !deep_value_ok(k, mc->object)) return false;
        args = mc->args;
        argc = mc->arg_count;
    } else {
        args = ((const Iron_CallExpr *)call)->args;
        argc = ((const Iron_CallExpr *)call)->arg_count;
    }
    for (int i = 0; i < argc; i++)
        if (args[i] != child && !deep_value_ok(k, args[i])) return false;
    return true;
}

/* `grow(h)`: the callee may link what `h` reaches to more of the same or
 * to objects it makes, and has nowhere else to put it (deep_call_ok). */
static bool deep_argument_ok(Confine *k, const Iron_Node *call, const Iron_Node *child) {
    if (call->kind != IRON_NODE_CALL) return false;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
    CallArgs ca = call_args(k->c->summaries, call);
    for (int i = 0; ca.decl && i < ce->arg_count && i < ca.count; i++) {
        if (ce->args[i] != child) continue;
        const Iron_Param *p = (const Iron_Param *)ca.params[i];
        return p && !p->is_var && deep_call_ok(k, call, child);
    }
    return false;
}

/* A built-in method on a list, a map or a set the object holds
 * (`h.kids.push(shared Kid())`, `h.kids.len()`): it hands nothing out and
 * puts nothing in that another name leads to. */
static bool deep_table_call_ok(Confine *k, const Iron_Node *call, const Iron_Node *child) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Type *t = ((const Iron_ExprNode *)child)->resolved_type;
    if (!t || is_handle(t) || iron_builtin_receiver_use(t, mc->method) == IRON_RECEIVER_UNKNOWN) return false;
    const Iron_Type *r = ((const Iron_ExprNode *)call)->resolved_type;
    if (r && !type_inert(r)) return false;
    for (int i = 0; i < mc->arg_count; i++)
        if (!deep_value_ok(k, mc->args[i])) return false;
    return true;
}

static bool is_closure_node(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}

static bool holds_no_handle(const Iron_Node *n) {
    const Iron_Type *t = n ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
    Iron_ThreadPart part;
    return t && !iron_thread_unsafe_type(t, false, false, &part);
}

/* Is there a lock around an object in the value, or may one be hidden in it? */
static bool holds_a_lock(Ctx *c, const Iron_Node *n) {
    const Iron_Type *t = n ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
    if (!t || type_hides(t, 0)) return true;
    CallAccess *held = NULL;
    held_accesses(c, n, t, NULL, &held);
    bool locks = arrlen(held) > 0;
    arrfree(held);
    return locks;
}

/* `snd(ch, x)`: the callee sends the object to another thread, and does
 * nothing else that would leave it with someone. */
static bool globals_stay_plain(const Iron_BorrowSummary *s);
static bool channel_stays_here(Ctx *c, const Iron_Node *v);
static bool only_sent(Ctx *c, const Iron_Node *call, const Iron_Node *x) {
    const Iron_Node *d = iron_borrow_call_target(c->summaries, call);
    const Iron_BorrowSummary *s = d && !iron_borrow_decl_is_foreign(d) ? iron_borrow_summary_of(c->summaries, d) : NULL;
    if (!s || s->incomplete || s->declared || s->runs_any || s->detaches || s->task_fact_count || !globals_stay_plain(s)) return false;
    CallSend *sends = NULL;
    call_sends(c, call, &sends);
    bool over = false, bad = false;
    for (ptrdiff_t i = 0; i < arrlen(sends); i++) {
        if (sends[i].value != x) continue;
        const Iron_BorrowParamSummary *p = sends[i].slot < 0 ? NULL : iron_borrow_summary_param(s, sends[i].slot);
        bad |= !p || sends[i].returned || p->hands || p->locked || p->twins || channel_stays_here(c, sends[i].channel);
        over = true;
    }
    arrfree(sends);
    return over && !bad;
}

/* The identifier at the top of the parent stack names the binding: does
 * this use keep the object where it is? */
static bool use_confined(Confine *k) {
    ptrdiff_t i = arrlen(k->parents) - 1;
    const Iron_Node *child = k->parents[i];
    const Iron_Node *parent = i > 0 ? k->parents[i - 1] : NULL;
    bool place = false;
    /* `h.f`, `h[i].f`: what is read out must hold no handle, unless it is
     * written or reached further. */
    while (parent && ((parent->kind == IRON_NODE_FIELD_ACCESS &&
                       ((const Iron_FieldAccess *)parent)->object == child) ||
                      (parent->kind == IRON_NODE_INDEX &&
                       ((const Iron_IndexExpr *)parent)->object == child))) {
        place = true;
        child = parent;
        i--;
        parent = i > 0 ? k->parents[i - 1] : NULL;
    }
    if (parent && i > 1 && lent_place(parent) == child && parent != child &&
        (k->parents[i - 2]->kind == IRON_NODE_CALL || k->parents[i - 2]->kind == IRON_NODE_METHOD_CALL)) {
        child = parent;
        parent = k->parents[i - 2];
    }
    if (parent && parent->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)parent;
        /* `h = x` gives the binding another object */
        if (a->target == child) return (place || k->only_new) && (!k->deep || deep_value_ok(k, a->value));
    }
    if (parent && parent->kind == IRON_NODE_BINARY) {
        const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)parent;
        const Iron_Node *other = b->left == child ? b->right : b->left;
        if (other && other->kind == IRON_NODE_NULL_LIT) return true;
    }
    if (k->locks && parent) {
        CallSend *sends = NULL;
        call_sends(k->c, parent, &sends);
        bool sent = false;
        for (ptrdiff_t s = 0; !sent && s < arrlen(sends); s++) sent = sends[s].value == child;
        arrfree(sends);
        if (sent) return false;
    }
    if (parent && (parent->kind == IRON_NODE_CALL || parent->kind == IRON_NODE_METHOD_CALL)) {
        /* The handle sent by the send under examination is handed over. */
        if (parent == k->start && !place) return true;
        if (k->sends && !place && parent->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)parent;
            const Iron_Type *rt = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
            if (is_named_object(rt, "Channel") && mc->method && iron_channel_sends(mc->method) &&
                mc->arg_count >= 1 && mc->args[0] == child)
                /* A channel no other thread uses hands the object to nobody:
                 * the same code takes it back under another name (#2553). */
                return !channel_stays_local(k->c, mc->object);
        }
        if (k->by_callees && !place && only_sent(k->c, parent, child)) return true;
        /* A built-in method of a map or a set keeps nothing of the handle it
         * is called through. (`take` may hand the handle itself on.) */
        if (parent->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)parent)->object == child &&
            !iron_borrow_call_target(k->c->summaries, parent)) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)parent;
            const Iron_Type *t = ((const Iron_ExprNode *)child)->resolved_type;
            if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
            if ((is_named_object(t, "Map") || is_named_object(t, "Set")) && mc->method && strcmp(mc->method, "take")) {
                bool ok = k->deep ? inert(k->c, mc->resolved_type) : holds_no_handle(parent);
                for (int a = 0; ok && a < mc->arg_count; a++)
                    ok = k->deep ? deep_value_ok(k, mc->args[a]) : holds_no_handle(mc->args[a]);
                return ok;
            }
        }
        /* (A method that leaves a task: iron_loan_rc_local_call asks for
         * none, and for a method it asks for nothing else.) */
        if (k->tasks && parent->kind == IRON_NODE_METHOD_CALL &&
            ((const Iron_MethodCallExpr *)parent)->object == child) {
            const Iron_Node *d = iron_borrow_call_target(k->c->summaries, parent);
            /* The signature of an interface (a FUNC_DECL) states what every
             * type that implements it does (borrow_infer.c). */
            bool on_value = d && (d->kind == IRON_NODE_FUNC_DECL ||
                                  (d->kind == IRON_NODE_METHOD_DECL && !((const Iron_MethodDecl *)d)->is_init &&
                                   !((const Iron_MethodDecl *)d)->is_static));
            return on_value && deep_call_ok(k, parent, child);
        }
        if (!place && iron_loan_rc_local_call(k->c->summaries, parent, child))
            return !k->deep || deep_call_ok(k, parent, child);
        if (k->deep && !place && deep_argument_ok(k, parent, child)) return true;
        if (place && parent->kind == IRON_NODE_METHOD_CALL &&
            ((const Iron_MethodCallExpr *)parent)->object == child &&
            iron_loan_rc_local_call(k->c->summaries, parent, child))
            return !k->deep || deep_call_ok(k, parent, child);
    }
    if (k->deep && place && parent && parent->kind == IRON_NODE_METHOD_CALL &&
        ((const Iron_MethodCallExpr *)parent)->object == child && deep_table_call_ok(k, parent, child))
        return true;
    if (k->deep) return place && inert(k->c, ((const Iron_ExprNode *)child)->resolved_type);
    if (k->locks && place && !(parent && parent->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)parent)->object == child) &&
        holds_a_lock(k->c, child))
        return false;
    return place && holds_no_handle(child);
}

static bool confine_visit(Iron_Visitor *v, Iron_Node *n) {
    Confine *k = v->ctx;
    if (k->escapes) return false;
    if (n == k->decl) {
        k->home = arrlen(k->closures) ? arrlast(k->closures) : NULL;
        k->homed = true;
    }
    arrput(k->parents, (const Iron_Node *)n);
    if (n->kind == IRON_NODE_IDENT && n != k->handed && iron_flow_ident_binding(n).decl == k->decl) {
        const Iron_Node *inner = arrlen(k->closures) ? arrlast(k->closures) : NULL;
        /* A closure other than the task keeps the handle in its
         * environment, to be run at any time. A task the task starts, at
         * any depth, uses it with the task. */
        bool inside = inner == k->home;
        for (ptrdiff_t c = arrlen(k->closures) - 1; !inside && k->start && c >= 0; c--) {
            if (k->closures[c] == k->start) inside = true;
            else if (k->closures[c]->kind != IRON_NODE_SPAWN) break;
        }
        for (ptrdiff_t c = arrlen(k->closures) - 1; !inside && k->nested && k->home && c >= 0; c--) {
            if (k->closures[c] == k->home) inside = true;
            else if (k->closures[c]->kind == IRON_NODE_LAMBDA) break;
        }
        if (k->anywhere) {
            inside = true;
            for (ptrdiff_t c = arrlen(k->closures) - 1; inside && c >= 0 && !(k->in_lambda && k->closures[c] == k->home); c--)
                if (k->closures[c]->kind == IRON_NODE_LAMBDA) inside = false;
        }
        if (!inside || !use_confined(k)) k->escapes = true;
    }
    if (is_closure_node(n)) arrput(k->closures, (const Iron_Node *)n);
    return !k->escapes;
}

static void confine_post(Iron_Visitor *v, Iron_Node *n) {
    Confine *k = v->ctx;
    if (arrlen(k->parents) && arrlast(k->parents) == n) (void)arrpop(k->parents);
    if (is_closure_node(n) && arrlen(k->closures) && arrlast(k->closures) == n)
        (void)arrpop(k->closures);
}

/* Does a new binding of `sym` on a later turn hold an object no earlier
 * turn's task can reach? Only for a local `val` or `var` declared with a
 * fresh value, every use of which keeps the object to itself: a copy of
 * an outer handle, a field, an element, a parameter, a loop variable or a
 * pattern binding is the same object again, or may be. `start` is the
 * spawn (or the send) the window follows. */
static const Iron_Type *node_type(const Iron_Node *n);
static bool channel_stays_here(Ctx *c, const Iron_Node *v);
static bool binding_renews(Ctx *c, const Iron_Symbol *sym, const Iron_Node *start) {
    return binding_confined(c, sym, start, false);
}

/* The same, and with `sends` a send of the handle on a channel counts as
 * keeping the object to itself: it is handed over, and check_send reports
 * a use after it. Not for a capture of a task: the handle may come back to
 * the thread that sent it. */
static bool binding_confined(Ctx *c, const Iron_Symbol *sym, const Iron_Node *start, bool sends) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    const Iron_Node *init = NULL;
    if (!d) return false;
    if (d->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count) return false;
        init = vd->init;
    } else if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        if (vd->is_global) return false;
        init = vd->init;
    } else {
        return false;
    }
    if (!init || !fresh_value(c, init)) return false;
    Confine k = { .c = c, .decl = d, .start = start, .sends = sends };
    Iron_Visitor v = { &k, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(k.parents);
    arrfree(k.closures);
    return k.homed && !k.escapes;
}

/* `val c = a.recv()`: whoever sent the object is held to the send rule, so it
 * is here alone, and each turn receives one that nobody uses. As binding_renews,
 * for that. Not from a channel that stays in the function: what is sent there
 * is not handed over, and may be sent twice. */
static bool binding_received(Ctx *c, const Iron_Symbol *sym, const Iron_Node *start) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    const Iron_ValDecl *vd = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    const Iron_MethodCallExpr *mc = vd && !vd->is_global && !vd->binding_count && vd->init &&
                                    vd->init->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)vd->init : NULL;
    if (!mc || !mc->object || !mc->method || !iron_channel_receives(mc->method) || !is_named_object(node_type(mc->object), "Channel") ||
        channel_stays_local(c, mc->object) || channel_stays_here(c, mc->object))
        return false;
    Confine k = { .c = c, .decl = d, .start = start, .sends = true, .by_callees = true };
    Iron_Visitor v = { &k, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(k.parents);
    arrfree(k.closures);
    return k.homed && !k.escapes;
}

/* The binding holds a new object and no other binding, field, element,
 * closure or callee ever holds it: every use, in whatever task or
 * parallel `for` of the function, reaches into the object or gives it to
 * a call that does not keep it. An object reached through another binding
 * is then another object (#2215). */
static bool binding_sole(Ctx *c, const Iron_Symbol *sym) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    const Iron_Node *init = NULL;
    if (!d) return false;
    if (d->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count) return false;
        init = vd->init;
    } else if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        if (vd->is_global) return false;
        init = vd->init;
    } else {
        return false;
    }
    if (!init || !fresh_value(c, init)) return false;
    Confine k = { .c = c, .decl = d, .anywhere = true };
    Iron_Visitor v = { &k, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(k.parents);
    arrfree(k.closures);
    return k.homed && !k.escapes;
}

/* ── Does an object stay out of the reach of every global? (#3856) ───────── */

/* A name of the object: a local, a parameter of a callee, or the `self` of
 * a method (its declaration), in the body it is used in. */
typedef struct {
    const Iron_Node *decl;
    const Iron_Node *body;
    bool             own;     /* in the function the question is about */
} StayName;

typedef struct { const Iron_Node *key; int value; } StayNodes;

typedef struct {
    Ctx              *c;
    StayName         *names;      /* stb_ds: those read and those to read */
    StayName          at;
    const Iron_Node **parents;    /* stb_ds */
    int               closures;   /* lambdas, tasks and `defer`s around the node */
    const Iron_Node  *spawn;      /* the task asked about, or NULL */
    StayNodes        *beside;     /* what runs while it may */
    const Iron_Node **loops;      /* stb_ds: the loops around the node */
    bool              fresh_turn; /* no turn starts the task again with the same object */
    StayNodes       **makers;     /* the functions read by made_new for this question */
    bool              leaves;
} Stay;

static bool made_new(Stay *k, const Iron_Node *n);

static void stay_name(Stay *k, const Iron_Node *decl, const Iron_Node *body, bool own) {
    for (ptrdiff_t i = 0; i < arrlen(k->names); i++)
        if (k->names[i].decl == decl && k->names[i].body == body) return;
    arrput(k->names, ((StayName){ decl, body, own }));
}

/* A library function that was given the handle and says that it hands it to
 * nobody: may one of the globals it uses have it? */
static bool library_keeps(const Iron_BorrowSummary *s, const char *name) {
    const Iron_Program *program = iron_borrow_structural_program();
    if (s->reads_globals || s->writes_globals || s->touches_guarded || iron_borrow_stub_held_unsaid(program))
        return true;
    for (int pass = 0; pass < 3; pass++)
        for (int i = 0; i < summary_global_count(s, pass); i++) {
            const Iron_BorrowGlobal *g = &summary_globals(s, pass)[i];
            if (g->decl && type_brings(global_type(g->decl, g->name), name)) return true;
            const Iron_Type *t = NULL;
            for (int at = 0; !g->decl && (at = iron_borrow_stub_held(program, g->name, at, &t)) >= 0;)
                if (!t || type_brings(t, name)) return true;
        }
    return false;
}

/* Is the program whole, with nothing in it from a library's stub? */
static bool no_library_shown(const Iron_Program *program) {
    if (!iron_borrow_whole_program(program)) return false;
    for (int i = 0; i < program->decl_count; i++)
        if (program->decls[i] && program->decls[i]->span.filename &&
            iron_borrow_is_library_stub(program->decls[i]->span.filename))
            return false;
    return true;
}

/* Is every object that implements the interface a declaration of the program?
 * A library may have one that its stub does not show. */
static bool every_implementor_shown(const Iron_Program *program, const Iron_InterfaceDecl *d) {
    return iron_stdlib_origin_classify(d->span.filename) == 0 && no_library_shown(program);
}

/* The functions the call may run (stb_ds), each with a body: false when one is
 * not in view. A call on an interface value runs the method of any
 * implementor, whether or not the interface has a body for it. */
static bool call_bodies(Stay *k, const Iron_Node *call, const Iron_Node ***out) {
    Ctx *c = k->c;
    const Iron_Node *d = iron_borrow_call_target(c->summaries, call);
    const Iron_MethodCallExpr *mc = call->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)call : NULL;
    const Iron_Node *recv = mc ? iron_call_receiver(call, d) : NULL;
    const Iron_Type *t = recv ? iron_receiver_type(((const Iron_ExprNode *)recv)->resolved_type) : NULL;
    if (recv && (!t || t->kind != IRON_TYPE_OBJECT)) {
        if (!t || t->kind != IRON_TYPE_INTERFACE || !t->interface.decl || !t->interface.decl->name || !mc->method ||
            recv != mc->object || !every_implementor_shown(c->program, t->interface.decl))
            return false;
        if (!c->methods) c->methods = iron_method_index_new(c->program->decls, c->program->decl_count);
        int count = 0;
        Iron_ObjectDecl **impls = iron_method_index_implementors(c->methods, t->interface.decl->name, &count);
        for (int i = 0; i < count; i++) {
            int n = 0;
            const char *name = !impls[i] ? NULL : impls[i]->is_patch && impls[i]->extends_name ? NULL : impls[i]->name;
            Iron_MethodDecl **mds = name ? iron_method_index_methods(c->methods, name, mc->method, &n) : NULL;
            if (n < 1) return false;
            for (int m = 0; m < n; m++) arrput(*out, (const Iron_Node *)mds[m]);
        }
    } else if (d) {
        arrput(*out, d);
    }
    for (ptrdiff_t i = 0; i < arrlen(*out); i++) {
        const Iron_Node *f = (*out)[i];
        const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, f);
        const Iron_Node *body = f->kind == IRON_NODE_FUNC_DECL     ? ((const Iron_FuncDecl *)f)->body
                                : f->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)f)->body : NULL;
        if (!body || !s || s->declared || iron_borrow_decl_is_foreign(f)) return false;
    }
    return arrlen(*out) > 0;
}

/* `d` runs with the object as one of the arguments of the call, or as the
 * receiver: what it does with its name for the object is read like what is
 * done here. */
static bool body_stays(Stay *k, const Iron_Node *call, const Iron_Node *d, const Iron_Node *child) {
    const Iron_MethodDecl *md = d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    const Iron_Node *recv = call->kind == IRON_NODE_METHOD_CALL ? iron_call_receiver(call, d) : NULL;
    if (md && recv == child) {
        if (md->is_static || md->is_init) return false;
        for (int i = 0; i < iron_method_recv_count(md) && i < md->param_count; i++) stay_name(k, md->params[i], d, false);
        stay_name(k, d, d, false);
        return true;
    }
    Iron_Node **args = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->args
                                                    : ((const Iron_MethodCallExpr *)call)->args;
    int argc = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->arg_count
                                            : ((const Iron_MethodCallExpr *)call)->arg_count;
    if (recv && recv != ((const Iron_MethodCallExpr *)call)->object) {   /* `T.m(x, a)` */
        args++;
        argc--;
    }
    int first = md ? iron_method_recv_count(md) : 0;
    Iron_Node **params = md ? md->params : ((const Iron_FuncDecl *)d)->params;
    int count = md ? md->param_count : ((const Iron_FuncDecl *)d)->param_count;
    bool found = false;
    for (int i = 0; i < argc; i++) {
        if (args[i] != child && lent_place(args[i]) != child) continue;
        const Iron_Param *p = first + i < count ? (const Iron_Param *)params[first + i] : NULL;
        if (!p || p->is_var) return false;
        stay_name(k, (const Iron_Node *)p, d, false);
        found = true;
    }
    return found;
}

/* `f(a)`, `a.m()` */
static bool call_stays(Stay *k, const Iron_Node *call, const Iron_Node *child) {
    const Iron_BorrowSummaries *table = k->c->summaries;
    const Iron_Node **run = NULL;
    bool stays = call_bodies(k, call, &run);
    if (stays) {
        for (ptrdiff_t i = 0; stays && i < arrlen(run); i++) stays = body_stays(k, call, run[i], child);
        arrfree(run);
        return stays;
    }
    arrfree(run);
    const Iron_Node *d = iron_borrow_call_target(table, call);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(table, d) : NULL;
    const Iron_Node *recv = call->kind == IRON_NODE_METHOD_CALL ? iron_call_receiver(call, d) : NULL;
    const Iron_Type *rt = recv ? iron_receiver_type(((const Iron_ExprNode *)recv)->resolved_type) : NULL;
    if (rt && (rt->kind == IRON_TYPE_INTERFACE || rt->kind == IRON_TYPE_GENERIC_PARAM)) return false;
    if (!s) return !d && iron_loan_rc_table_call(call, child);
    if (!iron_borrow_decl_is_foreign(d) && !s->declared) return false;
    const Iron_Type *t = ((const Iron_ExprNode *)child)->resolved_type;
    const void *object = t && t->kind == IRON_TYPE_RC ? shared_decl(t->rc.inner) : NULL;
    return iron_loan_rc_handed_nowhere(table, call, child) && object && !library_keeps(s, type_name_of(object));
}

/* A built-in method of a map or a set keeps nothing of the handle it is
 * called through. (`take` may hand the handle itself on.) */
static bool table_method_stays(const Iron_Node *call, const Iron_Node *child) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Type *t = ((const Iron_ExprNode *)child)->resolved_type;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if ((!is_named_object(t, "Map") && !is_named_object(t, "Set")) || !mc->method || !strcmp(mc->method, "take"))
        return false;
    for (int a = 0; a < mc->arg_count; a++)
        if (!holds_no_handle(mc->args[a])) return false;
    return holds_no_handle(call);
}

/* The name at the top of the parent stack: does this use leave the handle
 * where it is, or in one more name that is followed? */
static bool use_stays(Stay *k) {
    ptrdiff_t i = arrlen(k->parents) - 1;
    const Iron_Node *child = k->parents[i];
    const Iron_Node *parent = i > 0 ? k->parents[i - 1] : NULL;
    if (!parent) return false;
    if (parent->kind == IRON_NODE_RETURN) return k->at.own && !k->closures;
    if (parent->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)parent;
        if (vd->is_global || vd->binding_count || vd->init != child) return false;
        stay_name(k, parent, k->at.body, k->at.own);
        return true;
    }
    if (parent->kind == IRON_NODE_BINARY) {
        int op = ((const Iron_BinaryExpr *)parent)->op;
        return op == (int)IRON_TOK_EQUALS || op == (int)IRON_TOK_NOT_EQUALS;
    }
    bool place = false;
    while (parent && ((parent->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)parent)->object == child) ||
                      (parent->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)parent)->object == child))) {
        place = true;
        child = parent;
        i--;
        parent = i > 0 ? k->parents[i - 1] : NULL;
    }
    if (parent && parent->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)parent)->target == child)
        /* `a = x` gives the name another object, a new one or it is not
         * known what the name holds. */
        return place || made_new(k, ((const Iron_AssignStmt *)parent)->value);
    if (parent && !place) {
        const Iron_Node *call = parent;
        if (i > 1 && lent_place(parent) == child && parent != child) {
            call = k->parents[i - 2];
            child = parent;
        }
        if (call->kind != IRON_NODE_CALL && call->kind != IRON_NODE_METHOD_CALL) return false;
        if (call->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)call)->object == child &&
            !iron_borrow_call_target(k->c->summaries, call) && table_method_stays(call, child))
            return true;
        return call_stays(k, call, child);
    }
    /* `a.log.write()`: a value in the object, which holds no name of it
     * unless one was put there. */
    if (place && parent && parent->kind == IRON_NODE_METHOD_CALL &&
        ((const Iron_MethodCallExpr *)parent)->object == child &&
        iron_loan_rc_local_call(k->c->summaries, parent, child))
        return true;
    return place && holds_no_handle(child);
}

/* Is the task over, for good, when this use of the object is made? */
static bool after_task(Stay *k) {
    if (!k->spawn || !k->at.own || !k->fresh_turn || k->closures) return false;
    const Iron_Span *use = &arrlast(k->parents)->span, *sp = &k->spawn->span;
    if (use->line < sp->end_line || (use->line == sp->end_line && use->col < sp->end_col)) return false;
    for (ptrdiff_t i = arrlen(k->parents) - 1; i >= 0 && k->parents[i]->kind != IRON_NODE_BLOCK; i--)
        if (hmgeti(k->beside, k->parents[i]) >= 0) return false;
    return true;
}

static bool stay_closes(const Iron_Node *n) { return is_closure_node(n) || n->kind == IRON_NODE_DEFER; }

static bool stay_visit(Iron_Visitor *v, Iron_Node *n) {
    Stay *k = v->ctx;
    if (k->leaves) return false;
    arrput(k->parents, (const Iron_Node *)n);
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == k->at.decl && !after_task(k) && !use_stays(k))
        k->leaves = true;
    if (stay_closes(n)) k->closures++;
    return !k->leaves;
}

static void stay_post(Iron_Visitor *v, Iron_Node *n) {
    Stay *k = v->ctx;
    if (arrlen(k->parents) && arrlast(k->parents) == n) {
        (void)arrpop(k->parents);
        if (stay_closes(n)) k->closures--;
    }
}

/* Every loop, and every closure, around the task is around the declaration
 * too. */
static bool turn_visit(Iron_Visitor *v, Iron_Node *n) {
    Stay *k = v->ctx;
    if (n == k->at.decl) k->closures = (int)arrlen(k->loops);   /* those around the declaration */
    if (n == k->spawn) k->fresh_turn = arrlen(k->loops) <= k->closures;
    if (n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_WHILE || is_closure_node(n))
        arrput(k->loops, (const Iron_Node *)n);
    return true;
}

static void turn_post(Iron_Visitor *v, Iron_Node *n) {
    Stay *k = v->ctx;
    if (arrlen(k->loops) && arrlast(k->loops) == n) (void)arrpop(k->loops);
}

/* The first value of a local that has one name; NULL for any other binding. */
static const Iron_Node *local_value(const Iron_Node *d) {
    if (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global && !((const Iron_ValDecl *)d)->binding_count)
        return ((const Iron_ValDecl *)d)->init;
    if (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global) return ((const Iron_VarDecl *)d)->init;
    return NULL;
}

static bool names_stay(Stay *k) {
    for (ptrdiff_t i = 0; !k->leaves && i < arrlen(k->names); i++) {
        k->at = k->names[i];
        k->closures = 0;
        arrsetlen(k->parents, 0);
        Iron_Visitor v = { k, stay_visit, stay_post };
        iron_ast_walk((Iron_Node *)k->at.body, &v);
    }
    arrfree(k->parents);
    arrfree(k->names);
    return !k->leaves;
}

typedef struct {
    Stay            *k;
    const Iron_Node *fn;
    int              closures, returns;
    bool             other;
} Returns;

static bool returns_visit(Iron_Visitor *v, Iron_Node *n) {
    Returns *r = v->ctx;
    if (is_closure_node(n)) r->closures++;
    if (n->kind != IRON_NODE_RETURN || r->closures || r->other) return !r->other;
    const Iron_Node *value = ((const Iron_ReturnStmt *)n)->value;
    r->returns++;
    if (value && value->kind == IRON_NODE_NULL_LIT) return true;
    const Iron_Node *d = value && value->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(value).decl : NULL;
    const Iron_Node *init = d ? local_value(d) : NULL;
    Stay in = { .c = r->k->c, .makers = r->k->makers };
    if (init) {
        /* `val a = shared T()`, `return a`: a new one when it stayed. */
        r->other = !made_new(&in, init);
        stay_name(&in, d, r->fn, true);
        if (!names_stay(&in)) r->other = true;
    } else {
        r->other = !made_new(&in, value);
    }
    return !r->other;
}

static void returns_post(Iron_Visitor *v, Iron_Node *n) {
    if (is_closure_node(n)) ((Returns *)v->ctx)->closures--;
}

/* `shared T(..)`, or a call of functions in view that return one they made
 * and gave to nobody, or `null`. A function is read once for a question: one
 * answer of "no" is the answer to all of it, and a call that leads back to a
 * function being read returns what its other returns do. */
static bool made_new(Stay *k, const Iron_Node *n) {
    if (!n) return false;
    if (n->kind == IRON_NODE_RC) return true;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_RC) return false;
    const Iron_Node **run = NULL;
    bool made = call_bodies(k, n, &run);
    for (ptrdiff_t i = 0; made && i < arrlen(run); i++) {
        if (hmgeti(*k->makers, run[i]) >= 0) continue;
        hmput(*k->makers, run[i], 1);
        Returns r = { .k = k, .fn = run[i] };
        Iron_Visitor v = { &r, returns_visit, returns_post };
        iron_ast_walk((Iron_Node *)run[i], &v);
        made = r.returns && !r.other;
    }
    arrfree(run);
    return made;
}

/* The local `sym` of the function holds only objects made for it. Is one of
 * them never where a global leads to, before the task of `spawn` starts and
 * while it may run (`beside`; at any time without a `spawn`)? Every use of the
 * local is read, and of each name it is given, in the callees too. What a
 * lambda that names it does is what the lambda captured, which the types show
 * (hidden_row). */
bool iron_borrow_object_stays(Iron_BorrowFunc *fn, Iron_Program *program,
                              const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                              const Iron_Symbol *sym, const Iron_Node *spawn, Iron_Node *const *beside) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!fn || !fn->decl || !d) return false;
    Ctx c = { .fn = fn, .program = program, .summaries = summaries, .arena = arena };
    StayNodes *makers = NULL;
    Stay k = { .c = &c, .spawn = spawn, .makers = &makers };
    bool stays = made_new(&k, local_value(d));
    if (stays) {
        k.at = (StayName){ d, fn->decl, true };
        if (spawn) {
            Iron_Visitor v = { &k, turn_visit, turn_post };
            iron_ast_walk((Iron_Node *)fn->decl, &v);
        }
        for (ptrdiff_t i = 0; i < arrlen(beside); i++) hmput(k.beside, (const Iron_Node *)beside[i], 1);
        stay_name(&k, d, fn->decl, true);
        stays = names_stay(&k);
    }
    arrfree(k.loops);
    hmfree(k.beside);
    hmfree(makers);
    ctx_release(&c);
    return stays;
}

/* Is the value of the expression an object nothing else has yet? */
bool iron_borrow_makes_object(Iron_Program *program, const Iron_BorrowSummaries *summaries, const Iron_Node *n) {
    Ctx c = { .program = program, .summaries = summaries };
    StayNodes *makers = NULL;
    Stay k = { .c = &c, .makers = &makers };
    bool is = made_new(&k, n);
    hmfree(makers);
    ctx_release(&c);
    return is;
}

/* ── Is everything a local reaches the function's own? (#3872, #3873) ─────
 *
 * iron_borrow_object_stays follows one object by its names. An object behind
 * a field of a new object, in a list of the function, or handed back by a
 * callee has no name of its own, and is one no global leads to when
 *
 *   - whatever the local was given is new, or comes from another local of
 *     which this is true, in the callees that made it too (`own_value`), and
 *   - no use of such a name puts what it reaches anywhere else than in one
 *     more such name (`own_use`).
 *
 * Both are asked of every name found on the way: a local, a loop variable, a
 * parameter of a callee, the `self` of a method. A parameter has the values
 * the calls met on the way give it (`Given`). A value whose type cannot lead
 * to an object of the type asked about (`want`) is left alone. What is not
 * understood is an answer of no. */
typedef struct {
    const Iron_Node *decl;
    const Iron_Node *body;
    bool             own;      /* in the function the question is about */
    bool             read;
} OwnName;

/* A parameter, or a `self`, and one value it is given; `made`: the `self` of
 * an `init`, a new object. */
typedef struct {
    const Iron_Node *param;
    const Iron_Node *value;
    OwnName          in;       /* where the value is written */
    bool             made;
} Given;

/* `f(x)`, where `f` is a parameter: the functions the calls on the way give for
 * it are run on `x`, an argument that leads to what is followed. */
typedef struct {
    const Iron_Node *param;
    const Iron_Node *call;
    OwnName          at;
} OwnRan;

typedef struct {
    Ctx              *c;
    Stay             *time;       /* the task asked about (after_task) */
    const char       *want;       /* the type of the object; NULL: any */
    OwnName          *names;      /* stb_ds */
    OwnName           at;
    Given            *given;      /* stb_ds */
    OwnRan           *ran;        /* stb_ds */
    const Iron_Node **results;    /* stb_ds: functions whose result must be new */
    const Iron_Node **blocks;     /* stb_ds: `drop` and `copy` blocks met */
    const Iron_Node **parents;    /* stb_ds */
    int               closures;
    int               lambdas;
    int               steps;
    bool              again;      /* a name lives longer than a turn of the loop around the task */
    bool              bad;
} Own;

enum { OWN_STEPS = 4000 };

static const Iron_Type *own_type(const Iron_Node *n) { return ((const Iron_ExprNode *)n)->resolved_type; }

/* A value of the type cannot lead to an object asked about. */
static bool own_plain(const Own *k, const Iron_Type *t) {
    while (t && (t->kind == IRON_TYPE_VIEW || t->kind == IRON_TYPE_NULLABLE))
        t = t->kind == IRON_TYPE_VIEW ? t->view.elem : t->nullable.inner;
    return t && (k->want ? !type_brings(t, k->want) : type_inert(t));
}

static bool own_name(Own *k, const Iron_Node *decl, OwnName in);
static bool own_value(Own *k, const Iron_Node *n);

/* The blocks that a value of the type runs when it ends or is copied have it
 * as their `self`. */
static bool own_block(Own *k, const Iron_Node *block) {
    if (in_types((const void *const *)k->blocks, block)) return true;
    arrput(k->blocks, block);
    const Iron_MethodDecl *md = block->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)block : NULL;
    if (!md || !md->body || iron_borrow_decl_is_foreign(block)) return false;
    OwnName in = { .body = block };
    for (int p = 0; p < md->param_count; p++) {
        arrput(k->given, ((Given){ .param = md->params[p], .made = true }));
        if (!own_name(k, md->params[p], in)) return false;
    }
    arrput(k->given, ((Given){ .param = block, .made = true }));
    return own_name(k, block, in);
}

static bool own_blocks(Own *k, const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!iron_borrow_runs_any(k->c->summaries)) return true;
    const Iron_Node **blocks = iron_borrow_operand_blocks_of(t);
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) {
        /* (That of a channel or a lock ends what it holds, whose blocks are
         * in the list, and touches nothing else.) */
        if (iron_borrow_decl_is_foreign(blocks[i]) && !iron_borrow_block_touches(k->c->summaries, blocks[i])) continue;
        if (!own_block(k, blocks[i])) return false;
    }
    return true;
}

/* The `hash` and `equals` that a map or a set runs on its keys have them as
 * their `self` and their argument. Those of `Hashable` are the ones of every
 * type that implements it (one of the standard library holds no object of the
 * program). */
static bool own_keys(Own *k, const Iron_Node *call) {
    const Iron_Node *keys[2];
    if (!iron_borrow_key_methods(k->c->summaries, call, keys)) return true;
    if (!keys[0] || !keys[1]) return false;
    if (keys[0]->kind == IRON_NODE_METHOD_DECL) return own_block(k, keys[0]) && own_block(k, keys[1]);
    Ctx *c = k->c;
    if (!no_library_shown(c->program)) return false;
    if (!c->methods) c->methods = iron_method_index_new(c->program->decls, c->program->decl_count);
    int count = 0;
    Iron_ObjectDecl **impls = iron_method_index_implementors(c->methods, "Hashable", &count);
    for (int i = 0; i < count; i++) {
        if (!impls[i] || !impls[i]->name || impls[i]->is_patch) return false;
        if (iron_stdlib_origin_classify(impls[i]->span.filename) != 0) continue;
        for (int m = 0; m < 2; m++) {
            const Iron_Node *d = iron_borrow_method_decl(c->summaries, impls[i]->name, m ? "equals" : "hash");
            if (!d || !own_block(k, d)) return false;
        }
    }
    return true;
}

/* The first value of a local; NULL when it gets one later. (The names of a
 * destructuring are one: each may have any part.) */
static const Iron_Node *own_first(const Iron_Node *d) {
    return d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
         : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
}

/* `d` declares a name whose values can all be read: a local, a loop variable,
 * the names of a pattern, a parameter, or the `self` of a method. */
static bool own_followed(const Iron_Node *d) {
    if (!d) return false;
    if (d->kind == IRON_NODE_VAL_DECL) return !((const Iron_ValDecl *)d)->is_global;
    if (d->kind == IRON_NODE_VAR_DECL) return !((const Iron_VarDecl *)d)->is_global;
    return d->kind == IRON_NODE_FOR || d->kind == IRON_NODE_PATTERN || d->kind == IRON_NODE_PARAM || d->kind == IRON_NODE_METHOD_DECL;
}

/* `decl` is a name of what is followed. */
static bool own_name(Own *k, const Iron_Node *decl, OwnName in) {
    for (ptrdiff_t i = 0; i < arrlen(k->names); i++)
        if (k->names[i].decl == decl && k->names[i].body == in.body) return true;
    if (arrlen(k->names) >= 256) return false;
    if (in.own && k->time->spawn && k->time->fresh_turn) {
        Stay turn = { .spawn = k->time->spawn, .at = { .decl = decl } };
        Iron_Visitor v = { &turn, turn_visit, turn_post };
        iron_ast_walk((Iron_Node *)in.body, &v);
        arrfree(turn.loops);
        if (!turn.fresh_turn) k->again = true;
    }
    arrput(k->names, ((OwnName){ .decl = decl, .body = in.body, .own = in.own }));
    return true;
}

static void own_given(Own *k, const Iron_Node *param, const Iron_Node *value, OwnName in, bool made) {
    for (ptrdiff_t i = 0; i < arrlen(k->given); i++)
        if (k->given[i].param == param && k->given[i].value == value && k->given[i].made == made) return;
    arrput(k->given, ((Given){ param, value, in, made }));
}

/* The arguments of a call as its callee `d` counts them, and its receiver. */
typedef struct {
    const Iron_Node *recv;
    Iron_Node      **args;
    int              argc;
} OwnArgs;

static OwnArgs own_args(const Iron_Node *call, const Iron_Node *d) {
    OwnArgs a = {0};
    if (call->kind == IRON_NODE_CALL) {
        a.args = ((const Iron_CallExpr *)call)->args;
        a.argc = ((const Iron_CallExpr *)call)->arg_count;
    } else if (call->kind == IRON_NODE_CONSTRUCT) {
        a.args = ((const Iron_ConstructExpr *)call)->args;
        a.argc = ((const Iron_ConstructExpr *)call)->arg_count;
    } else {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        a.args = mc->args;
        a.argc = mc->arg_count;
        /* (`T.named(a)`, a named `init`: its `self` is the new object.) */
        a.recv = d && d->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)d)->is_init ? NULL : iron_call_receiver(call, d);
        if (a.recv && a.recv != mc->object) {   /* `T.m(x, a)` */
            a.args++;
            a.argc--;
        }
    }
    return a;
}

/* The call runs `d`: each parameter has what the call gives it. False when an
 * argument that matters goes to a parameter that is written back. */
static bool own_enter(Own *k, const Iron_Node *call, const Iron_Node *d) {
    const Iron_MethodDecl *md = d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    bool init = md && md->is_init;
    OwnArgs a = own_args(call, d);
    if (md && !md->is_static && !init && !a.recv) return false;
    int first = md ? iron_method_recv_count(md) : 0;
    Iron_Node **params = md ? md->params : ((const Iron_FuncDecl *)d)->params;
    int count = md ? md->param_count : ((const Iron_FuncDecl *)d)->param_count;
    if (md && !md->is_static) {
        for (int i = 0; i < first && i < count; i++) own_given(k, params[i], a.recv, k->at, init);
        own_given(k, d, a.recv, k->at, init);
    }
    for (int i = 0; first + i < count || i < a.argc; i++) {
        const Iron_Param *p = first + i < count ? (const Iron_Param *)params[first + i] : NULL;
        const Iron_Node *value = i < a.argc ? a.args[i] : NULL;
        if (!p) return false;
        own_given(k, (const Iron_Node *)p, value, k->at, false);
        /* What is assigned to a `var` parameter is the caller's from then on. */
        if (p->is_var && !own_plain(k, value ? own_type(value) : NULL) &&
            (!value || !own_value(k, place_root(value) ? (const Iron_Node *)place_root(value) : value) ||
             !own_name(k, (const Iron_Node *)p, (OwnName){ .body = d })))
            return false;
    }
    return true;
}

/* The parameter of `d` that the call gives `child`. */
static bool own_passed(Own *k, const Iron_Node *call, const Iron_Node *d, const Iron_Node *child) {
    const Iron_MethodDecl *md = d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    OwnArgs a = own_args(call, d);
    OwnName in = { .body = d };
    int first = md ? iron_method_recv_count(md) : 0;
    Iron_Node **params = md ? md->params : ((const Iron_FuncDecl *)d)->params;
    bool found = false;
    if (a.recv && (a.recv == child || lent_place(a.recv) == child)) {
        if (!md || md->is_static) return false;
        for (int i = 0; i < first && i < md->param_count; i++)
            if (!own_name(k, params[i], in)) return false;
        if (!own_name(k, d, in)) return false;
        found = true;
    }
    for (int i = 0; i < a.argc; i++) {
        if (a.args[i] != child && lent_place(a.args[i]) != child) continue;
        if (!own_name(k, params[first + i], in)) return false;
        found = true;
    }
    return found;
}

/* `d` makes its result, or takes it from what it was given. */
static void own_result(Own *k, const Iron_Node *d) {
    if (!in_types((const void *const *)k->results, d)) arrput(k->results, d);
}

/* Does the call make a value of the type it names: `T(..)`? */
static bool own_construct(const Iron_Node *n) {
    if (n->kind == IRON_NODE_CONSTRUCT) return !((const Iron_ConstructExpr *)n)->desugared;
    if (n->kind != IRON_NODE_CALL) return false;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
    /* (`Map[Int, T]()`) */
    const Iron_Node *of = ce->callee && ce->callee->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)ce->callee)->object
                                                                            : ce->callee;
    const Iron_Symbol *f = !ce->desugared && !ce->is_primitive_cast && of && of->kind == IRON_NODE_IDENT
                               ? ((const Iron_Ident *)of)->resolved_sym : NULL;
    return f && f->sym_kind == IRON_SYM_TYPE;
}

/* A type the runtime writes in C, or one with a body to read. */
static bool own_made_type(const Iron_Type *t) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    return od && !(od->span.filename && iron_borrow_is_library_stub(od->span.filename));
}

/* `Map[K, V]()`, `Channel[T](n)`, `Mutex[T](v)`: a new one, which holds what
 * it is given. The arguments; NULL when `n` is no such value. */
static const Iron_MethodCallExpr *own_container(const Iron_Node *n) {
    const Iron_Node *d = n->kind == IRON_NODE_CONSTRUCT ? ((const Iron_ConstructExpr *)n)->desugared
                       : n->kind == IRON_NODE_CALL      ? ((const Iron_CallExpr *)n)->desugared : n;
    const Iron_MethodCallExpr *mc = d && d->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)d : NULL;
    const Iron_Type *t = own_type(n);
    return mc && mc->is_ctor_desugar && t && t->kind == IRON_TYPE_OBJECT &&
                   (iron_sync_type(t) || is_named_object(t, "Map") || is_named_object(t, "Set")) ? mc : NULL;
}

/* What the call runs, when it is no method the language has: those of a list
 * are declared in the standard library, with nothing to read. */
static const Iron_Node *own_target(const Own *k, const Iron_Node *call) {
    const Iron_Node *d = iron_borrow_call_target(k->c->summaries, call);
    const Iron_MethodDecl *md = d && d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    const Iron_Node *object = call->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)call)->object : NULL;
    const Iron_Type *t = object ? own_type(object) : NULL;
    if (!md || !t || iron_stdlib_origin_classify(d->span.filename) != 1) return d;
    if (md->is_array_extension)
        return t->kind == IRON_TYPE_ARRAY && iron_builtin_receiver_use(t, md->method_name) != IRON_RECEIVER_UNKNOWN ? NULL : d;
    return !md->is_static && (iron_sync_type(iron_receiver_type(t)) || is_named_object(iron_receiver_type(t), "Map") ||
                              is_named_object(iron_receiver_type(t), "Set")) ? NULL : d;
}

/* A method the language has for a list, a map, a set, a handle or a channel.
 * It keeps what it is given in what it is called on, hands out what that
 * holds, and does nothing else with either. */
static bool own_builtin(Own *k, const Iron_Node *call) {
    if (call->kind != IRON_NODE_METHOD_CALL || own_target(k, call)) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Type *t = mc->object ? own_type(mc->object) : NULL;
    if (!t || !mc->method) return false;
    if (mc->is_builtin_copy) return mc->arg_count == 0 && own_blocks(k, t) && own_keys(k, call);
    if (is_handle(t) && mc->arg_count == 0 && (!strcmp(mc->method, "weak") || !strcmp(mc->method, "shared"))) return true;
    const Iron_Type *in = iron_receiver_type(t);
    if (is_named_object(in, "Channel"))
        return iron_channel_sends(mc->method) || iron_channel_receives(mc->method) ||
               !strcmp(mc->method, "close") || !strcmp(mc->method, "len");
    if (iron_sync_type(in))
        return !strcmp(mc->method, "get") || !strcmp(mc->method, "set") || !strcmp(mc->method, "lock") ||
               !strcmp(mc->method, "read") || !strcmp(mc->method, "write");
    /* (These may run a method of what the receiver holds. The keys of `sort_by`
     * are numbers or strings.) */
    if (!strcmp(mc->method, "sort") || !strcmp(mc->method, "contains") || !strcmp(mc->method, "index_of") ||
        ((is_named_object(in, "Map") || is_named_object(in, "Set")) && !own_plain(k, in->object.elem) &&
         !own_keys(k, call)))
        return false;
    return iron_builtin_receiver_use(t, mc->method) != IRON_RECEIVER_UNKNOWN;
}

static bool own_value(Own *k, const Iron_Node *n);

/* `xs.map(func(x: T) { .. })`: the method runs the lambda, on what the list
 * holds and what else it is given, and keeps nothing of it. */
static bool own_runs_now(const Own *k, const Iron_Node *call, const Iron_Node *fn) {
    if (!call || call->kind != IRON_NODE_METHOD_CALL || own_target(k, call)) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Type *t = mc->object && mc->object != fn ? own_type(mc->object) : NULL;
    return t && t->kind == IRON_TYPE_ARRAY && mc->method && strcmp(mc->method, "sort") != 0 &&
           iron_builtin_receiver_use(t, mc->method) != IRON_RECEIVER_UNKNOWN;
}

/* The function an argument names, when its body can be read. */
static const Iron_FuncDecl *own_named_function(const Own *k, const Iron_Node *a) {
    const Iron_Node *d = a->kind == IRON_NODE_IDENT ? iron_borrow_function_value(a) : NULL;   /* (`val f = up` too) */
    const Iron_BorrowSummary *s = d && d->kind == IRON_NODE_FUNC_DECL ? iron_borrow_summary_of(k->c->summaries, d) : NULL;
    return s && !s->declared && ((const Iron_FuncDecl *)d)->body && !iron_borrow_decl_is_foreign(d) && d != k->c->fn->decl
               ? (const Iron_FuncDecl *)d : NULL;
}

/* The arguments of a built-in method that has something of what is followed:
 * `e`, or its receiver. */
static bool own_builtin_args(Own *k, const Iron_Node *call, const Iron_Node *e) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    for (int i = 0; i < mc->arg_count; i++) {
        const Iron_Node *a = mc->args[i];
        if (!a || !own_type(a)) return false;
        if (own_type(a)->kind != IRON_TYPE_FUNC) {
            if (a != e && !own_value(k, a)) return false;
            continue;
        }
        const Iron_FuncDecl *named = own_named_function(k, a);
        const Iron_LambdaExpr *le = a->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)a : NULL;
        if ((!named && !le) || !own_runs_now(k, call, a)) return false;
        Iron_Node **params = le ? le->params : named->params;
        int count = le ? le->param_count : named->param_count;
        OwnName in = le ? k->at : (OwnName){ .body = (const Iron_Node *)named };
        /* (`reduce` gives the function what it returned for the element
         * before, which is not looked at.) */
        if (!strcmp(mc->method, "reduce") && !own_plain(k, own_type(call))) return false;
        for (int p = 0; p < count; p++) {
            own_given(k, params[p], mc->object, k->at, false);
            for (int o = 0; o < mc->arg_count; o++)
                if (o != i) own_given(k, params[p], mc->args[o], k->at, false);
            if (((const Iron_Param *)params[p])->is_var || !own_name(k, params[p], in)) return false;
        }
    }
    return true;
}

static const Iron_FuncDecl *own_named_function(const Own *k, const Iron_Node *a);

/* The functions the call may run. The one asked about is never among them:
 * another run of it has other objects under the same names. */
static bool own_bodies(Own *k, const Iron_Node *call, const Iron_Node ***run) {
    Stay in = { .c = k->c };
    /* (`val f = up`, then `f(x)`) */
    const Iron_Node *f = call->kind == IRON_NODE_CALL && !iron_borrow_call_target(k->c->summaries, call)
                             ? (const Iron_Node *)own_named_function(k, ((const Iron_CallExpr *)call)->callee) : NULL;
    if (f) arrput(*run, f);
    return (f || call_bodies(&in, call, run)) && !in_types((const void *const *)*run, k->c->fn->decl);
}

static bool own_is_init(const Iron_Node *d) {
    return d->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)d)->is_init;
}

/* What the `init` puts in the new object that `n` makes. */
static bool own_built(Own *k, const Iron_Node *n, const Iron_Node *init) {
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)init;
    OwnName self = { .body = init };
    for (int p = 0; p < iron_method_recv_count(md) && p < md->param_count; p++)
        if (!own_name(k, md->params[p], self)) return false;
    return own_name(k, init, self) && own_blocks(k, own_type(n));
}

/* What the lambda captured is followed too. */
static bool own_captures(Own *k, const Iron_LambdaExpr *le) {
    for (int i = 0; i < le->capture_count; i++) {
        const Iron_CaptureEntry *e = &le->captures[i];
        const Iron_Type *t = e->type ? e->type : e->sym ? e->sym->type : NULL;
        if (own_plain(k, t)) continue;
        const Iron_Node *d = e->sym ? e->sym->decl_node : NULL;
        if (!own_followed(d) || !own_name(k, d, k->at)) return false;
    }
    return true;
}

/* The value `n`, written in `k->at`, leads to nothing but new objects and what
 * the names followed reach. */
static bool own_value(Own *k, const Iron_Node *n) {
    if (!n || ++k->steps > OWN_STEPS) return false;
    if (n->kind == IRON_NODE_NULL_LIT) return true;
    if (n->kind == IRON_NODE_SPAWN) return false;
    if (own_plain(k, own_type(n))) return true;
    switch ((int)n->kind) {
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            /* (A function captures nothing.) */
            if (sym && sym->sym_kind == IRON_SYM_FUNCTION) return true;
            if (!own_followed(d) || (sym->sym_kind != IRON_SYM_VARIABLE && sym->sym_kind != IRON_SYM_PARAM &&
                                     d->kind != IRON_NODE_METHOD_DECL))
                return false;
            return own_name(k, d, k->at);
        }
        case IRON_NODE_LAMBDA:       return own_captures(k, (const Iron_LambdaExpr *)n);
        case IRON_NODE_UNARY:
            if (((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_TRY) return own_value(k, ((const Iron_UnaryExpr *)n)->operand);
            return lent_place(n) != n && own_value(k, lent_place(n));
        case IRON_NODE_FIELD_ACCESS: return own_value(k, ((const Iron_FieldAccess *)n)->object);
        case IRON_NODE_INDEX:        return own_value(k, ((const Iron_IndexExpr *)n)->object);
        case IRON_NODE_SLICE:        return own_value(k, ((const Iron_SliceExpr *)n)->object);
        case IRON_NODE_RC:           return own_value(k, ((const Iron_RcExpr *)n)->inner);
        case IRON_NODE_ARRAY_LIT: {
            const Iron_ArrayLit *a = (const Iron_ArrayLit *)n;
            for (int i = 0; i < a->element_count; i++)
                if (!own_value(k, a->elements[i])) return false;
            return true;
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            const Iron_EnumConstruct *e = (const Iron_EnumConstruct *)n;
            for (int i = 0; i < e->arg_count; i++)
                if (!own_value(k, e->args[i])) return false;
            return own_blocks(k, own_type(n));
        }
        case IRON_NODE_CONSTRUCT: case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: break;
        default: return false;
    }
    const Iron_MethodCallExpr *holds = own_container(n);
    if (holds) {
        for (int i = 0; i < holds->arg_count; i++)
            if (!own_value(k, holds->args[i])) return false;
        return own_blocks(k, own_type(n));
    }
    if (own_builtin(k, n)) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        /* (`filter` hands out what the list holds, and `map` what the function
         * returned, which is looked at when it is named.) */
        for (int i = 0; i < mc->arg_count; i++) {
            if (!mc->args[i] || !own_type(mc->args[i])) return false;
            if (own_type(mc->args[i])->kind != IRON_TYPE_FUNC || !strcmp(mc->method, "filter")) continue;
            const Iron_FuncDecl *named = strcmp(mc->method, "map") ? NULL : own_named_function(k, mc->args[i]);
            if (!named) return false;
            own_result(k, (const Iron_Node *)named);
        }
        return own_builtin_args(k, n, NULL) && own_value(k, mc->object);
    }
    const Iron_Node *d = own_target(k, n);
    if (own_construct(n) && (!d || d->kind != IRON_NODE_METHOD_DECL)) {
        /* Its fields are the arguments. */
        if (d || !own_made_type(own_type(n))) return false;
        OwnArgs a = own_args(n, NULL);
        for (int i = 0; i < a.argc; i++)
            if (!own_value(k, a.args[i])) return false;
        return own_blocks(k, own_type(n));
    }
    const Iron_Node **run = NULL;
    bool ok = own_bodies(k, n, &run);
    for (ptrdiff_t i = 0; ok && i < arrlen(run); i++) {
        ok = own_enter(k, n, run[i]);
        if (own_is_init(run[i])) ok = ok && own_built(k, n, run[i]);
        else own_result(k, run[i]);
    }
    arrfree(run);
    return ok;
}

/* What `target` is a part of is followed, or can be. (`b.m.lock().set(x)`: the
 * guard belongs to what `b` leads to.) */
static bool own_store(Own *k, const Iron_Node *target) {
    const Iron_Node *root = place_root(target) ? (const Iron_Node *)place_root(target) : target;
    return own_value(k, root);
}

/* The names a pattern gives the parts of what is matched. */
static bool own_pattern(Own *k, const Iron_Node *n) {
    if (!n || n->kind != IRON_NODE_PATTERN) return true;   /* (`null`, a type, a number) */
    const Iron_Pattern *p = (const Iron_Pattern *)n;
    if (p->binding_count && !own_name(k, n, k->at)) return false;
    for (int i = 0; i < p->binding_count; i++)
        if (p->nested_patterns && p->nested_patterns[i] && !own_pattern(k, p->nested_patterns[i])) return false;
    return true;
}

static bool own_in_pattern(const Iron_Node *n, const Iron_Node *decl) {
    if (!n || n->kind != IRON_NODE_PATTERN) return false;
    const Iron_Pattern *p = (const Iron_Pattern *)n;
    for (int i = 0; n != decl && i < p->binding_count; i++)
        if (p->nested_patterns && own_in_pattern(p->nested_patterns[i], decl)) return true;
    return n == decl;
}

static bool own_matches(const Iron_MatchStmt *m, const Iron_Node *decl) {
    for (int i = 0; i < m->case_count; i++)
        if (m->cases[i] && m->cases[i]->kind == IRON_NODE_MATCH_CASE &&
            own_in_pattern(((const Iron_MatchCase *)m->cases[i])->pattern, decl))
            return true;
    return false;
}

/* What is done with the value at the top of the parent stack, which leads to
 * something that is followed. */
static bool own_use(Own *k, ptrdiff_t at) {
    bool place = false;
    for (ptrdiff_t i = at;; i--) {
        const Iron_Node *e = k->parents[i], *p = i > 0 ? k->parents[i - 1] : NULL;
        if (!p) return false;
        bool target = p->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)p)->target == e;
        /* `a.f = x`, `a = x`: what the name leads to from there on. */
        if (target) return own_value(k, ((const Iron_AssignStmt *)p)->value);
        if (own_plain(k, own_type(e))) return true;
        /* A `var` parameter is one more name of the place: what the function
         * assigns to it is asked about there. The function must be known. */
        const Iron_Node **known = NULL;
        bool is_var = is_var_argument(e);
        bool lost = is_var && (!own_bodies(k, p, &known) || !arrlen(known));
        arrfree(known);
        if (lost) return false;
        switch ((int)p->kind) {
            case IRON_NODE_FIELD_ACCESS: place = true; continue;
            case IRON_NODE_INDEX:
                if (((const Iron_IndexExpr *)p)->object != e) return false;
                place = true;
                continue;
            case IRON_NODE_SLICE: case IRON_NODE_RC: case IRON_NODE_ARRAY_LIT: continue;
            case IRON_NODE_UNARY:
                /* (`try`: the value goes on, or the error to the caller, which
                 * is not looked at when a lambda returns it.) */
                if (lent_place(p) != e && (((const Iron_UnaryExpr *)p)->op != (Iron_OpKind)IRON_TOK_TRY || k->closures)) return false;
                continue;
            case IRON_NODE_ENUM_CONSTRUCT:
                if (!own_blocks(k, own_type(p))) return false;
                continue;
            case IRON_NODE_BINARY: {
                const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)p;
                const Iron_Node *other = b->left == e ? b->right : b->left;
                return (b->op == (int)IRON_TOK_EQUALS || b->op == (int)IRON_TOK_NOT_EQUALS) &&
                       (is_handle(own_type(e)) || (other && other->kind == IRON_NODE_NULL_LIT));
            }
            case IRON_NODE_IS: return true;
            case IRON_NODE_BLOCK: return true;   /* (a statement: the value is dropped) */
            case IRON_NODE_RETURN: return !k->closures;   /* (own_call follows the result) */
            case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL:
                return own_first(p) == e && own_name(k, p, k->at);
            case IRON_NODE_FOR:
                return ((const Iron_ForStmt *)p)->iterable == e && own_name(k, p, k->at);
            case IRON_NODE_MATCH: {
                const Iron_MatchStmt *m = (const Iron_MatchStmt *)p;
                if (m->subject != e) return false;
                for (int c = 0; c < m->case_count; c++)
                    if (!own_pattern(k, ((const Iron_MatchCase *)m->cases[c])->pattern)) return false;
                return true;
            }
            case IRON_NODE_ASSIGN: return own_store(k, ((const Iron_AssignStmt *)p)->target);
            case IRON_NODE_CONSTRUCT: case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: break;
            default: return false;
        }
        if (own_container(p)) {
            if (!own_value(k, p)) return false;
            continue;
        }
        if (own_builtin(k, p)) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)p;
            if (!own_builtin_args(k, p, e)) return false;
            if (mc->object != e && !own_store(k, mc->object)) return false;
            continue;
        }
        const Iron_Node *built = own_construct(p) ? iron_borrow_call_target(k->c->summaries, p) : NULL;
        if (own_construct(p) && (!built || !own_is_init(built))) {
            if (!own_value(k, p)) return false;
            continue;
        }
        /* `f()`, `a.f()`: the function has what it captured, which is followed,
         * and what it is given. */
        const Iron_Node *held = NULL;
        bool called = p->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)p)->callee == e
                                                : p->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)p)->object == e;
        bool value = !iron_borrow_call_target(k->c->summaries, p) && iron_borrow_value_call(k->c->summaries, p, &held);
        if (called && value) {
            OwnArgs a = own_args(p, NULL);
            for (int x = 0; x < a.argc; x++)
                if (!a.args[x] || !own_plain(k, own_type(a.args[x]))) return false;
            continue;
        }
        if (!called && held && held->kind == IRON_NODE_PARAM && p->kind == IRON_NODE_CALL && own_plain(k, own_type(p))) {
            bool had = false;
            for (ptrdiff_t r = 0; !had && r < arrlen(k->ran); r++) had = k->ran[r].call == p;
            if (!had) arrput(k->ran, ((OwnRan){ held, p, k->at }));
            return true;
        }
        const Iron_Node **run = NULL;
        bool ok = own_bodies(k, p, &run);
        for (ptrdiff_t r = 0; ok && r < arrlen(run); r++)
            ok = own_enter(k, p, run[r]) && own_passed(k, p, run[r], e) && (!own_is_init(run[r]) || own_built(k, p, run[r]));
        arrfree(run);
        if (!ok) {
            /* A function of a library that keeps nothing of what it is given. */
            const Iron_BorrowSummary *s = iron_borrow_summary_of(k->c->summaries, iron_borrow_call_target(k->c->summaries, p));
            const Iron_Node *d = iron_borrow_call_target(k->c->summaries, p);
            if (place || !k->want || !s || (!iron_borrow_decl_is_foreign(d) && !s->declared) || !own_plain(k, own_type(p)) ||
                !iron_loan_rc_handed_nowhere(k->c->summaries, p, e) || library_keeps(s, k->want))
                return false;
            OwnArgs a = own_args(p, d);
            for (int i = 0; i < a.argc; i++)
                if (a.args[i] != e && !own_value(k, a.args[i])) return false;
            /* (What a function does with what it is run on is not told.) */
            for (int i = 0; i < a.argc; i++)
                if (!own_type(a.args[i]) || own_type(a.args[i])->kind == IRON_TYPE_FUNC) return false;
            return !a.recv || a.recv == e || own_value(k, a.recv);
        }
    }
}

/* Is the name declared in the lambda? */
static bool own_inside(const Iron_Node *decl, const Iron_Node *lambda) {
    const Iron_Span *in = &decl->span, *out = &lambda->span;
    if (in->line < out->line || (in->line == out->line && in->col < out->col)) return false;
    return in->end_line < out->end_line || (in->end_line == out->end_line && in->end_col <= out->end_col);
}

/* A parameter, or the `self`, of the function the question is about: only its
 * callers know what that is, whatever a call of it in itself gives. */
static bool own_callers(const Own *k, const Iron_Node *d) {
    const Iron_Node *fn = k->c->fn->decl;
    if (d == fn) return true;
    Iron_Node **params = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->params
                       : fn->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)fn)->params : NULL;
    int count = !params ? 0 : fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->param_count
                                                                : ((const Iron_FuncDecl *)fn)->param_count;
    for (int i = 0; i < count; i++)
        if (params[i] == d) return true;
    return false;
}

/* The name being read is a parameter of the lambda, which a method of a list
 * runs: it has what the list holds. */
static void own_lambda_param(Own *k, const Iron_LambdaExpr *le) {
    ptrdiff_t i = arrlen(k->parents) - 1;
    bool of = false;
    for (int p = 0; !of && p < le->param_count; p++) of = le->params[p] == k->at.decl;
    if (of && i > 0 && own_runs_now(k, k->parents[i - 1], (const Iron_Node *)le) && !own_builtin_args(k, k->parents[i - 1], NULL))
        k->bad = true;
}

static bool own_given_known(const Own *k, const Iron_Node *d) {
    for (ptrdiff_t g = 0; g < arrlen(k->given); g++)
        if (k->given[g].param == d) return true;
    return false;
}

static bool own_visit(Iron_Visitor *v, Iron_Node *n) {
    Own *k = v->ctx;
    if (k->bad) return false;
    arrput(k->parents, (const Iron_Node *)n);
    if (n == k->at.decl && own_first(n) && !own_value(k, own_first(n))) k->bad = true;
    if (n->kind == IRON_NODE_MATCH && k->at.decl->kind == IRON_NODE_PATTERN && own_matches((const Iron_MatchStmt *)n, k->at.decl) &&
        !own_value(k, ((const Iron_MatchStmt *)n)->subject))
        k->bad = true;
    if (n == k->at.decl && n->kind == IRON_NODE_FOR && !own_value(k, ((const Iron_ForStmt *)n)->iterable)) k->bad = true;
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == k->at.decl) {
        Stay *t = k->time;
        t->parents = k->parents;
        t->closures = k->closures;
        t->at.own = k->at.own;
        bool after = after_task(t);
        t->parents = NULL;
        if (!after && !own_use(k, arrlen(k->parents) - 1)) k->bad = true;
        /* A lambda that names it has it, wherever the lambda goes. */
        for (ptrdiff_t i = arrlen(k->parents) - 1; !after && !k->bad && k->lambdas && i > 0; i--)
            if (k->parents[i]->kind == IRON_NODE_LAMBDA && !own_runs_now(k, k->parents[i - 1], k->parents[i]) &&
                !own_inside(k->at.decl, k->parents[i]) && !own_use(k, i))
                k->bad = true;
    }
    if (n->kind == IRON_NODE_LAMBDA && k->at.decl->kind == IRON_NODE_PARAM && !k->bad) own_lambda_param(k, (const Iron_LambdaExpr *)n);
    if (stay_closes(n)) k->closures++;
    if (n->kind == IRON_NODE_LAMBDA) k->lambdas++;
    return !k->bad;
}

static void own_post(Iron_Visitor *v, Iron_Node *n) {
    Own *k = v->ctx;
    if (!arrlen(k->parents) || arrlast(k->parents) != n) return;
    (void)arrpop(k->parents);
    if (stay_closes(n)) k->closures--;
    if (n->kind == IRON_NODE_LAMBDA) k->lambdas--;
}

typedef struct { Own *k; int closures, returns; } OwnReturns;

static bool own_returns_visit(Iron_Visitor *v, Iron_Node *n) {
    OwnReturns *r = v->ctx;
    if (is_closure_node(n)) r->closures++;
    if (n->kind == IRON_NODE_RETURN && !r->closures) {
        r->returns++;
        if (!own_value(r->k, ((const Iron_ReturnStmt *)n)->value)) r->k->bad = true;
    }
    /* (`try f()` returns the error.) */
    if (n->kind == IRON_NODE_UNARY && !r->closures && ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_TRY &&
        !own_value(r->k, ((const Iron_UnaryExpr *)n)->operand))
        r->k->bad = true;
    return !r->k->bad;
}

static void own_returns_post(Iron_Visitor *v, Iron_Node *n) {
    if (is_closure_node(n)) ((OwnReturns *)v->ctx)->closures--;
}

/* The function `value`, given for a parameter in `in`, is run by `ran`: each
 * parameter of it has the argument. */
static bool own_run_given(Own *k, const OwnRan *ran, const Iron_Node *value, OwnName in) {
    if (!value) return false;
    if (value->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)value)->resolved_sym;
        /* One more parameter: the calls that give it are met too. */
        if (sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_PARAM) {
            bool known = false;
            if (own_callers(k, sym->decl_node)) return false;
            for (ptrdiff_t g = 0; g < arrlen(k->given); g++) known |= k->given[g].param == sym->decl_node;
            for (ptrdiff_t r = 0; known && r < arrlen(k->ran); r++)
                if (k->ran[r].call == ran->call && k->ran[r].param == sym->decl_node) return true;
            if (known) arrput(k->ran, ((OwnRan){ sym->decl_node, ran->call, ran->at }));
            return known;
        }
    }
    const Iron_FuncDecl *named = own_named_function(k, value);
    const Iron_LambdaExpr *le = value->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)value : NULL;
    if (!named && !le) return false;
    Iron_Node **params = le ? le->params : named->params;
    int count = le ? le->param_count : named->param_count;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)ran->call;
    OwnName body = le ? in : (OwnName){ .body = (const Iron_Node *)named };
    if (count != ce->arg_count) return false;
    for (int p = 0; p < count; p++) {
        if (!ce->args[p] || own_plain(k, own_type(ce->args[p]))) continue;
        if (((const Iron_Param *)params[p])->is_var) return false;
        own_given(k, params[p], ce->args[p], ran->at, false);
        if (!own_name(k, params[p], body)) return false;
    }
    return true;
}

/* A value with no name (`[shared Acc(1)].forEach(f)`): what it is made of, and
 * what is done with it where it is written. */
typedef struct { Own *k; const Iron_Node *value; bool met; } OwnValue;

static bool own_unnamed_visit(Iron_Visitor *v, Iron_Node *n) {
    OwnValue *u = v->ctx;
    if (u->met || u->k->bad) return false;
    arrput(u->k->parents, (const Iron_Node *)n);
    if (n == u->value) {
        u->met = true;
        if (!own_use(u->k, arrlen(u->k->parents) - 1)) u->k->bad = true;
    }
    if (stay_closes(n)) u->k->closures++;
    return !u->met;
}

static void own_unnamed_post(Iron_Visitor *v, Iron_Node *n) {
    Own *k = ((OwnValue *)v->ctx)->k;
    if (!arrlen(k->parents) || arrlast(k->parents) != n) return;
    (void)arrpop(k->parents);
    if (stay_closes(n)) k->closures--;
}

static bool own_unnamed(Own *k, const Iron_Node *value) {
    OwnValue u = { .k = k, .value = value };
    Iron_Visitor v = { &u, own_unnamed_visit, own_unnamed_post };
    if (own_value(k, value)) iron_ast_walk((Iron_Node *)k->at.body, &v);
    k->closures = 0;
    arrsetlen(k->parents, 0);
    return u.met && !k->bad;
}

/* Reads the names, and what they lead to, until none is left. */
static bool own_all(Own *k) {
    ptrdiff_t given = 0, results = 0;
    for (bool more = true; more && !k->bad;) {
        more = false;
        for (ptrdiff_t i = 0; !k->bad && i < arrlen(k->names); i++) {
            const Iron_Node *d = k->names[i].decl;
            if (k->names[i].read) continue;
            more = true;
            k->names[i].read = true;
            k->at = k->names[i];
            /* A parameter the calls on the way do not give is the caller's. */
            bool param = d->kind == IRON_NODE_PARAM || d->kind == IRON_NODE_METHOD_DECL;
            if (param && own_callers(k, d)) k->bad = true;
            k->closures = k->lambdas = 0;
            arrsetlen(k->parents, 0);
            Iron_Visitor v = { k, own_visit, own_post };
            if (!k->bad) iron_ast_walk((Iron_Node *)k->at.body, &v);
            if (param && !own_given_known(k, d)) k->bad = true;
        }
        for (; !k->bad && results < arrlen(k->results); results++) {
            more = true;
            k->at = (OwnName){ .body = k->results[results] };
            OwnReturns r = { .k = k };
            Iron_Visitor v = { &r, own_returns_visit, own_returns_post };
            iron_ast_walk((Iron_Node *)k->at.body, &v);
            if (!r.returns) k->bad = true;
        }
        for (ptrdiff_t r = 0; !k->bad && r < arrlen(k->ran); r++) {
            OwnRan ran = k->ran[r];
            ptrdiff_t before = arrlen(k->names) + arrlen(k->given) + arrlen(k->ran);
            bool known = false;
            for (ptrdiff_t g = 0; !k->bad && g < arrlen(k->given); g++) {
                Given f = k->given[g];
                if (f.param != ran.param) continue;
                known = true;
                if (!own_run_given(k, &ran, f.value, f.in)) k->bad = true;
            }
            if (!known || own_callers(k, ran.param)) k->bad = true;
            more |= before != arrlen(k->names) + arrlen(k->given) + arrlen(k->ran);
        }
        /* The values of the parameters that are names, in the end. */
        for (given = 0; !k->bad && given < arrlen(k->given); given++) {
            Given g = k->given[given];
            bool named = false;
            for (ptrdiff_t i = 0; !named && i < arrlen(k->names); i++) named = k->names[i].decl == g.param;
            if (!named || g.made) continue;
            k->at = g.in;
            ptrdiff_t before = arrlen(k->names) + arrlen(k->given) + arrlen(k->results);
            if (!own_value(k, g.value)) k->bad = true;
            more |= before != arrlen(k->names) + arrlen(k->given) + arrlen(k->results);
        }
    }
    return !k->bad;
}

bool iron_borrow_reach_stays(Iron_BorrowFunc *fn, Iron_Program *program,
                             const Iron_BorrowSummaries *summaries, Iron_Arena *arena, const Iron_Symbol *sym,
                             const Iron_Node *value, const void *object, const Iron_Node *spawn,
                             Iron_Node *const *beside) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!fn || !fn->decl) return false;
    if (sym ? !own_followed(d) || d->kind == IRON_NODE_PARAM || d->kind == IRON_NODE_METHOD_DECL : !value) return false;
    Ctx c = { .fn = fn, .program = program, .summaries = summaries, .arena = arena };
    Stay time = { .c = &c, .spawn = spawn };
    for (ptrdiff_t i = 0; i < arrlen(beside); i++) hmput(time.beside, (const Iron_Node *)beside[i], 1);
    bool stays = false;
    /* A name that outlives the turn that starts the task: a use after the
     * task is one before the next. */
    for (int turn = spawn ? 1 : 0; turn >= 0; turn--) {
        time.fresh_turn = turn;
        Own k = { .c = &c, .time = &time, .want = object ? type_name_of(object) : NULL };
        k.at = (OwnName){ .body = fn->decl, .own = true };
        stays = (sym ? own_name(&k, d, k.at) : own_unnamed(&k, value)) && own_all(&k);
        bool again = k.again;
        arrfree(k.names);
        arrfree(k.given);
        arrfree(k.ran);
        arrfree(k.results);
        arrfree(k.blocks);
        arrfree(k.parents);
        if (!again) break;
        stays = false;
    }
    hmfree(time.beside);
    ctx_release(&c);
    return stays;
}

static bool block_leaves_task(const Ctx *c, const Iron_Node *block) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, block);
    return !s || s->detaches;
}

/* Does the end or a copy of a value of the type leave a task running? What
 * the value reaches is then that task's too, whatever else is done to it. */
static bool leaves_task(Ctx *c, const Iron_Type *t) {
    const Iron_Node **blocks = iron_borrow_runs_any(c->summaries) ? iron_borrow_operand_blocks_of(t) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) {
        if (iron_borrow_operand_ends(t, blocks[i]) && block_leaves_task(c, blocks[i])) return true;
    }
    return false;
}

/* A local that holds a new value, built from nothing but new objects, and
 * every use of which keeps what it reaches where it is: the objects
 * reached through it (its fields, its elements, what a method called on it
 * writes) are reached through nothing else (#1324). `start` is the one
 * task that may use it beside the body that declares it. */
static bool find_deep_root(Ctx *c, const Iron_Symbol *sym, const Iron_Node *start, bool tasks) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    const Iron_Node *init = NULL;
    if (!d) return false;
    if (d->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count) return false;
        init = vd->init;
    } else if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        if (vd->is_global) return false;
        init = vd->init;
    } else {
        return false;
    }
    if (!init || !fresh_in(c, init, 0, true)) return false;
    if (!tasks && leaves_task(c, sym->type ? sym->type : ((const Iron_ExprNode *)init)->resolved_type)) return false;
    Confine k = { .c = c, .decl = d, .start = start, .deep = true, .tasks = tasks };
    Iron_Visitor v = { &k, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(k.parents);
    arrfree(k.closures);
    return k.homed && !k.escapes;
}

/* `tasks` goes with the name own_root asks about, and only with it. */
static bool deep_root(Ctx *c, const Iron_Symbol *sym, const Iron_Node *start, bool tasks) {
    struct RootKey key = { sym, start, c->own_name };
    ptrdiff_t at = hmgeti(c->roots, key);
    if (at >= 0) return c->roots[at].value != 0;
    bool root = find_deep_root(c, sym, start, tasks);
    hmput(c->roots, key, root ? 1 : 0);
    return root;
}

static bool private_root(Ctx *c, const Iron_Symbol *sym, const Iron_Node *start) {
    return deep_root(c, sym, start, false);
}

/* The same for the objects named `name`, for a value whose methods may
 * leave tasks running (a service with a `start()`): those it reaches are
 * reached through it and through the tasks its own methods started, and
 * through nothing else. What cannot hold such an object may be shared: a
 * channel of numbers, a lock around a counter. */
static bool own_root(Ctx *c, const Iron_Symbol *sym, const char *name) {
    const char *outer = c->own_name;
    c->own_name = name;
    bool own = deep_root(c, sym, NULL, true);
    c->own_name = outer;
    return own;
}

/* The local at the root of the value `v` an object is reached from (`a`,
 * `a.f`, `a[i]`), when it is a private_root. */
static bool reached_privately(Ctx *c, const Iron_Node *v, const Iron_Node *start) {
    const Iron_Ident *id = v ? place_root(v) : NULL;
    return id && id->resolved_sym && private_root(c, id->resolved_sym, start);
}

/* A `val` of the task holding a new object that it keeps to itself or
 * hands over on a channel (check_send reports a use after the send): no
 * other thread reaches it while the task does (#1268). */
static bool task_local_private(Ctx *c, const Iron_Node *d) {
    if (!d || d->kind != IRON_NODE_VAL_DECL) return false;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
    if (vd->is_global || vd->binding_count || !vd->init || !fresh_value(c, vd->init))
        return false;
    Confine k = { .c = c, .decl = d, .sends = true };
    Iron_Visitor v = { &k, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(k.parents);
    arrfree(k.closures);
    return k.homed && !k.escapes;
}

/* The same for a `val` of one turn of a parallel `for`, which a task or a
 * parallel `for` the turn starts may use too: the object is made by the
 * turn, and whatever those do with it, no other turn reaches it (#1830).
 * How the turn and its own tasks share it is for the checks of those
 * tasks. */
static bool turn_local_private(Ctx *c, const Iron_Node *d) {
    if (!d || d->kind != IRON_NODE_VAL_DECL) return false;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
    if (vd->is_global || vd->binding_count || !vd->init || !fresh_value(c, vd->init))
        return false;
    Confine k = { .c = c, .decl = d, .sends = true, .nested = true };
    Iron_Visitor v = { &k, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(k.parents);
    arrfree(k.closures);
    return k.homed && !k.escapes;
}

/* `l.lock()`, `l.write()`, `l.read()`: the lock `l` (lock_place). */
static const Iron_Node *locked_by(Ctx *c, const Iron_Node *g, bool *read_guard) {
    if (!g || g->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)g;
    if (!mc->method || mc->arg_count != 0) return NULL;
    bool read = strcmp(mc->method, "read") == 0;
    if (!read && strcmp(mc->method, "lock") != 0 && strcmp(mc->method, "write") != 0) return NULL;
    const Iron_Node *l = lock_place(c, mc->object);
    if (l) *read_guard = read;
    return l;
}

/* The lock of the guard `v` that a call is given: a local `val` made by
 * `l.lock()`, or that call itself. The guard is held until the callee, or
 * whoever it leaves it to, lets go of it. */
static const Iron_Node *guard_of(Ctx *c, const Iron_Node *v) {
    bool read = false;
    v = handed_handle(v);
    const Iron_Node *d = v && v->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(v).decl : NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global &&
        !((const Iron_ValDecl *)d)->binding_count)
        v = ((const Iron_ValDecl *)d)->init;
    return locked_by(c, v, &read);
}

typedef struct {
    const Iron_Node *decl;
    bool bad;
} GuardUses;

static bool guard_uses_visit(Iron_Visitor *v, Iron_Node *n);

/* The arguments of a call: one that is the guard itself is lent. */
static void guard_lent_visit(Iron_Visitor *v, Iron_Node *const *args, int count) {
    const GuardUses *g = v->ctx;
    for (int i = 0; i < count; i++)
        if (args[i] && (args[i]->kind != IRON_NODE_IDENT || is_var_argument(args[i]) ||
                        iron_flow_ident_binding(args[i]).decl != g->decl))
            iron_ast_walk(args[i], v);
}

static bool guard_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    GuardUses *g = v->ctx;
    if (g->bad) return false;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        if (mc->object && iron_flow_ident_binding(mc->object).decl == g->decl && mc->method &&
            (strcmp(mc->method, "get") == 0 || strcmp(mc->method, "set") == 0)) {
            for (int i = 0; i < mc->arg_count; i++) iron_ast_walk(mc->args[i], v);
            return false;
        }
    }
    /* Lent to a function, it is held when the call returns: only `take()`
     * hands a guard on. */
    if (n->kind == IRON_NODE_CALL && !((const Iron_CallExpr *)n)->desugared) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        iron_ast_walk(ce->callee, v);
        guard_lent_visit(v, ce->args, ce->arg_count);
        return false;
    }
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        iron_ast_walk(mc->object, v);
        guard_lent_visit(v, mc->args, mc->arg_count);
        return false;
    }
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == g->decl) g->bad = true;
    return !g->bad;
}

/* The lock whose guard is held while the handle `x` is used (#1296):
 *
 *   - `l.lock().get()` used as it is: the guard lives through the full
 *     expression (manual 7.3);
 *   - `g.get()`, or a local `val x = g.get()`, where `g` is a local `val`
 *     made by `l.lock()` (or `write()`, `read()`) and used only by `get()`
 *     and `set()` or lent to a call, so that it releases the lock when it leaves scope, after
 *     everything `x` does; `x` then is used only in ways that keep the
 *     handle to itself (use_confined), so it ends before the guard does.
 *
 * `l` must name one lock wherever it is written (lock_place). Two accesses
 * under guards of one lock are ordered by it, whatever object it holds. An
 * access under a guard is not of a known object: a handle to the object
 * in the lock may also be held outside it (`Mutex(cell)` with `cell` used
 * again, or a handle taken out with `get()` and kept). */
static const Iron_Node *guard_lock(Ctx *c, const Iron_Node *x, bool *read_guard) {
    return locked_by(c, guard_taken(c, x), read_guard);
}

/* `l.lock()`, for such an `x`; `l` need not have a name. */
static const Iron_Node *guard_taken(Ctx *c, const Iron_Node *x) {
    if (!x) return NULL;
    bool direct = x->kind == IRON_NODE_METHOD_CALL;
    if (x->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = iron_flow_ident_binding(x).decl;
        if (!d || d->kind != IRON_NODE_VAL_DECL) return NULL;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count || !vd->init) return NULL;
        x = vd->init;
        if (x->kind != IRON_NODE_METHOD_CALL) return NULL;
        Confine k = { .c = c, .decl = d };
        Iron_Visitor v = { &k, confine_visit, confine_post };
        iron_ast_walk((Iron_Node *)c->fn->decl, &v);
        arrfree(k.parents);
        arrfree(k.closures);
        if (!k.homed || k.escapes) return NULL;
    } else if (!direct) {
        return NULL;
    }
    const Iron_MethodCallExpr *get = (const Iron_MethodCallExpr *)x;
    if (!get->method || strcmp(get->method, "get") != 0 || get->arg_count != 0 || !get->object)
        return NULL;
    const Iron_Node *g = get->object;
    if (g->kind == IRON_NODE_METHOD_CALL) return direct ? g : NULL;
    const Iron_Node *gd = g->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(g).decl : NULL;
    if (!gd || gd->kind != IRON_NODE_VAL_DECL) return NULL;
    const Iron_ValDecl *gv = (const Iron_ValDecl *)gd;
    if (gv->is_global || gv->binding_count) return NULL;
    GuardUses gu = { gd, false };
    Iron_Visitor v = { &gu, guard_uses_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    return gu.bad ? NULL : gv->init;
}

/* The lock under whose guard an object is reached from the value `v`:
 * `g.get().f`, `g.get()[i]`, `x.f` with `val x = g.get()`. Everything
 * reached from what a guard hands out is reached under that guard, since
 * the guard rule lets none of it outlive the guard (#1324). */
static const Iron_Node *reach_lock(Ctx *c, const Iron_Node *v, bool *read_guard) {
    while (v && (v->kind == IRON_NODE_FIELD_ACCESS || v->kind == IRON_NODE_INDEX))
        v = v->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)v)->object
                                              : ((const Iron_IndexExpr *)v)->object;
    return v ? guard_lock(c, v, read_guard) : NULL;
}

/* Is it reached under a guard that holds the lock of the object `type`
 * (CallAccess.alone)? */
static bool guard_alone(Ctx *c, const Iron_Node *v, const void *type, bool write) {
    while (v && (v->kind == IRON_NODE_FIELD_ACCESS || v->kind == IRON_NODE_INDEX))
        v = v->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)v)->object
                                              : ((const Iron_IndexExpr *)v)->object;
    const Iron_Node *g = v ? guard_taken(c, v) : NULL;
    if (!g || g->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_Type *t = ((const Iron_ExprNode *)g)->resolved_type;
    if (!is_guard(t) || (write && is_named_object(t, "RWReadGuard"))) return false;
    return keeps_under(t, type);
}

/* ── An object in one lock (#3700) ───────────────────────────────────────────
 *
 * Eight caches, each behind a `Mutex` of its own, in one engine that many
 * tasks use: a call reaches a cache under one of the locks and nothing says
 * which. It need not: when no object of the type is in two locks, two calls
 * that meet at one object hold the one lock it is in.
 *
 * The program says so when every value it puts in a lock (`Mutex(e)`,
 * `RWLock(e)`, `g.set(e)`), of a type that leads to such an object, is new at
 * every depth and has no other name: it is made there, or by a local that is
 * named nowhere else, or by one named only while the guard it is put in
 * with is held. An `init` that puts its parameter in a lock is asked about
 * where it is called. What a guard hands out goes into no other lock: the
 * guard rule keeps it where it is. The result cache keys on the answer
 * (iron_borrow_hidden_reach_hash). */
typedef struct { const Iron_Node *init, *param; } GivenLock;

typedef struct {
    Ctx              *c;        /* of the program: the answer is kept there */
    Ctx               k;        /* of the declaration being read */
    GivenLock        *given;    /* stb_ds: parameters an `init` puts in a lock */
    ptrdiff_t         from;     /* those not asked about yet; -1 when the stores are read */
} LockStores;

static bool type_generic(const Iron_Type *t, int depth) {
    if (!t || depth > 16) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_GENERIC_PARAM: return true;
        case IRON_TYPE_RC:       return type_generic(t->rc.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:  return type_generic(t->weak_rc.inner, depth + 1);
        case IRON_TYPE_NULLABLE: return type_generic(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:    return type_generic(t->array.elem, depth + 1);
        case IRON_TYPE_PTR:      return type_generic(t->ptr.pointee, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (type_generic(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            for (int i = 0; i < t->enu.type_arg_count; i++)
                if (type_generic(t->enu.type_args[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT:
            return (t->object.elem && type_generic(t->object.elem, depth + 1)) ||
                   (t->object.elem2 && type_generic(t->object.elem2, depth + 1)) ||
                   (t->object.decl && t->object.decl->generic_param_count > 0 && !t->object.elem);
        default: return false;
    }
}

/* Another name, or another lock, may lead to what a value of the type does. */
static void stores_mixed(LockStores *s, const Iron_Type *t, bool set) {
    if (type_generic(t, 0)) { s->c->mixed_any = true; return; }
    const void **seen = NULL, **types = NULL;
    reach_types_in(t, &types, &seen, LOCKS_ALL, 0);
    for (ptrdiff_t i = 0; i < arrlen(types); i++) {
        if (!in_types(s->c->mixed, types[i])) arrput(s->c->mixed, types[i]);
        MixedAt at = { types[i], s->k.fn->decl, set };
        bool had = false;
        for (ptrdiff_t k = 0; !had && k < arrlen(s->c->mixed_at); k++)
            had = s->c->mixed_at[k].type == at.type && s->c->mixed_at[k].decl == at.decl && s->c->mixed_at[k].set == set;
        if (!had) arrput(s->c->mixed_at, at);
    }
    arrfree(types);
    arrfree(seen);
}

/* The guard `g` of `g.set(x)` is held as long as the local `x` lives: a
 * local `val` that nothing hands on, and `x` is declared in its scope. */
typedef struct {
    const Iron_Node  *guard, *local;
    const Iron_Node **open;       /* stb_ds: the blocks around the node */
    const Iron_Node  *in;         /* the block `guard` is declared in */
    bool              inside;
} HeldScope;

static bool held_scope_visit(Iron_Visitor *v, Iron_Node *n) {
    HeldScope *h = v->ctx;
    if (n == h->guard) h->in = arrlen(h->open) ? arrlast(h->open) : NULL;
    if (n == h->local && h->in)
        for (ptrdiff_t i = 0; i < arrlen(h->open); i++) h->inside |= h->open[i] == h->in;
    if (n->kind == IRON_NODE_BLOCK || is_closure_node(n)) arrput(h->open, (const Iron_Node *)n);
    return true;
}

static void held_scope_post(Iron_Visitor *v, Iron_Node *n) {
    HeldScope *h = v->ctx;
    if (arrlen(h->open) && arrlast(h->open) == n) (void)arrpop(h->open);
}

static bool guard_holds_deep(const Iron_Type *t);

static bool named_while_held(Ctx *c, const Iron_Node *set, const Iron_Node *x) {
    const Iron_Node *g = ((const Iron_MethodCallExpr *)set)->object;
    const Iron_Node *gd = g && g->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(g).decl : NULL;
    const Iron_Node *d = x->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(x).decl : NULL;
    if (!gd || gd->kind != IRON_NODE_VAL_DECL || !d || d->kind != IRON_NODE_VAL_DECL) return false;
    const Iron_ValDecl *gv = (const Iron_ValDecl *)gd, *vd = (const Iron_ValDecl *)d;
    if (gv->is_global || gv->binding_count || vd->is_global || vd->binding_count) return false;
    if (!fresh_in(c, vd->init, 0, true)) return false;
    GuardUses gu = { gd, false };
    Iron_Visitor uv = { &gu, guard_uses_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &uv);
    if (gu.bad) return false;
    HeldScope h = { .guard = gd, .local = d };
    Iron_Visitor hv = { &h, held_scope_visit, held_scope_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &hv);
    arrfree(h.open);
    if (!h.inside) return false;
    Confine k = { .c = c, .decl = d, .start = set, .deep = guard_holds_deep(((const Iron_ExprNode *)x)->resolved_type) };
    Iron_Visitor v = { &k, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(k.parents);
    arrfree(k.closures);
    return k.homed && !k.escapes;
}

/* The local `val` that `x` names is named in no other way than to build the
 * new object it holds, before `x` hands it over: every other use comes first,
 * runs then (no closure, task or `defer`), and leaves the object where it is. */
typedef struct {
    OneUse           one;
    const Iron_Node *x;
    bool             met, bad;
} NamedBefore;

static bool named_before_visit(Iron_Visitor *v, Iron_Node *n) {
    NamedBefore *b = v->ctx;
    OneUse *u = &b->one;
    int uses = u->uses;
    Iron_Visitor one = { u, one_use_visit, NULL };
    one_use_visit(&one, n);
    if (u->uses == uses) return !b->bad;
    if (n == b->x) {
        b->met = true;
        b->bad |= u->use_nest != u->decl_nest;
        return !b->bad;
    }
    if (b->met) b->bad = true;
    for (ptrdiff_t i = arrlen(u->nest) - 1; !b->bad && i >= 0 && u->nest[i] != u->decl_nest; i--)
        b->bad = u->nest[i]->kind != IRON_NODE_WHILE && u->nest[i]->kind != IRON_NODE_FOR;
    return !b->bad;
}

static void named_before_post(Iron_Visitor *v, Iron_Node *n) {
    Iron_Visitor one = { &((NamedBefore *)v->ctx)->one, NULL, one_use_post };
    one_use_post(&one, n);
}

static bool named_before(Ctx *c, const Iron_Node *x) {
    const Iron_Node *d = x->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(x).decl : NULL;
    if (!d || d->kind != IRON_NODE_VAL_DECL) return false;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
    if (vd->is_global || vd->binding_count || !fresh_in(c, vd->init, 0, true)) return false;
    NamedBefore b = { .one = { .decl = d }, .x = x };
    Iron_Visitor bv = { &b, named_before_visit, named_before_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &bv);
    arrfree(b.one.nest);
    if (!b.one.declared || !b.met || b.bad) return false;
    Confine k = { .c = c, .decl = d, .handed = x, .deep = guard_holds_deep(((const Iron_ExprNode *)x)->resolved_type) };
    Iron_Visitor v = { &k, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(k.parents);
    arrfree(k.closures);
    return k.homed && !k.escapes;
}

/* The parameter of the `init` being read that `x` names, when nothing else
 * in it does; NULL for anything else. */
static const Iron_Node *only_param(Ctx *c, const Iron_Node *x) {
    const Iron_Node *fn = c->fn->decl;
    const Iron_Node *d = x->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(x).decl : NULL;
    if (!d || d->kind != IRON_NODE_PARAM || fn->kind != IRON_NODE_METHOD_DECL) return NULL;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)fn;
    if (!md->is_init || ((const Iron_Param *)d)->is_var) return NULL;
    OneUse u = { .decl = d };
    Iron_Visitor v = { &u, one_use_visit, one_use_post };
    iron_ast_walk((Iron_Node *)fn, &v);
    arrfree(u.nest);
    if (u.uses != 1 || u.use != x || u.use_nest) return NULL;
    for (int i = 0; i < md->param_count; i++)
        if (md->params[i] == d) return d;
    return NULL;
}

/* `e` goes into a lock of the type `lock` (NULL: into the one an `init`
 * makes), with `set` when a guard puts it there. */
static void stores_value(LockStores *s, const Iron_Node *e, const Iron_Type *lock, const Iron_Node *set) {
    const Iron_Type *t = e ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
    if (t && type_inert(t)) return;
    if (t && fresh_in(&s->k, e, 0, true)) return;
    if (t && set && named_while_held(&s->k, set, e)) return;
    if (t && named_before(&s->k, e)) return;
    const Iron_Node *at = t ? only_param(&s->k, e) : NULL;
    if (at) {
        for (ptrdiff_t i = 0; i < arrlen(s->given); i++)
            if (s->given[i].init == s->k.fn->decl && s->given[i].param == at) return;
        arrput(s->given, ((GivenLock){ s->k.fn->decl, at }));
        return;
    }
    if (!t) { s->c->mixed_any = true; return; }
    stores_mixed(s, t, set != NULL);
    if (lock) stores_mixed(s, lock, set != NULL);
}

static bool lock_stores_visit(Iron_Visitor *v, Iron_Node *n) {
    LockStores *s = v->ctx;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CONSTRUCT) return true;
    Iron_Node **args = n->kind == IRON_NODE_CALL          ? ((const Iron_CallExpr *)n)->args
                       : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->args
                                                          : ((const Iron_ConstructExpr *)n)->args;
    int argc = n->kind == IRON_NODE_CALL          ? ((const Iron_CallExpr *)n)->arg_count
               : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->arg_count
                                                  : ((const Iron_ConstructExpr *)n)->arg_count;
    const Iron_Node *d = iron_borrow_call_target(s->k.summaries, n);
    if (s->from >= 0) {
        for (ptrdiff_t i = s->from; d && i < arrlen(s->given); i++) {
            if (s->given[i].init != d) continue;
            const Iron_Type *made = ((const Iron_ExprNode *)n)->resolved_type;
            CallArgs ca = call_args(s->k.summaries, n);
            int at = 0;
            while (at < argc && at < ca.count && ca.params[at] != s->given[i].param) at++;
            if (n->kind == IRON_NODE_METHOD_CALL || at >= argc || at >= ca.count) s->c->mixed_any = true;
            else stores_value(s, args[at], made, NULL);
        }
        return true;
    }
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    if (is_named_object(t, "Mutex") || is_named_object(t, "RWLock")) {
        /* (A function of the program that gives a lock back made it in its body.) */
        const char *of = d && d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->type_name : NULL;
        bool own = d && !(of && (strcmp(of, "Mutex") == 0 || strcmp(of, "RWLock") == 0));
        const Iron_Node *callee = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : NULL;
        const Iron_Symbol *sym = callee && callee->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
        const Iron_Type *ct = callee ? ((const Iron_ExprNode *)callee)->resolved_type : NULL;
        /* (So did a function that a value holds.) */
        bool value = ct && ct->kind == IRON_TYPE_FUNC && !(sym && sym->sym_kind == IRON_SYM_TYPE);
        /* Anything else makes one, however it is spelled (`Mutex[T](v)`), or
         * hands on the one it is given (`take(m)`). */
        for (int i = 0; !own && !value && i < argc; i++) {
            const Iron_Type *at = args[i] ? ((const Iron_ExprNode *)args[i])->resolved_type : NULL;
            if (!at || !iron_type_equals(at, t)) stores_value(s, args[i], t, NULL);
        }
        return true;
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return true;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    const Iron_Type *g = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (is_guard(g))
        for (int i = 0; i < argc; i++) stores_value(s, args[i], g, n);
    return true;
}

static void lock_stores_read(LockStores *s) {
    const Iron_Program *program = s->c->program;
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total && !s->c->mixed_any; i++) {
        if (!program->decls[i]) continue;
        Iron_BorrowFunc fn;
        memset(&fn, 0, sizeof(fn));
        fn.decl = program->decls[i];
        s->k = (Ctx){ .fn = &fn, .program = s->c->program, .summaries = s->c->summaries, .cancel = s->c->cancel };
        Iron_Visitor v = { s, lock_stores_visit, NULL };
        iron_ast_walk(program->decls[i], &v);
        ctx_release(&s->k);
    }
}

static void lock_stores(Ctx *c) {
    if (c->mixed_built) return;
    c->mixed_built = true;
    if (!c->program) { c->mixed_any = true; return; }
    LockStores s = { .c = c, .from = -1 };
    lock_stores_read(&s);
    for (ptrdiff_t next = 0; next < arrlen(s.given) && !c->mixed_any;) {
        s.from = next;
        next = arrlen(s.given);
        lock_stores_read(&s);
    }
    arrfree(s.given);
}

/* Is no object of the type in two locks, or in one and named outside it? */
static bool lone_object(Ctx *c, const void *type) {
    lock_stores(c);
    return !c->mixed_any && !in_types(c->mixed, type);
}

/* May the value the local `root` holds, made by this function and reached
 * through nothing else, have one object of the type in two locks, or in one
 * and beside it? What puts an object there is what makes the value (its
 * `init`, a function that gives it a part), what the value is given to, or
 * the function itself; a lock that other code makes has no part in it. */
typedef struct {
    Ctx              *c;
    const Iron_Node  *root;
    const Iron_Symbol *sym;
    const Iron_Node **seen;       /* stb_ds: declarations read */
    bool              inside;     /* in what makes the value or is given it */
    bool              unknown, assigned;
} Makes;

static bool makes_visit(Iron_Visitor *v, Iron_Node *n);

static void makes_read(Makes *m, const Iron_Node *n, bool inside) {
    bool was = m->inside;
    m->inside = inside;
    Iron_Visitor v = { m, makes_visit, NULL };
    if (n && !m->unknown) iron_ast_walk((Iron_Node *)n, &v);
    m->inside = was;
}

static bool makes_seen(Makes *m, const Iron_Node *d) {
    for (ptrdiff_t i = 0; i < arrlen(m->seen); i++)
        if (m->seen[i] == d) return true;
    arrput(m->seen, d);
    return false;
}

static bool is_root(const Makes *m, const Iron_Node *n) {
    const Iron_Ident *id = n ? place_root(n) : NULL;
    return id && iron_flow_ident_binding((const Iron_Node *)id).decl == m->root;
}

/* Does a value of the type lead to no object, in a lock or not? */
static bool no_objects(const Iron_Type *t) {
    if (!t || type_hides(t, 0)) return !t;
    const void **seen = NULL, **types = NULL;
    reach_types_in(t, &types, &seen, LOCKS_ALL, 0);
    bool none = !arrlen(types);
    arrfree(types);
    arrfree(seen);
    return none;
}

/* A lock, a guard, a channel or an atomic, or a handle to one, a map or a
 * set: their methods, and those of a list, do what the walk of the stores
 * knows (lock_stores_visit). */
static bool own_methods(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    t = through_sync_handle(t);
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    return iron_sync_type(t) || is_guard(t) || is_named_object(t, "Map") || is_named_object(t, "Set");
}

/* A call whose body is not in view: does it leave the objects the program
 * holds where they are? Nothing it is given or gives back leads to one. */
static bool call_inert(const Iron_Node *n) {
    const Iron_Type *made = ((const Iron_ExprNode *)n)->resolved_type;
    if (n->kind != IRON_NODE_METHOD_CALL && iron_sync_type(made)) return true;
    Iron_Node **args = n->kind == IRON_NODE_CALL          ? ((const Iron_CallExpr *)n)->args
                       : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->args
                                                          : ((const Iron_ConstructExpr *)n)->args;
    int argc = n->kind == IRON_NODE_CALL          ? ((const Iron_CallExpr *)n)->arg_count
               : n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->arg_count
                                                  : ((const Iron_ConstructExpr *)n)->arg_count;
    const Iron_Node *o = n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->object : NULL;
    const Iron_Symbol *os = o && o->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)o)->resolved_sym : NULL;
    /* (A lambda written here is read with the code around it.) */
    bool list = o && ((const Iron_ExprNode *)o)->resolved_type && ((const Iron_ExprNode *)o)->resolved_type->kind == IRON_TYPE_ARRAY;
    if (list || (o && own_methods(((const Iron_ExprNode *)o)->resolved_type))) {
        for (int i = 0; i < argc; i++) {
            const Iron_Type *at = args[i] ? ((const Iron_ExprNode *)args[i])->resolved_type : NULL;
            if (!at || (at->kind == IRON_TYPE_FUNC && args[i]->kind != IRON_NODE_LAMBDA)) return false;
        }
        return true;
    }
    bool quiet = no_objects(made) &&
                 (!o || (os && os->sym_kind == IRON_SYM_TYPE) || no_objects(((const Iron_ExprNode *)o)->resolved_type));
    for (int i = 0; quiet && i < argc; i++) quiet = args[i] && no_objects(((const Iron_ExprNode *)args[i])->resolved_type);
    return quiet;
}

static bool makes_visit(Iron_Visitor *v, Iron_Node *n) {
    Makes *m = v->ctx;
    if (m->unknown) return false;
    if (m->root && n->kind == IRON_NODE_ASSIGN && is_root(m, ((const Iron_AssignStmt *)n)->target)) m->assigned = true;
    if (m->inside && n->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = iron_flow_ident_binding(n).decl;
        const Iron_Node *init = d && d->kind == IRON_NODE_VAL_DECL   ? ((const Iron_ValDecl *)d)->init
                                : d && d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
        if (init && !makes_seen(m, d)) makes_read(m, init, true);
        return !m->unknown;
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CONSTRUCT) return true;
    if (!m->inside && !(m->sym && names_symbol(n, m->sym))) return true;
    const Iron_Node *d = iron_borrow_call_target(m->c->summaries, n), *held = NULL;
    const Iron_Node *body = !d ? NULL
                            : d->kind == IRON_NODE_FUNC_DECL   ? ((const Iron_FuncDecl *)d)->body
                            : d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body : NULL;
    const Iron_Node *o = n->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)n)->object : NULL;
    const Iron_Type *ot = o ? ((const Iron_ExprNode *)o)->resolved_type : NULL;
    if (ot && ot->kind == IRON_TYPE_NULLABLE) ot = ot->nullable.inner;
    if (ot && ot->kind == IRON_TYPE_RC) ot = ot->rc.inner;
    if (ot && ot->kind == IRON_TYPE_INTERFACE && ((const Iron_MethodCallExpr *)n)->method && m->c->program) {
        /* Of an interface: what every type of the program does for it. */
        const Iron_Program *p = m->c->program;
        for (int i = 0; i < p->decl_count + p->prelude_decl_count; i++) {
            const Iron_MethodDecl *md = (const Iron_MethodDecl *)p->decls[i];
            if (!md || md->kind != IRON_NODE_METHOD_DECL || !md->method_name ||
                strcmp(md->method_name, ((const Iron_MethodCallExpr *)n)->method) != 0 || makes_seen(m, (const Iron_Node *)md))
                continue;
            if (!md->body || iron_borrow_decl_is_foreign((const Iron_Node *)md)) m->unknown = !call_inert(n);
            else makes_read(m, md->body, true);
            if (m->unknown) return false;
        }
        if (body && !makes_seen(m, d)) makes_read(m, body, true);
        return !m->unknown;
    }
    if (d ? (!body || iron_borrow_decl_is_foreign(d)) && !call_inert(n)
          : iron_borrow_value_call(m->c->summaries, n, &held))
        m->unknown = true;
    else if (body && !iron_borrow_decl_is_foreign(d) && !makes_seen(m, d)) makes_read(m, body, true);
    return !m->unknown;
}

/* Is one of the places that put such an object of the type in a lock in the
 * code that was read? `here`: the function being checked is one of them. */
static bool makes_mixes(const Makes *m, const void *type, bool here) {
    const Ctx *c = m->c;
    bool mixes = m->unknown;
    for (ptrdiff_t i = 0; !mixes && i < arrlen(c->mixed_at); i++) {
        const MixedAt *at = &c->mixed_at[i];
        if (at->type != type) continue;
        if (at->decl == c->fn->decl) mixes = here || (m->root && (at->set || m->assigned));
        /* (A copy or an end of a part runs a block no call names.) */
        else if (at->decl->kind == IRON_NODE_METHOD_DECL &&
                 (((const Iron_MethodDecl *)at->decl)->is_copy || ((const Iron_MethodDecl *)at->decl)->is_drop))
            mixes = true;
        for (ptrdiff_t k = 0; !mixes && k < arrlen(m->seen); k++) mixes = m->seen[k] == at->decl;
    }
    return mixes;
}

static bool construction_mixes(Ctx *c, const Iron_Symbol *root, const void *type) {
    if (lone_object(c, type)) return false;
    const Iron_Node *d = root->decl_node;
    if (c->mixed_any || !d || d->kind != IRON_NODE_VAL_DECL || !((const Iron_ValDecl *)d)->init || !c->fn) return true;
    Makes m = { .c = c, .root = d, .sym = root };
    makes_read(&m, ((const Iron_ValDecl *)d)->init, true);
    makes_read(&m, c->fn->decl, false);
    bool mixes = makes_mixes(&m, type, false);
    arrfree(m.seen);
    return mixes;
}

/* May what a call of `d` runs put an object of the type in a lock and use
 * it beside the lock too? */
static bool callee_mixes(Ctx *c, const Iron_Node *d, const void *type) {
    if (lone_object(c, type)) return false;
    const Iron_Node *body = d->kind == IRON_NODE_FUNC_DECL     ? ((const Iron_FuncDecl *)d)->body
                            : d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body : NULL;
    if (c->mixed_any || !body) return true;
    Makes m = { .c = c };
    makes_seen(&m, d);
    makes_read(&m, body, true);
    /* (What an `init` stores is answered for where it is called.) */
    bool mixes = makes_mixes(&m, type, d->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)d)->is_init);
    arrfree(m.seen);
    return mixes;
}

static bool both_alone(Ctx *c, const HolderUse *a, const HolderUse *b) {
    return a->alone && b->alone && a->type && b->type && lone_object(c, a->type) && lone_object(c, b->type);
}

/* Does every way from a value of type `t` to the object lead through a lock
 * that holds it, with nothing behind another lock in that one (only_under)? */
static bool each_lock_alone(const Iron_Type *t, const void *want, const void ***seen, int depth) {
    if (!t || !type_reaches(t, want, LOCKS_ALL)) return true;
    if (depth > 24) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return each_lock_alone(t->nullable.inner, want, seen, depth + 1);
        case IRON_TYPE_RC:       return each_lock_alone(t->rc.inner, want, seen, depth + 1);
        case IRON_TYPE_WEAK_RC:  return each_lock_alone(t->weak_rc.inner, want, seen, depth + 1);
        case IRON_TYPE_ARRAY:    return each_lock_alone(t->array.elem, want, seen, depth + 1);
        case IRON_TYPE_PTR:      return !t->ptr.is_unchecked && each_lock_alone(t->ptr.pointee, want, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (!each_lock_alone(t->tuple.elem_types[i], want, seen, depth + 1)) return false;
            return true;
        case IRON_TYPE_INTERFACE:
        case IRON_TYPE_FUNC: {
            const HeldType *held = held_type(hidden_row_of(t), want);
            return held && held->alone;
        }
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            if (in_types(*seen, t)) return true;
            arrput(*seen, (const void *)t);
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    if (!each_lock_alone(t->enu.variant_payload_types[v][k], want, seen, depth + 1)) return false;
            }
            return true;
        case IRON_TYPE_OBJECT: break;
        default: return false;
    }
    if (is_named_object(t, "Mutex") || is_named_object(t, "RWLock") || is_guard(t)) return keeps_under(t, want);
    const Iron_ObjectDecl *od = t->object.decl;
    if (!od || iron_sync_type(t)) return false;
    if (in_types(*seen, t)) return true;
    arrput(*seen, (const void *)t);
    if (!each_lock_alone(t->object.elem, want, seen, depth + 1) || !each_lock_alone(t->object.elem2, want, seen, depth + 1))
        return false;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && !each_lock_alone(f->resolved_type, want, seen, depth + 1)) return false;
    }
    return true;
}

bool iron_borrow_takes_held(const Iron_Node *n) {
    if (n->kind == IRON_NODE_FOR) {
        const Iron_Node *over = ((const Iron_ForStmt *)n)->iterable;
        const Iron_Type *o = over ? through_sync_handle(((const Iron_ExprNode *)over)->resolved_type) : NULL;
        return iron_sync_type(o) && !type_inert(o->object.elem);
    }
    /* (Only an expression has a type: a `break` is a shorter node.) */
    if (n->kind != IRON_NODE_AWAIT && n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    if (n->kind == IRON_NODE_AWAIT) return !t || !type_inert(t);
    const Iron_Node *o = ((const Iron_MethodCallExpr *)n)->object;
    const Iron_Type *ot = o ? ((const Iron_ExprNode *)o)->resolved_type : NULL;
    if (ot && ot->kind == IRON_TYPE_NULLABLE) ot = ot->nullable.inner;
    if (!iron_sync_type(through_sync_handle(ot)) || is_guard(t) || (t && t->kind == IRON_TYPE_VOID)) return false;
    return !t || !type_inert(t);
}

/* ── Tasks a task leaves behind (#1263) ──────────────────────────────────── */

/* `await t` orders what `t` did, and that includes starting other tasks,
 * not what those do. A task's await ends a window only when its body
 * leaves no task running and hands no handle to another thread:
 *
 *   - every spawn in it (at any depth, in a closure too) has a `val`
 *     handle that is surely awaited in the body it is written in, and
 *     the task of that spawn leaves none either (it is in the walk); a
 *     closure held by a local `val` that is only called is walked at its
 *     calls, so one never called starts nothing (#1264);
 *   - no call in it goes to a function whose summary `detaches`, or
 *     through a function value that may leave one (fn_leaves), and no value it
 *     ends or copies has a block that leaves a task running (#3684);
 *   - nothing it sends on a channel holds a `shared` or `weak` handle,
 *     unless the channel stays in the task (channel_stays_local). */
typedef struct {
    Ctx *c;
    const Iron_Node **closures;   /* stb_ds */
    const Iron_Node **parents;    /* stb_ds */
    const Iron_Node **lambdas;    /* stb_ds: lambda bodies already walked */
    const Iron_Node *entering;    /* the lambda a call of it walks */
    const Iron_Node *task;
    bool unended;
} Leaves;

static bool channel_stays_local(Ctx *c, const Iron_Node *receiver);

typedef struct {
    const Iron_Node *decl;
    int uses, calls;
} CalledOnly;

static bool called_only_visit(Iron_Visitor *v, Iron_Node *n) {
    CalledOnly *k = v->ctx;
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == k->decl) k->uses++;
    if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *callee = ((const Iron_CallExpr *)n)->callee;
        if (callee && callee->kind == IRON_NODE_IDENT && iron_flow_ident_binding(callee).decl == k->decl)
            k->calls++;
    }
    return true;
}

/* A lambda that is the value of a local `val` used only as the callee of
 * calls: its body runs only where it is called, and leaves_visit walks it
 * there (#1264). */
static bool lambda_only_called(Ctx *c, const Iron_Node *lambda, const Iron_Node *parent) {
    if (!parent || parent->kind != IRON_NODE_VAL_DECL) return false;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)parent;
    if (vd->init != lambda || vd->is_global || vd->binding_count) return false;
    CalledOnly k = { parent, 0, 0 };
    Iron_Visitor v = { &k, called_only_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    return k.uses == k.calls;
}

/* Does a value of this type hand a `shared` or `weak` handle to whoever
 * takes it? Also when the handle cannot be seen: an interface value, a
 * closure and a value of a generic type may hold one (#1296). */
static bool sends_handle(const Iron_Type *t, Iron_ThreadPart *part) {
    if (iron_thread_unsafe_type(t, false, false, part))
        return part->kind == IRON_THREAD_PART_RC || part->kind == IRON_THREAD_PART_WEAK;
    return iron_thread_unsafe_type(t, false, true, part) &&
           part->kind != IRON_THREAD_PART_POINTER && part->kind != IRON_THREAD_PART_VIEW;
}

/* Does the send of a callee or a block hand an object that has another name
 * to another thread? */
static bool sends_a_part(const Ctx *c, const Iron_Node *arg, const Iron_Node *channel);
static bool items_lead(const Ctx *c, const Iron_Node *channel, const Iron_Type *to, const void *decl);
static bool channel_stays_here(Ctx *c, const Iron_Node *v);

static bool hands_over(Ctx *c, const CallSend *s) {
    Iron_ThreadPart part;
    return sends_handle(((const Iron_ExprNode *)s->value)->resolved_type, &part) &&
           !channel_stays_here(c, s->channel) && (s->value->kind == IRON_NODE_IDENT || !fresh_in(c, s->value, 0, true));
}

/* The same, of an object that something else than what the task makes for it
 * may name: `val r = shared Acc(1)`, then `put(ch, r)`, hands over its own. */
static bool sent_by_names(Ctx *c, const Iron_Node *send, const Iron_Node *value, const Iron_Node *channel,
                          const Iron_Node ***names);
static bool hands_over_named(Ctx *c, const Iron_Node *n, const CallSend *s) {
    if (!hands_over(c, s)) return false;
    if (s->value->kind == IRON_NODE_IDENT && binding_confined(c, ((const Iron_Ident *)s->value)->resolved_sym, n, true)) return false;
    const Iron_Node **names = NULL;
    bool own = sent_by_names(c, n, s->value, s->channel, &names);
    arrfree(names);
    return !own;
}

static bool callee_hands_over(Ctx *c, const Iron_Node *n) {
    CallSend *sends = NULL;
    call_sends(c, n, &sends);
    bool over = false;
    for (ptrdiff_t i = 0; !over && i < arrlen(sends); i++) over = hands_over_named(c, n, &sends[i]);
    arrsetlen(sends, 0);
    if (!over) global_sends_of(c, n, &sends);
    for (ptrdiff_t i = 0; !over && i < arrlen(sends); i++) over = !channel_stays_here(c, sends[i].channel);
    arrfree(sends);
    return over;
}

static bool leaves_visit(Iron_Visitor *v, Iron_Node *n);
static void leaves_post(Iron_Visitor *v, Iron_Node *n);

static void leaves_walk(Leaves *l, Iron_Node *n) {
    Iron_Visitor v = { l, leaves_visit, leaves_post };
    iron_ast_walk(n, &v);
}

static bool leaves_visit(Iron_Visitor *v, Iron_Node *n) {
    Leaves *l = v->ctx;
    if (l->unended) return false;
    const Iron_Node *parent = arrlen(l->parents) ? arrlast(l->parents) : NULL;
    /* A closure that is never called starts nothing; one only called is
     * walked at each call. */
    if (n->kind == IRON_NODE_LAMBDA && n != l->entering && lambda_only_called(l->c, n, parent))
        return false;
    /* A value it ends or copies whose block leaves one, what it captured
     * included. (The copies a task is given are made by who starts it.) */
    const Iron_BlockRun *runs = runs_of(l->c, n);
    for (ptrdiff_t i = 0; i < arrlen(runs) && !l->unended; i++)
        if (n != l->task || runs[i].when == IRON_RUN_TASK)
            l->unended = block_leaves_task(l->c, iron_borrow_run_block(runs[i].run)) || callee_hands_over(l->c, runs[i].run);
    if (n->kind == IRON_NODE_SPAWN && arrlen(l->closures)) {
        const Iron_SpawnStmt *sp = (const Iron_SpawnStmt *)n;
        const Iron_Node *handle = parent && parent->kind == IRON_NODE_VAL_DECL &&
                                  ((const Iron_ValDecl *)parent)->init == n ? parent : NULL;
        if (!sp->handle_name || !handle ||
            !iron_borrow_task_awaited((Iron_Node *)arrlast(l->closures), n, handle, l->c->cancel))
            l->unended = true;
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
               n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node *d = iron_borrow_call_target(l->c->summaries, n);
        const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(l->c->summaries, d) : NULL;
        if ((s && s->detaches) || callee_hands_over(l->c, n)) l->unended = true;
        if (!d && n->kind == IRON_NODE_CALL) {
            Iron_Node *callee = ((Iron_CallExpr *)n)->callee;
            const Iron_Type *t = callee ? ((Iron_ExprNode *)callee)->resolved_type : NULL;
            const Iron_Symbol *sym = callee && callee->kind == IRON_NODE_IDENT
                                         ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
            /* A function value: a local, a parameter, a field. */
            bool value = callee && (callee->kind != IRON_NODE_IDENT ||
                                    (sym && (sym->sym_kind == IRON_SYM_VARIABLE ||
                                             sym->sym_kind == IRON_SYM_PARAM)));
            if (value && t && t->kind == IRON_TYPE_FUNC) {
                Iron_Node *body = lambda_value(callee);
                bool seen = false;
                for (ptrdiff_t i = 0; body && i < arrlen(l->lambdas); i++) seen |= l->lambdas[i] == body;
                if (!body) l->unended = fn_leaves(l->c->program, l->c->summaries, t);
                else if (!seen) {
                    arrput(l->lambdas, (const Iron_Node *)body);
                    const Iron_Node *outer = l->entering;
                    l->entering = body;
                    leaves_walk(l, body);
                    l->entering = outer;
                }
            }
        }
        if (n->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
            const Iron_Type *recv = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
            Iron_ThreadPart part;
            if (is_named_object(recv, "Channel") && mc->method && iron_channel_sends(mc->method) &&
                mc->arg_count >= 1 && mc->args[0] &&
                sends_handle(((const Iron_ExprNode *)mc->args[0])->resolved_type, &part) &&
                !channel_stays_local(l->c, mc->object))
                l->unended = true;
        }
    }
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) arrput(l->closures, (const Iron_Node *)n);
    arrput(l->parents, (const Iron_Node *)n);
    return !l->unended;
}

static void leaves_post(Iron_Visitor *v, Iron_Node *n) {
    Leaves *l = v->ctx;
    if (arrlen(l->parents) && arrlast(l->parents) == n) (void)arrpop(l->parents);
    if ((n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) && arrlen(l->closures) &&
        arrlast(l->closures) == n)
        (void)arrpop(l->closures);
}

static bool task_unended(Ctx *c, const Iron_Node *task) {
    if (!task || task->kind != IRON_NODE_SPAWN) return false;
    ptrdiff_t at = hmgeti(c->unended, task);
    if (at >= 0) return c->unended[at].value != 0;
    Leaves l = { .c = c, .task = task };
    leaves_walk(&l, (Iron_Node *)task);
    arrfree(l.closures);
    arrfree(l.parents);
    arrfree(l.lambdas);
    hmput(c->unended, task, l.unended ? 1 : 0);
    return l.unended;
}

typedef struct {
    Ctx *c;
    const Iron_Node *start;
    Via *via;                       /* stb_ds */
    const Iron_Node **around;       /* stb_ds: the lambdas around the node */
    const Iron_Node **parents;      /* stb_ds */
    bool changed;
} ViaBuild;

static bool via_build_visit(Iron_Visitor *v, Iron_Node *n) {
    ViaBuild *k = v->ctx;
    /* What the node makes run the spawn: the spawn itself, or the `val`
     * of a lambda that may run it. */
    bool runs = n == k->start || n == iron_borrow_run_site(k->start);
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = iron_flow_ident_binding(n).decl;
        const Iron_Node *init = d && d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init : NULL;
        for (ptrdiff_t i = 0; init && i < arrlen(k->via); i++) runs |= k->via[i].lambda == init;
    }
    for (ptrdiff_t i = 0; runs && i < arrlen(k->around); i++) {
        bool have = false;
        for (ptrdiff_t j = 0; j < arrlen(k->via); j++) have |= k->via[j].lambda == k->around[i];
        if (have) continue;
        const Iron_Node *parent = NULL;
        for (ptrdiff_t j = arrlen(k->parents) - 1; j >= 0 && !parent; j--)
            if (k->parents[j] == k->around[i]) parent = j ? k->parents[j - 1] : NULL;
        Via via = { (Iron_Node *)k->around[i], lambda_only_called(k->c, k->around[i], parent) };
        arrput(k->via, via);
        k->changed = true;
    }
    if (n->kind == IRON_NODE_LAMBDA) arrput(k->around, (const Iron_Node *)n);
    arrput(k->parents, (const Iron_Node *)n);
    return true;
}

static void via_build_post(Iron_Visitor *v, Iron_Node *n) {
    ViaBuild *k = v->ctx;
    if (arrlen(k->parents) && arrlast(k->parents) == n) (void)arrpop(k->parents);
    if (n->kind == IRON_NODE_LAMBDA && arrlen(k->around) && arrlast(k->around) == n)
        (void)arrpop(k->around);
}

/* The lambdas under `root` that may run the spawn: those it is written
 * in, and those that name the `val` of one of them. */
static Via *via_build(Ctx *c, Iron_Node *root, const Iron_Node *start) {
    ViaBuild k = { .c = c, .start = start };
    do {
        k.changed = false;
        Iron_Visitor v = { &k, via_build_visit, via_build_post };
        iron_ast_walk(root, &v);
    } while (k.changed);
    arrfree(k.around);
    arrfree(k.parents);
    return k.via;
}

typedef struct { Ctx *c; Owner *found; } Owners;

static bool owners_visit(Iron_Visitor *v, Iron_Node *n) {
    Owners *o = v->ctx;
    const Iron_BlockRun *runs = runs_of(o->c, n);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) {
        if (runs[i].when != IRON_RUN_SCOPE) continue;
        bool had = false;
        for (ptrdiff_t k = 0; !had && k < arrlen(o->found); k++)
            had = o->found[k].decl == n && o->found[k].name == runs[i].name;
        if (!had) arrput(o->found, ((Owner){ n, runs[i].name }));
    }
    return true;
}

/* The local `sym` names a lock (or a value with one in it) that is made new
 * with all it holds, and the objects named `name` in it are reached through
 * that local, and names made from it, only: `m.lock().get().v`, `val g =
 * m.lock()`, a task or a called lambda that does so, a call that keeps
 * nothing. The next declaration then names other objects too (#3703). */
typedef struct {
    Confine           k;      /* its parents, and the questions about calls */
    const Iron_Node **names;  /* stb_ds */
    bool              item;   /* what a channel handed over, or is to: it may be sent on */
    bool              gives;  /* it may be returned; then `given` says whether it is */
    bool              given;
    const Iron_Node  *asked;  /* the call that hands over the item asked about */
    bool              lists;  /* one of the names is a list that others joined */
    bool              aliased; /* it had more names than the first, when all were followed */
    const Iron_Node **sent;   /* stb_ds: the channels it is sent on; for who asks to free */
} OwnLock;

/* Does one lock at most lead from an item of the type to each object? One that
 * two threads hold is used under two locks otherwise. */
static bool one_lock_each(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    Reached *all = NULL;
    reached_of(t, LOCKS_ALL, &all);
    bool one = true;
    for (ptrdiff_t i = 0; one && i < arrlen(all); i++) one = locks_to(t, all[i].type) < 2;
    arrfree(all);
    return one;
}

static bool list_of_new(OwnLock *o, const Iron_Node *init);

/* The local `d` is one more name of what `o` follows, or a list of such
 * values: declared with something new. (Everything in the list a call makes
 * is new too, and two of its elements may share it: list_of_new. So may the
 * locks of one element.) */
static bool own_lock_joins(OwnLock *o, const Iron_Node *d) {
    for (ptrdiff_t i = 0; d && i < arrlen(o->names); i++)
        if (o->names[i] == d) return true;
    const Iron_Node *init = NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        init = vd->is_global || vd->binding_count ? NULL : vd->init;
    } else if (d && d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        const Iron_Type *t = vd->init ? ((const Iron_ExprNode *)vd->init)->resolved_type : NULL;
        init = vd->is_global || !t || t->kind != IRON_TYPE_ARRAY ? NULL : vd->init;
    }
    if (!init) return false;
    const Iron_Type *it = ((const Iron_ExprNode *)init)->resolved_type;
    bool list = it && it->kind == IRON_TYPE_ARRAY;
    if (!fresh_in(o->k.c, init, 0, true) || (list && !list_of_new(o, init))) return false;
    if (list && o->item && !one_lock_each(it->array.elem)) return false;
    o->lists |= list;
    arrput(o->names, d);
    return true;
}

static bool is_list(const Iron_Node *n) {
    const Iron_Type *t = n && n->kind == IRON_NODE_IDENT ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
    return t && t->kind == IRON_TYPE_ARRAY;
}

static bool is_push(const Iron_MethodCallExpr *mc) {
    return is_list(mc->object) && mc->method && strcmp(mc->method, "push") == 0 && mc->arg_count == 1;
}

static bool own_lock_sent_by(OwnLock *o, const Iron_Node *call, const Iron_Node *child);
static bool own_list_given(OwnLock *o, const Iron_Node *call, const Iron_Node *child);
static bool takes_item(const Iron_Node *n);

static bool own_lock_method(Ctx *c, const Iron_MethodCallExpr *mc) {
    static const char *const OUT[] = { "lock", "read", "write", "get" };
    if (same_handle(c, (const Iron_Node *)mc)) return true;
    const Iron_Type *t = through_sync_handle(((const Iron_ExprNode *)mc->object)->resolved_type);
    if (!mc->method || mc->arg_count || !(is_guard(t) || is_named_object(t, "Mutex") || is_named_object(t, "RWLock")))
        return false;
    for (size_t i = 0; i < sizeof(OUT) / sizeof(OUT[0]); i++)
        if (strcmp(mc->method, OUT[i]) == 0) return true;
    return false;
}

static bool own_lock_use(OwnLock *o) {
    Confine *k = &o->k;
    ptrdiff_t i = arrlen(k->parents) - 1;
    const Iron_Node *child = k->parents[i], *whole = child;
    for (;;) {
        const Iron_Node *p = i > 0 ? k->parents[i - 1] : NULL;
        if (!p) return false;
        const Iron_MethodCallExpr *mc = p->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)p : NULL;
        bool into = (p->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)p)->object == child) ||
                    (p->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)p)->object == child) ||
                    (mc && mc->object == child && own_lock_method(k->c, mc));
        if (into) {
            child = p;
            i--;
            continue;
        }
        if (inert(k->c, ((const Iron_ExprNode *)child)->resolved_type) && child != whole) {
            /* (A number, or a place that is given one.) */
            return !is_var_argument(child) || p->kind == IRON_NODE_ASSIGN;
        }
        if (mc && mc->object == child) {
            const Iron_Node *d = iron_borrow_call_target(k->c->summaries, p);
            const Iron_Type *t = ((const Iron_ExprNode *)child)->resolved_type;
            /* A list of such values: what is put in it is one more. */
            if (is_list(child) && !d)
                return deep_table_call_ok(k, p, child) ||
                       (is_push(mc) && ((o->asked && (mc->args[0] == o->asked || takes_item(mc->args[0]))) ||
                                        own_lock_joins(o, iron_flow_ident_binding(mc->args[0]).decl)));
            if (mc->method && strcmp(mc->method, "set") == 0 && mc->arg_count == 1 && is_guard(t))
                return deep_value_ok(k, mc->args[0]);
            return d && d->kind == IRON_NODE_METHOD_DECL && !((const Iron_MethodDecl *)d)->is_init &&
                   !((const Iron_MethodDecl *)d)->is_static && deep_call_ok(k, p, child);
        }
        if (o->item && mc && is_named_object(((const Iron_ExprNode *)mc->object)->resolved_type, "Channel") &&
            mc->method && iron_channel_sends(mc->method) && mc->arg_count == 1 && mc->args[0] == child)
        {
            if (child != whole || channel_stays_local(k->c, mc->object)) return false;
            arrput(o->sent, mc->object);
            return true;
        }
        if (o->item && p->kind == IRON_NODE_BLOCK) return true;
        /* It goes to the caller, which is asked in its turn (ITEMS_GIVEN). */
        if (o->gives && p->kind == IRON_NODE_RETURN && child == whole) {
            for (ptrdiff_t j = 0; j < i; j++)
                if (is_closure_node(k->parents[j])) return false;
            return o->given = true;
        }
        if (mc && child == whole && is_push(mc) && mc->args[0] == child)
            return own_lock_joins(o, iron_flow_ident_binding(mc->object).decl);
        if (p->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)p)->iterable == child && is_list(child) &&
            !((const Iron_ForStmt *)p)->is_parallel) {
            for (ptrdiff_t j = 0; j < arrlen(o->names); j++)
                if (o->names[j] == p) return true;
            arrput(o->names, p);
            return true;
        }
        if (o->item && child == whole && own_lock_sent_by(o, p, child)) return true;
        if (p->kind == IRON_NODE_CALL) {
            /* (It may put one object under the locks of two elements.) */
            const Iron_Type *t = ((const Iron_ExprNode *)child)->resolved_type;
            if (o->lists && t && t->kind == IRON_TYPE_ARRAY && !own_list_given(o, p, child)) return false;
            return deep_argument_ok(k, p, child);
        }
        if (p->kind == IRON_NODE_ASSIGN)
            return ((const Iron_AssignStmt *)p)->target == child && child != whole &&
                   deep_value_ok(k, ((const Iron_AssignStmt *)p)->value);
        if (p->kind == IRON_NODE_BINARY) {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)p;
            const Iron_Node *other = b->left == child ? b->right : b->left;
            return other && other->kind == IRON_NODE_NULL_LIT;
        }
        if (p->kind == IRON_NODE_VAL_DECL) {
            const Iron_ValDecl *vd = (const Iron_ValDecl *)p;
            if (vd->init != child || vd->is_global || vd->binding_count) return false;
            for (ptrdiff_t j = 0; j < arrlen(o->names); j++)
                if (o->names[j] == p) return true;
            arrput(o->names, p);
            return true;
        }
        return false;
    }
}

static bool own_lock_visit(Iron_Visitor *v, Iron_Node *n) {
    OwnLock *o = v->ctx;
    Confine *k = &o->k;
    if (k->escapes) return false;
    arrput(k->parents, (const Iron_Node *)n);
    if (n->kind != IRON_NODE_IDENT) return true;
    const Iron_Node *d = iron_flow_ident_binding(n).decl;
    bool named = false;
    for (ptrdiff_t i = 0; d && !named && i < arrlen(o->names); i++) named = o->names[i] == d;
    if (!named) return true;
    /* A lambda that is kept may run on another turn. */
    for (ptrdiff_t i = arrlen(k->parents) - 1; !k->escapes && i > 0; i--)
        if (k->parents[i]->kind == IRON_NODE_LAMBDA && !lambda_only_called(k->c, k->parents[i], k->parents[i - 1]))
            k->escapes = true;
    if (!k->escapes && !own_lock_use(o)) k->escapes = true;
    return !k->escapes;
}

/* Is every use of the names, and of those made from them, one of these? */
static bool own_lock_names(OwnLock *o) {
    /* (A name made from another is followed in the next walk.) */
    for (ptrdiff_t seen = 0; !o->k.escapes && seen < arrlen(o->names);) {
        seen = arrlen(o->names);
        Iron_Visitor v = { o, own_lock_visit, confine_post };
        iron_ast_walk((Iron_Node *)o->k.c->fn->decl, &v);
        arrfree(o->k.parents);
        o->k.parents = NULL;
    }
    o->aliased = arrlen(o->names) > 1;
    arrfree(o->names);
    o->names = NULL;
    return !o->k.escapes;
}

/* A list of values, each behind its own lock, given to a function: its body is
 * asked the same of the parameter. */
static bool own_list_given(OwnLock *o, const Iron_Node *call, const Iron_Node *child) {
    static _Thread_local int open;
    const Ctx *c = o->k.c;
    CallArgs ca = call_args(c->summaries, call);
    if (!ca.decl || open > 4 || iron_borrow_decl_is_foreign(ca.decl)) return false;
    for (int i = 0; i < ca.count; i++) {
        if (ca.args[i] != child || !ca.params[i] || ((const Iron_Param *)ca.params[i])->is_var) continue;
        Iron_BorrowFunc fn;
        memset(&fn, 0, sizeof(fn));
        fn.decl = (Iron_Node *)ca.decl;
        Ctx in = { .fn = &fn, .program = c->program, .summaries = c->summaries, .arena = c->arena, .own_locks = true };
        OwnLock q = { .k = { .c = &in, .decl = ca.params[i], .deep = true, .tasks = true }, .lists = true };
        arrput(q.names, ca.params[i]);
        open++;
        bool kept = own_lock_names(&q);
        open--;
        arrfree(q.sent);
        ctx_release(&in);
        return kept;
    }
    return false;
}

/* Is each `return` of the function a list of new values, no two of which share
 * anything? */
typedef struct {
    OwnLock *asker;
    Ctx     *in;
    int      returns;
    bool     bad;
} MadeList;

static bool made_list_visit(Iron_Visitor *v, Iron_Node *n) {
    MadeList *k = v->ctx;
    if (is_closure_node(n)) return false;
    if (n->kind != IRON_NODE_RETURN || k->bad) return !k->bad;
    const Iron_Node *x = ((const Iron_ReturnStmt *)n)->value;
    k->returns++;
    if (x && x->kind == IRON_NODE_ARRAY_LIT) {
        k->bad = !fresh_in(k->in, x, 0, true);
        return !k->bad;
    }
    const Iron_Node *d = x && x->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(x).decl : NULL;
    OwnLock q = { .k = { .c = k->in, .decl = d, .deep = true, .tasks = true }, .item = k->asker->item, .gives = true };
    k->bad = !d || !own_lock_joins(&q, d);
    if (k->bad) arrfree(q.names);
    else k->bad = !own_lock_names(&q) || arrlen(q.sent);
    arrfree(q.sent);
    return !k->bad;
}

static bool list_of_new(OwnLock *o, const Iron_Node *init) {
    static _Thread_local int open;
    if (init->kind == IRON_NODE_ARRAY_LIT) return true;
    const Ctx *c = o->k.c;
    const Iron_Node *d = iron_borrow_call_target(c->summaries, init);
    if (!d || open > 4 || iron_borrow_decl_is_foreign(d)) return false;
    Iron_BorrowFunc fn;
    memset(&fn, 0, sizeof(fn));
    fn.decl = (Iron_Node *)d;
    Ctx in = { .fn = &fn, .program = c->program, .summaries = c->summaries, .arena = c->arena, .own_locks = true };
    MadeList k = { .asker = o, .in = &in };
    Iron_Visitor v = { &k, made_list_visit, NULL };
    open++;
    iron_ast_walk((Iron_Node *)d, &v);
    open--;
    ctx_release(&in);
    return k.returns && !k.bad;
}

static bool own_under_lock(Ctx *c, const Iron_Symbol *sym, const char *name) {
    const Iron_Node *d = sym->decl_node;
    const Iron_ValDecl *vd = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    if (!vd || vd->is_global || vd->binding_count || !vd->init) return false;
    const char *outer = c->own_name;
    c->own_name = name;
    c->own_locks = true;
    OwnLock o = { .k = { .c = c, .decl = d, .deep = true, .tasks = true } };
    arrput(o.names, d);
    o.k.escapes = !fresh_in(c, vd->init, 0, true);
    bool own = own_lock_names(&o);
    arrfree(o.sent);
    c->own_name = outer;
    c->own_locks = false;
    return own;
}

/* ── What a function does with the items of a channel (#3707) ──────────────
 *
 * What is sent on a channel, and may be shared, has a lock of its own. Who
 * takes it uses what that lock holds, and the object in it may be named
 * outside, or be in another lock too. In the body that calls `recv` that use
 * is in view. For a call the summary of the callee says it, for each parameter
 * that is a channel or leads to one (Iron_BorrowParamSummary.items):
 *
 *   TAKEN   it may take an item and use it. At a call that is an access of
 *           every object the items reach, under a lock with no name;
 *   LOOSE   the channel may carry something else than new values, each
 *           reached through its item alone;
 *   GIVEN   what the function returns may be an item: what the caller does
 *           with it is asked there, as for its own `recv`.
 *
 * A channel made in the function, on which everything is new and which is
 * given to no function that is LOOSE, hands every item to one user: an access
 * of what the item reaches meets nobody (channel_of_new). That is the rule
 * `recv` in a body has (recv_of_new), so a pool of workers may be written with
 * a function. `items_from` names the parameters a function sends: new when the
 * caller gives it something new. */

static bool item_type(const Iron_Type *t) {
    const Iron_Type *ch = through_sync_handle(t && t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t);
    return is_named_object(ch, "Channel") && ch->object.elem && !type_inert(ch->object.elem);
}

/* Is a value of the type a channel of such items, or may it lead to one? */
static bool leads_to_items_in(const Iron_Type *t, const void ***seen, int depth) {
    if (!t) return false;
    if (depth > 32) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_INTERFACE: case IRON_TYPE_FUNC: case IRON_TYPE_GENERIC_PARAM: return true;
        case IRON_TYPE_NULLABLE: return leads_to_items_in(t->nullable.inner, seen, depth + 1);
        case IRON_TYPE_RC:       return leads_to_items_in(t->rc.inner, seen, depth + 1);
        case IRON_TYPE_WEAK_RC:  return leads_to_items_in(t->weak_rc.inner, seen, depth + 1);
        case IRON_TYPE_PTR:      return leads_to_items_in(t->ptr.pointee, seen, depth + 1);
        case IRON_TYPE_VIEW:     return true;
        case IRON_TYPE_ARRAY:    return leads_to_items_in(t->array.elem, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (leads_to_items_in(t->tuple.elem_types[i], seen, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types || enum_met(t, seen)) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    if (leads_to_items_in(t->enu.variant_payload_types[v][k], seen, depth + 1)) return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            if (item_type(t)) return true;
            if (leads_to_items_in(t->object.elem, seen, depth + 1) ||
                leads_to_items_in(t->object.elem2, seen, depth + 1))
                return true;
            const Iron_ObjectDecl *od = t->object.decl;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return false;
            arrput(*seen, (const void *)od);
            for (int i = 0; od && i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && leads_to_items_in(f->resolved_type, seen, depth + 1)) return true;
            }
            return false;
        }
        default: return false;
    }
}

static bool leads_to_items(const Iron_Node *n) {
    const void **seen = NULL;
    bool leads = n && leads_to_items_in(((const Iron_ExprNode *)n)->resolved_type, &seen, 0);
    arrfree(seen);
    return leads;
}

/* `ch.recv()` of a channel of such items. */
static bool takes_item(const Iron_Node *n) {
    if (n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    return mc->object && mc->method && iron_channel_receives(mc->method) &&
           item_type(((const Iron_ExprNode *)mc->object)->resolved_type);
}

static bool takes_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *takes = v->ctx;
    if (takes_item(n)) *takes = true;
    /* A call that is given such a channel may. */
    if (n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        for (int i = 0; i < ce->arg_count; i++) *takes |= leads_to_items(ce->args[i]);
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Type *t = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
        if (!item_type(t)) *takes |= leads_to_items(mc->object);
        for (int i = 0; i < mc->arg_count; i++) *takes |= leads_to_items(mc->args[i]);
    }
    return !*takes;
}

static bool takes_an_item(const Iron_Node *body) {
    bool takes = false;
    Iron_Visitor v = { &takes, takes_visit, NULL };
    if (body) iron_ast_walk((Iron_Node *)body, &v);
    return takes;
}

static bool takes_only_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *takes = v->ctx;
    *takes |= takes_item(n);
    return !*takes;
}

bool iron_borrow_items_matter(const Iron_Program *program) {
    bool takes = false;
    Iron_Visitor v = { &takes, takes_only_visit, NULL };
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total && !takes; i++)
        if (program->decls[i]) iron_ast_walk(program->decls[i], &v);
    return takes;
}

/* What the callee does with the items `slot` leads to. Code that is not in
 * view, or a value nothing names, may do anything. */
static uint8_t items_of_slot(const Ctx *c, const Iron_Node *call, int slot, uint64_t *from) {
    const Iron_Node *d = iron_borrow_call_target(c->summaries, call);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    if (from) *from = 0;
    if (!s || slot < 0 || s->incomplete || iron_borrow_decl_is_foreign(d))
        return IRON_BORROW_ITEMS_TAKEN | IRON_BORROW_ITEMS_LOOSE;
    const Iron_BorrowParamSummary *p = iron_borrow_summary_param(s, slot);
    if (from) *from = p->items_from;
    return p->items;
}

/* Do the two name one channel, by a binding that is never another? */
static bool same_channel(const Iron_Node *a, const Iron_Node *b) {
    const Iron_Node *d = a && a->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(a).decl : NULL;
    if (!d || !b || b->kind != IRON_NODE_IDENT || iron_flow_ident_binding(b).decl != d) return false;
    return (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count) ||
           (d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var);
}

/* The same of a `drop` or `copy` block, for the value it is run on. */
static uint8_t block_items(const Ctx *c, const Iron_Node *block) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, block);
    int slot = iron_borrow_summary_self_slot(s);
    if (!s || slot < 0 || s->incomplete || iron_borrow_decl_is_foreign(block))
        return IRON_BORROW_ITEMS_TAKEN | IRON_BORROW_ITEMS_LOOSE;
    return iron_borrow_summary_param(s, slot)->items;
}

/* The channel that `x`, an item or the `val` it was taken into, comes from. */
static const Iron_Node *taken_from(const Iron_Node *x) {
    const Iron_Node *d = x && x->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(x).decl : NULL;
    const Iron_ValDecl *vd = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    if (vd) x = vd->is_global || vd->binding_count ? NULL : vd->init;
    return x && takes_item(x) ? ((const Iron_MethodCallExpr *)x)->object : NULL;
}

static const Iron_Node *arg_of_slot(const Ctx *c, const Iron_Node *call, int slot);

/* The channels that `call` sends what it is given as `slot` on. */
static void sent_with(const Ctx *c, const Iron_Node *call, int slot, const Iron_Node ***sent) {
    const Iron_Node *d = iron_borrow_call_target(c->summaries, call);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    for (int i = 0; s && slot >= 0 && slot < 64 && i < s->param_count; i++)
        if (s->params[i].items_from >> slot & 1) arrput(*sent, arg_of_slot(c, call, i));
}

/* A value given to the channel `ch` whose items are to be new: made there, or
 * held by a local (or an element of a local list) that keeps what it reaches
 * behind the value's own lock, or taken from that channel and put back. A
 * value with a name may be sent twice, and so may one that is given to a function
 * which sends it, `call` as its `slot`: `sent` gets the channels it goes to. */
static bool sent_as_new(Ctx *c, const Iron_Node *ch, const Iron_Node *x, const Iron_Node *call, int slot,
                        const Iron_Node ***sent) {
    if (!x) return false;
    if (type_inert(((const Iron_ExprNode *)x)->resolved_type)) return true;
    if (call) {
        if (!one_lock_each(((const Iron_ExprNode *)x)->resolved_type)) return false;
        sent_with(c, call, slot, sent);
    }
    const Iron_Node *d = x->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(x).decl : NULL;
    if (x->kind == IRON_NODE_IDENT && !d) return false;
    for (int i = 0; d && d->kind == IRON_NODE_FOR && i < 32; i++) {
        const Iron_Node *over = ((const Iron_ForStmt *)d)->iterable;
        if (!is_list(over)) return false;
        d = iron_flow_ident_binding(over).decl;
        if (!d) return false;
    }
    /* (A name that is used here and nowhere else.) */
    if (!call && d && x->kind == IRON_NODE_IDENT && moved_local(c, x)) {
        bool locks = c->own_locks;
        c->own_locks = true;
        bool made = fresh_in(c, x, 1, true);
        c->own_locks = locks;
        if (made) return true;
    }
    bool back = same_channel(taken_from(x), ch);
    if ((d || back) && !one_lock_each(((const Iron_ExprNode *)x)->resolved_type)) return false;
    if (!d && back) return true;
    bool locks = c->own_locks;
    c->own_locks = true;
    if (!d) {
        bool made = fresh_in(c, x, 1, true);
        c->own_locks = locks;
        return made;
    }
    OwnLock o = { .k = { .c = c, .decl = d, .deep = true, .tasks = true }, .item = true };
    if (back) arrput(o.names, d);
    else o.k.escapes = !own_lock_joins(&o, d);
    bool own = own_lock_names(&o);
    c->own_locks = locks;
    for (ptrdiff_t i = 0; i < arrlen(o.sent); i++) arrput(*sent, o.sent[i]);
    arrfree(o.sent);
    return own;
}

/* What the code does with the item that the call at the top of `parents` hands
 * over: 0 when it is used in place or by a name that keeps it (own_lock_use),
 * GIVEN when it is returned too, else LOOSE. */
static uint8_t item_kept(Ctx *c, const Iron_Node *const *parents, const Iron_Node ***sent, bool *aliased) {
    OwnLock o = { .k = { .c = c, .deep = true, .tasks = true }, .item = true, .gives = true };
    o.asked = arrlen(parents) ? arrlast(parents) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(parents); i++) arrput(o.k.parents, parents[i]);
    o.k.escapes = !own_lock_use(&o);
    arrfree(o.k.parents);
    o.k.parents = NULL;
    bool kept = own_lock_names(&o);
    if (aliased) *aliased = o.aliased;
    for (ptrdiff_t i = 0; i < arrlen(o.sent); i++) arrput(*sent, o.sent[i]);
    arrfree(o.sent);
    return !kept ? IRON_BORROW_ITEMS_LOOSE : o.given ? IRON_BORROW_ITEMS_GIVEN : 0;
}

/* The argument (or the receiver) of `call` that slot `slot` is. */
static const Iron_Node *arg_of_slot(const Ctx *c, const Iron_Node *call, int slot) {
    CallArgs ca = call_args(c->summaries, call);
    const Iron_BorrowSummary *s = ca.decl ? iron_borrow_summary_of(c->summaries, ca.decl) : NULL;
    for (int i = 0; s && i < ca.count; i++)
        if (iron_borrow_summary_slot(s, ca.decl, ca.first + i) == slot) return ca.args[i];
    return s && slot == iron_borrow_summary_self_slot(s) ? iron_call_receiver(call, ca.decl) : NULL;
}

/* `sub(q, j)`: a function that sends what it is given, and does no more with
 * it than what is asked here (`items_from`: items_sent). */
static bool own_lock_sent_by(OwnLock *o, const Iron_Node *call, const Iron_Node *child) {
    const Ctx *c = o->k.c;
    if (call->kind != IRON_NODE_CALL && call->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_Node *d = iron_borrow_call_target(c->summaries, call);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    if (!s || s->incomplete || iron_borrow_decl_is_foreign(d)) return false;
    for (int slot = 0; slot < s->param_count && slot < 64; slot++) {
        if (arg_of_slot(c, call, slot) != child) continue;
        bool any = false;
        for (int i = 0; i < s->param_count; i++) {
            if (!(s->params[i].items_from >> slot & 1)) continue;
            const Iron_Node *ch = arg_of_slot(c, call, i);
            if (!ch || (s->params[i].items & IRON_BORROW_ITEMS_LOOSE) || channel_stays_local(o->k.c, ch)) return false;
            arrput(o->sent, ch);
            any = true;
        }
        return any;
    }
    return false;
}

/* The slots `call` gives a value to, with each value: -1 when the callee is
 * not in view. */
typedef struct { const Iron_Node *v; int slot; } ItemGiven;

static ItemGiven *given_to(const Ctx *c, const Iron_Node *call) {
    ItemGiven *out = NULL;
    const Iron_Node *d = iron_borrow_call_target(c->summaries, call);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    const Iron_Node *recv = NULL;
    Iron_Node **args = NULL;
    int argc = 0;
    if (call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        recv = d ? iron_call_receiver(call, d) : mc->object;
        args = mc->args;
        argc = mc->arg_count;
    } else if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        if (ce->is_primitive_cast) return NULL;
        if (!d) recv = ce->callee;
        args = ce->args;
        argc = ce->arg_count;
    } else if (call->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)call)->args;
        argc = ((const Iron_ConstructExpr *)call)->arg_count;
    }
    if (recv) arrput(out, ((ItemGiven){ recv, s ? iron_borrow_summary_self_slot(s) : -1 }));
    CallArgs ca = call_args(c->summaries, call);
    int skip = ca.args ? (int)(ca.args - args) : 0;
    for (int i = skip; i < argc; i++) {
        int k = i - skip;
        arrput(out, ((ItemGiven){ args[i], s && k < ca.count ? iron_borrow_summary_slot(s, d, ca.first + k) : -1 }));
    }
    return out;
}

/* Does a local channel made in the function hand out new values only, each kept
 * behind its lock by whoever takes it? Every use of it sends one, takes one, or
 * gives it to a function whose summary says that it does no more. A value that
 * goes to two channels is as good as the worse of them, so those are asked
 * about together. */
typedef struct {
    Ctx              *c;
    const Iron_Node **group;   /* stb_ds: declarations of channels */
    const Iron_Node  *decl;    /* the one this walk looks for */
    const Iron_Node **ok;      /* stb_ds: uses that were looked at */
    const Iron_Node **parents; /* stb_ds */
    const Iron_Node **sent;    /* stb_ds: channels the same values go to */
    bool              bad;
} OfNew;

static bool of_new_visit(Iron_Visitor *v, Iron_Node *n) {
    OfNew *k = v->ctx;
    if (k->bad) return false;
    arrput(k->parents, (const Iron_Node *)n);
    if (n->kind == IRON_NODE_METHOD_CALL && names_decl(((const Iron_MethodCallExpr *)n)->object, k->decl)) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        if (mc->method && strcmp(mc->method, "close") == 0) k->bad = false;   /* (no value goes anywhere) */
        else if (mc->method && iron_channel_receives(mc->method)) k->bad = item_kept(k->c, k->parents, &k->sent, NULL) != 0;
        else k->bad = !mc->method || !iron_channel_sends(mc->method) || mc->arg_count != 1 ||
                      !sent_as_new(k->c, mc->object, mc->args[0], NULL, -1, &k->sent);
        arrput(k->ok, mc->object);
        return !k->bad;
    }
    if (n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CALL) {
        ItemGiven *given = given_to(k->c, n);
        for (ptrdiff_t i = 0; !k->bad && i < arrlen(given); i++) {
            if (!names_decl(given[i].v, k->decl)) continue;
            uint64_t from = 0;
            uint8_t items = items_of_slot(k->c, n, given[i].slot, &from);
            if ((items & IRON_BORROW_ITEMS_LOOSE) ||
                ((items & IRON_BORROW_ITEMS_GIVEN) && item_kept(k->c, k->parents, &k->sent, NULL)))
                k->bad = true;
            for (int j = 0; !k->bad && j < 64 && from >> j; j++) {
                if (!(from >> j & 1)) continue;
                const Iron_Node *x = arg_of_slot(k->c, n, j);
                /* What it took from another channel; or a value. */
                if (x && item_type(((const Iron_ExprNode *)x)->resolved_type)) arrput(k->sent, x);
                else if (!sent_as_new(k->c, given[i].v, x, n, j, &k->sent)) k->bad = true;
            }
            /* And what it took from this one, and sent on another. */
            sent_with(k->c, n, given[i].slot, &k->sent);
            arrput(k->ok, given[i].v);
        }
        arrfree(given);
    }
    if (names_decl(n, k->decl)) {
        bool seen = false;
        for (ptrdiff_t i = 0; !seen && i < arrlen(k->ok); i++) seen = k->ok[i] == n;
        if (!seen) k->bad = true;
    }
    return !k->bad;
}

static void of_new_post(Iron_Visitor *v, Iron_Node *n) {
    OfNew *k = v->ctx;
    if (arrlen(k->parents) && arrlast(k->parents) == n) (void)arrpop(k->parents);
}

static bool channel_of_new(Ctx *c, const Iron_Node *id) {
    const Iron_Node *d = channel_decl(id);
    if (!d || !c->fn || !c->fn->decl) return false;
    OfNew k = { .c = c };
    arrput(k.group, d);
    for (ptrdiff_t at = 0; !k.bad && at < arrlen(k.group); at++) {
        k.decl = k.group[at];
        Iron_Visitor v = { &k, of_new_visit, of_new_post };
        iron_ast_walk((Iron_Node *)c->fn->decl, &v);
        arrfree(k.parents);
        for (ptrdiff_t i = 0; !k.bad && i < arrlen(k.sent); i++) {
            const Iron_Node *to = channel_decl(lent_place(k.sent[i]));
            bool had = false;
            for (ptrdiff_t j = 0; to && !had && j < arrlen(k.group); j++) had = k.group[j] == to;
            if (!to) k.bad = true;
            else if (!had) arrput(k.group, to);
        }
        arrfree(k.sent);
    }
    arrfree(k.group);
    arrfree(k.ok);
    return !k.bad;
}

/* The objects the items of a value of the type lead to and nothing else in it
 * does. */
static void items_reached(const Iron_Type *t, Reached **out) {
    Reached *all = NULL, *known = NULL;
    reached_of(t, LOCKS_ITEMS, &all);
    if (arrlen(all)) reached_of(t, LOCKS_ALL, &known);
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        bool had = false;
        for (ptrdiff_t j = 0; !had && j < arrlen(known); j++) had = reached_same(&known[j], &all[i]);
        if (!had) arrput(*out, all[i]);
    }
    arrfree(all);
    arrfree(known);
}

static void item_accesses_of(const Iron_Node *v, const Iron_Type *t, CallAccess **out) {
    Reached *types = NULL;
    items_reached(t, &types);
    for (ptrdiff_t i = 0; i < arrlen(types); i++)
        arrput(*out, ((CallAccess){ .type = types[i].type, .table = types[i].table, .root = v, .under = true,
                                    .shut = true }));
    arrfree(types);
}

/* What `call` uses of the items that `v`, which it is given as `slot`, leads to. */
static void item_accesses(const Ctx *cc, const Iron_Node *call, const Iron_Node *v, int slot, CallAccess **out) {
    Ctx *c = (Ctx *)cc;
    v = lent_place(v);
    if (!v || !leads_to_items(v)) return;
    if (!(items_of_slot(c, call, slot, NULL) & IRON_BORROW_ITEMS_TAKEN)) return;
    const Iron_Type *t = ((const Iron_ExprNode *)v)->resolved_type;
    /* A lambda in view: its body says what it does with what it captured. */
    const Iron_Node *lambda = lambda_value((Iron_Node *)v);
    if (lambda) {
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
        if (!takes_an_item(le->body)) return;
        for (int i = 0; i < le->capture_count; i++) {
            Iron_Symbol *sym = le->captures[i].sym;
            Iron_Ident id;
            memset(&id, 0, sizeof(id));
            id.kind = IRON_NODE_IDENT;
            id.span = lambda->span;
            id.name = sym ? sym->name : NULL;
            id.resolved_sym = sym;
            id.resolved_type = le->captures[i].type ? le->captures[i].type : sym ? sym->type : NULL;
            if (sym && channel_of_new(c, (const Iron_Node *)&id)) continue;
            item_accesses_of(v, id.resolved_type, out);
        }
        return;
    }
    if (!channel_of_new(c, v)) item_accesses_of(v, t, out);
}

static void global_items(const Iron_Program *program, CallAccess **out) {
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *g = program->decls[i];
        const Iron_ValDecl *vd = g && g->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)g : NULL;
        if (vd ? !vd->is_global : !g || g->kind != IRON_NODE_VAR_DECL || !((const Iron_VarDecl *)g)->is_global) continue;
        for (int k = 0; k < (vd && vd->binding_count ? vd->binding_count : 1); k++) {
            const char *name = !vd ? ((const Iron_VarDecl *)g)->name : vd->binding_count ? vd->binding_names[k] : vd->name;
            if (name) item_accesses_of(NULL, global_type(g, name), out);
        }
    }
}

static uint64_t global_items_hash(const Iron_Program *program, uint64_t h) {
    CallAccess *items = NULL;
    global_items(program, &items);
    for (ptrdiff_t i = 0; i < arrlen(items); i++) h = hidden_mix(hidden_str(h, type_name_of(items[i].type)), 11);
    arrfree(items);
    return h;
}

/* May running the function value `f` (iron_borrow_function_value) take an item
 * from a global channel? What it takes from a channel it captured is what its
 * value leads to (HiddenRow.items). Where nothing shows the function, it is one
 * that the program names as a value of that type `t`, or a lambda. */
typedef struct {
    const Ctx       *c;
    const Iron_Node *owner;
    int              depth;
    bool             found;
} TakesGlobal;

static bool call_takes_global(const Ctx *c, const Iron_Node *call, const Iron_Node *owner, int depth);

static bool takes_global_visit(Iron_Visitor *v, Iron_Node *n) {
    TakesGlobal *k = v->ctx;
    if (n->kind == IRON_NODE_IDENT && leads_to_items(n)) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (d && ((d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
                  (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global)))
            k->found = true;
    }
    if (n->kind == IRON_NODE_METHOD_CALL) {
        /* (`gq.send(x)` takes nothing.) */
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        if (mc->object && mc->object->kind == IRON_NODE_IDENT && mc->method && iron_channel_sends(mc->method) &&
            item_type(((const Iron_ExprNode *)mc->object)->resolved_type)) {
            for (int i = 0; i < mc->arg_count; i++)
                if (mc->args[i]) iron_ast_walk(mc->args[i], v);
            return false;
        }
    }
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT)
        k->found |= call_takes_global(k->c, n, k->owner, k->depth + 1);
    /* The blocks of what it makes, copies or ends. */
    if (!k->found && iron_borrow_operand_any_blocks()) {
        const Iron_Node **blocks = NULL;
        iron_borrow_blocks_at(n, NULL, &blocks);
        for (ptrdiff_t i = 0; !k->found && i < arrlen(blocks); i++) {
            const Iron_BorrowSummary *s = iron_borrow_summary_of(k->c->summaries, blocks[i]);
            k->found = s && s->takes_items;
        }
        arrfree(blocks);
    }
    return !k->found;
}

/* The types and the lambdas being asked about, or already answered with no, in
 * one question: a lambda given to a call is reached as that value and as a part
 * of what is around it, and lambdas nest. */
typedef struct {
    const Iron_Node *lambda, *owner;
} TakingLambda;
static _Thread_local const Iron_Type **g_taking;   /* stb_ds */
static _Thread_local TakingLambda *g_taking_lambdas;   /* stb_ds */
static _Thread_local int g_taking_depth;
static _Thread_local bool g_taking_asked;

static void taking_end(void) {
    if (--g_taking_depth) return;
    arrfree(g_taking);
    arrfree(g_taking_lambdas);
}

static bool function_takes_global(const Ctx *c, const Iron_Node *f, const Iron_Type *t, const Iron_Node *owner,
                                  int depth) {
    if (depth > 32) return true;
    if (f && f->kind == IRON_NODE_FUNC_DECL) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, f);
        return !s || s->incomplete || s->takes_items;
    }
    if (f && f->kind == IRON_NODE_LAMBDA) {
        for (ptrdiff_t i = 0; i < arrlen(g_taking_lambdas); i++)
            if (g_taking_lambdas[i].lambda == f && g_taking_lambdas[i].owner == owner) return false;
        arrput(g_taking_lambdas, ((TakingLambda){ f, owner }));
        g_taking_depth++;
        TakesGlobal k = { c, owner, depth, false };
        Iron_Visitor v = { &k, takes_global_visit, NULL };
        if (((const Iron_LambdaExpr *)f)->body) iron_ast_walk(((const Iron_LambdaExpr *)f)->body, &v);
        taking_end();
        return k.found;
    }
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_FUNC) return true;
    for (ptrdiff_t i = 0; i < arrlen(g_taking); i++)
        if (g_taking[i] == t || iron_type_same_value(g_taking[i], t)) return false;
    g_taking_asked = true;
    arrput(g_taking, t);
    g_taking_depth++;
    (void)fn_leaves(c->program, c->summaries, NULL);   /* (reads the values) */
    bool takes = false;
    for (ptrdiff_t i = 0; !takes && i < arrlen(g_fn_values); i++) {
        const Iron_Node *g = g_fn_values[i];
        if (!may_be_called_as(((const Iron_ExprNode *)g)->resolved_type, t)) continue;
        takes = function_takes_global(c, g->kind == IRON_NODE_LAMBDA ? g : ((const Iron_Ident *)g)->resolved_sym->decl_node,
                                      NULL, NULL, depth + 1);
    }
    taking_end();
    return takes;
}

static bool param_of(const Iron_Node *owner, const Iron_Node *p) {
    Iron_Node **params = !owner ? NULL : owner->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)owner)->params
                         : owner->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)owner)->params : NULL;
    int count = !params ? 0 : owner->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)owner)->param_count
                                                                 : ((const Iron_MethodDecl *)owner)->param_count;
    for (int i = 0; i < count; i++)
        if (params[i] == p) return true;
    return false;
}

static const Iron_Type *called_field_type(const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    for (int i = 0; od && mc->method && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, mc->method) == 0) return f->resolved_type;
    }
    return NULL;
}

/* Does the call take from a channel nothing at it shows: a global one? Its
 * callee does, or a function value it runs or is given. What a parameter of
 * `owner` is, its callers say. */
static bool call_takes_global(const Ctx *c, const Iron_Node *call, const Iron_Node *owner, int depth) {
    const Iron_Node *d = iron_borrow_call_target(c->summaries, call);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    if (s && s->takes_items) return true;
    const Iron_Node *held = NULL;
    if (iron_borrow_value_call(c->summaries, call, &held) && !(held && param_of(owner, held))) {
        /* (`h.f()`: the field says the type.) */
        const Iron_Type *t = call->kind == IRON_NODE_CALL
                                 ? ((const Iron_ExprNode *)((const Iron_CallExpr *)call)->callee)->resolved_type
                                 : called_field_type((const Iron_MethodCallExpr *)call);
        if (function_takes_global(c, held, t, owner, depth)) return true;
    }
    Iron_Node **args = NULL;
    int argc = 0;
    if (call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        const Iron_Symbol *sym = ce->callee && ce->callee->kind == IRON_NODE_IDENT
                                     ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
        /* (A value with no `init` keeps the function and does not run it.) */
        if (ce->desugared || ce->is_primitive_cast || (!d && sym && sym->sym_kind == IRON_SYM_TYPE)) return false;
        args = ce->args;
        argc = ce->arg_count;
    } else if (call->kind == IRON_NODE_METHOD_CALL) {
        args = ((const Iron_MethodCallExpr *)call)->args;
        argc = ((const Iron_MethodCallExpr *)call)->arg_count;
        const Iron_Node *on = ((const Iron_MethodCallExpr *)call)->object;
        const Iron_Type *t = on ? through_sync_handle(((const Iron_ExprNode *)on)->resolved_type) : NULL;
        if (!d && (iron_sync_type(t) || is_push((const Iron_MethodCallExpr *)call))) return false;
    } else if (call->kind == IRON_NODE_CONSTRUCT && d) {
        args = ((const Iron_ConstructExpr *)call)->args;
        argc = ((const Iron_ConstructExpr *)call)->arg_count;
    }
    for (int i = 0; i < argc; i++) {
        const Iron_Type *t = args[i] ? ((const Iron_ExprNode *)args[i])->resolved_type : NULL;
        while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (!t || t->kind != IRON_TYPE_FUNC) continue;
        const Iron_Node *f = iron_borrow_function_value(args[i]);
        if (!(f && param_of(owner, f)) && function_takes_global(c, f, t, owner, depth)) return true;
    }
    return false;
}

static bool type_takes_global(Iron_Program *program, const Iron_BorrowSummaries *summaries, const Iron_Type *t) {
    Ctx c = { .program = program, .summaries = summaries };
    return function_takes_global(&c, NULL, t, NULL, 0);
}

static void global_item_accesses(const Ctx *c, const Iron_Node *call, CallAccess **out) {
    if (call_takes_global(c, call, NULL, 0)) global_items(c->program, out);
}

/* What the `drop` or `copy` block that `run` runs takes: from a channel the
 * value leads to, and from a global one. */
static void block_item_accesses(const Ctx *cc, const Iron_Node *run, CallAccess **out) {
    Ctx *c = (Ctx *)cc;
    const Iron_Node *block = iron_borrow_run_block(run);
    const Iron_Node *value = ((const Iron_MethodCallExpr *)run)->object;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, block);
    if (s && s->takes_items) global_items(c->program, out);
    if (!leads_to_items(value) || (value->kind != IRON_NODE_IDENT && fresh_in(c, value, 0, true))) return;
    if (block_items(c, block) & IRON_BORROW_ITEMS_TAKEN)
        item_accesses_of(value, ((const Iron_ExprNode *)value)->resolved_type, out);
}

/* ── The facts of one function ───────────────────────────────────────────── */

typedef struct {
    Ctx                 c;
    Iron_BorrowSummary *own;
    const Iron_Node   **parents;   /* stb_ds */
    bool                changed;
} Items;

enum { FROM_HERE = -1, FROM_ELSEWHERE = -2 };

/* The parameter a channel (or what leads to one) was reached from, by its
 * slot; FROM_HERE for a channel the function makes. */
static int items_origin(Items *k, const Iron_Node *n, int depth) {
    n = lent_place(n);
    if (!n || depth > 32) return FROM_ELSEWHERE;
    const Iron_Node *same = same_handle(&k->c, n);
    if (same) return items_origin(k, same, depth + 1);
    if (n->kind == IRON_NODE_FIELD_ACCESS) return items_origin(k, ((const Iron_FieldAccess *)n)->object, depth + 1);
    if (n->kind == IRON_NODE_INDEX) return items_origin(k, ((const Iron_IndexExpr *)n)->object, depth + 1);
    if (n->kind != IRON_NODE_IDENT) return FROM_ELSEWHERE;
    if (channel_decl(n)) return FROM_HERE;
    const Iron_Ident *id = (const Iron_Ident *)n;
    if (id->name && strcmp(id->name, "self") == 0) return iron_borrow_summary_self_slot(k->own);
    const Iron_Node *d = iron_flow_ident_binding(n).decl;
    if (!d) return FROM_ELSEWHERE;
    if (d->kind == IRON_NODE_PARAM) {
        const Iron_Node *fn = k->c.fn->decl;
        Iron_Node **params = fn->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)fn)->params
                           : fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->params : NULL;
        int count = fn->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)fn)->param_count
                  : fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->param_count : 0;
        for (int i = 0; i < count; i++)
            if (params[i] == d) return iron_borrow_summary_slot(k->own, fn, i);
        return FROM_ELSEWHERE;
    }
    if (d->kind == IRON_NODE_FOR) return items_origin(k, ((const Iron_ForStmt *)d)->iterable, depth + 1);
    if (d->kind != IRON_NODE_VAL_DECL) return FROM_ELSEWHERE;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
    if (vd->is_global || vd->binding_count) return FROM_ELSEWHERE;
    /* (A lambda captured what is read in its body.) */
    if (vd->init && vd->init->kind == IRON_NODE_LAMBDA) return FROM_HERE;
    return items_origin(k, vd->init, depth + 1);
}

static void items_slot(Items *k, int slot, uint8_t items, uint64_t from) {
    if (slot < 0 || slot >= k->own->param_count) return;
    Iron_BorrowParamSummary *p = &k->own->params[slot];
    if ((items & ~p->items) || (from & ~p->items_from)) k->changed = true;
    p->items |= items;
    p->items_from |= from;
}

static void items_note(Items *k, const Iron_Node *v, uint8_t items, uint64_t from) {
    if (!items && !from) return;
    int slot = v && v->kind == IRON_NODE_LAMBDA ? FROM_HERE : items_origin(k, v, 0);
    /* What an `init` put in `self` came from its parameters, or from a global:
     * the caller has no `self` to look at. */
    const Iron_Node *fn = k->c.fn->decl;
    if (slot >= 0 && slot == iron_borrow_summary_self_slot(k->own) && fn->kind == IRON_NODE_METHOD_DECL &&
        ((const Iron_MethodDecl *)fn)->is_init)
        slot = FROM_ELSEWHERE;
    if (slot != FROM_ELSEWHERE) { items_slot(k, slot, items, from); return; }
    /* It may be any parameter's, or none's. */
    for (int i = 0; i < k->own->param_count; i++) items_slot(k, i, items | (from ? IRON_BORROW_ITEMS_LOOSE : 0), 0);
    if ((items & IRON_BORROW_ITEMS_TAKEN) && !k->own->takes_items) k->own->takes_items = k->changed = true;
}

/* The slot of a parameter that is a channel, named as it is; -1 for none. */
static int channel_slot(Items *k, const Iron_Node *ch) {
    ch = lent_place(ch);
    const Iron_Node *d = ch && ch->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(ch).decl : NULL;
    if (!d || d->kind != IRON_NODE_PARAM || ((const Iron_Param *)d)->is_var ||
        !item_type(((const Iron_ExprNode *)ch)->resolved_type))
        return -1;
    int slot = items_origin(k, ch, 0);
    return slot < 64 ? slot : -1;
}

/* A value that goes to `v` goes to these too. The caller sees that of channels
 * it gives (`items_from`), when it gives the value or the channel it was taken
 * from, and it is sent by the name it has there: `shown`. */
static bool sent_in_view(Items *k, const Iron_Node *v, const Iron_Node **sent, bool shown) {
    for (ptrdiff_t i = 0; i < arrlen(sent); i++)
        if (!same_channel(lent_place(sent[i]), lent_place(v)) && !(shown && channel_slot(k, sent[i]) >= 0)) return false;
    return true;
}

/* `x` is sent on what `v` leads to, by the function that `call` gives it to as
 * `at` when there is one. */
static void items_sent(Items *k, const Iron_Node *v, const Iron_Node *x, const Iron_Node *call, int at) {
    const Iron_Node **sent = NULL;
    bool fresh = sent_as_new(&k->c, v, x, call, at, &sent) && sent_in_view(k, v, sent, false);
    arrfree(sent);
    if (fresh) return;
    const Iron_Node *d = x && x->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(x).decl : NULL;
    const Iron_Node *from = taken_from(x);
    int slot = from ? channel_slot(k, from)
               : d && d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var && !leads_to_items(x)
                   ? items_origin(k, x, 0) : -1;
    if (slot >= 0 && slot < 64 && one_lock_each(((const Iron_ExprNode *)x)->resolved_type)) {
        /* The caller says whether it is new; here it is kept behind its lock. */
        OwnLock o = { .k = { .c = &k->c, .decl = d, .deep = true, .tasks = true }, .item = true };
        if (d) arrput(o.names, d);
        bool kept = own_lock_names(&o);
        kept = kept && sent_in_view(k, from ? from : v, o.sent, !o.aliased);
        arrfree(o.sent);
        if (kept) { items_note(k, v, 0, UINT64_C(1) << slot); return; }
    }
    items_note(k, v, IRON_BORROW_ITEMS_LOOSE, 0);
}

/* The same of an item of `v` that the call at the top of `parents` hands over. */
static uint8_t item_kept_here(Items *k, const Iron_Node *v, bool direct) {
    const Iron_Node **sent = NULL;
    bool aliased = false;
    uint8_t items = item_kept(&k->c, k->parents, &sent, &aliased);
    if (!sent_in_view(k, v, sent, direct && !aliased && channel_slot(k, v) >= 0)) items = IRON_BORROW_ITEMS_LOOSE;
    arrfree(sent);
    return items;
}

static bool items_visit(Iron_Visitor *v, Iron_Node *n) {
    Items *k = v->ctx;
    arrput(k->parents, (const Iron_Node *)n);
    /* The blocks that run here, on values that end or are copied. */
    const Iron_BlockRun *runs = runs_of(&k->c, n);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) {
        const Iron_Node *block = iron_borrow_run_block(runs[i].run);
        const Iron_Node *value = ((const Iron_MethodCallExpr *)runs[i].run)->object;
        const Iron_BorrowSummary *s = iron_borrow_summary_of(k->c.summaries, block);
        if (s && s->takes_items && !k->own->takes_items) k->own->takes_items = k->changed = true;
        if (leads_to_items(value)) items_note(k, value, block_items(&k->c, block), 0);
    }
    if (takes_item(n)) {
        const Iron_Node *ch = ((const Iron_MethodCallExpr *)n)->object;
        items_note(k, ch, (uint8_t)(IRON_BORROW_ITEMS_TAKEN | item_kept_here(k, ch, true)), 0);
        return true;
    }
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
        if (mc && mc->object && item_type(((const Iron_ExprNode *)mc->object)->resolved_type)) {
            if (mc->method && iron_channel_sends(mc->method) && mc->arg_count == 1)
                items_sent(k, mc->object, mc->args[0], NULL, -1);
            return true;
        }
        const Iron_Node *d = iron_borrow_call_target(k->c.summaries, n);
        if (!k->own->takes_items && call_takes_global(&k->c, n, k->c.fn->decl, 0))
            k->own->takes_items = k->changed = true;
        /* (`App(q)` with no `init` keeps the channel and takes nothing.) */
        const Iron_Node *callee = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : NULL;
        const Iron_Symbol *sym = callee && callee->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
        bool makes = !d && (n->kind == IRON_NODE_CONSTRUCT || (sym && sym->sym_kind == IRON_SYM_TYPE));
        ItemGiven *given = given_to(&k->c, n);
        for (ptrdiff_t i = 0; i < arrlen(given); i++) {
            /* (The name of a function or of a type is no value it is given.) */
            if (!leads_to_items(given[i].v) || (given[i].v == callee && sym && sym->sym_kind != IRON_SYM_VARIABLE &&
                                                sym->sym_kind != IRON_SYM_PARAM))
                continue;
            uint64_t from = 0;
            uint8_t items = makes ? IRON_BORROW_ITEMS_LOOSE : items_of_slot(&k->c, n, given[i].slot, &from);
            if (items & IRON_BORROW_ITEMS_GIVEN)
                items = (uint8_t)((items & ~IRON_BORROW_ITEMS_GIVEN) | item_kept_here(k, given[i].v, false));
            items_note(k, given[i].v, items, 0);
            for (int j = 0; j < 64 && from >> j; j++)
            {
                if (!(from >> j & 1)) continue;
                const Iron_Node *x = arg_of_slot(&k->c, n, j);
                if (!x || !item_type(((const Iron_ExprNode *)x)->resolved_type)) { items_sent(k, given[i].v, x, n, j); continue; }
                /* It sends there what it takes from the channel `x`. */
                int slot = channel_slot(k, x);
                bool shown = slot >= 0 && channel_slot(k, given[i].v) >= 0;
                items_note(k, given[i].v, shown ? 0 : IRON_BORROW_ITEMS_LOOSE, shown ? UINT64_C(1) << slot : 0);
                if (!shown) items_note(k, x, IRON_BORROW_ITEMS_LOOSE, 0);
            }
        }
        arrfree(given);
        return true;
    }
    if (n->kind != IRON_NODE_IDENT || !leads_to_items(n)) return true;
    /* A name that leads to a channel, where it is not used but handed on. */
    ptrdiff_t i = arrlen(k->parents) - 1;
    const Iron_Node *child = n, *p = i > 0 ? k->parents[i - 1] : NULL;
    while (p && ((p->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)p)->object == child) ||
                 (p->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)p)->object == child) ||
                 same_handle(&k->c, p) == child)) {
        child = p;
        i--;
        p = i > 0 ? k->parents[i - 1] : NULL;
        if (!leads_to_items(child)) return true;
    }
    if (!p) return true;
    bool used = p->kind == IRON_NODE_CALL || p->kind == IRON_NODE_METHOD_CALL || p->kind == IRON_NODE_CONSTRUCT ||
                p->kind == IRON_NODE_BINARY || p->kind == IRON_NODE_BLOCK ||
                (p->kind == IRON_NODE_UNARY && lent_place(p) == child) ||
                (p->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)p)->iterable == child) ||
                (p->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)p)->target == child) ||
                (p->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)p)->is_global &&
                 !((const Iron_ValDecl *)p)->binding_count);
    if (!used) items_note(k, child, IRON_BORROW_ITEMS_LOOSE, 0);
    return true;
}

static void items_post(Iron_Visitor *v, Iron_Node *n) {
    Items *k = v->ctx;
    if (arrlen(k->parents) && arrlast(k->parents) == n) (void)arrpop(k->parents);
}

void iron_borrow_threads_forget(void) { hidden_free(); }

bool iron_borrow_items_infer(const Iron_Node *decl, Iron_Program *program, const Iron_BorrowSummaries *table,
                             Iron_BorrowSummary *own, Iron_Arena *arena) {
    if (!own || !decl) return false;
    Iron_BorrowFunc fn;
    memset(&fn, 0, sizeof(fn));
    fn.decl = (Iron_Node *)decl;
    Items k = { .c = { .fn = &fn, .program = program, .summaries = table, .arena = arena }, .own = own };
    Iron_Visitor v = { &k, items_visit, items_post };
    g_taking_asked = false;
    iron_ast_walk((Iron_Node *)decl, &v);
    own->asks_items |= g_taking_asked;
    arrfree(k.parents);
    ctx_release(&k.c);
    return k.changed;
}

/* The bindings that name the locks of the task's uses and may name another
 * lock later, one for each use; NULL when there are none. A lock that is new
 * on every turn with all it holds (own_under_lock) is left out. */
static const Renewal *renewals_of(Ctx *c, const Holders *h) {
    Renewal *out = NULL;
    bool any = false;
    for (ptrdiff_t i = 0; i < arrlen(h->uses); i++) {
        const HolderUse *u = &h->uses[i];
        const Iron_Ident *id = u->lock ? place_root(u->lock) : NULL;
        const Iron_Symbol *sym = id ? id->resolved_sym : NULL;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (d && d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) d = NULL;
        if (d && own_under_lock(c, sym, use_type_name(u))) d = NULL;
        arrput(out, ((Renewal){ d, d ? sym->name : NULL }));
        any |= d != NULL;
    }
    if (!any) arrfree(out);
    return out;
}

static Window run_window(Window w, Iron_Node *root) {
    Ctx *c = w.c;
    Via *own_via = NULL;
    if (w.start && !w.measuring) w.unended = task_unended(c, w.start);
    if (!w.parent && !w.renewals && w.holders) {
        const Renewal *renewals = renewals_of(c, w.holders);
        if (renewals) {
            w.renewals = renewals;
            w = run_window(w, root);
            arrfree(renewals);
            w.renewals = NULL;
            return w;
        }
    }
    if (!root) {
        /* The body that executes the spawn. A parallel `for` is a loop of
         * the body it stands in: a task one of its turns starts and does
         * not await runs on after the loop (#1830). */
        root = (Iron_Node *)c->fn->decl;
        Iron_Node *inner = NULL;
        for (ptrdiff_t i = arrlen(c->scopes) - 1; i >= 0; i--) {
            if (c->scopes[i]->kind == IRON_NODE_FOR) continue;
            /* A lambda returns while a task it started may still run: the
             * window goes on in the body around the lambda (#2353). */
            if (c->scopes[i]->kind == IRON_NODE_LAMBDA && w.start && !w.measuring) {
                if (!inner) inner = c->scopes[i];
                continue;
            }
            root = c->scopes[i];
            break;
        }
        if (inner) {
            /* A task that is over on every way out of the lambda it is
             * started in is compared with that lambda's body alone. */
            Window in = run_window(w, inner);
            if (in.found || !in.outstanding) return in;
            own_via = via_build(c, root, w.start);
            w.via = own_via;
        }
    }
    w.root = root;
    /* (A window of a body inside this one has its own.) */
    w.owners = NULL;
    (void)runs_of(c, root);   /* asks whether there are any */
    if (!w.measuring && (!w.sym || iron_borrow_run_block(w.start)) && c->runs) {
        Owners o = { c, NULL };
        Iron_Visitor ov = { &o, owners_visit, NULL };
        iron_ast_walk(root, &ov);
        w.owners = o.found;
    }
    Iron_Arena scratch = iron_arena_create(8192);
    if (w.local_handles) w.rc = iron_rc_locals(root, w.start, c->summaries, NULL, &scratch);
    size_t bytes = iron_rc_bytes(w.rc), more = (size_t)iron_rc_rows(w.rc) + (size_t)arrlen(w.owners) +
                                            (size_t)arrlen(w.renewals);
    if (bytes > SIZE_MAX - sizeof(WindowState) - more) iron_oom_abort("borrow task handle sets");
    bytes += more;
    Iron_FlowClient client = { &w, sizeof(WindowState) + bytes, window_init,
        window_copy, window_join, window_declare, window_node, window_node,
        w.rc || w.pub || arrlen(w.owners) || arrlen(w.renewals) || (w.sym && iron_borrow_run_block(w.start)) ? window_scope_exit : NULL, window_closure, window_exit,
        w.pub ? window_loop_exit : NULL, window_loop_over };
    if (!iron_flow_run(&client, root, &scratch, c->cancel)) w.found = NULL;
    iron_arena_free(&scratch);
    w.rc = NULL;
    arrfree(w.owners);
    w.owners = NULL;
    if (own_via) {
        arrfree(own_via);
        w.via = NULL;
    }
    return w;
}

static Window window(Ctx *c, Iron_Node *root, const Iron_Node *start,
                     const Iron_Symbol *sym, bool writes_only, bool renews) {
    Window w = { .c = c, .start = start, .sym = sym, .writes_only = writes_only,
                 .active_on_entry = !start, .renews = renews };
    return run_window(w, root);
}

void iron_borrow_spawn_window(Iron_BorrowFunc *fn, Iron_Program *program,
                              const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                              const _Atomic bool *cancel_flag, Iron_Node *root, Iron_Node *spawn,
                              Iron_Node ***beside) {
    Ctx c = { .fn = fn, .program = program, .summaries = summaries, .arena = arena,
              .cancel = cancel_flag };
    Window w = { .c = &c, .start = spawn, .beside = beside };
    (void)run_window(w, root);
    ctx_release(&c);
}

/* Can the task of `start` still run when the body around it is left, and
 * (`*handed`) only by the ways that return its handle? */
static bool left_running(Ctx *c, const Iron_Node *start, bool by_result, bool *handed) {
    Window w = { .c = c, .start = start, .callee = start->kind != IRON_NODE_SPAWN, .ends_by_result = by_result };
    *handed = false;
    if (!run_window(w, NULL).outstanding) return false;
    w.hands_back = true;
    w = run_window(w, NULL);
    *handed = w.handed && !w.outstanding;
    return true;
}

bool iron_borrow_start_window(Iron_BorrowFunc *fn, Iron_Program *program,
                              const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                              const _Atomic bool *cancel_flag, Iron_Node *const *around, const Iron_Node *start,
                              bool by_result, bool *handed, Iron_Node ***beside) {
    Ctx c = { .fn = fn, .program = program, .summaries = summaries, .arena = arena, .cancel = cancel_flag };
    for (ptrdiff_t i = 1; i < arrlen(around); i++) arrput(c.scopes, around[i]);
    bool left = left_running(&c, start, by_result, handed);
    if (beside) {
        Window w = { .c = &c, .start = start, .beside = beside, .callee = start->kind != IRON_NODE_SPAWN,
                     .ends_by_result = by_result };
        /* (The caller of a lambda has the handle that it returns.) */
        Iron_Node *in = arrlast(around);
        (void)run_window(w, *handed && in->kind == IRON_NODE_LAMBDA ? in : NULL);
    }
    ctx_release(&c);
    return left;
}

const Iron_Node *iron_borrow_written_place(const Iron_Node *node) { return written_place(node); }

const Iron_Node *iron_borrow_call_receiver(Iron_Program *program,
                                           const Iron_BorrowSummaries *summaries,
                                           const Iron_Node *call, bool *may_change) {
    const Iron_Node *target = iron_borrow_call_target(summaries, call);
    Ctx c = { .program = program, .summaries = summaries };
    *may_change = changed_receiver(&c, call, target) != NULL;
    ctx_release(&c);
    return iron_call_receiver(call, target);
}

void iron_borrow_call_shared_writes(Iron_Program *program, Iron_BorrowFunc *fn,
                                    const Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                                    const Iron_Node *call, Iron_SharedObject **objects) {
    Ctx c = { .fn = fn, .program = program, .summaries = summaries, .arena = arena };
    CallAccess *acc = NULL;
    call_accesses(&c, call, &acc);
    for (ptrdiff_t i = 0; i < arrlen(acc); i++)
        if (!acc[i].x && !acc[i].reads && acc[i].type)
            arrput(*objects, ((Iron_SharedObject){ acc[i].type, acc[i].table, acc[i].root ? acc[i].root : acc[i].of, acc[i].in_global,
                                                     acc[i].global_name, acc[i].under || acc[i].held }));
    arrfree(acc);
    ctx_release(&c);
}

void iron_borrow_type_shared_objects(const Iron_Type *t, Iron_SharedObject **objects) {
    Reached *found = NULL;
    reached_of(t, false, &found);
    for (ptrdiff_t i = 0; i < arrlen(found); i++)
        arrput(*objects, ((Iron_SharedObject){ .decl = found[i].type, .table = found[i].table }));
    arrfree(found);
}

const Iron_Node *iron_borrow_global_key(const Iron_Node *g, const char *name) { return global_key(g, name); }

const Iron_Type *iron_borrow_global_type(const Iron_Node *g, const char *name) { return global_type(g, name); }

void iron_borrow_hidden_table(Iron_Program *program, bool on) {
    if (on) hidden_build(program);
    else hidden_free();
}

/* Does the task write what `sym` holds, on some path through its body? */
static bool task_may_write(Ctx *c, Iron_Node *task, const Iron_Symbol *sym) {
    if (task->kind != IRON_NODE_SPAWN) return false;
    Window w = { .c = c, .sym = sym, .writes_only = true, .active_on_entry = true, .may_writes = true };
    return run_window(w, task).found != NULL;
}

/* ── Other bindings of one handle ────────────────────────────────────────── */

typedef struct {
    const Iron_Node  *decl;
    bool              rebound;
} Rebind;

static bool rebind_visit(Iron_Visitor *v, Iron_Node *node) {
    Rebind *r = (Rebind *)v->ctx;
    if (r->rebound) return false;
    if (node->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *t = ((const Iron_AssignStmt *)node)->target;
        if (t && t->kind == IRON_NODE_IDENT && ((const Iron_Ident *)t)->resolved_sym &&
            ((const Iron_Ident *)t)->resolved_sym->decl_node == r->decl)
            r->rebound = true;
    }
    return !r->rebound;
}

/* Is the binding declared by `decl` given another value after it is made? */
static bool rebound(Ctx *c, const Iron_Node *decl) {
    Rebind r = { decl, false };
    Iron_Visitor v = { &r, rebind_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    return r.rebound;
}

typedef struct {
    Ctx              *c;
    const Iron_Node **set;      /* stb_ds: declarations that hold the handle */
    bool              grew;
} AliasScan;

static bool alias_in(const Iron_Node **set, const Iron_Node *d) {
    for (int i = 0; i < (int)arrlen(set); i++)
        if (set[i] == d) return true;
    return false;
}

/* `val b = a`: `b` holds every handle `a` does, for as long as neither is
 * given another value. */
static bool alias_visit(Iron_Visitor *v, Iron_Node *node) {
    AliasScan *a = (AliasScan *)v->ctx;
    const Iron_Node *init = NULL;
    if (node->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *d = (const Iron_ValDecl *)node;
        if (d->binding_count == 0 && !d->is_global) init = d->init;
    } else if (node->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *d = (const Iron_VarDecl *)node;
        if (!d->is_global) init = d->init;
    }
    if (!init || init->kind != IRON_NODE_IDENT) return true;
    const Iron_Symbol *from = ((const Iron_Ident *)init)->resolved_sym;
    if (!from || !from->decl_node) return true;
    /* One declaration, one binding: a local or a parameter. */
    int kind = (int)from->decl_node->kind;
    if (kind != IRON_NODE_VAL_DECL && kind != IRON_NODE_VAR_DECL && kind != IRON_NODE_PARAM)
        return true;
    if (global_of((const Iron_Ident *)init)) return true;
    bool has_from = alias_in(a->set, from->decl_node), has_to = alias_in(a->set, node);
    if (has_from == has_to) return true;
    const Iron_Node *other = has_from ? node : from->decl_node;
    /* A destructuring declares several bindings with one node. */
    if (other->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)other)->binding_count > 0)
        return true;
    if (rebound(a->c, node) || rebound(a->c, from->decl_node)) return true;
    arrput(a->set, other);
    a->grew = true;
    return true;
}

/* The declarations of the bindings that hold the handles `sym` does,
 * `sym`'s own left out (stb_ds; the caller frees it). Only what is certain
 * is followed: a binding initialized from another by name, neither of them
 * ever assigned again. */
static const Iron_Node **aliases_of(Ctx *c, const Iron_Symbol *sym) {
    if (!sym || !sym->decl_node) return NULL;
    AliasScan a = { c, NULL, true };
    arrput(a.set, sym->decl_node);
    for (int round = 0; a.grew && round < 16; round++) {
        a.grew = false;
        Iron_Visitor v = { &a, alias_visit, NULL };
        iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    }
    arrdel(a.set, 0);
    return a.set;
}

/* ── Captured `var`s ─────────────────────────────────────────────────────── */

/* A captured `var` is one cell both threads see. It races when the task
 * writes it and the code around uses it while the task may run, or the
 * other way round. A task that writes it and is awaited before anyone
 * looks is a way to hand a result back, and is left alone. */
static void check_captured_var(Ctx *c, Iron_SpawnStmt *spawn, const Iron_CaptureEntry *cap) {
    if (!cap->sym || iron_sync_type(cap->type)) return;
    char who[160], msg[400];
    task_name((const Iron_Node *)spawn, who, sizeof(who));
    const Iron_Node *inside = window(c, (Iron_Node *)spawn, NULL, cap->sym, true, false).found;
    if (inside) {
        /* A `var` declared again on the next turn is a new cell. */
        Window ow = { .c = c, .start = (Iron_Node *)spawn, .sym = cap->sym, .task_writes = true,
                      .renews = true };
        const Iron_Node *outside = run_window(ow, NULL).found;
        if (!outside || !report_once(c, inside)) return;
        snprintf(msg, sizeof(msg),
                 "%s writes the `var` `%s` while the code that started it may use it", who,
                 cap->name);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, inside->span, msg,
            "written by the task", outside->span,
            outside == (const Iron_Node *)spawn
                ? "started again here while the task of an earlier turn may still run"
                : "used here while the task may run",
            "return the value from the task and `await` it, or share it as a `Mutex` or an "
            "atomic");
        return;
    }
    const Iron_Node *outside = window(c, NULL, (Iron_Node *)spawn, cap->sym, true, true).found;
    if (!outside || !report_once(c, outside)) return;
    snprintf(msg, sizeof(msg), "`%s` is written while %s, which reads it, may be running",
             cap->name, who);
    iron_borrow_violation_labeled(
        c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, outside->span, msg,
        "written here", cap->span, "read by the task here",
        "write it after the `await`, or share it as a `Mutex` or an atomic");
}

/* ── Captures ────────────────────────────────────────────────────────────── */

/* The label of the other thread's use: `plain` when it names the binding
 * itself, and one that says so when it goes through another binding of
 * the same handle. */
static const char *use_label(Ctx *c, const Iron_Node *use, const Iron_Symbol *sym,
                             const char *plain, const char *when) {
    if (use->kind != IRON_NODE_IDENT || ((const Iron_Ident *)use)->resolved_sym == sym ||
        !((const Iron_Ident *)use)->name)
        return plain;
    char buf[240];
    snprintf(buf, sizeof(buf), "`%s` is the same handle, used here %s",
             ((const Iron_Ident *)use)->name, when);
    return iron_arena_strdup(c->arena, buf, strlen(buf));
}

/* Where a shared handle the task captured is also used by another thread:
 * by the code around a spawn while the task may run. The turns of a
 * parallel `for` all hold the handle: check_turns compares them. */
static void apart_build(Ctx *c, Iron_Node *task, const Iron_Symbol *sym);

static const Iron_Node *shared_use(Ctx *c, Iron_Node *task, const Iron_CaptureEntry *cap) {
    if (!cap->sym || task->kind != IRON_NODE_SPAWN) return NULL;
    /* An optional handle holds an object as a plain one does, and is given
     * others by the same statements (#3785). */
    const Iron_Type *held = cap->type && cap->type->kind == IRON_TYPE_NULLABLE ? cap->type->nullable.inner
                                                                               : cap->type;
    if (held && held->kind == IRON_TYPE_RC) {
        Window w = { .c = c, .start = task, .sym = cap->sym, .local_handles = true,
                     .task_writes = task_may_write(c, task, cap->sym),
                     .renews = binding_confined(c, cap->sym, task, true) };
        Publication pub;
        if (publication(c, (const Iron_SpawnStmt *)task, cap, &pub)) {
            w.pub = &pub;
            if (!c->if_built) {
                c->if_built = true;
                Iron_Visitor iv = { c, if_map_visit, NULL };
                iron_ast_walk((Iron_Node *)c->fn->decl, &iv);
            }
        }
        Window measure = { .c = c, .sym = cap->sym, .measuring = true };
        w.access = run_window(measure, task).access;
        const Iron_Node **outer = c->rc_also;
        c->rc_also = aliases_of(c, cap->sym);
        apart_build(c, task, cap->sym);
        const Iron_Node *use = run_window(w, NULL).found;
        hmfree(c->apart);
        arrfree(c->rc_also);
        c->rc_also = outer;
        return use;
    }
    c->also = aliases_of(c, cap->sym);
    Window w = { .c = c, .start = task, .sym = cap->sym,
                 .task_writes = task_may_write(c, task, cap->sym),
                 .renews = binding_renews(c, cap->sym, task) };
    const Iron_Node *use = run_window(w, NULL).found;
    arrfree(c->also);
    c->also = NULL;
    return use;
}

typedef struct {
    Ctx *c;
    const Iron_Node *task;
    Holders *h;
    const Iron_FlowBindings *inside;   /* the task's own bindings */
    const Iron_Node **parents;          /* stb_ds */
    /* The task is a turn of a parallel `for`: what it names from outside
     * the loop, every turn names, at the same time (#1830). */
    bool turns;
} HolderScan;

/* Is the binding one of the task's own? The variable of a parallel `for`
 * is each turn's own: the loop is the task, and declares it. */
static bool holder_own(const HolderScan *hs, Iron_FlowBinding b) {
    return iron_flow_binding_index(hs->inside, b) >= 0 || (hs->turns && b.decl && b.decl == hs->task);
}

/* How the task got a handle the checker has no identity for. */
static const char *holder_how(const Iron_Node *x) {
    if (x->kind == IRON_NODE_FIELD_ACCESS) return "a field";
    if (x->kind == IRON_NODE_INDEX) return "a list element";
    if (x->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = iron_flow_ident_binding(x).decl;
        if (d && d->kind == IRON_NODE_VAL_DECL) {
            const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
            if (vd->binding_count > 0) return "a tuple part";
            const Iron_Node *init = vd->init;
            if (init && init->kind == IRON_NODE_METHOD_CALL &&
                ((const Iron_MethodCallExpr *)init)->method &&
                strcmp(((const Iron_MethodCallExpr *)init)->method, "shared") == 0)
                return "a weak upgrade";
        }
    }
    return "a binding of its own";
}

/* One access of the task: through the handle expression `x`, or, when `x`
 * is NULL, to an object reached beyond one (call_accesses). */
typedef struct {
    const Iron_Node *param;
    bool found;
} LambdaParam;

static bool lambda_param_visit(Iron_Visitor *v, Iron_Node *n) {
    LambdaParam *k = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)n;
        for (int i = 0; i < le->param_count; i++) k->found |= le->params[i] == k->param;
    }
    return !k->found;
}

/* Is the declaration a parameter of a lambda of the function, or a local
 * that copies one by name: a `val` declared with it, a `var` declared
 * with it or assigned it? Each declaration is looked at once: a cycle of
 * `var`s that copy each other adds no value. */
static bool lambda_param_in(Ctx *c, const Iron_Node *d, const Iron_Node ***seen) {
    if (!d) return false;
    for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
        if ((*seen)[i] == d) return false;
    arrput(*seen, d);
    if (d->kind == IRON_NODE_VAL_DECL) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count || !vd->init || vd->init->kind != IRON_NODE_IDENT)
            return false;
        return lambda_param_in(c, iron_flow_ident_binding(vd->init).decl, seen);
    }
    if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        if (vd->is_global) return false;
        VarValues vv = { .decl = d };
        Iron_Visitor vis = { &vv, var_values_visit, var_values_post };
        iron_ast_walk((Iron_Node *)c->fn->decl, &vis);
        arrfree(vv.closures);
        if (vd->init) arrput(vv.values, (const Iron_Node *)vd->init);
        bool found = false;
        for (ptrdiff_t i = 0; i < arrlen(vv.values) && !found; i++)
            found = vv.values[i]->kind == IRON_NODE_IDENT &&
                    lambda_param_in(c, iron_flow_ident_binding(vv.values[i]).decl, seen);
        arrfree(vv.values);
        return found;
    }
    if (d->kind != IRON_NODE_PARAM) return false;
    LambdaParam k = { d, false };
    Iron_Visitor v = { &k, lambda_param_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    return k.found;
}

static bool lambda_param(Ctx *c, const Iron_Node *d) {
    const Iron_Node **seen = NULL;
    bool found = lambda_param_in(c, d, &seen);
    arrfree(seen);
    return found;
}

static void holder_record(HolderScan *hs, const Iron_Node *at, const Iron_Node *x, const void *type,
                          const Iron_Type *table, bool write, const Iron_Node *given, const Iron_Node *root,
                          bool shut, bool alone, int role) {
    const char *how = role == ROLE_BESIDE ? BESIDE_HOW
                      : !given && iron_borrow_run_block(at) ? "the value a block runs on"
                      : !given ? "what a call is given"
                      : root ? "a lock in what a call is given"
                      : given->kind == IRON_NODE_VAL_DECL ? "a lock global that a function it calls uses"
                      : "a lock a call is given";
    const Iron_Node *lock = given;
    /* Reached from a local that keeps everything it reaches to itself and
     * to this task: no other thread reaches the object, and a use of that
     * local by the starter is found by the capture's own window. */
    const Iron_Node *from_value = x ? (x->kind != IRON_NODE_IDENT ? x : NULL) : root;
    const Iron_Symbol *through = NULL;
    if (from_value) {
        const Iron_Ident *rid = place_root(from_value);
        bool own = rid && holder_own(hs, iron_flow_ident_binding((const Iron_Node *)rid));
        /* A capture from outside a loop the spawn is in is the same one
         * for the task of every turn. */
        if (rid && (own || (!hs->turns && rid->resolved_sym &&
                            once_per(hs->c, rid->resolved_sym->decl_node, hs->task))) &&
            reached_privately(hs->c, (const Iron_Node *)rid, own ? NULL : hs->task)) {
            /* (That window has nothing to find in a value that threads may
             * share as it is: what it reaches, it reaches under locks.) */
            if (own || reached_open((const Iron_Node *)rid, type) ||
                !construction_mixes(hs->c, rid->resolved_sym, type)) return;
            through = rid->resolved_sym;
        }
    }
    if (x) {
        /* A binding from outside the task is a capture, whose identity the
         * capture's own window follows. */
        bool known = x->kind == IRON_NODE_IDENT && !holder_own(hs, iron_flow_ident_binding(x));
        bool read_guard = false;
        if (known && lambda_param(hs->c, iron_flow_ident_binding(x).decl)) {
            /* A parameter of a lambda around the task holds what each
             * call gives it: any object of its type the function names,
             * a new one included (#2353). */
            how = "a parameter of the lambda around it";
        } else if (known) {
            /* A capture holding a new object nothing but the task holds. */
            if (!hs->turns && binding_renews(hs->c, ((const Iron_Ident *)x)->resolved_sym, hs->task))
                return;
            /* The object the capture holds is known when the binding was
             * made from a new one or copies one that was (#2553). Every
             * turn of a parallel `for` holds the capture itself, and a
             * turn that writes it is found by that. */
            how = hs->turns ? NULL : starter_how(hs->c, x, 0);
        } else if ((lock = reach_lock(hs->c, x, &read_guard)) && !(read_guard && write)) {
            how = "a lock guard";
        } else if (lock) {
            /* A write through what a read guard hands out is not ordered
             * against the other readers. */
            lock = NULL;
            how = "a read guard";
        } else {
            /* An object of the task's own. */
            if (x->kind == IRON_NODE_IDENT && task_local_private(hs->c, iron_flow_ident_binding(x).decl))
                return;
            if (hs->turns && x->kind == IRON_NODE_IDENT &&
                turn_local_private(hs->c, iron_flow_ident_binding(x).decl))
                return;
            /* The element of this turn, which may be the handle another
             * turn's element is. */
            how = hs->turns && x->kind == IRON_NODE_IDENT && iron_flow_ident_binding(x).decl == hs->task
                      ? "the loop variable" : holder_how(x);
        }
    } else if (!given && root) {
        /* Reached from what a guard hands out. */
        bool read_guard = false;
        const Iron_Node *held = reach_lock(hs->c, root, &read_guard);
        if (held && !(read_guard && write)) {
            lock = held;
            how = "a lock guard";
        } else if (held) {
            how = "a read guard";
        }
    }
    const Iron_Node *from = NULL;
    if (x && how && x->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = iron_flow_ident_binding(x).decl;
        const Iron_Node *init = d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count
                                    ? ((const Iron_ValDecl *)d)->init : NULL;
        if (init && init->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)init;
            const Iron_Type *rt = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
            if (is_named_object(rt, "Channel") && mc->method && iron_channel_receives(mc->method))
                from = mc->object;
        }
    }
    const Iron_Symbol *sym = x && x->kind == IRON_NODE_IDENT &&
                                     !holder_own(hs, iron_flow_ident_binding(x))
                                 ? ((const Iron_Ident *)x)->resolved_sym : NULL;
    alone = alone || guard_alone(hs->c, x ? x : root, type, write);
    HolderUse *have = NULL;
    for (ptrdiff_t i = 0; i < arrlen(hs->h->uses); i++) {
        HolderUse *u = &hs->h->uses[i];
        if (u->type == type && !u->table == !table && !tables_differ(u->table, table) && !u->how == !how && !u->lock == !lock &&
            (!lock || same_place(u->lock, lock)) && !u->from == !from &&
            (!from || same_place(u->from, from)) &&
            u->sym == sym && u->shut == shut && u->alone == alone && u->through == through && u->role == role)
            have = u;
    }
    if (!have) {
        HolderUse u = { type, NULL, at, how, lock, write, from, sym, table, shut, alone, through, role };
        arrput(hs->h->uses, u);
    } else if (write && !have->write) {
        have->write = true;
        have->at = at;
        have->how = how;
    }
}

/* The blocks the task runs: those of its own code, and of what it holds. */
static void holder_runs(HolderScan *hs, const Iron_Node *n) {
    const Iron_BlockRun *runs = runs_of(hs->c, n);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) {
        /* (The starter makes the copies the task is given.) */
        if (n == hs->task && runs[i].when != IRON_RUN_TASK) continue;
        CallAccess *acc = NULL;
        call_accesses(hs->c, runs[i].run, &acc);
        callee_sent_accesses(hs->c, runs[i].run, &acc);
        for (ptrdiff_t k = 0; k < arrlen(acc); k++)
            if (!acc[k].idle) holder_record(hs, runs[i].run, acc[k].x, acc[k].type, table_of_access(&acc[k]), !acc[k].reads,
                          acc[k].lock, acc[k].root, acc[k].shut, acc[k].alone, access_role(&acc[k]));
        arrfree(acc);
    }
}

static bool holder_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    HolderScan *hs = v->ctx;
    holder_runs(hs, n);
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_Node *x = ((const Iron_FieldAccess *)n)->object;
        const void *type = object_of_handle(x);
        if (type) {
            bool write = is_var_argument(n);
            const Iron_Node *child = n;
            for (ptrdiff_t i = arrlen(hs->parents) - 1; i >= 0; i--) {
                const Iron_Node *p = hs->parents[i];
                if ((p->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)p)->object == child) ||
                    (p->kind == IRON_NODE_INDEX && ((const Iron_IndexExpr *)p)->object == child)) {
                    child = p;
                    if (is_var_argument(child)) write = true;
                    continue;
                }
                if ((p->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)p)->target == child) ||
                    (p->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)p)->object == child))
                    write = true;
                break;
            }
            holder_record(hs, n, x, type, table_of_handle(x), write, NULL, NULL, false, false, ROLE_ANY);
        }
    }
    /* A place the node writes in an object: given to a `var` parameter,
     * or changed by a method named through its type (#2168). */
    const Iron_Node **through = NULL;
    handle_writes(hs->c, hs->c->summaries, n, true, &through);
    for (ptrdiff_t i = 0; i < arrlen(through); i++) {
        const void *type = object_of_handle(through[i]);
        if (type) holder_record(hs, n, through[i], type, table_of_handle(through[i]), true, NULL, NULL, false, false, ROLE_ANY);
    }
    arrfree(through);
    /* A method called on a handle, or a handle given to a function, may
     * write the object, and what it reaches beyond it (#1296). */
    CallAccess *acc = NULL;
    call_accesses(hs->c, n, &acc);
    /* What the task sends, the thread that takes it may write. A value
     * made in the send, new at every depth, is an object nothing else
     * names: the task never reaches it, and whoever takes it holds the
     * only handle (#1408). */
    const Iron_Node *sent = sent_access(hs->c, n);
    if (sent) value_accesses(hs->c, sent, &acc);
    callee_sent_accesses(hs->c, n, &acc);
    for (ptrdiff_t i = 0; i < arrlen(acc); i++)
        if (!acc[i].idle) holder_record(hs, n, acc[i].x, acc[i].type, table_of_access(&acc[i]), !acc[i].reads, acc[i].lock, acc[i].root,
                      acc[i].shut, acc[i].alone, access_role(&acc[i]));
    arrfree(acc);
    arrput(hs->parents, (const Iron_Node *)n);
    return true;
}

static void holder_scan_post(Iron_Visitor *v, Iron_Node *n) {
    HolderScan *hs = v->ctx;
    if (arrlen(hs->parents) && arrlast(hs->parents) == n) (void)arrpop(hs->parents);
}

static const char *type_name_of(const void *decl) {
    const Iron_Node *d = decl;
    const char *name = !d ? NULL : d->kind == IRON_NODE_INTERFACE_DECL ? ((const Iron_InterfaceDecl *)d)->name
                                                                       : ((const Iron_ObjectDecl *)d)->name;
    return name ? name : "?";
}

/* Which handle was copied out of a freshly initialized local aggregate?
 * The extraction immediately follows the construction. No call, list
 * mutation or second execution of the construction can intervene. */
static const Iron_Node *extracted_name(Ctx *c, const Iron_Block *block, int before,
                                       const Iron_Node *holder) {
    if (before < 2 || !holder || holder->kind != IRON_NODE_VAL_DECL) return NULL;
    const Iron_Node *x = ((const Iron_ValDecl *)holder)->init;
    if (!x || (x->kind != IRON_NODE_INDEX && x->kind != IRON_NODE_FIELD_ACCESS) ||
        !object_of_handle(x)) return NULL;
    const Iron_Node *base = x->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)x)->object
                          : ((const Iron_FieldAccess *)x)->object;
    /* Indexing a shared list is lowered to list.items[index]. Match it
     * below only against a shared list literal at the declaration. */
    bool list_field = x->kind == IRON_NODE_INDEX && base && base->kind == IRON_NODE_FIELD_ACCESS;
    if (list_field) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)base;
        if (!fa->field || strcmp(fa->field, "items")) return NULL;
        base = fa->object;
    }
    const Iron_Node *aggregate = iron_flow_ident_binding(base).decl;
    if (!aggregate || aggregate->kind != IRON_NODE_VAL_DECL) return NULL;
    if (block->stmts[before - 1] != holder || block->stmts[before - 2] != aggregate) return NULL;
    const Iron_Node *init = ((const Iron_ValDecl *)aggregate)->init;
    if (!init) return NULL;
    if (list_field) {
        if (init->kind != IRON_NODE_RC || !((const Iron_RcExpr *)init)->list_literal) return NULL;
        init = ((const Iron_RcExpr *)init)->list_literal;
    } else {
        init = new_behind_handle(init);
    }
    const Iron_Node *value = NULL;
    if (x->kind == IRON_NODE_INDEX && init->kind == IRON_NODE_ARRAY_LIT) {
        const Iron_ArrayLit *list = (const Iron_ArrayLit *)init;
        const Iron_Node *idx = ((const Iron_IndexExpr *)x)->index;
        for (int i = 0; i < list->element_count; i++)
            if (!list->elements[i] || list->elements[i]->kind != IRON_NODE_IDENT) return NULL;
        long long slot;
        if (!list->size && idx && idx->kind == IRON_NODE_INT_LIT && literal_of(idx, &slot) &&
            slot >= 0 && slot < list->element_count) value = list->elements[slot];
    } else if (x->kind == IRON_NODE_FIELD_ACCESS && init->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ctor = (const Iron_CallExpr *)init;
        const Iron_Symbol *type = ctor->callee && ctor->callee->kind == IRON_NODE_IDENT
                                    ? ((const Iron_Ident *)ctor->callee)->resolved_sym : NULL;
        if (!type || type->sym_kind != IRON_SYM_TYPE || !type->type ||
            !type->type->has_user_copy_cached || type->type->has_user_copy_transitive ||
            ctor->desugared || ctor->arg_count != 1)
            return NULL;
        const Iron_Node *d = iron_borrow_call_target(c->summaries, init);
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)x;
        const Iron_Field *field = iron_thread_field(fa, NULL);
        if (!field || field->is_var) return NULL;
        /* Without an init, the arguments initialize the fields in order. */
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)type->decl_node;
        if (d || !od || od->kind != IRON_NODE_OBJECT_DECL || od->extends_name ||
            od->field_count != 1 || od->fields[0] != (const Iron_Node *)field) return NULL;
        value = ctor->args[0];
    }
    if (!value || value->kind != IRON_NODE_IDENT || !object_of_handle(value)) return NULL;
    const Iron_Node *d = iron_flow_ident_binding(value).decl;
    if (d && d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var) return value;
    return d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global &&
           !((const Iron_ValDecl *)d)->binding_count ? value : NULL;
}

static const Iron_Node *extracted_handle(Ctx *c, const Iron_Block *block, int before,
                                         const Iron_Node *holder) {
    const Iron_Node *name = extracted_name(c, block, before, holder);
    return name ? iron_flow_ident_binding(name).decl : NULL;
}

static bool sources_visit(Iron_Visitor *v, Iron_Node *n) {
    Ctx *c = v->ctx;
    if (n->kind != IRON_NODE_BLOCK) return true;
    const Iron_Block *b = (const Iron_Block *)n;
    for (int i = 1; i < b->stmt_count; i++) {
        const Iron_Node *d = b->stmts[i];
        if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count) continue;
        const Iron_Node *name = extracted_name(c, b, i + 1, d);
        if (name) hmput(c->sources, (const Iron_Node *)((const Iron_ValDecl *)d)->init, name);
    }
    return true;
}

/* `init`, a field or an element that a `val` is declared with: the name of
 * the object it is, when the container was made from that name just before
 * (extracted_name). The `val` is then a copy of that name. */
static const Iron_Node *handle_source(Ctx *c, const Iron_Node *init) {
    if (!init || (init->kind != IRON_NODE_FIELD_ACCESS && init->kind != IRON_NODE_INDEX)) return NULL;
    if (!c->sources_built) {
        c->sources_built = true;
        Iron_Visitor v = { c, sources_visit, NULL };
        iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    }
    ptrdiff_t at = hmgeti(c->sources, init);
    return at >= 0 ? c->sources[at].value : NULL;
}

/* What a task does with the capture `sym`, when that is only to read and
 * write plain fields of the object: their names. */
typedef struct {
    Ctx *c;
    const Iron_Node *task;
    const Iron_Symbol *sym;
    const Iron_Node **parents;   /* stb_ds */
    const char **fields;         /* stb_ds */
    bool inside, other;
} ApartScan;

static const char *plain_field_of(const Iron_Node *id, const Iron_Node *parent) {
    if (!parent || parent->kind != IRON_NODE_FIELD_ACCESS) return NULL;
    const Iron_FieldAccess *fa = (const Iron_FieldAccess *)parent;
    return fa->object == id && plain_field(fa->resolved_type) ? fa->field : NULL;
}

static bool apart_visit(Iron_Visitor *v, Iron_Node *n) {
    ApartScan *a = v->ctx;
    const Iron_Node *parent = arrlen(a->parents) ? arrlast(a->parents) : NULL;
    if (n == a->task) {
        if (!a->inside) return false;
    }
    if (n->kind == IRON_NODE_IDENT && object_of_handle(n)) {
        const char *f = plain_field_of(n, parent);
        if (a->inside && ((const Iron_Ident *)n)->resolved_sym == a->sym) {
            if (f) arrput(a->fields, f);
            else a->other = true;
        } else if (!a->inside && f) {
            bool touched = false;
            for (ptrdiff_t i = 0; i < arrlen(a->fields); i++) touched |= strcmp(a->fields[i], f) == 0;
            if (!touched) hmput(a->c->apart, (const Iron_Node *)n, 1);
        }
    }
    arrput(a->parents, (const Iron_Node *)n);
    return true;
}

static void apart_post(Iron_Visitor *v, Iron_Node *n) {
    ApartScan *a = v->ctx;
    if (arrlen(a->parents) && arrlast(a->parents) == n) (void)arrpop(a->parents);
}

/* The task holds its object through a handle read out of a container
 * (handle_source) and only touches plain fields of it: another name of the
 * object may reach its other fields beside the task. */
static void apart_build(Ctx *c, Iron_Node *task, const Iron_Symbol *sym) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_VAL_DECL || !handle_source(c, ((const Iron_ValDecl *)d)->init)) return;
    ApartScan a = { .c = c, .task = task, .sym = sym, .inside = true };
    Iron_Visitor v = { &a, apart_visit, apart_post };
    iron_ast_walk(task, &v);
    if (!a.other && arrlen(a.fields)) {
        a.inside = false;
        iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    }
    arrfree(a.parents);
    arrfree(a.fields);
}

/* Ptr.of and Ptr.cast are compiler builtins in the Ptr namespace. */
static const Iron_Node *ptr_argument(const Iron_Node *x, const char *method) {
    if (!x || x->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)x;
    return mc->object && mc->object->kind == IRON_NODE_IDENT &&
           !strcmp(((const Iron_Ident *)mc->object)->name, "Ptr") && mc->method &&
           !strcmp(mc->method, method) && mc->arg_count == 1 ? mc->args[0] : NULL;
}

/* The first observable effect of this helper writes a scalar field of
 * this particular global. Taking its address and retaining it in a val
 * is inert. An offset, a different pointee type or a conditional store
 * cannot establish this relation. The caller's cache key reads it too. */
const Iron_Field *iron_borrow_stored_global_write(const Iron_Node *d, const Iron_Ident **id) {
    if (!d || d->kind != IRON_NODE_FUNC_DECL) return NULL;
    const Iron_FuncDecl *fn = (const Iron_FuncDecl *)d;
    const Iron_Block *body = (const Iron_Block *)fn->body;
    if (fn->param_count || !body || body->kind != IRON_NODE_BLOCK || body->stmt_count < 2 ||
        body->stmts[0]->kind != IRON_NODE_VAL_DECL || body->stmts[1]->kind != IRON_NODE_ASSIGN)
        return NULL;
    const Iron_ValDecl *p = (const Iron_ValDecl *)body->stmts[0];
    const Iron_AssignStmt *store = (const Iron_AssignStmt *)body->stmts[1];
    if (p->binding_count || !p->init || !store->target || store->target->kind != IRON_NODE_FIELD_ACCESS ||
        !store->value || store->value->kind != IRON_NODE_INT_LIT) return NULL;
    const Iron_FieldAccess *fa = (const Iron_FieldAccess *)store->target;
    if (iron_flow_ident_binding(fa->object).decl != body->stmts[0] ||
        !iron_type_is_integer(fa->resolved_type)) return NULL;
    const Iron_Node *cast_arg = ptr_argument(p->init, "cast");
    const Iron_Node *arg = ptr_argument(cast_arg ? cast_arg : p->init, "of");
    if (!arg || arg->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Ident *g = (const Iron_Ident *)arg;
    const Iron_Type *t = ((const Iron_ExprNode *)fa->object)->resolved_type;
    if (!global_of(g) || !t || t->kind != IRON_TYPE_PTR || !t->ptr.is_unchecked ||
        !g->resolved_type || g->resolved_type->kind != IRON_TYPE_OBJECT ||
        !iron_type_equals(g->resolved_type, t->ptr.pointee)) return NULL;
    *id = g;
    return iron_thread_field(fa, NULL);
}

typedef struct {
    const Iron_Field *field;
    const Iron_Node *holder;
    const char *global;   /* through a pointer: the global's name */
    bool write, through_pointer;
} ScalarAccess;

/* A statement whose first payload access is to a named scalar field.
 * For a store, the right side cannot run code before the write. For a
 * call, the first argument is evaluated before the call runs. */
static ScalarAccess first_field_access(Ctx *c, const Iron_Node *stmt) {
    ScalarAccess access = {0};
    const Iron_Node *x = NULL;
    access.write = stmt->kind == IRON_NODE_ASSIGN;
    if (access.write) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)stmt;
        if (!a->value || a->value->kind != IRON_NODE_INT_LIT) return access;
        x = a->target;
    } else if (stmt->kind == IRON_NODE_RETURN) {
        x = ((const Iron_ReturnStmt *)stmt)->value;
    } else if (stmt->kind == IRON_NODE_VAL_DECL) {
        x = ((const Iron_ValDecl *)stmt)->init;
    } else if (stmt->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)stmt;
        if (!call->arg_count) {
            const Iron_Ident *id = NULL;
            access.field = iron_borrow_stored_global_write(iron_borrow_callee_of(c->summaries, stmt), &id);
            if (access.field) {
                access.holder = global_of(id);
                access.global = id->name;
                access.write = access.through_pointer = true;
            }
            return access;
        }
        const Iron_Node *callee = iron_borrow_callee_of(c->summaries, stmt);
        if (callee && callee->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)callee)->body)
            x = call->args[0];
    }
    if (!x || x->kind != IRON_NODE_FIELD_ACCESS) return access;
    const Iron_FieldAccess *fa = (const Iron_FieldAccess *)x;
    if (!fa->object || fa->object->kind != IRON_NODE_IDENT ||
        !iron_type_is_integer(fa->resolved_type)) return access;
    const Iron_Ident *root = (const Iron_Ident *)fa->object;
    if (!global_of(root) && !object_of_handle(fa->object)) return access;
    access.holder = iron_flow_ident_binding(fa->object).decl;
    access.field = iron_thread_field(fa, NULL);
    return access;
}

/* The first worker and starter accesses after a spawn have no intervening
 * join or publication. Compare the actual scalar field on the actual
 * stored object. Merely copying a handle is not a payload access. */
static void check_first_field_conflict(Ctx *c, const Iron_SpawnStmt *sp) {
    const Iron_Node *decl = c->fn->decl;
    const Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->body
                          : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->body
                          : NULL;
    if (!body || body->kind != IRON_NODE_BLOCK || !sp->body || sp->body->kind != IRON_NODE_BLOCK)
        return;
    const Iron_Block *outer = (const Iron_Block *)body, *inner = (const Iron_Block *)sp->body;
    if (!inner->stmt_count) return;
    ScalarAccess a = first_field_access(c, inner->stmts[0]);
    if (!a.field || !a.holder) return;
    for (int i = 0; i + 1 < outer->stmt_count; i++) {
        const Iron_Node *s = outer->stmts[i];
        if (s->kind == IRON_NODE_VAL_DECL) s = ((const Iron_ValDecl *)s)->init;
        if (s != (const Iron_Node *)sp) continue;
        ScalarAccess b = first_field_access(c, outer->stmts[i + 1]);
        if (b.field != a.field || !b.holder || !(a.write || b.write)) return;
        bool global = a.through_pointer || b.through_pointer;
        if (global) {
            /* (Two names of one destructuring are taken for one global.) */
            const char *name = a.through_pointer ? a.global : b.global;
            if (a.holder != b.holder || global_is_guarded(a.holder, name)) return;
        } else {
            if (a.holder == b.holder ||
                (extracted_handle(c, outer, i, a.holder) != b.holder &&
                 extracted_handle(c, outer, i, b.holder) != a.holder)) return;
        }
        char msg[400];
        snprintf(msg, sizeof(msg), "task `%s` and its starter access the same field `%s` %s",
                 sp->name, a.field->name, global ? "of a global written through its stored address"
                                                 : "through two handles of the same object");
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags,
                                      global ? IRON_ERR_BORROW_GLOBAL_RACE : IRON_ERR_BORROW_NOT_SENDABLE,
                                      outer->stmts[i + 1]->span, msg, "accessed here after spawn",
                                      inner->stmts[0]->span, "accessed by the task here",
                                      "await the task before this access");
        return;
    }
}

/* A task that reaches objects only through captures it publishes with one
 * signal has made all its accesses before that signal. */
static bool published_once(Ctx *c, const Iron_SpawnStmt *sp, const Holders *h, Publication *pub) {
    memset(pub, 0, sizeof(*pub));
    for (ptrdiff_t i = 0; i < arrlen(h->uses); i++) {
        const Iron_CaptureEntry *cap = NULL;
        for (int k = 0; h->uses[i].sym && k < sp->capture_count; k++)
            if (sp->captures[k].sym == h->uses[i].sym) cap = &sp->captures[k];
        Publication p;
        if (!cap || !publication(c, sp, cap, &p) || (pub->flag && pub->flag != p.flag)) return false;
        *pub = p;
    }
    if (!arrlen(h->uses)) return false;
    if (!c->if_built) {
        c->if_built = true;
        Iron_Visitor iv = { c, if_map_visit, NULL };
        iron_ast_walk((Iron_Node *)c->fn->decl, &iv);
    }
    return true;
}

/* A task that reaches an object with no identity, and an access in the
 * window to an object of its type. */
/* What the source shows of the node that uses the object. */
static const char *beside_label(const Iron_Node *other, char *buf, size_t size) {
    char what[200];
    if (!iron_borrow_run_text(other, what, sizeof(what))) return "used here while the task may run";
    snprintf(buf, size, "used by %s, while the task may run", what);
    return buf;
}

static void check_holders(Ctx *c, Iron_Node *task) {
    if (task->kind != IRON_NODE_SPAWN) return;
    Iron_Arena scratch = iron_arena_create(4096);
    Holders h = { 0 };
    HolderScan hs = { c, task, &h, iron_flow_bindings(task, &scratch), NULL, false };
    Iron_Visitor v = { &hs, holder_scan_visit, holder_scan_post };
    iron_ast_walk(task, &v);
    arrfree(hs.parents);
    if (arrlen(h.uses)) {
        Window w = { .c = c, .start = task, .holders = &h };
        Publication pub;
        if (published_once(c, (const Iron_SpawnStmt *)task, &h, &pub)) w.pub = &pub;
        c->holder_hit = NULL;
        c->holder_starter = NULL;
        const Iron_Node *other = run_window(w, NULL).found;
        const HolderUse *u = c->holder_hit;
        if (other && u && report_once(c, other)) {
            char who[160], msg[640], related[240];
            task_name(task, who, sizeof(who));
            const char *name = type_name_of(u->type);
            if (other == task) {
                snprintf(msg, sizeof(msg),
                         "%s uses a `shared %s` it reaches through %s, and is started again "
                         "while the task of an earlier turn may still run and use the same one",
                         who, name, u->how);
                snprintf(related, sizeof(related), "%s by the task here, through %s",
                         u->write ? "written" : "read", u->how);
            } else if (u->how && !c->holder_starter) {
                snprintf(msg, sizeof(msg),
                         "%s reaches a `shared %s` through %s, so the checker cannot tell it "
                         "from the `%s` used here while the task may run",
                         who, name, u->how, name);
                snprintf(related, sizeof(related), "%s by the task here, through %s",
                         u->write ? "written" : "read", u->how);
            } else {
                snprintf(msg, sizeof(msg),
                         "this `%s` is reached through %s, so the checker cannot tell it from "
                         "the `shared %s` %s uses while it may run",
                         name, c->holder_starter ? c->holder_starter : "another binding", name, who);
                snprintf(related, sizeof(related), "%s by the task here",
                         u->write ? "written" : "read");
            }
            char help[320], beside[260];
            snprintf(help, sizeof(help),
                     "`await` the task before this access, share the object as `Mutex[%s]`, "
                     "or give the task a private copy",
                     name);
            iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE,
                                          other->span, msg,
                                          other == task ? "started again here"
                                                        : beside_label(other, beside, sizeof(beside)),
                                          u->at->span, related, help);
        }
    }
    arrfree(h.uses);
    iron_arena_free(&scratch);
}

static bool is_thread_scope(const Iron_Node *node);
static void build_homes(Ctx *c);

/* ── Tasks a callee leaves running (#2555, #2557) ────────────────────────── */

/* A function that leaves a task running is, for its caller, a `spawn`: what
 * the caller does after the call it does beside the task. The summary of
 * the function says which objects the task reaches that the caller may hold
 * (`task-reads(T)`, `task-writes(T)`), by their type: how the task got the
 * handle (a field of a parameter, what a call returned, a parameter of a
 * lambda) gives it no identity in the caller. A function value the callee
 * makes may start its task whenever it is called, so it counts as started
 * where the value is made, as a lambda that is handed on does. So does the
 * name of such a function used as a value. */
static const Iron_Node *started_by(const Iron_BorrowSummaries *table, const Iron_Node *n) {
    const Iron_Node *d = NULL;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        d = iron_borrow_call_target(table, n);
        /* `val f = go`, then `f(h)`. */
        const Iron_Node *held = NULL;
        if (!d && iron_borrow_value_call(table, n, &held)) {
            /* `val f = go` of the program, or a list of such functions,
             * or a `var`: what the global may hold (#3673). */
            const Iron_Node *callee = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : NULL;
            if (!held) held = iron_borrow_global_callee(table, callee);
            if (!held) held = iron_borrow_global_code(table, callee);
            d = held;
        }
    } else if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION) d = sym->decl_node;
        else if (sym) d = iron_borrow_code_of_global(table, sym->decl_node);
    }
    return d && (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL) ? d : NULL;
}

static const Iron_BorrowSummary *task_facts_of(const Iron_BorrowSummaries *table, const Iron_Node *n) {
    const Iron_Node *d = started_by(table, n);
    if (!d) return NULL;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, d);
    for (int i = 0; s && i < s->task_fact_count; i++)
        if (iron_task_fact_object(s->task_facts[i].kind)) return s;
    return NULL;
}

/* The name a call calls is part of the call, not a function value. */
static void called_name(Ctx *c, const Iron_Node *callee) {
    if (callee && callee->kind == IRON_NODE_IDENT) hmput(c->callee_names, callee, 1);
}

typedef struct {
    const Iron_Node *decl;
    const Iron_Node **callees;    /* stb_ds */
    int named;
} OnlyCalled;

static bool only_called_visit(Iron_Visitor *v, Iron_Node *n) {
    OnlyCalled *o = v->ctx;
    if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *callee = ((const Iron_CallExpr *)n)->callee;
        if (callee && iron_flow_ident_binding(callee).decl == o->decl) arrput(o->callees, callee);
    }
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == o->decl) o->named++;
    return true;
}

/* `val f = go`, where `f` is only called: the task starts at those calls
 * (started_by), not where `go` is named. */
static void bound_name(Ctx *c, const Iron_Node *decl) {
    const Iron_ValDecl *vd = (const Iron_ValDecl *)decl;
    if (vd->is_global || vd->binding_count || !vd->init || vd->init->kind != IRON_NODE_IDENT ||
        !((const Iron_Ident *)vd->init)->resolved_sym ||
        (((const Iron_Ident *)vd->init)->resolved_sym->sym_kind != IRON_SYM_FUNCTION &&
         !iron_borrow_global_code(c->summaries, vd->init)))
        return;
    OnlyCalled o = { .decl = decl };
    Iron_Visitor v = { &o, only_called_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    /* What stands for a global (iron_borrow_global_code) is its declaration
     * alone: whoever reads the global has the function. */
    const Iron_Node *body = c->fn->decl->kind == IRON_NODE_FUNC_DECL
                                ? ((const Iron_FuncDecl *)c->fn->decl)->body : NULL;
    bool alone = body && body->kind == IRON_NODE_BLOCK && ((const Iron_Block *)body)->stmt_count == 1 &&
                 ((const Iron_Block *)body)->stmts[0] == decl;
    if (!alone && o.named == (int)arrlen(o.callees)) called_name(c, vd->init);
    arrfree(o.callees);
}

typedef struct {
    const Iron_Symbol *sym;
    bool found;
} NamesSymbol;

static bool names_symbol_visit(Iron_Visitor *v, Iron_Node *n) {
    NamesSymbol *s = v->ctx;
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym == s->sym) s->found = true;
    return !s->found;
}

static bool names_symbol(const Iron_Node *n, const Iron_Symbol *sym) {
    NamesSymbol s = { sym, false };
    Iron_Visitor v = { &s, names_symbol_visit, NULL };
    iron_ast_walk((Iron_Node *)n, &v);
    return s.found;
}

/* May a value of the type hold a handle to an object named `name`, in a
 * lock, a channel or behind a pointer too, or a function or an interface
 * value, which may hold anything? */
static bool type_brings_in(const Iron_Type *t, const char *name, const void ***seen, int depth) {
    if (!t || depth > 64) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_FUNC: case IRON_TYPE_INTERFACE: case IRON_TYPE_GENERIC_PARAM: return true;
        case IRON_TYPE_NULLABLE: return type_brings_in(t->nullable.inner, name, seen, depth + 1);
        case IRON_TYPE_RC:       return type_brings_in(t->rc.inner, name, seen, depth + 1);
        case IRON_TYPE_WEAK_RC:  return type_brings_in(t->weak_rc.inner, name, seen, depth + 1);
        case IRON_TYPE_PTR:      return type_brings_in(t->ptr.pointee, name, seen, depth + 1);
        case IRON_TYPE_VIEW:     return true;
        case IRON_TYPE_ARRAY:    return type_brings_in(t->array.elem, name, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (type_brings_in(t->tuple.elem_types[i], name, seen, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                    if (type_brings_in(t->enu.variant_payload_types[v][k], name, seen, depth + 1)) return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || !od->name || names_meet(od->name, name)) return true;
            if ((t->object.elem && type_brings_in(t->object.elem, name, seen, depth + 1)) ||
                (t->object.elem2 && type_brings_in(t->object.elem2, name, seen, depth + 1))) return true;
            /* The runtime's own types hold their element and nothing else. */
            if (iron_sync_type(t)) return false;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return false;
            arrput(*seen, (const void *)od);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && type_brings_in(f->resolved_type, name, seen, depth + 1)) return true;
            }
            return false;
        }
        default: return false;
    }
}

static bool type_brings(const Iron_Type *t, const char *name) {
    const void **seen = NULL;
    bool found = type_brings_in(t, name, &seen, 0);
    arrfree(seen);
    return found;
}

static bool globals_bring(const Iron_BorrowGlobal *g, int count, const char *name) {
    for (int i = 0; i < count; i++)
        if (!g[i].decl || type_brings(global_type(g[i].decl, g[i].name), name)) return true;
    return false;
}

/* What a start is given: the receiver first, then the arguments. */
typedef struct {
    const Iron_Node *recv;
    Iron_Node *const *args;
    int count;
} StartArgs;

static StartArgs start_args(const Iron_Node *n) {
    StartArgs a = { 0 };
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Symbol *sym = mc->object && mc->object->kind == IRON_NODE_IDENT
                                     ? ((const Iron_Ident *)mc->object)->resolved_sym : NULL;
        if (!sym || sym->sym_kind != IRON_SYM_TYPE) a.recv = mc->object;
        a.args = mc->args;
        a.count = mc->arg_count;
    } else if (n->kind == IRON_NODE_CALL) {
        a.args = ((const Iron_CallExpr *)n)->args;
        a.count = ((const Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        a.args = ((const Iron_ConstructExpr *)n)->args;
        a.count = ((const Iron_ConstructExpr *)n)->arg_count;
    }
    return a;
}

/* May the task of the start hold an object `name` that it does not have
 * from what the start is given, or that its result hands back? */
static bool start_reaches_out(const Iron_Node *n, const Iron_BorrowSummary *s, const char *name) {
    if (n->kind == IRON_NODE_IDENT) return true;
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    if (t && t->kind != IRON_TYPE_VOID && type_brings(t, name)) return true;
    return s->reads_globals || s->writes_globals || s->touches_guarded || s->handle_lock || s->runs_unknown ||
           globals_bring(s->read_globals, s->read_global_count, name) ||
           globals_bring(s->written_globals, s->written_global_count, name);
}

/* Can the code around the start `n` hold an object of the type `name` that
 * the callee's task reaches? The callee has it from what it is given, from
 * a global, or gives it back. An argument that is new at every depth is
 * the callee's alone, unless its own `drop` block runs in the code around
 * the start. Otherwise the object was made and kept in there. */
static bool ends_with_block(Ctx *c, const Iron_Type *t) {
    const Iron_Node **blocks = iron_borrow_runs_any(c->summaries) ? iron_borrow_operand_blocks_of(t) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++)
        if (iron_borrow_block_touches(c->summaries, blocks[i])) return true;
    return false;
}

static bool start_shares(Ctx *c, const Iron_Node *n, const Iron_BorrowSummary *s, const char *name) {
    if (start_reaches_out(n, s, name)) return true;
    StartArgs a = start_args(n);
    for (int i = a.recv ? -1 : 0; i < a.count; i++) {
        const Iron_Node *arg = i < 0 ? a.recv : a.args[i];
        if (!arg) return true;
        const Iron_Type *t = ((const Iron_ExprNode *)arg)->resolved_type;
        if (type_brings(t, name) && (!fresh_in(c, arg, 0, true) || ends_with_block(c, t))) return true;
    }
    return false;
}

/* The one local every object `name` of the task is reached from, when it
 * keeps them to itself and to such tasks (own_root); NULL otherwise. */
static const Iron_Symbol *start_owner(Ctx *c, const Iron_Node *n, const Iron_BorrowSummary *s, const char *name) {
    if (start_reaches_out(n, s, name)) return NULL;
    StartArgs a = start_args(n);
    const Iron_Symbol *own = NULL;
    for (int i = a.recv ? -1 : 0; i < a.count; i++) {
        const Iron_Node *arg = i < 0 ? a.recv : a.args[i];
        if (!arg || !type_brings(((const Iron_ExprNode *)arg)->resolved_type, name)) continue;
        if (arg->kind != IRON_NODE_IDENT || own) return NULL;
        own = ((const Iron_Ident *)arg)->resolved_sym;
        if (!own) return NULL;
    }
    return own && own_root(c, own, name) ? own : NULL;
}

/* The one lock under which every object that a value of type `t` brings
 * and that may be named `name` is reached from it (held_accesses). */
static const Iron_Node *lock_over_type(Ctx *c, const Iron_Node *v, const Iron_Type *t, const Iron_Node *place,
                                       const char *name) {
    const void **types = NULL, **seen = NULL;
    reach_types_in(t, &types, &seen, LOCKS_CLOSED, 0);
    if (object_of_type(t)) arrput(types, object_of_type(t));
    bool open = false;
    for (ptrdiff_t i = 0; i < arrlen(types); i++) open |= names_meet(type_name_of(types[i]), name);
    arrfree(types);
    arrfree(seen);
    if (open) return NULL;
    CallAccess *held = NULL;
    held_accesses(c, v, t, place, &held);
    const Iron_Node *lock = NULL;
    for (ptrdiff_t i = 0; i < arrlen(held); i++) {
        if (!names_meet(type_name_of(held[i].type), name)) continue;
        if (!held[i].lock || (lock && !same_place(lock, held[i].lock))) { lock = NULL; break; }
        lock = held[i].lock;
    }
    arrfree(held);
    return lock;
}

static const Iron_Node *lock_over(Ctx *c, const Iron_Node *arg, const char *name) {
    return lock_over_type(c, arg, ((const Iron_ExprNode *)arg)->resolved_type, steady_place(c, arg, 0), name);
}

/* The lock under which the callee's task reaches its objects `name`
 * (IRON_TASK_LOCKED): the callee was given it or it is a global. NULL when
 * more than one could be meant, or something else brings such an object. */
static const Iron_Node *start_lock(Ctx *c, const Iron_Node *n, const Iron_BorrowSummary *s, const char *name) {
    if (n->kind == IRON_NODE_IDENT || s->runs_unknown || s->reads_globals || s->writes_globals) return NULL;
    const Iron_Node *lock = NULL;
    StartArgs a = start_args(n);
    for (int i = a.recv ? -1 : 0; i < a.count; i++) {
        const Iron_Node *arg = i < 0 ? a.recv : a.args[i];
        if (!arg) return NULL;
        if (!type_brings(((const Iron_ExprNode *)arg)->resolved_type, name)) continue;
        const Iron_Node *l = lock_over(c, arg, name);
        if (!l || (lock && !same_place(lock, l))) return NULL;
        lock = l;
    }
    const LockGlobal *locks = lock_globals(c);
    for (ptrdiff_t g = 0; g < arrlen(locks); g++) {
        const Iron_Type *gt = global_type(locks[g].decl, locks[g].name);
        if (!type_brings(gt, name)) continue;
        const Iron_Node *l = lock_over_type(c, NULL, gt, locks[g].as, name);
        if (!l || (lock && !same_place(lock, l))) return NULL;
        lock = l;
    }
    const Iron_BorrowGlobal *globals[2] = { s->read_globals, s->written_globals };
    const int counts[2] = { s->read_global_count, s->written_global_count };
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < counts[k]; i++)
            if (!globals[k][i].decl ||
                (type_brings(global_type(globals[k][i].decl, globals[k][i].name), name) &&
                 !iron_borrow_global_holds_handle(globals[k][i].decl, globals[k][i].name)))
                return NULL;
    return lock;
}

/* The channel the callee's task has all its objects `name` from, when
 * nothing else the start is given brings one: the send that hands it one is
 * no access beside its own (HolderUse.from). */
static const Iron_Node *start_channel(const Iron_Node *n, const Iron_BorrowSummary *s, const char *name) {
    if (start_reaches_out(n, s, name)) return NULL;
    const Iron_Node *from = NULL;
    StartArgs a = start_args(n);
    for (int i = a.recv ? -1 : 0; i < a.count; i++) {
        const Iron_Node *arg = i < 0 ? a.recv : a.args[i];
        if (!arg) return NULL;
        const Iron_Type *t = ((const Iron_ExprNode *)arg)->resolved_type;
        if (!type_brings(t, name)) continue;
        if (from || !is_named_object(t, "Channel")) return NULL;
        from = arg;
    }
    return from;
}

/* The objects the tasks started at `n` reach that the code around it may
 * hold: those an `await` of the result ends when `by_result` is set, the
 * others when it is not. An stb_ds array. */
static HolderUse *start_uses(Ctx *c, const Iron_Node *n, bool by_result) {
    const Iron_BorrowSummary *s = task_facts_of(c->summaries, n);
    HolderUse *uses = NULL;
    for (int i = 0; s && i < s->task_fact_count; i++) {
        const Iron_TaskFact *f = &s->task_facts[i];
        if (!iron_task_fact_object(f->kind)) continue;
        bool result = iron_task_fact_result(f->kind);
        /* Of a function value no result is in view. */
        if (n->kind == IRON_NODE_IDENT) result = false;
        if (result != by_result || !start_shares(c, n, s, f->name)) continue;
        bool locked = f->kind == IRON_TASK_LOCKED || f->kind == IRON_TASK_RESULT_LOCKED;
        HolderUse u = { .type_name = f->name, .at = n, .how = "what it is given",
                        .lock = locked ? start_lock(c, n, s, f->name) : NULL,
                        .from = start_channel(n, s, f->name),
                        .write = f->kind != IRON_TASK_READS && f->kind != IRON_TASK_RESULT_READS };
        arrput(uses, u);
    }
    return uses;
}

static const char *callee_label(const Iron_Node *d, char *buf, size_t n);


static void check_task_starts(Ctx *c, const Iron_Node *n) {
    if (n->kind == IRON_NODE_IDENT && hmgeti(c->callee_names, n) >= 0) return;
    const Iron_BorrowSummary *s = task_facts_of(c->summaries, n);
    if (!s || iron_borrow_task_arg_refused(c->summaries, n)) return;
    for (int by_result = 0; by_result < 2; by_result++) {
        Holders h = { start_uses(c, n, by_result != 0) };
        if (!arrlen(h.uses)) continue;
        Window w = { .c = c, .start = n, .holders = &h, .callee = true, .ends_by_result = by_result != 0 };
        for (ptrdiff_t i = 0; i < arrlen(h.uses); i++) {
            const Iron_Symbol *own = start_owner(c, n, s, h.uses[i].type_name);
            if (i && own != w.own) own = NULL;
            w.own = own;
            if (!own) break;
        }
        c->holder_hit = NULL;
        c->holder_starter = NULL;
        const Iron_Node *other = run_window(w, NULL).found;
        const HolderUse *u = c->holder_hit;
        if (other && u && report_once(c, other)) {
            const Iron_Node *d = started_by(c->summaries, n);
            Iron_Span at = n->span;
            for (int i = 0; i < s->task_fact_count; i++)
                if (iron_task_fact_object(s->task_facts[i].kind) && strcmp(s->task_facts[i].name, u->type_name) == 0)
                    at = s->task_facts[i].at;
            char who[200], msg[640], help[320], related[160];
            callee_label(d, who, sizeof(who));
            char ended[200], beside[260];
            if (iron_borrow_run_text(n, ended, sizeof(ended))) {
                if (other == n)
                    snprintf(msg, sizeof(msg),
                             "%s, leaves a task running that %s a `shared %s`, and runs again while the task of "
                             "an earlier turn may still use the same one",
                             ended, u->write ? "writes" : "reads", u->type_name);
                else
                    snprintf(msg, sizeof(msg),
                             "%s, may leave a task running that %s a `shared %s`, so the checker cannot tell it "
                             "from the `%s` used here while the task may run",
                             ended, u->write ? "writes" : "reads", u->type_name, u->type_name);
            } else if (other == n)
                snprintf(msg, sizeof(msg),
                         "`%s` leaves a task running that %s a `shared %s`, and is called again while the "
                         "task of an earlier turn may still use the same one",
                         who, u->write ? "writes" : "reads", u->type_name);
            else
                snprintf(msg, sizeof(msg),
                         "`%s`, %s here, may leave a task running that %s a `shared %s`, so the checker cannot "
                         "tell it from the `%s` used here while the task may run",
                         who, n->kind == IRON_NODE_IDENT ? "named" : "called", u->write ? "writes" : "reads",
                         u->type_name, u->type_name);
            snprintf(related, sizeof(related), "the task is started here, in `%s`", who);
            if (iron_borrow_run_block(n))
                snprintf(help, sizeof(help),
                         "`await` the task in `%s`, or share the object as `Mutex[%s]`", who, u->type_name);
            else
                snprintf(help, sizeof(help),
                         "`await` the task in `%s` or return its handle and `await` that before this access, or "
                         "share the object as `Mutex[%s]`", who, u->type_name);
            iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE,
                                          other->span, msg,
                                          other == n ? "called again here"
                                                     : beside_label(other, beside, sizeof(beside)),
                                          at, related, help);
        }
        arrfree(h.uses);
    }
}

/* ── The facts themselves ── */

typedef struct {
    Ctx *c;
    Iron_BorrowSummary *own;
    bool changed;
} Objects;

/* Is the task over for the function on every way out but those that return
 * its handle? Then the caller's `await` of the result ends it. A task that
 * only some ways return may still run after the others. */
static bool task_is_result(Ctx *c, const Iron_Node *task, bool callee) {
    if (arrlen(c->scopes)) return false;
    Window w = { .c = c, .start = task, .callee = callee, .ends_by_result = callee, .hands_back = true };
    w = run_window(w, NULL);
    return w.handed && !w.outstanding;
}

/* Is the lock one the caller gave the function, or a global: a lock that
 * its caller can name (start_lock)? */
static bool callers_lock(Ctx *c, const Iron_Node *lock) {
    while (lock && lock->kind == IRON_NODE_FIELD_ACCESS) lock = ((const Iron_FieldAccess *)lock)->object;
    if (!lock) return false;
    if (lock->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)lock)->is_global;
    if (lock->kind != IRON_NODE_IDENT) return false;
    const Iron_Node *d = iron_flow_ident_binding(lock).decl;
    if (!d) d = ((const Iron_Ident *)lock)->resolved_sym ? ((const Iron_Ident *)lock)->resolved_sym->decl_node : NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->is_global;
    if (!d || d->kind != IRON_NODE_PARAM) return false;
    const Iron_Node *fn = c->fn->decl;
    Iron_Node *const *params = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->params
                                                                 : ((const Iron_FuncDecl *)fn)->params;
    int count = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->param_count
                                                  : ((const Iron_FuncDecl *)fn)->param_count;
    for (int i = 0; i < count; i++)
        if (params[i] == d) return true;
    return false;
}

static void object_fact(Objects *o, const char *type, const HolderUse *u, bool result, Iron_Span at) {
    Iron_TaskFactKind kind = callers_lock(o->c, u->lock) ? (result ? IRON_TASK_RESULT_LOCKED : IRON_TASK_LOCKED)
                             : result ? (u->write ? IRON_TASK_RESULT_WRITES : IRON_TASK_RESULT_READS)
                                      : (u->write ? IRON_TASK_WRITES : IRON_TASK_READS);
    o->changed |= iron_borrow_add_task_fact(o->own, kind, type, at, o->c->arena);
}

static bool objects_visit(Iron_Visitor *v, Iron_Node *n) {
    Objects *o = v->ctx;
    Ctx *c = o->c;
    if (n->kind == IRON_NODE_SPAWN && window(c, NULL, n, NULL, false, false).outstanding) {
        bool result = task_is_result(c, n, false);
        Iron_Arena scratch = iron_arena_create(4096);
        Holders h = { 0 };
        HolderScan hs = { c, n, &h, iron_flow_bindings(n, &scratch), NULL, false };
        Iron_Visitor hv = { &hs, holder_scan_visit, holder_scan_post };
        iron_ast_walk(n, &hv);
        arrfree(hs.parents);
        /* The function waits for the signal the task ends its accesses with. */
        Publication pub;
        Window w = { .c = c, .start = n, .pub = &pub };
        bool over = published_once(c, (const Iron_SpawnStmt *)n, &h, &pub) && !run_window(w, NULL).outstanding;
        for (ptrdiff_t i = 0; !over && i < arrlen(h.uses); i++)
            if (!h.uses[i].through) object_fact(o, type_name_of(h.uses[i].type), &h.uses[i], result, n->span);
        arrfree(h.uses);
        iron_arena_free(&scratch);
    }
    if (n->kind == IRON_NODE_CALL) called_name(c, ((const Iron_CallExpr *)n)->callee);
    if (n->kind == IRON_NODE_VAL_DECL) bound_name(c, n);
    if ((n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT ||
         (n->kind == IRON_NODE_IDENT && hmgeti(c->callee_names, n) < 0)) &&
        task_facts_of(c->summaries, n)) {
        for (int by_result = 0; by_result < 2; by_result++) {
            HolderUse *uses = start_uses(c, n, by_result != 0);
            bool left = arrlen(uses) > 0, result = false;
            if (left && by_result) {
                Holders none = { 0 };
                Window w = { .c = c, .start = n, .holders = &none, .callee = true, .ends_by_result = true };
                left = run_window(w, NULL).outstanding;
                result = left && task_is_result(c, n, true);
            }
            for (ptrdiff_t i = 0; left && i < arrlen(uses); i++)
                object_fact(o, uses[i].type_name, &uses[i], result, n->span);
            arrfree(uses);
        }
    }
    const Iron_BlockRun *runs = runs_of(c, n);
    for (ptrdiff_t r = 0; r < arrlen(runs); r++) {
        if (!task_facts_of(c->summaries, runs[r].run)) continue;
        HolderUse *uses = start_uses(c, runs[r].run, false);
        /* A local that is moved out ends somewhere else. */
        Holders none = { 0 };
        Window w = { .c = c, .start = runs[r].run, .holders = &none, .callee = true };
        bool left = arrlen(uses) > 0 && run_window(w, NULL).outstanding;
        for (ptrdiff_t i = 0; left && i < arrlen(uses); i++)
            object_fact(o, uses[i].type_name, &uses[i], false, n->span);
        arrfree(uses);
    }
    if (is_thread_scope(n)) arrput(c->scopes, n);
    return true;
}

static void objects_post(Iron_Visitor *v, Iron_Node *n) {
    Ctx *c = ((Objects *)v->ctx)->c;
    if (is_thread_scope(n)) (void)arrpop(c->scopes);
}

typedef struct {
    const Iron_BorrowSummaries *summaries;
    bool found;
} Starts;

/* Does a block that runs at `n` leave a task running? (The bodies are
 * read: iron_borrow_runs_read.) */
static bool run_starts(const Iron_BorrowSummaries *table, const Iron_Node *n) {
    const Iron_BlockRun *runs = iron_borrow_runs_of(n);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++)
        if (task_facts_of(table, runs[i].run)) return true;
    return false;
}

static bool starts_visit(Iron_Visitor *v, Iron_Node *n) {
    Starts *s = v->ctx;
    if (n->kind == IRON_NODE_SPAWN || task_facts_of(s->summaries, n) || run_starts(s->summaries, n)) s->found = true;
    return !s->found;
}

bool iron_borrow_task_objects_infer(const Iron_Node *decl, Iron_Program *program,
                                    Iron_BorrowSummaries *table, Iron_Arena *arena,
                                    const _Atomic bool *cancel_flag) {
    Iron_BorrowSummary *own = iron_borrow_summary_mut(table, decl);
    if (!own || own->declared) return false;
    if (iron_borrow_runs_any(table)) iron_borrow_runs_read(table, decl);
    Starts st = { table, false };
    Iron_Visitor sv = { &st, starts_visit, NULL };
    iron_ast_walk((Iron_Node *)decl, &sv);
    if (!st.found) return false;
    iron_thread_hidden_build(program, arena);
    hidden_build(program);
    Iron_BorrowFunc fn;
    memset(&fn, 0, sizeof(fn));
    fn.decl = (Iron_Node *)decl;
    Ctx c;
    memset(&c, 0, sizeof(c));
    c.fn = &fn;
    c.program = program;
    c.summaries = table;
    c.arena = arena;
    c.cancel = cancel_flag;
    build_homes(&c);
    Objects o = { &c, own, false };
    Iron_Visitor v = { &o, objects_visit, objects_post };
    iron_ast_walk((Iron_Node *)decl, &v);
    ctx_release(&c);
    hidden_free();
    iron_thread_hidden_free();
    return o.changed;
}

/* ── An object put in a lock and used by its own name (#3866) ───────────────
 *
 * What a function does under a lock it is given is said by the types: it
 * reaches what the lock holds, under its guards. That leaves out an object
 * the function has another name for:
 *
 *     val c = shared Cell(0)
 *     b.m.lock().set(c)
 *     c.v += 1
 *
 * From the store on, whoever takes the lock has the object too. The summary
 * says so for the callers (Iron_BesideUse), and a call of the function is
 * then an access with no lock of the objects the lock holds
 * (beside_accesses). The object may be put there by a callee, which says
 * which of its parameters it was reached from (`locked`), and may come back
 * as a result (`result_locked`).
 *
 * The names of an object are found without the order of the statements: a
 * local is joined with what it is given, or has stored in it (Names). What
 * runs after the store is found with it (Window.beside), and a use while the
 * guard of the store is held is ordered by the lock. */
typedef struct { const Iron_Node *decl; const char *name; } NameKey;
/* The bits of `twins` that are no slot. */
enum { TWIN_MANY = 61, TWIN_RESULT = 62, TWIN_GLOBAL = 63 };

/* (The last bit of a slot stands for all from there on.) */
static int twin_bit(int slot) { return slot < TWIN_MANY ? slot : TWIN_MANY; }
typedef struct { int in, out, closure; } Range;

typedef struct {
    const Iron_Node *guard;      /* its `val`, or the parameter it is */
    const Iron_Node *lock;       /* NULL: no name for it */
    int              from, to;   /* held between the two */
    int              closure;    /* in the closure that starts there; 0: the function */
    const Iron_Node *block;      /* it is held to the end of */
    bool             reads;      /* a read guard: a write is not ordered by it */
} HeldGuard;

typedef struct Names {
    Ctx                *c;
    Iron_BorrowSummary *own;
    bool                changed;
    struct { NameKey key; int value; } *names;                /* binding -> its set */
    struct { const Iron_Node *key; int value; } *calls;       /* call -> the set of its result */
    int                *sets;    /* stb_ds: union by parent */
    const Iron_Node   **decls;   /* stb_ds: of each set element, NULL for a call */
    struct { const Iron_Node *key; Range value; } *at;        /* node -> when it is met */
    struct { const Iron_Type *key; bool value; } *open;       /* open_type */
    HeldGuard          *guards;  /* stb_ds */
    struct { const Iron_Node *defer, *block; } *defers;  /* stb_ds */
    int                *leaves;  /* stb_ds: each `return`, `break` and `continue` */
    const Iron_Node   **stack;   /* stb_ds: the nodes around the one met */
    int                 seq;
    int                *closures; /* stb_ds */
    /* The same walk over the values a lock is reached through, in place of
     * the objects: which names lead to one lock (lock_names). */
    bool                locks;
    struct Names       *owners;   /* that walk, once somebody asked for it */
    bool                collect;  /* the stores are listed in `puts` */
    struct Store       *puts;     /* stb_ds */
    struct { const Iron_Node *key; int value; } *made;  /* call -> the object it puts in two locks */
    struct ChannelUse  *channels; /* stb_ds */
    ptrdiff_t          *hops;     /* stb_ds: the sends and the `recv`s one store was followed through, by their place in `channels` */
} Names;

/* The locks and channels a value of a type leads to: each by the object it is
 * a part of, or by its type when it has a handle of its own. Two values that
 * have none in common have no lock in common. `takes`: a value that is
 * reached may be given another lock (a `var`, a list, what a lock holds). */
typedef struct { const Iron_Type *type; const void *in; } LockSite;
typedef struct {
    LockSite    *sites;   /* stb_ds */
    const void **seen;    /* stb_ds: the declarations that were entered */
    bool        *leads;   /* stb_ds: ... and whether one leads to a lock */
    const void **within;  /* stb_ds: those met in themselves where another value may be put */
    bool         takes;
    int          known;   /* inside a generic type whose arguments were read */
} LockSites;

static void sites_free(LockSites *s) {
    arrfree(s->sites);
    arrfree(s->seen);
    arrfree(s->leads);
    arrfree(s->within);
}

/* The declaration was read already: what it says. -1 when it is new. */
static int sites_had(LockSites *s, const void *decl, bool var) {
    for (ptrdiff_t i = 0; i < arrlen(s->seen); i++) {
        if (s->seen[i] != decl) continue;
        /* (It may still be read: a value of a type inside itself.) */
        if (var) arrput(s->within, decl);
        return s->leads[i];
    }
    arrput(s->seen, decl);
    arrput(s->leads, false);
    return -1;
}

static bool sites_done(LockSites *s, const void *decl, bool leads) {
    for (ptrdiff_t i = 0; leads && i < arrlen(s->seen); i++)
        if (s->seen[i] == decl) s->leads[i] = true;
    for (ptrdiff_t i = 0; leads && i < arrlen(s->within); i++)
        if (s->within[i] == decl) s->takes = true;
    return leads;
}

static bool sites_fields(LockSites *s, const Iron_ObjectDecl *d, int depth);

/* True when the value leads to a lock. `var`: it may be given another value. */
static bool lock_sites(const Iron_Type *t, LockSites *s, bool var, int depth) {
    if (!t) return false;
    if (depth > 24) { s->takes = true; return true; }
    bool leads = false;
    switch ((int)t->kind) {
        case IRON_TYPE_RC:       leads = lock_sites(t->rc.inner, s, false, depth + 1); break;
        case IRON_TYPE_WEAK_RC:  leads = lock_sites(t->weak_rc.inner, s, false, depth + 1); break;
        case IRON_TYPE_PTR:      leads = lock_sites(t->ptr.pointee, s, true, depth + 1); break;
        case IRON_TYPE_NULLABLE: leads = lock_sites(t->nullable.inner, s, var, depth + 1); break;
        case IRON_TYPE_ARRAY:    leads = lock_sites(t->array.elem, s, true, depth + 1); break;
        case IRON_TYPE_VIEW:     leads = lock_sites(t->view.elem, s, true, depth + 1); break;
        case IRON_TYPE_GENERIC_PARAM: if (!s->known) leads = s->takes = true; break;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++) leads |= lock_sites(t->tuple.elem_types[i], s, var, depth + 1);
            break;
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *d = t->enu.decl;
            if (!d || !t->enu.variant_payload_types) break;
            /* (Two enums of one declaration may hold different things.) */
            int had = d->generic_param_count ? -1 : sites_had(s, d, var);
            if (had >= 0) { leads = had; break; }
            for (int v = 0; v < d->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)d->variants[v];
                for (int i = 0; ev && t->enu.variant_payload_types[v] && i < ev->payload_count; i++)
                    leads |= lock_sites(t->enu.variant_payload_types[v][i], s, var, depth + 1);
            }
            (void)sites_done(s, d, leads);
            break;
        }
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *d = t->object.decl;
            if (iron_sync_type(t) || is_guard(t)) {
                arrput(s->sites, ((LockSite){ t, NULL }));
                /* (What it holds can be given another.) */
                (void)lock_sites(t->object.elem, s, true, depth + 1);
                leads = true;
                break;
            }
            leads = lock_sites(t->object.elem, s, true, depth + 1);
            leads |= lock_sites(t->object.elem2, s, true, depth + 1);
            int had = d ? sites_had(s, d, var) : 0;
            if (had >= 0) { leads |= had; break; }
            bool known = d->generic_param_count && d->generic_param_count <= 2 && t->object.elem && (d->generic_param_count == 1 || t->object.elem2);
            s->known += known;
            leads = sites_done(s, d, sites_fields(s, d, depth) || leads);
            s->known -= known;
            break;
        }
        default: break;
    }
    if (var && leads) s->takes = true;
    return leads;
}

static bool sites_fields(LockSites *s, const Iron_ObjectDecl *d, int depth) {
    bool leads = false;
    for (int i = 0; i < d->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)d->fields[i];
        ptrdiff_t at = arrlen(s->sites);
        if (!f) continue;
        leads |= lock_sites(f->resolved_type, s, f->is_var, depth + 1);
        if (f->resolved_type && f->resolved_type->kind == IRON_TYPE_OBJECT && iron_sync_type(f->resolved_type) && at < arrlen(s->sites)) s->sites[at].in = d;
    }
    return leads;
}

static bool sites_meet(const LockSites *a, const LockSites *b) {
    for (ptrdiff_t i = 0; i < arrlen(a->sites); i++) {
        for (ptrdiff_t j = 0; j < arrlen(b->sites); j++) {
            const LockSite *x = &a->sites[i], *y = &b->sites[j];
            /* (`h.b.m` and a guard of it are one lock under two types.) */
            if (is_guard(x->type) || is_guard(y->type)) return true;
            if (x->in && y->in ? x->in == y->in : iron_type_equals(x->type, y->type)) return true;
        }
    }
    return false;
}

/* Does a value of the type lead to a lock, or is it a guard of one? */
static bool leads_to_lock(Names *k, const Iron_Type *t) {
    if (is_guard(t) || is_named_object(t, "Mutex") || is_named_object(t, "RWLock") || is_named_object(t, "Channel")) return true;
    if (type_hides(t, 0)) return true;
    CallAccess *held = NULL;
    held_accesses(k->c, NULL, t, NULL, &held);
    bool leads = arrlen(held) > 0;
    arrfree(held);
    if (leads) return true;
    LockSites s;
    memset(&s, 0, sizeof(s));
    (void)lock_sites(t, &s, false, 0);
    for (ptrdiff_t i = 0; !leads && i < arrlen(s.sites); i++) {
        const Iron_Type *of = s.sites[i].type;
        leads = is_named_object(of, "Channel") && leads_to_lock(k, of->object.elem);
    }
    sites_free(&s);
    return leads;
}

/* Does a value of the type lead to an object with no lock on the way? */
static bool open_type(Names *k, const Iron_Type *t) {
    if (!t) return false;
    ptrdiff_t at = hmgeti(k->open, t);
    if (at >= 0) return k->open[at].value;
    if (k->locks) {
        bool leads = leads_to_lock(k, t);
        hmput(k->open, t, leads);
        return leads;
    }
    bool open = object_of_type(t) != NULL;
    if (!open && !type_inert(t) && !iron_sync_type(through_sync_handle(t)) && !is_guard(t)) {
        const void **types = NULL, **seen = NULL;
        reach_types_in(t, &types, &seen, LOCKS_CLOSED, 0);
        open = arrlen(types) > 0;
        arrfree(types);
        arrfree(seen);
    }
    hmput(k->open, t, open);
    return open;
}

static const Iron_Type *node_type(const Iron_Node *n) {
    /* (`val t = spawn(..)`: a statement, with no type of its own.) */
    return n && n->kind != IRON_NODE_SPAWN ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
}

static int names_root(Names *k, int i) {
    while (k->sets[i] != i) i = k->sets[i] = k->sets[k->sets[i]];
    return i;
}

static int names_add(Names *k, const Iron_Node *decl) {
    int i = (int)arrlen(k->sets);
    arrput(k->sets, i);
    arrput(k->decls, decl);
    return i;
}

/* The element of the binding an identifier names, or -1. */
static int names_of(Names *k, const Iron_Node *id) {
    const Iron_Symbol *sym = ((const Iron_Ident *)id)->resolved_sym;
    Iron_FlowBinding b = iron_flow_ident_binding(id);
    const Iron_Node *d = b.decl ? b.decl : sym ? sym->decl_node : NULL;
    if (!d || (sym && (sym->sym_kind == IRON_SYM_TYPE || sym->sym_kind == IRON_SYM_FUNCTION))) return -1;
    NameKey key;
    memset(&key, 0, sizeof(key));
    key.decl = d;
    /* (The names of a destructuring share its declaration.) */
    const Iron_ValDecl *vd = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    for (int i = 0; vd && i < vd->binding_count; i++)
        if (vd->binding_names[i] && strcmp(vd->binding_names[i], ((const Iron_Ident *)id)->name) == 0)
            key.name = vd->binding_names[i];
    ptrdiff_t at = hmgeti(k->names, key);
    if (at >= 0) return k->names[at].value;
    int i = names_add(k, d);
    hmput(k->names, key, i);
    return i;
}

static int names_binding(Names *k, const Iron_Node *decl, const char *name) {
    NameKey key;
    memset(&key, 0, sizeof(key));
    key.decl = decl;
    key.name = name;
    ptrdiff_t at = hmgeti(k->names, key);
    if (at >= 0) return k->names[at].value;
    int i = names_add(k, decl);
    hmput(k->names, key, i);
    return i;
}

static int names_result(Names *k, const Iron_Node *call) {
    ptrdiff_t at = hmgeti(k->calls, call);
    if (at >= 0) return k->calls[at].value;
    int i = names_add(k, NULL);
    hmput(k->calls, call, i);
    return i;
}

/* The bindings and the results that an object the value `e` leads to may
 * have come from. `out`: their elements. */
typedef struct { Names *k; int **out; } Mention;

static void mentioned(Names *k, const Iron_Node *e, int **out);

static bool call_node(const Iron_Node *n) {
    return n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT;
}

static bool mention_visit(Iron_Visitor *v, Iron_Node *n) {
    Mention *m = v->ctx;
    if (n->kind != IRON_NODE_IDENT && !call_node(n)) return true;
    mentioned(m->k, n, m->out);
    return false;
}

/* What the statements of a task return. */
static bool mention_returned(Iron_Visitor *v, Iron_Node *n) {
    Mention *m = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind == IRON_NODE_RETURN) mentioned(m->k, ((const Iron_ReturnStmt *)n)->value, m->out);
    return true;
}

/* A function of the program whose result has no lock of the argument `i`
 * (-1: the receiver). */
static bool keeps_from_result(const Names *k, const Iron_Node *call, int i) {
    const Iron_Node *d = iron_borrow_call_target(k->c->summaries, call);
    const Iron_BorrowSummary *s = d && !iron_borrow_decl_is_foreign(d) ? iron_borrow_summary_of(k->c->summaries, d) : NULL;
    const Iron_MethodDecl *md = d && d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    if (!s || s->incomplete || s->declared || s->runs_any || (md ? md->is_init || !md->body : d->kind != IRON_NODE_FUNC_DECL || !((const Iron_FuncDecl *)d)->body)) return false;
    int slot = i < 0 ? iron_borrow_summary_self_slot(s) : iron_borrow_summary_slot(s, d, (md ? iron_method_recv_count(md) : 0) + i);
    return slot >= 0 && slot < s->param_count && !s->params[slot].lock_out;
}

/* May the call leave the lock of one of the two in the other? */
static bool locks_mix(const Iron_Node *x, const Iron_Node *y) {
    const Iron_Type *a = node_type(x), *b = node_type(y);
    if (!a || !b || type_hides(a, 0) || type_hides(b, 0)) return true;
    LockSites p, q;
    memset(&p, 0, sizeof(p));
    memset(&q, 0, sizeof(q));
    (void)lock_sites(a, &p, false, 0);
    (void)lock_sites(b, &q, false, 0);
    bool mix = p.takes || q.takes;
    sites_free(&p);
    sites_free(&q);
    return mix;
}

static void mentioned(Names *k, const Iron_Node *e, int **out) {
    if (!e) return;
    const Iron_Type *t = node_type(e);
    if (e->kind != IRON_NODE_UNARY && e->kind != IRON_NODE_SPAWN && t && !open_type(k, t)) return;
    switch ((int)e->kind) {
        case IRON_NODE_IDENT: {
            int i = names_of(k, e);
            if (i >= 0) arrput(*out, i);
            return;
        }
        case IRON_NODE_FIELD_ACCESS: {
            /* (`self.f`, a place in a value that shows less than its part.) */
            const Iron_Node *in = e;
            while (in && (in->kind == IRON_NODE_FIELD_ACCESS || in->kind == IRON_NODE_INDEX))
                in = in->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)in)->object
                                                 : ((const Iron_FieldAccess *)in)->object;
            mentioned(k, in, out);
            return;
        }
        case IRON_NODE_INDEX: mentioned(k, ((const Iron_IndexExpr *)e)->object, out); return;
        case IRON_NODE_SLICE: mentioned(k, ((const Iron_SliceExpr *)e)->object, out); return;
        case IRON_NODE_UNARY: mentioned(k, ((const Iron_UnaryExpr *)e)->operand, out); return;
        case IRON_NODE_RC:    mentioned(k, ((const Iron_RcExpr *)e)->inner, out); return;
        case IRON_NODE_CALL:
            if (((const Iron_CallExpr *)e)->desugared) {
                mentioned(k, ((const Iron_CallExpr *)e)->desugared, out);
                return;
            }
            break;
        case IRON_NODE_CONSTRUCT:
            if (((const Iron_ConstructExpr *)e)->desugared) {
                mentioned(k, ((const Iron_ConstructExpr *)e)->desugared, out);
                return;
            }
            break;
        case IRON_NODE_METHOD_CALL: break;
        case IRON_NODE_SPAWN: {
            Mention m = { k, out };
            Iron_Visitor v = { &m, mention_returned, NULL };
            iron_ast_walk(((const Iron_SpawnStmt *)e)->body, &v);
            return;
        }
        case IRON_NODE_AWAIT: {
            /* (The handle shows nothing of what the task gives back.) */
            const Iron_Node *task = ((const Iron_AwaitExpr *)e)->handle;
            int i = task && task->kind == IRON_NODE_IDENT ? names_of(k, task) : -1;
            if (i >= 0) arrput(*out, i);
            else mentioned(k, task, out);
            return;
        }
        default: {
            Mention m = { k, out };
            Iron_Visitor v = { &m, mention_visit, NULL };
            iron_ast_walk((Iron_Node *)e, &v);
            return;
        }
    }
    arrput(*out, names_result(k, e));
    /* (A copy of the numbers in an object is another object.) */
    if (fresh_in(k->c, e, 0, true)) return;
    StartArgs a = start_args(e);
    if (e->kind == IRON_NODE_CALL && !iron_borrow_call_target(k->c->summaries, e))
        mentioned(k, ((const Iron_CallExpr *)e)->callee, out);
    for (int i = -1; i < a.count; i++) {
        const Iron_Node *arg = i < 0 ? a.recv : a.args[i];
        if (arg && !(k->locks && keeps_from_result(k, e, i))) mentioned(k, arg, out);
    }
}

static void names_join(Names *k, const int *of) {
    for (ptrdiff_t i = 1; i < arrlen(of); i++) k->sets[names_root(k, of[i])] = names_root(k, of[0]);
}

static void names_given(Names *k, int to, const Iron_Node *value) {
    int *of = NULL;
    arrput(of, to);
    mentioned(k, value, &of);
    names_join(k, of);
    arrfree(of);
}

static void names_pattern(Names *k, const Iron_Node *pattern, const Iron_Node *subject) {
    if (!pattern || pattern->kind != IRON_NODE_PATTERN) return;
    const Iron_Pattern *p = (const Iron_Pattern *)pattern;
    names_given(k, names_binding(k, pattern, NULL), subject);
    for (int i = 0; p->nested_patterns && i < (int)arrlen(p->nested_patterns); i++)
        names_pattern(k, p->nested_patterns[i], subject);
}

static const Iron_Node *lambda_argument(const Iron_Node *e) {
    const Iron_Type *t = node_type(e);
    const Iron_Node *f = t && t->kind == IRON_TYPE_FUNC ? iron_borrow_function_value(e) : NULL;
    return f && f->kind == IRON_NODE_LAMBDA ? f : NULL;
}

/* Is the argument given to a `var` parameter? */
static bool given_var(const Names *k, const Iron_Node *call, int i) {
    const Iron_Node *d = iron_borrow_call_target(k->c->summaries, call);
    const Iron_MethodDecl *md = d && d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    const Iron_FuncDecl *fd = d && d->kind == IRON_NODE_FUNC_DECL ? (const Iron_FuncDecl *)d : NULL;
    int at = md ? iron_method_recv_count(md) + i : i, count = md ? md->param_count : fd ? fd->param_count : 0;
    const Iron_Param *p = at < count ? (const Iron_Param *)(md ? md->params : fd->params)[at] : NULL;
    return !p || p->is_var;
}

/* What a call may leave in one of the values it is given. */
static void names_call(Names *k, const Iron_Node *n) {
    StartArgs a = start_args(n);
    int *of = NULL;
    bool kept = false;
    const Iron_Node *run = n->kind == IRON_NODE_CALL ? iron_borrow_called_lambda(((const Iron_CallExpr *)n)->callee) : NULL;
    for (int i = a.recv ? -1 : 0; i < a.count; i++) {
        const Iron_Node *arg = i < 0 ? a.recv : a.args[i];
        if (!arg || !open_type(k, node_type(arg))) continue;
        if (n->kind == IRON_NODE_CONSTRUCT || !iron_loan_rc_local_call(k->c->summaries, n, arg)) kept = true;
        mentioned(k, arg, &of);
        if (run && run->kind == IRON_NODE_LAMBDA && i >= 0 && i < ((const Iron_LambdaExpr *)run)->param_count)
            names_given(k, names_binding(k, ((const Iron_LambdaExpr *)run)->params[i], NULL), arg);
        /* A lambda is given what the call is given. */
        for (int f = 0; f < a.count; f++) {
            const Iron_LambdaExpr *l = f == i ? NULL : (const Iron_LambdaExpr *)lambda_argument(a.args[f]);
            for (int p = 0; l && p < l->param_count; p++) names_given(k, names_binding(k, l->params[p], NULL), arg);
        }
    }
    if (k->locks && a.recv && is_named_object(node_type(a.recv), "Channel")) kept = true;
    bool mix = !k->locks || n->kind != IRON_NODE_CALL || !iron_borrow_call_target(k->c->summaries, n);
    for (int i = 0; kept && !mix && i < a.count; i++)
        for (int j = i + 1; !mix && j < a.count; j++)
            mix = a.args[i] && a.args[j] && open_type(k, node_type(a.args[i])) && open_type(k, node_type(a.args[j])) && locks_mix(a.args[i], a.args[j]);
    /* (`x = y`, of a `var` parameter of the callee.) */
    for (int i = 0; kept && !mix && i < a.count; i++) mix = a.args[i] && given_var(k, n, i) && open_type(k, node_type(a.args[i]));
    if (kept && mix) names_join(k, of);
    arrfree(of);
}

static bool names_visit(Iron_Visitor *v, Iron_Node *n) {
    Names *k = v->ctx;
    Range at = { ++k->seq, 0, arrlen(k->closures) ? arrlast(k->closures) : 0 };
    hmput(k->at, (const Iron_Node *)n, at);
    arrput(k->stack, (const Iron_Node *)n);
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) arrput(k->closures, k->seq);
    if (n->kind == IRON_NODE_RETURN || n->kind == IRON_NODE_BREAK || n->kind == IRON_NODE_CONTINUE) arrput(k->leaves, k->seq);
    if (n->kind == IRON_NODE_DEFER && arrlen(k->stack) > 1) {
        arrsetlen(k->defers, arrlen(k->defers) + 1);
        arrlast(k->defers).defer = n;
        arrlast(k->defers).block = k->stack[arrlen(k->stack) - 2];
    }
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *d = (const Iron_ValDecl *)n;
            const Iron_ArrayLit *parts = d->binding_count && d->init && d->init->kind == IRON_NODE_ARRAY_LIT &&
                                         ((const Iron_ArrayLit *)d->init)->element_count == d->binding_count
                                             ? (const Iron_ArrayLit *)d->init : NULL;
            if (!d->binding_count) names_given(k, names_binding(k, n, NULL), d->init);
            for (int i = 0; i < d->binding_count; i++)
                if (d->binding_names[i])
                    names_given(k, names_binding(k, n, d->binding_names[i]), parts ? parts->elements[i] : d->init);
            break;
        }
        case IRON_NODE_VAR_DECL:
            names_given(k, names_binding(k, n, NULL), ((const Iron_VarDecl *)n)->init);
            break;
        case IRON_NODE_FOR:
            names_given(k, names_binding(k, n, NULL), ((const Iron_ForStmt *)n)->iterable);
            break;
        case IRON_NODE_MATCH: {
            const Iron_MatchStmt *m = (const Iron_MatchStmt *)n;
            for (int i = 0; i < m->case_count; i++)
                if (m->cases[i] && m->cases[i]->kind == IRON_NODE_MATCH_CASE)
                    names_pattern(k, ((const Iron_MatchCase *)m->cases[i])->pattern, m->subject);
            break;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
            if (!open_type(k, node_type(a->value))) break;
            int *of = NULL;
            mentioned(k, a->target, &of);
            if (arrlen(of)) mentioned(k, a->value, &of);
            names_join(k, of);
            arrfree(of);
            break;
        }
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT:
            names_call(k, n);
            break;
        default: break;
    }
    return true;
}

/* The guards the function has for as long as their scope lasts. */
static void names_guard(Names *k, const Iron_Node *d) {
    const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
    if (vd->binding_count || vd->is_global || !vd->init || !is_guard(node_type(vd->init))) return;
    GuardUses gu = { d, false };
    Iron_Visitor v = { &gu, guard_uses_visit, NULL };
    iron_ast_walk((Iron_Node *)k->c->fn->decl, &v);
    if (gu.bad) return;
    bool read = false;
    HeldGuard g = { d, locked_by(k->c, vd->init, &read), k->seq, 0, arrlen(k->closures) ? arrlast(k->closures) : 0,
                    arrlen(k->stack) ? arrlast(k->stack) : NULL, is_named_object(node_type(vd->init), "RWReadGuard") };
    arrput(k->guards, g);
}

static void names_post(Iron_Visitor *v, Iron_Node *n) {
    Names *k = v->ctx;
    if (!arrlen(k->stack) || arrlast(k->stack) != n) return;
    (void)arrpop(k->stack);
    ptrdiff_t at = hmgeti(k->at, (const Iron_Node *)n);
    if (at >= 0) k->at[at].value.out = k->seq;
    if ((n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) && arrlen(k->closures)) (void)arrpop(k->closures);
    if (n->kind == IRON_NODE_VAL_DECL) names_guard(k, n);
    if (n->kind == IRON_NODE_BLOCK)
        for (ptrdiff_t i = 0; at >= 0 && i < arrlen(k->guards); i++)
            if (!k->guards[i].to && k->guards[i].from > k->at[at].value.in) k->guards[i].to = k->seq;
}

/* One store: what is put in a lock at `at`. */
typedef struct Store {
    const Iron_Node *at;
    const Iron_Node *value;      /* what is stored, or the call that gives it back */
    const Iron_Node *guard;      /* the binding of the guard it is made with, or NULL */
    const Iron_Node *lock;       /* the lock, when it has a name */
    bool             given;      /* only if the function value called there puts it in one */
    bool             result;     /* `value` is the call, and what it returns is in a lock */
    int             *of;         /* stb_ds: the sets of the names of the object */
    const Iron_Node *owner;      /* the guard, or the call that makes the lock; NULL: what the call is given has it */
    int              twin;       /* the callee puts one object in two locks: 1 + where this one is */
    bool             both;       /* ... which has the two of them */
    const Iron_Node *arg;        /* ... the value it is given that has it */
    ptrdiff_t        hop;        /* the object went through a channel: 1 + the send or the `recv` in `channels` */
    bool             back;       /* ... after the store */
} Store;

/* A send or a `recv` on a channel that stays in the function, in one thread:
 * in place, or by a callee (channel_stays_here). */
typedef struct ChannelUse {
    const Iron_Symbol *channel;
    const Iron_Node   *call;
    const Iron_Node   *sent;     /* NULL: a `recv` */
    const char        *uses;     /* neither: the callee uses an object of this type that it receives there */
    bool               writes;   /* ... and writes it */
    Iron_Node        **scopes;   /* stb_ds: the tasks and closures it is in */
} ChannelUse;

static bool store_has(Names *k, const Store *s, int element) {
    int r = names_root(k, element);
    for (ptrdiff_t i = 0; i < arrlen(s->of); i++)
        if (names_root(k, s->of[i]) == r) return true;
    return false;
}

static bool store_names(Names *k, const Store *s, const Iron_Node *e) {
    int *of = NULL;
    mentioned(k, e, &of);
    bool has = false;
    for (ptrdiff_t i = 0; !has && i < arrlen(of); i++) has = store_has(k, s, of[i]);
    arrfree(of);
    return has;
}

/* A loop around the store and not around `d`: on its next turn the guard may
 * be of another lock, and `d` is what it was. */
typedef struct { Names *k; const Iron_Node *store, *d; bool found; } LoopBetween;

static bool loop_between_visit(Iron_Visitor *v, Iron_Node *n) {
    LoopBetween *l = v->ctx;
    if (n->kind != IRON_NODE_FOR && n->kind != IRON_NODE_WHILE) return !l->found;
    Range r = hmget(l->k->at, (const Iron_Node *)n), s = hmget(l->k->at, l->store), d = hmget(l->k->at, l->d);
    if (r.in < s.in && s.in <= r.out && !(r.in < d.in && d.in <= r.out)) l->found = true;
    return !l->found;
}

/* Is the lock of the store held at `n`? `reads`: enough to read. */
/* A deferred statement runs as its block ends, before the guards of the block
 * are released, wherever it stands in it. Not when the block may be left
 * between the two: the guard is not there yet. */
static bool deferred_under(Names *k, Range r, const HeldGuard *g) {
    for (ptrdiff_t i = 0; i < arrlen(k->defers); i++) {
        Range d = hmget(k->at, k->defers[i].defer);
        if (k->defers[i].block != g->block || r.in < d.in || r.in > d.out) continue;
        bool left = false;
        for (ptrdiff_t j = 0; !left && j < arrlen(k->leaves); j++) left = k->leaves[j] > d.out && k->leaves[j] < g->from;
        if (!left) return true;
    }
    return false;
}

static bool store_held(Names *k, const Store *s, const Iron_Node *n, const Iron_Node *own, bool reads) {
    ptrdiff_t at = hmgeti(k->at, n);
    if (at < 0) return false;
    Range r = k->at[at].value;
    if (s->guard && s->guard->kind == IRON_NODE_PARAM) return r.closure == 0;
    for (ptrdiff_t i = 0; i < arrlen(k->guards); i++) {
        const HeldGuard *g = &k->guards[i];
        if (r.closure != g->closure || (g->reads && !reads)) continue;
        if ((r.in <= g->from || r.in > g->to) && !deferred_under(k, r, g)) continue;
        if (g->guard == s->guard || (s->lock && g->lock && same_place(s->lock, g->lock))) {
            if (s->lock && lock_same_each_turn(k->c, s->lock, s->at)) return true;
            LoopBetween l = { k, s->at, own, !own };
            Iron_Visitor v = { &l, loop_between_visit, NULL };
            if (own) iron_ast_walk((Iron_Node *)k->c->fn->decl, &v);
            if (!l.found) return true;
        }
    }
    return false;
}

/* The accesses a node makes, as a window compares them. */
static void node_accesses(Ctx *c, const Iron_Node *n, CallAccess **acc) {
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_Node *y = ((const Iron_FieldAccess *)n)->object;
        const void *type = object_of_handle(y);
        if (type) arrput(*acc, ((CallAccess){ .x = y, .type = type, .reads = true }));
    } else if (n->kind != IRON_NODE_ASSIGN) {
        call_accesses(c, n, acc);
        const Iron_Node *sent = sent_access(c, n);
        if (sent) value_accesses(c, sent, acc);
        callee_sent_accesses(c, n, acc);
    }
    const Iron_Node **through = NULL;
    handle_writes(c, c->summaries, n, false, &through);
    for (ptrdiff_t i = 0; i < arrlen(through); i++) {
        const void *type = object_of_handle(through[i]);
        if (type) arrput(*acc, ((CallAccess){ .x = through[i], .type = type }));
    }
    arrfree(through);
}

static const Iron_Node *place_base(const Iron_Node *v) {
    while (v && (v->kind == IRON_NODE_FIELD_ACCESS || v->kind == IRON_NODE_INDEX))
        v = v->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)v)->object
                                              : ((const Iron_IndexExpr *)v)->object;
    return v;
}

static void beside_fact(Names *k, const void *type, bool write, bool given) {
    k->changed |= iron_borrow_add_beside(k->own, type_name_of(type), write, given, k->c->arena);
}

/* May an object of the type be one that the store puts in the lock? A
 * wrapper made around it here has its name too, and stays outside. */
static bool store_leads_to(const Store *s, const void *type) {
    const Iron_Type *t = node_type(s->value);
    if (!t || type_hides(t, 0)) return true;
    const void **types = NULL, **seen = NULL;
    reach_types_in(t, &types, &seen, LOCKS_ALL, 0);
    const void *self = object_of_type(t);
    bool leads = self && objects_meet(self, type);
    for (ptrdiff_t i = 0; !leads && i < arrlen(types); i++) leads = objects_meet(types[i], type);
    arrfree(types);
    arrfree(seen);
    return leads;
}

/* A call that only makes a value of what it is given, or gives it back:
 * `Entry(c)`, where an `init` does nothing but fill the fields, and
 * `func id(c) { return c }`. It has the handle and leaves the object alone. */
static bool only_keeps(const Ctx *c, const Iron_Node *n) {
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_CONSTRUCT) return false;
    const Iron_Node *d = iron_borrow_call_target(c->summaries, n);
    if (!d) {
        const Iron_Node *callee = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : NULL;
        const Iron_Symbol *f = callee && callee->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
        return !callee || (f && f->sym_kind == IRON_SYM_TYPE);
    }
    const Iron_MethodDecl *md = d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    const Iron_Node *body = md ? (md->is_init ? md->body : NULL) : d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->body : NULL;
    if (!body || body->kind != IRON_NODE_BLOCK || iron_borrow_decl_is_foreign(d)) return false;
    const Iron_Block *b = (const Iron_Block *)body;
    for (int i = 0; i < b->stmt_count; i++) {
        const Iron_Node *st = b->stmts[i], *value = NULL;
        if (st->kind == IRON_NODE_RETURN) {
            value = ((const Iron_ReturnStmt *)st)->value;
        } else if (st->kind == IRON_NODE_ASSIGN && md) {
            const Iron_AssignStmt *a = (const Iron_AssignStmt *)st;
            const Iron_Node *in = a->target && a->target->kind == IRON_NODE_FIELD_ACCESS
                                      ? ((const Iron_FieldAccess *)a->target)->object : NULL;
            if (a->op != IRON_TOK_ASSIGN || !in || in->kind != IRON_NODE_IDENT || strcmp(((const Iron_Ident *)in)->name, "self") != 0)
                return false;
            value = a->value;
        } else {
            return false;
        }
        if (value && value->kind != IRON_NODE_IDENT && value->kind != IRON_NODE_INT_LIT && value->kind != IRON_NODE_BOOL_LIT &&
            value->kind != IRON_NODE_NULL_LIT)
            return false;
    }
    return true;
}

/* Does the callee do nothing with the object of a parameter but hand it on:
 * put it in a lock (as it is, or in a value made there), give it back, or pass
 * it to a callee that does no more? What it does with the object by a name of
 * its own after that is a fact of its summary. */
typedef struct {
    Ctx              *c;
    const Iron_Node  *param;
    const Iron_Node **around;    /* stb_ds: the nodes the walk is in */
    int               depth;
    bool              bad;
} HandsOver;

static const Iron_Node *place_guard(Ctx *c, const Iron_Node *v);
static bool param_only_handed(Ctx *c, const Iron_Node *decl, const Iron_Node *param, int depth);

static bool hands_over_visit(Iron_Visitor *v, Iron_Node *n) {
    HandsOver *h = v->ctx;
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == h->param) {
        const Iron_Node *in = n;
        bool fine = false;
        for (ptrdiff_t i = arrlen(h->around) - 1; i >= 0; i--) {
            const Iron_Node *up = h->around[i];
            if (up->kind == IRON_NODE_RETURN) {
                /* (Of a lambda, it is a name for whoever calls that.) */
                fine = true;
                for (ptrdiff_t j = 0; j < i; j++)
                    if (h->around[j]->kind == IRON_NODE_LAMBDA || h->around[j]->kind == IRON_NODE_SPAWN) fine = false;
                break;
            }
            if (up->kind == IRON_NODE_RC || only_keeps(h->c, up)) { in = up; continue; }
            if (up->kind != IRON_NODE_CALL && up->kind != IRON_NODE_METHOD_CALL) break;
            StartArgs a = start_args(up);
            if (a.recv == in) break;
            if (a.recv && (is_guard(((const Iron_ExprNode *)a.recv)->resolved_type) || place_guard(h->c, a.recv))) {
                /* (`g.set(c)`, `g.get().push(c)`: a list keeps it.) */
                const Iron_Node *held = NULL;
                fine = is_guard(((const Iron_ExprNode *)a.recv)->resolved_type) ||
                       (!iron_borrow_call_target(h->c->summaries, up) && !iron_borrow_value_call(h->c->summaries, up, &held));
                break;
            }
            const Iron_Node *d = iron_borrow_call_target(h->c->summaries, up);
            CallArgs ca = call_args(h->c->summaries, up);
            const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(h->c->summaries, d) : NULL;
            for (int k = 0; s && k < ca.count; k++) {
                int slot = ca.args[k] == in ? iron_borrow_summary_slot(s, d, ca.first + k) : -1;
                if (slot >= 0 && slot < s->param_count && !s->params[slot].to_result && !s->params[slot].to_param)
                    fine = in == n && param_only_handed(h->c, d, ca.params[k], h->depth + 1);
            }
            break;
        }
        if (!fine) h->bad = true;
    }
    arrput(h->around, (const Iron_Node *)n);
    return !h->bad;
}

static void hands_over_post(Iron_Visitor *v, Iron_Node *n) {
    HandsOver *h = v->ctx;
    if (arrlen(h->around) && arrlast(h->around) == n) (void)arrpop(h->around);
}

static bool param_only_handed(Ctx *c, const Iron_Node *decl, const Iron_Node *param, int depth) {
    const Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->body
                          : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->body : NULL;
    if (!body || !param || param->kind != IRON_NODE_PARAM || depth > 8 || iron_borrow_decl_is_foreign(decl)) return false;
    HandsOver h = { .c = c, .param = param, .depth = depth };
    Iron_Visitor v = { &h, hands_over_visit, hands_over_post };
    iron_ast_walk((Iron_Node *)body, &v);
    arrfree(h.around);
    return !h.bad;
}

/* The argument of the call `n` is only handed on there. */
static bool argument_only_handed(Ctx *c, const Iron_Node *n, const Iron_Node *arg) {
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CONSTRUCT) return false;
    const Iron_Node *d = iron_borrow_call_target(c->summaries, n);
    if (!d) return false;
    CallArgs ca = call_args(c->summaries, n);
    for (int i = 0; i < ca.count; i++)
        if (ca.args[i] == arg) return param_only_handed(c, d, ca.params[i], 0);
    return false;
}

/* `place = value`, of a new object nothing else has. */
static bool lock_emptied(struct Names *k, const struct Store *p, const Iron_Node *n);
static bool refills(Ctx *c, const Iron_Node *n, const Iron_Node *place) {
    if (n->kind != IRON_NODE_ASSIGN) return false;
    const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
    return a->op == IRON_TOK_ASSIGN && same_place(a->target, place) && fresh_in(c, a->value, 0, true);
}

/* Does the object behind the handle lead to no other, so that nothing given to
 * it leads back to one that was there before? */
static bool leaf_object(const Iron_Type *t) {
    const Iron_Type *in = t && t->kind == IRON_TYPE_RC ? t->rc.inner : NULL;
    if (!in || type_hides(in, 0)) return false;
    const void **types = NULL, **seen = NULL;
    reach_types_in(in, &types, &seen, LOCKS_ALL, 0);
    bool leaf = arrlen(types) == 0;
    arrfree(types);
    arrfree(seen);
    return leaf;
}

/* Is every value the function gives the place a new object, whoever does it?
 * The binding the place is in is used through its fields alone, so no callee
 * changes the place, and a local is no `var` argument. No closure names it: it
 * would run at some other time. */
typedef struct {
    Ctx *c;
    const Iron_Node *place, *root, *in;
    const Iron_Node **closures;   /* stb_ds */
    bool bad;
} Refilled;

static bool refilled_visit(Iron_Visitor *v, Iron_Node *n) {
    Refilled *r = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) arrput(r->closures, (const Iron_Node *)n);
    if (n->kind == IRON_NODE_FIELD_ACCESS && r->place != r->root) {
        /* (`self.f`: `self` is no value of its own there.) */
        const Iron_Node *o = ((const Iron_FieldAccess *)n)->object;
        if (o && same_place(o, r->root)) r->in = o;
    }
    if (n->kind == IRON_NODE_IDENT && same_place(n, r->root) &&
        (arrlen(r->closures) || (r->place != r->root ? n != r->in : is_var_argument(n))))
        r->bad = true;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *t = ((const Iron_AssignStmt *)n)->target;
        for (const Iron_Node *p = r->place; p; p = p->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)p)->object : NULL)
            if (same_place(t, p) && !(p == r->place && refills(r->c, n, p))) r->bad = true;
    }
    return !r->bad;
}

static void refilled_post(Iron_Visitor *v, Iron_Node *n) {
    Refilled *r = v->ctx;
    if (arrlen(r->closures) && arrlast(r->closures) == n) (void)arrpop(r->closures);
}

/* May the function name what the object `self` is by something else: another
 * parameter, or a global? */
static bool self_has_twin(Names *k, const Iron_Type *self) {
    const Iron_Node *fn = k->c->fn->decl;
    if (fn->kind != IRON_NODE_METHOD_DECL || !self || self->kind != IRON_TYPE_OBJECT || !self->object.decl) return true;
    if (k->own->runs_any || k->own->incomplete || !reads_plain_globals(k->own) || k->own->writes_globals ||
        k->own->written_global_count || k->own->changed_global_count)
        return true;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)fn;
    for (int i = 0; i < md->param_count; i++) {
        const Iron_Param *p = (const Iron_Param *)md->params[i];
        if (!p || (p->name && strcmp(p->name, "self") == 0)) continue;
        const Iron_Type *t = p->resolved_type;
        if (!t || type_hides(t, 0) || object_of_type(t) == (const void *)self->object.decl ||
            type_reaches(t, self->object.decl, LOCKS_ALL))
            return true;
    }
    return false;
}

static bool only_refilled(Names *k, const Iron_Node *place) {
    if (!leaf_object(node_type(place))) return false;
    const Iron_Node *root = place;
    while (root && root->kind == IRON_NODE_FIELD_ACCESS) {
        root = ((const Iron_FieldAccess *)root)->object;
        /* (`self.nd.c`: the object `nd` shares may have another name.) */
        if (root && node_type(root) && node_type(root)->kind != IRON_TYPE_OBJECT) return false;
    }
    if (!root || root->kind != IRON_NODE_IDENT) return false;
    const Iron_Node *d = iron_flow_ident_binding(root).decl;
    const char *name = ((const Iron_Ident *)root)->name;
    if (root != place && name && strcmp(name, "self") == 0) {
        if (self_has_twin(k, node_type(root))) return false;
    } else if (!d || !(d->kind == IRON_NODE_VAR_DECL ? !((const Iron_VarDecl *)d)->is_global
                                                    : d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global)) {
        return false;
    }
    Refilled r = { k->c, place, root, NULL, NULL, false };
    Iron_Visitor v = { &r, refilled_visit, refilled_post };
    iron_ast_walk((Iron_Node *)k->c->fn->decl, &v);
    arrfree(r.closures);
    return !r.bad;
}

/* Does the statement leave what is in the place there, and nowhere else? */
typedef struct { const Iron_Node *place; bool found; } PlaceNamed;

static bool place_named_visit(Iron_Visitor *v, Iron_Node *n) {
    PlaceNamed *f = v->ctx;
    if (same_place(n, f->place)) f->found = true;
    return !f->found;
}

static bool names_place(const Iron_Node *n, const Iron_Node *place) {
    PlaceNamed f = { place, false };
    Iron_Visitor v = { &f, place_named_visit, NULL };
    iron_ast_walk((Iron_Node *)n, &v);
    return f.found;
}

/* `x = value`: is it another object than the one `x` had? */
static bool gives_another(Ctx *c, const Iron_AssignStmt *a) {
    if (a->op != IRON_TOK_ASSIGN) return false;
    if (!names_place(a->value, a->target) || fresh_in(c, a->value, 0, true)) return true;
    /* (`cur = flush(b, cur)`: new, and nothing in it leads back to the old one.) */
    return leaf_object(node_type(a->value)) && fresh_in(c, a->value, 0, false);
}

/* Was the place given a new object before the store, in the statements that
 * lead to it, and not named since? (`val full = cur  cur = Batch()
 * m.lock().set(full)`: what is stored is not in `cur`.) */
static bool refilled_before(Names *k, const Iron_Node *place) {
    const Iron_Node *in = NULL;
    for (ptrdiff_t i = arrlen(k->stack) - 1; i >= 0; i--) {
        const Iron_Node *at = k->stack[i];
        if (at->kind == IRON_NODE_LAMBDA || at->kind == IRON_NODE_SPAWN || at->kind == IRON_NODE_DEFER ||
            at->kind == IRON_NODE_FOR || at->kind == IRON_NODE_WHILE)
            return false;
        const Iron_Block *b = at->kind == IRON_NODE_BLOCK ? (const Iron_Block *)at : NULL;
        int to = b ? b->stmt_count - 1 : -1;
        while (to >= 0 && b->stmts[to] != in) to--;
        for (int s = to; s >= 0; s--) {
            if (refills(k->c, b->stmts[s], place)) return true;
            if (names_place(b->stmts[s], place)) return false;
        }
        in = at;
    }
    return false;
}

static bool within_place(const Iron_Node *y, const Iron_Node *place) {
    for (; y; y = y->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)y)->object : NULL)
        if (same_place(y, place)) return true;
    return false;
}

/* A field that is a `val` of a plain value, or of a lock: nothing writes it
 * once the object is made. */
static bool fixed_field_of(const Iron_Type *t, const char *name) {
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    for (int i = 0; od && name && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, name) == 0)
            return !f->is_var && f->resolved_type && (type_inert(f->resolved_type) || iron_sync_type(f->resolved_type));
    }
    return false;
}

/* A method that has nothing of the object but such fields. */
typedef struct { const Iron_Node *in; bool bad; } FixedOnly;

static bool fixed_only_visit(Iron_Visitor *v, Iron_Node *n) {
    FixedOnly *f = v->ctx;
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)n;
        if (fa->object && fa->object->kind == IRON_NODE_IDENT && fixed_field_of(node_type(fa->object), fa->field)) f->in = fa->object;
    } else if (n->kind == IRON_NODE_IDENT && n != f->in && ((const Iron_Ident *)n)->name &&
               strcmp(((const Iron_Ident *)n)->name, "self") == 0) {
        f->bad = true;
    }
    return !f->bad;
}

static bool fixed_field(const Ctx *c, const Iron_Node *n) {
    if (n->kind == IRON_NODE_FIELD_ACCESS)
        return fixed_field_of(node_type(((const Iron_FieldAccess *)n)->object), ((const Iron_FieldAccess *)n)->field);
    if (n->kind != IRON_NODE_METHOD_CALL || ((const Iron_MethodCallExpr *)n)->arg_count) return false;
    const Iron_Node *d = iron_borrow_call_target(c->summaries, n);
    if (!d || d->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)d)->body || iron_borrow_decl_is_foreign(d)) return false;
    FixedOnly f = { NULL, false };
    Iron_Visitor v = { &f, fixed_only_visit, NULL };
    iron_ast_walk(((const Iron_MethodDecl *)d)->body, &v);
    return !f.bad;
}

static bool names_among(Names *k, const int *of, int element) {
    int r = names_root(k, element);
    for (ptrdiff_t i = 0; i < arrlen(of); i++)
        if (names_root(k, of[i]) == r) return true;
    return false;
}

static bool sets_meet(Names *k, const int *a, const int *b) {
    for (ptrdiff_t i = 0; i < arrlen(a); i++)
        if (names_among(k, b, a[i])) return true;
    return false;
}

/* The first binding of what `of` names, when it is a local: declared again on
 * a later turn, it and its other names hold another one. Not for what runs
 * from `start` in the statement that declares it (`val c = put(b)`). */
static const Iron_Node *first_binding(Names *k, const int *of, const Iron_Node *start, int *bindings) {
    const Iron_Node *own = NULL;
    int first = INT_MAX;
    *bindings = 0;
    for (int i = 0; i < (int)arrlen(k->decls); i++) {
        const Iron_Node *d = k->decls[i];
        if (!d || !names_among(k, of, i)) continue;
        (*bindings)++;
        ptrdiff_t at = hmgeti(k->at, d);
        int in = at >= 0 ? k->at[at].value.in : -1;
        if (in < first) { first = in; own = d; }
    }
    if (own && own->kind != IRON_NODE_VAL_DECL && own->kind != IRON_NODE_VAR_DECL) own = NULL;
    Range made = own ? hmget(k->at, own) : (Range){ 0, 0, 0 }, from = hmget(k->at, start);
    if (own && made.in < from.in && from.in <= made.out) own = NULL;
    if (own && (own->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)own)->is_global
                                                 : ((const Iron_VarDecl *)own)->is_global))
        own = NULL;
    return own;
}

/* What runs after `start` while the binding `own` holds what it holds there. */
static Iron_Node **runs_after(Names *k, const Iron_Node *start, const Iron_Node *own, bool rebinds, const Store *emptied) {
    Iron_Symbol sym;
    memset(&sym, 0, sizeof(sym));
    sym.decl_node = (Iron_Node *)own;
    Iron_Node **after = NULL;
    Window w = { .c = k->c, .start = start, .beside = &after, .stored = true, .own = own ? &sym : NULL,
                 .rebinds = own && rebinds, .names = k, .emptied = emptied };
    (void)run_window(w, NULL);
    return after;
}

static bool in_nodes(Iron_Node *const *nodes, const Iron_Node *n) {
    for (ptrdiff_t i = 0; i < arrlen(nodes); i++)
        if (nodes[i] == n) return true;
    return false;
}

/* ... and of an object that goes through a second lock (#3890)
 *
 *     val l = Mutex(c)
 *     b.m.lock().set(c)
 *     l.lock().get().v += 1
 *
 * The last line holds a lock, and not the one another thread takes for `c`.
 * An object that is put in two locks is used beside the one when it is used
 * under the other. Which lock a value leads to is found as the names of an
 * object are, over the values that have one (Names.locks). */
static Names *lock_names(Names *k) {
    if (k->owners) return k->owners;
    Names *w = calloc(1, sizeof(*w));
    if (!w) iron_oom_abort("borrow names of the locks");
    w->c = k->c;
    w->own = k->own;
    w->locks = true;
    Iron_Visitor v = { w, names_visit, names_post };
    iron_ast_walk((Iron_Node *)k->c->fn->decl, &v);
    return k->owners = w;
}

/* The names of the value that has the lock: a place, a guard, a call that
 * makes it, or the declaration of a global. */
static void lock_named(Names *w, const Iron_Node *e, int **out) {
    if (e && e->kind == IRON_NODE_VAL_DECL) arrput(*out, names_binding(w, e, NULL));
    else mentioned(w, e, out);
}

/* (The second of two in one slot is 64 further.) */
static int twin_slot(const Store *s) { return s->twin ? (s->twin - 1) & 63 : -1; }

static void store_owner(Names *w, const Store *s, int **out) {
    if (s->owner) { lock_named(w, s->owner, out); return; }
    if (s->lock && !s->twin) lock_named(w, s->lock, out);
    StartArgs a = start_args(s->at);
    const Iron_Node *d = iron_borrow_call_target(w->c->summaries, s->at);
    const Iron_BorrowSummary *sum = d ? iron_borrow_summary_of(w->c->summaries, d) : NULL;
    const Iron_MethodDecl *md = d && d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    int self = sum ? iron_borrow_summary_self_slot(sum) : -1, first = md ? iron_method_recv_count(md) : 0;
    for (int i = a.recv ? -1 : 0; i < a.count; i++) {
        const Iron_Node *arg = i < 0 ? a.recv : a.args[i];
        int slot = s->twin ? i < 0 ? self : iron_borrow_summary_slot(sum, d, first + i) : -1;
        if (arg && arg != s->value && (s->twin ? slot >= 0 && twin_bit(slot) == twin_slot(s) : slot == -1)) lock_named(w, arg, out);
    }
    if (s->twin ? twin_slot(s) == TWIN_RESULT || (md && md->is_init && twin_slot(s) == self) : md && md->is_init)
        arrput(*out, names_result(w, s->at));
}

static bool same_store(const Store *a, const Store *b) {
    return a->at == b->at && a->value == b->value && a->twin == b->twin;
}

/* Is it, by its name, one lock? */
static bool same_lock(const Store *a, const Store *b) {
    if (same_place(a->lock, b->lock)) return true;
    /* (A `var` may be the guard of another lock by then.) */
    return !a->twin && !b->twin && a->guard && a->guard == b->guard && a->guard->kind != IRON_NODE_VAR_DECL;
}

/* Is the lock `lock`, by its name, that of the store? */
static bool lock_of_store(const Store *s, const Iron_Node *lock, const Iron_Node *of) {
    if (s->both) return false;
    if (lock && s->lock && same_place(lock, s->lock)) return true;
    return s->arg && ((of && same_place(of, s->arg)) || (lock && within_place(lock, s->arg)));
}

static bool names_place_of(Names *k, const int *of, const Iron_Node *e);

/* `g.set(e)`, with a guard of the lock of the store `p` and another object. */
static bool lock_emptied(Names *k, const Store *p, const Iron_Node *n) {
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (!mc || !mc->method || strcmp(mc->method, "set") != 0 || mc->arg_count != 1 || !is_guard(node_type(mc->object))) return false;
    const Iron_Node *lock = guard_of(k->c, mc->object);
    return lock && lock_of_store(p, lock, NULL) && !names_place_of(k, p->of, mc->args[0]);
}

static bool names_place_of(Names *k, const int *of, const Iron_Node *e) {
    int *named = NULL;
    mentioned(k, e, &named);
    bool has = sets_meet(k, named, of);
    arrfree(named);
    return has;
}

/* Two locks that are fields of one object. */
static bool fields_apart(const Iron_Node *a, const Iron_Node *b) {
    if (!a || !b || a->kind != IRON_NODE_FIELD_ACCESS || b->kind != IRON_NODE_FIELD_ACCESS) return false;
    const Iron_FieldAccess *x = (const Iron_FieldAccess *)a, *y = (const Iron_FieldAccess *)b;
    return node_type(a) && node_type(a)->kind == IRON_TYPE_OBJECT && same_place(x->object, y->object) && strcmp(x->field, y->field) != 0;
}

/* The loops of the function around two nodes, but not around `own`. */
typedef struct { Names *k; int a, b; const Iron_Node *own; bool found; } LoopAround;

static bool loop_around_visit(Iron_Visitor *v, Iron_Node *n) {
    LoopAround *l = v->ctx;
    if (n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_WHILE) {
        Range r = hmget(l->k->at, (const Iron_Node *)n);
        int own = l->own ? hmget(l->k->at, l->own).in : 0;
        if (r.in < l->a && l->a <= r.out && r.in < l->b && l->b <= r.out && !(l->own && r.in <= own && own <= r.out)) l->found = true;
    }
    return !l->found;
}

static bool loop_around(Names *k, const Iron_Node *a, const Iron_Node *b, const Iron_Node *own) {
    LoopAround l = { k, hmget(k->at, a).in, hmget(k->at, b).in, own, false };
    Iron_Visitor v = { &l, loop_around_visit, NULL };
    iron_ast_walk((Iron_Node *)k->c->fn->decl, &v);
    return l.found;
}

/* Is `at` in a lambda that may run more than once, and `own` outside it? */
typedef struct { Names *k; int a, own; const Iron_Node **lambdas; } LambdasAround;

static bool lambdas_around_visit(Iron_Visitor *v, Iron_Node *n) {
    LambdasAround *l = v->ctx;
    if (n->kind != IRON_NODE_LAMBDA) return true;
    Range r = hmget(l->k->at, (const Iron_Node *)n);
    if (r.in < l->a && l->a <= r.out && !(l->own && r.in <= l->own && l->own <= r.out)) arrput(l->lambdas, (const Iron_Node *)n);
    return true;
}

typedef struct { Names *k; const Iron_Node *decl; int named; const Iron_Node *call; } LambdaCalls;

static bool lambda_calls_visit(Iron_Visitor *v, Iron_Node *n) {
    LambdaCalls *l = v->ctx;
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == l->decl) l->named++;
    const Iron_Node *f = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : NULL;
    if (f && f->kind == IRON_NODE_IDENT && iron_flow_ident_binding(f).decl == l->decl) l->call = n;
    return true;
}

static bool lambda_repeats(Names *k, const Iron_Node *at, const Iron_Node *own) {
    LambdasAround l = { k, hmget(k->at, at).in, own ? hmget(k->at, own).in : 0, NULL };
    Iron_Visitor v = { &l, lambdas_around_visit, NULL };
    iron_ast_walk((Iron_Node *)k->c->fn->decl, &v);
    bool more = false;
    for (ptrdiff_t i = 0; !more && i < arrlen(l.lambdas); i++) {
        /* The `val` it is held by, called once and named nowhere else. */
        LambdaCalls c = { k, NULL, 0, NULL };
        for (ptrdiff_t j = 0; !c.decl && j < arrlen(k->decls); j++) {
            const Iron_Node *d = k->decls[j];
            if (d && d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->init == l.lambdas[i]) c.decl = d;
        }
        Iron_Visitor cv = { &c, lambda_calls_visit, NULL };
        if (c.decl) iron_ast_walk((Iron_Node *)k->c->fn->decl, &cv);
        more = !c.decl || c.named != 1 || !c.call || loop_around(k, c.call, c.call, own) || lambda_repeats(k, c.call, own);
    }
    arrfree(l.lambdas);
    return more;
}

/* Does the store put one object in the lock of each turn of a loop? */
static bool store_repeats(Names *k, const Store *s) {
    if (s->twin || s->given || s->owner == s->at || (s->lock && lock_same_each_turn(k->c, s->lock, s->at))) return false;
    int bindings = 0;
    const Iron_Node *own = first_binding(k, s->of, s->at, &bindings);
    return loop_around(k, s->at, s->at, own) || lambda_repeats(k, s->at, own);
}

static void self_sites(const Iron_Node *fn, LockSites *s) {
    const Iron_Symbol *owner = ((const Iron_MethodDecl *)fn)->owner_sym;
    const Iron_ObjectDecl *d = owner && owner->decl_node && owner->decl_node->kind == IRON_NODE_OBJECT_DECL ? (const Iron_ObjectDecl *)owner->decl_node : NULL;
    if (!d) return;
    (void)sites_had(s, d, false);
    (void)sites_done(s, d, sites_fields(s, d, 0));
}

/* Two parameters may have one lock, by their types. */
static bool params_meet(Names *w, const int *a, const int *b) {
    const Iron_Node *fn = w->c->fn->decl;
    int count = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->param_count : ((const Iron_FuncDecl *)fn)->param_count;
    Iron_Node *const *params = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->params : ((const Iron_FuncDecl *)fn)->params;
    const Iron_Node **from[2] = { NULL, NULL };
    for (int side = 0; side < 2; side++) {
        const int *of = side ? b : a;
        for (int i = 0; i < count; i++)
            if (params[i] && names_among(w, of, names_binding(w, params[i], NULL))) arrput(from[side], params[i]);
        for (int i = 0; i < (int)arrlen(w->decls); i++)
            if (w->decls[i] == fn && names_among(w, of, i)) { arrput(from[side], fn); break; }
    }
    bool meet = false;
    for (ptrdiff_t i = 0; !meet && i < arrlen(from[0]); i++) {
        for (ptrdiff_t j = 0; !meet && j < arrlen(from[1]); j++) {
            if (from[0][i] == from[1][j]) continue;
            LockSites s[2];
            memset(s, 0, sizeof(s));
            for (int side = 0; side < 2; side++) {
                const Iron_Node *p = side ? from[1][j] : from[0][i];
                if (p == fn) self_sites(fn, &s[side]);
                else {
                    const Iron_Type *t = ((const Iron_Param *)p)->resolved_type;
                    meet |= !t || type_hides(t, 0);
                    (void)lock_sites(t, &s[side], false, 0);
                }
            }
            meet = meet || sites_meet(&s[0], &s[1]);
            sites_free(&s[0]);
            sites_free(&s[1]);
        }
    }
    arrfree(from[0]);
    arrfree(from[1]);
    return meet;
}

/* Is the object of the store in a channel too, or does it go into one? It is
 * there still when its name has another one. */
static const Iron_Node *put_binding(Names *k, const Store *p, const Iron_Node *at, int *names) {
    const Iron_Node *own = first_binding(k, p->of, at, names);
    for (ptrdiff_t i = 0; own && i < arrlen(k->channels); i++) {
        const Iron_Node *sent = k->channels[i].sent ? k->channels[i].call : NULL;
        if (!sent || !names_place_of(k, p->of, k->channels[i].sent)) continue;
        Iron_Node **after = runs_after(k, at, own, false, NULL), **before = runs_after(k, sent, own, false, NULL);
        if (in_nodes(after, sent) || in_nodes(before, at)) own = NULL;
        arrfree(after);
        arrfree(before);
    }
    return own;
}

/* What the tasks that were started before `start` and may still run do, added
 * to `out`: a task that has the second lock already uses what is put there. A
 * call that leaves a task running is one. */
typedef struct { Names *k; const Iron_Node *start; Iron_Node ***out; Iron_Node **scopes; } TasksBeside;

static bool collect_visit(Iron_Visitor *v, Iron_Node *n) {
    arrput(*(Iron_Node ***)v->ctx, n);
    return true;
}

/* Does an `await` of what the call returns end every task it leaves? */
static bool ends_by_result(const Iron_BorrowSummary *s) {
    bool all = s->task_fact_count > 0;
    for (int i = 0; all && i < s->task_fact_count; i++)
        all = !iron_task_fact_object(s->task_facts[i].kind) || iron_task_fact_result(s->task_facts[i].kind);
    return all;
}

static bool tasks_beside_visit(Iron_Visitor *v, Iron_Node *n) {
    TasksBeside *t = v->ctx;
    Ctx *c = t->k->c;
    bool spawn = n->kind == IRON_NODE_SPAWN;
    const Iron_Node *d = spawn || !call_node(n) ? NULL : iron_borrow_call_target(c->summaries, n);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    Range in = hmget(t->k->at, (const Iron_Node *)n), at = hmget(t->k->at, t->start);
    if ((spawn || (s && s->detaches)) && n != t->start && !(in.in < at.in && at.in <= in.out)) {
        Iron_Node **beside = NULL, **around = c->scopes;
        Window w = { .c = c, .start = n, .beside = &beside, .callee = !spawn, .ends_by_result = !spawn && ends_by_result(s) };
        /* (It is started in the bodies around it, not in those of the store.) */
        c->scopes = t->scopes;
        (void)run_window(w, NULL);
        c->scopes = around;
        if (in_nodes(beside, t->start)) {
            Iron_Visitor all = { t->out, collect_visit, NULL };
            if (spawn) iron_ast_walk(n, &all);
            else arrput(*t->out, n);
        }
        arrfree(beside);
    }
    if (is_thread_scope(n)) arrput(t->scopes, n);
    return true;
}

static void tasks_beside_post(Iron_Visitor *v, Iron_Node *n) {
    TasksBeside *t = v->ctx;
    if (is_thread_scope(n)) (void)arrpop(t->scopes);
}

static void tasks_beside(Names *k, const Iron_Node *start, Iron_Node ***out) {
    TasksBeside t = { k, start, out, NULL };
    Iron_Visitor v = { &t, tasks_beside_visit, tasks_beside_post };
    iron_ast_walk((Iron_Node *)k->c->fn->decl, &v);
    arrfree(t.scopes);
}

/* What runs while the object of the store is in the lock of `p` too, from
 * `start` on. Either `p` was first, and the object is still there at the store,
 * or it came after, of the same object. The lock is one the function has a
 * name for, and may be another on the next turn (`in`: what has it). */
static Iron_Node **while_in_both(Names *k, const Store *s, const Iron_Node *start, const Store *p, const int *in, bool *met) {
    *met = true;
    if (same_store(p, s)) {
        Iron_Node **all = runs_after(k, start, NULL, false, NULL);
        tasks_beside(k, start, &all);
        return all;
    }
    Names *w = lock_names(k);
    int bindings = 0, names = 0;
    const Iron_Node *home = first_binding(w, in, start, &bindings);
    bool made = p->owner == p->at, known = hmget(k->at, p->at).closure == hmget(k->at, start).closure;
    Iron_Node **out = runs_after(k, start, home, false, p);
    if (!known) {
        tasks_beside(k, start, &out);
        return out;
    }
    const Iron_Node *own = put_binding(k, p, p->at, &names);
    bool first = p->at == start;
    /* (No window starts at a lock that is made in a larger expression.) */
    if (!first && (made || s->owner == s->at)) {
        first = hmget(k->at, p->at).in < hmget(k->at, start).in || loop_around(k, p->at, start, own);
    } else if (!first) {
        Iron_Node **there = runs_after(k, p->at, first_binding(w, in, p->at, &bindings), false, p), **same = runs_after(k, p->at, own, names == 1, NULL);
        first = in_nodes(there, start) && in_nodes(same, start);
        arrfree(there);
        arrfree(same);
    }
    if (!first) arrsetlen(out, 0);
    /* ... or after it. */
    own = put_binding(k, s, start, &names);
    Iron_Node **then = NULL;
    bool after = false;
    if (made) {
        after = hmget(k->at, p->at).in > hmget(k->at, start).in || loop_around(k, p->at, start, own);
        if (after) {
            then = runs_after(k, start, NULL, false, NULL);
            ptrdiff_t kept = 0;
            for (ptrdiff_t i = 0; i < arrlen(then); i++)
                if (hmget(k->at, (const Iron_Node *)then[i]).out >= hmget(k->at, p->at).in) then[kept++] = then[i];
            arrsetlen(then, kept);
        }
    } else {
        /* (Unless it was taken out of the lock of `s` on the way.) */
        Iron_Node **same = runs_after(k, start, own, names == 1, s);
        after = in_nodes(same, p->at);
        if (after) then = runs_after(k, p->at, first_binding(w, in, p->at, &bindings), false, p);
        arrfree(same);
    }
    for (ptrdiff_t i = 0; i < arrlen(then); i++)
        if (!in_nodes(out, then[i])) arrput(out, then[i]);
    arrfree(then);
    *met = first || after;
    if (*met) tasks_beside(k, start, &out);
    return out;
}

/* May one object be in the locks of both stores at once? */
static bool stores_overlap(Names *k, const Store *a, const Store *b) {
    if (a->at == b->at) return true;
    int *in = NULL;
    store_owner(lock_names(k), b, &in);
    bool met = false;
    Iron_Node **after = while_in_both(k, a, a->at, b, in, &met);
    arrfree(after);
    arrfree(in);
    return met;
}

/* The uses of the object under other locks. Such a lock keeps the object
 * whatever its names are given since (`c = shared Cell(1)`). */
static void store_lock_uses(Names *k, const Store *s, const Iron_Node *start, const Iron_Node *own) {
    for (ptrdiff_t i = 0; i < arrlen(k->puts); i++) {
        const Store *p = &k->puts[i];
        bool again = same_store(p, s);
        if (again ? !store_repeats(k, s) : same_lock(p, s) || !sets_meet(k, p->of, s->of)) continue;
        Names *w = lock_names(k);
        int *in = NULL;
        store_owner(w, p, &in);
        bool met = false;
        Iron_Node **after = while_in_both(k, s, start, p, in, &met);
        for (ptrdiff_t j = 0; j < arrlen(after); j++) {
            const Iron_Node *n = after[j];
            if (only_keeps(k->c, n)) continue;
            CallAccess *acc = NULL;
            node_accesses(k->c, n, &acc);
            /* (The names of a block are its own: here it is the value it runs for.) */
            const Iron_Node *ended = iron_borrow_run_block(n) ? ((const Iron_MethodCallExpr *)n)->object : NULL;
            for (ptrdiff_t a = 0; a < arrlen(acc); a++) {
                const Iron_Node *y = acc[a].x ? acc[a].x : acc[a].root;
                if (acc[a].beside || acc[a].idle || acc[a].stores) continue;
                bool locked = acc[a].lock || acc[a].under || acc[a].held;
                const Iron_Node *guard = y && !locked ? place_guard(k->c, y) : NULL;
                if (!locked && !guard) continue;
                if (!s->twin && !store_leads_to(s, acc[a].type)) continue;
                const Iron_Node *of = ended ? ended : guard ? guard : acc[a].of, *lock = ended ? NULL : guard ? guard_of(k->c, guard) : acc[a].lock;
                if ((!again && lock_of_store(s, lock, of)) || fields_apart(lock, p->lock) || store_held(k, s, n, own, acc[a].reads)) continue;
                int *has = NULL;
                lock_named(w, of ? of : lock, &has);
                if (!arrlen(has) || !arrlen(in) || sets_meet(w, has, in) || params_meet(w, has, in)) beside_fact(k, acc[a].type, !acc[a].reads, s->given);
                arrfree(has);
            }
            arrfree(acc);
        }
        arrfree(after);
        arrfree(in);
    }
}

static void store_uses(Names *k, const Store *s, const Iron_Node *start) {
    int bindings = 0;
    const Iron_Node *own = first_binding(k, s->of, start, &bindings);
    store_lock_uses(k, s, start, own);
    if (s->twin || (!bindings && !s->result)) return;
    Range made = own ? hmget(k->at, own) : (Range){ 0, 0, 0 };
    Iron_Symbol sym;
    memset(&sym, 0, sizeof(sym));
    sym.decl_node = (Iron_Node *)own;
    Iron_Node **after = NULL;
    bool rebinds = own && bindings == 1 && !(s->hop && s->result);
    /* (`x = put(b)` gives the binding the object that is in the lock.) */
    for (ptrdiff_t i = arrlen(k->stack) - 1; s->result && i >= 0; i--) rebinds = rebinds && k->stack[i]->kind != IRON_NODE_ASSIGN;
    Window w = { .c = k->c, .start = start, .beside = &after, .stored = true, .own = own ? &sym : NULL, .rebinds = rebinds };
    (void)run_window(w, NULL);
    /* What still runs once the place that was stored has a new object. */
    const Iron_Node *place = lent_place(s->value);
    Iron_Node **kept = NULL;
    bool moves = !s->result && place && place_base(place)->kind == IRON_NODE_IDENT && only_refilled(k, place);
    if (moves) {
        w.beside = &kept;
        w.refilled = place;
        (void)run_window(w, NULL);
    }
    for (ptrdiff_t i = 0; i < arrlen(after); i++) {
        const Iron_Node *n = after[i];
        /* (What makes the next object runs before the name has it, and the
         * object has no other name.) */
        Range in = hmget(k->at, n);
        if (own && bindings == 1 && made.in < in.in && in.in <= made.out) continue;
        if (only_keeps(k->c, n) || fixed_field(k->c, n)) continue;
        bool again = !moves;
        for (ptrdiff_t j = 0; !again && j < arrlen(kept); j++) again = kept[j] == n;
        CallAccess *acc = NULL;
        node_accesses(k->c, n, &acc);
        for (ptrdiff_t a = 0; a < arrlen(acc); a++) {
            const Iron_Node *y = acc[a].x ? acc[a].x : acc[a].root;
            if (acc[a].lock || acc[a].under || acc[a].beside || acc[a].idle || !y) continue;
            if (!store_leads_to(s, acc[a].type) || !store_names(k, s, y) || store_held(k, s, n, own, acc[a].reads)) continue;
            if (!again && within_place(y, place)) continue;
            const Iron_Node *part = place_base(y) && place_base(y)->kind == IRON_NODE_IDENT && !s->result ? y : NULL;
            while (part && (within_place(s->value, part) || !refilled_before(k, part) || !only_refilled(k, part)))
                part = part->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)part)->object : NULL;
            if (part) continue;
            if (guard_taken(k->c, place_base(y)) || argument_only_handed(k->c, n, y)) continue;
            beside_fact(k, acc[a].type, !acc[a].reads, s->given);
        }
        arrfree(acc);
    }
    arrfree(after);
    arrfree(kept);
}

/* The local that a lock made at the top of the stack is put in, and whether
 * anything but the function and its tasks ever has it: the nodes at which it
 * goes elsewhere. */
typedef struct {
    Ctx              *c;
    const Iron_Node  *decl;
    Confine           k;
    const Iron_Node **out;   /* stb_ds */
} HandedOn;

static bool handed_on_visit(Iron_Visitor *v, Iron_Node *n) {
    HandedOn *l = v->ctx;
    Iron_Visitor in = { &l->k, confine_visit, NULL };
    (void)confine_visit(&in, n);
    if (l->k.escapes) {
        l->k.escapes = false;
        /* (confine_visit pushes a closure only while nothing escaped; an
         * identifier is none.) */
        const Iron_Node *at = n;
        for (ptrdiff_t i = arrlen(l->k.parents) - 2; i >= 0; i--) {
            const Iron_Node *p = l->k.parents[i];
            if (p->kind == IRON_NODE_BLOCK) break;
            at = p;
            if (p->kind == IRON_NODE_CALL || p->kind == IRON_NODE_METHOD_CALL || p->kind == IRON_NODE_CONSTRUCT ||
                p->kind == IRON_NODE_LAMBDA)
                break;
        }
        arrput(l->out, at);
    }
    return true;
}

static void handed_on_post(Iron_Visitor *v, Iron_Node *n) {
    HandedOn *l = v->ctx;
    Iron_Visitor in = { &l->k, NULL, confine_post };
    confine_post(&in, n);
}

/* A new local around a lock: `out` has where it is handed on. False when the
 * value is not one. */
static bool lock_leaves(Names *k, const Iron_Node *d, const Iron_Node ***out) {
    if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->is_global || ((const Iron_ValDecl *)d)->binding_count)
        return false;
    HandedOn l = { k->c, d, { .c = k->c, .decl = d, .anywhere = true, .in_lambda = true, .locks = true }, NULL };
    Iron_Visitor v = { &l, handed_on_visit, handed_on_post };
    iron_ast_walk((Iron_Node *)k->c->fn->decl, &v);
    arrfree(l.k.parents);
    arrfree(l.k.closures);
    *out = l.out;
    return true;
}

static bool makes_lock(const Ctx *c, const Iron_Node *n);
static bool channel_stays_local(Ctx *c, const Iron_Node *receiver);

static bool channel_stays_here(Ctx *c, const Iron_Node *v);

static bool channel_of_locks(const Iron_Type *t);
static void sent_types(const Iron_Type *t, Reached **out, int depth);

/* Is every lock around an object that the value leads to made with it? */
static bool locks_new(Ctx *c, const Iron_Node *e, int depth) {
    if (!e || depth > 32) return false;
    /* (What a call takes out of a channel it is given is no new lock, nor one it
     * makes and sends there.) */
    if (channel_of_locks(node_type(e)) && !makes_channel(e)) return false;
    if (!holds_a_lock(c, e)) return true;
    if (e->kind == IRON_NODE_RC) return locks_new(c, ((const Iron_RcExpr *)e)->inner, depth + 1);
    if (e->kind == IRON_NODE_ARRAY_LIT) {
        const Iron_ArrayLit *a = (const Iron_ArrayLit *)e;
        for (int i = 0; i < a->element_count; i++)
            if (!locks_new(c, a->elements[i], depth + 1)) return false;
        return true;
    }
    if (e->kind != IRON_NODE_CALL && e->kind != IRON_NODE_CONSTRUCT && e->kind != IRON_NODE_METHOD_CALL) return false;
    if (makes_lock(c, e)) return true;
    StartArgs a = start_args(e);
    const Iron_Node *d = iron_borrow_call_target(c->summaries, e);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    /* (With no target, only `T(...)` makes what it gives.) */
    const Iron_Node *callee = e->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)e)->callee : NULL;
    const Iron_Symbol *f = callee && callee->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
    if (d ? !s || s->incomplete || s->touches_guarded || !reads_plain_globals(s) || s->runs_any || iron_borrow_decl_is_foreign(d)
          : e->kind != IRON_NODE_CONSTRUCT && !(f && f->sym_kind == IRON_SYM_TYPE))
        return false;
    if (a.recv && !locks_new(c, a.recv, depth + 1)) return false;
    for (int i = 0; i < a.count; i++)
        if (!locks_new(c, a.args[i], depth + 1)) return false;
    return true;
}

/* The call has the lock only while it runs: the callee has nowhere to keep it. */
static bool lock_only_lent(Names *k, const Iron_Node *n) {
    if (n->kind != IRON_NODE_CALL) return false;
    const Iron_Node *d = iron_borrow_call_target(k->c->summaries, n);
    const Iron_BorrowSummary *s = d && d->kind == IRON_NODE_FUNC_DECL && !iron_borrow_decl_is_foreign(d) ? iron_borrow_summary_of(k->c->summaries, d) : NULL;
    if (!s || !((const Iron_FuncDecl *)d)->body || s->incomplete || s->detaches || s->runs_any || !reads_plain_globals(s) || s->writes_globals ||
        s->written_global_count || s->changed_global_count || !type_inert(node_type(n)))
        return false;
    StartArgs a = start_args(n);
    for (int i = 0; i < a.count; i++)
        for (int j = i + 1; j < a.count; j++)
            if (!a.args[i] || !a.args[j] || (open_type(lock_names(k), node_type(a.args[i])) && open_type(lock_names(k), node_type(a.args[j])) && locks_mix(a.args[i], a.args[j])))
                return false;
    return true;
}

/* The value is a new local that nothing but the function and its tasks has. */
static bool lock_private(Names *k, const Iron_Node *v) {
    const Iron_Ident *id = v ? place_root(v) : NULL;
    const Iron_Node *d = id ? iron_flow_ident_binding((const Iron_Node *)id).decl : NULL;
    const Iron_Node *init = d && d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init : NULL;
    if (!init || !locks_new(k->c, init, 0)) return false;
    const Iron_Node **out = NULL;
    bool local = lock_leaves(k, d, &out);
    for (ptrdiff_t i = 0; local && i < arrlen(out); i++)
        /* (A lambda keeps what a call in it is given.) */
        local = hmget(k->at, out[i]).closure == hmget(k->at, d).closure && lock_only_lent(k, out[i]);
    arrfree(out);
    return local;
}

static void store_named(Names *k, Store *s) {
    if (s->twin) {
        ptrdiff_t at = hmgeti(k->made, s->at);
        int i = at >= 0 ? k->made[at].value : names_add(k, NULL);
        if (at < 0) hmput(k->made, s->at, i);
        arrput(s->of, i);
        return;
    }
    mentioned(k, s->value, &s->of);
    if (s->result && !arrlen(s->of)) arrput(s->of, names_result(k, s->value));
}

/* What a store says of the function, and where its uses start. */
static void store_seen(Names *k, Store *s, bool makes) {
    store_named(k, s);
    if (!arrlen(s->of)) return;
    const Iron_Node *fn = k->c->fn->decl;
    Iron_Node *const *params = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->params
                                                                 : ((const Iron_FuncDecl *)fn)->params;
    int count = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->param_count
                                                  : ((const Iron_FuncDecl *)fn)->param_count;
    for (int i = 0; i < (int)arrlen(k->decls); i++) {
        const Iron_Node *d = k->decls[i];
        int slot = -1;
        if (!d || (d != fn && d->kind != IRON_NODE_PARAM) || !store_has(k, s, i)) continue;
        if (d == fn) slot = iron_borrow_summary_self_slot(k->own);
        if (s->given) continue;
        for (int p = 0; slot < 0 && p < count; p++)
            if (params[p] == d) slot = iron_borrow_summary_slot(k->own, fn, p);
        if (slot >= 0 && slot < k->own->param_count && !k->own->params[slot].locked)
            k->own->params[slot].locked = k->changed = true;
        /* (No parameter of the function: of a lambda in it.) */
        if (slot < 0 && !k->own->lambda_locks) k->own->lambda_locks = k->changed = true;
    }
    /* A lock made here is nobody else's until it is handed on. */
    const Iron_Node *home = NULL;
    for (ptrdiff_t i = arrlen(k->stack) - 1; makes && i >= 0 && k->stack[i]->kind != IRON_NODE_BLOCK; i--)
        if (k->stack[i]->kind == IRON_NODE_VAL_DECL) home = k->stack[i];
    const Iron_Node **out = NULL;
    if (home && lock_leaves(k, home, &out)) {
        for (ptrdiff_t i = 0; i < arrlen(out); i++) store_uses(k, s, out[i]);
        arrfree(out);
    } else {
        store_uses(k, s, s->at);
        /* What runs beside a task that stores it, or after the task. */
        Iron_Node **scopes = k->c->scopes;
        for (ptrdiff_t i = arrlen(scopes) - 1; i >= 0; i--) {
            if (scopes[i]->kind != IRON_NODE_SPAWN) continue;
            Iron_Node **around = NULL;
            for (ptrdiff_t j = 0; j < i; j++) arrput(around, scopes[j]);
            k->c->scopes = around;
            store_uses(k, s, scopes[i]);
            arrfree(around);
        }
        k->c->scopes = scopes;
    }
}

/* `return c`, of an object that is in a lock. */
typedef struct { Names *k; const Store *s; bool found, lambda; const Iron_Node **in; } Returned;

static bool returned_visit(Iron_Visitor *v, Iron_Node *n) {
    Returned *r = v->ctx;
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) arrput(r->in, (const Iron_Node *)n);
    const Iron_Node *in = arrlen(r->in) ? arrlast(r->in) : NULL;
    /* (What a task returns is named by the code around it.) */
    if (n->kind == IRON_NODE_RETURN && !(in && in->kind == IRON_NODE_SPAWN)) *(in ? &r->lambda : &r->found) |= store_names(r->k, r->s, ((const Iron_ReturnStmt *)n)->value);
    return true;
}

static void returned_post(Iron_Visitor *v, Iron_Node *n) {
    Returned *r = v->ctx;
    if (arrlen(r->in) && arrlast(r->in) == n) (void)arrpop(r->in);
}

static void store_hops(Names *k, const Store *s, bool makes);

static void store_done(Names *k, Store *s, bool makes) {
    if (k->collect) {
        if (s->given) return;
        store_named(k, s);
        arrput(k->puts, *s);
        return;
    }
    if (!s->hop) arrsetlen(k->hops, 0);
    store_seen(k, s, makes);
    if (arrlen(s->of) && !s->given && !(k->own->result_locked && k->own->lambda_locks)) {
        Returned r = { k, s, false, false, NULL };
        Iron_Visitor v = { &r, returned_visit, returned_post };
        iron_ast_walk((Iron_Node *)k->c->fn->decl, &v);
        arrfree(r.in);
        if (r.found && !k->own->result_locked) k->own->result_locked = k->changed = true;
        if (r.lambda && !k->own->lambda_locks) k->own->lambda_locks = k->changed = true;
    }
    if (arrlen(s->of) && arrlen(k->channels) && !s->twin) store_hops(k, s, makes);
    arrfree(s->of);
}

/* ... and of one that goes through a channel (#3890)
 *
 * A channel that stays in the function shows nothing of what was sent on it,
 * and a name joined with all that passes through would refuse the usual
 * worker. The object is followed one way at a time instead. Before the
 * store: what came out of the channel and was stored is what some `send`
 * put in, so the name it was sent under is one of its names. After it: an
 * object that is in a lock and is sent comes out at a `recv`, which is then
 * a call that gives back an object in a lock. A `send` hands one object over
 * once: one that was already received is not received again, unless it is
 * sent by another statement, or by the same one again. (Any other channel is
 * the send rule's: the sender may not go on using what it sent.) */
static bool hop_new(Names *k, ptrdiff_t use) {
    for (ptrdiff_t i = 0; i < arrlen(k->hops); i++)
        if (k->hops[i] == use) return false;
    arrput(k->hops, use);
    return true;
}

static void store_hops(Names *k, const Store *s, bool makes) {
    for (ptrdiff_t i = 0; i < arrlen(k->channels); i++) {
        ChannelUse u = k->channels[i];
        if (u.uses) continue;
        if (!u.sent) {
            /* What was sent before it was stored. */
            if (s->back || !store_has(k, s, names_result(k, u.call))) continue;
            for (ptrdiff_t j = 0; j < arrlen(k->channels); j++) {
                ChannelUse from = k->channels[j];
                if (from.channel != u.channel || !from.sent || !hop_new(k, j)) continue;
                Store t = { .at = s->at, .value = from.sent, .guard = s->guard, .lock = s->lock, .given = s->given,
                            .owner = s->owner, .hop = j + 1 };
                store_done(k, &t, makes);
            }
            continue;
        }
        if (!store_names(k, s, u.sent)) continue;
        bool out = s->hop == i + 1;
        for (ptrdiff_t j = 0; !out && j < arrlen(k->channels); j++)
            out = k->channels[j].channel == u.channel && !k->channels[j].sent && !k->channels[j].uses && store_has(k, s, names_result(k, k->channels[j].call));
        if (out) {
            /* It came out already: is the same object sent again, after the
             * store or, by another statement, on the way to it? */
            int bindings = 0, *of = NULL;
            mentioned(k, u.sent, &of);
            Iron_Node **after = runs_after(k, s->at, first_binding(k, of, s->at, &bindings), false, NULL);
            bool again = in_nodes(after, u.call);
            arrfree(after);
            if (!again && s->hop != i + 1) {
                after = runs_after(k, u.call, first_binding(k, of, u.call, &bindings), false, NULL);
                again = in_nodes(after, s->at);
                arrfree(after);
            }
            arrfree(of);
            if (!again) continue;
        }
        Iron_Node **after = NULL;
        for (ptrdiff_t j = 0; j < arrlen(k->channels); j++) {
            ChannelUse to = k->channels[j];
            if (to.channel != u.channel || to.sent || to.uses || !hop_new(k, j)) continue;
            /* The name of one received before the store ... */
            Store t = { .at = s->at, .value = to.call, .guard = s->guard, .lock = s->lock, .given = s->given,
                        .owner = s->owner, .hop = j + 1, .back = true };
            store_done(k, &t, makes);
            /* ... and one that is received from there on. */
            if (!after) after = runs_after(k, s->at, NULL, false, NULL);
            if (hmget(k->at, s->at).closure == hmget(k->at, to.call).closure && !in_nodes(after, to.call)) continue;
            Store r = t;
            r.at = to.call;
            r.result = true;
            r.of = NULL;
            Iron_Node **scopes = k->c->scopes;
            k->c->scopes = to.scopes;
            store_done(k, &r, false);
            k->c->scopes = scopes;
        }
        /* A callee that takes it out uses it by a name of its own. */
        for (ptrdiff_t j = 0; j < arrlen(k->channels); j++) {
            ChannelUse to = k->channels[j];
            if (to.channel != u.channel || !to.uses || store_held(k, s, to.call, NULL, !to.writes)) continue;
            if (!after) after = runs_after(k, s->at, NULL, false, NULL);
            if (hmget(k->at, s->at).closure == hmget(k->at, to.call).closure && !in_nodes(after, to.call)) continue;
            k->changed |= iron_borrow_add_beside(k->own, to.uses, to.writes, s->given, k->c->arena);
        }
        arrfree(after);
    }
}

/* The guard `g` a store is made with: its binding, and its lock. */
static void store_guard(Names *k, Store *s, const Iron_Node *g) {
    const Iron_Node *d = g && g->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(g).decl : NULL;
    s->guard = d;
    s->lock = guard_of(k->c, g);
}

/* `l` of the guard `l.lock()`, whether it has a name or not. */
static const Iron_Node *guard_from(const Iron_Node *g) {
    const Iron_Node *d = g && g->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(g).decl : NULL;
    if (d) g = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init : NULL;
    return g && g->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)g)->object : NULL;
}

/* The guard that hands out the object the place `v` is in, or NULL. */
static const Iron_Node *place_guard(Ctx *c, const Iron_Node *v) {
    v = place_base(lent_place(v));
    if (!v) return NULL;
    if (v->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = iron_flow_ident_binding(v).decl;
        v = d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count ? ((const Iron_ValDecl *)d)->init : NULL;
    }
    (void)c;
    const Iron_MethodCallExpr *get = v && v->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)v : NULL;
    return get && get->object && is_guard(node_type(get->object)) ? get->object : NULL;
}

static bool is_lock_type(const Iron_Type *t) { return is_named_object(t, "Mutex") || is_named_object(t, "RWLock"); }

/* Is a value of the program put in a lock by the call: `Mutex(c)`? */
static bool makes_lock(const Ctx *c, const Iron_Node *n) {
    if (!is_lock_type(node_type(n)) || node_type(n)->kind != IRON_TYPE_OBJECT) return false;
    const Iron_Node *d = iron_borrow_call_target(c->summaries, n);
    const char *of = d && d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->type_name : NULL;
    return !d || (of && (strcmp(of, "Mutex") == 0 || strcmp(of, "RWLock") == 0));
}

/* The value the call is given that has the lock: the function's alone when
 * every one of them is. */
static bool locks_given_private(Names *k, const StartArgs *a, bool *any) {
    for (int i = a->recv ? -1 : 0; i < a->count; i++) {
        const Iron_Node *arg = i < 0 ? a->recv : a->args[i];
        CallAccess *held = NULL;
        if (arg) held_accesses(k->c, arg, node_type(arg), NULL, &held);
        bool locks = arrlen(held) > 0;
        arrfree(held);
        if (!locks) continue;
        *any = true;
        if (!lock_private(k, arg) && !locks_new(k->c, arg, 0)) return false;
    }
    return *any;
}

/* The one lock the call reaches an object under, when it has a name here:
 * where the callee puts what it is given. */
static const Iron_Node *only_lock(Ctx *c, const Iron_Node *n) {
    CallAccess *acc = NULL;
    call_accesses(c, n, &acc);
    const Iron_Node *lock = NULL;
    bool one = true;
    for (ptrdiff_t i = 0; one && i < arrlen(acc); i++) {
        if (!acc[i].held || acc[i].beside) continue;
        one = acc[i].lock && (!lock || same_place(lock, acc[i].lock));
        lock = acc[i].lock;
    }
    arrfree(acc);
    return one ? lock : NULL;
}

static int value_locks_given(Ctx *c, const Iron_Node *e, bool result);

/* The callee puts one object in a lock of slot `i` and in one of slot `j`
 * (twins). It has no name here: it is met under those locks alone. */
static void twin_stores(Names *k, const Iron_Node *n, const Iron_BorrowSummary *sum, const StartArgs *a, int first) {
    const Iron_Node *d = iron_borrow_call_target(k->c->summaries, n);
    const Iron_MethodDecl *md = d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
    int self = iron_borrow_summary_self_slot(sum);
    uint64_t in = sum->result_twins ? (1ull << TWIN_RESULT) | sum->result_twins : 0;
    for (int i = 0; i < sum->param_count; i++) in |= sum->params[i].twins ? (1ull << twin_bit(i)) | sum->params[i].twins : 0;
    int slots = sum->param_count > TWIN_RESULT ? sum->param_count : TWIN_RESULT;
    for (int at = 0; in && at < slots + 2; at++) {
        /* (The result and a global come after the slots.) */
        int slot = at < slots ? at : TWIN_RESULT + (at - slots);
        bool param = at < slots;
        if (!(in & (1ull << (param ? twin_bit(slot) : slot)))) continue;
        const Iron_Node *arg = NULL;
        if (param && slot == self) arg = a->recv;
        for (int i = 0; param && !arg && i < a->count; i++)
            if (iron_borrow_summary_slot(sum, d, first + i) == slot) arg = a->args[i];
        /* A lock that is made there is nobody else's yet. */
        if (param && slot >= TWIN_MANY && !arg) continue;
        bool made = (!param && slot == TWIN_RESULT) || (param && md && md->is_init && slot == self);
        if (!k->collect && (made || (arg && (lock_private(k, guard_from(arg) ? guard_from(arg) : arg) || locks_new(k->c, arg, 0))))) continue;
        uint64_t with = !param ? slot == TWIN_RESULT ? sum->result_twins : 0 : slot < sum->param_count ? sum->params[slot].twins : 0;
        Store s = { .at = n, .value = NULL, .twin = (param ? twin_bit(slot) : slot) + 1, .both = with & (1ull << (param ? twin_bit(slot) : slot)), .arg = arg };
        if (k->collect && s.both) {
            Store other = s;
            other.twin += 64;
            store_done(k, &other, false);
        }
        if (arg && is_guard(node_type(arg))) store_guard(k, &s, arg);
        else if (arg) s.lock = lock_place(k->c, arg);
        store_done(k, &s, false);
    }
}

static void store_call(Names *k, const Iron_Node *n) {
    StartArgs a = start_args(n);
    if (makes_lock(k->c, n)) {
        for (int i = 0; i < a.count; i++) {
            if (!open_type(k, node_type(a.args[i]))) continue;
            Store s = { .at = n, .value = a.args[i], .owner = n };
            store_done(k, &s, true);
        }
        return;
    }
    const Iron_Node *guard = a.recv && is_guard(node_type(a.recv)) ? a.recv : a.recv ? place_guard(k->c, a.recv) : NULL;
    for (int i = 0; !guard && i < a.count; i++) guard = a.args[i] ? place_guard(k->c, a.args[i]) : NULL;
    const Iron_Node *d = iron_borrow_call_target(k->c->summaries, n);
    const Iron_BorrowSummary *sum = d ? iron_borrow_summary_of(k->c->summaries, d) : NULL;
    if (guard) {
        /* Given to the guard, or beside a part of what it hands out. */
        bool alone = !k->collect && guard_from(guard) && lock_private(k, guard_from(guard));
        for (int i = a.recv && a.recv != guard ? -1 : 0; !alone && i < a.count; i++) {
            const Iron_Node *arg = i < 0 ? a.recv : a.args[i];
            if (!arg || !open_type(k, node_type(arg)) || place_guard(k->c, arg)) continue;
            if (a.recv != guard && i >= 0 && iron_loan_rc_local_call(k->c->summaries, n, arg)) continue;
            Store s = { .at = n, .value = arg, .owner = guard };
            store_guard(k, &s, guard);
            store_done(k, &s, false);
        }
        if (a.recv == guard) return;
    }
    /* A function it is given may give back an object that is in a lock, and the
     * call may give that back (`xs.map(f)`). */
    int gives = 0;
    for (int i = 0; gives != 1 && i < a.count; i++) {
        const Iron_Type *t = node_type(a.args[i]);
        if (!t || t->kind != IRON_TYPE_FUNC || !open_type(k, t->func.return_type) || !open_type(k, node_type(n))) continue;
        int one = value_locks_given(k->c, a.args[i], true);
        gives = one ? one : gives;
    }
    if (gives) {
        Store s = { .at = n, .value = n, .given = gives == 2, .result = true };
        store_done(k, &s, false);
    }
    const Iron_Node *value = NULL;
    if (!d && iron_borrow_value_call(k->c->summaries, n, &value)) {
        /* A function value: one that is here says what it does (its body is
         * read with this function's), another may put it in a lock. */
        const Iron_Node *f = n->kind == IRON_NODE_CALL ? iron_borrow_called_lambda(((const Iron_CallExpr *)n)->callee) : NULL;
        for (int i = -1; !f && i < a.count; i++) {
            const Iron_Node *arg = i < 0 ? n : a.args[i];
            if (!arg || !open_type(k, node_type(arg))) continue;
            Store s = { .at = n, .value = arg, .given = true, .result = i < 0 };
            store_done(k, &s, false);
        }
        return;
    }
    if (!sum) return;
    /* What the callee puts in a lock. (The signature of an interface says what
     * its implementations do.) */
    int first = d->kind == IRON_NODE_METHOD_DECL ? iron_method_recv_count((const Iron_MethodDecl *)d) : 0;
    bool init = d->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)d)->is_init;
    int self = iron_borrow_summary_self_slot(sum);
    bool init_locked = init && self >= 0 && self < sum->param_count && sum->params[self].locked;
    bool asked = false, alone = false, locks = false;
    for (int i = a.recv ? -1 : 0; i <= a.count; i++) {
        bool result = i == a.count;
        const Iron_Node *v = result ? n : i < 0 ? a.recv : a.args[i];
        int slot = result ? -1 : i < 0 ? iron_borrow_summary_self_slot(sum) : iron_borrow_summary_slot(sum, d, first + i);
        if (result ? !(init ? init_locked : sum->result_locked)
                   : !v || slot < 0 || slot >= sum->param_count || !sum->params[slot].locked || !open_type(k, node_type(v)))
            continue;
        if (!asked) alone = locks_given_private(k, &a, &locks) && !k->collect;
        asked = true;
        if (alone && !init && !sum->touches_guarded) break;
        Store s = { .at = n, .value = v, .result = result };
        for (int g = 0; g < a.count; g++)
            if (a.args[g] && is_guard(node_type(a.args[g]))) store_guard(k, &s, a.args[g]);
        if (!s.guard) s.lock = only_lock(k->c, n);
        /* (The one lock there is may be the new object's.) */
        store_done(k, &s, init && !sum->touches_guarded && (alone || !locks));
    }
    twin_stores(k, n, sum, &a, first);
}

/* Where the function's caller has the lock of the store: a bit for each slot,
 * for the result, and for a global. */
static uint64_t owner_slots(Names *k, const Store *s) {
    Names *w = lock_names(k);
    const Iron_Node *fn = k->c->fn->decl;
    Iron_Node *const *params = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->params
                                                                 : ((const Iron_FuncDecl *)fn)->params;
    int count = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->param_count
                                                  : ((const Iron_FuncDecl *)fn)->param_count;
    Store in = *s;
    in.of = NULL;
    store_owner(w, s, &in.of);
    uint64_t slots = twin_slot(s) == TWIN_GLOBAL ? 1ull << TWIN_GLOBAL : 0;
    for (int i = 0; arrlen(in.of) && i < (int)arrlen(w->decls); i++) {
        const Iron_Node *d = w->decls[i];
        if (!d || !names_among(w, in.of, i)) continue;
        int slot = d == fn ? iron_borrow_summary_self_slot(k->own) : -1;
        for (int p = 0; slot < 0 && p < count; p++)
            if (params[p] == d) slot = iron_borrow_summary_slot(k->own, fn, p);
        if (slot >= 0) slots |= 1ull << twin_bit(slot);
        if ((d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) ||
            (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global))
            slots |= 1ull << TWIN_GLOBAL;
    }
    if (arrlen(in.of)) {
        Returned r = { w, &in, false, false, NULL };
        Iron_Visitor v = { &r, returned_visit, returned_post };
        iron_ast_walk((Iron_Node *)fn, &v);
        arrfree(r.in);
        if (r.found) slots |= 1ull << TWIN_RESULT;
    }
    arrfree(in.of);
    return slots;
}

/* What came out of a channel and was put in a lock has the names it was sent
 * under. */
static void puts_received(Names *k) {
    for (ptrdiff_t i = 0; i < arrlen(k->puts); i++) {
        arrsetlen(k->hops, 0);
        for (ptrdiff_t j = 0; j < arrlen(k->channels); j++) {
            ChannelUse u = k->channels[j];
            if (u.sent || u.uses || !store_has(k, &k->puts[i], names_result(k, u.call)) || !hop_new(k, j)) continue;
            for (ptrdiff_t m = 0; m < arrlen(k->channels); m++)
                if (k->channels[m].sent && k->channels[m].channel == u.channel) mentioned(k, k->channels[m].sent, &k->puts[i].of);
            j = -1;
        }
    }
}

/* The objects the function leaves in two locks its caller may have. */
static void twins_seen(Names *k) {
    for (ptrdiff_t i = 0; i < arrlen(k->puts); i++) {
        for (ptrdiff_t j = i; j < arrlen(k->puts); j++) {
            const Store *a = &k->puts[i], *b = &k->puts[j];
            if (i == j ? !store_repeats(k, a) : same_lock(a, b) || !sets_meet(k, a->of, b->of)) continue;
            if (i != j && !stores_overlap(k, a, b)) continue;
            uint64_t x = owner_slots(k, a), y = owner_slots(k, b);
            for (int s = -1; x && y && s < k->own->param_count; s++) {
                uint64_t bit = 1ull << (s < 0 ? TWIN_RESULT : twin_bit(s)), with = (x & bit ? y : 0) | (y & bit ? x : 0);
                uint64_t *to = s < 0 ? &k->own->result_twins : &k->own->params[s].twins;
                if (with & ~*to) { *to |= with; k->changed = true; }
            }
        }
    }
}

/* What a call does beside a lock is done by the function. */
static void store_passed(Names *k, const Iron_Node *n) {
    CallAccess *acc = NULL;
    call_accesses(k->c, n, &acc);
    for (ptrdiff_t i = 0; i < arrlen(acc); i++)
        if (acc[i].beside && !(acc[i].root && lock_private(k, acc[i].root))) beside_fact(k, acc[i].type, !acc[i].reads, acc[i].given);
    arrfree(acc);
    /* What it does if the function value it is given locks the object, when
     * that is a parameter here too: this caller knows no more. */
    const Iron_Node *d = iron_borrow_run_block(n) ? NULL : iron_borrow_call_target(k->c->summaries, n);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(k->c->summaries, d) : NULL;
    StartArgs a = start_args(n);
    bool passes = false;
    for (int i = 0; s && s->beside_count && !passes && i < a.count; i++)
        passes = node_type(a.args[i]) && node_type(a.args[i])->kind == IRON_TYPE_FUNC && value_locks_given(k->c, a.args[i], false) == 2;
    for (int i = 0; passes && i < s->beside_count; i++)
        if (s->beside[i].given) k->changed |= iron_borrow_add_beside(k->own, s->beside[i].name, s->beside[i].write, true, k->c->arena);
}

static void channel_use(Names *k, const Iron_Node *channel, ChannelUse u) {
    u.channel = ((const Iron_Ident *)channel)->resolved_sym;
    for (ptrdiff_t i = 0; i < arrlen(k->c->scopes); i++) arrput(u.scopes, k->c->scopes[i]);
    arrput(k->channels, u);
}

static void channel_seen(Names *k, const Iron_Node *n) {
    /* What a callee sends, receives, and does with what it received. */
    CallSend *sends = NULL;
    call_sends(k->c, n, &sends);
    for (ptrdiff_t i = 0; i < arrlen(sends); i++)
        if (open_type(k, node_type(sends[i].value)) && channel_stays_here(k->c, sends[i].channel))
            channel_use(k, sends[i].channel, (ChannelUse){ .call = n, .sent = sends[i].value });
    arrfree(sends);
    const Iron_Node *d = iron_borrow_call_target(k->c->summaries, n);
    const Iron_BorrowSummary *sum = d ? iron_borrow_summary_of(k->c->summaries, d) : NULL;
    for (int i = 0; sum && i < sum->param_count; i++) {
        bool gives = sum->params[i].receives & IRON_BORROW_HANDS_IN_RESULT, uses = false;
        for (int r = 0; r < sum->received_count; r++) uses |= sum->received[r].slot == i;
        const Iron_Node *arg = gives || uses ? arg_of_slot(k->c, n, i) : NULL;
        if (!arg || !channel_stays_here(k->c, arg)) continue;
        if (gives) channel_use(k, arg, (ChannelUse){ .call = n });
        for (int r = 0; r < sum->received_count; r++)
            if (sum->received[r].slot == i) channel_use(k, arg, (ChannelUse){ .call = n, .uses = sum->received[r].name, .writes = sum->received[r].write });
    }
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (!mc || !mc->method || !mc->object || mc->object->kind != IRON_NODE_IDENT || !is_named_object(node_type(mc->object), "Channel")) return;
    bool sent = iron_channel_sends(mc->method) && mc->arg_count == 1;
    const Iron_Node *moved = sent ? mc->args[0] : n;
    if ((!sent && !iron_channel_receives(mc->method)) || !open_type(k, node_type(moved)) ||
        (!channel_stays_local(k->c, mc->object) && !channel_stays_here(k->c, mc->object)))
        return;
    channel_use(k, mc->object, (ChannelUse){ .call = n, .sent = sent ? moved : NULL });
}

static bool stores_visit(Iron_Visitor *v, Iron_Node *n) {
    Names *k = v->ctx;
    arrput(k->stack, (const Iron_Node *)n);
    if (call_node(n)) {
        store_call(k, n);
        if (k->collect) channel_seen(k, n);
        else store_passed(k, n);
    } else if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
        const Iron_Node *guard = a->target && a->target->kind != IRON_NODE_IDENT && open_type(k, node_type(a->value))
                                     ? place_guard(k->c, a->target) : NULL;
        if (guard && (k->collect || !(guard_from(guard) && lock_private(k, guard_from(guard))))) {
            Store s = { .at = n, .value = a->value, .owner = guard };
            store_guard(k, &s, guard);
            store_done(k, &s, false);
        }
    }
    const Iron_BlockRun *runs = runs_of(k->c, n);
    for (ptrdiff_t i = 0; !k->collect && i < arrlen(runs); i++) store_passed(k, runs[i].run);
    if (is_thread_scope(n)) arrput(k->c->scopes, n);
    return true;
}

static void stores_post(Iron_Visitor *v, Iron_Node *n) {
    Names *k = v->ctx;
    if (is_thread_scope(n)) (void)arrpop(k->c->scopes);
    (void)arrpop(k->stack);
}

/* Is there anything to read the function for? */
typedef struct { const Ctx *c; bool found; } AnyStore;

static bool any_store_visit(Iron_Visitor *v, Iron_Node *n) {
    AnyStore *s = v->ctx;
    const Iron_BlockRun *runs = iron_borrow_runs_of(n);
    for (ptrdiff_t i = -1; !s->found && i < arrlen(runs); i++) {
        const Iron_Node *call = i < 0 ? n : runs[i].run;
        if (!call_node(call)) continue;
        const Iron_Node *d = i < 0 ? iron_borrow_call_target(s->c->summaries, call) : iron_borrow_run_block(call);
        const Iron_BorrowSummary *sum = d ? iron_borrow_summary_of(s->c->summaries, d) : NULL;
        s->found = sum && (sum->beside_count || sum->result_locked || sum->result_twins);
        const Iron_Node *held = NULL;
        if (!d && iron_borrow_value_call(s->c->summaries, call, &held)) s->found = true;
        StartArgs args = start_args(call);
        for (int k = 0; !s->found && k < args.count; k++) s->found = node_type(args.args[k]) && node_type(args.args[k])->kind == IRON_TYPE_FUNC;
        for (int p = 0; sum && !s->found && p < sum->param_count; p++) s->found = sum->params[p].locked || sum->params[p].twins;
    }
    if (n->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)n)->object)
        s->found |= is_guard(node_type(((const Iron_MethodCallExpr *)n)->object));
    if (call_node(n) && is_lock_type(node_type(n))) s->found = true;
    return !s->found;
}

static void names_free(Names *k) {
    if (k->owners) names_free(k->owners);
    free(k->owners);
    for (ptrdiff_t i = 0; i < arrlen(k->puts); i++) arrfree(k->puts[i].of);
    for (ptrdiff_t i = 0; i < arrlen(k->channels); i++) arrfree(k->channels[i].scopes);
    arrfree(k->puts);
    arrfree(k->channels);
    arrfree(k->hops);
    hmfree(k->made);
    hmfree(k->names);
    hmfree(k->calls);
    arrfree(k->sets);
    arrfree(k->decls);
    hmfree(k->at);
    hmfree(k->open);
    arrfree(k->guards);
    arrfree(k->defers);
    arrfree(k->leaves);
    arrfree(k->stack);
    arrfree(k->closures);
}

/* Which parameters have a lock that the result has too: `return b`. */
typedef struct { Names *w; int *of; const Iron_Node **in; } ReturnedLock;

static bool returned_lock_visit(Iron_Visitor *v, Iron_Node *n) {
    ReturnedLock *r = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind == IRON_NODE_RETURN) mentioned(r->w, ((const Iron_ReturnStmt *)n)->value, &r->of);
    return true;
}

static void result_locks(Names *k) {
    Names *w = lock_names(k);
    const Iron_Node *fn = k->c->fn->decl;
    ReturnedLock r = { w, NULL, NULL };
    Iron_Visitor v = { &r, returned_lock_visit, NULL };
    iron_ast_walk((Iron_Node *)fn, &v);
    Iron_Node *const *params = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->params
                                                                 : ((const Iron_FuncDecl *)fn)->params;
    int count = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->param_count
                                                  : ((const Iron_FuncDecl *)fn)->param_count;
    for (int i = 0; arrlen(r.of) && i < (int)arrlen(w->decls); i++) {
        const Iron_Node *d = w->decls[i];
        if (!d || (d != fn && d->kind != IRON_NODE_PARAM) || !names_among(w, r.of, i)) continue;
        int slot = d == fn ? iron_borrow_summary_self_slot(k->own) : -1;
        for (int p = 0; slot < 0 && p < count; p++)
            if (params[p] == d) slot = iron_borrow_summary_slot(k->own, fn, p);
        if (slot >= 0 && slot < k->own->param_count && !k->own->params[slot].lock_out)
            k->own->params[slot].lock_out = k->changed = true;
    }
    arrfree(r.of);
}

/* May the function hand out a lock it was given? */
static bool returns_lock(Ctx *c, const Iron_Node *decl) {
    const Iron_Type *t = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->resolved_return_type
                       : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->resolved_return_type : NULL;
    if (!t || t->kind < IRON_TYPE_OBJECT) return false;
    Names k = { .c = c };
    return leads_to_lock(&k, t);
}

bool iron_borrow_beside_infer(const Iron_Node *decl, Iron_Program *program, Iron_BorrowSummaries *table,
                              Iron_Arena *arena, const _Atomic bool *cancel_flag) {
    Iron_BorrowSummary *own = iron_borrow_summary_mut(table, decl);
    if (!own || own->declared) return false;
    if (iron_borrow_runs_any(table)) iron_borrow_runs_read(table, decl);
    Ctx c;
    memset(&c, 0, sizeof(c));
    c.summaries = table;
    AnyStore any = { &c, false };
    Iron_Visitor av = { &any, any_store_visit, NULL };
    iron_ast_walk((Iron_Node *)decl, &av);
    c.program = program;
    bool returns = returns_lock(&c, decl);
    if (!any.found && !returns) return false;
    iron_thread_hidden_build(program, arena);
    hidden_build(program);
    Iron_BorrowFunc fn;
    memset(&fn, 0, sizeof(fn));
    fn.decl = (Iron_Node *)decl;
    c.fn = &fn;
    c.program = program;
    c.arena = arena;
    c.cancel = cancel_flag;
    build_homes(&c);
    Names k = { .c = &c, .own = own };
    Iron_Visitor nv = { &k, names_visit, names_post };
    iron_ast_walk((Iron_Node *)decl, &nv);
    arrsetlen(k.stack, 0);
    if (returns) result_locks(&k);
    Iron_Visitor sv = { &k, stores_visit, stores_post };
    k.collect = true;
    iron_ast_walk((Iron_Node *)decl, &sv);
    k.collect = false;
    puts_received(&k);
    twins_seen(&k);
    bool lambdas;
    do {
        /* (A lambda is read after the call it is given to.) */
        lambdas = own->lambda_locks;
        iron_ast_walk((Iron_Node *)decl, &sv);
    } while (own->lambda_locks != lambdas);
    names_free(&k);
    ctx_release(&c);
    hidden_free();
    iron_thread_hidden_free();
    return k.changed;
}

/* ── ... and what a call does then ── */

/* Does the function `d`, or one a function value may be when it is NULL, use
 * objects of the type beside a lock? 0: no, 1: it reads, 2: it writes. */
static int beside_in(Ctx *c, const Iron_Node *d, const char *name, bool given) {
    int most = 0;
    int total = d ? 1 : functions_count(c);
    for (int i = 0; i < total && most < 2; i++) {
        const Iron_Node *of = d ? d : functions_at(c, i);
        const Iron_BorrowSummary *s = of ? iron_borrow_summary_of(c->summaries, of) : NULL;
        for (int k = 0; s && k < s->beside_count; k++)
            if (s->beside[k].given == given && names_meet(s->beside[k].name, name)) most = s->beside[k].write ? 2 : most ? most : 1;
    }
    return most;
}

/* The same of a function value: the function it is known to hold. A lambda is
 * read with the function it is written in. */
static int beside_value(Ctx *c, const Iron_Node *e, const char *name) {
    const Iron_Node *f = iron_borrow_function_value(e);
    if (!f) f = iron_borrow_global_callee(c->summaries, e);
    if (f && f->kind == IRON_NODE_FUNC_DECL) return beside_in(c, f, name, false);
    if (f && f->kind == IRON_NODE_LAMBDA && c->fn) return beside_in(c, c->fn->decl, name, false);
    return beside_in(c, NULL, name, false);
}

/* May the function put in a lock what it is given, or give back an object
 * that is in one? */
static bool function_locks_given(const Iron_BorrowSummary *s) {
    bool locks = s->result_locked || s->lambda_locks;
    for (int i = 0; !locks && i < s->param_count; i++) locks = s->params[i].locked;
    return locks;
}

/* The same of a function value: 0 no, 1 yes, 2 when it is a parameter, and
 * the caller knows. `result`: of what the function gives back alone. */
static int value_locks_given(Ctx *c, const Iron_Node *e, bool result) {
    const Iron_Node *f = e ? iron_borrow_function_value(e) : NULL;
    if (!f && e) f = iron_borrow_global_callee(c->summaries, e);
    const Iron_BorrowSummary *s = NULL;
    if (f && f->kind == IRON_NODE_PARAM) return 2;
    if (f && f->kind == IRON_NODE_FUNC_DECL) s = iron_borrow_summary_of(c->summaries, f);
    if (f && f->kind == IRON_NODE_LAMBDA && c->fn) {
        s = iron_borrow_summary_of(c->summaries, c->fn->decl);
        return s && s->lambda_locks;
    }
    if (s) return result ? s->result_locked : function_locks_given(s);
    int total = functions_count(c);
    for (int i = 0; i < total; i++) {
        const Iron_Node *of = functions_at(c, i);
        s = of ? iron_borrow_summary_of(c->summaries, of) : NULL;
        if (s && (result ? s->result_locked || s->lambda_locks : function_locks_given(s))) return 1;
    }
    return 0;
}

/* What the call `n` reaches under locks (from `from` on in `out`), it may
 * reach with no lock too. */
static void beside_accesses(Ctx *c, const Iron_Node *n, CallAccess **out, ptrdiff_t from) {
    const Iron_Node *block = iron_borrow_run_block(n);
    CallAccess *held = NULL;
    /* (What a block touches is read off its body: the value says the rest.) */
    if (block && iron_borrow_summary_of(c->summaries, block) && iron_borrow_summary_of(c->summaries, block)->beside_count)
        value_accesses(c, ((const Iron_MethodCallExpr *)n)->object, &held);
    ptrdiff_t end = arrlen(*out);
    for (ptrdiff_t i = from; i < end; i++)
        if ((*out)[i].held && !(block && (*out)[i].of)) arrput(held, (*out)[i]);
    const Iron_Node *d = block ? block : iron_borrow_call_target(c->summaries, n);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    /* The lock may be one that only a function value names (`xs.map(mk)`). */
    for (int k = 0; s && k < s->beside_count; k++) {
        bool shown = s->beside[k].given;
        for (ptrdiff_t i = 0; !shown && i < arrlen(held); i++) shown = names_meet(s->beside[k].name, type_name_of(held[i].type));
        for (int i = 0; !shown && c->program && i < c->program->decl_count; i++) {
            const Iron_Node *of = c->program->decls[i];
            if (!of || of->kind != IRON_NODE_OBJECT_DECL || strcmp(((const Iron_ObjectDecl *)of)->name, s->beside[k].name) != 0) continue;
            arrput(*out, ((CallAccess){ .type = of, .reads = !s->beside[k].write, .shut = true, .beside = true }));
            shown = true;
        }
    }
    if (!arrlen(held)) return;
    StartArgs a = start_args(n);
    for (ptrdiff_t i = 0; i < arrlen(held); i++) {
        CallAccess h = held[i];
        if (!h.held) continue;
        const char *name = type_name_of(h.type);
        int does = d ? beside_in(c, d, name, false) : 0;
        /* What it does if a function it is given puts an object in a lock. */
        int may = d && does < 2 ? beside_in(c, d, name, true) : 0, locks = 0;
        bool functions = false;
        for (int k = 0; may && k < a.count; k++) {
            const Iron_Type *t = node_type(a.args[k]);
            if (!t || !type_hides(t, 0)) continue;
            int one = value_locks_given(c, a.args[k], false);
            locks = one == 1 || !locks ? one : locks;
            functions = true;
        }
        if (may && !functions) locks = value_locks_given(c, NULL, false);
        bool given = locks == 2 && may > does;
        if (locks && may > does) does = may;
        if (does < 2 && (s ? s->runs_any : !d && n->kind != IRON_NODE_CONSTRUCT)) {
            int more = 0;
            bool shown = false;
            if (!d && n->kind == IRON_NODE_CALL) { more = beside_value(c, ((const Iron_CallExpr *)n)->callee, name); shown = true; }
            for (int k = 0; k < a.count; k++) {
                const Iron_Type *t = node_type(a.args[k]);
                if (!t || t->kind != IRON_TYPE_FUNC) continue;
                int one = beside_value(c, a.args[k], name);
                more = one > more ? one : more;
                shown = true;
            }
            if (!shown) more = beside_in(c, NULL, name, false);
            given = given && more < does;
            does = more > does ? more : does;
        }
        if (!does) continue;
        bool had = false;
        for (ptrdiff_t k = end; !had && k < arrlen(*out); k++)
            had = (*out)[k].type == h.type && (*out)[k].root == h.of && !tables_differ((*out)[k].table, h.table);
        if (!had)
            arrput(*out, ((CallAccess){ .type = h.type, .root = h.of, .table = h.table, .reads = does == 1,
                                        .shut = true, .beside = true, .given = given }));
    }
    arrfree(held);
}

/* ── The turns of a parallel `for` (#1830) ───────────────────────────────── */

/* The turns of a parallel `for` run at the same time, and each holds what
 * the loop captured: they are the tasks of one spawn that is reached again
 * with nothing between two starts. Writing an outer binding in the body is
 * E0208 on every build (concurrency.c), which reads the statements of the
 * body and no further. What it cannot see is checked here, by the rules
 * that compare two tasks of one spawn:
 *
 *   - a turn may write the object a captured `shared` handle shares: a
 *     method of it that is not `readonly`, a function given it, a task
 *     the turn starts;
 *   - a task or a closure of the turn writes a captured `var`;
 *   - a turn writes an object it reaches with no identity (a field, an
 *     element, a second binding, a `weak` upgrade, what a call is given)
 *     and a turn may reach an object of that type, unless both do it under
 *     guards of one lock that is declared outside the loop.
 *
 * An object a turn makes and keeps to itself is its own. */

/* E0208 is reported in the loop, by the pass that runs after this one:
 * its write is the one to fix first, and very often the same one. */
static bool turn_write_reported(Ctx *c, Iron_Node *loop) {
    return iron_parallel_for_writes_outer(c->program, loop, &c->methods, c->arena);
}

/* A lock named by a place is one lock for every turn when it is not a
 * binding of the body. */
static bool lock_of_every_turn(const HolderScan *hs, const Iron_Node *place) {
    if (place && place->kind == IRON_NODE_VAL_DECL) return true;   /* a lock global */
    while (place && place->kind == IRON_NODE_FIELD_ACCESS)
        place = ((const Iron_FieldAccess *)place)->object;
    if (place && place->kind == IRON_NODE_VAL_DECL) return true;
    if (!place || place->kind != IRON_NODE_IDENT) return false;
    Iron_FlowBinding b = iron_flow_ident_binding(place);
    return b.decl && !holder_own(hs, b);
}

/* What a turn writes of what the loop captured. */
typedef struct {
    Ctx *c;
    const Iron_ForStmt *loop;
    int closures;                 /* tasks and lambdas around the node */
    const Iron_Node *at;          /* the first write found */
    const Iron_CaptureEntry *cap; /* of this capture */
} TurnWrites;

static const Iron_CaptureEntry *turn_capture(const TurnWrites *t, const Iron_Node *id) {
    const Iron_Symbol *sym = id && id->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)id)->resolved_sym
                                                               : NULL;
    for (int i = 0; sym && i < t->loop->pfor_capture_count; i++) {
        const Iron_CaptureEntry *cap = &t->loop->pfor_captures[i];
        if (cap->sym == sym && !iron_sync_type(cap->type)) return cap;
    }
    return NULL;
}

/* `for i in range(...)`: the variable has another value in each turn. */
static bool turn_counts(const Iron_ForStmt *fs) {
    if (fs->var_name2 || !fs->iterable || fs->iterable->kind != IRON_NODE_CALL) return false;
    const Iron_CallExpr *call = (const Iron_CallExpr *)fs->iterable;
    if (!call->callee || call->callee->kind != IRON_NODE_IDENT) return false;
    const Iron_Ident *id = (const Iron_Ident *)call->callee;
    /* The built-in, which has no declaration: not a binding named range. */
    return id->name && strcmp(id->name, "range") == 0 && id->resolved_sym &&
           !id->resolved_sym->decl_node && id->resolved_sym->sym_kind == IRON_SYM_FUNCTION &&
           (call->arg_count == 1 || call->arg_count == 2);
}

/* `xs[i]` with `i` the variable of a loop over a range: the turn's own
 * element (manual 7.4), which no other turn's `xs[i]` is. `xs.get(i)` of
 * a list that lends its elements is that element (#2410). */
static bool turn_own_element(const TurnWrites *t, const Iron_Node *place) {
    if (!place || !turn_counts(t->loop)) return false;
    const Iron_Node *index = place->kind == IRON_NODE_INDEX
                                 ? ((const Iron_IndexExpr *)place)->index
                                 : iron_ast_lent_item_index(place);
    return index && index->kind == IRON_NODE_IDENT &&
           iron_flow_ident_binding(index).decl == (const Iron_Node *)t->loop;
}

static bool turn_writes_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnWrites *t = v->ctx;
    if (t->at) return false;
    Writes writes = writes_of(t->c, t->c->summaries, n);
    const Iron_Node *place;
    while (!t->at && (place = next_write(&writes))) {
        const Iron_CaptureEntry *cap = turn_capture(t, (const Iron_Node *)place_root(place));
        if (!cap || turn_own_element(t, place)) continue;
        /* A `var` written by a statement of the body is E0208. What is
         * left is what a task or a closure of the turn writes. */
        if (!object_of_type(cap->type) && (!cap->is_mutable || !t->closures)) continue;
        t->at = n;
        t->cap = cap;
    }
    /* A method that may change the value it is called on, called on a part
     * of the object an outer handle shares (`cell.inner.bump()`,
     * `Inner.bump(cell.inner)`): writes_of leaves a receiver reached
     * through a handle to the caller, since it is not the binding's own
     * storage, and the receiver is no handle for call_accesses. Every turn
     * reaches the same part (#2216). */
    if (!t->at && n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_Node *recv = changed_receiver(t->c, n, writes.call.decl);
        const Iron_CaptureEntry *cap =
            recv && written_handle(recv) ? turn_capture(t, (const Iron_Node *)place_root(recv)) : NULL;
        if (cap && object_of_type(cap->type) && !turn_own_element(t, recv)) {
            t->at = n;
            t->cap = cap;
        }
    }
    /* What a call may write: the object its `shared` receiver or argument
     * shares. A handle the turn sends is written by whoever takes it. */
    CallAccess *acc = NULL;
    call_accesses(t->c, n, &acc);
    callee_sent_accesses(t->c, n, &acc);
    for (ptrdiff_t i = 0; !t->at && i < arrlen(acc); i++) {
        const Iron_CaptureEntry *cap = acc[i].x && !acc[i].reads ? turn_capture(t, acc[i].x) : NULL;
        if (!cap || !object_of_type(cap->type)) continue;
        t->at = n;
        t->cap = cap;
    }
    arrfree(acc);
    const Iron_CaptureEntry *sent = t->at ? NULL : turn_capture(t, sent_value(t->c, n));
    if (sent && object_of_type(sent->type)) {
        t->at = n;
        t->cap = sent;
    }
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) t->closures++;
    return !t->at;
}

static void turn_writes_post(Iron_Visitor *v, Iron_Node *n) {
    TurnWrites *t = v->ctx;
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) t->closures--;
}

/* ── Can a turn hold an object it did not make? (#2216) ──────────────────── */

/* May a value of type `t` hold, at any depth, a handle to an object of the
 * declaration `type`? Yes for whatever shows nothing of what it holds: a
 * function or interface value, a pointer, a view, a type parameter. What
 * a lock holds and what a channel carries count. */
static bool type_may_hold(const Iron_Type *t, const void *type, const Iron_Type *table,
                          const void ***seen, int depth) {
    if (!t || depth > 64) return true;
    if (type_inert(t)) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC: {
            const Iron_Type *in = t->kind == IRON_TYPE_RC ? t->rc.inner : t->weak_rc.inner;
            if (!in) return true;
            if (in->kind == IRON_TYPE_OBJECT && in->object.decl && objects_meet(in->object.decl, type) &&
                !tables_differ(is_named_object(in, "Map") || is_named_object(in, "Set") ? in : NULL, table))
                return true;
            return type_may_hold(in, type, table, seen, depth + 1);
        }
        case IRON_TYPE_NULLABLE: return type_may_hold(t->nullable.inner, type, table, seen, depth + 1);
        case IRON_TYPE_ARRAY:    return type_may_hold(t->array.elem, type, table, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (type_may_hold(t->tuple.elem_types[i], type, table, seen, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return true;
            if (enum_met(t, seen)) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (type_may_hold(t->enu.variant_payload_types[v][k], type, table, seen, depth + 1))
                        return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return true;
            if (t->object.elem && type_may_hold(t->object.elem, type, table, seen, depth + 1)) return true;
            if (t->object.elem2 && type_may_hold(t->object.elem2, type, table, seen, depth + 1)) return true;
            /* A lock, a channel, an atomic: what it holds or carries, not
             * how the library keeps it. */
            if (iron_sync_type(t)) return false;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return false;
            arrput(*seen, (const void *)od);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && type_may_hold(f->resolved_type, type, table, seen, depth + 1)) return true;
            }
            return false;
        }
        default:
            return true;
    }
}

static bool value_may_hold(const Iron_Type *t, const void *type, const Iron_Type *table) {
    const void **seen = NULL;
    bool yes = type_may_hold(t, type, table, &seen, 0);
    arrfree(seen);
    return yes;
}

typedef struct {
    Ctx *c;
    const void *type;
    const Iron_Type *table;       /* of this one only, when it is a map or a set */
    bool found;
} TurnOutside;

/* Some global of the program that synchronizes its users (a `Mutex`, a
 * `Channel`, an atomic) may hold an object of the declaration: a summary
 * says only that such a global is touched, not which. */
static bool guarded_global_may_hold(Ctx *c, const void *type, const Iron_Type *table) {
    int total = c->program ? c->program->decl_count + c->program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = c->program->decls[i];
        if (!d) continue;
        if (d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global) {
            const char *name = ((const Iron_VarDecl *)d)->name;
            if (global_is_guarded(d, name) && value_may_hold(global_type(d, name), type, table)) return true;
        } else if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global) {
            const Iron_ValDecl *v = (const Iron_ValDecl *)d;
            for (int k = 0; k < (v->binding_count ? v->binding_count : 1); k++) {
                const char *name = v->binding_count ? v->binding_names[k] : v->name;
                if (global_is_guarded(d, name) && value_may_hold(global_type(d, name), type, table))
                    return true;
            }
        }
    }
    return false;
}

/* A function the turn calls or names may hand it an object of the
 * declaration that the turn did not make when it can read one from
 * somewhere: a global that may hold one (one it reads or writes by name,
 * a guarded one, or one its summary does not name), or code the summary
 * does not show. */
static bool callee_may_bring(Ctx *c, const Iron_Node *d, const void *type,
                             const Iron_Type *table) {
    /* Code that is not Iron: the standard library's runtime keeps no
     * object of the program beyond what its summary says, and nothing is
     * known of any other. */
    if (iron_borrow_decl_is_foreign(d) && !iron_stdlib_origin_is_stub_file(d->span.filename))
        return true;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, d);
    /* A function value the callee runs that is not in view there is one
     * it was given or read from a global: the first is the turn's to
     * answer for (it made the value, or holds it from outside, and then
     * its type says so), the second is in the lists below. What the
     * function does when it runs is in the summary of the function that
     * wrote the lambda or named the function (#1756). */
    if (!s || s->incomplete || s->reads_globals || s->writes_globals) return true;
    for (int pass = 0; pass < 3; pass++) {
        const Iron_BorrowGlobal *set = summary_globals(s, pass);
        int count = summary_global_count(s, pass);
        for (int i = 0; i < count; i++)
            if (!set[i].decl || value_may_hold(global_type(set[i].decl, set[i].name), type, table))
                return true;
    }
    return s->touches_guarded && guarded_global_may_hold(c, type, table);
}

static bool turn_outside_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnOutside *o = v->ctx;
    if (o->found) return false;
    switch ((int)n->kind) {
        case IRON_NODE_IDENT: {
            const Iron_Ident *id = (const Iron_Ident *)n;
            const Iron_Node *g = global_of(id);
            if (g) {
                o->found = value_may_hold(global_type(g, id->name), o->type, o->table);
            } else if (id->resolved_sym && id->resolved_sym->sym_kind == IRON_SYM_FUNCTION &&
                       id->resolved_sym->decl_node) {
                o->found = callee_may_bring(o->c, id->resolved_sym->decl_node, o->type, o->table);
            }
            break;
        }
        case IRON_NODE_CALL:
        case IRON_NODE_METHOD_CALL:
        case IRON_NODE_CONSTRUCT: {
            const Iron_Node *d = iron_borrow_call_target(o->c->summaries, n);
            if (d) {
                o->found = callee_may_bring(o->c, d, o->type, o->table);
            } else if (n->kind == IRON_NODE_METHOD_CALL) {
                /* No one method: the one that runs is not in view. */
                const Iron_Node *recv = ((const Iron_MethodCallExpr *)n)->object;
                const Iron_Type *rt = recv ? ((const Iron_ExprNode *)recv)->resolved_type : NULL;
                if (rt && rt->kind == IRON_TYPE_NULLABLE) rt = rt->nullable.inner;
                o->found = !rt || rt->kind == IRON_TYPE_INTERFACE ||
                           rt->kind == IRON_TYPE_GENERIC_PARAM;
            }
            break;
        }
        default:
            break;
    }
    return !o->found;
}

static bool block_may_bring(const Iron_Node *block, void *ctx) {
    const TurnOutside *o = ctx;
    return callee_may_bring(o->c, block, o->type, o->table);
}

/* Every object of the declaration `type` that a turn of `loop` can reach
 * is one the turn made, when nothing gives it another: no binding from
 * outside the loop that may hold one (what the loop captures, and the
 * list it goes over), no global that may, no function that can read a
 * global or that the summaries do not show, and no `drop` or `copy`
 * block in the program that can (a block runs with no call to show it).
 * Two turns then never hold one object of the type. */
static bool turn_reaches_outside(Ctx *c, const Iron_ForStmt *f, const void *type,
                                 const Iron_Type *table) {
    TurnOutside o = { c, type, table, false };
    if (c->blocks && iron_borrow_operand_some_block(block_may_bring, &o)) return true;
    for (int i = 0; i < f->pfor_capture_count; i++)
        if (value_may_hold(f->pfor_captures[i].type, type, table)) return true;
    if (!turn_counts(f) &&
        (!f->iterable || value_may_hold(((const Iron_ExprNode *)f->iterable)->resolved_type, type, table)))
        return true;
    Iron_Visitor v = { &o, turn_outside_visit, NULL };
    iron_ast_walk(f->body, &v);
    return o.found;
}

/* What check_turns finds is an error on every build (#2216): a parallel
 * `for` is the one place where two threads are certain, and conventional
 * code carries no marker. A task around the loop may have reported the
 * same node by a rule that is an error in the checked modes only: that
 * report is then the one of every build, and no second one is made. */
static bool turn_report(Ctx *c, const Iron_Node *at) {
    if (report_once(c, at)) return true;
    return !iron_borrow_violation_promote(c->fn, IRON_ERR_BORROW_NOT_SENDABLE, at->span);
}

/* False when the turns are not compared: E0208 is reported in the loop,
 * or the turns run one at a time. */
static bool check_turns(Ctx *c, Iron_Node *loop) {
    const Iron_ForStmt *f = (const Iron_ForStmt *)loop;
    if (!f->body || turn_write_reported(c, loop)) return false;
    /* One turn at a time, by a lock every turn takes first: no two turns
     * to compare. */
    if (iron_parallel_for_one_turn_at_a_time(loop)) return false;
    char msg[640], related[240], help[320];
    TurnWrites tw = { .c = c, .loop = f };
    Iron_Visitor wv = { &tw, turn_writes_visit, turn_writes_post };
    iron_ast_walk(f->body, &wv);
    if (tw.at) {
        const Iron_CaptureEntry *cap = tw.cap;
        const void *type = object_of_type(cap->type);
        if (!turn_report(c, tw.at)) return true;
        Iron_Span none;
        memset(&none, 0, sizeof(none));
        if (type) {
            snprintf(msg, sizeof(msg),
                     "every turn of the parallel `for` holds `%s`, and a turn may write the "
                     "`shared %s` it shares while another turn uses it",
                     cap->name ? cap->name : "?", type_name_of(type));
            snprintf(help, sizeof(help),
                     "share the object as `Mutex[%s]`, or give each turn an object of its own",
                     type_name_of(type));
        } else {
            snprintf(msg, sizeof(msg),
                     "a turn of the parallel `for` writes the `var` `%s` while another turn may "
                     "use it",
                     cap->name ? cap->name : "?");
            snprintf(help, sizeof(help),
                     "give each turn a value of its own, or share it as a `Mutex` or an atomic");
        }
        iron_borrow_violation_always(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE,
                                     tw.at->span, msg, "written here, by any turn",
                                      cap->sym->decl_node ? cap->sym->span : none,
                                      cap->sym->decl_node ? "declared here, outside the loop" : NULL,
                                      help);
        return true;
    }
    Iron_Arena scratch = iron_arena_create(4096);
    Holders h = { 0 };
    HolderScan hs = { c, loop, &h, iron_flow_bindings(loop, &scratch), NULL, true };
    Iron_Visitor v = { &hs, holder_scan_visit, holder_scan_post };
    iron_ast_walk(f->body, &v);
    arrfree(hs.parents);
    /* The first pair in conflict whose object a turn may hold without
     * having made it: an error on every build. When there is none, the
     * first pair: every such object is then the turn's own, the scan
     * could not tell the turn's objects from each other, no two turns
     * share one, and the report is the checked modes' as before. One
     * report per loop, and a pair of the second kind must not stand in
     * front of one of the first. Nor may a pair of which both are made
     * under a lock inside what the turns are given. */
    const HolderUse *hit = NULL, *other = NULL, *own_hit = NULL, *own_other = NULL;
    const void **own_types = NULL;      /* types with no outside source */
    bool every_build = false;
    for (ptrdiff_t i = 0; !hit && i < arrlen(h.uses); i++) {
        for (ptrdiff_t j = i; !hit && j < arrlen(h.uses); j++) {
            const HolderUse *a = &h.uses[i], *b = &h.uses[j];
            if (a->type != b->type || !(a->write || b->write) || tables_differ(a->table, b->table))
                continue;
            if (!(a->how || b->how)) {
                /* Two bindings from outside the loop. A write through one
                 * that is not the turn's own element was reported above;
                 * what is left is `b.xs[i] = c.xs[0]` (#2215): the own
                 * element of a list in the object, and another element of
                 * it when `c` is the same object. Not when one of the two
                 * holds a new object that nothing else holds. */
                if (!a->sym || !b->sym || a->sym == b->sym) continue;
                if (binding_sole(c, a->sym) || binding_sole(c, b->sym)) continue;
            }
            if (a->lock && b->lock && same_place(a->lock, b->lock) && lock_of_every_turn(&hs, a->lock))
                continue;
            if (roles_apart(a->role, b->role)) continue;
            /* The write, through the path with no identity when it has one. */
            const HolderUse *w = a->write && (a->how || !b->write) ? a : b->write ? b : a;
            bool own = false;
            for (ptrdiff_t k = 0; !own && k < arrlen(own_types); k++) own = own_types[k] == w->type;
            /* Two locks, or one with no name: a lock could order the turns,
             * which only a checked function is asked to show (#3700). */
            bool locks = (a->shut && b->shut) || a->role == ROLE_BESIDE || b->role == ROLE_BESIDE;
            if (!own && !locks && turn_reaches_outside(c, f, w->type, w->table)) {
                hit = w;
                other = hit == a ? b : a;
                every_build = true;
            } else {
                if (!own && !locks) arrput(own_types, w->type);
                if (!own_hit && !both_alone(c, a, b)) {
                    own_hit = w;
                    own_other = w == a ? b : a;
                }
            }
        }
    }
    arrfree(own_types);
    if (!hit) {
        hit = own_hit;
        other = own_other;
    }
    if (hit && (every_build ? turn_report(c, hit->at) : report_once(c, hit->at))) {
        const char *name = type_name_of(hit->type);
        const char *how = hit->how ? hit->how : "a binding of the loop's";
        if (!hit->how && !other->how && hit->sym && other->sym)
            snprintf(msg, sizeof(msg),
                     "a turn of the parallel `for` writes its own element in the `shared %s` that "
                     "`%s` holds, and `%s` may hold the same object: another turn may be writing "
                     "the element this one reaches through it",
                     name, hit->sym->name ? hit->sym->name : "?",
                     other->sym->name ? other->sym->name : "?");
        else
            snprintf(msg, sizeof(msg),
                     "a turn of the parallel `for` writes a `shared %s` it reaches through %s, and "
                     "the checker cannot tell it from the `%s` another turn uses at the same time",
                     name, how, name);
        snprintf(related, sizeof(related), "%s by another turn here%s%s",
                 other->write ? "written" : "read", other->how ? ", through " : "",
                 other->how ? other->how : "");
        snprintf(help, sizeof(help),
                 "share the object as `Mutex[%s]`, or make the object in the turn that writes it",
                 name);
        Iron_Span none;
        memset(&none, 0, sizeof(none));
        (every_build ? iron_borrow_violation_always : iron_borrow_violation_labeled)(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, hit->at->span, msg,
            "written here, by any turn", other != hit ? other->at->span : none,
            other != hit ? related : NULL, help);
    }
    arrfree(h.uses);
    iron_arena_free(&scratch);
    return true;
}

/* A task that assigns a view variable of the function around it, or gives it
 * to a `var` parameter, is E0369 on every build (view_check.c, which runs
 * first), at the variable: the capture gets no second error there (#3014). */
static bool already_e0369(const Ctx *c, const Iron_CaptureEntry *cap) {
    if (!c->diags || !cap->type || cap->type->kind != IRON_TYPE_VIEW) return false;
    for (int i = 0; i < c->diags->count; i++) {
        const Iron_Diagnostic *d = &c->diags->items[i];
        if (d->code == IRON_ERR_VIEW_ESCAPE && d->span.line == cap->span.line &&
            d->span.col == cap->span.col &&
            (d->span.filename == cap->span.filename ||
             (d->span.filename && cap->span.filename &&
              strcmp(d->span.filename, cap->span.filename) == 0)))
            return true;
    }
    return false;
}

static void check_captures(Ctx *c, Iron_Node *task, const Iron_CaptureEntry *caps, int count) {
    char who[160], why[320], msg[640];
    bool waited = task->kind != IRON_NODE_SPAWN ||
                  !window(c, NULL, task, NULL, false, false).outstanding;
    for (int i = 0; i < count; i++) {
        const Iron_CaptureEntry *cap = &caps[i];
        if (already_e0369(c, cap)) continue;
        Iron_ThreadPart part;
        /* A pointer is let through for a spawn that is surely awaited. Not
         * for a parallel `for`: its turns run beside each other, a turn may
         * write its own element of a list, and the pointer is a second name
         * of the list or of one element that another turn writes (#2329). */
        bool bad = iron_thread_unsafe_type(cap->type, waited && task->kind == IRON_NODE_SPAWN, false, &part);
        /* A function value itself: the closure it was made from says more
         * than its type does, when it is in view. */
        bool own_func = bad && hidden_func_itself(cap->type, &part);
        if (own_func) bad = false;
        Iron_Ident value = { .kind = IRON_NODE_IDENT, .resolved_type = cap->type, .resolved_sym = cap->sym };
        /* A function the caller gave: each call is checked with the
         * closure it passes (`task(parameter)`, 6.9.8). */
        if (own_func && cap->sym && cap->sym->decl_node && cap->sym->decl_node->kind == IRON_NODE_PARAM)
            continue;
        /* A joined task may borrow its caller's storage until await. The
         * structural check above has already validated that capture. A
         * closure also brings its own environment across the boundary. */
        bool check_value = !waited || (cap->type && cap->type->kind == IRON_TYPE_FUNC);
        bool bad_capture = !bad && check_value &&
                           iron_thread_unsafe_value((const Iron_Node *)&value, false, c->arena, why, sizeof(why));
        if (bad || bad_capture) {
            const Iron_Node *other = NULL;
            bool handle = part.kind == IRON_THREAD_PART_RC || part.kind == IRON_THREAD_PART_WEAK;
            if (handle) {
                other = shared_use(c, task, cap);
                if (!other) bad = false;
            }
            if (bad || bad_capture) {
                task_name(task, who, sizeof(who));
                part.writable_field = NULL; /* preserve the direct-task diagnostic */
                if (bad) iron_describe_thread_part(c->arena, &part, why, sizeof(why));
                snprintf(msg, sizeof(msg), "%s captures `%s`, which cannot cross threads: %s",
                         who, cap->name ? cap->name : "?", why);
                Iron_Span at = cap->span.line ? cap->span : task->span;
                if (other)
                    iron_borrow_violation_labeled(
                        c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, at, msg,
                        "used by the task here", other->span,
                        other == task
                            ? "started again here while the task of an earlier turn may still run"
                            : use_label(c, other, cap->sym, "used here while the task may run",
                                        "while the task may run"),
                        part_hint(&part));
                else
                    iron_borrow_violation_labeled(
                        c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, at, msg,
                        "used by the task here", cap->sym ? cap->sym->span : task->span,
                        cap->sym ? "declared here" : NULL, part_hint(&part));
                continue;
            }
        }
        /* A parallel `for` waits for its body, and writing an outer binding
         * from it is E0208 on every build, or found by check_turns. */
        if (cap->is_mutable && task->kind == IRON_NODE_SPAWN)
            check_captured_var(c, (Iron_SpawnStmt *)task, cap);
    }
}

/* ── Calls ───────────────────────────────────────────────────────────────── */

typedef struct {
    const Iron_Symbol *sym;
    bool               shared;
    int                task_depth;
    const Iron_Node   *receiver;   /* the use being looked at is a receiver */
} ChannelScan;

static bool is_thread_scope(const Iron_Node *node) {
    return node->kind == IRON_NODE_SPAWN ||
           (node->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)node)->is_parallel) ||
           node->kind == IRON_NODE_LAMBDA;
}

static bool channel_scan_visit(Iron_Visitor *v, Iron_Node *node) {
    ChannelScan *s = (ChannelScan *)v->ctx;
    if (s->shared) return false;
    if (is_thread_scope(node)) s->task_depth++;
    if (node->kind == IRON_NODE_METHOD_CALL) {
        /* `ch.weak()` makes another handle to the channel: that is a copy
         * of it, not a use (#1405). */
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)node;
        s->receiver = mc->method && strcmp(mc->method, "weak") == 0 ? NULL : mc->object;
    }
    if (node->kind == IRON_NODE_IDENT && ((const Iron_Ident *)node)->resolved_sym == s->sym &&
        (s->task_depth > 0 || node != s->receiver))
        s->shared = true;
    return true;
}

static void channel_scan_post(Iron_Visitor *v, Iron_Node *node) {
    ChannelScan *s = (ChannelScan *)v->ctx;
    if (is_thread_scope(node)) s->task_depth--;
}

/* The walk that fills decl_home keeps its own stack of thread scopes: it
 * may run in the middle of threads_visit, which owns c->scopes. */
typedef struct {
    Ctx        *c;
    Iron_Node **scopes;   /* stb_ds */
} HomeWalk;

static bool home_visit(Iron_Visitor *v, Iron_Node *node) {
    HomeWalk *h = (HomeWalk *)v->ctx;
    if (is_thread_scope(node)) arrput(h->scopes, node);
    if (arrlen(h->scopes) && (node->kind == IRON_NODE_VAL_DECL || node->kind == IRON_NODE_VAR_DECL))
        hmput(h->c->decl_home, (const Iron_Node *)node, h->scopes[arrlen(h->scopes) - 1]);
    return true;
}

static void home_post(Iron_Visitor *v, Iron_Node *node) {
    HomeWalk *h = (HomeWalk *)v->ctx;
    if (is_thread_scope(node)) (void)arrpop(h->scopes);
}

/* Where each local of the function is declared, once per context. */
static void build_homes(Ctx *c) {
    if (c->homes_built || !c->fn || !c->fn->decl) return;
    c->homes_built = true;
    HomeWalk h = { c, NULL };
    Iron_Visitor v = { &h, home_visit, home_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(h.scopes);
}

/* The body the local is declared in: a channel declared in a task is local to
 * that task, and the tasks and closures that count are the ones inside it.
 * Every context that asks has the table, so the loan rule and the thread rule
 * give one answer (#1639). */
static Iron_Node *home_scope(Ctx *c, const Iron_Node *decl) {
    build_homes(c);
    ptrdiff_t at = hmgeti(c->decl_home, decl);
    if (at < 0) return (Iron_Node *)c->fn->decl;
    Iron_Node *home = c->decl_home[at].value;
    return home->kind == IRON_NODE_SPAWN ? ((Iron_SpawnStmt *)home)->body
         : home->kind == IRON_NODE_LAMBDA ? ((Iron_LambdaExpr *)home)->body
                                          : ((Iron_ForStmt *)home)->body;
}

/* A channel that never leaves the thread: a local every use of which is
 * the receiver of a method call, none of them in a task or a closure. What
 * is sent on it is received by the same thread. */
static bool channel_stays_local(Ctx *c, const Iron_Node *receiver) {
    if (!receiver || receiver->kind != IRON_NODE_IDENT) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)receiver)->resolved_sym;
    if (!sym || sym->sym_kind != IRON_SYM_VARIABLE || !sym->decl_node) return false;
    if (global_of((const Iron_Ident *)receiver)) return false;
    if (!c->fn || !c->fn->decl) return false;
    /* A handle names a channel made here, with it, and not one a copy of
     * the handle came from (#1405). */
    const Iron_Type *rt = ((const Iron_ExprNode *)receiver)->resolved_type;
    if (rt && rt->kind != IRON_TYPE_OBJECT) {
        const Iron_Node *d = sym->decl_node;
        const Iron_Node *init = d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count
                                    ? ((const Iron_ValDecl *)d)->init : NULL;
        const Iron_Node *made = init && init->kind == IRON_NODE_RC ? ((const Iron_RcExpr *)init)->inner : NULL;
        if (!made || (made->kind != IRON_NODE_CONSTRUCT && made->kind != IRON_NODE_CALL)) return false;
    }
    ChannelScan s = { sym, false, 0, NULL };
    Iron_Node *scope = home_scope(c, sym->decl_node);
    if (!scope) return false;
    Iron_Visitor v = { &s, channel_scan_visit, channel_scan_post };
    iron_ast_walk(scope, &v);
    return !s.shared;
}

/* ── A channel that callees use (#3962, #3969) ──────────────────────────────
 *
 *     func snd(ch: shared Channel[shared Cell], c: shared Cell) { ch.send(c) }
 *
 * A call that sends what it is given is a send where it is written: `sends` of
 * the callee's summary says which argument goes on which channel. The sender
 * may not go on using it (check_send_call), unless the channel stays in the
 * function and in callees that do no more with it than send, receive and give
 * back what they received (channel_stays_here). What is sent on such a channel
 * comes out again in the same thread, and is followed there one way at a time
 * (store_hops). */
static void given_sends(const Ctx *c, const Iron_Node *n, CallSend **out);

/* The function that `f` calls through a `val`, of the function or a global. */
static const Iron_Node *named_function(const Ctx *c, const Iron_Node *callee) {
    const Iron_Node *f = iron_borrow_function_value(callee);
    return f ? f : iron_borrow_global_callee(c->summaries, callee);
}

static void call_sends(const Ctx *c, const Iron_Node *n, CallSend **out) {
    const Iron_Node *block = iron_borrow_run_block(n);
    if (block) {
        /* A `drop` block: what it sends, and the channel, are in the value. */
        const Iron_BorrowSummary *b = iron_borrow_summary_of(c->summaries, block);
        int self = b ? iron_borrow_summary_self_slot(b) : -1;
        const Iron_Node *value = ((const Iron_MethodCallExpr *)n)->object;
        uint64_t sends = self < 0 ? 0 : iron_borrow_summary_param(b, self)->sends;
        if (sends & IRON_BORROW_SENDS_GLOBAL) arrput(*out, ((CallSend){ value, NULL, block, false, self }));
        if (sends & iron_borrow_hands_bit(self)) arrput(*out, ((CallSend){ value, value, block, false, self }));
        return;
    }
    given_sends(c, n, out);
    const Iron_Node *d = call_node(n) ? iron_borrow_call_target(c->summaries, n) : NULL;
    /* (`val f = snd`, and `f(ch, x)`.) */
    const Iron_CallExpr *by_name = !d && n->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)n : NULL;
    if (by_name) d = named_function(c, by_name->callee);
    if (by_name && (!d || d->kind != IRON_NODE_FUNC_DECL)) return;
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    for (int i = 0; s && i < s->param_count; i++) {
        const Iron_BorrowParamSummary *p = &s->params[i];
        const Iron_Node *value = !p->sends ? NULL : !by_name ? arg_of_slot(c, n, i) : i < by_name->arg_count ? by_name->args[i] : NULL;
        if (!value) continue;
        bool returned = (p->hands & (IRON_BORROW_HANDS_RESULT | IRON_BORROW_HANDS_IN_RESULT | IRON_BORROW_HANDS_OUT_OF)) != 0;
        if (p->sends & IRON_BORROW_SENDS_GLOBAL) arrput(*out, ((CallSend){ value, NULL, d, returned, i }));
        for (int j = 0; j < s->param_count; j++) {
            if (!(p->sends & iron_borrow_hands_bit(j))) continue;
            const Iron_Node *channel = !by_name ? arg_of_slot(c, n, j) : j < by_name->arg_count ? by_name->args[j] : NULL;
            /* (The slots from 60 on have one bit together.) */
            if (channel && iron_borrow_type_has_channel(node_type(channel)))
                arrput(*out, ((CallSend){ value, channel, d, returned, i }));
        }
    }
}

/* The objects that a call or a block hands to the thread that takes them, which
 * may write them: what sent_access is of a send in place. */
static void callee_sent_accesses(Ctx *c, const Iron_Node *n, CallAccess **out) {
    CallSend *sends = NULL;
    call_sends(c, n, &sends);
    for (ptrdiff_t i = 0; i < arrlen(sends); i++) {
        const Iron_Node *x = sends[i].value;
        bool again = false;
        for (ptrdiff_t j = 0; !again && j < i; j++) again = sends[j].value == x;
        if (again || !hands_over(c, &sends[i])) continue;
        ptrdiff_t from = arrlen(*out);
        value_accesses(c, x, out);
        if (!sends_a_part(c, x, sends[i].channel)) continue;
        for (ptrdiff_t k = arrlen(*out) - 1; k >= from; k--)
            if ((*out)[k].type && !items_lead(c, sends[i].channel, NULL, (*out)[k].type)) arrdel(*out, k);
    }
    arrfree(sends);
}

/* `run(put, ch, x)`: a function given by its name sends what the callee gives
 * it. Which argument goes to which of its parameters is not said. */
static void given_sends(const Ctx *c, const Iron_Node *n, CallSend **out) {
    if (!call_node(n)) return;
    CallArgs ca = call_args(c->summaries, n);
    if (!ca.decl) {
        /* (`xs.map(put)`: a built-in method gives it what it is called on.) */
        StartArgs a = start_args(n);
        ca.args = (Iron_Node **)a.args;
        ca.count = a.count;
    }
    /* (A declaration whose body is not Iron says nothing of what it gives.) */
    const Iron_BorrowSummary *s = ca.decl && !iron_borrow_decl_is_foreign(ca.decl) ? iron_borrow_summary_of(c->summaries, ca.decl) : NULL;
    const Iron_Node *recv = iron_call_receiver(n, ca.decl);
    if (!ca.decl && !recv && n->kind == IRON_NODE_METHOD_CALL) recv = ((const Iron_MethodCallExpr *)n)->object;
    for (int f = 0; f < ca.count; f++) {
        Iron_BorrowGivenSends g = iron_borrow_given_sends(c->summaries, ca.args[f]);
        if (!g.callee) continue;
        uint64_t to = s ? iron_borrow_hands_bit(iron_borrow_summary_slot(s, ca.decl, ca.first + f)) : 0;
        for (int i = recv ? -1 : 0; i < ca.count; i++) {
            const Iron_Node *x = i < 0 ? recv : ca.args[i];
            const Iron_BorrowParamSummary *p = !s ? NULL : iron_borrow_summary_param(
                s, i < 0 ? iron_borrow_summary_self_slot(s) : iron_borrow_summary_slot(s, ca.decl, ca.first + i));
            if (i == f || !x || type_inert(node_type(x)) || (p && !(p->hands & to))) continue;
            if (g.globally) arrput(*out, ((CallSend){ x, NULL, g.callee, false, -2 }));
            for (int j = recv ? -1 : 0; g.on_a_channel && j < ca.count; j++) {
                const Iron_Node *at = j < 0 ? recv : ca.args[j];
                const Iron_BorrowParamSummary *q = !s ? NULL : iron_borrow_summary_param(
                    s, j < 0 ? iron_borrow_summary_self_slot(s) : iron_borrow_summary_slot(s, ca.decl, ca.first + j));
                if (j == f || !at || (q && !((q->hands | q->hands_channel) & to)) ||
                    !iron_borrow_type_has_channel(node_type(at)))
                    continue;
                arrput(*out, ((CallSend){ x, at, g.callee, false, -2 }));
            }
        }
    }
}

/* What the call or the block `n` finds in a global and sends: `cur = o`, then
 * `put(ch)`, where `put` sends `cur`. */
static void global_sends_of(const Ctx *c, const Iron_Node *n, CallSend **out) {
    const Iron_Node *block = iron_borrow_run_block(n);
    const Iron_Node *d = block ? block : call_node(n) ? iron_borrow_call_target(c->summaries, n) : NULL;
    const Iron_CallExpr *by_name = !d && n->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)n : NULL;
    if (by_name) d = named_function(c, by_name->callee);
    const Iron_BorrowSummary *s = d && (!by_name || d->kind == IRON_NODE_FUNC_DECL) ? iron_borrow_summary_of(c->summaries, d) : NULL;
    if (!block && call_node(n)) {
        /* `run(put, ch)`: on whichever channel it is given. */
        StartArgs a = start_args(n);
        for (int f = 0; f < a.count; f++) {
            Iron_BorrowGivenSends g = iron_borrow_given_sends(c->summaries, a.args[f]);
            if (g.global_globally) arrput(*out, ((CallSend){ NULL, NULL, g.callee, false, -2 }));
            for (int i = a.recv ? -1 : 0; g.global_on_a_channel && i < a.count; i++) {
                const Iron_Node *x = i < 0 ? a.recv : a.args[i];
                if (i != f && x && iron_borrow_type_has_channel(node_type(x))) arrput(*out, ((CallSend){ NULL, x, g.callee, false, -2 }));
            }
        }
    }
    if (!s || !s->global_sends) return;
    if (s->global_sends & IRON_BORROW_SENDS_GLOBAL) arrput(*out, ((CallSend){ NULL, NULL, d, false, -2 }));
    for (int j = 0; j < s->param_count; j++) {
        if (!(s->global_sends & iron_borrow_hands_bit(j))) continue;
        const Iron_Node *channel = block ? ((const Iron_MethodCallExpr *)n)->object
                                 : !by_name ? arg_of_slot(c, n, j) : j < by_name->arg_count ? by_name->args[j] : NULL;
        if (channel) arrput(*out, ((CallSend){ NULL, channel, d, false, -2 }));
    }
}

/* A value of the type holds no lock, no channel and no function: what is in it
 * is reached by its names alone. */
static bool holds_open(const Iron_Type *t) {
    LockSites s;
    memset(&s, 0, sizeof(s));
    bool open = t && !type_hides(t, 0) && !lock_sites(t, &s, false, 0);
    sites_free(&s);
    return open;
}

/* Does the function put nothing but plain values in globals? */
static bool globals_stay_plain(const Iron_BorrowSummary *s) {
    if (s->writes_globals || s->touches_guarded || s->global_receives) return false;
    for (int side = 0; side < 2; side++) {
        const Iron_BorrowGlobal *g = side ? s->changed_globals : s->written_globals;
        for (int i = 0; i < (side ? s->changed_global_count : s->written_global_count); i++)
            if (!g[i].decl || !type_inert(iron_borrow_global_type(g[i].decl, g[i].name))) return false;
    }
    return true;
}

/* Does the call `n` do no more with the channel that its argument in `slot` is
 * or has than send on it, receive from it, and give back what it received? */
static bool callee_only_passes(const Ctx *c, const Iron_Node *n, const Iron_Node *d, int slot) {
    const Iron_BorrowSummary *s = d && !iron_borrow_decl_is_foreign(d) ? iron_borrow_summary_of(c->summaries, d) : NULL;
    const Iron_Node *body = !d ? NULL : d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->body
                          : d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body : NULL;
    if (!s || !body || s->incomplete || s->declared || s->runs_any || s->detaches || s->task_fact_count ||
        slot < 0 || slot >= s->param_count || slot >= IRON_BORROW_HANDS_SLOTS - 1 || !globals_stay_plain(s))
        return false;
    const Iron_BorrowParamSummary *p = &s->params[slot];
    uint64_t here = iron_borrow_hands_bit(slot);
    if (p->escapes || p->to_result || p->to_param || p->hands || p->hands_channel || p->kept || p->consumes || p->releases ||
        (p->receives & ~IRON_BORROW_HANDS_IN_RESULT) || (s->global_sends & here))
        return false;
    /* (Another channel may be put in its place.) */
    for (int i = 0; i < s->param_count; i++)
        if (i != slot && ((s->params[i].hands | s->params[i].hands_channel | s->params[i].receives) & here)) return false;
    /* (A use of an object of any type has no name to say it by.) */
    for (int i = 0; i < s->received_count; i++)
        if (s->received[i].slot == slot && !s->received[i].name[0]) return false;
    return !p->receives || holds_open(node_type(n));
}

/* May a value of type `t` lead to a value of type `to` (or, with `decl`, to that
 * object)? With `channel`, only what is sent on the channels in it counts, and
 * without it what is outside every channel. */
typedef enum { LEADS_ITEMS, LEADS_BESIDE, LEADS_ANY } LeadsBy;

typedef struct {
    const Iron_Type *to;
    const void      *decl;
    LeadsBy          by;
    const void     **seen, **seen_items;   /* stb_ds */
} Leads;

static bool type_leads(Leads *k, const Iron_Type *t, bool in_items, int depth) {
    if (!t) return false;
    if (depth > 32) return true;
    bool counts = k->by != LEADS_ITEMS || in_items;
    if (counts && k->to && iron_type_same_value(t, k->to)) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_INTERFACE: {
            /* (Of what is outside every channel, each type that has it says it.) */
            const char *name = k->by == LEADS_BESIDE && t->interface.decl ? t->interface.decl->name : NULL;
            bool known = false;
            for (ptrdiff_t i = 0; name && i < arrlen(g_impls); i++) {
                const Iron_ObjectDecl *od = strcmp(g_impls[i].iface, name) == 0 ? g_impls[i].decl : NULL;
                if (!od) continue;
                known = true;
                if ((const void *)od == k->decl) return true;
                bool met = false;
                for (ptrdiff_t j = 0; !met && j < arrlen(k->seen); j++) met = k->seen[j] == (const void *)od;
                if (met) continue;
                arrput(k->seen, (const void *)od);
                for (int j = 0; j < od->field_count; j++) {
                    const Iron_Field *f = (const Iron_Field *)od->fields[j];
                    if (!f || type_leads(k, f->resolved_type, in_items, depth + 1)) return true;
                }
            }
            return !known;
        }
        case IRON_TYPE_FUNC: case IRON_TYPE_GENERIC_PARAM: return true;
        case IRON_TYPE_NULLABLE: return type_leads(k, t->nullable.inner, in_items, depth + 1);
        case IRON_TYPE_RC:       return type_leads(k, t->rc.inner, in_items, depth + 1);
        case IRON_TYPE_WEAK_RC:  return type_leads(k, t->weak_rc.inner, in_items, depth + 1);
        case IRON_TYPE_PTR:      return type_leads(k, t->ptr.pointee, in_items, depth + 1);
        case IRON_TYPE_VIEW:     return type_leads(k, t->view.elem, in_items, depth + 1);
        case IRON_TYPE_ARRAY:    return type_leads(k, t->array.elem, in_items, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (type_leads(k, t->tuple.elem_types[i], in_items, depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types || enum_met(t, in_items ? &k->seen_items : &k->seen)) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                for (int i = 0; ev && t->enu.variant_payload_types[v] && i < ev->payload_count; i++)
                    if (type_leads(k, t->enu.variant_payload_types[v][i], in_items, depth + 1)) return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (counts && k->decl && od == k->decl) return true;
            if (is_named_object(t, "Channel"))
                return k->by != LEADS_BESIDE && type_leads(k, t->object.elem, true, depth + 1);
            if (type_leads(k, t->object.elem, in_items, depth + 1) || type_leads(k, t->object.elem2, in_items, depth + 1))
                return true;
            const void ***seen = in_items ? &k->seen_items : &k->seen;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return false;
            arrput(*seen, (const void *)od);
            for (int i = 0; od && i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && type_leads(k, f->resolved_type, in_items, depth + 1)) return true;
            }
            return false;
        }
        default: return false;
    }
}

static bool type_leads_to(const Iron_Type *t, const Iron_Type *to, const void *decl, LeadsBy by) {
    Leads k = { .to = to, .decl = decl, .by = by };
    bool leads = type_leads(&k, t, false, 0);
    arrfree(k.seen);
    arrfree(k.seen_items);
    return leads;
}

/* Do the items of a channel in a value of the type lead to a lock? */
static bool channel_of_locks(const Iron_Type *t) {
    Reached *open = NULL, *all = NULL;
    sent_types(t, &open, 0);
    items_reached(t, &all);
    bool locks = arrlen(all) > arrlen(open);
    for (ptrdiff_t i = 0; !locks && i < arrlen(all); i++) {
        bool had = false;
        for (ptrdiff_t j = 0; !had && j < arrlen(open); j++) had = reached_same(&open[j], &all[i]);
        locks = !had;
    }
    arrfree(open);
    arrfree(all);
    return locks;
}

/* The same of the items of `channel`; NULL: of a channel some global has. */
static bool items_lead(const Ctx *c, const Iron_Node *channel, const Iron_Type *to, const void *decl) {
    if (channel) return type_leads_to(node_type(channel), to, decl, LEADS_ITEMS);
    int total = c->program ? c->program->decl_count + c->program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *g = c->program->decls[i];
        const Iron_ValDecl *vd = g && g->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)g : NULL;
        if (vd ? !vd->is_global : !g || g->kind != IRON_NODE_VAR_DECL || !((const Iron_VarDecl *)g)->is_global) continue;
        for (int k = 0; k < (vd && vd->binding_count ? vd->binding_count : 1); k++) {
            const char *name = !vd ? ((const Iron_VarDecl *)g)->name : vd->binding_count ? vd->binding_names[k] : vd->name;
            if (name && type_leads_to(global_type(g, name), to, decl, LEADS_ITEMS)) return true;
        }
    }
    return false;
}

/* `sa(ch, xs)`, where `sa` sends `xs[0]`: does the call send only a part of
 * `arg`, which no item of the channel can be, or hold? */
static bool sends_a_part(const Ctx *c, const Iron_Node *arg, const Iron_Node *channel) {
    const Iron_Type *t = node_type(arg);
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    if (!t || t->kind == IRON_TYPE_INTERFACE || t->kind == IRON_TYPE_FUNC) return false;
    return !items_lead(c, channel, t, t->kind == IRON_TYPE_OBJECT ? (const void *)t->object.decl : NULL);
}

typedef struct { const Iron_Node *param, *of; } LambdaOf;

static bool lambda_given_visit(Iron_Visitor *v, Iron_Node *n) {
    LambdaOf *k = v->ctx;
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    for (int i = 0; mc && !k->of && i < mc->arg_count; i++) {
        const Iron_LambdaExpr *le = mc->args[i] && mc->args[i]->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)mc->args[i] : NULL;
        for (int p = 0; le && p < le->param_count; p++)
            if (le->params[p] == k->param) k->of = mc->object;
    }
    return !k->of;
}

/* Is the channel `n` one of the local `sym`: `ch`, `q.ch`, `l.get(0)`,
 * `h.ch()`, `same(q)`, a `val` that names one of these, the variable of a
 * loop over the local, or the parameter of a lambda it calls? */
static bool channel_is_of(Ctx *c, const Iron_Node *n, const Iron_Symbol *sym) {
    for (int steps = 0; n && steps < 32; steps++) {
        if (n->kind == IRON_NODE_IDENT) {
            const Iron_Symbol *s = ((const Iron_Ident *)n)->resolved_sym;
            const Iron_Node *d = s ? s->decl_node : NULL;
            if (s == sym) return true;
            if (!d || !c->fn || !c->fn->decl) return false;
            if (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) n = ((const Iron_ValDecl *)d)->init;
            else if (d->kind == IRON_NODE_FOR) n = ((const Iron_ForStmt *)d)->iterable;
            else if (d->kind == IRON_NODE_PARAM) {
                LambdaOf k = { d, NULL };
                Iron_Visitor v = { &k, lambda_given_visit, NULL };
                iron_ast_walk((Iron_Node *)c->fn->decl, &v);
                n = k.of;
            } else return false;
            continue;
        }
        const Iron_CallExpr *ce = n->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)n : NULL;
        n = ce ? (ce->arg_count == 1 ? ce->args[0] : NULL)
          : n->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)n)->object
          : n->kind == IRON_NODE_INDEX        ? ((const Iron_IndexExpr *)n)->object
          : n->kind == IRON_NODE_METHOD_CALL  ? ((const Iron_MethodCallExpr *)n)->object
          : n->kind == IRON_NODE_RC           ? ((const Iron_RcExpr *)n)->inner
                                              : NULL;
    }
    return false;
}

/* Does the function `d` do more with an object of a type that was sent than
 * send it? */
/* Which body the call runs, the value decides: the target is the signature of
 * an interface, or its default. */
static bool dispatched(const Ctx *c, const Iron_Node *n) {
    if (n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_Type *t = node_type(((const Iron_MethodCallExpr *)n)->object);
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC)) t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    const Iron_Node *d = iron_borrow_call_target(c->summaries, n);
    return !t || t->kind == IRON_TYPE_INTERFACE || t->kind == IRON_TYPE_GENERIC_PARAM || (d && d->kind == IRON_NODE_FUNC_DECL);
}

/* May the call put an object of a global in what it is given? */
static bool hands_a_global(const Ctx *c, const Iron_Node *n) {
    const Iron_Node *d = call_node(n) ? iron_borrow_call_target(c->summaries, n) : NULL;
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    return call_node(n) && (!s || s->handed_global_count > 0 || s->incomplete);
}

/* Does the function put only new objects in the fields of a value of the type,
 * under whatever name? */
typedef struct { Ctx *c; const void *decl; bool other; } OnlyNew;

static bool only_new_visit(Iron_Visitor *v, Iron_Node *n) {
    OnlyNew *k = v->ctx;
    const Iron_AssignStmt *a = n->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)n : NULL;
    const Iron_Node *at = a ? a->target : NULL;
    for (; at && (at->kind == IRON_NODE_FIELD_ACCESS || at->kind == IRON_NODE_INDEX);
         at = at->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)at)->object : ((const Iron_FieldAccess *)at)->object) {
        const Iron_Type *t = at->kind == IRON_NODE_FIELD_ACCESS ? node_type(((const Iron_FieldAccess *)at)->object) : NULL;
        while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC)) t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
        if (t && t->kind == IRON_TYPE_OBJECT && (const void *)t->object.decl == k->decl && !type_inert(node_type(a->target)) &&
            !fresh_in(k->c, a->value, 0, true))
            k->other = true;
    }
    return !k->other;
}

static bool only_new_put(Ctx *c, const Iron_Type *t) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC)) t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_OBJECT) return false;
    OnlyNew k = { c, t->object.decl, false };
    Iron_Visitor v = { &k, only_new_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    return !k.other;
}

/* ── A producer that replaces what it sends ────────────────────────────────
 *
 *     func flush() { self.q.send(self.batch)          func pump() { self.cur = shared Rec()
 *                    self.batch = shared Rec() }                    self.q.send(self.cur) }
 *
 * `after`: the statement after each send puts a new object in the field that
 * was sent, and no other field of the value leads to an object of that type:
 * what is reached from the value after the call is not what was sent. Without
 * `after`: the function puts a new one there before it does anything else with
 * the value, so what it uses is not what an earlier call sent. */
typedef struct {
    Ctx             *c;         /* of the callee */
    const Iron_Node *of;        /* the declaration of the value */
    const char      *field;
    int              good, all, names, places;
    bool             bad;
} Replaces;

static bool is_the_value(const Replaces *k, const Iron_Node *n) {
    const Iron_Symbol *sym = n && n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (!sym) return false;
    /* (`self` has no declaration of its own.) */
    return k->of->kind == IRON_NODE_METHOD_DECL ? sym->name && strcmp(sym->name, "self") == 0 : sym->decl_node == k->of;
}

static const char *field_of_value(const Replaces *k, const Iron_Node *e) {
    const Iron_FieldAccess *fa = e && e->kind == IRON_NODE_FIELD_ACCESS ? (const Iron_FieldAccess *)e : NULL;
    return fa && is_the_value(k, fa->object) ? fa->field : NULL;
}

static bool sends_of_value(Replaces *k, const Iron_Node *n, const char **field) {
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (!mc || !mc->method || !iron_channel_sends(mc->method) || mc->arg_count != 1 || !is_named_object(node_type(mc->object), "Channel"))
        return false;
    *field = field_of_value(k, mc->args[0]);
    return true;
}

static bool puts_new(Replaces *k, const Iron_Node *n, const char *field) {
    const Iron_AssignStmt *a = n && n->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)n : NULL;
    const char *to = a && a->op == IRON_TOK_ASSIGN ? field_of_value(k, a->target) : NULL;
    return to && field && strcmp(to, field) == 0 && fresh_in(k->c, a->value, 0, true);
}

static bool replaces_visit(Iron_Visitor *v, Iron_Node *n) {
    Replaces *k = v->ctx;
    if (is_closure_node(n)) k->bad = true;
    /* (Whatever else has the value may put another object there.) */
    if (n->kind == IRON_NODE_FIELD_ACCESS && is_the_value(k, ((const Iron_FieldAccess *)n)->object)) k->places++;
    if (is_the_value(k, n)) k->names++;
    const Iron_AssignStmt *a = n->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)n : NULL;
    const char *to = a ? field_of_value(k, a->target) : NULL;
    if (to && !type_inert(node_type(a->target)) && !puts_new(k, n, to)) k->bad = true;
    const char *field = NULL;
    if (sends_of_value(k, n, &field)) {
        k->all++;
        if (!field || (k->field && strcmp(k->field, field) != 0)) k->bad = true;
        else k->field = field;
    }
    CallSend *sends = NULL;
    call_sends(k->c, n, &sends);
    if (arrlen(sends)) k->bad = true;
    arrfree(sends);
    const Iron_Block *b = n->kind == IRON_NODE_BLOCK ? (const Iron_Block *)n : NULL;
    for (int i = 0; b && i + 1 < b->stmt_count; i++)
        if (b->stmts[i] && sends_of_value(k, b->stmts[i], &field) && puts_new(k, b->stmts[i + 1], field)) k->good++;
    return !k->bad;
}

static bool names_value_visit(Iron_Visitor *v, Iron_Node *n) {
    Replaces *k = v->ctx;
    if (is_the_value(k, n)) k->bad = true;
    return !k->bad;
}

static bool replaces_sent(const Ctx *c, const CallSend *by, bool after) {
    const Iron_Node *d = by->callee;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, d);
    const Iron_Node *body = d->kind == IRON_NODE_FUNC_DECL     ? ((const Iron_FuncDecl *)d)->body
                            : d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body : NULL;
    if (!body || body->kind != IRON_NODE_BLOCK || !s || iron_borrow_decl_is_foreign(d)) return false;
    const Iron_Node *of = by->slot == iron_borrow_summary_self_slot(s) ? d : NULL;
    Iron_Node **params = d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->params : ((const Iron_MethodDecl *)d)->params;
    int count = d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->param_count : ((const Iron_MethodDecl *)d)->param_count;
    for (int i = 0; !of && i < count; i++)
        if (iron_borrow_summary_slot(s, d, i) == by->slot) of = params[i];
    if (!of) return false;
    Iron_BorrowFunc fn;
    memset(&fn, 0, sizeof(fn));
    fn.decl = (Iron_Node *)d;
    Ctx in = { .fn = &fn, .program = c->program, .summaries = c->summaries, .arena = c->arena };
    Replaces k = { .c = &in, .of = of };
    Iron_Visitor v = { &k, replaces_visit, NULL };
    iron_ast_walk((Iron_Node *)body, &v);
    bool ok = !k.bad && k.field && k.all > 0 && (!after || (k.good == k.all && k.names == k.places));
    /* The field is the one way from the value to such an object. */
    const Iron_Type *t = node_type(by->value);
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC)) t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    const Iron_Type *sent = NULL;
    for (int i = 0; ok && od && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, k.field) == 0) sent = f->resolved_type;
    }
    Reached *types = NULL;
    const void *own = object_of_type(sent);
    if (own) arrput(types, ((Reached){ .type = own }));
    reached_of(sent, LOCKS_ALL, &types);
    ok = ok && sent && arrlen(types) > 0 && !type_hides(sent, 0);
    for (int i = 0; ok && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || !f->name || strcmp(f->name, k.field) == 0) continue;
        for (ptrdiff_t j = 0; ok && j < arrlen(types); j++) ok = !type_leads_to(f->resolved_type, NULL, types[j].type, LEADS_BESIDE);
    }
    arrfree(types);
    const Iron_Block *b = (const Iron_Block *)body;
    bool put = after;
    for (int i = 0; ok && !put && i < b->stmt_count; i++) {
        put = puts_new(&k, b->stmts[i], k.field);
        if (put) break;
        /* (`self.n += 1`.) */
        const Iron_AssignStmt *a = b->stmts[i] && b->stmts[i]->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)b->stmts[i] : NULL;
        if (a && field_of_value(&k, a->target) && strcmp(field_of_value(&k, a->target), k.field) != 0 && type_inert(node_type(a->target)) &&
            a->value && a->value->kind == IRON_NODE_INT_LIT)
            continue;
        Iron_Visitor names = { &k, names_value_visit, NULL };
        iron_ast_walk(b->stmts[i], &names);
        ok = !k.bad;
    }
    ctx_release(&in);
    return ok && put;
}

typedef struct {
    Ctx               *c;
    const Holders     *sent;
    int                depth;
    bool               uses;
} SentUses;

static bool sent_type(const Holders *h, const void *type) {
    for (ptrdiff_t i = 0; type && i < arrlen(h->uses); i++)
        if (h->uses[i].type ? objects_meet(h->uses[i].type, type) : names_meet(h->uses[i].type_name, type_name_of(type))) return true;
    return false;
}

static bool function_uses_sent(const Ctx *c, const Iron_Node *d, const Holders *sent, int depth);

static bool leads_to_sent(const Holders *h, const Iron_Type *t) {
    for (ptrdiff_t i = 0; i < arrlen(h->uses); i++)
        if (!h->uses[i].type || type_leads_to(t, NULL, h->uses[i].type, LEADS_BESIDE)) return true;
    return false;
}

static bool sent_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    SentUses *k = v->ctx;
    if (k->uses) return false;
    if (n->kind == IRON_NODE_FIELD_ACCESS && sent_type(k->sent, object_of_handle(((const Iron_FieldAccess *)n)->object))) k->uses = true;
    if (!call_node(n)) return !k->uses;
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && mc->method && iron_channel_sends(mc->method) && is_named_object(node_type(mc->object), "Channel")) return true;
    const Iron_Node *d = iron_borrow_call_target(k->c->summaries, n);
    CallAccess *acc = NULL;
    call_accesses(k->c, n, &acc);
    bool may = false;
    for (ptrdiff_t i = 0; !may && i < arrlen(acc); i++) may = !acc[i].idle && sent_type(k->sent, acc[i].type);
    arrfree(acc);
    if (may) k->uses = !d || dispatched(k->c, n) || function_uses_sent(k->c, d, k->sent, k->depth + 1);
    return !k->uses;
}

static bool function_uses_sent(const Ctx *c, const Iron_Node *d, const Holders *sent, int depth) {
    const Iron_Node *body = d->kind == IRON_NODE_FUNC_DECL     ? ((const Iron_FuncDecl *)d)->body
                            : d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body : NULL;
    if (!body || depth > 8 || iron_borrow_decl_is_foreign(d)) return true;
    Iron_BorrowFunc fn;
    memset(&fn, 0, sizeof(fn));
    fn.decl = (Iron_Node *)d;
    Ctx in = { .fn = &fn, .program = c->program, .summaries = c->summaries, .arena = c->arena };
    SentUses k = { .c = &in, .sent = sent, .depth = depth };
    Iron_Visitor v = { &k, sent_uses_visit, NULL };
    iron_ast_walk((Iron_Node *)body, &v);
    ctx_release(&in);
    return k.uses;
}

static bool sends_after_use(const Window *w, const Iron_Node *n) {
    const Iron_Node *d = iron_borrow_run_block(n) ? iron_borrow_run_block(n) : iron_borrow_call_target(w->c->summaries, n);
    if (!d && n->kind == IRON_NODE_CALL) d = named_function(w->c, ((const Iron_CallExpr *)n)->callee);
    if (!d || !w->holders || dispatched(w->c, n)) return true;
    CallSend *sends = NULL;
    call_sends(w->c, n, &sends);
    const Iron_BorrowSummary *s = iron_borrow_summary_of(w->c->summaries, d);
    bool renews = arrlen(sends) > 0 && s && globals_stay_plain(s) && reads_plain_globals(s);
    /* (What else it is given may lead to what an earlier turn sent.) */
    for (int i = 0; renews && i < s->param_count; i++) {
        const Iron_Node *arg = arg_of_slot(w->c, n, i);
        if (arg && arg != sends[0].value) renews = !leads_to_sent(w->holders, node_type(arg));
    }
    for (ptrdiff_t i = 0; renews && i < arrlen(sends); i++)
        renews = sends_a_part(w->c, sends[i].value, sends[i].channel) && replaces_sent(w->c, &sends[i], false);
    arrfree(sends);
    return !renews && function_uses_sent(w->c, d, w->holders, 0);
}

/* The end of the channel a value was sent on runs the `drop` blocks of what is
 * left in it: that, no thread received. What was sent before it is asked about
 * by the send of its own. */
static bool runs_on_what_is_left(const Window *w, const Iron_Node *n) {
    const Iron_Node *block = w->sent_on ? iron_borrow_run_block(n) : NULL;
    if (!block || block->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)block)->is_drop) return false;
    const Iron_Node *value = ((const Iron_MethodCallExpr *)n)->object;
    const Iron_Symbol *of = root_symbol(value);
    const Iron_Symbol *owner = ((const Iron_MethodDecl *)block)->owner_sym;
    while (!of && value) {   /* (`h.ch()` or `same(q)`, which ends here) */
        const Iron_CallExpr *ce = value->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)value : NULL;
        value = ce && ce->arg_count == 1                 ? ce->args[0]
                : value->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)value)->object : NULL;
        of = root_symbol(value);
    }
    value = ((const Iron_MethodCallExpr *)n)->object;
    return of && channel_is_of(w->c, w->sent_on, of) && owner && owner->decl_node &&
           !type_leads_to(node_type(value), NULL, owner->decl_node, LEADS_BESIDE);
}

typedef struct {
    Ctx               *c;
    const Iron_Symbol *sym;
    const Iron_Node  **fine;    /* stb_ds: the uses that keep it here */
    int                depth;
    bool               leaves;
} StaysHere;

static bool stays_here_visit(Iron_Visitor *v, Iron_Node *n) {
    StaysHere *s = v->ctx;
    if (is_thread_scope(n)) s->depth++;
    if (call_node(n)) {
        const Iron_Node *d = iron_borrow_call_target(s->c->summaries, n);
        const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
        const Iron_BorrowSummary *sum = d ? iron_borrow_summary_of(s->c->summaries, d) : NULL;
        /* (`ch.weak()` is another handle to it: #1405.) */
        if (mc && mc->object && is_named_object(node_type(mc->object), "Channel") && mc->method && strcmp(mc->method, "weak") != 0)
            arrput(s->fine, mc->object);
        for (int i = 0; sum && i < sum->param_count; i++) {
            const Iron_Node *arg = arg_of_slot(s->c, n, i);
            if (arg && arg->kind == IRON_NODE_IDENT && ((const Iron_Ident *)arg)->resolved_sym == s->sym && callee_only_passes(s->c, n, d, i))
                arrput(s->fine, arg);
        }
    }
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym == s->sym) {
        bool fine = false;
        for (ptrdiff_t i = 0; !fine && i < arrlen(s->fine); i++) fine = s->fine[i] == n;
        if (!fine || s->depth) s->leaves = true;
    }
    return !s->leaves;
}

static void stays_here_post(Iron_Visitor *v, Iron_Node *n) {
    if (is_thread_scope(n)) ((StaysHere *)v->ctx)->depth--;
}

/* A new value, whose channels are made with it: `Channel[T](4)`, and
 * `Pool(Channel[T](4), [])` of a type that has no `init` of its own. */
static bool made_with_channels(Ctx *c, const Iron_Node *e, int depth) {
    if (!e || depth > 8) return false;
    if (is_named_object(node_type(e), "Channel")) return makes_channel(e);
    if (fresh_in(c, e, 0, true)) return true;
    if (e->kind == IRON_NODE_RC) return made_with_channels(c, ((const Iron_RcExpr *)e)->inner, depth + 1);
    const Iron_Node *callee = e->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)e)->callee : NULL;
    const Iron_Symbol *f = callee && callee->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
    if ((e->kind != IRON_NODE_CONSTRUCT && !(f && f->sym_kind == IRON_SYM_TYPE)) || iron_borrow_call_target(c->summaries, e)) return false;
    StartArgs a = start_args(e);
    for (int i = 0; i < a.count; i++)
        if (!made_with_channels(c, a.args[i], depth + 1)) return false;
    return true;
}

/* Does a channel of the type, or one in it, carry channels? What is sent on one
 * of those goes wherever that is. */
static bool carries_channels(const Iron_Type *t, int depth) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_ARRAY))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->kind == IRON_TYPE_ARRAY ? t->array.elem : t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_OBJECT) return false;
    if (depth > 8) return true;
    if (is_named_object(t, "Channel")) return iron_borrow_type_has_channel(t->object.elem);
    for (int i = 0; t->object.decl && i < t->object.decl->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)t->object.decl->fields[i];
        if (f && carries_channels(f->resolved_type, depth + 1)) return true;
    }
    return carries_channels(t->object.elem, depth + 1) || carries_channels(t->object.elem2, depth + 1);
}

/* A new local `val` that is a channel, or has one, and stays in this thread. */
static bool channel_stays_here(Ctx *c, const Iron_Node *v) {
    const Iron_Symbol *sym = v && v->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)v)->resolved_sym : NULL;
    const Iron_Node *d = sym && sym->sym_kind == IRON_SYM_VARIABLE ? sym->decl_node : NULL;
    const Iron_ValDecl *vd = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    if (!vd || vd->is_global || vd->binding_count || !vd->init || !c->fn || !c->fn->decl || !made_with_channels(c, vd->init, 0) ||
        carries_channels(node_type(v), 0))
        return false;
    ptrdiff_t at = hmgeti(c->stays_here, sym);
    if (at >= 0) return c->stays_here[at].value;
    Iron_Node *scope = home_scope(c, d);
    if (!scope) return false;
    StaysHere s = { .c = c, .sym = sym };
    Iron_Visitor w = { &s, stays_here_visit, stays_here_post };
    iron_ast_walk(scope, &w);
    arrfree(s.fine);
    hmput(c->stays_here, sym, !s.leaves);
    return !s.leaves;
}

/* Is there a channel in a value of the type, or may there be one? */
static bool has_channel(const Iron_Type *t, int depth) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_ARRAY))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->kind == IRON_TYPE_WEAK_RC ? t->weak_rc.inner
          : t->kind == IRON_TYPE_ARRAY ? t->array.elem : t->nullable.inner;
    if (!t || type_inert(t)) return false;
    if (t->kind != IRON_TYPE_OBJECT || depth > 8) return true;
    if (is_named_object(t, "Channel") || has_channel(t->object.elem, depth + 1) || has_channel(t->object.elem2, depth + 1)) return true;
    const Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; od && i < od->field_count; i++)
        if (od->fields[i] && has_channel(((const Iron_Field *)od->fields[i])->resolved_type, depth + 1)) return true;
    return false;
}

/* The objects that the items of the channels in a value of the type lead to. */
static void sent_types(const Iron_Type *t, Reached **out, int depth) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    while (t && t->kind == IRON_TYPE_ARRAY && depth++ <= 8) {
        t = t->array.elem;
        while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
            t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    }
    if (!t || t->kind != IRON_TYPE_OBJECT || depth > 8) return;
    if (is_named_object(t, "Channel")) {
        const void *own = object_of_type(t->object.elem);
        if (own) arrput(*out, ((Reached){ .type = own }));
        reached_of(t->object.elem, LOCKS_CLOSED, out);
        return;
    }
    const Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; od && i < od->field_count; i++)
        if (od->fields[i]) sent_types(((const Iron_Field *)od->fields[i])->resolved_type, out, depth + 1);
}

/* Does the function send only what it is given, and new objects that it gives
 * no other name? */
typedef struct { Ctx *c; int depth; bool other; } FeedsNew;

static bool feeds_new(const Ctx *c, const Iron_Node *d, int depth);

static bool feeds_new_visit(Iron_Visitor *v, Iron_Node *n) {
    FeedsNew *k = v->ctx;
    if (!call_node(n)) return !k->other;
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && is_named_object(node_type(mc->object), "Channel")) {
        const Iron_Node *x = mc->method && iron_channel_sends(mc->method) && mc->arg_count ? mc->args[0] : NULL;
        const Iron_Ident *id = x ? place_root(x) : NULL;
        /* (`sends` has what a parameter leads to.) */
        bool given = id && ((id->name && strcmp(id->name, "self") == 0) ||
                            (id->resolved_sym && id->resolved_sym->sym_kind == IRON_SYM_PARAM));
        if (x && !given && !fresh_in(k->c, x, 0, true)) k->other = true;
        return !k->other;
    }
    StartArgs a = start_args(n);
    bool channel = false;
    for (int i = 0; !channel && i < a.count; i++) channel = a.args[i] && has_channel(node_type(a.args[i]), 0);
    channel |= a.recv && has_channel(node_type(a.recv), 0);
    if (channel) {
        const Iron_Node *d = iron_borrow_call_target(k->c->summaries, n);
        if (!d || dispatched(k->c, n) || !feeds_new(k->c, d, k->depth + 1)) k->other = true;
    }
    return !k->other;
}

static bool feeds_new(const Ctx *c, const Iron_Node *d, int depth) {
    const Iron_Node *body = d->kind == IRON_NODE_FUNC_DECL     ? ((const Iron_FuncDecl *)d)->body
                            : d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body : NULL;
    if (!body || depth > 8 || iron_borrow_decl_is_foreign(d)) return false;
    Iron_BorrowFunc fn;
    memset(&fn, 0, sizeof(fn));
    fn.decl = (Iron_Node *)d;
    Ctx in = { .fn = &fn, .program = c->program, .summaries = c->summaries, .arena = c->arena };
    FeedsNew k = { &in, depth, false };
    Iron_Visitor v = { &k, feeds_new_visit, NULL };
    iron_ast_walk((Iron_Node *)body, &v);
    ctx_release(&in);
    return !k.other;
}

/* Is all that the function sends on the channel, or on one in it, new? */
typedef struct { Ctx *c; const Iron_Symbol *sym; bool other; } FedNew;

static bool fed_new_visit(Iron_Visitor *v, Iron_Node *n) {
    FedNew *k = v->ctx;
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && mc->method && iron_channel_sends(mc->method) && mc->arg_count && is_named_object(node_type(mc->object), "Channel") &&
        root_symbol(mc->object) == k->sym)
        k->other |= !fresh_in(k->c, mc->args[0], 0, true);
    CallSend *sends = NULL;
    call_sends(k->c, n, &sends);
    for (ptrdiff_t i = 0; !k->other && i < arrlen(sends); i++)
        k->other = root_symbol(sends[i].channel) == k->sym && !fresh_in(k->c, sends[i].value, 0, true);
    arrfree(sends);
    const Iron_Node *d = k->other || !call_node(n) ? NULL : iron_borrow_call_target(k->c->summaries, n);
    StartArgs a = start_args(n);
    bool given = d && a.recv && root_symbol(a.recv) == k->sym;
    for (int i = 0; d && !given && i < a.count; i++) given = a.args[i] && root_symbol(a.args[i]) == k->sym;
    if (given && !(mc && is_named_object(node_type(mc->object), "Channel")) && (dispatched(k->c, n) || !feeds_new(k->c, d, 0))) k->other = true;
    return !k->other;
}

static bool channel_fed_new(Ctx *c, const Iron_Node *ch) {
    FedNew k = { c, root_symbol(ch), false };
    Iron_Visitor v = { &k, fed_new_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    return !k.other;
}

/* `work(ch)`, where `work` uses what it takes out of `ch`: on a channel that
 * stays here that is an object this function sent, under its own name. A
 * channel that something else can fill, or empty, is not asked about: the pool
 * and its workers share it so that each object has one user. */
static void received_accesses(Ctx *c, const Iron_Node *n, CallAccess **out) {
    const Iron_Node *d = call_node(n) ? iron_borrow_call_target(c->summaries, n) : NULL;
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    for (int slot = 0; s && s->received_count && slot < s->param_count; slot++) {
        bool uses = false;
        for (int i = 0; i < s->received_count; i++) uses |= s->received[i].slot == slot;
        const Iron_Node *ch = uses ? arg_of_slot(c, n, slot) : NULL;
        if (!ch || !channel_stays_here(c, ch) || channel_fed_new(c, ch)) continue;
        Reached *types = NULL;
        sent_types(node_type(ch), &types, 0);
        for (ptrdiff_t k = 0; k < arrlen(types); k++) {
            bool any = false, writes = false;
            for (int i = 0; i < s->received_count; i++) {
                if (s->received[i].slot != slot || !names_meet(s->received[i].name, type_name_of(types[k].type))) continue;
                any = true;
                writes |= s->received[i].write;
            }
            if (any) arrput(*out, ((CallAccess){ .type = types[k].type, .table = types[k].table, .root = ch, .reads = !writes }));
        }
        arrfree(types);
    }
}

/* A value sent on a channel is received by another thread. A pointer or a
 * view in it points back into this one. A shared handle is fine when it is
 * handed over, and a race when the sender goes on using its own: that is
 * what is reported, for a handle sent from a binding used again later. */
/* A sent handle and the sender's later access to an object it has no
 * identity for (or, when what was sent has none, to any object of the
 * type): they may be one object, which the thread that took it may be
 * writing. */
/* The objects that may be in a global and go to a thread by the channel (NULL:
 * that of any global). */
static void sent_from_global(const Ctx *c, const Iron_Node *channel, CallAccess **out) {
    Reached *types = NULL;
    if (channel) sent_types(node_type(channel), &types, 0);
    int total = !channel && c->program ? c->program->decl_count + c->program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *g = c->program->decls[i];
        const Iron_ValDecl *vd = g && g->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)g : NULL;
        if (vd ? !vd->is_global : !g || g->kind != IRON_NODE_VAR_DECL || !((const Iron_VarDecl *)g)->is_global) continue;
        for (int k = 0; k < (vd && vd->binding_count ? vd->binding_count : 1); k++) {
            const char *name = !vd ? ((const Iron_VarDecl *)g)->name : vd->binding_count ? vd->binding_names[k] : vd->name;
            if (name) sent_types(global_type(g, name), &types, 0);
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(types); i++)
        arrput(*out, ((CallAccess){ .type = types[i].type, .table = types[i].table }));
    arrfree(types);
}

/* ── One object that every turn sends ────────────────────────────────────────
 *
 *     for i in range(4) { ch.send(self.cur) }
 *
 * Two threads take the one object. A local that is sent is followed by its name
 * (check_sent); here is what is sent from a parameter, a field or an element:
 * the send is reached again and nothing put another object there. */
typedef struct {
    Ctx *c;
    int  depth;
} RunsAgain;

static bool runs_repeatedly(const Iron_Node *n) {
    return n->kind == IRON_NODE_WHILE || n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_LAMBDA;
}

static bool runs_again_visit(Iron_Visitor *v, Iron_Node *n) {
    RunsAgain *r = v->ctx;
    if (runs_repeatedly(n)) r->depth++;
    if (r->depth && call_node(n)) hmput(r->c->repeats, (const Iron_Node *)n, true);
    return true;
}

static void runs_again_post(Iron_Visitor *v, Iron_Node *n) {
    if (runs_repeatedly(n)) ((RunsAgain *)v->ctx)->depth--;
}

/* Is the call in a loop, or in a lambda, which may be called twice? */
static bool runs_again(Ctx *c, const Iron_Node *n) {
    if (!c->repeats_known) {
        RunsAgain r = { c, 0 };
        Iron_Visitor v = { &r, runs_again_visit, runs_again_post };
        iron_ast_walk((Iron_Node *)c->fn->decl, &v);
        c->repeats_known = true;
    }
    return hmgeti(c->repeats, n) >= 0;
}

/* Is a number in the field one that no code of the program changes? */
static bool field_fixed(Ctx *c, const Iron_FieldAccess *fa);

/* Does `e` name one place for as long as its names stand for one value?
 * `index`: it is the number of an element. */
static bool place_names(SentPlace *p, const Iron_Node *e, bool index, bool source, int depth) {
    if (!e || depth > 16) return false;
    if (index && p->counted) return true;
    switch ((int)e->kind) {
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *len = (const Iron_MethodCallExpr *)e;
            if (index && len->method && strcmp(len->method, "len") == 0 && !len->arg_count && same_place(len->object, p->list)) {
                p->by_length = true;
                return true;
            }
            /* `xs.get(0)`, of a list or a map: the place is taken to be all of it. */
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            const Iron_Type *t = node_type(mc->object);
            if (index || !mc->method || strcmp(mc->method, "get") != 0 || mc->arg_count != 1 || !t ||
                (t->kind != IRON_TYPE_ARRAY && !is_named_object(t, "Map")) || !place_names(p, mc->object, false, source, depth + 1) ||
                !place_names(p, mc->args[0], true, source, depth + 1))
                return false;
            arrput(p->lists, t);
            if (depth == p->at) {
                p->value = mc->object;
                p->part = true;
            }
            return true;
        }
        case IRON_NODE_FIELD_ACCESS:
            /* (A number in a field may be counted up by whoever has the object.) */
            if (index) return field_fixed(p->c, (const Iron_FieldAccess *)e) && place_names(p, ((const Iron_FieldAccess *)e)->object, false, source, depth + 1);
            if (depth == p->at) p->at++;
            return place_names(p, ((const Iron_FieldAccess *)e)->object, index, source, depth + 1);
        case IRON_NODE_INDEX:
            if (index) return false;
            arrput(p->lists, node_type(((const Iron_IndexExpr *)e)->object));
            p->list = ((const Iron_IndexExpr *)e)->object;
            return place_names(p, ((const Iron_IndexExpr *)e)->object, index, source, depth + 1) &&
                   place_names(p, ((const Iron_IndexExpr *)e)->index, true, source, depth + 1);
        case IRON_NODE_INT_LIT:
        case IRON_NODE_STRING_LIT: return index;
        case IRON_NODE_UNARY: return index && place_names(p, ((const Iron_UnaryExpr *)e)->operand, true, source, depth + 1);
        case IRON_NODE_BINARY:
            return index && place_names(p, ((const Iron_BinaryExpr *)e)->left, true, source, depth + 1) &&
                   place_names(p, ((const Iron_BinaryExpr *)e)->right, true, source, depth + 1);
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (!sym || sym->sym_kind == IRON_SYM_TYPE || sym->sym_kind == IRON_SYM_FUNCTION) return false;
            /* (Nor is a `var` followed as a number: a callee or a closure may count it up.) */
            if (index && !(d && d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global && iron_borrow_sent_fixed(p->c->fn->decl, d)) &&
                (sym->is_mutable || (d && d->kind == IRON_NODE_VAR_DECL) || (d && d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var)))
                return false;
            if (global_of((const Iron_Ident *)e) || !d) return true;
            const Iron_ValDecl *vd = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
            const Iron_Node *from = vd && !vd->binding_count ? vd->init : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
            ptrdiff_t at = arrlen(p->names);
            /* (A literal is itself, whatever is changed.) */
            if (from && from->kind != IRON_NODE_INT_LIT && from->kind != IRON_NODE_STRING_LIT && !place_names(p, from, index, true, depth + 1)) {
                from = NULL;
                if (arrlen(p->names) > at) arrsetlen(p->names, at);
            }
            at = arrlen(p->names);
            arrsetlen(p->names, at + 1);
            p->names[at].decl = d;
            p->names[at].name = sym->name;
            p->names[at].from = from;
            p->names[at].source = source;
            return true;
        }
        default: return false;
    }
}

/* What an assignment to `target` does to a name of the place: 1 the place has
 * another object, 2 a `from` would be read to another one. */
static int place_named_by(const SentPlace *p, const Iron_Node *target) {
    const Iron_Node *d = target && target->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(target).decl : NULL;
    int is = 0;
    for (ptrdiff_t i = 0; d && i < arrlen(p->names); i++)
        if (p->names[i].decl == d) is |= p->names[i].source ? 2 : 1;
    return is;
}

typedef struct {
    SentPlace *p;
    const Iron_Node **seen;          /* stb_ds: the functions that are open or done */
    const Iron_Node *top;
    bool called;                     /* in a callee: only the order of a list is asked about */
    int  is;
} PlaceWalk;

static bool place_walk_visit(Iron_Visitor *v, Iron_Node *n);

static const Iron_Type *referred_type(const Iron_Type *t) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_PTR))
        t = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t->kind == IRON_TYPE_RC ? t->rc.inner : t->ptr.pointee;
    return t;
}

/* A callee, at any depth, may put the elements of such a list in another order
 * (no summary says so). */
static void place_walk_callee(PlaceWalk *w, const Iron_Node *call) {
    const Iron_Node *d = arrlen(w->p->lists) && call_node(call) ? iron_borrow_call_target(w->p->c->summaries, call) : NULL;
    if (!d || d->kind == IRON_NODE_LAMBDA || iron_borrow_decl_is_foreign(d)) return;
    for (ptrdiff_t i = 0; i < arrlen(w->seen); i++)
        if (w->seen[i] == d) return;
    arrput(w->seen, d);
    bool called = w->called;
    w->called = true;
    Iron_Visitor v = { w, place_walk_visit, NULL };
    iron_ast_walk((Iron_Node *)d, &v);
    w->called = called;
}

static bool place_walk_visit(Iron_Visitor *v, Iron_Node *n) {
    PlaceWalk *w = v->ctx;
    if (w->is & 1) return false;
    if (n == w->top) return true;
    if (!w->called) {
        w->is |= place_changes(w->p, n);
        return !(w->is & 1);
    }
    if (iron_borrow_reorders_list(n)) {
        const Iron_Type *t = referred_type(node_type(((const Iron_MethodCallExpr *)n)->object));
        for (ptrdiff_t i = 0; t && i < arrlen(w->p->lists); i++) {
            const Iron_Type *of = referred_type(w->p->lists[i]);
            if (!of || of->kind != IRON_TYPE_ARRAY || t->kind != IRON_TYPE_ARRAY || iron_type_equals(of->array.elem, t->array.elem)) w->is |= 1;
        }
    }
    place_walk_callee(w, n);
    return true;
}

/* The number in a field stays when neither the function nor what it calls, at
 * any depth, assigns to a field of that name or gives one to a `var` parameter,
 * and every call is one that can be read. */
typedef struct {
    Ctx *c;
    const char *name;
    const Iron_Node **seen;   /* stb_ds */
    bool in_init;
    bool changed;
} FieldUse;

static bool field_use_visit(Iron_Visitor *v, Iron_Node *n);

static void field_use_in(FieldUse *u, const Iron_Node *d) {
    for (ptrdiff_t i = 0; i < arrlen(u->seen); i++)
        if (u->seen[i] == d) return;
    arrput(u->seen, d);
    bool outer = u->in_init;
    u->in_init = d->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)d)->is_init;
    Iron_Visitor v = { u, field_use_visit, NULL };
    iron_ast_walk((Iron_Node *)d, &v);
    u->in_init = outer;
}

static bool field_use_visit(Iron_Visitor *v, Iron_Node *n) {
    FieldUse *u = v->ctx;
    const Iron_Node *t = n->kind == IRON_NODE_ASSIGN ? ((const Iron_AssignStmt *)n)->target : n;
    if (t && t->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)t)->field && strcmp(((const Iron_FieldAccess *)t)->field, u->name) == 0 &&
        (t != n || ((const Iron_FieldAccess *)t)->is_var_arg)) {
        /* (An object that is made has its numbers from there: `self.i = i`.) */
        const Iron_Node *of = ((const Iron_FieldAccess *)t)->object;
        if (!(u->in_init && of && of->kind == IRON_NODE_IDENT && ((const Iron_Ident *)of)->name && strcmp(((const Iron_Ident *)of)->name, "self") == 0))
            u->changed = true;
    }
    const Iron_BlockRun *runs = iron_borrow_runs_of(n);
    for (ptrdiff_t i = 0; !u->changed && i < arrlen(runs); i++) field_use_in(u, iron_borrow_run_block(runs[i].run));
    if (u->changed || !call_node(n)) return !u->changed;
    const Iron_Node *d = iron_borrow_call_target(u->c->summaries, n);
    const Iron_Node *f = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : NULL;
    while (f && f->kind == IRON_NODE_INDEX) f = ((const Iron_IndexExpr *)f)->object;   /* (`Channel[Int](4)`) */
    const Iron_Symbol *named = f && f->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)f)->resolved_sym : NULL;
    if (d) {
        if (dispatched(u->c, n)) u->changed = true;
        else field_use_in(u, d);
    } else if (f) {
        /* (`range`, `println`, a construction with no `init`.) */
        u->changed = !named || (named->decl_node && named->sym_kind != IRON_SYM_TYPE);
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_Type *of = referred_type(node_type(((const Iron_MethodCallExpr *)n)->object));
        u->changed = !(of && (of->kind == IRON_TYPE_ARRAY || type_inert(of) || is_named_object(of, "Channel")));
    }
    return !u->changed;
}

static bool field_fixed(Ctx *c, const Iron_FieldAccess *fa) {
    if (!fa->field || !type_inert(node_type((const Iron_Node *)fa))) return false;
    /* Of an object that has one name here, which never gets another one. */
    const Iron_Node *d = fa->object && fa->object->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(fa->object).decl : NULL;
    if (!d || !((d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) || (d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var)))
        return false;
    const Iron_Type *of = referred_type(node_type(fa->object));
    const Iron_ObjectDecl *od = of && of->kind == IRON_TYPE_OBJECT ? of->object.decl : NULL;
    for (int i = 0; od && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, fa->field) == 0 && !f->is_var) return true;
    }
    FieldUse u = { .c = c, .name = fa->field };
    field_use_in(&u, c->fn->decl);
    arrfree(u.seen);
    return !u.changed;
}

/* The same place, by its names and with its numbers as they are written. */
static bool same_element(const Iron_Node *a, const Iron_Node *b) {
    if (!a || !b) return false;
    if (a->kind == IRON_NODE_INT_LIT && b->kind == IRON_NODE_INT_LIT)
        return strcmp(((const Iron_IntLit *)a)->value, ((const Iron_IntLit *)b)->value) == 0;
    if (a->kind == IRON_NODE_INDEX && b->kind == IRON_NODE_INDEX)
        return same_element(((const Iron_IndexExpr *)a)->object, ((const Iron_IndexExpr *)b)->object) &&
               same_element(((const Iron_IndexExpr *)a)->index, ((const Iron_IndexExpr *)b)->index);
    if (a->kind == IRON_NODE_FIELD_ACCESS && b->kind == IRON_NODE_FIELD_ACCESS)
        return ((const Iron_FieldAccess *)a)->field && ((const Iron_FieldAccess *)b)->field &&
               strcmp(((const Iron_FieldAccess *)a)->field, ((const Iron_FieldAccess *)b)->field) == 0 &&
               same_element(((const Iron_FieldAccess *)a)->object, ((const Iron_FieldAccess *)b)->object);
    return same_place(a, b);
}

/* `b.a = b.a`, or through a `val` that was read from it. */
static bool puts_back(const SentPlace *p, const Iron_Node *n) {
    const Iron_AssignStmt *s = n->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)n : NULL;
    if (!s || p->part || s->op != IRON_TOK_ASSIGN || !same_element(s->target, p->value)) return false;
    const Iron_Node *from = s->value;
    const Iron_Node *d = from && from->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(from).decl : NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count && !((const Iron_ValDecl *)d)->is_global)
        from = ((const Iron_ValDecl *)d)->init;
    return same_element(from, p->value);
}

typedef struct { SentPlace *p; bool other; } OwnWalk;

static bool own_walk_visit(Iron_Visitor *v, Iron_Node *n) {
    OwnWalk *w = v->ctx;
    if (!w->other && !puts_back(w->p, n) && (place_changes(w->p, n) & 1)) w->other = true;
    return !w->other;
}

/* What is put back is what was there only when nothing in the function puts
 * another object there: `val z = b.a`, `b.a = new`, send, `b.a = z`. */
static bool only_puts_back(SentPlace *p) {
    if (!p->only_own) {
        p->only_own = -1;
        OwnWalk w = { p, false };
        Iron_Visitor v = { &w, own_walk_visit, NULL };
        const Iron_Node *d = p->c->fn->decl;
        iron_ast_walk(d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->body : d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body : (Iron_Node *)d, &v);
        if (!w.other) p->only_own = 1;
    }
    return p->only_own > 0;
}

/* `e.a = new`, where `b.a` was sent and one of the two locals alone has its
 * object: another object is changed. And a new last element is no change of
 * those that are there. */
static bool changes_another(const SentPlace *p, const Iron_Node *n) {
    if (n->kind == IRON_NODE_METHOD_CALL && !p->by_length) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Type *t = node_type(mc->object);
        return mc->method && strcmp(mc->method, "push") == 0 && t && t->kind == IRON_TYPE_ARRAY && !p->part;
    }
    const Iron_Node *t = n->kind == IRON_NODE_ASSIGN ? ((const Iron_AssignStmt *)n)->target : NULL;
    if (!t || t->kind != IRON_NODE_FIELD_ACCESS) return false;
    const Iron_Symbol *a = root_symbol(p->value), *b = root_symbol(t);
    if (!a || !b || a == b || !a->decl_node || a->decl_node == b->decl_node) return false;
    /* (`b.n.a` may be of an object that was put in `b.n`.) */
    const Iron_Node *place = p->value;
    bool in_a = place->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)place)->object->kind == IRON_NODE_IDENT;
    bool in_b = ((const Iron_FieldAccess *)t)->object->kind == IRON_NODE_IDENT;
    return (in_a && binding_sole(p->c, a)) || (in_b && binding_sole(p->c, b));
}

static int place_changes(SentPlace *p, Iron_Node *n) {
    if (puts_back(p, n) && only_puts_back(p)) return 0;
    ptrdiff_t at = hmgeti(p->changes, (const Iron_Node *)n);
    if (at >= 0) return p->changes[at].value;
    if (changes_another(p, n)) {
        hmput(p->changes, (const Iron_Node *)n, 0);
        return 0;
    }
    const Iron_BorrowSummaries *t = p->c->summaries;
    int is = iron_borrow_operand_may_replace(t, n, p->value, p->part) ? 1 : 0;
    /* A name of it, or of the number of an element, is given another value. */
    if (n->kind == IRON_NODE_ASSIGN) is |= place_named_by(p, ((const Iron_AssignStmt *)n)->target);
    for (ptrdiff_t i = 0; !(is & 3) && i < arrlen(p->names); i++) {
        const Iron_Node *from = p->names[i].from;
        if (from && from->kind != IRON_NODE_INT_LIT && from->kind != IRON_NODE_STRING_LIT && iron_borrow_operand_may_replace(t, n, from, p->part))
            is |= 2;
    }
    /* What a task does, or a closure once it is made, is done from here on. */
    PlaceWalk w = { .p = p, .top = n };
    if (!(is & 1) && (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA)) {
        Iron_Visitor v = { &w, place_walk_visit, NULL };
        iron_ast_walk(n, &v);
    } else if (!(is & 1)) {
        place_walk_callee(&w, n);
    }
    arrfree(w.seen);
    is |= w.is;
    hmput(p->changes, (const Iron_Node *)n, is);
    return is;
}

/* Does `send` send the one object of `arg` when it is reached again? */
static bool sent_every_turn(Ctx *c, const Iron_Node *send, const Iron_Node *arg, const CallSend *by, const Iron_SentTurns *turns) {
    if (!runs_again(c, send) || iron_borrow_run_block(send) || (by && by->returned)) return false;
    if (turns->apart) return false;
    bool part = by && sends_a_part(c, arg, by->channel);
    if ((turns->same_object || turns->same_part) && !part) return true;
    SentPlace p = { .c = c, .value = arg, .part = part, .counted = turns->same_place };
    bool again = false;
    /* (The callee may put another one there itself.) */
    if (place_names(&p, arg, false, false, 0) && !(place_changes(&p, (Iron_Node *)send) & 1)) {
        Iron_Node **after = NULL;
        Window w = { .c = c, .start = send, .beside = &after, .stored = true, .place = &p, .again = &again };
        (void)run_window(w, NULL);
        arrfree(after);
    }
    arrfree(p.names);
    arrfree(p.lists);
    hmfree(p.changes);
    return again;
}

/* "a.b", for a message; "this value" for what has no such name. */
static const char *place_label(const Iron_Node *e, char *buf, size_t n) {
    char of[120];
    if (e->kind == IRON_NODE_IDENT) snprintf(buf, n, "%s", ((const Iron_Ident *)e)->name);
    else if (e->kind == IRON_NODE_FIELD_ACCESS)
        snprintf(buf, n, "%s.%s", place_label(((const Iron_FieldAccess *)e)->object, of, sizeof(of)), ((const Iron_FieldAccess *)e)->field);
    else if (e->kind == IRON_NODE_INDEX)
        snprintf(buf, n, "%s[..]", place_label(((const Iron_IndexExpr *)e)->object, of, sizeof(of)));
    else snprintf(buf, n, "this value");
    return buf;
}

static Iron_SentNew new_object(void *ctx, const Iron_Node *e) {
    if (!fresh_in(ctx, e, 0, true)) return IRON_SENT_NOT_NEW;
    return leaf_object(node_type(e)) ? IRON_SENT_NEW_ALONE : IRON_SENT_NEW;
}

/* What the questions of one function may cost together (borrow_sent_turns.c). */
enum { SENT_STEPS = 150000 };

static int *sent_steps(Ctx *c) {
    if (!c->sent_asked) c->sent_steps = SENT_STEPS;
    c->sent_asked = true;
    return &c->sent_steps;
}

/* A call that runs one body, for borrow_sent_turns.c. */
static bool sent_call(void *ctx, const Iron_Node *call, Iron_SentCall *out) {
    const Ctx *c = ctx;
    if (!call || (!call_node(call) && call->kind != IRON_NODE_CONSTRUCT) || dispatched(c, call)) return false;
    CallArgs a = call_args(c->summaries, call);
    if (!a.decl || iron_borrow_decl_is_foreign(a.decl)) return false;
    if (iron_borrow_runs_any(c->summaries)) iron_borrow_runs_read(c->summaries, a.decl);
    memset(out, 0, sizeof(*out));
    out->decl = a.decl;
    out->params = a.params;
    out->args = a.args;
    out->count = a.count;
    const Iron_MethodDecl *md = a.decl->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)a.decl : NULL;
    /* (An argument that is left out is a default: not looked at.) */
    int own = md ? iron_method_recv_count(md) : 0;
    if (a.count != (md ? md->param_count - own : ((const Iron_FuncDecl *)a.decl)->param_count)) return false;
    if (own > 0) out->self = md->params[0];
    if (call->kind == IRON_NODE_METHOD_CALL) out->receiver = iron_call_receiver(call, a.decl);
    return true;
}

/* Does the task have only numbers, text and channels, and touch no global? Then
 * it changes nothing that the code around it has. (What it takes out of a
 * channel is its own.) */
typedef struct { const Ctx *c; bool other; } TaskReach;

static bool task_reach_visit(Iron_Visitor *v, Iron_Node *n) {
    TaskReach *k = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) k->other = true;
    const Iron_BlockRun *runs = iron_borrow_runs_of(n);
    if (arrlen(runs)) k->other = true;
    if (!k->other && n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *s = ((const Iron_Ident *)n)->resolved_sym;
        const Iron_Type *t = referred_type(node_type(n));
        if (!s || global_of((const Iron_Ident *)n)) k->other = true;
        else if (s->sym_kind != IRON_SYM_FUNCTION && s->sym_kind != IRON_SYM_TYPE && !type_inert(t) && !is_named_object(t, "Channel")) k->other = true;
    }
    if (!k->other && call_node(n)) {
        const Iron_Node *d = iron_borrow_call_target(k->c->summaries, n);
        const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(k->c->summaries, d) : NULL;
        const Iron_Type *on = n->kind == IRON_NODE_METHOD_CALL ? referred_type(node_type(((const Iron_MethodCallExpr *)n)->object)) : NULL;
        const Iron_Symbol *f = n->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)n)->callee && ((const Iron_CallExpr *)n)->callee->kind == IRON_NODE_IDENT
                                   ? ((const Iron_Ident *)((const Iron_CallExpr *)n)->callee)->resolved_sym : NULL;
        bool built_in = is_named_object(on, "Channel") || (f && !f->decl_node && f->sym_kind == IRON_SYM_FUNCTION);
        if (!built_in && (!s || dispatched(k->c, n) || s->incomplete || s->detaches || !reads_plain_globals(s) || s->writes_globals ||
                          s->written_global_count || s->changed_global_count || s->touches_guarded || s->runs_unknown))
            k->other = true;
    }
    return !k->other;
}

static bool sent_quiet(void *ctx, const Iron_Node *n) {
    const Ctx *c = ctx;
    if (n->kind == IRON_NODE_SPAWN) {
        TaskReach k = { c, false };
        Iron_Visitor v = { &k, task_reach_visit, NULL };
        if (((const Iron_SpawnStmt *)n)->body) iron_ast_walk(((const Iron_SpawnStmt *)n)->body, &v);
        return !k.other;
    }
    /* A call: the callee touches no global, and is given nothing that leads to
     * an object which was there. */
    const Iron_Node *d = iron_borrow_call_target(c->summaries, n);
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(c->summaries, d) : NULL;
    const Iron_Symbol *f = n->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)n)->callee && ((const Iron_CallExpr *)n)->callee->kind == IRON_NODE_IDENT
                               ? ((const Iron_Ident *)((const Iron_CallExpr *)n)->callee)->resolved_sym : NULL;
    bool makes = n->kind == IRON_NODE_CONSTRUCT || (f && f->sym_kind == IRON_SYM_TYPE);
    if (!d && makes) return true;   /* (each argument is put in its place) */
    if (!s || dispatched(c, n) || s->incomplete || s->detaches || !reads_plain_globals(s) || s->writes_globals || s->written_global_count ||
        s->changed_global_count || s->touches_guarded || s->runs_unknown)
        return false;
    StartArgs a = start_args(n);
    for (int i = 0; i < a.count; i++)
        if (!a.args[i] || (!type_inert(node_type(a.args[i])) && !fresh_in(ctx, a.args[i], 0, true))) return false;
    return n->kind != IRON_NODE_METHOD_CALL || type_inert(node_type(((const Iron_MethodCallExpr *)n)->object));
}

static bool sent_ends(void *ctx, const Iron_Node *n, bool later) {
    (void)ctx;
    const Iron_BlockRun *runs = iron_borrow_runs_of(n);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++)
        if ((runs[i].when == IRON_RUN_SCOPE || runs[i].when == IRON_RUN_LEFT) == later) return true;
    return false;
}

static bool sent_matters(void *ctx, const Iron_Type *t) {
    (void)ctx;
    Iron_ThreadPart part;
    return iron_thread_unsafe_type(t, false, false, &part);
}

static Iron_SentTurns ask_turns(Ctx *c, const Iron_Node *decl, const Iron_Node *at, const Iron_Node *arg, const Iron_SentGiven *given,
                                Iron_SentGiven *value) {
    Iron_SentAsk ask = { c, new_object, sent_call, sent_quiet, sent_ends, sent_matters };
    return iron_borrow_sent_turns(decl, at, arg, given, &ask, sent_steps(c), value);
}

/* What the turns of the loops around the send give it. */
static Iron_SentTurns turns_of(Ctx *c, const Iron_Node *send, const Iron_Node *arg) {
    Iron_SentTurns none = { 0 };
    if (!runs_again(c, send) || iron_borrow_run_block(send)) return none;
    return ask_turns(c, c->fn->decl, send, arg, NULL, NULL);
}

static bool check_sent_every_turn(Ctx *c, const Iron_Node *send, const Iron_Node *arg, const CallSend *by, const Iron_SentTurns *turns) {
    if (!sent_every_turn(c, send, arg, by, turns)) return false;
    if (!report_once(c, arg)) return true;
    char msg[640], help[400], place[160], callee[160], how[240] = "";
    place_label(arg, place, sizeof(place));
    const void *object = object_of_handle(arg);
    const char *type = object ? type_name_of(object) : NULL;
    if (by) snprintf(how, sizeof(how), " by `%s`", callee_label(by->callee, callee, sizeof(callee)));
    if (turns->same_part && !turns->same_object)
        snprintf(msg, sizeof(msg), "`%s` is another object each time it is sent on a channel%s, but two of them lead to one object: two threads may "
                 "take it, and both write it", place, how);
    else if (type)
        snprintf(msg, sizeof(msg), "`%s` is sent on a channel%s every time this is reached: two threads may take the one `shared %s`, and both write it",
                 place, how, type);
    else
        snprintf(msg, sizeof(msg), "an object of `%s` is sent on a channel%s every time this is reached: two threads may take the one object, and both "
                 "write it", place, how);
    if (turns->same_part && !turns->same_object)
        snprintf(help, sizeof(help), "give each its own, or keep what the threads share in a `Mutex`");
    else if (type) snprintf(help, sizeof(help), "send an object of its own each time, or share it as `Mutex[%s]`", type);
    else snprintf(help, sizeof(help), "send an object of its own each time, or keep what the threads share in a `Mutex`");
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, arg->span, msg,
                                  "sent here each time", none, NULL, help);
    return true;
}

static bool check_sent_holders(Ctx *c, const Iron_Node *send, const Iron_Node *arg, const CallSend *by,
                               const Iron_Symbol *only_from) {
    CallAccess *acc = NULL;
    bool part = by && arg && sends_a_part(c, arg, by->channel);
    /* `val p = go(ch, x)`, where `go` sends `x` and returns it. */
    bool returned = by && by->returned;
    if (arg) value_accesses(c, arg, &acc);
    else sent_from_global(c, by->channel, &acc);
    Holders h = { 0 };
    for (ptrdiff_t i = 0; i < arrlen(acc); i++) {
        const Iron_Node *x = acc[i].x;
        const char *how = "what was sent with it";
        if (part && acc[i].type && !items_lead(c, by->channel, NULL, acc[i].type)) continue;
        if (returned) {
            /* (Whatever it was before the call.) */
        } else if (x && x->kind == IRON_NODE_IDENT) {
            /* An object only the sender's own task held is handed over. */
            const Iron_Node *in = arrlen(c->tasks) ? arrlast(c->tasks) : send;
            if (binding_confined(c, ((const Iron_Ident *)x)->resolved_sym, in, true)) continue;
            how = starter_how(c, x, 0);
        } else if (x) {
            if (fresh_value(c, x)) continue;
            how = holder_how(x);
        } else if (!arg) {
            how = "what a function sent from a global";
        }
        HolderUse u = { acc[i].type, NULL, arg ? arg : send, how, acc[i].lock, true, NULL, NULL, table_of_access(&acc[i]), acc[i].shut, false, NULL, access_role(&acc[i]) };
        arrput(h.uses, u);
    }
    arrfree(acc);
    const Iron_Node *other = NULL;
    if (arrlen(h.uses)) {
        Window w = { .c = c, .start = send, .holders = &h, .by_call = by != NULL, .replaced_in = part && !returned && arg->kind == IRON_NODE_IDENT && !dispatched(c, send) && replaces_sent(c, by, true) &&
                                            only_new_put(c, node_type(arg)) ? root_symbol(arg) : NULL,
                     .sent_on = by ? by->channel : NULL, .only_from = only_from, .own = only_from, .from_global = !arg };
        const Iron_Symbol *of = arg && arg->kind == IRON_NODE_IDENT && !part ? ((const Iron_Ident *)arg)->resolved_sym : NULL;
        if (of && binding_received(c, of, send)) w.received = of;
        c->holder_hit = NULL;
        c->holder_starter = NULL;
        other = run_window(w, NULL).found;
        const HolderUse *u = c->holder_hit;
        if (other && u && report_once(c, other)) {
            char msg[480], help[320];
            const char *name = type_name_of(u->type);
            const char *through = u->how ? u->how : c->holder_starter ? c->holder_starter : "another binding";
            snprintf(msg, sizeof(msg),
                     "a `shared %s` was sent on a channel, and the `%s` used here%s%s may be the "
                     "same object: the thread that takes it may be writing it",
                     name, name, u->how ? "" : ", reached through ", u->how ? "" : through);
            snprintf(help, sizeof(help),
                     "send a copy, share the object as `Mutex[%s]`, or do not reach a `%s` "
                     "after the send", name, name);
            iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE,
                                          other->span, msg, "used here after the send", (arg ? arg : send)->span,
                                          u->how ? "sent here; the checker has no identity for it"
                                                 : "sent here",
                                          help);
        } else {
            other = NULL;
        }
    }
    arrfree(h.uses);
    return other != NULL;
}

/* What `T(...)` is given, when it keeps that and nothing else: NULL otherwise. */
static const Iron_Node *plain_construction(Ctx *c, const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_RC) e = ((const Iron_RcExpr *)e)->inner;
    const Iron_Node *callee = e && e->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)e)->callee : NULL;
    const Iron_Symbol *f = callee && callee->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)callee)->resolved_sym : NULL;
    if (!e || (e->kind != IRON_NODE_CONSTRUCT && !(f && f->sym_kind == IRON_SYM_TYPE))) return NULL;
    const Iron_Node *init = iron_borrow_call_target(c->summaries, e);
    const Iron_BorrowSummary *s = init ? iron_borrow_summary_of(c->summaries, init) : NULL;
    if (init && (!s || s->incomplete || s->detaches || !reads_plain_globals(s) || s->writes_globals ||
                 s->written_global_count || s->changed_global_count || init_shares(s)))
        return NULL;
    return e;
}

/* May a value of the type lead to an object that the channel carries (`any`:
 * the question is not asked of one channel)? */
static bool leads_to_an_item(const Ctx *c, const Iron_Type *t, const Iron_Node *channel) {
    Reached *types = NULL;
    const void *own = object_of_type(t);
    if (own) arrput(types, ((Reached){ .type = own }));
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (type_hides(t, 0)) {
        arrfree(types);
        return true;
    }
    reached_of(own ? t->rc.inner : t, LOCKS_ALL, &types);
    bool leads = false;
    for (ptrdiff_t i = 0; !leads && i < arrlen(types); i++) leads = !types[i].type || items_lead(c, channel, NULL, types[i].type);
    arrfree(types);
    return leads;
}

/* Does the local `sym` have a new object, that has no other name but what
 * `made` gives it? */
static bool given_only_to(Ctx *c, const Iron_Symbol *sym, const Iron_Node *made) {
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    const Iron_Node *init = NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global && !((const Iron_ValDecl *)d)->binding_count)
        init = ((const Iron_ValDecl *)d)->init;
    else if (d && d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global)
        init = ((const Iron_VarDecl *)d)->init;
    if (!init || !fresh_in(c, init, 0, true)) return false;
    Confine k = { .c = c, .decl = d, .start = made, .deep = true };
    Iron_Visitor v = { &k, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(k.parents);
    arrfree(k.closures);
    return k.homed && !k.escapes;
}

/* The locals that `e`, which makes a value, gives it: each has one new object,
 * which this gives away. False when one may have another name, or is given
 * twice. (What no channel can carry is not sent: `any` asks for all of it.) */
static bool locals_given(Ctx *c, const Iron_Node *e, const Iron_Node *channel, bool any, const Iron_Node ***names, int depth) {
    const Iron_Node *made = depth > 16 ? NULL : plain_construction(c, e);
    if (!made) return false;
    StartArgs a = start_args(made);
    for (int i = 0; i < a.count; i++) {
        const Iron_Node *x = a.args[i];
        if (!x) return false;
        const Iron_Type *t = node_type(x);
        while (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
        if (is_named_object(t, "Channel") || type_inert(node_type(x)) || (x->kind != IRON_NODE_IDENT && fresh_in(c, x, 0, true))) continue;
        if (!any && !leads_to_an_item(c, node_type(x), channel)) continue;
        if (x->kind != IRON_NODE_IDENT) {
            if (!locals_given(c, x, channel, any, names, depth + 1)) return false;
            continue;
        }
        const Iron_Symbol *of = ((const Iron_Ident *)x)->resolved_sym;
        for (ptrdiff_t k = 0; k < arrlen(*names); k++)
            if (((const Iron_Ident *)(*names)[k])->resolved_sym == of) return false;
        if (!given_only_to(c, of, made)) return false;
        arrput(*names, x);
    }
    return true;
}

/* A new value of new objects, and channels: nothing else names what it has. */
static bool made_of_new(Ctx *c, const Iron_Node *e) {
    const Iron_Node **names = NULL;
    bool is = e && e->kind != IRON_NODE_IDENT && locals_given(c, e, NULL, true, &names, 0) && !arrlen(names);
    arrfree(names);
    return is;
}

/* Is what the local `sym` is given after its declaration made of new objects,
 * and does it keep that to itself? */
static bool holds_only_new(Ctx *c, const Iron_Symbol *sym) {
    ptrdiff_t at = hmgeti(c->only_new, sym);
    if (at >= 0) return c->only_new[at].value;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    bool is = false;
    if (d && d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global) {
        Confine k = { .c = c, .decl = d, .deep = true, .only_new = true };
        Iron_Visitor v = { &k, confine_visit, confine_post };
        iron_ast_walk((Iron_Node *)c->fn->decl, &v);
        arrfree(k.parents);
        arrfree(k.closures);
        is = k.homed && !k.escapes;
    }
    hmput(c->only_new, sym, is);
    return is;
}

/* `val k = K(o, ch)`, which keeps what it is given to itself, and is what a
 * call or a block sends from: the objects sent are those that the arguments
 * name. False when one may have another name; `*names` gets the locals that
 * are given (a new object has no name). */
static bool sent_by_names(Ctx *c, const Iron_Node *send, const Iron_Node *value, const Iron_Node *channel,
                          const Iron_Node ***names) {
    const Iron_Symbol *sym = value ? root_symbol(value) : NULL;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    const Iron_Node *made = NULL;
    if (d && d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global && !((const Iron_ValDecl *)d)->binding_count)
        made = ((const Iron_ValDecl *)d)->init;
    else if (d && d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global)
        made = ((const Iron_VarDecl *)d)->init;
    if (!made || !plain_construction(c, made)) return false;
    Confine kept = { .c = c, .decl = d, .start = send, .deep = true };
    Iron_Visitor kv = { &kept, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &kv);
    arrfree(kept.parents);
    arrfree(kept.closures);
    return kept.homed && !kept.escapes && locals_given(c, made, channel, false, names, 0);
}

/* What the value `arg` leads to, sent from it: by the names it was given, or by
 * its type. */
static void check_sent_from(Ctx *c, const Iron_Node *send, const Iron_Node *arg, const CallSend *by, bool known,
                            const Iron_Node **names) {
    const Iron_Node *later = NULL;
    const Iron_Symbol *of = NULL;
    for (ptrdiff_t i = 0; known && !later && i < arrlen(names); i++) {
        of = ((const Iron_Ident *)names[i])->resolved_sym;
        /* (Sent by every turn, one object is with two threads.) */
        Window w = { .c = c, .start = send, .sym = of, .task_writes = true, .renews = true };
        later = run_window(w, NULL).found;
    }
    if (!known) {
        (void)check_sent_holders(c, send, arg, by, NULL);
    } else if (later && report_once(c, later)) {
        char msg[480], name[160], help[320];
        const char *type = type_name_of(object_of_type(node_type(of->decl_node->kind == IRON_NODE_VAL_DECL
                                                                    ? ((const Iron_ValDecl *)of->decl_node)->init : later)));
        callee_label(by->callee, name, sizeof(name));
        snprintf(msg, sizeof(msg), "`%s` was sent on a channel by `%s`, and is used here: the thread that takes it "
                 "may be writing it", of->name ? of->name : "?", name);
        snprintf(help, sizeof(help), "send a copy, share the object as `Mutex[%s]`, or do not use `%s` after the send",
                 type ? type : "...", of->name ? of->name : "?");
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, later->span, msg,
                                      "used here after the send", arg->span, "sent from this value", help);
    }
}

/* ── One object that two blocks send ─────────────────────────────────────────
 *
 *     val xs = [End(o, ch), End(o, ch)]
 *
 * Each of the two sends `o` where it ends, to two threads. The end of a list
 * is one end of all it has, and shows one send: so it is asked where the
 * values are made. */
typedef struct {
    const Iron_Node   *made;
    const Iron_Symbol *sym;
    const Iron_Node   *arg;
    bool               repeats;   /* made in a loop, or in a lambda */
    signed char        sole;      /* given_only_to, 0 before it is asked */
} Sender;

typedef struct {
    Ctx    *c;
    Sender *found;    /* stb_ds */
    int     repeats;
} Senders;

static void senders_post(Iron_Visitor *v, Iron_Node *n) {
    if (runs_repeatedly(n)) ((Senders *)v->ctx)->repeats--;
}

static bool block_of_type_sends(const Ctx *c, const Iron_Type *t) {
    const Iron_Node **blocks = iron_borrow_operand_blocks_of(t);
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) {
        const Iron_MethodDecl *md = blocks[i]->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)blocks[i] : NULL;
        const Iron_BorrowSummary *s = md && md->is_drop ? iron_borrow_summary_of(c->summaries, blocks[i]) : NULL;
        int self = s ? iron_borrow_summary_self_slot(s) : -1;
        if (self >= 0 && iron_borrow_summary_param(s, self)->sends) return true;
    }
    return false;
}

static bool senders_visit(Iron_Visitor *v, Iron_Node *n) {
    Senders *k = v->ctx;
    if (runs_repeatedly(n)) k->repeats++;
    if (!call_node(n) || !block_of_type_sends(k->c, node_type(n))) return true;
    const Iron_Node *made = plain_construction(k->c, n);
    CallArgs ca = call_args(k->c->summaries, n);
    const Iron_BorrowSummary *s = ca.decl ? iron_borrow_summary_of(k->c->summaries, ca.decl) : NULL;
    StartArgs a = start_args(n);
    for (int i = 0; i < a.count; i++) {
        const Iron_Node *x = a.args[i];
        if (!x || x->kind != IRON_NODE_IDENT || !object_of_handle(x) || !leads_to_an_item(k->c, node_type(x), n)) continue;
        /* (Of a function: what is in the value that it returns.) */
        if (!made && !(s && i < ca.count &&
                       (iron_borrow_summary_param(s, iron_borrow_summary_slot(s, ca.decl, ca.first + i))->hands & IRON_BORROW_HANDS_IN_RESULT)))
            continue;
        const Iron_Symbol *sym = ((const Iron_Ident *)x)->resolved_sym;
        if (sym) arrput(k->found, ((Sender){ n, sym, x, k->repeats > 0, 0 }));
    }
    return true;
}

/* Does the object of a handle lead to an object of the type? */
static bool leads_to_object(const Iron_Type *t, const void *object) {
    Reached *types = NULL;
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    bool leads = object_of_type(t) == object || type_hides(t, 0);
    if (!leads) reached_of(t && t->kind == IRON_TYPE_RC ? t->rc.inner : t, LOCKS_ALL, &types);
    for (ptrdiff_t i = 0; !leads && i < arrlen(types); i++) leads = !types[i].type || types[i].type == object;
    arrfree(types);
    return leads;
}

static bool sender_sole(Ctx *c, Sender *x) {
    if (!x->sole) x->sole = given_only_to(c, x->sym, x->made) ? 1 : -1;
    return x->sole > 0;
}

/* May the two have been given one object: by one name, or by two names when
 * neither is the only one that its object has? */
static bool senders_share(Ctx *c, Sender *a, Sender *b) {
    if (a->sym == b->sym) return true;
    const Iron_Type *t = node_type(a->arg), *u = node_type(b->arg);
    if (!leads_to_object(t, object_of_handle(b->arg)) && !leads_to_object(u, object_of_handle(a->arg))) return false;
    return !sender_sole(c, a) && !sender_sole(c, b);
}

static void check_sent_twice(Ctx *c) {
    if (!c->runs || !c->fn || !c->fn->decl) return;
    Senders k = { c, NULL, 0 };
    Iron_Visitor v = { &k, senders_visit, senders_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    for (ptrdiff_t i = 0; i < arrlen(k.found); i++) {
        Sender *x = &k.found[i];
        bool asked = x->repeats;
        for (ptrdiff_t j = 0; !asked && j < arrlen(k.found); j++) asked = j != i && senders_share(c, x, &k.found[j]);
        if (!asked) continue;
        Iron_Node **after = NULL;
        const Iron_Node *twice = NULL;
        const char *other = NULL;
        bool again = false;
        Window w = { .c = c, .start = x->made, .beside = &after, .stored = true, .own = x->sym, .rebinds = true, .again = &again };
        (void)run_window(w, NULL);
        if (again) twice = x->arg;
        for (ptrdiff_t j = 0; !twice && j < arrlen(k.found); j++)
            if (j != i && senders_share(c, x, &k.found[j]) && (k.found[j].made == x->made ? j > i : in_nodes(after, k.found[j].made))) {
                twice = k.found[j].arg;
                if (k.found[j].sym != x->sym) other = k.found[j].sym->name;
            }
        arrfree(after);
        if (!twice || !report_once(c, twice)) continue;
        char msg[480], help[320];
        const char *type = type_name_of(object_of_handle(x->arg)), *name = x->sym->name ? x->sym->name : "?";
        if (other)
            snprintf(msg, sizeof(msg), "`%s` and `%s` may be one object, and two values are given it whose `drop` blocks send it on a "
                     "channel: two threads may take the one `shared %s`, and both write it", name, other, type);
        else
            snprintf(msg, sizeof(msg), "`%s` is given to two values whose `drop` blocks send it on a channel: two threads may "
                 "take the one `shared %s`, and both write it", name, type);
        snprintf(help, sizeof(help), "give each value an object of its own, or share it as `Mutex[%s]`", type);
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, twice->span, msg,
                                      twice == x->arg ? "given here on every turn" : "given here a second time", x->arg->span,
                                      twice == x->arg ? NULL : "given here first", help);
        break;
    }
    arrfree(k.found);
}

/* `f(ch, xs)`, with one object in `xs` twice, where a loop of `f`, or of a
 * function that `f` gives the list to, sends an element on each turn. */
typedef struct {
    Ctx *c;
    const Iron_Node *decl;
    const Iron_SentGiven *given;   /* stb_ds */
    int depth;
    bool twice;
} GivenList;

enum { GIVEN_DEPTH = 6 };
static bool given_twice(Ctx *c, const Iron_Node *in, const Iron_SentGiven *known, const Iron_Node *call, int depth);

/* May the channel be one that the function made for itself? */
static bool made_here(const Iron_Node *ch) {
    const Iron_Symbol *of = root_symbol(ch);
    const Iron_Node *d = of ? of->decl_node : NULL;
    return !d || (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) ||
           (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global) || d->kind == IRON_NODE_FOR || d->kind == IRON_NODE_PATTERN;
}

static bool given_list_visit(Iron_Visitor *v, Iron_Node *n) {
    GivenList *g = v->ctx;
    if (g->twice) return false;
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    if (mc && mc->method && iron_channel_sends(mc->method) && mc->arg_count > 0 && is_named_object(node_type(mc->object), "Channel")) {
        if (!made_here(mc->object)) g->twice = ask_turns(g->c, g->decl, n, mc->args[0], g->given, NULL).surely;
    } else if (call_node(n)) {
        const Iron_Node *d = iron_borrow_call_target(g->c->summaries, n);
        bool own = false;
        StartArgs a = start_args(n);
        for (int i = 0; i < a.count; i++) own |= a.args[i] && is_named_object(referred_type(node_type(a.args[i])), "Channel") && made_here(a.args[i]);
        const Iron_BorrowSummary *s = d && !own && !dispatched(g->c, n) ? iron_borrow_summary_of(g->c->summaries, d) : NULL;
        for (int slot = 0; s && !g->twice && slot < s->param_count; slot++) {
            const Iron_Node *x = s->params[slot].sends ? arg_of_slot(g->c, n, slot) : NULL;
            if (x && object_of_handle(x)) g->twice = ask_turns(g->c, g->decl, n, x, g->given, NULL).surely;
        }
        if (s && !g->twice) g->twice = given_twice(g->c, g->decl, g->given, n, g->depth + 1);
    }
    return !g->twice;
}

/* Is a list that `call`, in the body of `in`, gives one that has an object twice,
 * both of which are then sent? `known`: what `in` was given itself. */
static bool given_twice(Ctx *c, const Iron_Node *in, const Iron_SentGiven *known, const Iron_Node *call, int depth) {
    Iron_SentCall to;
    if (depth > GIVEN_DEPTH || !sent_call(c, call, &to)) return false;
    bool lists = false;
    for (int k = 0; k < to.count; k++) {
        const Iron_Type *t = to.args[k] ? node_type(to.args[k]) : NULL;
        lists |= t && t->kind == IRON_TYPE_ARRAY && object_of_type(t->array.elem);
    }
    if (!lists) return false;
    /* What the call gives, as far as it is known here. */
    Iron_SentGiven *given = NULL;
    bool twice = false;
    for (int k = 0; k < to.count; k++) {
        const Iron_Type *t = to.args[k] ? node_type(to.args[k]) : NULL;
        if (!t || (t->kind != IRON_TYPE_INT && t->kind != IRON_TYPE_BOOL && !(t->kind == IRON_TYPE_ARRAY && object_of_type(t->array.elem)))) continue;
        Iron_SentGiven value;
        (void)ask_turns(c, in, call, to.args[k], known, &value);
        value.param = to.params[k];
        for (ptrdiff_t a = 0; a < arrlen(value.objects); a++)
            for (ptrdiff_t b = 0; !twice && value.objects[a] >= 0 && b < a; b++) twice = value.objects[a] == value.objects[b];
        arrput(given, value);
    }
    GivenList g = { c, to.decl, given, depth, false };
    if (twice) {
        Iron_Visitor v = { &g, given_list_visit, NULL };
        iron_ast_walk((Iron_Node *)to.decl, &v);
    }
    for (ptrdiff_t k = 0; k < arrlen(given); k++) arrfree(given[k].objects);
    arrfree(given);
    return g.twice;
}

static bool check_given_list(Ctx *c, const Iron_Node *call, const Iron_Node *arg, const CallSend *by) {
    const Iron_Type *t = node_type(arg);
    if (!by->callee || by->slot < 0 || !t || t->kind != IRON_TYPE_ARRAY) return false;
    if (!given_twice(c, c->fn->decl, NULL, call, 0)) return false;
    if (!report_once(c, arg)) return true;
    char msg[480], callee[160], place[160];
    snprintf(msg, sizeof(msg), "`%s` has one object more than once, and `%s` sends an element of it on a channel each time: two threads may take the "
             "one object, and both write it", place_label(arg, place, sizeof(place)), callee_label(by->callee, callee, sizeof(callee)));
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, arg->span, msg, "given here", none, NULL,
                                  "give the list an object of its own for each element, or keep what the threads share in a `Mutex`");
    return true;
}

typedef struct { Ctx *c; const Iron_Node *decl; } Refills;

/* `arg`, sent by the statement or the call `send` on a channel that another
 * thread may have. `by`: what the call says of it, NULL for `ch.send(arg)`. */
static void check_sent_value(Ctx *c, const Iron_Node *send, const Iron_Node *arg, const CallSend *by, const Iron_SentTurns *turns) {
    Iron_ThreadPart part;
    char why[320], msg[480];
    bool bad_type = iron_thread_unsafe_type(((const Iron_ExprNode *)arg)->resolved_type, false, false, &part);
    if (bad_type && hidden_func_itself(((const Iron_ExprNode *)arg)->resolved_type, &part)) {
        bad_type = false;
        const Iron_Symbol *given = arg->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)arg)->resolved_sym : NULL;
        if (given && given->decl_node && given->decl_node->kind == IRON_NODE_PARAM) return;
    }
    if (!bad_type && (by || !iron_thread_unsafe_value(arg, false, c->arena, why, sizeof(why)))) return;
    const Iron_Node *later = NULL;
    /* (What no thread may be given is an error of the function that sends it.) */
    if (by && part.kind != IRON_THREAD_PART_RC && part.kind != IRON_THREAD_PART_WEAK) return;
    if (part.kind == IRON_THREAD_PART_RC || part.kind == IRON_THREAD_PART_WEAK) {
        const Iron_Symbol *sym =
            arg->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)arg)->resolved_sym : NULL;
        if (!sym || sym->sym_kind != IRON_SYM_VARIABLE || (by && (by->returned || sends_a_part(c, arg, by->channel)))) {
            const Iron_MethodCallExpr *in_place = by || send->kind != IRON_NODE_METHOD_CALL ? NULL : (const Iron_MethodCallExpr *)send;
            if ((!in_place || !channel_stays_here(c, in_place->object)) && check_sent_every_turn(c, send, arg, by, turns)) return;
            if (by && !by->returned && check_given_list(c, send, arg, by)) return;
            /* (What is left in it is its own, whatever else is of that type.) */
            const Iron_Node **names = NULL;
            bool known = sym && by && !by->returned && sent_by_names(c, send, arg, by->channel, &names);
            if (known && check_sent_holders(c, send, arg, by, sym)) known = false;
            else check_sent_from(c, send, arg, by, known, names);
            arrfree(names);
            return;
        }
        c->also = aliases_of(c, sym);
        const Iron_Node **names = NULL;
        bool known = by && sent_by_names(c, send, arg, by->channel, &names);
        bool renews = known || binding_renews(c, sym, send) || binding_received(c, sym, send);
        later = window(c, NULL, send, sym, false, renews).found;
        if (!later && !known && object_of_handle(arg)) {
            /* Another local that may hold the object: whoever takes the
             * handle may write it, so any access through one is a race. */
            Window w = { .c = c, .start = send, .sym = sym, .local_handles = true,
                         .task_writes = true, .renews = renews };
            later = run_window(w, NULL).found;
        }
        arrfree(c->also);
        c->also = NULL;
        if (!later) {
            /* What the turns are known to give a local: two that lead to one. */
            const Iron_MethodCallExpr *in_place = by || send->kind != IRON_NODE_METHOD_CALL ? NULL : (const Iron_MethodCallExpr *)send;
            if (!((turns->same_object || turns->same_part) && (!in_place || !channel_stays_here(c, in_place->object)) &&
                  check_sent_every_turn(c, send, arg, by, turns)))
                check_sent_from(c, send, arg, by, known, names);
            arrfree(names);
            return;
        }
        arrfree(names);
    }
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    part.writable_field = NULL;
    if (bad_type) iron_describe_thread_part(c->arena, &part, why, sizeof(why));
    char name[160];
    if (by) snprintf(msg, sizeof(msg), "the value that `%s` sends on a channel cannot cross threads: %s",
                     callee_label(by->callee, name, sizeof(name)), why);
    else snprintf(msg, sizeof(msg), "the value sent on this channel cannot cross threads: %s", why);
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE,
                                  arg->span, msg, NULL, later ? later->span : none,
                                  later ? use_label(c, later,
                                                    ((const Iron_Ident *)arg)->resolved_sym,
                                                    "used again here, after it was sent",
                                                    "after it was sent")
                                        : NULL,
                                  part_hint(&part));
}

static bool refill_visit(Iron_Visitor *v, Iron_Node *n) {
    Refills *k = v->ctx;
    const Iron_AssignStmt *a = n->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)n : NULL;
    if (a && a->op == IRON_TOK_ASSIGN && a->target && a->target->kind == IRON_NODE_IDENT && iron_flow_ident_binding(a->target).decl == k->decl)
        hmput(k->c->refills_sent, a->target, true);
    return true;
}

/* Is the `var` that is sent given only new objects, each of which it alone has?
 * Then what is in it after such an assignment was not sent. */
static bool sent_is_refilled(Ctx *c, const Iron_Node *send, const Iron_Node *arg) {
    const Iron_Node *d = arg->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(arg).decl : NULL;
    if (!d || d->kind != IRON_NODE_VAR_DECL || ((const Iron_VarDecl *)d)->is_global || !((const Iron_VarDecl *)d)->init ||
        !fresh_in(c, ((const Iron_VarDecl *)d)->init, 0, true))
        return false;
    Refills r = { c, d };
    Iron_Visitor rv = { &r, refill_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &rv);
    if (!hmlen(c->refills_sent)) return false;
    Confine k = { .c = c, .decl = d, .start = send, .sends = true, .by_callees = true, .deep = true, .only_new = true };
    Iron_Visitor v = { &k, confine_visit, confine_post };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    arrfree(k.parents);
    arrfree(k.closures);
    return k.homed && !k.escapes;
}

/* `proc(ch, a.recv())`, where `proc` uses what it is given and sends it on:
 * whoever sent it is held to the rule, so each turn has another object
 * (binding_received, for one with no name). */
static bool received_and_sent(Ctx *c, const Iron_Node *send, const Iron_Node *arg, const CallSend *by) {
    const Iron_MethodCallExpr *mc = by && !by->returned && arg->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)arg : NULL;
    return mc && mc->object && mc->method && iron_channel_receives(mc->method) && is_named_object(node_type(mc->object), "Channel") &&
           !channel_stays_local(c, mc->object) && !channel_stays_here(c, mc->object) && only_sent(c, send, arg);
}

static void check_sent(Ctx *c, const Iron_Node *send, const Iron_Node *arg, const CallSend *by) {
    Iron_SentTurns turns = turns_of(c, send, arg);
    if (received_and_sent(c, send, arg, by)) turns.apart = true;
    c->refilled_send = sent_is_refilled(c, send, arg) ? send : NULL;
    if (by && sends_a_part(c, arg, by->channel)) turns.apart &= turns.once;
    c->apart_send = turns.apart ? send : NULL;
    c->apart_arg = turns.apart ? arg : NULL;
    check_sent_value(c, send, arg, by, &turns);
    c->apart_send = c->apart_arg = c->refilled_send = NULL;
    hmfree(c->refills_sent);
}

static void check_send(Ctx *c, const Iron_MethodCallExpr *mc) {
    const Iron_Type *recv = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (!is_named_object(recv, "Channel") || !mc->method || !iron_channel_sends(mc->method) ||
        mc->arg_count < 1 || !mc->args[0] || channel_stays_local(c, mc->object))
        return;
    check_sent(c, (const Iron_Node *)mc, mc->args[0], NULL);
}

static const char *callee_label(const Iron_Node *d, char *buf, size_t n);

/* The same of what the function that is called, or the block that runs, sends.
 * A value whose block sends it has ended: its parts have other names. */
static void check_send_call(Ctx *c, const Iron_Node *n) {
    bool block = iron_borrow_run_block(n) != NULL;
    CallSend *sends = NULL;
    call_sends(c, n, &sends);
    for (ptrdiff_t i = 0; i < arrlen(sends); i++) {
        const Iron_Node *arg = sends[i].value;
        bool again = arg->kind != IRON_NODE_IDENT && !sends[i].returned && fresh_in(c, arg, 0, true);
        for (ptrdiff_t j = 0; !again && j < i; j++) again = sends[j].value == arg && !channel_stays_here(c, sends[j].channel);
        if (again || channel_stays_here(c, sends[i].channel)) continue;
        if (!block) check_sent(c, n, arg, &sends[i]);
        else if (!reached_privately(c, arg, NULL)) {
            const Iron_Node **names = NULL;
            bool known = sent_by_names(c, n, arg, sends[i].channel, &names);
            check_sent_from(c, n, arg, &sends[i], known, names);
            arrfree(names);
        }
    }
    arrsetlen(sends, 0);
    global_sends_of(c, n, &sends);
    for (ptrdiff_t i = 0; i < arrlen(sends); i++)
        if (!channel_stays_here(c, sends[i].channel) && check_sent_holders(c, n, NULL, &sends[i], NULL)) break;
    arrfree(sends);
}

/* "`Type.method`" or "`func`", for a message. */
static const char *callee_label(const Iron_Node *d, char *buf, size_t n) {
    if (d->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)d)->type_name)
        snprintf(buf, n, "%s.%s", ((const Iron_MethodDecl *)d)->type_name,
                 decl_name(d) ? decl_name(d) : "?");
    else
        snprintf(buf, n, "%s", decl_name(d) ? decl_name(d) : "?");
    return buf;
}

/* A call made by a task. The callee's summary lists the globals it may
 * write and may read, itself or through what it calls: a written one is
 * reported as a write by the task is, and a read one when some function
 * writes it, with the function that touches it. A declared summary that
 * says only that globals are written (`globals(w)`) is reported without a
 * name; one that says only that some are read is not, since nothing says
 * they are ever written. A global a library's stub names has no
 * declaration and no body in the program: a read of it is reported as
 * one of a written global. */
static bool is_task(const Iron_Node *n);
static void check_callee_globals(Ctx *c, const Iron_Node *call, const Iron_Node *callee,
                                 bool block);
static void turn_callee(Ctx *c, const Iron_Node *call, const Iron_Node *callee,
                        const Iron_BorrowSummary *s, const char *who, const char *act,
                        const char *name, const char *here);
static void turn_ident(Ctx *c, const Iron_Node *node);

static void check_call_globals(Ctx *c, const Iron_Node *call) {
    check_callee_globals(c, call, iron_borrow_call_target(c->summaries, call), false);
}

/* The `drop` and `copy` blocks a value may run where the task copies,
 * replaces or ends it, and those of what the task captures (copied where
 * it is started, ended by the task): calls the compiler inserts, which the
 * task makes (#1755). */
static void check_block_globals(Ctx *c, const Iron_Node *node) {
    const Iron_Node **blocks = NULL;
    iron_borrow_blocks_at(node, c->block_reads, &blocks);
    for (int i = 0; i < (int)arrlen(blocks); i++) {
        bool again = false;
        for (int k = 0; k < i && !again; k++) again = blocks[k] == blocks[i];
        if (!again && blocks[i] != c->fn->decl) check_callee_globals(c, node, blocks[i], true);
    }
    arrfree(blocks);
}

/* A function value the task runs that nothing here shows the function of
 * (#1763): one read from a `var`, a field, a list element or a global, the
 * result of a call, a parameter of a lambda, a parameter of the function
 * around the task. What it does to globals is not known where the task
 * is, so the task may run it only when its type is `threadsafe func`,
 * which is checked where the value is made. The same for one the task
 * hands to a callee that calls it. */
static const char *value_label(const Iron_Node *e, bool field_call, char *buf, size_t n) {
    if (e->kind == IRON_NODE_IDENT)
        snprintf(buf, n, "`%s`", ((const Iron_Ident *)e)->name);
    else if (e->kind == IRON_NODE_FIELD_ACCESS)
        snprintf(buf, n, "the field `%s`", ((const Iron_FieldAccess *)e)->field);
    else if (field_call)        /* `h.f()`: the call itself stands for the field */
        snprintf(buf, n, "the field `%s`", ((const Iron_MethodCallExpr *)e)->method);
    else if (e->kind == IRON_NODE_INDEX)
        snprintf(buf, n, "an element of a collection");
    else if (e->kind == IRON_NODE_CALL || e->kind == IRON_NODE_METHOD_CALL)
        snprintf(buf, n, "the result of a call");
    else
        snprintf(buf, n, "a function value");
    return buf;
}

#define UNFOLLOWED_HELP                                                              \
    "give the value the type `threadsafe func`, which is checked where the value "   \
    "is made, or call a function by its name"

/* What the task does is done by the turns of a parallel `for`, itself or
 * in a task a turn starts, and nothing keeps two turns apart. */
static bool in_turns(const Ctx *c) {
    for (ptrdiff_t i = 0; i < arrlen(c->tasks); i++)
        if (c->tasks[i]->kind == IRON_NODE_FOR && !iron_parallel_for_one_turn_at_a_time(c->tasks[i]))
            return true;
    return false;
}

/* A call by the turns of a function held in a field is an error of every
 * build (#2437): two turns run the function at once, and nothing in the
 * program's text says that it may be. One that the checked modes have
 * reported for a task of another kind becomes one of every build. */
static bool turn_field_report(Ctx *c, const Iron_Node *key, Iron_Span span) {
    if (hmgeti(c->turn_reported, key) >= 0) return false;
    hmput(c->turn_reported, key, 1);
    if (report_once(c, key)) return true;
    return !iron_borrow_violation_promote(c->fn, IRON_ERR_BORROW_GLOBAL_RACE, span);
}

static void check_unfollowed_call(Ctx *c, const Iron_Node *call) {
    const Iron_Node *what = NULL;
    if (!iron_borrow_call_unfollowed(c->summaries, call, NULL, &what) || !what) return;
    /* The function it runs is not in view: it may take a lock. */
    if (c->turn) {
        c->turn->ordered = true;
        return;
    }
    const Iron_Node *field = NULL;
    bool every_build = in_turns(c) &&
                       iron_borrow_call_unfollowed_field(c->summaries, call, NULL, c->fn->decl, &field);
    if (every_build) what = field;
    if (!(every_build ? turn_field_report(c, what, what->span) : report_once(c, what))) return;
    const Iron_Node *task = c->tasks[arrlen(c->tasks) - 1];
    char who[160], name[200], msg[640];
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    task_name(task, who, sizeof(who));
    value_label(what, what == call && call->kind == IRON_NODE_METHOD_CALL, name, sizeof(name));
    bool callee = what == call ||
                  (call->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)call)->callee == what);
    snprintf(msg, sizeof(msg),
             "%s %s %s, a function value that is not `threadsafe`%s: the function it holds is "
             "not in view here, and it may use a global without a lock",
             who, callee ? "calls" : "gives", name, callee ? "" : ", to a callee that may call it");
    (every_build ? iron_borrow_violation_always : iron_borrow_violation_labeled)(
        c->fn, c->arena, c->diags, IRON_ERR_BORROW_GLOBAL_RACE, what->span, msg,
        in_promise(c) ? (callee ? "called here" : "given here")
        : callee ? "called by the task here" : "given by the task here",
        none, NULL, UNFOLLOWED_HELP);
}

/* `block`: `callee` is a `drop` or `copy` block that a value at `call` may
 * run, not a function the task calls there. */
static void check_callee_globals(Ctx *c, const Iron_Node *call, const Iron_Node *callee,
                                 bool block) {
    const Iron_BorrowSummary *s = callee ? iron_borrow_summary_of(c->summaries, callee) : NULL;
    if (!s) {
        if (c->turn && callee) c->turn->ordered = true;
        return;
    }
    const Iron_Node *task = c->tasks[arrlen(c->tasks) - 1];
    char who[160], name[200], act[280], in[240], msg[640], related[240];
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    task_name(task, who, sizeof(who));
    callee_label(callee, name, sizeof(name));
    /* The value made a `threadsafe func` is this function itself. */
    bool promised = in_promise(c) && call == task && !block;
    const char *here = promised ? "made a `threadsafe func` here"
                       : !block ? (in_promise(c) ? "called here" : "called by the task here")
                       : is_task(call) ? "a value the task captures runs it: the task has its own copy, and ends it"
                       : in_promise(c) && call->kind == IRON_NODE_LAMBDA
                           ? "a value the closure captures runs it, on the thread that copies or ends the closure"
                       : in_promise(c) ? "a value that runs it is copied, replaced or ended here"
                                       : "a value that runs it is copied, replaced or ended by the task here";
    if (block && callee->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)callee;
        snprintf(act, sizeof(act), "runs the `%s` block of `%s`", md->is_copy ? "copy" : "drop",
                 md->type_name ? md->type_name : "?");
    } else if (block) {
        snprintf(act, sizeof(act), "runs a `drop` or `copy` block of a library");
    } else if (promised) {
        snprintf(act, sizeof(act), "is `%s`", name);
    } else {
        snprintf(act, sizeof(act), "calls `%s`", name);
    }

    if (c->turn) {
        turn_callee(c, call, callee, s, who, act, name, here);
        return;
    }

    /* A function that must run on the main thread: a task never is it. A
     * lambda the task builds may be run by the main thread later. */
    if (s->main_thread && c->only_named == 0 &&
        c->lambdas == c->task_lambdas[arrlen(c->task_lambdas) - 1] && report_once(c, callee)) {
        in[0] = '\0';
        if (strcmp(s->main_thread, name) != 0)
            snprintf(in, sizeof(in), " (it calls `%s`)", s->main_thread);
        snprintf(msg, sizeof(msg), "%s %s, which must run on the main thread%s", who, act, in);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_GLOBAL_RACE, call->span, msg,
            here, s->declared ? s->hint_span : none,
            s->declared ? "its summary says so" : NULL,
            "make the call from the main thread, and give the task only the work that does "
            "not need it");
    }

    /* A callee that runs a function value nothing shows the function of:
     * the task runs it (#1763). */
    /* A block only where the type of the value says that it runs it: a
     * function value may hide any value, and a program is not refused in
     * every build for what one may hold. */
    bool every_build = s->unfollowed_field && in_turns(c) &&
                       (!block || iron_borrow_block_shown(call, callee));
    const char *runner = every_build ? s->unfollowed_field : s->unfollowed_call;
    if (runner && (every_build ? turn_field_report(c, callee, call->span) : report_once(c, callee))) {
        in[0] = '\0';
        if (strcmp(runner, name) != 0) snprintf(in, sizeof(in), " (in `%s`)", runner);
        snprintf(msg, sizeof(msg),
                 "%s %s, which calls a function value that is not `threadsafe`%s: the function "
                 "it holds is not in view there, and it may use a global without a lock",
                 who, act, in);
        (every_build ? iron_borrow_violation_always : iron_borrow_violation_labeled)(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_GLOBAL_RACE, call->span, msg, here,
            s->declared ? s->hint_span : none, s->declared ? "its summary says so" : NULL,
            UNFOLLOWED_HELP);
    }

    for (int turn = 0; turn < 3; turn++) {
        int pass = turn == 0 ? 0 : turn == 1 ? 2 : 1; /* the writes first */
        bool is_write = pass != 1;
        const Iron_BorrowGlobal *set = summary_globals(s, pass);
        int count = summary_global_count(s, pass);
        for (int i = 0; i < count; i++) {
            const Iron_BorrowGlobal *g = &set[i];
            if (pass == 2 && summary_writes_too(s, g)) continue;
            if (g->decl && global_is_guarded(g->decl, g->name)) continue;
            const Iron_Node *key = g->decl ? global_key(g->decl, g->name) : NULL;
            const GlobalWrite *w = NULL;
            if (key) {
                build_written(c);
                ptrdiff_t at = hmgeti(c->written, key);
                if (at >= 0) w = &c->written[at].value;
            }
            if (!is_write && g->decl) {
                char via[280], why[8];
                snprintf(via, sizeof(via), "%s, which reads", act);
                if (global_hides(c, g->decl, g->name, why, sizeof(why))) {
                    if (report_once(c, key))
                        report_hidden_global(c, g->decl, g->name, call->span, who, via);
                    continue;
                }
            }
            /* A read matters when the global is written at all. One with
             * no declaration is a library's, named by its stub: the
             * program sees none of the library's bodies, so nothing here
             * says it is never written, and the library lists a global
             * as read only when something can be written through it (a
             * `var`, or a `val` of anything but a number, a `Bool` or a
             * `String`). It counts as written (#1721). */
            bool far = !g->decl;
            if (!is_write && !w && !far) continue;
            if (key && !report_once(c, key)) continue;
            if (!g->decl && !report_once(c, callee)) continue;
            in[0] = '\0';
            if (g->in && strcmp(g->in, name) != 0)
                snprintf(in, sizeof(in), " (in `%s`)", g->in);
            snprintf(msg, sizeof(msg), "%s %s, which %s the global `%s`%s%s", who, act,
                     is_write ? "writes" : "reads", g->name, in,
                     is_write ? " without a lock"
                     : w ? ", which is written without a lock"
                         : ", which its library may write without a lock");
            if (w)
                snprintf(related, sizeof(related), "written here%s%s%s",
                         w->writer ? ", in `" : "", w->writer ? w->writer : "",
                         w->writer ? "`" : "");
            iron_borrow_violation_labeled(
                c->fn, c->arena, c->diags, IRON_ERR_BORROW_GLOBAL_RACE, call->span, msg,
                here, w ? w->span : none, w ? related : NULL,
                is_write ? "keep it in a `Mutex` or an atomic, or send the value on a `Channel`"
                : in_promise(c) ? READ_HELP_PROMISE : READ_HELP_TASK);
        }
    }

    if (!s->writes_globals || !report_once(c, callee)) return;
    snprintf(msg, sizeof(msg), "%s %s, which writes mutable globals without a lock", who, act);
    iron_borrow_violation_labeled(
        c->fn, c->arena, c->diags, IRON_ERR_BORROW_GLOBAL_RACE, call->span, msg, NULL,
        s->hint_span, s->declared ? "its summary says so" : NULL,
        "call it from one thread only, or guard what it writes with a `Mutex`");
}

/* ── Walk ────────────────────────────────────────────────────────────────── */

static bool is_task(const Iron_Node *n) {
    return n->kind == IRON_NODE_SPAWN ||
           (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel);
}


static bool bound_globals_visit(Iron_Visitor *v, Iron_Node *node);

/* A function value the task names (#1763). Naming a function is taken as
 * calling it for the globals it touches, as a summary takes it (#1756):
 * `run(bump)`, and `val f = bump` then `f()`. A `val` of the function
 * around the task that is bound to a named function is that function, and
 * one bound to a lambda written outside the task is that lambda, whose
 * body the task then runs: it is read as the task's own. A lambda written
 * in the task is read where it is. `called`: the name is what a call in
 * the task calls, so the function runs on the task's thread; one that is
 * only named may be handed to the main thread, as a lambda the task only
 * builds may. */
static void task_function_value(Ctx *c, Iron_Node *node, bool called) {
    const Iron_Symbol *sym = ((const Iron_Ident *)node)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || (d->kind != IRON_NODE_FUNC_DECL && d->kind != IRON_NODE_VAL_DECL)) return;
    const Iron_Node *fn = iron_borrow_function_value(node);
    if (!fn) return;
    if (fn->kind == IRON_NODE_FUNC_DECL) {
        if (!called) c->only_named++;
        check_callee_globals(c, node, fn, false);
        if (!called) c->only_named--;
        return;
    }
    if (fn->kind != IRON_NODE_LAMBDA || !((const Iron_LambdaExpr *)fn)->body) return;
    ptrdiff_t at = hmgeti(c->lambda_task, fn);
    if (at >= 0 && c->lambda_task[at].value == c->tasks[arrlen(c->tasks) - 1]) return;
    for (int i = 0; i < (int)arrlen(c->bound_active); i++)
        if (c->bound_active[i] == fn) return;
    /* Read once for a task: again only when it was read as named and is
     * now called. Inside a reading that is only named, so is this one. */
    const Iron_Node *task = c->tasks[arrlen(c->tasks) - 1];
    called = called && c->only_named == 0;
    for (int i = 0; i < (int)arrlen(c->bound_done); i++)
        if (c->bound_done[i].lambda == fn && c->bound_done[i].task == task &&
            (c->bound_done[i].called || !called))
            return;
    struct BoundDone done = { fn, task, called };
    arrput(c->bound_done, done);
    arrput(c->bound_active, fn);
    if (!called) c->only_named++;
    Iron_Visitor v = { c, bound_globals_visit, NULL };
    iron_ast_walk(((const Iron_LambdaExpr *)fn)->body, &v);
    if (!called) c->only_named--;
    (void)arrpop(c->bound_active);
}

/* What a node in a task does to globals: the blocks its value runs, the
 * call it makes, the global or the function it names, and what it writes. */
static void task_node_globals(Ctx *c, Iron_Node *node) {
    if (c->blocks && !is_task(node)) check_block_globals(c, node);
    switch ((int)node->kind) {
        case IRON_NODE_CALL: {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)node;
            if (!ce->desugared && ce->callee && ce->callee->kind == IRON_NODE_IDENT)
                hmput(c->called_idents, (const Iron_Node *)ce->callee, 1);
            check_call_globals(c, node);
            check_unfollowed_call(c, node);
            break;
        }
        case IRON_NODE_METHOD_CALL:
            /* No one method: the one that runs is not in view. */
            if (c->turn && !iron_borrow_call_target(c->summaries, node)) {
                const Iron_Node *recv = ((const Iron_MethodCallExpr *)node)->object;
                const Iron_Type *rt = recv ? ((const Iron_ExprNode *)recv)->resolved_type : NULL;
                while (rt && rt->kind == IRON_TYPE_NULLABLE) rt = rt->nullable.inner;
                if (!rt || rt->kind == IRON_TYPE_INTERFACE || rt->kind == IRON_TYPE_GENERIC_PARAM)
                    c->turn->ordered = true;
            }
            check_call_globals(c, node);
            check_unfollowed_call(c, node);
            break;
        case IRON_NODE_CONSTRUCT:
            check_call_globals(c, node);
            check_unfollowed_call(c, node);
            break;
        case IRON_NODE_IDENT: {
            if (hmgeti(c->seen_idents, node) >= 0) break;
            const Iron_Node *g = global_of((const Iron_Ident *)node);
            if (g) report_global(c, g, ((const Iron_Ident *)node)->name, node->span, false);
            else {
                if (c->turn) turn_ident(c, node);
                task_function_value(c, node, hmgeti(c->called_idents, node) >= 0);
            }
            break;
        }
        default:
            break;
    }
    /* A write names its root once: as a write, not again as a read. */
    Writes writes = writes_of(NULL, c->summaries, node);
    const Iron_Node *place;
    while ((place = next_write(&writes))) {
        const Iron_Ident *root = place_root(place);
        const Iron_Node *g = root ? global_of(root) : NULL;
        if (!g) continue;
        hmput(c->seen_idents, (const Iron_Node *)root, 1);
        report_global(c, g, root->name, node->span, true);
    }
    /* One under another name is the task's as `g.v = 3` is. Each turn of a
     * loop may write an object of its own that way. */
    const RenamedWrite *renamed = c->turn ? NULL : renamed_writes(c, node);
    for (ptrdiff_t i = 0; i < arrlen(renamed); i++)
        report_global(c, renamed[i].global, renamed[i].name, node->span, true);
}

/* The body of a lambda bound to a `val` outside the task that names it. */
static bool bound_globals_visit(Iron_Visitor *v, Iron_Node *node) {
    Ctx *c = (Ctx *)v->ctx;
    if (c->blocks) iron_borrow_blocks_note(c->summaries, node, &c->block_reads);
    task_node_globals(c, node);
    return true;
}

/* ── What the turns of a parallel `for` do to globals (#2325) ────────────── */

/* A statement of the body that writes a global is E0208 on every build,
 * and E0208 reads the body and no further. What a turn does to a global
 * through the code it runs is found by the rules above, which are errors
 * of the checked modes: they hold a task to more than two turns of one
 * loop can get wrong (a global written under a lock that is another
 * global, a read of a global that is written at another time). Between
 * two turns the following is a race whatever the rest of the program
 * does, and an error on every build:
 *
 *   - a function a turn runs writes a global: one it calls or names, a
 *     `drop` or `copy` block of a value it copies or ends, a lambda bound
 *     outside the loop that it calls;
 *   - such a function reads a global whose own element the turn writes
 *     (`G[i] = peek()`, manual 7.4): the element it reads may be the one
 *     another turn is writing.
 *
 * Unless a lock could order the turns. Nothing here follows which lock is
 * held where, so any way to one keeps the loop with the checked modes:
 * the body, or a function it runs, names a global that is or may hold a
 * lock, a channel or an atomic; it names a value from outside the loop
 * that may hold one (what the loop captured, the loop variable); it runs
 * a function that is not in view (a function value nothing shows the
 * function of, an `extern func`, a function of a library's stub, a
 * summary that was declared or is not complete). A lock a turn makes
 * orders nothing between two turns.
 *
 * The body is read as the task's is read, with the reports kept until its
 * end: they are made when no lock was met. */

/* Like type_inert, and through `shared` and `weak` handles: nothing in a
 * value of the type, or in an object it shares, is or hides a lock. */
static bool type_lock_free_in(Iron_MethodIndex *methods, const Iron_Type *t, const void ***seen,
                              int depth);

/* Every value of the interface `d` is an object of the program, and none of
 * them is or hides a lock. NULL `methods`: nothing is known of them. */
static bool iface_lock_free(Iron_MethodIndex *methods, const Iron_InterfaceDecl *d,
                            const void ***seen, int depth) {
    if (!methods || !d || !d->name || iron_stdlib_origin_classify(d->span.filename) != 0 ||
        iron_borrow_is_library_stub(d->span.filename))
        return false;
    for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
        if ((*seen)[i] == (const void *)d) return true;
    arrput(*seen, (const void *)d);
    int count = 0;
    Iron_ObjectDecl **impls = iron_method_index_implementors(methods, d->name, &count);
    for (int i = 0; i < count; i++) {
        const Iron_ObjectDecl *od = impls[i];
        /* (a `patch` names its object, whose fields are elsewhere) */
        if (!od || od->is_patch || od->extends_name || od->generic_param_count > 0 ||
            iron_borrow_is_library_stub(od->span.filename))
            return false;
        for (int f = 0; f < od->field_count; f++) {
            const Iron_Field *fd = (const Iron_Field *)od->fields[f];
            if (fd && !type_lock_free_in(methods, fd->resolved_type, seen, depth + 1)) return false;
        }
    }
    return count > 0;
}

static bool type_lock_free_in(Iron_MethodIndex *methods, const Iron_Type *t, const void ***seen,
                              int depth) {
    if (!t) return false;
    if (depth > 32) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_PTR: case IRON_TYPE_VIEW: case IRON_TYPE_FUNC:
        case IRON_TYPE_GENERIC_PARAM:
            return false;
        case IRON_TYPE_INTERFACE: return iface_lock_free(methods, t->interface.decl, seen, depth);
        case IRON_TYPE_RC:       return type_lock_free_in(methods, t->rc.inner, seen, depth + 1);
        case IRON_TYPE_WEAK_RC:  return type_lock_free_in(methods, t->weak_rc.inner, seen, depth + 1);
        case IRON_TYPE_NULLABLE: return type_lock_free_in(methods, t->nullable.inner, seen, depth + 1);
        case IRON_TYPE_ARRAY:    return type_lock_free_in(methods, t->array.elem, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (!type_lock_free_in(methods, t->tuple.elem_types[i], seen, depth + 1)) return false;
            return true;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return true;
            /* An enum that holds itself (a list, a tree): once is enough.
             * By the type, since a generic enum has one per instance. */
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)t) return true;
            arrput(*seen, (const void *)t);
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (!type_lock_free_in(methods, t->enu.variant_payload_types[v][k], seen, depth + 1))
                        return false;
            }
            return true;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || iron_sync_type(t)) return false;
            /* (its buffer is behind a raw pointer, and holds bytes) */
            if (is_named_object(t, "StringBuilder") && iron_stdlib_origin_classify(od->span.filename) == 1)
                return true;
            if (t->object.elem && !type_lock_free_in(methods, t->object.elem, seen, depth + 1)) return false;
            if (t->object.elem2 && !type_lock_free_in(methods, t->object.elem2, seen, depth + 1)) return false;
            for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
                if ((*seen)[i] == (const void *)od) return true;
            arrput(*seen, (const void *)od);
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && !type_lock_free_in(methods, f->resolved_type, seen, depth + 1)) return false;
            }
            return true;
        }
        default:
            return ((int)t->kind >= (int)IRON_TYPE_INT && (int)t->kind <= (int)IRON_TYPE_STRING) ||
                   t->kind == IRON_TYPE_SIMD || t->kind == IRON_TYPE_VOID || t->kind == IRON_TYPE_NULL;
    }
}

static bool type_lock_free(Ctx *c, const Iron_Type *t) {
    bool whole = iron_borrow_whole_program(c->program);
    if (whole && !c->methods)
        c->methods = iron_method_index_new(c->program->decls, c->program->decl_count);
    const void **seen = NULL;
    bool ok = type_lock_free_in(whole ? c->methods : NULL, t, &seen, 0);
    arrfree(seen);
    return ok;
}

uint64_t iron_borrow_interface_locks_hash(Iron_Program *program) {
    uint64_t h = 0x6c6f636b;
    if (!iron_borrow_whole_program(program)) return h;
    Iron_MethodIndex *methods = NULL;
    for (int i = 0; i < program->decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_INTERFACE_DECL) continue;
        if (!methods) methods = iron_method_index_new(program->decls, program->decl_count);
        const void **seen = NULL;
        h = wh_str(h, ((const Iron_InterfaceDecl *)d)->name);
        h = wh_mix(h, iface_lock_free(methods, (const Iron_InterfaceDecl *)d, &seen, 0) ? 1 : 0);
        arrfree(seen);
    }
    iron_method_index_free(methods);
    return h;
}

static void turn_found(Ctx *c, const Iron_Node *key, Iron_Span span, const char *msg,
                       const char *label, Iron_Span related, const char *related_label,
                       const char *help) {
    for (ptrdiff_t i = 0; i < arrlen(c->turn->found); i++)
        if (c->turn->found[i].key == key) return;
    TurnFinding f = { key, span, related, iron_arena_strdup(c->arena, msg, strlen(msg)), label,
                      related_label ? iron_arena_strdup(c->arena, related_label,
                                                        strlen(related_label))
                                    : NULL,
                      help };
    arrput(c->turn->found, f);
}

#define TURN_OWN_HELP \
    "give the function the value it needs, or keep the list in a `Mutex`"

/* A global named in the reading: by a statement of the body, which is
 * E0208's to judge, or by a lambda bound outside the loop that a turn
 * runs, which E0208 does not read. */
static void turn_global(Ctx *c, const Iron_Node *g, const char *name, Iron_Span span,
                        bool is_write) {
    TurnPass *t = c->turn;
    if (!t->reach_only && !type_lock_free(c, global_type(g, name))) {
        t->ordered = true;
        return;
    }
    if (!arrlen(c->bound_active)) return;
    const Iron_Node *key = global_key(g, name);
    const Iron_Node *task = c->tasks[arrlen(c->tasks) - 1];
    char who[160], msg[400];
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    task_name(task, who, sizeof(who));
    if (is_write) {
        snprintf(msg, sizeof(msg), "%s writes the global `%s` without a lock", who, name);
        turn_found(c, key, span, msg, "written here", none, NULL,
                   "keep it in a `Mutex` or an atomic, or send the value on a `Channel`");
        return;
    }
    ptrdiff_t own = hmgeti(t->own, key);
    if (own < 0) return;
    snprintf(msg, sizeof(msg),
             "%s reads the global `%s` in a function it calls, and every turn writes its own "
             "element of `%s`: the element read may be the one another turn is writing",
             who, name, name);
    turn_found(c, key, span, msg, "read here", t->own[own].value,
               "a turn writes its own element here", TURN_OWN_HELP);
}

/* A name of the reading that is no global: a value from outside the loop
 * that may hold a lock, unless it is a function the reading follows. */
static void turn_ident(Ctx *c, const Iron_Node *node) {
    TurnPass *t = c->turn;
    const Iron_Symbol *sym = ((const Iron_Ident *)node)->resolved_sym;
    if (t->reach_only || !sym || sym->sym_kind == IRON_SYM_FUNCTION || sym->sym_kind == IRON_SYM_TYPE) return;
    Iron_FlowBinding b = iron_flow_ident_binding(node);
    /* Declared in the body: the turn's own. In a lambda bound outside,
     * every binding is from outside the loop. */
    if (b.decl && !arrlen(c->bound_active) && iron_flow_binding_index(t->inside, b) >= 0) return;
    const Iron_Type *type = ((const Iron_ExprNode *)node)->resolved_type;
    if (type_lock_free(c, type)) return;
    const Iron_Type *ft = type;
    while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
    if (ft && ft->kind == IRON_TYPE_FUNC) {
        const Iron_Node *fn = iron_borrow_function_value(node);
        if (fn && (fn->kind == IRON_NODE_FUNC_DECL ||
                   (fn->kind == IRON_NODE_LAMBDA && ((const Iron_LambdaExpr *)fn)->body)))
            return;
    }
    t->ordered = true;
}

/* A function a turn runs, by its summary. */
static void turn_callee(Ctx *c, const Iron_Node *call, const Iron_Node *callee,
                        const Iron_BorrowSummary *s, const char *who, const char *act,
                        const char *name, const char *here) {
    TurnPass *t = c->turn;
    /* A summary that was declared says what a library chose to say, and a
     * contract does not carry the facts below: only a function of the
     * standard library with no body is taken at its word. */
    bool stdlib = iron_stdlib_origin_is_stub_file(callee->span.filename);
    if (t->reach_only) {
        if (s->incomplete || s->runs_unknown || s->unfollowed_call || s->reads_globals ||
            s->writes_globals)
            t->ordered = true;
    } else if (s->incomplete || (s->declared && !stdlib) || iron_borrow_callee_foreign(s, callee) ||
        s->calls_foreign || s->touches_guarded || s->handle_lock || s->runs_unknown ||
        s->unfollowed_call || s->reads_globals || s->writes_globals) {
        t->ordered = true;
        return;
    }
    for (int pass = 0; pass < 3 && !t->ordered && !t->reach_only; pass++) {
        const Iron_BorrowGlobal *set = summary_globals(s, pass);
        int count = summary_global_count(s, pass);
        for (int i = 0; i < count; i++)
            if (!set[i].renamed && (!set[i].decl || !type_lock_free(c, global_type(set[i].decl, set[i].name)))) {
                t->ordered = true;
                return;
            }
    }
    char in[240], msg[800], related[240];
    for (int turn = 0; turn < 3; turn++) {
        int pass = turn == 0 ? 0 : turn == 1 ? 2 : 1; /* the writes first */
        bool is_write = pass != 1;
        const Iron_BorrowGlobal *set = summary_globals(s, pass);
        int count = summary_global_count(s, pass);
        for (int i = 0; i < count; i++) {
            const Iron_BorrowGlobal *g = &set[i];
            if (!g->decl || (pass == 2 && (g->renamed || summary_writes_too(s, g)))) continue;
            const Iron_Node *key = global_key(g->decl, g->name);
            in[0] = '\0';
            if (g->in && strcmp(g->in, name) != 0) snprintf(in, sizeof(in), " (in `%s`)", g->in);
            if (is_write) {
                build_written(c);
                ptrdiff_t at = hmgeti(c->written, key);
                const GlobalWrite *w = at >= 0 ? &c->written[at].value : NULL;
                Iron_Span none;
                memset(&none, 0, sizeof(none));
                snprintf(msg, sizeof(msg), "%s %s, which writes the global `%s`%s without a lock",
                         who, act, g->name, in);
                if (w)
                    snprintf(related, sizeof(related), "written here%s%s%s",
                             w->writer ? ", in `" : "", w->writer ? w->writer : "",
                             w->writer ? "`" : "");
                turn_found(c, key, call->span, msg, here, w ? w->span : none, w ? related : NULL,
                           "keep it in a `Mutex` or an atomic, or send the value on a `Channel`");
                continue;
            }
            ptrdiff_t own = hmgeti(t->own, key);
            if (own < 0) continue;
            snprintf(msg, sizeof(msg),
                     "%s %s, which reads the global `%s`%s, and every turn writes its own "
                     "element of `%s`: the element read may be the one another turn is writing",
                     who, act, g->name, in, g->name);
            turn_found(c, key, call->span, msg, here, t->own[own].value,
                       "a turn writes its own element here", TURN_OWN_HELP);
        }
    }
}

/* The globals whose own element a turn writes: `G[i] = v`, `i` the
 * variable of the loop over a range. */
static bool turn_own_visit(Iron_Visitor *v, Iron_Node *n) {
    TurnWrites *tw = v->ctx;
    Writes writes = writes_of(tw->c, tw->c->summaries, n);
    const Iron_Node *place;
    while ((place = next_write(&writes))) {
        const Iron_Ident *root = place_root(place);
        const Iron_Node *g = root ? global_of(root) : NULL;
        if (!g || !turn_own_element(tw, place)) continue;
        if (tw->c->turn->reach_only && (library_var(g) || !type_inert(global_type(g, root->name))))
            continue;
        const Iron_Node *key = global_key(g, root->name);
        if (hmgeti(tw->c->turn->own, key) < 0) hmput(tw->c->turn->own, key, n->span);
    }
    return true;
}

static bool turn_globals_visit(Iron_Visitor *v, Iron_Node *node) {
    Ctx *c = (Ctx *)v->ctx;
    if (c->turn->ordered) return false;
    if (c->blocks) iron_borrow_blocks_note(c->summaries, node, &c->block_reads);
    if (node->kind == IRON_NODE_LAMBDA)
        hmput(c->lambda_task, (const Iron_Node *)node, (const Iron_Node *)c->tasks[arrlen(c->tasks) - 1]);
    task_node_globals(c, node);
    if (is_task(node)) {
        arrput(c->tasks, node);
        arrput(c->task_lambdas, c->lambdas);
        if (c->blocks) check_block_globals(c, node);
    }
    if (node->kind == IRON_NODE_LAMBDA) c->lambdas++;
    return true;
}

static void turn_globals_post(Iron_Visitor *v, Iron_Node *node) {
    Ctx *c = (Ctx *)v->ctx;
    if (is_task(node) && arrlen(c->tasks) && c->tasks[arrlen(c->tasks) - 1] == node) {
        (void)arrpop(c->tasks);
        (void)arrpop(c->task_lambdas);
    }
    if (node->kind == IRON_NODE_LAMBDA) c->lambdas--;
}

/* The body of the loop, read as the task's is, with what it finds kept in
 * the pass. */
static void turn_read(Ctx *c, Iron_Node *loop, TurnPass *tp) {
    const Iron_ForStmt *f = (const Iron_ForStmt *)loop;
    c->turn = tp;
    TurnWrites tw = { .c = c, .loop = f };
    Iron_Visitor ov = { &tw, turn_own_visit, NULL };
    iron_ast_walk(f->body, &ov);
    /* The reading keeps its own notes: the task's reading that follows
     * must find none of them made. */
    struct BoundDone *bound_done = c->bound_done;
    NodeSet *called = c->called_idents, *seen = c->seen_idents;
    const Iron_Node **bound_active = c->bound_active;
    int only_named = c->only_named;
    ptrdiff_t tasks = arrlen(c->tasks), task_lambdas = arrlen(c->task_lambdas);
    int lambdas = c->lambdas;
    c->bound_done = NULL;
    c->called_idents = NULL;
    c->seen_idents = NULL;
    c->bound_active = NULL;
    c->only_named = 0;
    arrput(c->tasks, loop);
    arrput(c->task_lambdas, c->lambdas);
    if (c->blocks) check_block_globals(c, loop);
    Iron_Visitor v = { c, turn_globals_visit, turn_globals_post };
    iron_ast_walk(f->body, &v);
    arrsetlen(c->tasks, tasks);
    arrsetlen(c->task_lambdas, task_lambdas);
    c->lambdas = lambdas;
    arrfree(c->bound_done);
    hmfree(c->called_idents);
    hmfree(c->seen_idents);
    arrfree(c->bound_active);
    c->bound_done = bound_done;
    c->called_idents = called;
    c->seen_idents = seen;
    c->bound_active = bound_active;
    c->only_named = only_named;
    c->turn = NULL;
}

static void turn_globals(Ctx *c, Iron_Node *loop) {
    const Iron_ForStmt *f = (const Iron_ForStmt *)loop;
    if (!f->body || c->turn) return;
    Iron_Arena scratch = iron_arena_create(4096);
    TurnPass tp = { .loop = loop, .inside = iron_flow_bindings(f->body, &scratch) };
    /* What the loop itself holds from outside: its captures are named in
     * the body, its variable may not be. */
    if (f->iterable && !turn_counts(f)) {
        const Iron_Type *over = ((const Iron_ExprNode *)f->iterable)->resolved_type;
        if (!type_lock_free(c, over)) tp.ordered = true;
    }
    for (int i = 0; i < f->pfor_capture_count && !tp.ordered; i++) {
        const Iron_CaptureEntry *cap = &f->pfor_captures[i];
        const Iron_Type *ft = cap->type;
        while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
        /* A function value is judged where the body names it. */
        if (ft && ft->kind == IRON_TYPE_FUNC) continue;
        if (!type_lock_free(c, cap->type)) tp.ordered = true;
    }
    if (!tp.ordered) turn_read(c, loop, &tp);
    for (ptrdiff_t i = 0; !tp.ordered && i < arrlen(tp.found); i++) {
        const TurnFinding *x = &tp.found[i];
        if (hmgeti(c->turn_reported, x->key) >= 0) continue;
        hmput(c->turn_reported, x->key, 1);
        /* The one report of this global: the task's reading makes none. */
        hmput(c->reported, x->key, 1);
        iron_borrow_violation_always(c->fn, c->arena, c->diags, IRON_ERR_BORROW_GLOBAL_RACE,
                                     x->span, x->msg, x->label, x->related, x->related_label,
                                     x->help);
    }
    arrfree(tp.found);
    hmfree(tp.own);
    iron_arena_free(&scratch);
}

/* ── The turn's own element of a global (#3284) ──────────────────────────── */

/* `G[i] = v` in a parallel `for` over a range, `i` its variable: no other
 * turn writes that element, and E0208 holds the body to using nothing of
 * the list that another turn may be writing, for a global as for a local
 * (check_turn_elements, concurrency.c, in every build). For a local that
 * is the whole rule. A global can be reached in three more ways, and the
 * loop is taken as one of a local when none of them is there:
 *
 *   - by code the turns run and E0208 does not read: a function, a `drop`
 *     or `copy` block, a lambda bound outside. The body is read as
 *     turn_globals reads it; anything found for the global, or any code
 *     that is not in view, and the loop is held to the task's rule;
 *   - by a task that names it, or a function a task runs that does. It is
 *     reported there: the write in the loop makes the global one that is
 *     written, and a function that has the loop is one that writes it, so
 *     the loop itself may not run in a task or in two at once;
 *   - by another name (collect_aliased), which such a report cannot see.
 *
 * What the elements hold must be plain: two elements of a list of handles
 * may share one object. */
static void own_element_globals(Ctx *c, Iron_Node *loop) {
    const Iron_ForStmt *f = (const Iron_ForStmt *)loop;
    if (!f->body || !turn_counts(f)) return;
    TurnPass tp = { .loop = loop, .reach_only = true };
    /* The own elements alone first: most loops write none of a global. */
    TurnWrites tw = { .c = c, .loop = f };
    Iron_Visitor ov = { &tw, turn_own_visit, NULL };
    c->turn = &tp;
    iron_ast_walk(f->body, &ov);
    c->turn = NULL;
    if (!hmlen(tp.own)) return;
    hmfree(tp.own);
    turn_read(c, loop, &tp);
    for (ptrdiff_t i = 0; !tp.ordered && i < hmlen(tp.own); i++) {
        const Iron_Node *key = tp.own[i].key;
        bool found = false;
        for (ptrdiff_t k = 0; !found && k < arrlen(tp.found); k++) found = tp.found[k].key == key;
        if (found) continue;
        const Iron_Span *other = global_aliased(c, key);
        if (other) hmput(c->turn_named_twice, key, *other);
        else hmput(c->turn_owned, key, 1);
    }
    arrfree(tp.found);
    hmfree(tp.own);
}

/* ── What a `threadsafe func` does (#2175) ───────────────────────────────── */

/* `threadsafe func` promises that the function may be run by any thread:
 * a task runs one it cannot follow on that promise alone (#1763), and so
 * does foreign code (#1452). So where a named function or a lambda is
 * made one (an argument, a declared binding, a field, a result, an
 * element: every place the type checker asks for the promise, E0840), it
 * is held to what a task that calls it is held to, for globals, for
 * `main-thread` functions and for function values nothing shows the
 * function of. A named function is read through its summary, as a call of
 * it by a task is; a lambda's body is read as a task's is, with the
 * `drop` and `copy` blocks of what it captures, which run on whatever
 * thread copies or ends the closure. A `val` bound to either is that
 * function, a global `val` of a plain function type too
 * (iron_borrow_promised_function). Any other value (a parameter, a field,
 * an element, the result of a call) has a type that carries the promise
 * already, or E0840 has rejected it: it was checked where it was made. */
static void check_promise(Ctx *c, const Iron_Node *value) {
    const Iron_Node *fn = iron_borrow_promised_function(value);
    if (!fn) return;
    arrput(c->tasks, (Iron_Node *)value);
    arrput(c->task_lambdas, c->lambdas);
    if (fn->kind == IRON_NODE_FUNC_DECL) {
        check_callee_globals(c, value, fn, false);
    } else if (((const Iron_LambdaExpr *)fn)->body) {
        bool active = false;
        for (int i = 0; i < (int)arrlen(c->bound_active); i++)
            if (c->bound_active[i] == fn) active = true;
        if (!active) {
            if (c->blocks) check_block_globals(c, fn);
            arrput(c->bound_active, fn);
            Iron_Visitor v = { c, bound_globals_visit, NULL };
            iron_ast_walk(((const Iron_LambdaExpr *)fn)->body, &v);
            (void)arrpop(c->bound_active);
        }
    }
    (void)arrpop(c->tasks);
    (void)arrpop(c->task_lambdas);
}

/* The values made `threadsafe func` in this function: those the type
 * checker listed (Iron_Program.thread_checks) that are nodes of its tree.
 * The list is kept in source order, so the ones that begin in the
 * function's span are found without a walk and a function with none
 * costs a few comparisons; the walk then finds the nodes themselves,
 * since an instance of a generic function has the spans of its template. */
static NodeSet *promise_sites(const Iron_BorrowFunc *fn, const Iron_Program *program) {
    NodeSet *sites = NULL;
    const Iron_Node *const *first = NULL;
    int n = iron_thread_sites_in(program, &fn->decl->span, &first);
    for (int i = 0; i < n; i++) hmput(sites, first[i], 0);
    return sites;
}

static bool promise_visit(Iron_Visitor *v, Iron_Node *node) {
    Ctx *c = (Ctx *)v->ctx;
    if (c->blocks) iron_borrow_blocks_note(c->summaries, node, &c->block_reads);
    if (hmgeti(c->promises, (const Iron_Node *)node) >= 0) check_promise(c, node);
    return true;
}

static bool threads_visit(Iron_Visitor *v, Iron_Node *node) {
    Ctx *c = (Ctx *)v->ctx;
    bool in_task = arrlen(c->tasks) > 0;
    if (c->blocks) iron_borrow_blocks_note(c->summaries, node, &c->block_reads);
    if (in_task && node->kind == IRON_NODE_LAMBDA)
        hmput(c->lambda_task, (const Iron_Node *)node, (const Iron_Node *)c->tasks[arrlen(c->tasks) - 1]);
    /* What a value sends as it ends (`drop { self.q.send(self.a) }`). */
    const Iron_BlockRun *runs = runs_of(c, node);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++)
        if (runs[i].when != IRON_RUN_TASK) check_send_call(c, runs[i].run);
    switch ((int)node->kind) {
        case IRON_NODE_SPAWN: {
            Iron_SpawnStmt *s = (Iron_SpawnStmt *)node;
            int before = c->fn->violations;
            check_captures(c, node, s->captures, s->capture_count);
            /* One report per task: a capture already reported covers it. */
            if (c->fn->violations == before) check_holders(c, node);
            if (c->fn->violations == before) check_first_field_conflict(c, s);
            break;
        }
        case IRON_NODE_FOR: {
            Iron_ForStmt *f = (Iron_ForStmt *)node;
            if (f->is_parallel) {
                /* The turns first: what they find is an error on every
                 * build, and what a capture alone shows is one in the
                 * checked modes. One report per loop. */
                int before = c->fn->violations;
                bool compared = check_turns(c, node);
                if (c->fn->violations == before)
                    check_captures(c, node, f->pfor_captures, f->pfor_capture_count);
                /* What the turns do to globals through the code they
                 * run, whatever was found above: a global is not a
                 * capture. */
                if (compared) turn_globals(c, node);
                if (compared && !in_task) own_element_globals(c, node);
            }
            break;
        }
        case IRON_NODE_METHOD_CALL:
            check_send(c, (const Iron_MethodCallExpr *)node);
            check_send_call(c, node);
            break;
        case IRON_NODE_CALL: case IRON_NODE_CONSTRUCT:
            check_send_call(c, node);
            break;
        default:
            break;
    }
    if (in_task) task_node_globals(c, node);
    if (is_task(node)) {
        arrput(c->tasks, node);
        arrput(c->task_lambdas, c->lambdas);
        /* What the task captures is copied for it and ended by it. */
        if (c->blocks) check_block_globals(c, node);
    }
    if (node->kind == IRON_NODE_LAMBDA) c->lambdas++;
    if (is_thread_scope(node)) arrput(c->scopes, node);
    return true;
}

static void threads_post(Iron_Visitor *v, Iron_Node *node) {
    Ctx *c = (Ctx *)v->ctx;
    if (is_task(node)) {
        (void)arrpop(c->tasks);
        (void)arrpop(c->task_lambdas);
        if (!arrlen(c->tasks)) {
            hmfree(c->turn_owned);
            hmfree(c->turn_named_twice);
        }
    }
    if (node->kind == IRON_NODE_LAMBDA) c->lambdas--;
    if (is_thread_scope(node)) (void)arrpop(c->scopes);
}

/* The calls that leave a task running, after everything else: what a spawn
 * or a send in view says of an access is the closer message. */
static bool starts_check_visit(Iron_Visitor *v, Iron_Node *node) {
    Ctx *c = v->ctx;
    if (node->kind == IRON_NODE_VAL_DECL) bound_name(c, node);
    if (node->kind == IRON_NODE_CALL) called_name(c, ((const Iron_CallExpr *)node)->callee);
    if (node->kind == IRON_NODE_CALL || node->kind == IRON_NODE_METHOD_CALL ||
        node->kind == IRON_NODE_CONSTRUCT || node->kind == IRON_NODE_IDENT)
        check_task_starts(c, node);
    /* And the blocks that do. What a task ends is ended in it. */
    const Iron_BlockRun *runs = runs_of(c, node);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++)
        if (runs[i].when != IRON_RUN_TASK) check_task_starts(c, runs[i].run);
    if (is_thread_scope(node)) arrput(c->scopes, node);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++)
        if (runs[i].when == IRON_RUN_TASK) check_task_starts(c, runs[i].run);
    return true;
}

static void starts_check_post(Iron_Visitor *v, Iron_Node *node) {
    if (is_thread_scope(node)) (void)arrpop(((Ctx *)v->ctx)->scopes);
}

/* ── A handle taken from a guard ends before the guard (#1299) ───────────── */

/* The lock orders what is done to the object it holds while one of its
 * guards is held. `g.get()` on a lock that holds a `shared` or `weak`
 * handle gives a copy of that handle, and a copy that is still used when
 * the guard is gone reaches the object with no lock. So the handle must
 * end before the guard does, which is shown in two shapes and no other:
 *
 *   - used where it is taken: `g.get().f`, `l.lock().get().f = x`, a method
 *     called on it, an argument of a call that does not keep it (the guard,
 *     a temporary one too, lives to the end of the full expression);
 *   - `val x = g.get()` where `g` is a named guard (a local `val` or a
 *     parameter), and `x` is only reached through: never copied, stored,
 *     returned, captured, sent or passed on to be kept. `x` is declared
 *     where `g` is in scope, so it leaves scope first.
 *
 * A value with no handle in it (`Int`, a `String`, an object held by
 * value) is a copy of what the lock holds and may go anywhere. And a
 * write through what a read guard hands out is not ordered against the
 * other readers of the lock: it needs `write()`.
 *
 * The rule is local to the function and needs no task in view: it is what
 * lets B7 count a function that is given a lock as an access made under
 * that lock (value_accesses). */
typedef struct {
    Ctx *c;
    const Iron_Node **parents;    /* stb_ds */
} GuardScan;

/* Does a value of this type hold a `shared` or `weak` handle to an object
 * that can be written, at any depth? */
static bool holds_handle(const Iron_Type *t) {
    if (!t) return false;
    if (object_of_type(t)) return true;
    const void **types = NULL, **seen = NULL;
    reach_types(t, &types, &seen, 0);
    bool any = arrlen(types) > 0;
    arrfree(types);
    arrfree(seen);
    return any;
}

/* Does what the guard hands out reach an object beyond the one a handle
 * directly in the lock shares? Then a method or a callee could hand such
 * an inner handle out, and every use is held to keeping all of it
 * (private_root's test of a use). */
static bool guard_holds_deep(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return false;
    const Iron_Type *in = t->kind == IRON_TYPE_RC ? t->rc.inner
                        : t->kind == IRON_TYPE_WEAK_RC ? t->weak_rc.inner : t;
    const void **types = NULL, **seen = NULL;
    reach_types(in, &types, &seen, 0);
    bool any = arrlen(types) > 0;
    arrfree(types);
    arrfree(seen);
    return any;
}

static bool guard_type(const Iron_Type *t, bool *read) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    *read = is_named_object(t, "RWReadGuard");
    return *read || is_named_object(t, "MutexGuard") || is_named_object(t, "RWWriteGuard");
}

static void guard_report(Ctx *c, const Iron_Node *at, const char *msg, const char *label,
                         const Iron_Node *other, const char *other_label, const char *help) {
    if (!report_once(c, at)) return;
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_NOT_SENDABLE, at->span,
                                  msg, label, other ? other->span : none, other ? other_label : NULL,
                                  help);
}

/* Does the value `x` reach the object `want` with no lock taken? */
static bool reached_open(const Iron_Node *x, const void *want) {
    const Iron_Type *t = ((const Iron_ExprNode *)x)->resolved_type;
    return object_of_type(t) == want || type_reaches(t, want, LOCKS_CLOSED);
}

/* Does the use of a handle at the top of `parents` write the object, or
 * hand it to something that may? With `guarded`, for a handle a read guard
 * hands out: what all of that reaches only under locks of its own is
 * written under them, whatever guard is held. */
static bool handle_use_writes(Ctx *c, const Iron_Node **parents, bool guarded) {
    ptrdiff_t i = arrlen(parents) - 1;
    const Iron_Node *child = parents[i];
    const Iron_Node *parent = i > 0 ? parents[i - 1] : NULL;
    bool place = false;
    while (parent && ((parent->kind == IRON_NODE_FIELD_ACCESS &&
                       ((const Iron_FieldAccess *)parent)->object == child) ||
                      (parent->kind == IRON_NODE_INDEX &&
                       ((const Iron_IndexExpr *)parent)->object == child))) {
        place = true;
        child = parent;
        i--;
        parent = i > 0 ? parents[i - 1] : NULL;
    }
    if (place && is_var_argument(child)) return true;
    if (!parent) return false;
    if (parent->kind == IRON_NODE_ASSIGN) return place && ((const Iron_AssignStmt *)parent)->target == child;
    if (written_place(parent) == child) return true;
    if (place) {
        /* A place in the object given to a `var` parameter, and `x.f.m()`
         * or `T.m(x.f)`: a method of a field's value may change the field,
         * or the object the field holds a handle to. */
        if (parent->kind != IRON_NODE_CALL && parent->kind != IRON_NODE_METHOD_CALL &&
            parent->kind != IRON_NODE_CONSTRUCT)
            return false;
        Writes w = writes_of(c, c->summaries, parent);
        const Iron_Node *d = w.call.decl, *written;
        while ((written = next_write(&w)))
            if (written == child) return true;
        if (parent->kind != IRON_NODE_METHOD_CALL || iron_call_receiver(parent, d) != child) return false;
        if (d && d->kind == IRON_NODE_METHOD_DECL)
            return !((const Iron_MethodDecl *)d)->is_static &&
                   !((const Iron_MethodDecl *)d)->is_readonly && !((const Iron_MethodDecl *)d)->is_pure;
        return changed_receiver(c, parent, d) == child;
    }
    CallAccess *acc = NULL;
    call_accesses(c, parent, &acc);
    bool writes = false;
    for (ptrdiff_t k = 0; k < arrlen(acc); k++)
        if ((acc[k].x == child || acc[k].root == child) && !acc[k].reads &&
            !(guarded && acc[k].under && !reached_open(arrlast(parents), acc[k].type)))
            writes = true;
    arrfree(acc);
    return writes;
}

/* Does the function do nothing with its `shared T` parameter but read
 * through it: fields that hold no handle, `readonly` and `pure` methods,
 * and functions it hands it to that do the same? Then two calls given the
 * same object do not conflict (#1318). The result cache keys on this
 * (borrow_cache.c). */
typedef struct {
    Ctx *c;
    const Iron_Node *param;
    const Iron_Node **parents;    /* stb_ds */
    int closures;
    bool bad;
} OnlyRead;

static bool only_read_visit(Iron_Visitor *v, Iron_Node *n) {
    OnlyRead *o = v->ctx;
    if (o->bad) return false;
    arrput(o->parents, (const Iron_Node *)n);
    if (is_closure_node(n)) o->closures++;
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym &&
        ((const Iron_Ident *)n)->resolved_sym->decl_node == o->param) {
        Confine k = { .c = o->c, .parents = o->parents };
        if (o->closures || !use_confined(&k) || handle_use_writes(o->c, o->parents, false)) o->bad = true;
    }
    return !o->bad;
}

static void only_read_post(Iron_Visitor *v, Iron_Node *n) {
    OnlyRead *o = v->ctx;
    if (arrlen(o->parents) && arrlast(o->parents) == n) (void)arrpop(o->parents);
    if (is_closure_node(n)) o->closures--;
}

/* Does a value of this type hold an interface value, a closure or a value
 * of a generic type at any depth? What those reach is not in the type. */
static bool type_hides(const Iron_Type *t, int depth) {
    if (!t) return false;
    if (depth > 12) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_INTERFACE:
        case IRON_TYPE_FUNC:
        case IRON_TYPE_GENERIC_PARAM: return true;
        case IRON_TYPE_RC:       return type_hides(t->rc.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:  return type_hides(t->weak_rc.inner, depth + 1);
        case IRON_TYPE_NULLABLE: return type_hides(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:    return type_hides(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (type_hides(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl || !t->enu.variant_payload_types) return false;
            for (int v = 0; v < t->enu.decl->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
                if (!ev || !t->enu.variant_payload_types[v]) continue;
                for (int k = 0; k < ev->payload_count; k++)
                    if (type_hides(t->enu.variant_payload_types[v][k], depth + 1)) return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (type_hides(t->object.elem, depth + 1) || type_hides(t->object.elem2, depth + 1))
                return true;
            for (int i = 0; od && i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && type_hides(f->resolved_type, depth + 1)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

static bool only_read_at(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                         const Iron_Node *param, int depth) {
    if (!decl || !param || param->kind != IRON_NODE_PARAM || depth > 3) return false;
    const Iron_Param *pm = (const Iron_Param *)param;
    const Iron_Type *t = pm->resolved_type;
    if (pm->is_var || !t || t->kind != IRON_TYPE_RC || iron_borrow_decl_is_foreign(decl)) return false;
    /* A handle to a lock or a channel: its methods hand out what it holds,
     * which the function may then write (#1405). */
    if (iron_sync_handle_target(t->rc.inner)) return false;
    const Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->body
                          : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->body
                          : NULL;
    if (!body || type_hides(t, 0)) return false;
    Ctx c;
    memset(&c, 0, sizeof(c));
    c.summaries = table;
    c.read_depth = depth;
    OnlyRead o = { .c = &c, .param = param };
    Iron_Visitor v = { &o, only_read_visit, only_read_post };
    /* The same answer whoever asks: the cache keys on it. */
    bool on = g_hidden_on;
    g_hidden_on = false;
    iron_ast_walk((Iron_Node *)body, &v);
    g_hidden_on = on;
    arrfree(o.parents);
    ctx_release(&c);
    return !o.bad;
}

static bool param_only_read(const Ctx *c, const Iron_Node *decl, const Iron_Node *param) {
    return only_read_at(c->summaries, decl, param, c->read_depth + 1);
}

/* The same question for a handle to an interface value, whose fields and
 * what they reach are not in its type: does the function only call
 * `readonly` and `pure` methods on it that return plain values? The object
 * itself is then read; what it reaches beyond is not answered for (#3685). */
typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node *param;
    const Iron_Node *seen;        /* the receiver of such a call */
    int closures;
    bool bad;
} OnlyCalls;

static bool only_calls_visit(Iron_Visitor *v, Iron_Node *n) {
    OnlyCalls *o = v->ctx;
    if (is_closure_node(n)) o->closures++;
    if (n->kind == IRON_NODE_METHOD_CALL &&
        reading_method(iron_borrow_call_target(o->table, n)) &&
        type_inert(((const Iron_ExprNode *)n)->resolved_type))
        o->seen = ((const Iron_MethodCallExpr *)n)->object;
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym &&
        ((const Iron_Ident *)n)->resolved_sym->decl_node == o->param && (o->closures || n != o->seen))
        o->bad = true;
    return !o->bad;
}

static void only_calls_post(Iron_Visitor *v, Iron_Node *n) {
    if (is_closure_node(n)) ((OnlyCalls *)v->ctx)->closures--;
}

static bool param_only_calls_reads(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                   const Iron_Node *param) {
    if (!decl || !param || param->kind != IRON_NODE_PARAM) return false;
    const Iron_Param *pm = (const Iron_Param *)param;
    const Iron_Type *t = pm->resolved_type;
    if (pm->is_var || !t || t->kind != IRON_TYPE_RC || !t->rc.inner ||
        t->rc.inner->kind != IRON_TYPE_INTERFACE || iron_borrow_decl_is_foreign(decl))
        return false;
    Iron_Node *body = decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->body
                    : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->body : NULL;
    if (!body) return false;
    OnlyCalls o = { .table = table, .param = param };
    Iron_Visitor v = { &o, only_calls_visit, only_calls_post };
    iron_ast_walk(body, &v);
    return !o.bad;
}

bool iron_borrow_param_only_read(const struct Iron_BorrowSummaries *table, const Iron_Node *decl,
                                 const Iron_Node *param) {
    return only_read_at(table, decl, param, 1) || param_only_calls_reads(table, decl, param);
}

typedef struct {
    Ctx *c;
    const Iron_Node *decl;
    const Iron_Node **parents;    /* stb_ds */
    const Iron_Node *write;
} ReadGuardUses;

static bool guard_use_writes(Ctx *c, const Iron_Node **parents);

static bool read_guard_visit(Iron_Visitor *v, Iron_Node *n) {
    ReadGuardUses *r = v->ctx;
    if (r->write) return false;
    arrput(r->parents, (const Iron_Node *)n);
    if (n->kind == IRON_NODE_IDENT && iron_flow_ident_binding(n).decl == r->decl &&
        guard_use_writes(r->c, r->parents))
        r->write = n;
    return !r->write;
}

static void read_guard_post(Iron_Visitor *v, Iron_Node *n) {
    ReadGuardUses *r = v->ctx;
    if (arrlen(r->parents) && arrlast(r->parents) == n) (void)arrpop(r->parents);
}

/* handle_use_writes for what a read guard hands out. A method of an
 * interface may write the object too, so a handle to an interface value
 * counts as one here (object_of_type). The rest of the scan does not ask:
 * whether such a method keeps the handle is not in view. */
static bool guard_use_writes(Ctx *c, const Iron_Node **parents) {
    g_hidden_on = true;
    bool writes = handle_use_writes(c, parents, true);
    g_hidden_on = false;
    return writes;
}

/* Does the value lead to an object once interface values count? */
static bool holds_hidden_handle(const Iron_Type *t) {
    g_hidden_on = true;
    bool holds = holds_handle(t);
    g_hidden_on = false;
    return holds;
}

/* The guard scan's report of a write through `n`, taken from a read guard. */
static void read_guard_writes(Ctx *c, GuardScan *gs, const Iron_Node *n, const Iron_Node *bound) {
    if (bound) {
        ReadGuardUses r = { .c = c, .decl = bound };
        Iron_Visitor rv = { &r, read_guard_visit, read_guard_post };
        iron_ast_walk((Iron_Node *)c->fn->decl, &rv);
        arrfree(r.parents);
        if (r.write)
            guard_report(c, r.write,
                         "this writes an object through a handle taken from a read guard: "
                         "the other readers of the lock are not kept out",
                         "written here", n, "taken from a read guard here",
                         "take the lock with `write()`");
    } else if (guard_use_writes(c, gs->parents)) {
        guard_report(c, n,
                     "this writes an object through a handle taken from a read guard: the other "
                     "readers of the lock are not kept out",
                     "written through it here", NULL, NULL, "take the lock with `write()`");
    }
}

static bool guard_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    GuardScan *gs = v->ctx;
    Ctx *c = gs->c;
    arrput(gs->parents, (const Iron_Node *)n);
    if (n->kind != IRON_NODE_METHOD_CALL) return true;
    const Iron_MethodCallExpr *get = (const Iron_MethodCallExpr *)n;
    bool read = false;
    if (!get->method || strcmp(get->method, "get") != 0 || get->arg_count != 0 || !get->object ||
        !guard_type(((const Iron_ExprNode *)get->object)->resolved_type, &read))
        return true;
    ptrdiff_t top = arrlen(gs->parents) - 1;
    const Iron_Node *parent = top > 0 ? gs->parents[top - 1] : NULL;
    if (!holds_handle(((const Iron_ExprNode *)n)->resolved_type)) {
        if (read && holds_hidden_handle(((const Iron_ExprNode *)n)->resolved_type)) {
            bool bound = parent && parent->kind == IRON_NODE_VAL_DECL &&
                         ((const Iron_ValDecl *)parent)->init == n && !((const Iron_ValDecl *)parent)->is_global;
            read_guard_writes(c, gs, n, bound ? parent : NULL);
        }
        return true;
    }
    const char *deep_msg =
        "what this lock holds reaches other objects through the handles in it, and this use "
        "may take one of those handles out of the lock, or leave in the lock a handle that "
        "is also used outside it: that object is then used with no lock held";
    const char *deep_help =
        "under the guard, read and write what it reaches in place, call only methods and "
        "functions that take and return plain values or new objects, and copy out the "
        "fields you need";
    const char *keep = "use it where it is taken (`g.get().f`), or bind it with `val x = g.get()` "
                       "from a guard held in a `val` and only reach through `x`; to keep a value "
                       "past the guard, copy out the fields you need";
    if (parent && parent->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)parent)->init == n &&
        !((const Iron_ValDecl *)parent)->is_global && !((const Iron_ValDecl *)parent)->binding_count) {
        const Iron_Node *g = get->object;
        const Iron_Node *gd = g->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(g).decl : NULL;
        bool named = gd && ((gd->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)gd)->is_global &&
                             !((const Iron_ValDecl *)gd)->binding_count) ||
                            (gd->kind == IRON_NODE_PARAM && !((const Iron_Param *)gd)->is_var));
        if (!named) {
            guard_report(c, n,
                         "this handle is taken from a guard that is released at the end of the "
                         "declaration, and the binding keeps it: what it reaches is then used "
                         "with no lock held",
                         "the guard ends with this statement", NULL, NULL,
                         "hold the guard in a `val` first (`val g = l.lock()`), then "
                         "`val x = g.get()`");
            return true;
        }
        Confine k = { .c = c, .decl = parent,
                      .deep = guard_holds_deep(((const Iron_ExprNode *)n)->resolved_type) };
        Iron_Visitor cv = { &k, confine_visit, confine_post };
        iron_ast_walk((Iron_Node *)c->fn->decl, &cv);
        arrfree(k.parents);
        arrfree(k.closures);
        if (k.deep && (!k.homed || k.escapes)) {
            Confine flat = { .c = c, .decl = parent };
            Iron_Visitor fv = { &flat, confine_visit, confine_post };
            iron_ast_walk((Iron_Node *)c->fn->decl, &fv);
            arrfree(flat.parents);
            arrfree(flat.closures);
            if (flat.homed && !flat.escapes) {
                guard_report(c, n, deep_msg, "taken from the guard here", NULL, NULL, deep_help);
                return true;
            }
        }
        if (!k.homed || k.escapes) {
            guard_report(c, n,
                         "this handle is taken from a lock guard and then copied, stored, "
                         "returned, captured or passed on to be kept: it may be used after the "
                         "guard is released, with no lock held",
                         "taken from the guard here", NULL, NULL, keep);
            return true;
        }
        if (read) read_guard_writes(c, gs, n, parent);
        return true;
    }
    Confine k = { .c = c, .parents = gs->parents,
                  .deep = guard_holds_deep(((const Iron_ExprNode *)n)->resolved_type) };
    Confine flat = { .c = c, .parents = gs->parents };
    if (k.deep && !use_confined(&k) && use_confined(&flat)) {
        guard_report(c, n, deep_msg, "taken from the guard here", NULL, NULL, deep_help);
    } else if (!use_confined(&k)) {
        guard_report(c, n,
                     "this handle is taken from a lock guard and kept: it may be used after the "
                     "guard is released, with no lock held",
                     "taken from the guard here", NULL, NULL, keep);
    } else if (read) {
        read_guard_writes(c, gs, n, NULL);
    }
    return true;
}

static void guard_scan_post(Iron_Visitor *v, Iron_Node *n) {
    GuardScan *gs = v->ctx;
    if (arrlen(gs->parents) && arrlast(gs->parents) == n) (void)arrpop(gs->parents);
}

static bool has_guard_get_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = v->ctx;
    if (*found) return false;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        bool read;
        if (mc->method && strcmp(mc->method, "get") == 0 && mc->object &&
            guard_type(((const Iron_ExprNode *)mc->object)->resolved_type, &read))
            *found = true;
    }
    return !*found;
}

static bool has_read_get_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = v->ctx;
    if (*found) return false;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        bool read = false;
        *found = mc->method && strcmp(mc->method, "get") == 0 && mc->object &&
                 guard_type(((const Iron_ExprNode *)mc->object)->resolved_type, &read) && read;
    }
    return !*found;
}

/* Is this call a send that check_send() reports whatever comes after it: a
 * pointer or a view put on a channel another thread can reach? The loan
 * rule asks, so that the same store is not also reported as a long-lived
 * place (E0378) or as a holder that outlives the local (E0376). */
bool iron_borrow_send_crosses_threads(Iron_BorrowFunc *fn, Iron_Program *program,
                                      const struct Iron_BorrowSummaries *summaries,
                                      const Iron_Node *call) {
    if (!fn || !fn->decl || !call || call->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Type *recv = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (!is_named_object(recv, "Channel") || !mc->method || !iron_channel_sends(mc->method) ||
        mc->arg_count < 1 || !mc->args[0])
        return false;
    Ctx c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.program = program;
    c.summaries = summaries;
    Iron_ThreadPart part;
    if (!iron_thread_unsafe_type(((const Iron_ExprNode *)mc->args[0])->resolved_type, false, false, &part) ||
        (part.kind != IRON_THREAD_PART_POINTER && part.kind != IRON_THREAD_PART_VIEW))
        return false;
    bool reported = !channel_stays_local(&c, mc->object);
    ctx_release(&c);
    return reported;
}

/* Does the function start a task or send on a channel at all? Most do
 * neither, and the rule then has nothing to look at. */
typedef struct {
    const Iron_BorrowSummaries *summaries;
    bool found;
} Relevant;

static bool run_sends(const Iron_BorrowSummaries *table, const Iron_Node *n) {
    const Iron_BlockRun *runs = iron_borrow_runs_of(n);
    for (ptrdiff_t i = 0; i < arrlen(runs); i++) {
        const Iron_BorrowSummary *s = iron_borrow_summary_of(table, iron_borrow_run_block(runs[i].run));
        if (!s) continue;
        if (s->global_sends) return true;
        for (int k = 0; k < s->param_count; k++)
            if (s->params[k].sends) return true;
    }
    return false;
}

static bool relevant_visit(Iron_Visitor *v, Iron_Node *node) {
    Relevant *r = v->ctx;
    bool *found = &r->found;
    if (*found) return false;
    if (is_task(node)) *found = true;
    if (task_facts_of(r->summaries, node) || run_starts(r->summaries, node) || run_sends(r->summaries, node)) *found = true;
    if (node->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)node;
        if (mc->method && iron_channel_sends(mc->method)) *found = true;
    }
    const Iron_Node *d = !*found && call_node(node) ? iron_borrow_call_target(r->summaries, node) : NULL;
    const Iron_BorrowSummary *s = d ? iron_borrow_summary_of(r->summaries, d) : NULL;
    for (int i = 0; s && !*found && i < s->param_count; i++) *found = s->params[i].sends != 0;
    if (s && s->global_sends) *found = true;
    CallArgs given = { 0 };
    if (!*found && call_node(node)) given = call_args(r->summaries, node);
    if (!given.decl && !*found && call_node(node)) {
        StartArgs a = start_args(node);
        given.args = (Iron_Node **)a.args;
        given.count = a.count;
        const Iron_Node *g = node->kind == IRON_NODE_CALL ? iron_borrow_global_callee(r->summaries, ((const Iron_CallExpr *)node)->callee) : NULL;
        if (g) *found = true;
    }
    for (int i = 0; !*found && i < given.count; i++) *found = iron_borrow_given_sends(r->summaries, given.args[i]).callee != NULL;
    return !*found;
}

void iron_borrow_rule_threads(Iron_BorrowFunc *fn, Iron_Program *program,
                              const struct Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                              Iron_DiagList *diags, const _Atomic bool *cancel_flag) {
    if (!fn || !fn->decl || !program || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    if (cancel_flag && atomic_load_explicit(cancel_flag, memory_order_relaxed)) return;

    /* What function and interface values may hide, for the arguments of
     * calls that give them to a task and for the tasks of this function. */
    iron_thread_hidden_build(program, arena);
    iron_borrow_task_calls(fn, summaries, arena, diags);
    iron_thread_hidden_free();
    bool guards = false;
    Iron_Visitor gpre = { &guards, has_guard_get_visit, NULL };
    iron_ast_walk((Iron_Node *)fn->decl, &gpre);
    if (guards) {
        Ctx g;
        memset(&g, 0, sizeof(g));
        g.fn = fn;
        g.program = program;
        g.summaries = summaries;
        g.arena = arena;
        g.diags = diags;
        g.cancel = cancel_flag;
        /* (guard_use_writes turns the table on.) */
        bool readers = false;
        Iron_Visitor rpre = { &readers, has_read_get_visit, NULL };
        iron_ast_walk((Iron_Node *)fn->decl, &rpre);
        iron_thread_hidden_build(program, arena);
        if (readers) hidden_build(program);
        g_hidden_on = false;
        GuardScan gs = { &g, NULL };
        Iron_Visitor gv = { &gs, guard_scan_visit, guard_scan_post };
        iron_ast_walk((Iron_Node *)fn->decl, &gv);
        arrfree(gs.parents);
        hidden_free();
        iron_thread_hidden_free();
        ctx_release(&g);
    }
    if (iron_borrow_runs_any(summaries)) iron_borrow_runs_read(summaries, fn->decl);
    Relevant rel = { summaries, false };
    Iron_Visitor pre = { &rel, relevant_visit, NULL };
    iron_ast_walk((Iron_Node *)fn->decl, &pre);
    bool relevant = rel.found;
    NodeSet *promises = promise_sites(fn, program);
    if (!relevant && !promises) return;

    Ctx c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.program = program;
    c.summaries = summaries;
    c.arena = arena;
    c.diags = diags;
    c.cancel = cancel_flag;
    c.blocks = iron_borrow_operand_any_blocks();
    iron_thread_hidden_build(program, arena);
    if (relevant) {
        /* What interface values and closures reach, for the captures and
         * the sends: a walk of the whole program, which a function that
         * only makes a `threadsafe func` has no use for. */
        hidden_build(program);
        /* Where each local is declared, before any task is checked: a task's
         * await asks whether a channel declared in it stays there. */
        build_homes(&c);
        Iron_Visitor v = { &c, threads_visit, threads_post };
        int before = fn->violations;
        iron_ast_walk((Iron_Node *)fn->decl, &v);
        if (fn->violations == before) check_sent_twice(&c);
        Iron_Visitor sv = { &c, starts_check_visit, starts_check_post };
        iron_ast_walk((Iron_Node *)fn->decl, &sv);
    }
    c.promises = promises;
    if (promises) {
        Iron_Visitor pv = { &c, promise_visit, NULL };
        iron_ast_walk((Iron_Node *)fn->decl, &pv);
    }

    ctx_release(&c);
    hidden_free();
    iron_thread_hidden_free();
}
