/* borrow_flow.h — per-function dataflow over the typed AST (#958).
 *
 * The borrow-check rules that follow values through a function (B1 to B4,
 * B7) are clients of this engine. It works on the AST because `iron check`
 * and the language server stop after analysis.
 *
 * Iron's control flow is fully structured, so there is no control-flow
 * graph: joins and loop fixed points are computed on the tree. The engine
 * owns the traversal order; a client supplies a state and is told, in
 * evaluation order, what happens to it. */
#ifndef IRON_BORROW_FLOW_H
#define IRON_BORROW_FLOW_H

#include "parser/ast.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

/* ── Bindings ────────────────────────────────────────────────────────────── */

/* A local binding: the node that declares it and its name (one `for`, one
 * pattern or one destructuring `val` declares several). */
typedef struct Iron_FlowBinding {
    const Iron_Node *decl;
    const char      *name;
} Iron_FlowBinding;

bool iron_flow_binding_eq(Iron_FlowBinding a, Iron_FlowBinding b);

/* The binding an identifier refers to; `decl` is NULL when it is unresolved. */
Iron_FlowBinding iron_flow_ident_binding(const Iron_Node *ident);

/* Every local binding declared under a root (parameters, `val` / `var`,
 * loop variables, pattern bindings, spawn handles, those of nested lambdas
 * included), numbered from 0 in a fixed order. Clients keep one bit or one
 * slot per binding. */
typedef struct Iron_FlowBindings Iron_FlowBindings;

Iron_FlowBindings *iron_flow_bindings(Iron_Node *root, Iron_Arena *arena);
int iron_flow_binding_count(const Iron_FlowBindings *t);
/* -1 when the binding is not one of them (a global, a function). */
int iron_flow_binding_index(const Iron_FlowBindings *t, Iron_FlowBinding binding);
Iron_FlowBinding iron_flow_binding_at(const Iron_FlowBindings *t, int index);

/* ── Places ──────────────────────────────────────────────────────────────── */

/* A place: a binding and a path of fields into it. Every element of a list
 * or a fixed array is one step, IRON_FLOW_ELEMENTS, whatever the index. */
#define IRON_FLOW_PLACE_MAX 8
extern const char IRON_FLOW_ELEMENTS[];

typedef struct Iron_FlowPlace {
    Iron_FlowBinding root;
    const char      *path[IRON_FLOW_PLACE_MAX];   /* field names, or IRON_FLOW_ELEMENTS */
    int              depth;
    /* The expression went deeper than the path holds: the place stands for
     * everything under it. */
    bool             truncated;
} Iron_FlowPlace;

/* The place `expr` names: an identifier, `p.field`, `p[i]`, nested. False
 * when it is not a place (a call, a literal) or its root is unresolved. */
bool iron_flow_place_of(const Iron_Node *expr, Iron_FlowPlace *out);

/* `a` is `b` or contains it: `p` is a prefix of `p.x` and of `p`. */
bool iron_flow_place_is_prefix(const Iron_FlowPlace *a, const Iron_FlowPlace *b);

/* A change to one may be seen through the other: one contains the other. */
bool iron_flow_place_overlaps(const Iron_FlowPlace *a, const Iron_FlowPlace *b);

/* ── Forward analysis ────────────────────────────────────────────────────── */

typedef enum {
    IRON_FLOW_EXIT_FALL,      /* the end of the block was reached */
    IRON_FLOW_EXIT_RETURN,
    IRON_FLOW_EXIT_BREAK,
    IRON_FLOW_EXIT_CONTINUE
} Iron_FlowExitKind;

typedef enum {
    IRON_FLOW_CLOSURE_LAMBDA,
    IRON_FLOW_CLOSURE_SPAWN,
    IRON_FLOW_CLOSURE_PARALLEL_FOR
} Iron_FlowClosureKind;

typedef enum {
    /* The body is not followed here. The client analyzes it as a function
     * of its own (iron_flow_run on the same node) if it wants to. */
    IRON_FLOW_CLOSURE_SKIP,
    /* The body runs here, zero or more times, before evaluation goes on.
     * For a lambda passed to a callee that only calls it, and for a
     * parallel `for` treated as a loop. A spawn body is never inline. */
    IRON_FLOW_CLOSURE_INLINE
} Iron_FlowClosureAction;

typedef struct Iron_Flow Iron_Flow;

/* Every callback but init, copy and join may be NULL. `state` is a block of
 * state_size bytes the engine allocates from the arena; anything it points
 * to is the client's to manage. */
typedef struct Iron_FlowClient {
    void  *ctx;
    size_t state_size;

    /* The state on entry. */
    void (*init)(Iron_Flow *f, void *state);
    void (*copy)(Iron_Flow *f, void *dst, const void *src);
    /* dst becomes the join of dst and src. True when dst changed: loops run
     * until it stops changing, so the join must be monotone and the state
     * space finite. */
    bool (*join)(Iron_Flow *f, void *dst, const void *src);

    /* A binding comes into scope. `init` is its initializer, already
     * evaluated, or NULL (a parameter, a loop variable, a pattern binding,
     * a spawn handle, a `var` without a value). */
    void (*declare)(Iron_Flow *f, void *state, Iron_FlowBinding binding, const Iron_Node *init);

    /* An expression was evaluated: its operands first, in evaluation order
     * (receiver, then arguments left to right; the right side of `and` and
     * `or` on a branch of its own). */
    void (*expr)(Iron_Flow *f, void *state, Iron_Node *expr);

    /* A statement takes effect, after the expressions in it: an assignment,
     * `return`, `free`, `leak`, `spawn`, `in` arena, and `defer` at the
     * point it is registered. */
    void (*stmt)(Iron_Flow *f, void *state, Iron_Node *stmt);

    /* A scope is left, after its deferred statements ran: `locals` are its
     * bindings in reverse order of declaration, the order they are
     * destroyed in. */
    void (*scope_exit)(Iron_Flow *f, void *state, const Iron_Node *scope,
                       const Iron_FlowBinding *locals, int count, Iron_FlowExitKind kind);

    /* A lambda literal, a spawn or a parallel `for` was reached. */
    Iron_FlowClosureAction (*closure)(Iron_Flow *f, void *state, Iron_Node *node,
                                      Iron_FlowClosureKind kind);

    /* The join of the state at every way out of the analyzed body. Not
     * called when no way out is reachable. */
    void (*func_exit)(Iron_Flow *f, const void *state);

    /* A `while` loop is left because its condition was false (not by a
     * `break`): `state` is the state on that edge alone, after the
     * condition was evaluated. */
    void (*loop_exit)(Iron_Flow *f, void *state, Iron_Node *loop);

    /* The full expression `expr` is over, and what the statement `stmt` it
     * is written in does with its value was done: the temporaries of `expr`
     * are ended. For an initializer, the value and the target of an
     * assignment, the value of a `return`, a statement that is an
     * expression, a condition, what a `for` loop runs over and the subject
     * of a `match`. The value of the last two stays until the loop or the
     * `match` is left, by whatever way, which is told with `left` set:
     * `scope_exit` has been told of the blocks inside it by then. Also told
     * where a `try` in the middle of `expr` returns.
     *
     * For a client that has this, a `val` that takes a tuple apart declares
     * one binding more, without a name, when it leaves parts unnamed (`_`):
     * they end with the scope too. */
    void (*full_expr)(Iron_Flow *f, void *state, Iron_Node *stmt, Iron_Node *expr, bool left);
} Iron_FlowClient;

/* A branch of an `if` is entered: on this path the condition, already
 * evaluated, was `truth`. Called for the body of the `if` or `elif`
 * (true), and for the path that goes on to the next condition, the
 * `else` or past the statement (false). Given to iron_flow_run_assuming. */
typedef void (*Iron_FlowAssume)(Iron_Flow *f, void *state, const Iron_Node *condition,
                                bool truth);

void *iron_flow_ctx(const Iron_Flow *f);
Iron_Arena *iron_flow_arena(const Iron_Flow *f);

/* False while a loop body is being repeated to reach its fixed point: the
 * state is not final yet, so a client must not report from it. Every node
 * is visited once with this true, except a deferred statement, which is
 * visited at each exit of its block. */
bool iron_flow_final(const Iron_Flow *f);

/* Execute a known direct call from the current state. */
void iron_flow_call_lambda_once(Iron_Flow *f, void *state, Iron_Node *lambda);

/* For a client to call from its `init`. With it, iron_flow_invoke_lambda()
 * reads the lambda with an arena of its own (iron_flow_arena() and
 * iron_flow_arena_depth() answer for it meanwhile) and frees that arena
 * when the lambda is read: only `state` outlives the reading, and `rehome`
 * moves what `state` refers to in the arena of depth `from` into the
 * arena now in force. Without it everything stays in the one arena until
 * the flow ends, which for lambdas called inside lambdas doubles at each
 * level (#2639). */
typedef void (*Iron_FlowRehome)(Iron_Flow *f, void *state, int from);
void iron_flow_set_rehome(Iron_Flow *f, Iron_FlowRehome rehome);

/* The number of lambdas being read by iron_flow_invoke_lambda() with an
 * arena of their own: 0 for the arena the flow was given. */
int iron_flow_arena_depth(const Iron_Flow *f);

/* Analyze zero or more invocations after the caller evaluated its arguments.
 * `lambda` may be a `spawn`: its block is read as a lambda without
 * parameters is. */
void iron_flow_invoke_lambda(Iron_Flow *f, void *state, Iron_Node *lambda);

/* While the deferred statements of a scope run, that scope (as given to
 * scope_exit); NULL at any other time. */
const Iron_Node *iron_flow_exiting_scope(const Iron_Flow *f);

/* While the deferred statements of a scope run, how that scope is being
 * left; IRON_FLOW_EXIT_FALL at any other time. */
Iron_FlowExitKind iron_flow_exiting_kind(const Iron_Flow *f);

/* Is the callee of this call evaluated after its arguments? One that is an
 * expression is (`pick()(x)`, `fs[next()](x)`, `o.pick()(x)`): what it runs
 * comes after every argument was read and before the call (#2807). A
 * function read out of a field (`o.f`, `make().f.copy()`) is not: what the
 * field is reached through runs first, as a receiver does. A name runs
 * nothing. The lowering decides the order (the CALL arm of
 * hir_to_lir.c); this is the one place the checker states it. */
bool iron_flow_callee_last(const Iron_CallExpr *call);

/* Analyze one body: a function, a method, a lambda, a spawn, a parallel
 * `for`, or a top-level `val` / `var`. Returns false when the analysis was
 * cancelled or a loop did not reach a fixed point within the engine's
 * bound; the client's results are then incomplete and must be discarded. */
bool iron_flow_run(const Iron_FlowClient *client, Iron_Node *root, Iron_Arena *arena,
                   const _Atomic bool *cancel_flag);

/* As iron_flow_run, for a client that follows the conditions of a path. */
bool iron_flow_run_assuming(const Iron_FlowClient *client, Iron_Node *root, Iron_Arena *arena,
                            const _Atomic bool *cancel_flag, Iron_FlowAssume assume);

/* As above, with a client-supplied bound for a larger finite state space. */
bool iron_flow_run_bounded(const Iron_FlowClient *client, Iron_Node *root, Iron_Arena *arena,
                           const _Atomic bool *cancel_flag, size_t pass_limit);

/* ── Liveness (backward) ─────────────────────────────────────────────────── */

typedef struct Iron_FlowLiveness Iron_FlowLiveness;

/* Compute, for `root` (as for iron_flow_run), where each local binding may
 * still be used. A binding whose type is one of `drop_types` (object names,
 * may be NULL) is used where its scope ends. NULL when cancelled. */
Iron_FlowLiveness *iron_flow_liveness(Iron_Node *root, const char *const *drop_types,
                                      int drop_type_count, Iron_Arena *arena,
                                      const _Atomic bool *cancel_flag);

/* Release what the arena does not hold. */
void iron_flow_liveness_free(Iron_FlowLiveness *lv);

/* May `binding` be used after `stmt` (a statement of a block of the body,
 * or a block) has run? Errs towards true: an unknown statement or binding is live, and
 * so is a binding a lambda, a spawn or a parallel `for` mentions, since
 * that code runs at a time this analysis does not follow. */
bool iron_flow_live_after(const Iron_FlowLiveness *lv, const Iron_Node *stmt,
                          Iron_FlowBinding binding);

/* The names of the object types that declare a `drop` block, as an array
 * allocated from the arena; `count` receives its length. */
const char *const *iron_flow_drop_types(const Iron_Program *program, Iron_Arena *arena, int *count);

#endif /* IRON_BORROW_FLOW_H */
