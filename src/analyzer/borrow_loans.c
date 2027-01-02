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
 *     captures lives in a cell the closure keeps alive, so it is not ended
 *     there unless no closure that shares it is kept past the function,
 *     find_dying_cells(): every closure that holds it is then a local of
 *     its block or a lambda that ends with its call, so the cell ends with
 *     the block);
 *   - a `heap` binding is freed;
 *   - an arena is reset, restored to a save point taken before the value
 *     was allocated, or itself ends.
 *
 * A closure shares each `var` it captures with the function around it, so
 * what it reads there is what the `var` holds when the closure runs, not
 * what it held where the closure was written (#2338). A value that holds
 * such a closure therefore carries a column that stands for the `var`
 * (cell_rd, cell_wr), and the row of the `var` is asked where the closure
 * is called, given to a callee that calls it, returned or kept outside the
 * function: see "Closures and the `var`s they share".
 *
 * B1 reports the next use of a binding whose borrow has ended, a value
 * that is returned while it borrows from a local, a `var` parameter that
 * still does when the function returns, and a value with a `drop` block
 * (or a list of them) that is destroyed after what it borrows from.
 *
 * A closure that a call runs is part of the call: a lambda written as an
 * argument is followed in place, one held by a `val` has its arena resets
 * and restores applied where the `val` is called or passed
 * (closure_args()). What the callee still holds of its other arguments is
 * then checked against what the closure ended; the callee's summary says
 * whether it calls the function it is given and what it uses afterwards
 * (borrow_callorder.c).
 *
 * A call applies the callee's summary (borrow_summary.h) to its arguments:
 * call_effect() and apply_call(). The same analysis infers the summary of
 * a function with an Iron body (iron_borrow_loans_infer): its parameters
 * become origins, and where they are found when the function returns, or
 * when a value is stored through one of them, is what the function does
 * with them.
 *
 * B4 (#963): a global and an `rc` object are not rows, so nothing that
 * borrows from a local may be stored in one (E0378): directly, by a `push`,
 * by building the `rc` object, or by a callee whose summary says the
 * argument escapes or is kept in an argument that is such a place. A local
 * stored in storage of the caller (what a pointer parameter points to,
 * `self`) is B1's, E0376. Both are store_outside().
 *
 * Two origins are not bindings. An element of a growable list is lent to
 * one call (manual 6.4): its address borrows from one column that ends
 * when that call returns, so a row that still holds it then is dangling
 * (settle_elements). Each fresh `rc` object held directly in locals has
 * an origin. borrow_rc.c follows the bindings that keep it alive. A sole
 * handle kept in a field can also be released by a callee
 * (iron_borrow_call_releases).
 *
 * A task holds what its body uses of the locals until it is awaited (#2339):
 * its handle carries those borrows, as a closure does, and the `await`, or
 * whatever else is done with the handle, is a use of them. The report is at
 * what ended the storage (report_task).
 *
 * A handle that may escape the locals has no provable end. A use of a field that cannot hold a borrow
 * (`slot.count`) is not a use of the borrow, and a store into a field
 * forgets that the aggregate was dangling: both lose reports rather than
 * invent them. */

#include "analyzer/thread_safety.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_alloc.h"
#include "analyzer/borrow_builtins.h"
#include "analyzer/borrow_conditions.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_loans.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_places.h"
#include "analyzer/borrow_rc.h"
#include "analyzer/borrow_places.h"
#include "analyzer/borrow_why.h"
#include "analyzer/list_ownership.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { const Iron_Node *key; char value; } NodeSet;
typedef struct { const Iron_Node *key; const Iron_Node *value; } NodeNode;
typedef struct { const Iron_Node *key; int value; } NodeIndex;

/* What ends the storage of a binding. */
typedef enum {
    KIND_STACK = 0,     /* the end of its block */
    KIND_PARAM,         /* nothing within the body */
    KIND_HEAP,          /* `free` */
    KIND_ARENA_VALUE,   /* whatever ends its arena: the binding borrows from it */
    KIND_MARK,          /* an arena save point: `restore` ends what came after it */
    KIND_OTHER          /* not known: never ended */
} OriginKind;

/* Beside the facts of a summary: the callee keeps a pointer into the value
 * of an interface place (#2278). */
enum { VIA_INTO = IRON_BORROW_FACT_COUNT + 1 };

/* How a row came to borrow, or an origin to end, through a call. */
typedef struct {
    const Iron_Node *callee;   /* NULL: not through a call */
    Iron_Span        cause;    /* where the callee does it */
    int              fact;     /* Iron_BorrowFact */
    const char      *src;      /* the parameter it is said of */
    const char      *dest;     /* to_param: the parameter it is kept in */
} Via;

typedef struct {
    Iron_Span    where;
    const char  *origin;
    Iron_LoanEnd why;
    Via          by;
    bool         swapped;   /* REPLACED: an interface value was assigned, not a null */
    int          payload;   /* PAYLOAD: how the place came by another value (Iron_PayloadEndKind) */
    bool         other;     /* PAYLOAD: through another name of the place */
    bool         around;    /* PAYLOAD: a place it is a part of was written */
    int          col1;      /* the column that ended, plus one; 0 when not known */
} Dangle;

enum { LAMBDA_INLINE = 1, LAMBDA_AT_CALL };

/* The last reading of a bound lambda's body at a call (run_bound_lambda). */
typedef struct {
    void *in, *out;
    bool  final, may_repeat;
} BoundRun;

/* How many words of a state may say where each borrow was made. Beyond the
 * limit a borrow is taken to exist on every path. */
#define IRON_LOAN_COND_WORDS 1024

enum { NONUSE_WRITE = 1, NONUSE_PLAIN_READ = 2 };

/* Is a local the only holder of the `rc` object in one of its fields? */
enum { RC_UNKNOWN = 0, RC_SOLE = 1, RC_SOLE_BORROWED = 2, RC_SHARED = 3 };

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
    NodeIndex          *item_sets;  /* list declaration -> common-element set in state */
    NodeIndex          *rc_list_pushes; /* one append, or -1 if an untracked use exists */
    NodeSet            *list_escapes; /* uses that may change which elements it contains */
    int                 cols, col_words;
    size_t              state_bytes;
    bool                checks_short_args;
    bool                track_call_pointers;
    uint64_t           *stable_ptrs; /* immutable local pointer bindings */
    size_t              expired_offset; /* word offset of definitely expired pointer rows */
    int                *col_of;      /* per binding: its column, or -1 */
    int                *col_owner;   /* stb_ds: column -> binding */
    int                *payload_col; /* per binding: the column of a nullable's payload, or -1 (B3) */
    int                 elem_col;    /* the column of a list element lent to a call, or -1 */
    int                *rc_col;      /* per binding: the column of the `rc` object it alone holds, or -1 */
    uint8_t            *rc_state;    /* per binding: RC_* */
    const char        **rc_field;    /* per binding: the field that holds the handle */
    bool                has_rc_alloc;
    Iron_RcLocals      *rc_locals;
    int                *rc_aggregates; /* rows with no single identifiable pointer slot */
    int                 rc_first;    /* first column of the direct local handles */
    /* The parts of confined local aggregates (borrow_places.c), and per
     * place the row that holds what it borrows, or -1. */
    Iron_LocalPlaces   *agg_places;
    int                *place_row;
    size_t              rc_offset;   /* their holder sets follow the loan state */
    /* The conditions an `if` tests whose value cannot change between two
     * tests (borrow_conditions.h), and their number. In the state, at word
     * cond_offset: one word of the literals known on this path; one set of
     * rows per literal, the rows that dangle only on paths where the
     * literal held; and per literal one set of columns for each row that
     * can be given another value (cond_row), the origins it borrows from
     * only on such paths. */
    Iron_PathConditions conds;
    int                 cond_count;
    size_t              cond_offset;
    int                *cond_row;    /* per row: its place in those sets, or -1 */
    int                 cond_row_count;
    bool                elems;       /* place_loans: the address is what is asked for */
    const char         *elem_list;   /* the list of the element last lent */
    uint8_t            *kind;        /* per binding: OriginKind */
    const Iron_Type   **type;        /* per binding, NULL when not known */
    uint64_t           *pinned;      /* per binding: a closure mentions it */
    uint64_t           *reported;    /* per row: one report is enough */
    Dangle             *dangle;      /* per row: how its borrow last ended */
    NodeIndex          *heap_arena;  /* `heap` expression -> its arena's binding, -1 unknown */
    NodeSet            *nonuse;      /* identifiers that do not read a borrow */
    NodeNode           *subject_of;  /* pattern -> the subject it destructures */
    NodeIndex          *guards;      /* guard var -> state slot, -1 if aliased */
    size_t              guard_offset;
    NodeNode           *kept_calls;  /* runner -> installed lambda */
    NodeSet            *arg_lambdas; /* lambdas written as a call argument */
    NodeSet            *queued;      /* closures already in `pending` */
    NodeSet            *used_results; /* calls whose result is used without a name */
    Iron_Span          *stale_results; /* where such a result was reported; stb_ds */
    NodeSet            *constructs;  /* construction -> 1 positional, 2 through an `init` */
    /* Summaries. */
    Iron_BorrowSummaries *summaries;
    bool                infer;       /* inferring `own`: nothing is reported */
    bool                blocks;      /* inferring, and the program has `drop` or `copy` blocks */
    Iron_BlockReads    *block_reads; /* expressions that only look into a value */
    Iron_BorrowSummary *own;
    Iron_Arena         *keep;        /* for what `own` keeps */
    bool                own_changed;
    /* Rows after the returned value are not bindings: the implicit `self`
     * of a method, and what each pointer or view parameter points to. All
     * of these arrays have one entry per row. */
    int                 self_row;    /* the implicit `self`, or -1 */
    bool                self_seen;
    int                *pointee;     /* the row of what a pointer parameter points to, or -1 */
    int                *param_slot;  /* the summary slot of a parameter of the root, or -1 */
    int                *slot_of_row; /* the slot whose caller-side storage the row is, or -1 */
    int                *acol;        /* a pointer parameter: the column of what it points to */
    int                *ccol;        /* the column of what the caller's value carried */
    int                *col_slot;    /* stb_ds, per column: its parameter's slot, or -1 */
    uint8_t            *col_addr;    /* stb_ds, per column: the parameter's own storage */
    Via                *via;         /* per row: the call its borrow last came through */
    Via                 last_via;
    Via                 ending_by;
    bool                stores_global, calls_escaping, has_target;
    /* stb_ds, per spawn that has a handle: the spawn, the `val` holding
     * its handle and the body it is written in (NULL: the function's). */
    struct SpawnSite { const Iron_Node *spawn, *handle, *body; } *spawned;
    Iron_Node         **pending;     /* stb_ds: closures to analyze on their own */
    NodeSet            *changed_marks;
    int                *marks;       /* stb_ds: bindings that hold a save point */
    const Iron_Node    *cur_return;
    const Iron_Node    *run_root;    /* what the flow reads now: `root`, or a closure of it */
    const char *const  *drop_types;
    int                 drop_count;
    bool                drops_known;
    /* Closures and the locals they capture. */
    NodeIndex          *copy_frame; /* lambda -> lifetime of its invocation's by-value copies */
    NodeIndex          *copy_use;   /* addressed ident -> frame column */
    bool                inside_known_lambda;
    NodeNode           *param_lambda; /* inferring: a parameter of a lambda -> the lambda */
    const Iron_Node    *run_call;    /* inferring: the call that runs the last of `bound_running` */
    int                 bound_steps; /* how many bodies run_bound_lambda has read */
    int                *cells;       /* stb_ds: the `var`s the function's lambdas capture */
    int                 cells_read;  /* 0 not read, 1 no lambda stores a pointer, 2 one may */
    const char        **ifaces_asked; /* stb_ds: implementor_holds_function */
    struct { const Iron_Node *key; BoundRun value; } *bound_runs; /* inferring */
    const Iron_Node   **bound_running;    /* inferring: the bound lambdas being followed */
    NodeSet            *copy_addr;   /* `&x` in a lambda that captured `x` by value */
    NodeNode           *lambda_call; /* a lambda written as an argument -> the call */
    NodeIndex          *held_by;     /* a lambda -> the `val` it initializes, or the `var` that
                                        is never assigned again */
    uint64_t           *assigned;    /* per binding: the target of an assignment */
    NodeSet            *callee_ids;  /* identifiers in callee position */
    uint64_t           *fn_used;     /* per binding: mentioned other than to call it */
    uint64_t           *mentioned;   /* per binding: mentioned at all */
    struct CellUse { int idx; const Iron_Node *closure; } *cell_uses;   /* stb_ds */
    NodeNode           *fn_scope;    /* confined function variable -> declaring block */
    NodeNode           *cell_holder; /* assigned lambda -> function variable */
    NodeNode           *decl_block;  /* a local declared in a block -> that block */
    Iron_LocalPlaces   *places;      /* parts of local aggregates of functions, once walked */
    bool                places_walked;
    struct CellEnd { int cell; const Iron_Node *scope; } *cell_ends;
    /* What a closure shares with the frame (#2338). A column per row a
     * closure may read when it runs, and per binding it may assign, or -1;
     * `cell_count` is the number of both, 0 when there is nothing to ask. */
    int                *cell_rd, *cell_wr;
    int                 cell_count, cell_first;
    int                *cell_row;    /* stb_ds, per such column: its row */
    NodeIndex          *lambda_cells; /* a lambda -> its set in cell_sets */
    uint64_t           *cell_sets;   /* stb_ds, col_words each */
    struct CellWrite { int idx; const Iron_Node *lambda; const Iron_AssignStmt *assign; } *cell_writes;
    int                 out_row;     /* what the function left in places that outlive it */
    /* The lambdas being read at a call of them, innermost last. */
    struct Running { const Iron_Node *lambda; Iron_Node **args; int argc; } running[4];
    int                 run_depth, run_count;
    bool                run_quiet;   /* what it reads was asked already */
    Iron_Span           run_at;      /* the outermost of those calls */
    const char         *run_note;    /* a report is about what a closure reads here */
    const Iron_Node    *ran;         /* the call whose lambda was read last */
    uint64_t           *cell_dies;   /* per binding: a captured `var` whose cell ends with the frame */
    struct LambdaEnd { const Iron_Node *lambda; const Iron_Node *node; } *lambda_ends; /* stb_ds:
                                        a reset or a restore written in a lambda */
    uint64_t           *var_params;  /* per binding: a `var` parameter of the function */
    /* Rows for the fields of a local that is an object stored in place:
     * one per field that can hold a borrow, after every other row. The
     * local's own row is the union of them, so what one field borrows is
     * not taken for what another does, and a store into a field replaces
     * what that field held. */
    int                 frow_base;   /* the first field row; == rows when there are none */
    int                *frow_first;  /* per binding: its first field row, or -1 */
    /* stb_ds; place: `h.p`; rest_of: -1, or the local of a rest row (whose owner is -1) */
    struct FieldRow { int owner; const char *field; const Iron_Type *type; const char *place; int rest_of; } *frows;
    int                *rest_row;    /* per row: a field row's rest row (plan_rest_rows), or -1 */
    NodeIndex          *field_of;    /* the `x` of `x.f` -> the row of the field */
    bool                ending_swapped;
    /* The value a place of interface type holds (#2124): the places a
     * call hands by reference whose result may point into that value, the
     * column of each, and the column by the argument that names it. */
    Iron_PayloadWatch  *watch;
    int                *watch_col;   /* stb_ds, per watched place */
    NodeIndex          *payload_at;  /* argument -> column */
    /* What the summaries of the callees say of such pointers (#2278):
     * stb_ds, those of one call together; the first one by the call. */
    struct IntoUse { const Iron_Node *call; const Iron_BorrowInto *in; int to; const char *field; int col;
                     bool own; } *into;   /* own: of the argument it is left in */
    NodeIndex          *into_at;
    /* The local a method is called on or that is given to a function, when
     * the callee says which fields of it it reads. */
    struct OwnUse { const Iron_Node *key; struct { const Iron_Node *call; int slot; } value; } *own_call;
    /* What such a field held that the callee took out of it and returned. */
    struct TakenOut { const Iron_Node *call; int col; } *taken_out;
    const char         *store_field; /* the field of its row a store goes to, or NULL */
    int                 ending_payload;
    bool                ending_other, ending_around;
    NodeSet            *stale_operands;  /* operands already reported */
    NodeNode           *for_iterable;    /* the iterable of a `for` -> the loop */
    /* `iron check --why` (borrow_why.h): the state at a line. */
    struct Probe       *probe;
    /* While scanning. */
    const Iron_Node   **parents;
    const Iron_Node   **arenas;
    const Iron_Node   **closures;
} Loans;

/* ── Sets ────────────────────────────────────────────────────────────────── */

static bool test(const uint64_t *s, int i) { return (s[i / 64] >> (i % 64)) & 1; }
static void set(uint64_t *s, int i) { s[i / 64] |= (uint64_t)1 << (i % 64); }
static void clear(uint64_t *s, int i) { s[i / 64] &= ~((uint64_t)1 << (i % 64)); }

/* The state: one set of origins per row, then two sets of rows. Adding an
 * origin to a row goes through row_loans_mut(), so that what was known of
 * the paths the row's borrows were made on is forgotten with it; taking one
 * out leaves that true (row_loans_drop()). */
static const uint64_t *row_loans(const Loans *c, const void *state, int row) {
    return (const uint64_t *)state + (size_t)row * (size_t)c->col_words;
}
static void row_loans_drop(const Loans *c, void *state, int row, int col) {
    clear((uint64_t *)state + (size_t)row * (size_t)c->col_words, col);
}
static uint64_t *row_loans_mut(const Loans *c, void *state, int row);
static uint64_t *dang_some(const Loans *c, void *state) {
    return (uint64_t *)state + (size_t)c->rows * (size_t)c->col_words;
}
static uint64_t *dang_all(const Loans *c, void *state) {
    return dang_some(c, state) + c->row_words;
}
size_t iron_loan_state_bytes(size_t rows, size_t col_words, size_t row_words) {
    size_t max_words = SIZE_MAX / sizeof(uint64_t);
    if (row_words > max_words / 2 || (rows && col_words > (max_words - 2 * row_words) / rows))
        iron_oom_abort("borrow loan matrix");
    return sizeof(uint64_t) * (rows * col_words + 2 * row_words);
}

/* A fact in this set belongs to every element, so either a removed or
 * an observed element carries it. Sets intersect at control-flow joins. */
static uint64_t *item_loans(Loans *c, void *state, const Iron_Node *decl) {
    ptrdiff_t at = hmgeti(c->item_sets, decl);
    if (at < 0 || hmgeti(c->list_escapes, decl) >= 0) return NULL;
    return dang_all(c, state) + c->row_words + (size_t)c->item_sets[at].value * c->col_words;
}

/* These bits follow the list sets and intersect at joins. A bit belongs
 * to a checked pointer value, or the exact field in which it was stored. */
static uint64_t *expired_rows(const Loans *c, void *state) {
    return (uint64_t *)state + c->expired_offset;
}

/* Aliases can replace a field, but cannot replace a pointer copied into
 * an immutable binding. A fresh declaration clears its bit in rebind. */
static void forget_mutable_pointers(const Loans *c, void *state) {
    uint64_t *bits = expired_rows(c, state);
    for (int w = 0; w < c->row_words; w++) bits[w] &= c->stable_ptrs[w];
}

static void *rc_sets(const Loans *c, void *state) {
    return (unsigned char *)state + c->rc_offset;
}

/* ── Path conditions ─────────────────────────────────────────────────────── */

/* A borrow that is made, or that ends, under a condition is a fact of some
 * paths only. A later `if` on the same condition selects those paths again:
 * on its other side the borrow was not made, or did not end.
 *
 *     if choose { b = a }          -- the object `p` points into is released
 *     if choose { return b.x }
 *     return p.x                   -- not after the release
 *
 *     if first { v = V(a) }
 *     free a                       -- ends what `v` borrows where `first` held
 *     if not first { use(v) }      -- `v` still borrows what it did before
 *
 * What the state says of a fact and a literal: the fact exists only on
 * paths where the literal holds. Of a state in which the literal is known
 * that is true of every fact, so a borrow made under a condition needs no
 * mark until the paths join (cond_join). Which conditions are followed is
 * said in borrow_conditions.h. */

static bool can_carry(const Iron_Type *t, int depth);
enum { CAPTURE_UNKNOWN = 0, CAPTURE_COPY, CAPTURE_CELL, CAPTURE_BORROW };
static int capture_how(const Iron_Node *closure, Iron_FlowBinding b);
static void *zeroed(Iron_Arena *arena, size_t size, size_t align);
static bool is_frow(const Loans *c, int row);
static bool is_task_type(const Iron_Type *t);
static bool is_cell(const Loans *c, int col) {
    return c->cell_count && col >= c->cell_first && col < c->cell_first + c->cell_count;
}
static int *minus_ones(Iron_Arena *arena, int count);

static uint64_t *cond_known(const Loans *c, void *state) {
    return (uint64_t *)state + c->cond_offset;
}
static uint64_t *cond_rows(const Loans *c, void *state, int lit) {
    return cond_known(c, state) + 1 + (size_t)lit * (size_t)c->row_words;
}
/* The columns row `row` borrows from only where the literal held, or NULL
 * when that is not followed for the row. */
static uint64_t *cond_loans(const Loans *c, void *state, int lit, int row) {
    if (!c->cond_row_count || c->cond_row[row] < 0) return NULL;
    size_t at = (size_t)lit * (size_t)c->cond_row_count + (size_t)c->cond_row[row];
    return cond_rows(c, state, 2 * c->cond_count) + at * (size_t)c->col_words;
}

static uint64_t *row_loans_mut(const Loans *c, void *state, int row) {
    for (int lit = 0; lit < 2 * c->cond_count; lit++) {
        uint64_t *only = cond_loans(c, state, lit, row);
        if (!only) break;
        memset(only, 0, sizeof(uint64_t) * (size_t)c->col_words);
    }
    return (uint64_t *)state + (size_t)row * (size_t)c->col_words;
}

/* A row whose borrows can change after it is declared: a `var`, a `var`
 * parameter, a field of one. What any other row borrows is the same on
 * both sides of an `if` it is in scope of. */
static bool cond_row_varies(const Loans *c, int row) {
    if (is_frow(c, row)) {
        const struct FieldRow *fr = &c->frows[row - c->frow_base];
        row = fr->rest_of >= 0 ? fr->rest_of : fr->owner;
    }
    if (row < 0 || row >= c->n || (c->type[row] && !can_carry(c->type[row], 0))) return false;
    const Iron_Node *d = iron_flow_binding_at(c->table, row).decl;
    return d->kind == IRON_NODE_VAR_DECL ||
           (d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var);
}

/* The `spawn` the handle in `row` is declared with, or NULL. */
static const Iron_SpawnStmt *spawned_by(const Loans *c, int row) {
    const Iron_Node *d = row >= 0 && row < c->n ? iron_flow_binding_at(c->table, row).decl : NULL;
    const Iron_Node *init = !d ? NULL : d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
                            : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
    return init && init->kind == IRON_NODE_SPAWN ? (const Iron_SpawnStmt *)init : NULL;
}

/* Chooses the conditions to follow and lays them out behind the state. */
static void cond_plan(Loans *c) {
    if (c->infer) return;
    iron_path_conditions_plan(&c->conds, c->root, c->table);
    if (!c->conds.count) return;
    c->cond_row = minus_ones(c->arena, c->rows);
    for (int row = 0; row < c->rows; row++)
        if (cond_row_varies(c, row)) c->cond_row[row] = c->cond_row_count++;
    /* The conditions over a `var` are given up before the borrows are. */
    if (c->conds.unassigned && (size_t)c->cond_row_count >
            IRON_LOAN_COND_WORDS / (2 * (size_t)c->conds.count) / (size_t)c->col_words)
        c->conds.count = c->conds.unassigned;
    c->cond_count = c->conds.count;
    size_t lits = 2 * (size_t)c->cond_count, room = IRON_LOAN_COND_WORDS / lits / (size_t)c->col_words;
    if ((size_t)c->cond_row_count > room) c->cond_row_count = 0;
    /* The handle of a task, in the room that is left: what its body reads
     * under a condition only (task_conditions). */
    for (int row = 0; c->conds.unassigned && row < c->n && (size_t)c->cond_row_count < room; row++)
        if (c->cond_row[row] < 0 && is_task_type(c->type[row])) c->cond_row[row] = c->cond_row_count++;
    size_t words = 1 + lits * (size_t)c->row_words +
                   lits * (size_t)c->cond_row_count * (size_t)c->col_words;
    if (c->state_bytes > SIZE_MAX - 8 - words * sizeof(uint64_t)) iron_oom_abort("borrow path conditions");
    c->state_bytes = (c->state_bytes + 7) & ~(size_t)7;
    c->cond_offset = c->state_bytes / sizeof(uint64_t);
    c->state_bytes += words * sizeof(uint64_t);
}

/* `row` dangles from here on this path, because the origin of column `col`
 * ended (-1: for another reason, which no condition qualifies); `was`: it
 * dangled already. A row is qualified by a literal while every end that
 * reached it happened where the literal held, or ended a borrow that was
 * made only where it held. */
static void cond_mark(const Loans *c, void *state, int row, int col, bool was) {
    if (!c->cond_count) return;
    uint64_t known = cond_known(c, state)[0];
    for (int lit = 0; lit < 2 * c->cond_count; lit++) {
        uint64_t *rows = cond_rows(c, state, lit);
        const uint64_t *only = cond_loans(c, state, lit, row);
        bool holds = col >= 0 && (((known >> lit) & 1) || (only && test(only, col)));
        if (holds && (!was || test(rows, row))) set(rows, row);
        else clear(rows, row);
    }
}

/* Both a condition and its opposite hold: no run comes this way.
 *
 *     defer { if not keep { h.a = mk(3) } }
 *     if keep { return h.a.cell() }        -- the `defer` changes nothing */
static bool cond_impossible(const Loans *c, void *state) {
    if (!c->cond_count) return false;
    uint64_t known = cond_known(c, state)[0];
    return (known & (known >> 1) & UINT64_C(0x5555555555555555)) != 0;
}

static void cond_copy(const Loans *c, void *state, int to, int from) {
    for (int lit = 0; lit < 2 * c->cond_count; lit++) {
        uint64_t *rows = cond_rows(c, state, lit);
        if (test(rows, from)) set(rows, to); else clear(rows, to);
    }
}

/* The literal holds from here: what dangles, or was borrowed, only where
 * its opposite held does not dangle, or is not borrowed, on this path. */
static void cond_hold(const Loans *c, void *state, int lit) {
    uint64_t *opposite = cond_rows(c, state, lit ^ 1);
    uint64_t *some = dang_some(c, state), *all = dang_all(c, state);
    for (int w = 0; w < c->row_words; w++) {
        some[w] &= ~opposite[w];
        all[w] &= ~opposite[w];
        opposite[w] = 0;
    }
    for (int row = 0; c->cond_row_count && row < c->rows; row++) {
        uint64_t *only = cond_loans(c, state, lit ^ 1, row);
        for (int w = 0; only && w < c->col_words; w++) {
            ((uint64_t *)state)[(size_t)row * (size_t)c->col_words + (size_t)w] &= ~only[w];
            only[w] = 0;
        }
    }
    cond_known(c, state)[0] |= UINT64_C(1) << lit;
}

static void ls_assume(Iron_Flow *f, void *state, const Iron_Node *condition, bool truth) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    if (!c->cond_count) return;
    uint32_t holds = iron_path_conditions_decided(&c->conds, condition, truth);
    for (int lit = 0; lit < 2 * c->cond_count; lit++)
        if ((holds >> lit) & 1) cond_hold(c, state, lit);
}

/* The binding is declared or assigned: a condition over it is a new question. */
static void cond_declare(const Loans *c, void *state, Iron_FlowBinding b) {
    uint32_t gone = iron_path_conditions_declared(&c->conds, b);
    for (int i = 0; gone && i < c->cond_count; i++) {
        if (!((gone >> (2 * i)) & 1)) continue;
        cond_known(c, state)[0] &= ~(UINT64_C(3) << (2 * i));
        memset(cond_rows(c, state, 2 * i), 0, sizeof(uint64_t) * 2 * (size_t)c->row_words);
        if (c->cond_row_count)
            memset(cond_rows(c, state, 2 * c->cond_count) +
                       2 * (size_t)i * (size_t)c->cond_row_count * (size_t)c->col_words,
                   0, sizeof(uint64_t) * 2 * (size_t)c->cond_row_count * (size_t)c->col_words);
    }
}

/* At a join a borrow is qualified by a literal when it is on each side that
 * has the borrow; on a side where the literal is known every borrow is. */
static bool cond_join_loans(const Loans *c, void *dst, const void *src, uint64_t dst_known,
                            uint64_t src_known) {
    bool changed = false;
    for (int row = 0; c->cond_row_count && row < c->rows; row++) {
        if (c->cond_row[row] < 0) continue;
        const uint64_t *dl = row_loans(c, dst, row), *sl = row_loans(c, src, row);
        for (int lit = 0; lit < 2 * c->cond_count; lit++) {
            uint64_t *d = cond_loans(c, dst, lit, row);
            const uint64_t *s = cond_loans(c, (void *)src, lit, row);
            uint64_t dk = (dst_known >> lit) & 1 ? UINT64_MAX : 0;
            uint64_t sk = (src_known >> lit) & 1 ? UINT64_MAX : 0;
            for (int w = 0; w < c->col_words; w++) {
                uint64_t next = (d[w] | dk | ~dl[w]) & (s[w] | sk | ~sl[w]) & (dl[w] | sl[w]);
                if (next != d[w]) { d[w] = next; changed = true; }
            }
        }
    }
    return changed;
}

/* A row that dangles is qualified at a join as a borrow is. */
static bool cond_join(const Loans *c, void *dst, const void *src) {
    if (!c->cond_count) return false;
    uint64_t *known = cond_known(c, dst);
    uint64_t dst_known = known[0], src_known = cond_known(c, (void *)src)[0];
    bool changed = cond_join_loans(c, dst, src, dst_known, src_known);
    if (dst_known & ~src_known) { known[0] = dst_known & src_known; changed = true; }
    const uint64_t *d_some = dang_some(c, dst), *d_all = dang_all(c, dst);
    const uint64_t *s_some = dang_some(c, (void *)src), *s_all = dang_all(c, (void *)src);
    for (int lit = 0; lit < 2 * c->cond_count; lit++) {
        uint64_t *d = cond_rows(c, dst, lit);
        const uint64_t *s = cond_rows(c, (void *)src, lit);
        uint64_t dk = (dst_known >> lit) & 1 ? UINT64_MAX : 0;
        uint64_t sk = (src_known >> lit) & 1 ? UINT64_MAX : 0;
        for (int w = 0; w < c->row_words; w++) {
            uint64_t dd = d_some[w] | d_all[w], sd = s_some[w] | s_all[w];
            uint64_t next = (d[w] | dk | ~dd) & (s[w] | sk | ~sd) & (dd | sd);
            if (next != d[w]) { d[w] = next; changed = true; }
        }
    }
    return changed;
}

static void ls_init(Iron_Flow *f, void *state) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    memset(state, 0, c->state_bytes);
    iron_rc_init(c->rc_locals, rc_sets(c, state));
    /* What the caller's `self`, and what each pointer parameter points to,
     * carried on entry. */
    for (int row = c->n + 1; row < c->rows; row++)
        if (c->ccol && c->ccol[row] >= 0) set(row_loans_mut(c, state, row), c->ccol[row]);
}

static void ls_copy(Iron_Flow *f, void *dst, const void *src) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    memcpy(dst, src, c->state_bytes);
}

static const Iron_Node **guard_values(const Loans *c, void *state) {
    return (const Iron_Node **)((unsigned char *)state + c->guard_offset);
}

static bool same_lock(const Iron_Node *a, const Iron_Node *b) {
    Iron_FlowBinding x = iron_flow_ident_binding(a);
    return x.decl && iron_flow_binding_eq(x, iron_flow_ident_binding(b));
}

/* A last-handle loan of a task that one side of a join does not have,
 * because the task reads the object only where a literal holds and that side
 * is where it does not: still definite where the literal holds. Called after
 * cond_join, before the loans of `d` change; `*_known`: as it was before. */
static uint64_t task_loans_kept(const Loans *c, void *d_state, int row, int word, uint64_t d, uint64_t s,
                                uint64_t d_known, uint64_t s_known) {
    uint64_t kept = 0;
    if (d == s || !c->cond_row_count || row >= c->n || !is_task_type(c->type[row])) return 0;
    for (int lit = 0; lit < 2 * c->cond_count; lit++) {
        const uint64_t *only = cond_loans(c, d_state, lit, row);
        if (!only) return 0;
        uint64_t lacks = ((d_known >> (lit ^ 1)) & 1 ? ~d : 0) | ((s_known >> (lit ^ 1)) & 1 ? ~s : 0);
        kept |= only[word] & lacks;
    }
    return kept;
}

static bool ls_join(Iron_Flow *f, void *dst, const void *src) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    uint64_t d_known = c->cond_count ? cond_known(c, dst)[0] : 0;
    uint64_t s_known = c->cond_count ? cond_known(c, (void *)src)[0] : 0;
    uint64_t *d = (uint64_t *)dst;
    const uint64_t *s = (const uint64_t *)src;
    size_t all_from = (size_t)c->rows * (size_t)c->col_words + (size_t)c->row_words;
    size_t total = c->guard_offset / sizeof(uint64_t);
    /* Before the dangling sets of dst change. */
    bool changed = cond_join(c, dst, src);
    for (size_t i = 0; i < total; i++) {
        /* Dangling on every path only if it is on both. */
        uint64_t next = i >= all_from ? (d[i] & s[i]) : (d[i] | s[i]);
        /* A possible borrow on one branch cannot establish a last-handle
         * use on another. Local rc columns follow only definite loans. */
        if (c->rc_locals && i < (size_t)c->rows * c->col_words) {
            int first = c->rc_first / 64;
            int word = (int)(i % c->col_words);
            uint64_t mask = word < first ? 0 : word == first ? UINT64_MAX << (c->rc_first % 64)
                                                             : UINT64_MAX;
            next &= ~mask | (d[i] & s[i]) |
                    task_loans_kept(c, dst, (int)(i / (size_t)c->col_words), word, d[i], s[i], d_known, s_known);
        }
        if (next != d[i]) { d[i] = next; changed = true; }
    }
    const Iron_Node **guards = guard_values(c, dst);
    const Iron_Node *const *incoming = (const Iron_Node *const *)((const unsigned char *)src + c->guard_offset);
    for (ptrdiff_t i = 0; i < hmlen(c->guards); i++) {
        if (guards[i] && guards[i] != incoming[i] && !same_lock(guards[i], incoming[i])) {
            guards[i] = NULL;
            changed = true;
        }
    }
    return iron_rc_join(c->rc_locals, rc_sets(c, dst), (const unsigned char *)src + c->rc_offset)
           || changed;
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

/* The handle of a task. It holds what the task uses (#2339). */
static bool is_task_type(const Iron_Type *t) {
    t = strip(t);
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
           strcmp(t->object.decl->name, "IronTaskHandle") == 0;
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
            if (is_task_type(t)) return true;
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

/* Can a value of this type hold a pointer, a function value or an
 * interface value, looking inside enums too? (can_carry answers yes for
 * every enum with a payload, in an object too; this is for the operand of
 * `try`, a Result, and for the result of a function value.) */
typedef struct HeldType {
    const Iron_Type *type;
    const struct HeldType *outer;
} HeldType;

static bool implementor_holds_function(Loans *c, const char *name);

/* `fns`: only a function value counts, and what may be one (a `T`). */
static bool may_hold_in(const Iron_Type *t, const HeldType *outer, int depth, Loans *fns) {
    if (!t) return false;
    if (depth > 32) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_PTR:
            return !fns || may_hold_in(t->ptr.pointee, outer, depth + 1, fns);
        case IRON_TYPE_INTERFACE:
            return !fns || implementor_holds_function(fns, t->interface.decl ? t->interface.decl->name : NULL);
        case IRON_TYPE_VIEW: case IRON_TYPE_FUNC: case IRON_TYPE_GENERIC_PARAM:
            return true;
        case IRON_TYPE_NULLABLE: return may_hold_in(t->nullable.inner, outer, depth, fns);
        case IRON_TYPE_ARRAY:    return may_hold_in(t->array.elem, outer, depth, fns);
        case IRON_TYPE_RC:       return may_hold_in(t->rc.inner, outer, depth, fns);
        case IRON_TYPE_WEAK_RC:  return may_hold_in(t->weak_rc.inner, outer, depth, fns);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (may_hold_in(t->tuple.elem_types[i], outer, depth, fns)) return true;
            return false;
        case IRON_TYPE_ENUM: case IRON_TYPE_OBJECT:
            break;
        default:
            return false;
    }
    /* A type inside itself (a list of its own kind) adds nothing. */
    for (const HeldType *h = outer; h; h = h->outer)
        if (h->type == t || iron_type_equals(h->type, t)) return false;
    const HeldType here = { t, outer };
    if (t->kind == IRON_TYPE_ENUM) {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) return true;
        if (!ed->has_payloads) return false;
        if (!t->enu.variant_payload_types) return true;
        for (int i = 0; i < ed->variant_count; i++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
            if (!ev || !t->enu.variant_payload_types[i]) continue;
            for (int k = 0; k < ev->payload_count; k++) {
                const Iron_Type *pt = t->enu.variant_payload_types[i][k];
                if (!pt || may_hold_in(pt, &here, depth + 1, fns)) return true;
            }
        }
        return false;
    }
    if (may_hold_in(t->object.elem, &here, depth + 1, fns) ||
        may_hold_in(t->object.elem2, &here, depth + 1, fns)) return true;
    const Iron_ObjectDecl *od = t->object.decl;
    if (!od) return fns || can_carry(t, 0);
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Node *fn = od->fields[i];
        if (!fn || fn->kind != IRON_NODE_FIELD) continue;
        const Iron_Field *fd = (const Iron_Field *)fn;
        const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
        if (!ft && fd->type_ann) return true;   /* not resolved: assume it can */
        if (may_hold_in(ft, &here, depth + 1, fns)) return true;
    }
    return false;
}

/* May a value of the interface `name` be an object that holds a function
 * value? Each interface on the way is asked once: a second time adds
 * nothing. An object that extends another counts for every interface. */
static bool implementor_holds_function(Loans *c, const char *name) {
    if (!name || !c->program) return true;
    for (int i = 0; i < (int)arrlen(c->ifaces_asked); i++)
        if (strcmp(c->ifaces_asked[i], name) == 0) return false;
    arrput(c->ifaces_asked, name);
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)c->program->decls[i];
        if (!od || od->kind != IRON_NODE_OBJECT_DECL) continue;
        bool one = od->extends_name != NULL;
        for (int k = 0; !one && od->implements_names && k < od->implements_count; k++) {
            /* (`Src` for an instance of a generic `Src[T]` as well.) */
            const char *n = od->implements_names[k];
            size_t len = n ? strlen(n) : 0, own = strlen(name);
            one = n && strncmp(n, name, len < own ? len : own) == 0;
        }
        for (int k = 0; one && k < od->field_count; k++) {
            const Iron_Field *fd = (const Iron_Field *)od->fields[k];
            if (!fd || fd->kind != IRON_NODE_FIELD) continue;
            const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
            if (!ft || may_hold_in(ft, NULL, 0, c)) return true;
        }
    }
    return false;
}

static bool may_hold_function(Loans *c, const Iron_Type *t) {
    arrsetlen(c->ifaces_asked, 0);
    return !t || may_hold_in(t, NULL, 0, c);
}

bool iron_borrow_interface_holds_function(Iron_Program *program, const Iron_Type *iface) {
    Loans c;
    memset(&c, 0, sizeof(c));
    c.program = program;
    bool holds = may_hold_function(&c, iface);
    arrfree(c.ifaces_asked);
    return holds;
}

static bool may_hold_borrow(const Iron_Type *t) { return may_hold_in(t, NULL, 0, NULL); }

/* An object with a field declared as a view. The declaration is E0369 on
 * every build, so what such a value is stored in is not reported again. */
static bool has_view_field(const Iron_Type *t) {
    t = strip(t);
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) return false;
    const Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Node *fn = od->fields[i];
        if (!fn || fn->kind != IRON_NODE_FIELD) continue;
        const Iron_Field *fd = (const Iron_Field *)fn;
        const Iron_Type *ft = strip(fd->resolved_type ? fd->resolved_type : fd->field_type_cached);
        if (ft && ft->kind == IRON_TYPE_VIEW) return true;
    }
    return false;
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

/* The row an identifier names: its binding, or the implicit `self`. */
static int binding_of(const Loans *c, const Iron_Node *ident) {
    if (!ident || ident->kind != IRON_NODE_IDENT) return -1;
    int idx = iron_flow_binding_index(c->table, iron_flow_ident_binding(ident));
    if (idx < 0 && c->self_row >= 0) {
        const Iron_Ident *id = (const Iron_Ident *)ident;
        if (id->name && strcmp(id->name, "self") == 0 && id->resolved_sym &&
            id->resolved_sym->decl_node == c->root)
            return c->self_row;
    }
    return idx;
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

/* ── Calls ───────────────────────────────────────────────────────────────── */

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

/* The declaration a call or a construction runs, with its summary. */
typedef struct {
    const Iron_Node          *decl;   /* NULL: not a declaration of the program */
    const Iron_BorrowSummary *s;
    bool                      ctor;   /* an `init`: its `self` is the result */
} Callee;

static Callee callee_of(Loans *c, const Iron_Node *call) {
    Callee k = { NULL, NULL, false };
    k.decl = iron_borrow_call_target(c->summaries, call);
    k.ctor = k.decl && k.decl->kind == IRON_NODE_METHOD_DECL &&
             ((const Iron_MethodDecl *)k.decl)->is_init;
    k.s = k.decl ? iron_borrow_summary_of(c->summaries, k.decl) : NULL;
    if (!k.s) k.decl = NULL;
    return k;
}

/* The slot of argument `arg` of a call to `k`, and its parameter when the
 * callee declares one for it. -1 when the summary has no slot for it. */
static int arg_slot(const Callee *k, int arg, const Iron_Param **param) {
    *param = NULL;
    if (arg == IRON_LOAN_RECEIVER) return k->ctor ? -1 : iron_borrow_summary_self_slot(k->s);
    Iron_Node **params = NULL;
    int count = 0, recv = 0;
    if (k->decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)k->decl;
        params = md->params;
        count = md->param_count;
        recv = iron_method_recv_count(md);
    } else if (k->decl->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)k->decl)->params;
        count = ((const Iron_FuncDecl *)k->decl)->param_count;
    }
    int at = recv + arg;
    if (at < 0 || at >= count) return -1;
    if (params[at] && params[at]->kind == IRON_NODE_PARAM) *param = (const Iron_Param *)params[at];
    return iron_borrow_summary_slot(k->s, k->decl, at);
}

static bool param_by_ref(const Iron_Param *p) {
    if (!p) return false;
    const Iron_Type *t = strip(p->resolved_type);
    return p->is_var || (t && t->kind == IRON_TYPE_PTR) || iron_type_lent_part(p->resolved_type);
}

/* Argument `arg` of a call or a construction; NULL for the receiver. */
static const Iron_Node *call_arg(const Iron_Node *call, int arg) {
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
    return arg >= 0 && arg < argc ? args[arg] : NULL;
}

/* A pointer or a view given to a parameter that is not declared as one (a
 * generic `T`, as in `Channel.send(value: T)`): the pointer is the value,
 * so what the value carries includes what it points to. */
static bool pointer_as_value(const Iron_Node *arg_expr, int arg, const Iron_Param *param) {
    if (arg == IRON_LOAN_RECEIVER || !arg_expr || !param) return false;
    const Iron_Type *at = strip(expr_type(arg_expr));
    const Iron_Type *pt = strip(param->resolved_type);
    if (!at || (at->kind != IRON_TYPE_PTR && at->kind != IRON_TYPE_VIEW)) return false;
    if (pt) return pt->kind == IRON_TYPE_GENERIC_PARAM;
    /* A stub whose signature was not resolved (`func [T].reduce[U](init: U,
     * ...)`): a bare name that takes a pointer is a type parameter. */
    const Iron_TypeAnnotation *ann = (const Iron_TypeAnnotation *)param->type_ann;
    return ann && ann->kind == IRON_NODE_TYPE_ANNOTATION && ann->name && !ann->is_pointer &&
           !ann->is_array && !ann->is_func && !ann->is_tuple && ann->generic_arg_count == 0 &&
           strcmp(ann->name, "View") != 0 && strcmp(ann->name, "ViewMut") != 0 &&
           strcmp(ann->name, "Bytes") != 0;
}

/* `f(x)` where `f` is a value: a parameter, a local, a field. */
static bool is_fn_value_call(const Iron_Node *call) {
    if (!call || call->kind != IRON_NODE_CALL) return false;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
    if (ce->desugared || ce->is_primitive_cast || !ce->callee) return false;
    const Iron_Type *t = strip(expr_type(ce->callee));
    if (!t || t->kind != IRON_TYPE_FUNC) return false;
    if (ce->callee->kind != IRON_NODE_IDENT) return true;
    const Iron_Symbol *sym = ((const Iron_Ident *)ce->callee)->resolved_sym;
    return sym && (sym->sym_kind == IRON_SYM_VARIABLE || sym->sym_kind == IRON_SYM_PARAM ||
                   sym->sym_kind == IRON_SYM_FIELD);
}

/* `x.f(y)` where `f` is a field of `x` that holds a function value, and no
 * method of that name. The parser makes it a method call, which
 * is_fn_value_call() does not see. */
static bool is_fn_field_call(const Loans *c, const Iron_Node *call) {
    if (!call || call->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Type *t = mc->object ? strip(expr_type(mc->object)) : NULL;
    while (t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_RC))
        t = strip(t->kind == IRON_TYPE_PTR ? t->ptr.pointee : t->rc.inner);
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!od || !od->name || !mc->method || iron_borrow_method_decl(c->summaries, od->name, mc->method))
        return false;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || f->kind != IRON_NODE_FIELD || !f->name || strcmp(f->name, mc->method) != 0) continue;
        const Iron_Type *ft = strip(f->resolved_type);
        return ft && ft->kind == IRON_TYPE_FUNC;
    }
    return false;
}

static bool list_result(const Iron_MethodCallExpr *mc) {
    const Iron_BorrowBuiltin *b = iron_borrow_builtin(IRON_BORROW_BUILTIN_LIST, mc->method);
    return b && strstr(b->summary, "self>result") && b->summary[0] != '&';
}

/* The built-in table a `Map` or a `Set` receiver resolves its methods in,
 * or -1 for any other type. */
static int table_recv(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return -1;
    if (strcmp(t->object.decl->name, "Map") == 0) return IRON_BORROW_BUILTIN_MAP;
    if (strcmp(t->object.decl->name, "Set") == 0) return IRON_BORROW_BUILTIN_SET;
    return -1;
}

/* Does the summary text of a built-in say `from>to`? */
static bool builtin_flows(const char *summary, const char *from, const char *to) {
    size_t fl = strlen(from), tl = strlen(to);
    for (const char *p = summary; p && *p;) {
        while (*p == ' ' || *p == ',') p++;
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == fl + 1 + tl && strncmp(p, from, fl) == 0 && p[fl] == '>' &&
            strncmp(p + fl + 1, to, tl) == 0)
            return true;
        p = end;
    }
    return false;
}

/* The name the built-in gives argument `arg` ("self" for the receiver). */
static bool builtin_param(const Iron_BorrowBuiltin *b, int arg, char *out, size_t size) {
    if (arg == IRON_LOAN_RECEIVER) {
        snprintf(out, size, "self");
        return true;
    }
    const char *p = b->params;
    for (int i = 0; p && *p; i++) {
        while (*p == ' ' || *p == ',') p++;
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (i == arg) {
            if (len == 0 || len >= size) return false;
            memcpy(out, p, len);
            out[len] = '\0';
            return true;
        }
        p = end;
    }
    return false;
}

/* `b.copy()` of an object, with no `copy` block of the program. */
static bool copies_object(const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = mc->object ? strip(expr_type(mc->object)) : NULL;
    return mc->is_builtin_copy && t && t->kind == IRON_TYPE_OBJECT;
}

/* What does `call` do with argument `arg` (IRON_LOAN_RECEIVER for the
 * receiver)? The callee's summary answers. Three operations of the
 * language itself have no declaration: positional construction stores each
 * argument in the new value, and `push` / `insert` store theirs in the
 * list. A function value has no summary either, kept in a field or not:
 * its result is taken to carry what it was given, when a value of its
 * type can (`Result[Int, String]` cannot, may_hold_borrow). Anything else that is not a declaration of the
 * program has the default, which keeps nothing. */
static Iron_LoanCallEffect call_effect(Loans *c, const Iron_Node *call, int arg) {
    Iron_LoanCallEffect e;
    memset(&e, 0, sizeof(e));
    if (!call) return e;
    if (call->kind != IRON_NODE_METHOD_CALL) {
        if (arg != IRON_LOAN_RECEIVER && is_positional_construction(c, call)) {
            e.to_result = e.plain = true;
            return e;
        }
    } else {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        if (mc->is_memberwise) {
            e.to_result = e.plain = arg != IRON_LOAN_RECEIVER;
            return e;
        }
        if (mc->moves_binding || mc->take_rejected || mc->moves_place || mc->is_task_take) {
            /* `x.take()` (#1473): the result is the value x held, with
             * everything it borrows. */
            e.to_result = e.plain = arg == IRON_LOAN_RECEIVER;
            return e;
        }
        const Iron_Type *rt = mc->object ? strip(expr_type(mc->object)) : NULL;
        if (copies_object(mc)) {
            /* The copy holds the pointers the object holds (#2278). */
            e.to_result = e.plain = arg == IRON_LOAN_RECEIVER;
            return e;
        }
        if (rt && rt->kind == IRON_TYPE_ARRAY && mc->method) {
            if (arg == mc->arg_count - 1 && arg >= 0 && iron_list_method_stores(mc->method))
                e.to_receiver = e.plain = true;
            /* `map`, `filter`, `reduce`: declared by the library, read
             * below like any other callee. */
            if (!iron_borrow_method_decl(c->summaries, "__Array", mc->method)) return e;
        }
        /* `Map` and `Set` methods have no declaration: their summaries are
         * the built-in table's. `m.put(k, p)` keeps `p` in `m`, `m.get(k)`
         * hands out what `m` holds. */
        int table = rt && mc->method ? table_recv(rt) : -1;
        const Iron_BorrowBuiltin *b =
            table >= 0 ? iron_borrow_builtin((Iron_BorrowBuiltinRecv)table, mc->method) : NULL;
        if (b && !iron_borrow_call_target(c->summaries, call)) {
            char name[32];
            if (builtin_param(b, arg, name, sizeof(name))) {
                e.to_receiver = arg != IRON_LOAN_RECEIVER && builtin_flows(b->summary, name, "self");
                e.to_result = builtin_flows(b->summary, name, "result");
                e.plain = e.to_receiver || e.to_result;
            }
            return e;
        }
    }
    /* A pointer sent to another thread is the thread rule's report (B7,
     * E0379): the channel is not also followed as a holder of it. A summary
     * still says what the function does with its parameter. */
    if (!c->infer && arg == 0 &&
        iron_borrow_send_crosses_threads(c->fn, c->program, c->summaries, call))
        return e;
    Callee k = callee_of(c, call);
    if (!k.decl) {
        if (arg != IRON_LOAN_RECEIVER && (is_fn_value_call(call) || is_fn_field_call(c, call)) &&
            may_hold_borrow(expr_type(call)))
            e.to_result = e.plain = true;
        return e;
    }
    const Iron_Param *param;
    int slot = arg_slot(&k, arg, &param);
    if (slot < 0) return e;
    const Iron_BorrowParamSummary *p = iron_borrow_summary_param(k.s, slot);
    int self = iron_borrow_summary_self_slot(k.s);
    e.callee = k.decl;
    e.param_name = p->name;
    e.by_ref = arg == IRON_LOAN_RECEIVER || param_by_ref(param);
    e.to_result = p->to_result;
    e.to_result_direct = p->to_result &&
                         (iron_borrow_summary_direct(k.s, slot, IRON_BORROW_FACT_TO_RESULT) ||
                          pointer_as_value(call_arg(call, arg), arg, param));
    e.cause = p->cause[IRON_BORROW_FACT_TO_RESULT];
    bool to_self = self >= 0 && slot != self && iron_borrow_summary_flows(k.s, slot, self);
    if (k.ctor) {
        /* What an `init` keeps in `self` is in the constructed value. */
        if (to_self) {
            if (!e.to_result) e.cause = p->cause[IRON_BORROW_FACT_TO_PARAM];
            e.to_result = true;
            if (iron_borrow_summary_direct(k.s, slot, IRON_BORROW_FACT_TO_PARAM) ||
                pointer_as_value(call_arg(call, arg), arg, param))
                e.to_result_direct = true;
        }
    } else {
        e.to_receiver = to_self;
    }
    e.escapes = p->escapes;
    e.restructures = p->restructures;
    e.resets = p->resets;
    return e;
}

/* ── What an expression borrows from ─────────────────────────────────────── */

static void or_into(const Loans *c, uint64_t *dst, const uint64_t *src) {
    for (int i = 0; i < c->col_words; i++) dst[i] |= src[i];
}

static void loans_of(Loans *c, void *state, const Iron_Node *e, uint64_t *out, int depth);

/* ── Field rows ──────────────────────────────────────────────────────────── */

static bool is_frow(const Loans *c, int row) { return row >= c->frow_base && row < c->rows; }

/* The row of field `field` of binding `idx`, or -1 when it has none. */
static int frow_of(const Loans *c, int idx, const char *field) {
    if (idx < 0 || idx >= c->n || !c->frow_first || c->frow_first[idx] < 0 || !field) return -1;
    /* A value in an arena borrows from the arena as a whole. */
    if (c->kind[idx] == KIND_ARENA_VALUE || c->kind[idx] == KIND_MARK) return -1;
    for (int r = c->frow_first[idx]; r < c->rows && c->frows[r - c->frow_base].owner == idx; r++)
        if (strcmp(c->frows[r - c->frow_base].field, field) == 0) return r;
    return -1;
}

/* A whole-object fact identifies a field only when there is just one
 * field that can carry it. Unknown field types also count as candidates. */
static bool ambiguous_fields(const Iron_Type *t) {
    t = strip(t);
    if (t && t->kind == IRON_TYPE_PTR) t = strip(t->ptr.pointee);
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) return false;
    const Iron_ObjectDecl *od = t->object.decl;
    int count = 0;
    for (int k = 0; k < od->field_count; k++) {
        const Iron_Field *fd = (const Iron_Field *)od->fields[k];
        if (!fd || fd->kind != IRON_NODE_FIELD) continue;
        const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
        if ((!ft || can_carry(ft, 1)) && ++count > 1) return true;
    }
    return false;
}

/* At a field selection, choose its row if available. With no row, a
 * projection from a value with competing fields has no proven origin. */
static int projected_row(const Loans *c, const Iron_Node *place, int root) {
    for (const Iron_Node *e = place; e;) {
        if (e->kind == IRON_NODE_INDEX) { e = ((const Iron_IndexExpr *)e)->object; continue; }
        if (e->kind != IRON_NODE_FIELD_ACCESS) break;
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        if (!fa->object) return -1;
        if (fa->object->kind == IRON_NODE_IDENT) {
            int fr = frow_of(c, root, fa->field);
            if (fr >= 0) return fr;
        }
        if (ambiguous_fields(expr_type(fa->object))) return -1;
        e = fa->object;
    }
    return root;
}

static uint64_t *scratch(Loans *c) {
    uint64_t *s = (uint64_t *)iron_arena_alloc(c->arena, sizeof(uint64_t) * (size_t)c->col_words,
                                               _Alignof(uint64_t));
    if (s) memset(s, 0, sizeof(uint64_t) * (size_t)c->col_words);
    return s;
}

/* Is what borrows from this column a pointer to a row of this function:
 * a local, or what a parameter stands for in the caller? */
static bool follows(const Loans *c, int col) {
    if (c->rc_locals && col >= c->rc_first) return false;
    int owner = c->col_owner[col];
    if (owner < 0) return false;
    if (c->col_addr[col]) return true;
    return owner < c->n && c->kind[owner] == KIND_STACK;
}

/* What is read through pointers that borrow from `from`: what the rows
 * they point to carry. A column that is not followed stands for itself. */
static void deref(Loans *c, void *state, const uint64_t *from, uint64_t *out) {
    for (int col = 0; col < c->cols; col++) {
        if (!test(from, col)) continue;
        if (follows(c, col)) or_into(c, out, row_loans(c, state, c->col_owner[col]));
        else set(out, col);
    }
}

/* The root of a place and whether a step to it goes through a pointer or a
 * view. -1 when the root is not a row. */
static int place_root(const Loans *c, const Iron_Node *place, bool *through, bool *aggregates) {
    const Iron_Node *e = place;
    *through = false;
    *aggregates = true;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        const Iron_Node *obj = e->kind == IRON_NODE_FIELD_ACCESS
                                   ? ((const Iron_FieldAccess *)e)->object
                                   : ((const Iron_IndexExpr *)e)->object;
        const Iron_Type *t = obj ? strip(expr_type(obj)) : NULL;
        if (t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW)) *through = true;
        else if (!is_value_aggregate(t)) *aggregates = false;
        e = obj;
    }
    return binding_of(c, e);
}

static bool holds_handle(const Iron_Type *t);
static bool may_hold_handle(const Iron_Program *program, const Iron_Type *t, int depth);
static bool decl_may_hold_handle(const Iron_Program *program, const Iron_ObjectDecl *od, int depth);

/* The object this handle definitely reaches, or -1 if it may have escaped. */

static int rc_handle_col(const Loans *c, void *state, const Iron_Node *handle) {
    if (!c->rc_col || !handle) return -1;
    /* A handle kept in a place of a local aggregate, gone through. */
    Iron_PlaceEvent ev = iron_place_event(c->agg_places, handle);
    if (ev.use == IRON_PLACE_THROUGH && ev.top == handle &&
        iron_rc_holder(c->rc_locals, iron_place_at(c->agg_places, ev.slot)->store)) {
        const Iron_Type *t = strip(expr_type(handle));
        if (!t || t->kind != IRON_TYPE_RC || !t->rc.inner ||
            t->rc.inner->kind != IRON_TYPE_OBJECT || may_hold_handle(c->program, t->rc.inner, 0)) return -1;
        int site = iron_rc_identity(c->rc_locals, rc_sets(c, state),
                                    iron_place_at(c->agg_places, ev.slot)->store);
        return site >= 0 ? c->rc_first + site : -1;
    }
    if (handle->kind == IRON_NODE_IDENT) {
        const Iron_Type *t = strip(expr_type(handle));
        if (!t || t->kind != IRON_TYPE_RC || !t->rc.inner ||
            t->rc.inner->kind != IRON_TYPE_OBJECT || may_hold_handle(c->program, t->rc.inner, 0)) return -1;
        int site = iron_rc_identity(c->rc_locals, rc_sets(c, state),
                                    iron_flow_ident_binding(handle).decl);
        return site >= 0 ? c->rc_first + site : -1;
    }
    if (handle->kind != IRON_NODE_FIELD_ACCESS) return -1;
    const Iron_Node *obj = ((const Iron_FieldAccess *)handle)->object;
    if (!obj || obj->kind != IRON_NODE_IDENT) return -1;
    int idx = binding_of(c, obj);
    if (idx < 0 || idx >= c->n || c->rc_state[idx] != RC_SOLE_BORROWED || !c->rc_field[idx])
        return -1;
    return c->rc_col[idx];
}

/* Is indexing a value of this type reading an element of a growable list:
 * the list itself, or a pointer or an `rc` handle to one? */
static bool is_element_step(const Iron_Type *t) {
    t = strip(t);
    if (t && t->kind == IRON_TYPE_PTR) t = strip(t->ptr.pointee);
    else if (t && t->kind == IRON_TYPE_RC) t = strip(t->rc.inner);
    /* An element reached through a view is the same element by its other
     * name (#2747): what the view is a view of may be such a list. */
    if (t && t->kind == IRON_TYPE_VIEW) return true;
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0;
}

static int narrowed_var(const Loans *c, const Iron_Node *x);
static int plain_root(const Loans *c, const Iron_Node *place);

/* The storage `place` names, as a set of origins: the address of it, or a
 * view of it, borrows from these. */
static void place_loans(Loans *c, void *state, const Iron_Node *place, uint64_t *out) {
    const Iron_Node *through = NULL; /* the pointer or view supplying the storage */
    const Iron_Node *e = place;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        const Iron_Node *obj = e->kind == IRON_NODE_FIELD_ACCESS
                                   ? ((const Iron_FieldAccess *)e)->object
                                   : ((const Iron_IndexExpr *)e)->object;
        const Iron_Type *t = obj ? strip(expr_type(obj)) : NULL;
        if (!t) return;
        if (t->kind == IRON_TYPE_RC) {
            /* Inside an `rc` object: it lives while a handle does. */
            int col = rc_handle_col(c, state, obj);
            if (col >= 0) set(out, col);
            return;
        }
        if (e->kind == IRON_NODE_INDEX && is_element_step(t)) {
            /* An element of a growable list is lent for one call (manual
             * 6.4): its address borrows from that call, whatever the list
             * is and wherever it lives. */
            if (c->elems && c->elem_col >= 0) {
                const Iron_Node *root = obj;
                while (root && (root->kind == IRON_NODE_FIELD_ACCESS || root->kind == IRON_NODE_INDEX))
                    root = root->kind == IRON_NODE_FIELD_ACCESS
                               ? ((const Iron_FieldAccess *)root)->object
                               : ((const Iron_IndexExpr *)root)->object;
                c->elem_list = obj->kind == IRON_NODE_FIELD_ACCESS
                                   ? ((const Iron_FieldAccess *)obj)->field
                               : root && root->kind == IRON_NODE_IDENT
                                   ? ((const Iron_Ident *)root)->name : NULL;
                set(out, c->elem_col);
            }
            return;
        }
        if (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW) {
            if (!through) through = obj;
        } else if (e->kind == IRON_NODE_INDEX) {
            if (t->kind != IRON_TYPE_ARRAY || t->array.size < 0) return;
        } else if (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_TUPLE) {
            return;         /* an `rc` object, an interface value: not followed */
        }
        e = obj;
    }
    int idx = binding_of(c, e);
    if (idx < 0) {
        /* Behind a pointer a call returned: `sh.cell().sub` (#2124). */
        if (through && (through->kind == IRON_NODE_CALL || through->kind == IRON_NODE_METHOD_CALL ||
                        through->kind == IRON_NODE_FIELD_ACCESS || through->kind == IRON_NODE_INDEX))
            loans_of(c, state, through, out, 0);
        return;
    }
    /* A place inside a nullable binding also borrows its payload (B3). */
    if (!through && c->payload_col[idx] >= 0 && (e != place || narrowed_var(c, e) >= 0)) set(out, c->payload_col[idx]);
    if (!through && c->kind[idx] == KIND_STACK && c->copy_use) {
        ptrdiff_t copy = hmgeti(c->copy_use, e);
        if (copy >= 0) set(out, c->copy_use[copy].value);
    }
    if (through) {
        loans_of(c, state, through, out, 0);
    } else if (c->kind[idx] == KIND_ARENA_VALUE) {
        or_into(c, out, row_loans(c, state, idx));
    } else if ((c->kind[idx] == KIND_STACK || c->kind[idx] == KIND_HEAP) && c->col_of[idx] >= 0) {
        set(out, c->col_of[idx]);
    } else if (c->slot_of_row[idx] >= 0 && c->col_of[idx] >= 0) {
        set(out, c->col_of[idx]);   /* the caller's storage: `self`, a `var` parameter */
    }
}

/* The type a `var` binding was declared with, or NULL. */
static const Iron_Type *var_decl_type(const Loans *c, int idx) {
    if (idx < 0 || idx >= c->n) return NULL;
    const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
    if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        return vd->declared_type ? vd->declared_type : (vd->init ? expr_type(vd->init) : NULL);
    }
    if (d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var)
        return ((const Iron_Param *)d)->resolved_type;
    return NULL;
}

/* B3: `o` where a `var o: T?` is known not to be null, or `sh` where a
 * `var sh: Shape` is known to hold one implementor. Passed by reference,
 * it is a pointer to the value the variable holds now, which the next
 * assignment replaces. The binding, or -1. */
static int narrowed_var(const Loans *c, const Iron_Node *x) {
    if (!x || x->kind != IRON_NODE_IDENT) return -1;
    int idx = binding_of(c, x);
    const Iron_Type *dt = var_decl_type(c, idx);
    const Iron_Type *et = expr_type(x);
    if (!dt || !et) return -1;
    const Iron_Type *inner = strip(dt);
    if (inner && inner->kind == IRON_TYPE_INTERFACE) {
        const Iron_Type *now = strip(et);
        return now && now->kind == IRON_TYPE_OBJECT ? idx : -1;
    }
    return dt->kind == IRON_TYPE_NULLABLE && et->kind != IRON_TYPE_NULLABLE ? idx : -1;
}

/* The code generator lends the payload for this call when a checked
 * pointer argument addresses a narrowed binding whose storage can change. */
static int narrowed_address(const Loans *c, const Iron_Node *arg) {
    if (arg->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)arg)->op == IRON_OP_IMPLICIT_ADDRESS)
        arg = ((const Iron_UnaryExpr *)arg)->operand;
    else
        return -1;
    return narrowed_var(c, arg);
}

/* A pointer copied from a local or a particular field of a local. */
static int expired_pointer(const Loans *c, void *state, const Iron_Node *e) {
    if (!c->track_call_pointers || !e) return -1;
    const Iron_Type *type = strip(expr_type(e));
    if (!type || type->kind != IRON_TYPE_PTR || type->ptr.is_unchecked) return -1;
    int row = binding_of(c, e);
    if (e->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        int owner = binding_of(c, fa->object);
        if (owner < 0 || owner >= c->n || !c->type[owner] ||
            c->type[owner]->kind != IRON_TYPE_OBJECT) return -1;
        row = projected_row(c, e, owner);
    }
    return row >= 0 && test(expired_rows(c, state), row) ? row : -1;
}

/* An argument as the callee's summary sees it. */
typedef struct {
    uint64_t *own;      /* its own storage: what a pointer points to, the receiver itself */
    uint64_t *carried;  /* what its value, or that storage, carries */
    int       rows[8];  /* the rows a store through it lands in */
    int       row_count;
} ArgSets;

static int store_rows(Loans *c, void *state, const Iron_Node *place, int *rows, int max);
static void into_result(Loans *c, const Iron_Node *call, uint64_t *out);
static void fields_result(Loans *c, void *state, const Iron_Node *call, uint64_t *out);
static void into_stores(Loans *c, Iron_Flow *f, void *state, const Iron_Node *call);

static bool arg_sets(Loans *c, void *state, const Iron_Node *e, bool by_ref, ArgSets *o,
                     int depth) {
    o->own = scratch(c);
    o->carried = scratch(c);
    o->row_count = 0;
    if (!o->own || !o->carried) return false;
    const Iron_Type *t = strip(expr_type(e));
    if (t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW)) {
        loans_of(c, state, e, o->own, depth + 1);
        deref(c, state, o->own, o->carried);
        for (int col = 0; col < c->cols && o->row_count < 8; col++)
            if (test(o->own, col) && follows(c, col)) o->rows[o->row_count++] = c->col_owner[col];
    } else if (by_ref && !(t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC))) {
        c->elems = true;
        place_loans(c, state, e, o->own);
        c->elems = false;
        int narrowed = narrowed_var(c, e);
        if (narrowed >= 0 && c->payload_col[narrowed] >= 0) set(o->own, c->payload_col[narrowed]);
        /* The own storage of an interface value is what the place holds
         * now (#2124). */
        ptrdiff_t held = c->payload_at ? hmgeti(c->payload_at, e) : -1;
        if (held >= 0) set(o->own, c->payload_at[held].value);
        loans_of(c, state, e, o->carried, depth + 1);
        o->row_count = store_rows(c, state, e, o->rows, 8);
    } else {
        loans_of(c, state, e, o->carried, depth + 1);
        /* A method called through an `rc` handle runs on the object. */
        if (by_ref && t && t->kind == IRON_TYPE_RC) {
            int col = rc_handle_col(c, state, e);
            if (col >= 0) set(o->own, col);
        }
    }
    return true;
}

static int capture_binding(const Loans *c, const Iron_CaptureEntry *entry);
static bool is_global_var(const Loans *c, const Iron_Node *ident);
static bool lambda_result(Loans *c, void *state, const Iron_Node *fn, uint64_t *out);
static bool only_runs(Loans *c, const Iron_Node *call, int arg, const Iron_Type *result);
static void shared_captures(Loans *c, void *state, const Iron_Node *fn, uint64_t *out);

/* What the result of `call` takes from argument `arg`, which is `expr`. */
static void result_loans(Loans *c, void *state, const Iron_Node *call, int arg,
                         const Iron_Node *expr, uint64_t *out, int depth) {
    if (!expr) return;
    Iron_LoanCallEffect e = call_effect(c, call, arg);
    if (!e.to_result) return;
    if (e.plain) {
        loans_of(c, state, expr, out, depth + 1);
        return;
    }
    const Iron_Type *rt = expr_type(call);
    if (rt && !can_carry(rt, 0)) return;
    /* A lambda whose result the callee returns gives what it returns. */
    const Iron_Type *ft = strip(expr_type(expr));
    if (expr->kind == IRON_NODE_LAMBDA || (ft && ft->kind == IRON_TYPE_FUNC)) {
        if (only_runs(c, call, arg, rt) && lambda_result(c, state, expr, out)) return;
        shared_captures(c, state, expr, out);
    }
    ArgSets a;
    if (!arg_sets(c, state, expr, e.by_ref, &a, depth)) return;
    /* An unchecked pointer is B5's: where it points is not known here (the
     * storage of a `Box` in a list is not in the list's buffer). */
    const Iron_Type *st = strip(rt);
    if (c->elem_col >= 0 && st && st->kind == IRON_TYPE_PTR && st->ptr.is_unchecked) {
        clear(a.carried, c->elem_col);
        clear(a.own, c->elem_col);
    }
    or_into(c, out, a.carried);
    if (e.to_result_direct) or_into(c, out, a.own);
    c->last_via = (Via){ e.callee, e.cause, IRON_BORROW_FACT_TO_RESULT, e.param_name, NULL };
}

/* What calling a lambda gives, read from its `return`s (lambda_result). */
typedef struct {
    Loans *c;
    void *state;
    uint64_t *out;
    const Iron_LambdaExpr *closure;
    const Iron_AssignStmt **assigns; /* stb_ds: `b = q` in the lambda, for a plain pointer */
    NodeSet *seen;                   /* what was read: a local, a lambda it runs */
    int nested, returns;
    bool called;                     /* in a lambda that this one calls */
    bool known;
} ReturnCtx;

static void result_part(ReturnCtx *x, const Iron_Node *e, bool storage, int depth);
static const Iron_Node *lambda_behind(Loans *c, const Iron_Node *fv);
static void captured_now(Loans *c, void *state, const Iron_Node *lambda, uint64_t *out);

/* A pointer to something that holds no pointer: nothing can be stored
 * behind it that leads to something else. */
static bool flat_pointer(const Iron_Type *t) {
    t = strip(t);
    return t && t->kind == IRON_TYPE_PTR && !may_hold_borrow(t->ptr.pointee);
}

/* What the variable `idx` of the function around the lambda holds now. */
static void outer_name(ReturnCtx *x, const Iron_Node *e, int idx) {
    or_into(x->c, x->out, row_loans(x->c, x->state, idx));
    const Iron_Node *lambda = e ? lambda_behind(x->c, e) : NULL;
    if (lambda) captured_now(x->c, x->state, lambda, x->out);
}

/* What the lambda assigns to the plain pointer `d`. */
static void assigned_values(ReturnCtx *x, const Iron_Node *d, int depth) {
    for (int i = 0; i < (int)arrlen(x->assigns) && x->known; i++)
        if (iron_flow_ident_binding(x->assigns[i]->target).decl == d)
            result_part(x, x->assigns[i]->value, false, depth + 1);
}

static void result_parts(ReturnCtx *x, Iron_Node **parts, int count, int depth) {
    for (int i = 0; i < count; i++) result_part(x, parts[i], false, depth + 1);
}

/* A name in what the lambda returns. `storage`: its address may be in it. */
static void result_name(ReturnCtx *x, const Iron_Node *e, bool storage, int depth) {
    const Iron_Node *d = iron_flow_ident_binding(e).decl;
    int idx = binding_of(x->c, e);
    if (!d || idx < 0) {
        /* A global, a function: nothing of this function's. */
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        if (!is_global_var(x->c, e) && !(sym && sym->sym_kind == IRON_SYM_FUNCTION)) x->known = false;
        return;
    }
    /* Once is enough: `out` only grows. */
    int seen = hmget(x->seen, d);
    if ((seen & 1) && (!storage || (seen & 2))) return;
    hmput(x->seen, d, seen | (storage ? 3 : 1));
    if (inside(d, (const Iron_Node *)x->closure)) {
        /* A parameter is an argument of the call, which is read there. */
        if (d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var) return;
        if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0 &&
            ((const Iron_ValDecl *)d)->init) {
            result_part(x, ((const Iron_ValDecl *)d)->init, storage, depth + 1);
        } else if (d->kind == IRON_NODE_VAR_DECL && !storage && flat_pointer(expr_type(e)) &&
                   ((const Iron_VarDecl *)d)->init) {
            result_part(x, ((const Iron_VarDecl *)d)->init, false, depth + 1);
            assigned_values(x, d, depth);
        } else {
            x->known = false;
        }
        return;
    }
    outer_name(x, e, idx);
    assigned_values(x, d, depth);
    for (int i = 0; storage && i < x->closure->capture_count; i++)
        if (x->closure->captures[i].is_borrowed &&
            capture_binding(x->c, &x->closure->captures[i]) == idx &&
            x->c->kind[idx] == KIND_STACK && x->c->col_of[idx] >= 0)
            set(x->out, x->c->col_of[idx]);
}

/* What `e`, a part of what the lambda returns, may hold of the function
 * around it. A part whose type holds no pointer, function or interface value
 * (`r.n` in `return Circle(r.n)`) holds nothing. */
static void result_part(ReturnCtx *x, const Iron_Node *e, bool storage, int depth) {
    if (!e || !x->known) return;
    if (depth > 32) { x->known = false; return; }
    if (!storage && expr_type(e) && !may_hold_borrow(expr_type(e))) return;
    switch ((int)e->kind) {
        case IRON_NODE_NULL_LIT: case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT:
        case IRON_NODE_BOOL_LIT: case IRON_NODE_STRING_LIT: case IRON_NODE_INTERP_STRING:
        case IRON_NODE_BINARY:
            break;
        case IRON_NODE_IDENT: result_name(x, e, storage, depth); break;
        case IRON_NODE_FIELD_ACCESS:
            result_part(x, ((const Iron_FieldAccess *)e)->object, true, depth + 1);
            break;
        case IRON_NODE_INDEX:
            result_part(x, ((const Iron_IndexExpr *)e)->object, true, depth + 1);
            break;
        case IRON_NODE_UNARY:
            result_part(x, ((const Iron_UnaryExpr *)e)->operand, true, depth + 1);
            break;
        case IRON_NODE_CALL: {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)e;
            if (ce->desugared) { result_part(x, ce->desugared, storage, depth + 1); break; }
            result_part(x, ce->callee, true, depth + 1);
            result_parts(x, ce->args, ce->arg_count, depth);
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            result_part(x, mc->object, true, depth + 1);
            result_parts(x, mc->args, mc->arg_count, depth);
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)e;
            if (ce->desugared) { result_part(x, ce->desugared, storage, depth + 1); break; }
            result_parts(x, ce->args, ce->arg_count, depth);
            break;
        }
        case IRON_NODE_ENUM_CONSTRUCT:
            result_parts(x, ((const Iron_EnumConstruct *)e)->args,
                         ((const Iron_EnumConstruct *)e)->arg_count, depth);
            break;
        case IRON_NODE_ARRAY_LIT:
            result_parts(x, ((const Iron_ArrayLit *)e)->elements,
                         ((const Iron_ArrayLit *)e)->element_count, depth);
            break;
        case IRON_NODE_LAMBDA: {
            /* What it mentions of this lambda's own is read as above; what
             * it borrows itself is not told apart. */
            const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)e;
            for (int i = 0; i < le->capture_count; i++) {
                const Iron_Symbol *sym = le->captures[i].sym;
                int idx = capture_binding(x->c, &le->captures[i]);
                if (idx < 0 || !sym || le->captures[i].is_borrowed) { x->known = false; return; }
                const Iron_Node *d = sym->decl_node;
                bool val = d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0;
                if (!inside(d, (const Iron_Node *)x->closure)) {
                    outer_name(x, NULL, idx);
                    const Iron_Node *init = val ? ((const Iron_ValDecl *)d)->init : NULL;
                    if (init && init->kind == IRON_NODE_LAMBDA) captured_now(x->c, x->state, init, x->out);
                    assigned_values(x, d, depth);
                } else if (val) {
                    result_part(x, ((const Iron_ValDecl *)d)->init, false, depth + 1);
                } else if (may_hold_borrow(sym->type) || !sym->type) {
                    x->known = false;
                }
            }
            break;
        }
        default: x->known = false; break;
    }
}

/* A literal, or arithmetic, a comparison: no pointer is in it. (expr_type
 * does not answer for these.) */
static bool plain_value(const Iron_Node *e) {
    return e->kind == IRON_NODE_BINARY || e->kind == IRON_NODE_INTERP_STRING || e->kind == IRON_NODE_STRING_LIT ||
           e->kind == IRON_NODE_INT_LIT || e->kind == IRON_NODE_FLOAT_LIT ||
           e->kind == IRON_NODE_BOOL_LIT || e->kind == IRON_NODE_NULL_LIT;
}

/* May a call put a pointer it is given where another thing it is given
 * finds it: one of its parts holds more than a plain pointer, or a pointer
 * variable is given to be assigned? */
static bool call_may_store(Loans *c, const Iron_Node *call) {
    const Iron_Node *object = call->kind == IRON_NODE_METHOD_CALL
                                  ? ((const Iron_MethodCallExpr *)call)->object : NULL;
    Callee k = callee_of(c, call);
    if (object && !plain_value(object) && !flat_pointer(expr_type(object)) &&
        (!expr_type(object) || may_hold_borrow(expr_type(object))))
        return true;
    for (int i = 0; call_arg(call, i); i++) {
        const Iron_Node *e = call_arg(call, i);
        const Iron_Type *t = expr_type(e);
        if (plain_value(e) || (t && !may_hold_borrow(t))) continue;
        const Iron_Param *param = NULL;
        if (!flat_pointer(t)) return true;
        if (k.decl) (void)arg_slot(&k, i, &param);
        if (param && param->is_var) return true;
    }
    return false;
}

/* Does an assignment put a pointer somewhere? */
static bool assign_stores(const Iron_Node *n) {
    const Iron_Type *t = expr_type(((const Iron_AssignStmt *)n)->target);
    return !t || may_hold_borrow(t);
}

typedef struct { Loans *c; int nested; } CellCtx;

static bool cells_visit(Iron_Visitor *v, Iron_Node *n) {
    CellCtx *x = (CellCtx *)v->ctx;
    Loans *c = x->c;
    if (n->kind == IRON_NODE_LAMBDA) {
        x->nested++;
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)n;
        for (int i = 0; i < le->capture_count; i++) {
            int idx = capture_binding(c, &le->captures[i]);
            bool there = !le->captures[i].is_mutable || idx < 0;
            for (int k = 0; k < (int)arrlen(c->cells) && !there; k++) there = c->cells[k] == idx;
            if (!there) arrput(c->cells, idx);
        }
    }
    if (x->nested && c->cells_read == 1 &&
        ((n->kind == IRON_NODE_ASSIGN && assign_stores(n)) ||
         ((n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) && !is_fn_value_call(n) &&
          !iron_borrow_field_call(c->summaries, n) && call_may_store(c, n))))
        c->cells_read = 2;
    return true;
}

static void cells_visited(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA) ((CellCtx *)v->ctx)->nested--;
}

/* Reads the lambdas of the function once: the variables they share with it
 * (`cells`), and whether one may store a pointer (`cells_read` is 2). */
static void read_cells(Loans *c) {
    if (c->cells_read) return;
    c->cells_read = 1;
    CellCtx x = { c, 0 };
    Iron_Visitor v = { &x, cells_visit, cells_visited };
    if (c->root) iron_ast_walk((Iron_Node *)c->root, &v);
}

static bool returns_visit(Iron_Visitor *v, Iron_Node *n);
static void returns_leave(Iron_Visitor *v, Iron_Node *n);

/* A function value the lambda followed calls: `other()`. */
static void called_value(ReturnCtx *x, const Iron_Node *callee) {
    const Iron_Node *lambda = callee ? lambda_behind(x->c, callee) : NULL;
    if (!lambda) {
        read_cells(x->c);
        if (x->c->cells_read == 2) x->known = false;
        return;
    }
    if (hmgeti(x->seen, lambda) >= 0 || lambda == (const Iron_Node *)x->closure) return;
    hmput(x->seen, lambda, 1);
    int nested = x->nested;
    bool called = x->called;
    x->nested = 0;
    x->called = true;
    Iron_Visitor v = { x, returns_visit, returns_leave };
    iron_ast_walk(((const Iron_LambdaExpr *)lambda)->body, &v);
    x->nested = nested;
    x->called = called;
}

static bool returns_visit(Iron_Visitor *v, Iron_Node *n) {
    ReturnCtx *x = (ReturnCtx *)v->ctx;
    if (!x->known) return false;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->nested++;
    /* Something the lambda does may put one pointer where another way to
     * what it returns finds it: `box.p = p`, `box.set(p)`, `other()`. */
    if (n->kind == IRON_NODE_ASSIGN && assign_stores(n)) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        if (!x->called && as->target->kind == IRON_NODE_IDENT && as->op == IRON_TOK_ASSIGN &&
            flat_pointer(expr_type(as->target)))
            arrput(x->assigns, as);
        else
            x->known = false;
    } else if (n->kind == IRON_NODE_CALL && is_fn_value_call(n)) {
        called_value(x, ((const Iron_CallExpr *)n)->callee);
    } else if (n->kind == IRON_NODE_METHOD_CALL && iron_borrow_field_call(x->c->summaries, n)) {
        called_value(x, NULL);
    } else if ((n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) &&
               call_may_store(x->c, n)) {
        x->known = false;
    }
    return true;
}

static void returns_leave(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) ((ReturnCtx *)v->ctx)->nested--;
}

/* The values of the `return`s, once every assignment is known. */
static bool values_visit(Iron_Visitor *v, Iron_Node *n) {
    ReturnCtx *x = (ReturnCtx *)v->ctx;
    if (!x->known || n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    if (n->kind != IRON_NODE_RETURN) return true;
    x->returns++;
    result_part(x, ((const Iron_ReturnStmt *)n)->value, false, 0);
    return true;
}

/* What the result of calling `fn` borrows from, when the lambda it is can be
 * told (known_lambda) and its `return`s say so: nothing of what the lambda
 * only reads. False when it is not known that well. */
static bool lambda_result(Loans *c, void *state, const Iron_Node *fn, uint64_t *out) {
    fn = lambda_behind(c, fn);
    if (!fn || !((const Iron_LambdaExpr *)fn)->body) return false;
    ReturnCtx x = { .c = c, .state = state, .out = scratch(c),
                    .closure = (const Iron_LambdaExpr *)fn, .known = true };
    if (!x.out) return false;
    Iron_Visitor stores = { &x, returns_visit, returns_leave };
    iron_ast_walk(((const Iron_LambdaExpr *)fn)->body, &stores);
    Iron_Visitor values = { &x, values_visit, NULL };
    if (x.known) iron_ast_walk(((const Iron_LambdaExpr *)fn)->body, &values);
    arrfree(x.assigns);
    hmfree(x.seen);
    if (!x.known || !x.returns) return false;
    or_into(c, out, x.out);
    return true;
}

/* What a function value holds, beside the row of the name it goes by: a
 * `var` a lambda captured is shared with it, so what counts is what the
 * variable holds at the call and not where the lambda was written. */
static void shared_captures(Loans *c, void *state, const Iron_Node *fn, uint64_t *out) {
    const Iron_Node *lambda = lambda_behind(c, fn);
    if (lambda) { captured_now(c, state, lambda, out); return; }
    if (!c->infer) return;
    /* A parameter of the function came with what it captured. */
    const Iron_Node *root = fn;
    while (root && (root->kind == IRON_NODE_FIELD_ACCESS || root->kind == IRON_NODE_INDEX))
        root = root->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)root)->object
                                                    : ((const Iron_IndexExpr *)root)->object;
    const Iron_Node *d = root ? iron_flow_ident_binding(root).decl : NULL;
    if (d && d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var) return;
    read_cells(c);
    for (int i = 0; i < (int)arrlen(c->cells); i++)
        or_into(c, out, row_loans(c, state, c->cells[i]));
}

/* Is what a call of `call` takes from the function it is given as argument
 * `arg` only what running that function gives: the result cannot hold the
 * function itself, nor can another argument wrap it? (An object with
 * pointers in it may be given another one by the lambda.) */
static bool only_runs(Loans *c, const Iron_Node *call, int arg, const Iron_Type *result) {
    const Iron_Type *t = strip(result);
    if (!t || may_hold_function(c, t)) return false;
    if (t->kind == IRON_TYPE_PTR && may_hold_borrow(t->ptr.pointee)) return false;
    const Iron_Node *object = call->kind == IRON_NODE_METHOD_CALL
                                  ? ((const Iron_MethodCallExpr *)call)->object : NULL;
    if (object && may_hold_function(c, expr_type(object))) return false;
    for (int i = 0; call_arg(call, i); i++)
        if (i != arg && !plain_value(call_arg(call, i)) &&
            may_hold_function(c, expr_type(call_arg(call, i)))) return false;
    return true;
}

/* What the result of a call of a function value takes from the value: a
 * closure may return a pointer it captured (`val f = func() -> *H { return
 * p }`, then `return f()`), and no declaration says so (#4122). `f()`,
 * `make(p)()`, `fs[0]()`, and `h.f()` where `f` is a field of `h`. */
static void fn_value_loans(Loans *c, void *state, const Iron_Node *call, uint64_t *out,
                           int depth) {
    if (!may_hold_borrow(expr_type(call))) return;
    if (call->kind == IRON_NODE_CALL) {
        const Iron_Node *fn = ((const Iron_CallExpr *)call)->callee;
        if (is_fn_value_call(call) && !iron_borrow_call_target(c->summaries, call) &&
            !lambda_result(c, state, fn, out)) {
            loans_of(c, state, fn, out, depth + 1);
            shared_captures(c, state, fn, out);
        }
        return;
    }
    if (iron_borrow_call_target(c->summaries, call)) return;
    const char *field = iron_borrow_field_call(c->summaries, call);
    if (!field) return;
    const Iron_Node *object = ((const Iron_MethodCallExpr *)call)->object;
    int row = frow_of(c, binding_of(c, object), field);
    if (row >= 0) or_into(c, out, row_loans(c, state, row));
    else loans_of(c, state, object, out, depth + 1);
    shared_captures(c, state, object, out);
}

typedef struct { Loans *c; void *state; uint64_t *out; const Iron_Node *closure; } CaptureCtx;

static bool shares_cell(const Loans *c, const Iron_Node *closure, Iron_FlowBinding b, int idx);
static const uint64_t *cells_of_lambda(Loans *c, const Iron_Node *lambda);

static bool capture_visit(Iron_Visitor *v, Iron_Node *n) {
    CaptureCtx *x = (CaptureCtx *)v->ctx;
    if (n->kind != IRON_NODE_IDENT) return true;
    Iron_FlowBinding b = iron_flow_ident_binding(n);
    int idx = iron_flow_binding_index(x->c->table, b);
    if (idx >= 0 && !inside(b.decl, x->closure) && !shares_cell(x->c, x->closure, b, idx))
        or_into(x->c, x->out, row_loans(x->c, x->state, idx));
    return true;
}

/* The row whose borrow is read where `at` names the binding `idx`, or -1:
 * a field with a row of its own is read by itself, and what cannot hold a
 * borrow (`slot.count`) reads none. */
static int read_row(Loans *c, int idx, const Iron_Node *at) {
    if (idx < 0) return -1;
    bool value = idx < c->n && (c->kind[idx] == KIND_ARENA_VALUE || c->kind[idx] == KIND_MARK);
    ptrdiff_t field = idx < c->n && !value ? hmgeti(c->field_of, at) : -1;
    if (field >= 0) idx = c->field_of[field].value;
    if (idx < 0 || (c->kind[idx] != KIND_ARENA_VALUE && hmgeti(c->nonuse, at) >= 0)) return -1;
    return idx;
}

/* What a task borrows: what each use of a local in its body does. */
static bool task_visit(Iron_Visitor *v, Iron_Node *n) {
    CaptureCtx *x = (CaptureCtx *)v->ctx;
    if (n->kind != IRON_NODE_IDENT) return true;
    int idx = binding_of(x->c, n);
    if (idx < 0 || inside(iron_flow_ident_binding(n).decl, x->closure)) return true;
    int row = read_row(x->c, idx, n);
    if (row >= 0) or_into(x->c, x->out, row_loans(x->c, x->state, row));
    return true;
}

typedef struct { CaptureCtx x; uint32_t holds; int lit; } TaskCond;

/* `if flag { return 0 }`: what follows runs where `flag` is false. */
static bool leaves_task(const Iron_Node *body) {
    const Iron_Block *b = body && body->kind == IRON_NODE_BLOCK ? (const Iron_Block *)body : NULL;
    return b && b->stmt_count > 0 && b->stmts[b->stmt_count - 1]->kind == IRON_NODE_RETURN;
}

/* What the body of a task reads on the paths where the literal `lit` is not
 * known to hold. */
static bool task_cond_visit(Iron_Visitor *v, Iron_Node *n) {
    TaskCond *t = (TaskCond *)v->ctx;
    const Iron_PathConditions *p = &t->x.c->conds;
    uint32_t before = t->holds;
    if ((before >> t->lit) & 1) return false;
    if (n->kind == IRON_NODE_BLOCK) {
        const Iron_Block *b = (const Iron_Block *)n;
        for (int i = 0; i < b->stmt_count; i++) {
            iron_ast_walk(b->stmts[i], v);
            const Iron_IfStmt *is = b->stmts[i]->kind == IRON_NODE_IF ? (const Iron_IfStmt *)b->stmts[i] : NULL;
            if (is && !is->elif_count && !is->else_body && leaves_task(is->body))
                t->holds |= iron_path_conditions_decided(p, is->condition, false);
        }
        t->holds = before;
        return false;
    }
    if (n->kind == IRON_NODE_IF) {
        const Iron_IfStmt *is = (const Iron_IfStmt *)n;
        for (int i = -1; i < is->elif_count; i++) {
            Iron_Node *cond = i < 0 ? is->condition : is->elif_conds[i];
            uint32_t here = t->holds;
            iron_ast_walk(cond, v);
            t->holds = here | iron_path_conditions_decided(p, cond, true);
            iron_ast_walk(i < 0 ? is->body : is->elif_bodies[i], v);
            t->holds = here | iron_path_conditions_decided(p, cond, false);
        }
        if (is->else_body) iron_ast_walk(is->else_body, v);
        t->holds = before;
        return false;
    }
    return task_visit(v, n);
}

/* The local a `t.take()` takes the handle out of, or NULL. */
static const Iron_Node *taken_from(const Iron_Node *e) {
    const Iron_MethodCallExpr *mc = e && e->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)e : NULL;
    return mc && mc->is_task_take && mc->object && mc->object->kind == IRON_NODE_IDENT ? mc->object : NULL;
}

/* The handle in `row` was declared with a task: the task borrows what its
 * body reads only under a condition on the paths where the condition
 * holds. Only a condition over no `var`: the task tests it later. */
static void task_conditions(Loans *c, void *state, int row, const Iron_Node *init) {
    const Iron_SpawnStmt *task = spawned_by(c, row);
    if (!task) {
        /* `val u = t.take()`: what `t` borrowed, where `t` did. */
        const Iron_Node *from = is_task_type(row < c->n ? c->type[row] : NULL) ? taken_from(init) : NULL;
        int src = from ? binding_of(c, from) : -1;
        for (int lit = 0; src >= 0 && src != row && lit < 2 * c->cond_count; lit++) {
            uint64_t *only = cond_loans(c, state, lit, row), *was = cond_loans(c, state, lit, src);
            for (int w = 0; only && was && w < c->col_words; w++) only[w] = was[w] & row_loans(c, state, row)[w];
        }
        return;
    }
    if (!task->body) return;
    for (int lit = 0; lit < 2 * c->conds.unassigned && lit < 2 * c->cond_count; lit++) {
        uint64_t *only = cond_loans(c, state, lit, row), *other = scratch(c);
        if (!only || !other) return;
        TaskCond t = { { c, state, other, (const Iron_Node *)task }, 0, lit };
        Iron_Visitor v = { &t, task_cond_visit, NULL };
        iron_ast_walk(task->body, &v);
        const uint64_t *all = row_loans(c, state, row);
        for (int w = 0; w < c->col_words; w++) only[w] = all[w] & ~other[w];
    }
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
             * borrow may hold any of them. A part read through a pointer
             * is a part of what the pointer points to. */
            if (!can_carry(expr_type(e), 0)) break;
            /* A copy of a place with a row of its own (#1110) also holds
             * the `shared` object the row says it points into. */
            for (const Iron_Node *x = e; x && c->place_row;
                 x = x->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)x)->object : NULL) {
                Iron_PlaceEvent ev = iron_place_event(c->agg_places, x);
                if (ev.use == IRON_PLACE_COPY && ev.top == e && ev.slot >= 0 && c->place_row[ev.slot] >= 0) {
                    or_into(c, out, row_loans(c, state, c->place_row[ev.slot]));
                    break;
                }
            }
            bool through, aggregates;
            int idx = place_root(c, e, &through, &aggregates);
            if (idx < 0) {
                /* A part of what a call returned holds what the result
                 * holds: `sh.wrapd().p`, `sh.both()[0]` (#2124). */
                const Iron_Node *root = e;
                while (root && (root->kind == IRON_NODE_FIELD_ACCESS || root->kind == IRON_NODE_INDEX))
                    root = root->kind == IRON_NODE_FIELD_ACCESS
                               ? ((const Iron_FieldAccess *)root)->object
                               : ((const Iron_IndexExpr *)root)->object;
                /* And a part of a literal what the literal holds:
                 * `[first(v[0])][0]` (#2747). */
                if (root && (root->kind == IRON_NODE_CALL || root->kind == IRON_NODE_METHOD_CALL ||
                             root->kind == IRON_NODE_ARRAY_LIT || root->kind == IRON_NODE_CONSTRUCT))
                    loans_of(c, state, root, out, depth + 1);
                break;
            }
            /* A field that has a row of its own holds what that row says. */
            int whole = idx;
            idx = projected_row(c, e, idx);
            /* (In a summary a local has one row: the watched values it holds
             * may be in this field of it.) */
            for (int i = 0; idx < 0 && c->infer && !through && i < (int)arrlen(c->watch_col); i++)
                if (test(row_loans(c, state, whole), c->watch_col[i])) set(out, c->watch_col[i]);
            if (idx < 0) break;
            if (through) deref(c, state, row_loans(c, state, idx), out);
            else or_into(c, out, row_loans(c, state, idx));
            break;
        }
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            if (u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
                c->elems = true;
                place_loans(c, state, u->operand, out);
                c->elems = false;
            }
            break;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            const Iron_Type *rt = mc->object ? strip(expr_type(mc->object)) : NULL;
            if (rt && rt->kind == IRON_TYPE_ARRAY && list_result(mc) &&
                !iron_borrow_method_decl(c->summaries, "__Array", mc->method)) {
                Iron_FlowBinding b = iron_flow_ident_binding(mc->object);
                uint64_t *items = b.decl ? item_loans(c, state, b.decl) : NULL;
                if (items) or_into(c, out, items);
                break;
            }
            if (is_view_call(e)) {
                place_loans(c, state, mc->object, out);
                break;
            }
            int arena = arena_call(c, e, "save");
            if (arena >= 0) {
                if (c->col_of[arena] >= 0) set(out, c->col_of[arena]);
                break;
            }
            result_loans(c, state, e, IRON_LOAN_RECEIVER, mc->object, out, depth);
            for (int i = 0; i < mc->arg_count; i++)
                result_loans(c, state, e, i, mc->args[i], out, depth);
            fn_value_loans(c, state, e, out, depth);
            into_result(c, e, out);
            fields_result(c, state, e, out);
            break;
        }
        case IRON_NODE_CALL: {
            const Iron_CallExpr *call = (const Iron_CallExpr *)e;
            if (call->desugared) { loans_of(c, state, call->desugared, out, depth + 1); break; }
            for (int i = 0; i < call->arg_count; i++)
                result_loans(c, state, e, i, call->args[i], out, depth);
            fn_value_loans(c, state, e, out, depth);
            into_result(c, e, out);
            fields_result(c, state, e, out);
            break;
        }
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)e;
            if (ce->desugared) { loans_of(c, state, ce->desugared, out, depth + 1); break; }
            for (int i = 0; i < ce->arg_count; i++)
                result_loans(c, state, e, i, ce->args[i], out, depth);
            into_result(c, e, out);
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
            /* The closure holds a copy of every carrier it captured by
             * value, shares each `var` (its column stands for what the
             * `var` holds when the closure runs), and borrows what it
             * captured as a borrow. */
            const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)e;
            CaptureCtx x = { c, state, out, e };
            Iron_Visitor v = { &x, capture_visit, NULL };
            if (le->body) iron_ast_walk(le->body, &v);
            const uint64_t *cells = cells_of_lambda(c, e);
            if (cells) or_into(c, out, cells);
            for (int i = 0; i < le->capture_count; i++) {
                if (!le->captures[i].is_borrowed) continue;
                int idx = capture_binding(c, &le->captures[i]);
                if (idx >= 0 && c->kind[idx] == KIND_STACK && c->col_of[idx] >= 0)
                    set(out, c->col_of[idx]);
            }
            break;
        }
        case IRON_NODE_SPAWN: {
            CaptureCtx x = { c, state, out, e };
            Iron_Visitor v = { &x, task_visit, NULL };
            if (((const Iron_SpawnStmt *)e)->body) iron_ast_walk(((const Iron_SpawnStmt *)e)->body, &v);
            break;
        }
        default:
            break;
    }
}

/* ── Reports ─────────────────────────────────────────────────────────────── */

static const char *row_name(const Loans *c, int row) {
    if (row < c->n) return iron_flow_binding_at(c->table, row).name;
    if (row == c->n) return "the returned value";
    if (is_frow(c, row)) return c->frows[row - c->frow_base].place;
    return row == c->self_row ? "self" : "what a parameter points to";
}

/* The place a row stands for, as far as the checker tells it apart: a
 * field row is `h.p`; a binding whose type can hold a pointer in one place
 * only is that place (`h.p`, `pair.0.p`), which is how a projection from
 * it is read too (ambiguous_fields); a binding that holds pointers in more
 * than one field or element is followed as a whole (`whole`). */
typedef struct {
    const char *name;
    bool        whole;
    bool        field;   /* the name is a field path */
} Place;

static bool rc_aggregate(const Iron_Type *t, int depth);

static bool append_part(char *buf, size_t size, const char *sep, const char *part) {
    size_t used = strlen(buf);
    int n = snprintf(buf + used, size - used, "%s%s", sep, part);
    return n >= 0 && (size_t)n < size - used;
}

/* Follows the one slot of `t` that can hold a pointer, appending `.f` for
 * each field or tuple element on the way. False when more than one slot
 * can (fields, the elements of a container, payloads of several shapes):
 * the checker does not tell those apart. */
static bool sole_slot(const Iron_Type *t, char *buf, size_t size, int depth) {
    t = strip(t);
    if (!t || depth >= 6) return true;
    if (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_FUNC || t->kind == IRON_TYPE_VIEW ||
        !can_carry(t, depth))
        return true;
    if (t->kind == IRON_TYPE_ARRAY) return false;
    if (t->kind == IRON_TYPE_OBJECT) {
        if (t->object.elem || t->object.elem2) return false;
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od || is_arena_type(t)) return true;
        const Iron_Field *only = NULL;
        const Iron_Type *only_t = NULL;
        for (int k = 0; k < od->field_count; k++) {
            const Iron_Field *fd = (const Iron_Field *)od->fields[k];
            if (!fd || fd->kind != IRON_NODE_FIELD) continue;
            const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
            if (ft && !can_carry(ft, depth + 1)) continue;
            if (only || !ft || !fd->name) return false;
            only = fd;
            only_t = ft;
        }
        if (!only) return true;
        return append_part(buf, size, ".", only->name) && sole_slot(only_t, buf, size, depth + 1);
    }
    if (t->kind == IRON_TYPE_TUPLE) {
        int only = -1;
        for (int i = 0; i < t->tuple.elem_count; i++) {
            if (!can_carry(t->tuple.elem_types[i], depth + 1)) continue;
            if (only >= 0) return false;
            only = i;
        }
        if (only < 0) return true;
        char num[16];
        snprintf(num, sizeof(num), "%d", only);
        return append_part(buf, size, ".", num) &&
               sole_slot(t->tuple.elem_types[only], buf, size, depth + 1);
    }
    if (t->kind == IRON_TYPE_ENUM) return !rc_aggregate(t, depth);
    return true;
}

static Place place_of(Loans *c, int row) {
    Place p = { row_name(c, row), false, is_frow(c, row) };
    const Iron_Type *t = is_frow(c, row) ? c->frows[row - c->frow_base].type
                       : row < c->n     ? c->type[row]
                                        : NULL;
    /* A binding with field rows is read field by field: its own row is
     * only what they hold between them. */
    if (!t || (row < c->n && c->frow_first && c->frow_first[row] >= 0)) return p;
    if (is_task_type(t)) return p;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", p.name ? p.name : "?");
    size_t base = strlen(buf);
    p.whole = !sole_slot(t, buf, sizeof(buf), 0);
    if (strlen(buf) > base) {
        p.name = iron_arena_strdup(c->arena, buf, strlen(buf));
        p.field = true;
    }
    return p;
}

static const char *decl_name(Loans *c, const Iron_Node *d) {
    char buf[256];
    if (d && d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        snprintf(buf, sizeof(buf), "%s.%s", md->type_name ? md->type_name : "?",
                 md->method_name ? md->method_name : "?");
    } else if (d && d->kind == IRON_NODE_FUNC_DECL) {
        snprintf(buf, sizeof(buf), "%s", ((const Iron_FuncDecl *)d)->name
                                             ? ((const Iron_FuncDecl *)d)->name : "?");
    } else {
        return "?";
    }
    return iron_arena_strdup(c->arena, buf, strlen(buf));
}

/* `, file.iron:12`: where the callee does what its summary says. */
static void cause_text(const Via *v, char *out, size_t size) {
    out[0] = '\0';
    if (v->cause.line == 0) return;
    const char *file = v->cause.filename ? v->cause.filename : "";
    const char *slash = strrchr(file, '/');
    snprintf(out, size, ", %s:%u", slash ? slash + 1 : file, (unsigned)v->cause.line);
}

/* The note under the caret for a borrow that came through a call: what the
 * callee's summary says, and the line of the callee that makes it so. */
static const char *via_label(Loans *c, const Via *v) {
    if (!v->callee) return NULL;
    char where[320], buf[640];
    cause_text(v, where, sizeof(where));
    const char *name = decl_name(c, v->callee);
    const char *src = (v->src && v->src[0]) ? v->src : NULL;
    bool self = src && strcmp(src, "self") == 0;
    char arg[160];
    if (src) snprintf(arg, sizeof(arg), "`%s`", src);
    else snprintf(arg, sizeof(arg), "its argument");
    if (v->fact == IRON_BORROW_FACT_TO_PARAM)
        snprintf(buf, sizeof(buf), "`%s` keeps %s in `%s`%s", name, arg, v->dest ? v->dest : "?",
                 where);
    else if (v->fact == VIA_INTO)
        snprintf(buf, sizeof(buf), "`%s` keeps a pointer into %s in `%s`", name, arg, v->dest ? v->dest : "?");
    else if (v->fact == IRON_BORROW_FACT_RESETS)
        snprintf(buf, sizeof(buf), "`%s` resets the arena it is given%s", name, where);
    else if (v->fact == IRON_BORROW_FACT_STALE)
        snprintf(buf, sizeof(buf), "`%s` stores the pointer in %s%s", name, arg, where);
    else if (v->fact == IRON_BORROW_FACT_COUNT)     /* not a summary fact: B3's effects */
        snprintf(buf, sizeof(buf), "`%s` assigns the field that holds the handle%s", name, where);
    else if (self)
        snprintf(buf, sizeof(buf), "`%s` returns a value that borrows from its receiver%s", name,
                 where);
    else
        snprintf(buf, sizeof(buf), "`%s` returns a value that borrows from %s%s", name, arg,
                 where);
    return iron_arena_strdup(c->arena, buf, strlen(buf));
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

static void emit(Loans *c, Iron_Span at, const char *msg, const char *caret, Iron_Span related,
                 const char *label, const char *hint) {
    if (c->infer) return;
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_OUTLIVES, at, msg,
                                  caret, related, label, hint);
}

/* The loan path of a report on `row`: where the binding that carries the
 * borrow is declared, and the binding whose storage ended. */
static void note_path(Loans *c, int row, const Dangle *d) {
    if (c->infer) return;
    char buf[400];
    int idx = is_frow(c, row) ? c->frows[row - c->frow_base].owner : row;
    if (idx >= 0 && idx < c->n) {
        Iron_FlowBinding b = iron_flow_binding_at(c->table, idx);
        Place pl = place_of(c, row);
        const char *bn = b.name ? b.name : "?";
        if (pl.field)
            snprintf(buf, sizeof(buf), "`%s` takes the borrow; `%s` is declared here", pl.name, bn);
        else if (pl.whole)
            snprintf(buf, sizeof(buf),
                     "`%s` takes the borrow here (the checker follows `%s` as a whole, not "
                     "each field or element)", bn, bn);
        else
            snprintf(buf, sizeof(buf), "`%s` takes the borrow here", bn);
        if (b.decl)
            iron_borrow_note_step(c->fn, "creation", b.decl->span,
                                  iron_arena_strdup(c->arena, buf, strlen(buf)));
    }
    int col = d->col1 - 1;
    if (col >= 0 && col < (int)arrlen(c->col_owner)) {
        int owner = c->col_owner[col];
        if (owner >= 0 && owner < c->n) {
            Iron_FlowBinding b = iron_flow_binding_at(c->table, owner);
            if (b.decl) {
                snprintf(buf, sizeof(buf), "`%s` is declared here", b.name ? b.name : "?");
                iron_borrow_note_step(c->fn, "origin", b.decl->span,
                                      iron_arena_strdup(c->arena, buf, strlen(buf)));
            }
        }
    }
}

typedef struct { Loans *c; const Dangle *d; const Iron_Node *task, *use; } TaskUse;

/* The first use in a task's body of a local that lost the same storage. */
static bool task_use_visit(Iron_Visitor *v, Iron_Node *n) {
    TaskUse *x = (TaskUse *)v->ctx;
    if (x->use || n->kind != IRON_NODE_IDENT) return !x->use;
    int idx = binding_of(x->c, n);
    if (idx < 0 || inside(iron_flow_ident_binding(n).decl, x->task)) return true;
    int row = read_row(x->c, idx, n);
    if (row >= 0 && x->c->dangle[row].col1 == x->d->col1 && x->c->dangle[row].where.line == x->d->where.line &&
        x->c->dangle[row].where.col == x->d->where.col)
        x->use = n;
    return true;
}

/* The handle in `row` is used, and the storage its task reads ended before:
 * the task may have been running then. Said where the storage ended, once
 * for all the tasks that read it, and not where another rule said it. */
static void report_task(Loans *c, void *state, int row) {
    const Dangle *d = &c->dangle[row];
    static const int said[] = { IRON_ERR_BORROW_CONSUMED, IRON_ERR_BORROW_OUTLIVES };
    if (!claim(c, row)) return;
    for (size_t i = 0; !c->infer && i < sizeof(said) / sizeof(said[0]); i++)
        if (iron_borrow_violation_at(c->fn, said[i], d->where)) return;
    const char *o = d->origin ? d->origin : "?", *name = row_name(c, row);
    const char *callee = d->by.callee ? decl_name(c, d->by.callee) : NULL;
    char what[200], msg[480], hint[320], by[160] = "";
    if (callee) snprintf(by, sizeof(by), " by `%s`", callee);
    snprintf(hint, sizeof(hint), "do it after the `await` of `%s`, or give the task a copy of the value", name);
    switch (d->why) {
        case IRON_LOAN_END_FREE:
            snprintf(what, sizeof(what), "`%s` is freed", o);
            snprintf(hint, sizeof(hint), "free `%s` after the `await` of `%s`", o, name);
            break;
        case IRON_LOAN_END_RESET:
            snprintf(what, sizeof(what), "the arena `%s` is reset%s", o, by);
            snprintf(hint, sizeof(hint), "reset `%s` after the `await` of `%s`", o, name);
            break;
        case IRON_LOAN_END_RESTORE:
            snprintf(what, sizeof(what), "the arena is restored to `%s`%s", o, by);
            snprintf(hint, sizeof(hint), "restore the arena after the `await` of `%s`", name);
            break;
        case IRON_LOAN_END_HANDLE:
            snprintf(what, sizeof(what), "the only handle to a `shared` object, `%s`, is replaced%s", o, by);
            snprintf(hint, sizeof(hint),
                     "replace it after the `await` of `%s`, or keep another handle to the object", name);
            break;
        case IRON_LOAN_END_REPLACED:
            snprintf(what, sizeof(what), "`%s` is assigned%s", o, by);
            break;
        case IRON_LOAN_END_PAYLOAD:
            snprintf(what, sizeof(what), "the value of `%s` is %s%s", o,
                     d->payload == IRON_PAYLOAD_FREED ? "freed" : "replaced", by);
            break;
        case IRON_LOAN_END_SCOPE: case IRON_LOAN_END_CALL: case IRON_LOAN_END_LEFT: case IRON_LOAN_END_CAPTURE:
        default:
            snprintf(what, sizeof(what), "`%s` ends", o);
            snprintf(hint, sizeof(hint), "declare `%s` in the block where `%s` is awaited, or before it", o, name);
            break;
    }
    const Iron_Node *decl = iron_flow_binding_at(c->table, row).decl;
    const Iron_Node *init = decl->kind == IRON_NODE_VAL_DECL   ? ((const Iron_ValDecl *)decl)->init
                            : decl->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)decl)->init : NULL;
    TaskUse u = { c, d, init, NULL };
    Iron_Visitor v = { &u, task_use_visit, NULL };
    if (init && init->kind == IRON_NODE_SPAWN) iron_ast_walk(((Iron_SpawnStmt *)init)->body, &v);
    char uses[160] = "a pointer into it", label[200] = "the handle of the task is bound here";
    if (u.use) {
        snprintf(uses, sizeof(uses), "`%s`", iron_flow_ident_binding(u.use).name);
        snprintf(label, sizeof(label), "%s is used by the task here", uses);
    }
    /* (A `var` may hold another task by now.) */
    const char *task = init && init->kind == IRON_NODE_SPAWN && (u.use || decl->kind == IRON_NODE_VAL_DECL)
                           ? ((const Iron_SpawnStmt *)init)->name : NULL;
    snprintf(msg, sizeof(msg), "%s while task `%s`, which %s %s, may be running", what, task ? task : name,
             test(dang_all(c, state), row) ? "uses" : "may use", uses);
    note_path(c, row, d);
    emit(c, d->where, msg, NULL, u.use ? u.use->span : decl->span, label, hint);
}

/* Beside the place of a report: what a closure reads there, or how the
 * borrow came through a call. */
static const char *run_label(Loans *c, const char *name, const Via *via) {
    if (!c->run_note) return via_label(c, via);
    char buf[240];
    snprintf(buf, sizeof(buf), "%s reads `%s`", c->run_note, name);
    return iron_arena_strdup(c->arena, buf, strlen(buf));
}

static void report_use(Loans *c, void *state, int row, Iron_Span at, bool by_drop) {
    const Dangle *d = &c->dangle[row];
    if (row < c->n && is_task_type(c->type[row])) { report_task(c, state, row); return; }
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
            if (d->by.callee)
                snprintf(label, sizeof(label), "`%s` is reset by `%s` here", o,
                         decl_name(c, d->by.callee));
            else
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
            if (d->swapped)
                snprintf(msg, sizeof(msg),
                         "`%s` %s after `%s`, which it points into, was assigned another value",
                         name, verb, o);
            else
                snprintf(msg, sizeof(msg),
                         "`%s` %s after `%s`, which it points into, was set to a value that may "
                         "be null", name, verb, o);
            snprintf(label, sizeof(label), "`%s` is assigned here", o);
            snprintf(hint, sizeof(hint),
                     "take the address again after the assignment, or keep a copy of the value "
                     "instead of its address");
            iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                          at, msg, c->run_note ? run_label(c, name, NULL) : NULL,
                                          d->where, label, hint);
            return;
        case IRON_LOAN_END_PAYLOAD: {
            /* The place is still there; the value the pointer was made
             * into is not (#2124). */
            const char *callee = d->by.callee ? decl_name(c, d->by.callee) : NULL;
            char where[320];
            cause_text(&d->by, where, sizeof(where));
            switch ((Iron_PayloadEndKind)d->payload) {
                case IRON_PAYLOAD_MOVED:
                    snprintf(msg, sizeof(msg),
                             "`%s` %s after the value of `%s`, which it points into, was moved", name,
                             verb, o);
                    snprintf(label, sizeof(label), "the value of `%s` is moved here", o);
                    break;
                case IRON_PAYLOAD_CALLEE:
                    snprintf(msg, sizeof(msg),
                             "`%s` %s after `%s` may have replaced the value of `%s`, which it "
                             "points into", name, verb, callee ? callee : "a call", o);
                    snprintf(label, sizeof(label), "`%s` may assign `%s` here%s",
                             callee ? callee : "this call", o, where);
                    break;
                case IRON_PAYLOAD_FUNCTION_VALUE:
                    snprintf(msg, sizeof(msg),
                             "`%s` %s after a function value that may replace the value of `%s`, "
                             "which it points into, was called", name, verb, o);
                    snprintf(label, sizeof(label), "the function called here may assign `%s`", o);
                    break;
                case IRON_PAYLOAD_FREED:
                    snprintf(msg, sizeof(msg),
                             "`%s` %s after the object that may hold `%s`, whose value it points "
                             "into, was freed", name, verb, o);
                    snprintf(label, sizeof(label), "the object is freed here");
                    break;
                case IRON_PAYLOAD_ASSIGNED:
                default:
                    if (d->other) {
                        snprintf(msg, sizeof(msg),
                                 "`%s` %s after an assignment that may have replaced the value of "
                                 "`%s`, which it points into", name, verb, o);
                        snprintf(label, sizeof(label),
                                 "what is assigned here may be `%s` under another name", o);
                    } else if (d->around) {
                        snprintf(msg, sizeof(msg),
                                 "`%s` %s after the value `%s` is a part of was assigned: it "
                                 "points into the value `%s` held before", name, verb, o, o);
                        snprintf(label, sizeof(label), "`%s` is assigned with it here", o);
                    } else {
                        snprintf(msg, sizeof(msg),
                                 "`%s` %s after `%s` was assigned: it points into the value `%s` "
                                 "held before", name, verb, o, o);
                        snprintf(label, sizeof(label), "`%s` is assigned here", o);
                    }
                    break;
            }
            snprintf(hint, sizeof(hint),
                     "a pointer a method returns into an interface value is good while `%s` keeps "
                     "that value: make the pointer again after the change, or keep a copy of what "
                     "it points to", o);
            note_path(c, row, d);
            emit(c, at, msg, run_label(c, name, &c->via[row]), d->where, label, hint);
            return;
        }
        case IRON_LOAN_END_HANDLE:
            snprintf(msg, sizeof(msg),
                     "`%s` %s after the `shared` object it points into was released: `%s` held the "
                     "only handle to it", name, verb, o);
            if (d->by.callee)
                snprintf(label, sizeof(label),
                         "`%s` may be assigned by `%s` here, and the object it held freed", o,
                         decl_name(c, d->by.callee));
            else
                snprintf(label, sizeof(label),
                         "`%s` is assigned here, and the object it held is freed", o);
            snprintf(hint, sizeof(hint),
                     "keep another handle to the object for as long as the pointer is used, or "
                     "read the value before the assignment");
            break;
        case IRON_LOAN_END_LEFT:
            snprintf(msg, sizeof(msg),
                     "`%s` %s after `%s` left in it a pointer to an element of a list, which "
                     "was lent to a call inside `%s` only", name, verb, o, o);
            snprintf(label, sizeof(label), "the pointer is stale when `%s` returns", o);
            snprintf(hint, sizeof(hint),
                     "a pointer to an element of a growable list is valid during the call it is "
                     "passed to and stale afterwards: make `%s` keep the index, or a copy of the "
                     "value", o);
            break;
        case IRON_LOAN_END_CALL:
            snprintf(msg, sizeof(msg),
                     "`%s` %s after the call that lent it a pointer to an element of %s returned",
                     name, verb, o);
            snprintf(label, sizeof(label), "the element is borrowed for this call only");
            snprintf(hint, sizeof(hint),
                     "a pointer to an element of a growable list is valid during the call it is "
                     "passed to and stale afterwards: keep the index, or a copy of the value");
            break;
        case IRON_LOAN_END_CAPTURE:
            snprintf(msg, sizeof(msg), "`%s` %s after the closure that held the captured copy returned",
                     name, verb);
            snprintf(label, sizeof(label), "the copy's invocation ends here");
            snprintf(hint, sizeof(hint), "keep the value instead of a pointer to the closure's local copy");
            break;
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
    note_path(c, row, d);
    emit(c, at, msg, run_label(c, name, d->by.callee ? &d->by : &c->via[row]), d->where, label, hint);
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
        emit(c, r->value ? r->value->span : r->span, msg, via_label(c, &c->via[c->n]), where,
             label, "return a copy of the value, or leave the `free` to the caller");
    } else {
        snprintf(msg, sizeof(msg),
                 "the returned value borrows from `%s`, which ends when the function returns", o);
        snprintf(label, sizeof(label), "`%s` is declared here", o);
        if (!c->infer) {
            iron_borrow_note_step(c->fn, "origin", iron_flow_binding_at(c->table, origin).decl->span,
                                  iron_arena_strdup(c->arena, label, strlen(label)));
            iron_borrow_note_step(c->fn, "end", r->span, "the function returns here");
        }
        emit(c, r->value ? r->value->span : r->span, msg, via_label(c, &c->via[c->n]),
             iron_flow_binding_at(c->table, origin).decl->span, label,
             "return the value itself instead of something that points to it");
    }
}

/* The `return` computed its value before the `defer` blocks of the function
 * ran, and the caller reads it after them (#2340): what they ended is not
 * there any more. */
static void report_deferred_return(Loans *c, void *state) {
    if (!c->cur_return || !claim(c, c->n)) return;
    const Iron_ReturnStmt *r = (const Iron_ReturnStmt *)c->cur_return;
    const Dangle *d = &c->dangle[c->n];
    const char *o = d->origin ? d->origin : "?";
    bool sure = test(dang_all(c, state), c->n);
    const char *callee = d->by.callee ? decl_name(c, d->by.callee) : NULL;
    bool drop = d->by.callee && d->by.callee->kind == IRON_NODE_METHOD_DECL &&
                ((const Iron_MethodDecl *)d->by.callee)->is_drop;
    bool unknown = !callee && (d->payload == (int)IRON_PAYLOAD_FUNCTION_VALUE ||
                               d->payload == (int)IRON_PAYLOAD_CALLEE);
    char msg[400], label[200];
    switch (d->why) {
        case IRON_LOAN_END_PAYLOAD:
            snprintf(msg, sizeof(msg),
                     "the returned value points into the value `%s` held before it %s replaced: %s "
                     "before the caller reads the result", o,
                     sure && !callee && !d->other && !unknown ? "was" : "may have been",
                     drop ? "the function's locals are dropped"
                          : "the function's `defer` blocks run");
            if (callee)
                snprintf(label, sizeof(label), "`%s` may replace the value of `%s` here", callee, o);
            else if (unknown)
                snprintf(label, sizeof(label), "the function called here may replace the value of `%s`", o);
            else if (d->other)
                snprintf(label, sizeof(label), "what is assigned here may be `%s` under another name", o);
            else
                snprintf(label, sizeof(label), "the value of `%s` is replaced here", o);
            break;
        case IRON_LOAN_END_RESET:
            snprintf(msg, sizeof(msg),
                     "the returned value is in storage of the arena `%s`, which %s reset before the "
                     "function returns", o, sure ? "is" : "may be");
            snprintf(label, sizeof(label), "`%s` is reset here", o);
            break;
        case IRON_LOAN_END_RESTORE:
            snprintf(msg, sizeof(msg),
                     "the returned value is in storage of an arena that %s restored to `%s` before "
                     "the function returns", sure ? "is" : "may be", o);
            snprintf(label, sizeof(label), "restored to `%s` here", o);
            break;
        case IRON_LOAN_END_HANDLE:
            snprintf(msg, sizeof(msg),
                     "the returned value points into a `shared` object that %s released before the "
                     "function returns: `%s` held the only handle to it", sure ? "is" : "may be", o);
            snprintf(label, sizeof(label), "`%s` gives up the object here", o);
            break;
        case IRON_LOAN_END_SCOPE:
        case IRON_LOAN_END_FREE:
        case IRON_LOAN_END_REPLACED:
        case IRON_LOAN_END_CALL:
        case IRON_LOAN_END_CAPTURE:
        case IRON_LOAN_END_LEFT:
        default:
            snprintf(msg, sizeof(msg),
                     "the returned value borrows from `%s`, which %s before the function returns", o,
                     sure ? "ends" : "may end");
            snprintf(label, sizeof(label), "`%s` ends here", o);
            break;
    }
    emit(c, r->value ? r->value->span : r->span, msg, via_label(c, &c->via[c->n]), d->where, label,
         drop ? "return a copy of the value"
              : "return a copy of the value, or do in the caller what the `defer` does");
}

/* While the `defer` blocks of a returning function run: a lambda one of
 * them runs has a returned value of its own, and the row of the returned
 * value is the function's. */
static bool outer_returns(const Iron_Flow *f) {
    return iron_flow_exiting_scope(f) && iron_flow_exiting_kind(f) == IRON_FLOW_EXIT_RETURN;
}

static bool defer_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = v->ctx;
    if (n->kind == IRON_NODE_DEFER) *found = true;
    return !*found;
}

/* ── Events ──────────────────────────────────────────────────────────────── */

/* The storage of column `col` is gone: every row that borrowed from it is
 * dangling from here on. */
static void end_in_row(Loans *c, void *state, int row, int col, Iron_Span where, Iron_LoanEnd why,
                       const char *name);

static void end_named_origin(Loans *c, void *state, int col, Iron_Span where, Iron_LoanEnd why,
                             const char *name) {
    for (int i = 0; i < (int)hmlen(c->item_sets); i++) {
        uint64_t *items = item_loans(c, state, c->item_sets[i].key);
        if (items) clear(items, col);
    }
    for (int row = 0; row < c->rows; row++) {
        if (!test(row_loans(c, state, row), col)) continue;
        end_in_row(c, state, row, col, where, why, name);
    }
}

static void end_in_row(Loans *c, void *state, int row, int col, Iron_Span where, Iron_LoanEnd why,
                       const char *name) {
    if (cond_impossible(c, state)) return;
    /* An end under a condition, or of a borrow made under one, is a
     * fact of the paths where the condition held. */
    cond_mark(c, state, row, col,
              test(dang_some(c, state), row) || test(dang_all(c, state), row));
    row_loans_drop(c, state, row, col);
    set(dang_some(c, state), row);
    set(dang_all(c, state), row);
    c->dangle[row].where = where;
    c->dangle[row].origin = name;
    c->dangle[row].why = why;
    c->dangle[row].by = c->ending_by;
    c->dangle[row].swapped = c->ending_swapped;
    c->dangle[row].payload = c->ending_payload;
    c->dangle[row].other = c->ending_other;
    c->dangle[row].around = c->ending_around;
    c->dangle[row].col1 = col + 1;
}

static void end_origin(Loans *c, void *state, int col, Iron_Span where, Iron_LoanEnd why) {
    end_named_origin(c, state, col, where, why, row_name(c, c->col_owner[col]));
}

static void fact(Loans *c, int slot, Iron_BorrowFact what, int to_slot, bool direct,
                 Iron_Span cause);

/* A pointer to a list element is good for the call it was passed to. A
 * row that holds one once that call is over (the callee kept it there, or
 * it was the call's result) is dangling from then on. `where` is the call,
 * or the expression it is part of. */
static void settle_elements(Loans *c, void *state, Iron_Span where) {
    int col = c->elem_col;
    if (col < 0) return;
    const char *origin = "a list";
    if (c->elem_list) {
        char buf[160];
        snprintf(buf, sizeof(buf), "`%s`", c->elem_list);
        origin = iron_arena_strdup(c->arena, buf, strlen(buf));
    }
    for (int row = 0; row < c->rows; row++) {
        if (!test(row_loans(c, state, row), col)) continue;
        row_loans_drop(c, state, row, col);
        /* What the function leaves in storage of its caller, the caller is
         * told by the summary. */
        if (c->infer && c->slot_of_row[row] >= 0)
            fact(c, c->slot_of_row[row], IRON_BORROW_FACT_STALE, -1, false, where);
        /* The result, storage of the caller: not read here. */
        if (row >= c->n && !is_frow(c, row)) continue;
        cond_mark(c, state, row, -1, true);
        set(dang_some(c, state), row);
        set(dang_all(c, state), row);
        c->dangle[row].where = where;
        c->dangle[row].origin = origin;
        c->dangle[row].why = IRON_LOAN_END_CALL;
        c->dangle[row].by.callee = NULL;
    }
}

/* ── What the function does with its parameters ──────────────────────────── */

static Iron_BorrowParamSummary *own_param(Loans *c, int slot) {
    if (!c->infer || !c->own || slot < 0 || slot >= c->own->param_count) return NULL;
    return &c->own->params[slot];
}

/* Records one fact about parameter `slot` in the summary being inferred. */
static void fact(Loans *c, int slot, Iron_BorrowFact what, int to_slot, bool direct,
                 Iron_Span cause) {
    Iron_BorrowParamSummary *p = own_param(c, slot);
    if (!p) return;
    /* The object an `init` builds is new: nobody holds an element of its
     * lists yet. */
    if (what == IRON_BORROW_FACT_RESTRUCTURES && slot == 0 && c->own->has_self &&
        c->root->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)c->root)->is_init)
        return;
    bool added = false;
    switch (what) {
        case IRON_BORROW_FACT_TO_RESULT:    added = !p->to_result;    p->to_result = true;    break;
        case IRON_BORROW_FACT_ESCAPES:      added = !p->escapes;      p->escapes = true;      break;
        case IRON_BORROW_FACT_RESTRUCTURES: added = !p->restructures; p->restructures = true; break;
        case IRON_BORROW_FACT_RESETS:       added = !p->resets;       p->resets = true;       break;
        case IRON_BORROW_FACT_STALE:        added = !p->stale;        p->stale = true;        break;
        case IRON_BORROW_FACT_TO_PARAM:
            if (to_slot < 0 || to_slot >= IRON_BORROW_SUMMARY_MAX_SLOTS || to_slot == slot) return;
            added = !((p->to_param >> to_slot) & 1u);
            if (added && p->to_param) cause = p->cause[what];   /* keep the first */
            p->to_param |= (uint64_t)1 << to_slot;
            break;
        case IRON_BORROW_FACT_COUNT:
        default:
            return;
    }
    if (added) {
        p->cause[what] = cause;
        c->own_changed = true;
    }
    if (direct && !((p->direct >> (int)what) & 1u)) {
        p->direct |= (uint8_t)(1u << (int)what);
        c->own_changed = true;
    }
}

/* `loans` reach the result, a place that outlives the call, or what slot
 * `to_slot` stands for: a fact for every parameter they came from. */
static void flow_facts(Loans *c, Iron_Flow *f, const uint64_t *loans, Iron_BorrowFact what,
                       int to_slot, Iron_Span cause) {
    if (!c->infer || !iron_flow_final(f)) return;
    for (int col = 0; col < c->cols; col++)
        if (test(loans, col) && c->col_slot[col] >= 0)
            fact(c, c->col_slot[col], what, to_slot, c->col_addr[col] != 0, cause);
    if (what != IRON_BORROW_FACT_TO_RESULT && what != IRON_BORROW_FACT_TO_PARAM) return;
    /* A pointer into the value of a place the caller names (#2278). */
    for (int i = 0; i < (int)arrlen(c->watch_col); i++) {
        Iron_BorrowInto in;
        if (!test(loans, c->watch_col[i]) || !iron_payload_watch_named(c->watch, i, c->root, &in)) continue;
        in.to = what == IRON_BORROW_FACT_TO_RESULT ? -1 : to_slot;
        in.field = in.to >= 0 ? c->store_field : NULL;
        if (in.to < c->own->param_count && in.slot < c->own->param_count &&
            iron_borrow_summary_add_into(c->own, &in, c->keep))
            c->own_changed = true;
    }
}

static const uint64_t *with_cells(Loans *c, void *state, const uint64_t *loans);
static void kept_cell_stored(Loans *c, Iron_Flow *f, void *state, int row, const uint64_t *loans,
                             Iron_Span cause);

static const char *first_field(const Iron_Node *place);

/* `loans` were stored in `row`. */
static void note_store(Loans *c, Iron_Flow *f, void *state, int row, const uint64_t *loans,
                       Iron_Span cause) {
    if (row < 0) return;
    if (c->slot_of_row[row] >= 0)
        flow_facts(c, f, with_cells(c, state, loans), IRON_BORROW_FACT_TO_PARAM,
                   c->slot_of_row[row], cause);
    if (c->cell_count) kept_cell_stored(c, f, state, row, loans, cause);
}

static bool any(const Loans *c, const uint64_t *loans) {
    for (int i = 0; i < c->col_words; i++)
        if (loans[i]) return true;
    return false;
}

/* A mutable variable declared at the top level. */
static bool is_global_var(const Loans *c, const Iron_Node *ident) {
    if (!ident || ident->kind != IRON_NODE_IDENT) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)ident)->resolved_sym;
    if (!sym || sym->sym_kind != IRON_SYM_VARIABLE || !sym->decl_node) return false;
    if (sym->decl_node->kind != IRON_NODE_VAR_DECL && sym->decl_node->kind != IRON_NODE_VAL_DECL)
        return false;
    return iron_flow_binding_index(c->table, iron_flow_ident_binding(ident)) < 0;
}

static const Iron_Node *root_of(const Iron_Node *e) {
    while (e) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) e = ((const Iron_IndexExpr *)e)->object;
        else break;
    }
    return e;
}

/* ── B4: places that outlive what the function can follow ────────────────── */

typedef enum {
    LONG_NONE,
    LONG_GLOBAL,   /* a global */
    LONG_RC,       /* an `rc` object, reached through any handle */
    LONG_CALLER    /* storage of the caller: what a pointer parameter points to, `self` */
} LongKind;

/* Where a store into `place` lands when it is not in a row of this
 * function. `handle`: the expression is an argument a callee stores
 * through (a pointer, an `rc` handle, a receiver), not the place written. */
static LongKind long_lived(const Loans *c, const Iron_Node *place, bool handle,
                           const char **name) {
    const Iron_Node *e = place;
    *name = NULL;
    if (handle && e && e->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        e = ((const Iron_UnaryExpr *)e)->operand;
    bool rc = false, through = false;
    if (handle) {
        const Iron_Type *t = e ? strip(expr_type(e)) : NULL;
        if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC)) rc = true;
        if (t && t->kind == IRON_TYPE_PTR) through = true;
    }
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX)) {
        const Iron_Node *obj = e->kind == IRON_NODE_FIELD_ACCESS
                                   ? ((const Iron_FieldAccess *)e)->object
                                   : ((const Iron_IndexExpr *)e)->object;
        const Iron_Type *t = obj ? strip(expr_type(obj)) : NULL;
        if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC)) rc = true;
        if (t && t->kind == IRON_TYPE_PTR) through = true;
        e = obj;
    }
    if (rc) return LONG_RC;
    if (!e || e->kind != IRON_NODE_IDENT) return LONG_NONE;
    const Iron_Ident *id = (const Iron_Ident *)e;
    *name = id->name;
    if (is_global_var(c, e)) return LONG_GLOBAL;
    int idx = binding_of(c, e);
    if (idx < 0) {
        /* The implicit `self`: the object belongs to the caller. */
        bool self = id->name && strcmp(id->name, "self") == 0 && id->resolved_sym &&
                    id->resolved_sym->decl_node == c->root;
        return self && (e != place || handle) ? LONG_CALLER : LONG_NONE;
    }
    if (idx >= c->n || c->kind[idx] != KIND_PARAM) return LONG_NONE;
    const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
    if (!d || d->kind != IRON_NODE_PARAM) return LONG_NONE;
    const Iron_Param *p = (const Iron_Param *)d;
    const Iron_Type *pt = strip(p->resolved_type);
    if (p->is_var) return LONG_CALLER;
    if (pt && pt->kind == IRON_TYPE_PTR) return through ? LONG_CALLER : LONG_NONE;
    if (p->name && strcmp(p->name, "self") == 0) return LONG_CALLER;
    return LONG_NONE;
}

/* A local of this function among the origins of `loans`, or -1. A global
 * has no column, and what a parameter stands for is the caller's to
 * answer for, through this function's summary. `ends`: only a local whose
 * storage ends with the function; a `var` a closure mentions lives in a
 * cell that the closure keeps alive. */
static int local_origin(const Loans *c, const uint64_t *loans, bool ends) {
    for (int col = 0; col < c->cols; col++) {
        if (!test(loans, col) || c->col_slot[col] >= 0) continue;
        /* A pointer stored before a handle escapes can still be valid
         * after return. Only a handle confined for its entire lifetime
         * supports a diagnostic at the store itself. */
        if (c->rc_locals && col >= c->rc_first && !iron_rc_single(c->rc_locals, col - c->rc_first))
            continue;
        int owner = c->col_owner[col];
        if (owner < 0 || owner >= c->n || c->kind[owner] == KIND_PARAM) continue;
        if (ends && test(c->pinned, owner) && !(c->cell_dies && test(c->cell_dies, owner)))
            continue;
        return owner;
    }
    return -1;
}

/* `loans` are stored in a place that outlives the origin: E0378 for a
 * long-lived place (B4), E0376 for storage of the caller (B1). `via`: the
 * callee that does the storing, when a call does. */
static void report_long(Loans *c, Iron_Flow *f, const uint64_t *loans, LongKind kind,
                        const char *dest, const Iron_Node *value, Iron_Span at, const Via *via) {
    if (c->infer) {
        /* An element pointer left in storage of the caller: `stale(dest)`. */
        if (kind == LONG_CALLER && dest && c->own && c->elem_col >= 0 &&
            test(loans, c->elem_col) && iron_flow_final(f)) {
            for (int s = 0; s < c->own->param_count; s++)
                if (c->own->params[s].name && strcmp(c->own->params[s].name, dest) == 0)
                    fact(c, s, IRON_BORROW_FACT_STALE, -1, false, at);
        }
        return;
    }
    if (kind == LONG_NONE || !iron_flow_final(f)) return;
    /* A view kept anywhere is E0369 on every build. */
    const Iron_Type *vt = value ? strip(expr_type(value)) : NULL;
    if (vt && (vt->kind == IRON_TYPE_VIEW || has_view_field(vt))) return;
    if (c->elem_col >= 0 && test(loans, c->elem_col)) {
        /* B1: an element is lent for one call, and this place outlives it. */
        char into[200], emsg[400];
        if (kind == LONG_CALLER && dest && strcmp(dest, "self") == 0)
            snprintf(into, sizeof(into), "`self`");
        else if (kind == LONG_CALLER)
            snprintf(into, sizeof(into), "what `%s` points to", dest ? dest : "?");
        else if (kind == LONG_GLOBAL && dest)
            snprintf(into, sizeof(into), "the global `%s`", dest);
        else if (kind == LONG_GLOBAL)
            snprintf(into, sizeof(into), "a place that outlives the call");
        else
            snprintf(into, sizeof(into), "a `shared` object");
        if (c->elem_list)
            snprintf(emsg, sizeof(emsg),
                     "a pointer to an element of `%s` is kept in %s, which outlives the call the "
                     "element was lent to", c->elem_list, into);
        else
            snprintf(emsg, sizeof(emsg),
                     "a pointer to an element of a list is kept in %s, which outlives the call "
                     "the element was lent to", into);
        Iron_Span none;
        memset(&none, 0, sizeof(none));
        arrput(c->stale_results, at);   /* the call's result is not reported as well */
        emit(c, at, emsg, "the element is borrowed for this call only", none, NULL,
             "a pointer to an element of a growable list is valid during the call it is passed "
             "to and stale afterwards: keep the index, or a copy of the value");
        return;
    }
    int origin = local_origin(c, loans, kind == LONG_CALLER);
    if (origin < 0) return;
    const char *o = row_name(c, origin);
    const char *what = value && value->kind == IRON_NODE_LAMBDA ? "a closure" : "a value";
    char msg[640], label[400], decl[160], where[320];
    const char *caret = value && value->kind == IRON_NODE_UNARY &&
                        ((const Iron_UnaryExpr *)value)->op == IRON_OP_IMPLICIT_ADDRESS
                      ? ((const Iron_UnaryExpr *)value)->address_reason : NULL;
    snprintf(decl, sizeof(decl), "`%s` is declared here", o);
    Iron_Span origin_span = iron_flow_binding_at(c->table, origin).decl->span;
    if (via && via->callee) {
        cause_text(via, where, sizeof(where));
        const char *callee = decl_name(c, via->callee);
        if (via->fact == IRON_BORROW_FACT_ESCAPES)
            snprintf(label, sizeof(label), "`%s` keeps `%s` in a place that outlives the call%s",
                     callee, via->src ? via->src : "its argument", where);
        else
            snprintf(label, sizeof(label), "`%s` keeps `%s` in `%s`%s", callee,
                     via->src ? via->src : "its argument", via->dest ? via->dest : "?", where);
        caret = iron_arena_strdup(c->arena, label, strlen(label));
    }
    if (kind == LONG_CALLER) {
        bool cell = c->cell_dies && test(c->cell_dies, origin);
        if (value && hmgeti(c->copy_addr, value) >= 0)
            snprintf(msg, sizeof(msg),
                     "a pointer to `%s` taken in a closure that captured it by value points to "
                     "the closure's own copy, which ends when the closure returns, and is stored "
                     "in %s%s%s, which outlives it", o,
                     dest && strcmp(dest, "self") == 0 ? "`self`" : "what `",
                     dest && strcmp(dest, "self") == 0 ? "" : (dest ? dest : "?"),
                     dest && strcmp(dest, "self") == 0 ? "" : "` points to");
        else if (cell)
            snprintf(msg, sizeof(msg),
                     "%s that borrows from `%s` is stored in %s%s%s, which outlives `%s`: no "
                     "closure that captured `%s` outlives the function", what, o,
                     dest && strcmp(dest, "self") == 0 ? "`self`" : "what `",
                     dest && strcmp(dest, "self") == 0 ? "" : (dest ? dest : "?"),
                     dest && strcmp(dest, "self") == 0 ? "" : "` points to", o, o);
        else if (dest && strcmp(dest, "self") == 0)
            snprintf(msg, sizeof(msg),
                     "%s that borrows from `%s` is stored in `self`, which outlives `%s`", what,
                     o, o);
        else
            snprintf(msg, sizeof(msg),
                     "%s that borrows from `%s` is stored in what `%s` points to, which outlives "
                     "`%s`", what, o, dest ? dest : "?", o);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_OUTLIVES, at, msg, caret, origin_span,
            iron_arena_strdup(c->arena, decl, strlen(decl)),
            "store a copy of the value, or let the caller own what is pointed to");
        return;
    }
    if (via && via->callee && via->fact == IRON_BORROW_FACT_ESCAPES)
        snprintf(msg, sizeof(msg),
                 "cannot pass %s that borrows from `%s` to `%s`, which keeps it in a place that "
                 "outlives the call", what, o, decl_name(c, via->callee));
    else if (kind == LONG_GLOBAL)
        snprintf(msg, sizeof(msg),
                 "cannot store %s that borrows from `%s` in the global `%s`, which outlives it",
                 what, o, dest ? dest : "?");
    else
        snprintf(msg, sizeof(msg),
                 "cannot store %s that borrows from `%s` in a `shared` object, which may outlive it",
                 what, o);
    iron_borrow_violation_labeled(
        c->fn, c->arena, c->diags, IRON_ERR_BORROW_LONG_LIVED, at, msg, caret, origin_span,
        iron_arena_strdup(c->arena, decl, strlen(decl)),
        "keep a copy of the value or a `shared` handle to it there: a global, a `shared` object and "
        "what a callee keeps may only hold pointers to globals");
}

static const uint64_t *cells_leave(Loans *c, Iron_Flow *f, void *state, const uint64_t *loans,
                                   Iron_Span at, const char *note);

/* `loans` are stored into `place`, which no row of this function stands
 * for. A summary being inferred learns that they escape. */
static void store_outside(Loans *c, Iron_Flow *f, void *state, const uint64_t *loans,
                          const Iron_Node *place, bool handle, const Iron_Node *value,
                          Iron_Span at, const Via *via) {
    const char *dest;
    LongKind kind = long_lived(c, place, handle, &dest);
    /* A `var` parameter has a row, which says at the return what is left in
     * it; for a summary all storage of the caller has one. */
    if (kind == LONG_CALLER && (c->infer || (plain_root(c, place) >= 0 && plain_root(c, place) < c->n &&
                                             test(c->var_params, plain_root(c, place)))))
        loans = with_cells(c, state, loans);
    else if (kind != LONG_NONE)
        loans = cells_leave(c, f, state, loans, at, "the closure kept here");
    if (kind == LONG_GLOBAL || kind == LONG_RC)
        flow_facts(c, f, loans, IRON_BORROW_FACT_ESCAPES, -1, at);
    int before = c->infer ? 0 : c->fn->violations;
    report_long(c, f, loans, kind, dest, value, at, via);
    if (!c->infer && kind == LONG_CALLER && c->fn->violations > before) {
        /* The store through the reference already reported this escape. */
        int row = plain_root(c, place);
        if (row >= 0) set(c->reported, row);
    }
}

static int rest_of_field(const Loans *c, int row) { return c->rest_row ? c->rest_row[row] : -1; }
static bool row_stale(const Loans *c, void *state, int row);
static int stale_row(const Loans *c, void *state, int row);

/* The local an argument or a receiver is, or NULL. */
static const Iron_Node *own_place(const Iron_Node *e) {
    if (e && e->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        e = ((const Iron_UnaryExpr *)e)->operand;
    return e && e->kind == IRON_NODE_IDENT ? e : NULL;
}

/* What the callee says of the fields of the local `idx`, which have rows,
 * when `at` hands it over; `slot`: as which argument (#2278). */
static const Iron_BorrowSummary *own_fields_of(Loans *c, int idx, const Iron_Node *at, int *slot) {
    if (idx < 0 || idx >= c->n || !c->own_call || !c->frow_first || c->frow_first[idx] < 0) return NULL;
    ptrdiff_t call = hmgeti(c->own_call, at);
    if (call < 0) return NULL;
    *slot = c->own_call[call].value.slot;
    if (*slot < 0) return NULL;   /* given twice */
    return iron_borrow_summary_of(c->summaries, iron_borrow_callee_of(c->summaries, c->own_call[call].value.call));
}

static const Iron_BorrowOwnField *own_field(const Iron_BorrowSummary *s, int slot, const char *name) {
    for (int i = 0; i < s->own_field_count; i++)
        if (s->own_fields[i].slot == slot && strcmp(s->own_fields[i].name, name) == 0) return &s->own_fields[i];
    return NULL;
}

/* Is every field of the local that is stale stale because the value of an
 * interface place is gone, and not read by the callee? */
static bool stale_fields_unread(Loans *c, void *state, int idx, const Iron_Node *at) {
    int slot;
    const Iron_BorrowSummary *s = own_fields_of(c, idx, at, &slot);
    if (!s) return false;
    bool some = false;
    for (int r = c->frow_first[idx]; r < c->rows && c->frows[r - c->frow_base].owner == idx; r++) {
        if (rest_of_field(c, r) >= 0 && row_stale(c, state, rest_of_field(c, r))) return false;
        if (!test(dang_some(c, state), r) && !test(dang_all(c, state), r)) continue;
        const Iron_BorrowOwnField *f = own_field(s, slot, c->frows[r - c->frow_base].field);
        if (c->dangle[r].why != IRON_LOAN_END_PAYLOAD || (f && f->reads)) return false;
        some = true;
    }
    return some;
}

static bool type_has_drop(Loans *c, const Iron_Type *t, int depth);
static bool has_drop(Loans *c, int idx);

/* A pointer that goes over a call in a field the callee does not leave
 * stale. */
struct Kept { int row, col; };

/* Is the watched value `i` in the local `idx` itself? */
static bool watched_inside(const Loans *c, int i, int idx) {
    return iron_payload_watch_inside(c->watch, i, iron_flow_binding_at(c->table, idx).decl);
}

/* A local whose fields have rows and the fields agree on the watched
 * values: what came with a value given to the local whole may be in any
 * field, and what a field holds, or lost, the local does. */
static void agree_fields(Loans *c, void *state) {
    int watched = (int)arrlen(c->watch_col);
    if (!watched || !c->frow_first) return;
    for (int first = c->frow_base; first < c->rows;) {
        int idx = c->frows[first - c->frow_base].owner, end = first;
        if (idx < 0) break;   /* the rest rows, which are last */
        while (end < c->rows && c->frows[end - c->frow_base].owner == idx) end++;
        for (int i = 0; i < watched; i++) {
            int col = c->watch_col[i], holders = 0;
            for (int r = first; r < end; r++) holders += test(row_loans(c, state, r), col);
            /* (Written only when it changes: a write forgets the paths.) */
            bool here = test(row_loans(c, state, idx), col);
            if (holders && !here) set(row_loans_mut(c, state, idx), col);
            else if (!holders && here)
                for (int r = first; r < end; r++) set(row_loans_mut(c, state, r), col);
        }
        for (int r = first; r < end; r++) {
            if (c->dangle[r].why != IRON_LOAN_END_PAYLOAD) continue;
            bool some = test(dang_some(c, state), r), all = test(dang_all(c, state), r);
            if ((some || all) && !test(dang_some(c, state), idx) && !test(dang_all(c, state), idx))
                c->dangle[idx] = c->dangle[r];
            if (some) set(dang_some(c, state), idx);
            if (all) set(dang_all(c, state), idx);
        }
        first = end;
    }
}

/* Does the callee leave in the field a pointer into the value the place in
 * the field `from` of the object held before? */
static bool left_stale(const Iron_BorrowOwnField *f, const char *from) {
    return f && f->leaves_stale && (!f->stale_by || !from || strcmp(f->stale_by, from) == 0);
}

/* The field row `r` of the local `idx` no longer holds `col`, and the local
 * does not when no other field does. */
static void field_loan_drop(Loans *c, void *state, int idx, int r, int col) {
    if (!test(row_loans(c, state, r), col)) return;
    row_loans_drop(c, state, r, col);
    for (int o = c->frow_first[idx]; o < c->rows && c->frows[o - c->frow_base].owner == idx; o++)
        if (test(row_loans(c, state, o), col)) return;
    row_loans_drop(c, state, idx, col);
}

/* The field `r` took another value: it is not stale any more, and the local
 * is not when it was only for this field. */
static void field_fresh(Loans *c, void *state, int idx, int r) {
    if (!test(dang_some(c, state), r) && !test(dang_all(c, state), r)) return;
    if (c->dangle[r].why != IRON_LOAN_END_PAYLOAD) return;
    clear(dang_some(c, state), r);
    clear(dang_all(c, state), r);
    if (c->dangle[idx].why != IRON_LOAN_END_PAYLOAD) return;
    for (int o = c->frow_first[idx]; o < c->rows && c->frows[o - c->frow_base].owner == idx; o++)
        if (test(dang_some(c, state), o) || test(dang_all(c, state), o)) {
            c->dangle[idx] = c->dangle[o];
            return;
        }
    clear(dang_some(c, state), idx);
    clear(dang_all(c, state), idx);
}

/* Does the summary say what the pointer is that the callee stores in the
 * field? When it does not, the field may hold what it held. */
static bool store_known(const Loans *c, const Iron_BorrowSummary *s, int slot, const Iron_BorrowOwnField *f, int idx) {
    for (int i = 0; i < s->into_count; i++)
        if (s->into[i].to == slot && (!s->into[i].field || strcmp(s->into[i].field, f->name) == 0)) return true;
    for (int from = 0; from < s->param_count; from++)
        if (from != slot && iron_borrow_summary_flows(s, from, slot)) return true;
    for (int i = 0; f->takes && i < s->own_field_count; i++)
        if (s->own_fields[i].slot != slot && (s->own_fields[i].passes || s->own_fields[i].shares)) return true;
    for (int r = c->frow_first[idx]; f->takes && r < c->rows && c->frows[r - c->frow_base].owner == idx; r++) {
        const Iron_Type *t = strip(c->frows[r - c->frow_base].type);
        const Iron_BorrowOwnField *o = own_field(s, slot, c->frows[r - c->frow_base].field);
        if (o && o != f && (o->passes || o->shares) && t && t->kind != IRON_TYPE_INTERFACE) return true;
    }
    return false;
}

static void take_out(Loans *c, const Iron_Node *arg, int col) {
    struct TakenOut t = { c->own_call[hmgeti(c->own_call, arg)].value.call, col };
    for (int i = 0; i < (int)arrlen(c->taken_out); i++)
        if (c->taken_out[i].call == t.call && c->taken_out[i].col == col) return;
    arrput(c->taken_out, t);
}

/* Before the values a call replaces end: of each object it is given, a
 * field the callee sets loses what it held, and one it does not leave
 * stale is good after the call (`kept`: a refresh that is done only when
 * it is needed replaces the value and the pointer, or neither). */
static void own_arg_before(Loans *c, void *state, const Iron_Node *arg, struct Kept **kept) {
    arg = own_place(arg);
    int idx = arg ? binding_of(c, arg) : -1, slot;
    const Iron_BorrowSummary *s = own_fields_of(c, idx, arg, &slot);
    if (!s) return;
    for (int r = c->frow_first[idx]; r < c->rows && c->frows[r - c->frow_base].owner == idx; r++) {
        const Iron_BorrowOwnField *f = own_field(s, slot, c->frows[r - c->frow_base].field);
        bool gone = f && f->sets && !f->passes && (!f->stores || store_known(c, s, slot, f, idx));
        if (gone) field_fresh(c, state, idx, r);
        for (int i = 0; i < (int)arrlen(c->watch_col); i++) {
            int col = c->watch_col[i];
            if (!test(row_loans(c, state, r), col)) continue;
            if (!gone && (left_stale(f, iron_payload_watch_field(c->watch, i)) || !watched_inside(c, i, idx))) continue;
            field_loan_drop(c, state, idx, r, col);
            if (gone && f->returns) take_out(c, arg, col);
            struct Kept k = { r, col };
            if (!gone) arrput(*kept, k);
        }
    }
}

/* After it: a pointer the callee passed on may be in any other field that
 * takes one, of this object or of another it was given. */
static void own_arg_after(Loans *c, void *state, const Iron_Node *arg, const Iron_Node *into) {
    arg = own_place(arg);
    into = own_place(into);
    int idx = arg ? binding_of(c, arg) : -1, slot, dest = into ? binding_of(c, into) : -1, to_slot;
    const Iron_BorrowSummary *s = own_fields_of(c, idx, arg, &slot);
    if (!s || !own_fields_of(c, dest, into, &to_slot)) return;
    for (int r = c->frow_first[idx]; r < c->rows && c->frows[r - c->frow_base].owner == idx; r++) {
        const Iron_BorrowOwnField *f = own_field(s, slot, c->frows[r - c->frow_base].field);
        if (!f || (!f->passes && !f->shares)) continue;
        bool stale = f->passes && c->dangle[r].why == IRON_LOAN_END_PAYLOAD &&
                     (test(dang_some(c, state), r) || test(dang_all(c, state), r));
        for (int o = c->frow_first[dest]; o < c->rows && c->frows[o - c->frow_base].owner == dest; o++) {
            const Iron_BorrowOwnField *to = own_field(s, to_slot, c->frows[o - c->frow_base].field);
            if (o == r || !to || !to->takes) continue;
            for (int i = 0; i < (int)arrlen(c->watch_col); i++)
                if (test(row_loans(c, state, r), c->watch_col[i]) && !test(row_loans(c, state, o), c->watch_col[i]))
                    set(row_loans_mut(c, state, o), c->watch_col[i]);
            if (!stale || test(dang_some(c, state), o)) continue;
            c->dangle[o] = c->dangle[r];
            set(dang_some(c, state), o);
        }
    }
}

/* Argument `a` of a call, or its receiver. */
static const Iron_Node *call_operand(const Iron_Node *call, int a) {
    if (a >= 0) return call_arg(call, a);
    return call->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)call)->object : NULL;
}

static void own_fields_before(Loans *c, void *state, const Iron_Node *call, struct Kept **kept) {
    if (!c->own_call || (call->kind != IRON_NODE_METHOD_CALL && call->kind != IRON_NODE_CALL)) return;
    agree_fields(c, state);
    if (call->kind == IRON_NODE_METHOD_CALL)
        own_arg_before(c, state, ((const Iron_MethodCallExpr *)call)->object, kept);
    for (int a = 0; call_arg(call, a); a++) own_arg_before(c, state, call_arg(call, a), kept);
}

/* And in an argument that is no such object: `b.to(q)` leaves `b.p` in `q`.
 * An object given twice may have it in any field. */
static void own_arg_leaves(Loans *c, void *state, const Iron_Node *call, int a) {
    const Iron_Node *arg = own_place(call_operand(call, a));
    int idx = arg ? binding_of(c, arg) : -1, slot, watched = (int)arrlen(c->watch_col);
    if (idx < 0 || idx >= c->n || !c->frow_first || c->frow_first[idx] < 0 || !watched) return;
    ptrdiff_t use = hmgeti(c->own_call, arg);
    if (use >= 0 && c->own_call[use].value.slot < 0) {
        for (int r = c->frow_first[idx]; r < c->rows && c->frows[r - c->frow_base].owner == idx; r++)
            for (int i = 0; i < watched; i++)
                if (test(row_loans(c, state, idx), c->watch_col[i]) && !test(row_loans(c, state, r), c->watch_col[i]))
                    set(row_loans_mut(c, state, r), c->watch_col[i]);
        return;
    }
    const Iron_BorrowSummary *s = own_fields_of(c, idx, arg, &slot);
    if (!s) return;
    Callee k = callee_of(c, call);
    for (int b = IRON_LOAN_RECEIVER; b < 0 || call_arg(call, b); b++) {
        const Iron_Node *y = call_operand(call, b);
        const Iron_Param *param;
        int to = y && b != a ? arg_slot(&k, b, &param) : -1, other;
        if (to < 0 || !(b < 0 || param_by_ref(param)) || !can_carry(expr_type(y), 0)) continue;
        if (own_place(y) && own_fields_of(c, binding_of(c, own_place(y)), own_place(y), &other)) continue;
        if (y->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)y)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
            y = ((const Iron_UnaryExpr *)y)->operand;
        int rows[8], count = store_rows(c, state, y, rows, 8);
        for (int r = c->frow_first[idx]; r < c->rows && c->frows[r - c->frow_base].owner == idx; r++) {
            const Iron_BorrowOwnField *f = own_field(s, slot, c->frows[r - c->frow_base].field);
            for (int i = 0; f && (f->passes || f->shares) && i < watched; i++) {
                if (!test(row_loans(c, state, r), c->watch_col[i])) continue;
                for (int d = 0; d < count; d++) {
                    int part = binding_of(c, root_of(y)) == rows[d] ? frow_of(c, rows[d], first_field(y)) : -1;
                    if (!test(row_loans(c, state, rows[d]), c->watch_col[i]))
                        set(row_loans_mut(c, state, rows[d]), c->watch_col[i]);
                    if (part >= 0 && !test(row_loans(c, state, part), c->watch_col[i]))
                        set(row_loans_mut(c, state, part), c->watch_col[i]);
                }
            }
        }
    }
}

static void own_fields_after(Loans *c, void *state, const Iron_Node *call, struct Kept *kept) {
    if (!c->own_call || (call->kind != IRON_NODE_METHOD_CALL && call->kind != IRON_NODE_CALL)) return;
    for (int i = 0; i < (int)arrlen(kept); i++) {
        set(row_loans_mut(c, state, kept[i].row), kept[i].col);
        set(row_loans_mut(c, state, c->frows[kept[i].row - c->frow_base].owner), kept[i].col);
    }
    for (int a = IRON_LOAN_RECEIVER; a < 0 || call_arg(call, a); a++)
        for (int b = IRON_LOAN_RECEIVER; b < 0 || call_arg(call, b); b++)
            own_arg_after(c, state, call_operand(call, a), call_operand(call, b));
    for (int a = IRON_LOAN_RECEIVER; a < 0 || call_arg(call, a); a++) own_arg_leaves(c, state, call, a);
    agree_fields(c, state);
}

/* What the result of the call holds of the fields of the objects it is
 * given: `func gives() -> ?*Cell { return self.p }`. */
static void fields_result(Loans *c, void *state, const Iron_Node *call, uint64_t *out) {
    if (!c->own_call || !can_carry(expr_type(call), 0)) return;
    for (int i = 0; i < (int)arrlen(c->taken_out); i++)
        if (c->taken_out[i].call == call) set(out, c->taken_out[i].col);
    for (int a = IRON_LOAN_RECEIVER; a < 0 || call_arg(call, a); a++) {
        const Iron_Node *arg = own_place(call_operand(call, a));
        int idx = arg ? binding_of(c, arg) : -1, slot;
        const Iron_BorrowSummary *s = own_fields_of(c, idx, arg, &slot);
        for (int r = s ? c->frow_first[idx] : c->rows; r < c->rows && c->frows[r - c->frow_base].owner == idx; r++) {
            const Iron_BorrowOwnField *f = own_field(s, slot, c->frows[r - c->frow_base].field);
            for (int i = 0; f && f->returns && i < (int)arrlen(c->watch_col); i++)
                if (test(row_loans(c, state, r), c->watch_col[i])) set(out, c->watch_col[i]);
        }
    }
}

/* Does the `drop` block of the local read a pointer it holds whose value
 * of an interface place is gone? */
static bool drop_reads_stale(Loans *c, void *state, int idx) {
    if ((!test(dang_some(c, state), idx) && !test(dang_all(c, state), idx)) ||
        c->dangle[idx].why != IRON_LOAN_END_PAYLOAD || !has_drop(c, idx))
        return false;
    const Iron_Type *t = strip(c->type[idx]);
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!od || !c->frow_first || c->frow_first[idx] < 0) return true;
    /* What its own block reads, and any field with a block of its own. */
    const Iron_BorrowSummary *s = NULL;
    int total = c->program->decl_count + c->program->prelude_decl_count;
    for (int i = 0; i < total && !s; i++) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)c->program->decls[i];
        if (md && md->kind == IRON_NODE_METHOD_DECL && md->is_drop && md->type_name && od->name &&
            strcmp(md->type_name, od->name) == 0)
            s = iron_borrow_summary_of(c->summaries, (const Iron_Node *)md);
    }
    int self = s ? iron_borrow_summary_self_slot(s) : -1;
    bool known = self >= 0 && ((s->own_fields_known >> self) & 1);
    for (int r = c->frow_first[idx]; r < c->rows && c->frows[r - c->frow_base].owner == idx; r++) {
        if (!test(dang_some(c, state), r) && !test(dang_all(c, state), r)) continue;
        const Iron_BorrowOwnField *f = known ? own_field(s, self, c->frows[r - c->frow_base].field) : NULL;
        if ((s && !known) || (f && f->reads) || type_has_drop(c, c->frows[r - c->frow_base].type, 0))
            return true;
    }
    return false;
}

static void use(Iron_Flow *f, void *state, int idx, const Iron_Node *at) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    if (idx < 0 || !iron_flow_final(f)) return;
    /* `x.f`: what is read is the field, and another field's borrow that
     * ended says nothing about it. */
    idx = read_row(c, idx, at);
    if (idx < 0) return;
    int shared = idx;
    if (c->run_depth > 0 && c->cell_rd[idx] >= 0) idx = stale_row(c, state, idx);
    if (idx < 0 || !row_stale(c, state, idx)) return;
    if (stale_fields_unread(c, state, shared, at)) return;
    if (c->run_depth > 0) {
        /* A lambda read where it is called: what is its own is asked when
         * its body is read by itself, what it copied when it was made. */
        if (c->run_quiet || shared < 0 || c->cell_rd[shared] < 0) return;
        const char *outer = c->run_note;
        c->run_note = "the closure called here";
        report_use(c, state, idx, c->run_at, false);
        c->run_note = outer;
        return;
    }
    report_use(c, state, idx, at->span, false);
}

static void empty_row(Loans *c, void *state, int row) {
    memset(row_loans_mut(c, state, row), 0, sizeof(uint64_t) * (size_t)c->col_words);
    clear(dang_some(c, state), row);
    clear(dang_all(c, state), row);
}

static void rebind(Loans *c, void *state, int row, const uint64_t *loans) {
    if (c->track_call_pointers) clear(expired_rows(c, state), row);
    memcpy(row_loans_mut(c, state, row), loans, sizeof(uint64_t) * (size_t)c->col_words);
    clear(dang_some(c, state), row);
    clear(dang_all(c, state), row);
    if (rest_of_field(c, row) >= 0) empty_row(c, state, rest_of_field(c, row));
    /* Field origins of the previous value do not survive replacement. */
    if (row < c->n && c->frow_first && c->frow_first[row] >= 0)
        for (int r = c->frow_first[row]; r < c->rows && c->frows[r - c->frow_base].owner == row; r++) {
            if (c->track_call_pointers) clear(expired_rows(c, state), r);
            empty_row(c, state, r);
            if (rest_of_field(c, r) >= 0) empty_row(c, state, rest_of_field(c, r));
        }
}

/* One field of `idx` is about to be stored, and the local's row to become
 * what the fields hold (sum_fields). What it holds that no field does came
 * with a value given to it whole, and any field may have it: their rest
 * rows keep it, for the closures that read one of them. */
static void keep_rest(Loans *c, void *state, int idx) {
    if (!c->rest_row) return;
    int first = c->frow_first[idx], end = first;
    uint64_t *rest = scratch(c);
    if (!rest) return;
    memcpy(rest, row_loans(c, state, idx), sizeof(uint64_t) * (size_t)c->col_words);
    bool stale = row_stale(c, state, idx);
    for (; end < c->rows && c->frows[end - c->frow_base].owner == idx; end++) {
        const uint64_t *held = row_loans(c, state, end);
        for (int w = 0; w < c->col_words; w++) rest[w] &= ~held[w];
        if (row_stale(c, state, end)) stale = false;
    }
    if (!stale && !any(c, rest)) return;
    for (int r = first; r < end; r++) {
        int to = c->rest_row[r];
        if (to < 0) continue;
        or_into(c, row_loans_mut(c, state, to), rest);
        if (!stale) continue;
        cond_mark(c, state, to, -1, true);
        set(dang_some(c, state), to);
        c->dangle[to] = c->dangle[idx];
    }
}

/* The local's row is what its fields hold between them, and it is
 * dangling when one of them is. */
static void sum_fields(Loans *c, void *state, int idx) {
    uint64_t *row = row_loans_mut(c, state, idx);
    memset(row, 0, sizeof(uint64_t) * (size_t)c->col_words);
    bool some = false, all = false;
    uint64_t qualified = ~UINT64_C(0);
    for (int r = c->frow_first[idx]; r < c->rows && c->frows[r - c->frow_base].owner == idx; r++) {
        or_into(c, row, row_loans(c, state, r));
        if (test(dang_some(c, state), r) || test(dang_all(c, state), r))
            for (int lit = 0; lit < 2 * c->cond_count; lit++)
                if (!test(cond_rows(c, state, lit), r)) qualified &= ~(UINT64_C(1) << lit);
        if (test(dang_some(c, state), r)) {
            if (!some) c->dangle[idx] = c->dangle[r];
            some = true;
        }
        if (test(dang_all(c, state), r)) {
            if (!some && !all) c->dangle[idx] = c->dangle[r];
            all = true;
        }
    }
    if (some) set(dang_some(c, state), idx); else clear(dang_some(c, state), idx);
    if (all) set(dang_all(c, state), idx); else clear(dang_all(c, state), idx);
    for (int lit = 0; lit < 2 * c->cond_count; lit++) {
        if ((some || all) && ((qualified >> lit) & 1)) set(cond_rows(c, state, lit), idx);
        else clear(cond_rows(c, state, lit), idx);
    }
}

/* `idx` was just given the value of `from`. When that is a construction
 * that puts each argument in its field, every field holds what its own
 * argument does and no more. */
static void refine_fields(Loans *c, void *state, int idx, const Iron_Node *from) {
    if (!from || idx < 0 || idx >= c->n || !c->frow_first || c->frow_first[idx] < 0) return;
    if (c->kind[idx] == KIND_ARENA_VALUE || c->kind[idx] == KIND_MARK) return;
    if (from->kind == IRON_NODE_METHOD_CALL && copies_object((const Iron_MethodCallExpr *)from) &&
        ((const Iron_MethodCallExpr *)from)->object->kind == IRON_NODE_IDENT)
        from = ((const Iron_MethodCallExpr *)from)->object;
    if (from->kind == IRON_NODE_IDENT) {
        int other = binding_of(c, from);
        for (int r = c->frow_first[idx]; r < c->rows && c->frows[r - c->frow_base].owner == idx; r++) {
            int src = frow_of(c, other, c->frows[r - c->frow_base].field);
            if (src < 0) continue;
            or_into(c, row_loans_mut(c, state, r), row_loans(c, state, src));
            int to = rest_of_field(c, r), of = rest_of_field(c, src);
            if (to < 0 || of < 0) continue;
            or_into(c, row_loans_mut(c, state, to), row_loans(c, state, of));
            if (!row_stale(c, state, of)) continue;
            cond_mark(c, state, to, -1, true);
            set(dang_some(c, state), to);
            c->dangle[to] = c->dangle[of];
        }
        return;
    }
    Iron_Node **args;
    int argc;
    if (from->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)from)->args;
        argc = ((const Iron_ConstructExpr *)from)->arg_count;
    } else if (from->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)from)->args;
        argc = ((const Iron_CallExpr *)from)->arg_count;
    } else {
        return;
    }
    if (!is_positional_construction(c, from)) return;
    const Iron_Type *t = c->type[idx];
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    const Iron_Type *ft = strip(expr_type(from));
    if (!od || (ft && (ft->kind != IRON_TYPE_OBJECT || ft->object.decl != od))) return;
    int fields = 0;
    for (int i = 0; i < od->field_count; i++)
        if (od->fields[i] && od->fields[i]->kind == IRON_NODE_FIELD) fields++;
    if (fields != argc) return;
    const uint64_t *row = row_loans(c, state, idx);
    int at = 0;
    for (int i = 0; i < od->field_count; i++) {
        if (!od->fields[i] || od->fields[i]->kind != IRON_NODE_FIELD) continue;
        const Iron_Node *arg = args[at++];
        int r = frow_of(c, idx, ((const Iron_Field *)od->fields[i])->name);
        if (r < 0 || !arg) continue;
        uint64_t *mine = scratch(c);
        if (!mine) return;
        Via keep = c->last_via;
        loans_of(c, state, arg, mine, 0);
        c->last_via = keep;
        uint64_t *fr = row_loans_mut(c, state, r);
        for (int w = 0; w < c->col_words; w++) fr[w] = mine[w] & row[w];
    }
}

/* A repeated save or allocation at the same site starts a new generation. */
static void forget_column(Loans *c, void *state, int col) {
    if (col < 0) return;
    for (int row = 0; row < c->rows; row++) row_loans_drop(c, state, row, col);
    for (int k = 0; k < (int)hmlen(c->item_sets); k++) {
        uint64_t *items = item_loans(c, state, c->item_sets[k].key);
        if (items) clear(items, col);
    }
}

static const Iron_Node *lent_arg(Loans *c, const Iron_Node *y);
static void inherit_lent(Loans *c, void *state, int idx, const Iron_Node *value);

/* A single row for multiple fields or container elements cannot tell
 * which pointer a later projection reads. Exact field rows and the
 * separate common-element facts retain their own origins. */
static void forget_aggregate_rc(Loans *c, void *state) {
    for (int k = 0; k < (int)arrlen(c->rc_aggregates); k++) {
        uint64_t *row = row_loans_mut(c, state, c->rc_aggregates[k]);
        int word = c->rc_first / 64;
        row[word] &= (UINT64_C(1) << (c->rc_first % 64)) - 1;
        memset(row + word + 1, 0, (size_t)(c->col_words - word - 1) * sizeof(*row));
    }
}

static void probe_event(Loans *c, Iron_Flow *f, const void *state, const Iron_Node *n);
static void probe_set(Loans *c, Iron_Flow *f, int row, Iron_Span at);

static void place_declare(Loans *c, void *state, const Iron_Node *decl);

static void lambda_param_loans(Loans *c, void *state, const Iron_Node *call, const Iron_Node *lambda,
                               const Iron_Node *param, uint64_t *loans) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    bool direct = is_fn_value_call(call) && lambda_behind(c, ((const Iron_CallExpr *)call)->callee) == lambda;
    if (!direct && call->kind == IRON_NODE_METHOD_CALL)
        loans_of(c, state, ((const Iron_MethodCallExpr *)call)->object, loans, 0);
    for (int i = 0; call_arg(call, i); i++)
        if (direct ? i < le->param_count && le->params[i] == param
                   : lambda_behind(c, call_arg(call, i)) != lambda)
            loans_of(c, state, call_arg(call, i), loans, 0);
}
static void fresh_cell(Loans *c, void *state, int idx);
static const Iron_Node *running_argument(const Loans *c, const Iron_Node *param);

static void ls_declare(Iron_Flow *f, void *state, Iron_FlowBinding b, const Iron_Node *init) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    int idx = iron_flow_binding_index(c->table, b);
    if (idx < 0) return;
    probe_event(c, f, state, b.decl);
    probe_set(c, f, idx, b.decl->span);
    cond_declare(c, state, b);
    iron_rc_bind(c->rc_locals, rc_sets(c, state), b.decl, init);
    uint64_t *loans = scratch(c);
    if (!loans) return;
    fresh_cell(c, state, idx);
    if (c->infer && c->param_slot[idx] >= 0) {
        /* A parameter of the function being summarized: it holds what the
         * caller gave it. */
        if (c->pointee[idx] >= 0) {
            if (c->acol[idx] >= 0) set(loans, c->acol[idx]);
        } else if (c->ccol[idx] >= 0) {
            set(loans, c->ccol[idx]);
        }
        rebind(c, state, idx, loans);
        return;
    }
    if (c->infer && b.decl->kind == IRON_NODE_PARAM) {
        /* A parameter of a lambda read where a call runs it: what the call
         * gives it, or what the callee may give it of its own arguments. */
        const Iron_Node *lambda = hmget(c->param_lambda, b.decl);
        bool bound = lambda && arrlen(c->bound_running) > 0 && arrlast(c->bound_running) == lambda;
        const Iron_Node *call = bound ? c->run_call : lambda ? hmget(c->lambda_call, lambda) : NULL;
        if (call && (!c->type[idx] || can_carry(c->type[idx], 0))) lambda_param_loans(c, state, call, lambda, b.decl, loans);
        rebind(c, state, idx, loans);
        return;
    }
    c->last_via.callee = NULL;
    const Iron_Node *from = init;
    if (!from && b.decl->kind == IRON_NODE_FOR) from = ((const Iron_ForStmt *)b.decl)->iterable;
    if (!from && b.decl->kind == IRON_NODE_PATTERN) {
        ptrdiff_t slot = hmgeti(c->subject_of, b.decl);
        if (slot >= 0) from = c->subject_of[slot].value;
    }
    if (!from) from = running_argument(c, b.decl);
    if (from && (c->kind[idx] == KIND_ARENA_VALUE || c->kind[idx] == KIND_MARK ||
                 !c->type[idx] || can_carry(c->type[idx], 0)))
        loans_of(c, state, from, loans, 0);
    if (c->kind[idx] == KIND_MARK) forget_column(c, state, c->col_of[idx]);
    uint64_t *items = item_loans(c, state, b.decl);
    if (items && from && from->kind == IRON_NODE_ARRAY_LIT) {
        const Iron_ArrayLit *list = (const Iron_ArrayLit *)from;
        memset(items, 0, sizeof(uint64_t) * c->col_words);
        for (int k = 0; k < list->element_count; k++) {
            uint64_t *element = scratch(c);
            if (!element) return;
            loans_of(c, state, list->elements[k], element, 0);
            for (int w = 0; w < c->col_words; w++)
                items[w] = k == 0 ? element[w] : items[w] & element[w];
        }
    }
    bool expired = c->track_call_pointers && test(c->stable_ptrs, idx) &&
                   expired_pointer(c, state, init) >= 0;
    /* The global of an initializer outlives every call written in it, as
     * one that is assigned in a function does (store_outside). */
    if (b.decl == c->root && init)
        report_long(c, f, loans, LONG_GLOBAL, b.name, init, init->span,
                    NULL);
    rebind(c, state, idx, loans);
    if (expired) set(expired_rows(c, state), idx);
    if (init) inherit_lent(c, state, idx, init);
    task_conditions(c, state, idx, init);
    c->via[idx] = c->last_via;
    refine_fields(c, state, idx, from);
    forget_aggregate_rc(c, state);
    if (from) settle_elements(c, state, from->span);
    place_declare(c, state, b.decl);
    agree_fields(c, state);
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

/* The rows a store into `place` lands in: its root when every step stays
 * in the root's own storage, else what the pointers on the way point to. */
static int store_rows(Loans *c, void *state, const Iron_Node *place, int *rows, int max) {
    int idx = plain_root(c, place);
    if (idx >= 0) {
        rows[0] = idx;
        return 1;
    }
    bool through, aggregates;
    idx = place_root(c, place, &through, &aggregates);
    if (idx < 0 || !through || !aggregates) return 0;
    int count = 0;
    const uint64_t *held = row_loans(c, state, idx);
    for (int col = 0; col < c->cols && count < max; col++)
        if (test(held, col) && follows(c, col)) rows[count++] = c->col_owner[col];
    return count;
}

/* A reset of the arena ends its arena column. Restoring a known save
 * point ends only the allocations tagged with that point's column. */
static void reset_by_call(Loans *c, void *state, const Iron_Node *arg, const Iron_Node *call,
                          const Callee *k, const Iron_BorrowParamSummary *p) {
    if (arg && arg->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)arg)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        arg = ((const Iron_UnaryExpr *)arg)->operand;
    if (!arg || arg->kind != IRON_NODE_IDENT) return;
    int idx = binding_of(c, arg);
    if (idx < 0 || idx >= c->n || c->col_of[idx] < 0) return;
    if (c->kind[idx] == KIND_MARK) {
        end_origin(c, state, c->col_of[idx], call->span, IRON_LOAN_END_RESTORE);
        return;
    }
    if (!is_arena_type(expr_type(arg))) return;
    c->ending_by = (Via){ k->decl, p->cause[IRON_BORROW_FACT_RESETS], IRON_BORROW_FACT_RESETS,
                          p->name, NULL };
    end_origin(c, state, c->col_of[idx], call->span, IRON_LOAN_END_RESET);
    c->ending_by.callee = NULL;
}

/* ── Closures a call runs ────────────────────────────────────────────────── */

/* The lambda a `val` was declared with, when `x` names such a `val`: the
 * binding cannot hold anything else. */
static const Iron_Node *held_lambda(const Loans *c, const Iron_Node *x) {
    int idx = binding_of(c, x);
    if (idx < 0 || idx >= c->n) return NULL;
    const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
    const Iron_Node *init = NULL;
    if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0)
        init = ((const Iron_ValDecl *)d)->init;
    else if (d->kind == IRON_NODE_VAR_DECL && c->assigned && !test(c->assigned, idx) &&
             !test(c->fn_used, idx))
        init = ((const Iron_VarDecl *)d)->init;   /* a `var` that is only ever called */
    return init && init->kind == IRON_NODE_LAMBDA ? init : NULL;
}

static const Iron_LocalPlaces *func_places(Loans *c);

/* `fs[k]` called, where element `k` of a local list (borrow_places.h) is
 * the one value stored there and is written as a lambda: that lambda.
 * The list has places only when nothing else can change its elements. */
static const Iron_Node *list_element_lambda(Loans *c, const Iron_Node *x) {
    if (!x || x->kind != IRON_NODE_INDEX) return NULL;
    const Iron_LocalPlaces *places = func_places(c);
    Iron_PlaceEvent ev = iron_place_event(places, x);
    if (ev.use != IRON_PLACE_CALL || ev.slot < 0) return NULL;
    const Iron_Place *pl = iron_place_at(places, ev.slot);
    return pl->kind == IRON_PLACE_ELEMENT && pl->store && pl->store->kind == IRON_NODE_LAMBDA
               ? pl->store : NULL;
}

/* The lambda `fv` is, when nothing else can be there: written there, the
 * value of a `val` or of a `var` that is only called, a `val` that is a copy
 * of such a one, or an element of a local list. */
static const Iron_Node *lambda_behind(Loans *c, const Iron_Node *fv) {
    for (int hops = 0; fv && hops <= c->n; hops++) {
        if (fv->kind == IRON_NODE_LAMBDA) return fv;
        const Iron_Node *lambda = fv->kind == IRON_NODE_INDEX ? list_element_lambda(c, fv)
                                                              : held_lambda(c, fv);
        if (lambda) return lambda;
        const Iron_Node *d = fv->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(fv).decl : NULL;
        fv = d && d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0
                 ? ((const Iron_ValDecl *)d)->init : NULL;
    }
    return NULL;
}

typedef struct { Loans *c; const Iron_Node **todo; NodeSet *seen; } NamedCtx;

static bool named_lambdas_visit(Iron_Visitor *v, Iron_Node *n) {
    NamedCtx *x = (NamedCtx *)v->ctx;
    const Iron_Node *lambda = n->kind == IRON_NODE_IDENT ? lambda_behind(x->c, n) : NULL;
    if (lambda && hmgeti(x->seen, lambda) < 0) {
        hmput(x->seen, lambda, 1);
        arrput(x->todo, lambda);
    }
    return true;
}

/* What `lambda` captured, and the lambdas it names, as it is in `state`. */
static void captured_now(Loans *c, void *state, const Iron_Node *lambda, uint64_t *out) {
    NamedCtx x = { c, NULL, NULL };
    hmput(x.seen, lambda, 1);
    arrput(x.todo, lambda);
    Iron_Visitor v = { &x, named_lambdas_visit, NULL };
    while (arrlen(x.todo) > 0) {
        const Iron_Node *next = arrpop(x.todo);
        loans_of(c, state, next, out, 0);
        if (((const Iron_LambdaExpr *)next)->body) iron_ast_walk(((const Iron_LambdaExpr *)next)->body, &v);
    }
    arrfree(x.todo);
    hmfree(x.seen);
}

/* The lambda runs now and was not followed in place: what it resets or
 * restores of this function is gone. */
static void apply_lambda_ends(Loans *c, void *state, const Iron_Node *lambda) {
    for (int i = 0; i < (int)arrlen(c->lambda_ends); i++) {
        if (c->lambda_ends[i].lambda != lambda) continue;
        const Iron_Node *n = c->lambda_ends[i].node;
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        int arena = arena_call(c, n, "reset");
        if (arena >= 0) {
            if (arena < c->n && c->col_of[arena] >= 0)
                end_origin(c, state, c->col_of[arena], n->span, IRON_LOAN_END_RESET);
        } else if (arena_call(c, n, "restore") >= 0) {
            int mark = mc->arg_count == 1 ? binding_of(c, mc->args[0]) : -1;
            if (mark >= 0 && mark < c->n && c->kind[mark] == KIND_MARK && c->col_of[mark] >= 0)
                end_origin(c, state, c->col_of[mark], n->span, IRON_LOAN_END_RESTORE);
        }
    }
}

static bool span_within(Iron_Span a, Iron_Span b) {
    if (a.line == 0) return false;
    if (a.line < b.line || (a.line == b.line && a.col < b.col)) return false;
    if (a.line > b.end_line || (a.line == b.end_line && a.col > b.end_col)) return false;
    return true;
}

typedef struct {
    const Loans     *c;
    Iron_FlowBinding binding;   /* assigned to: lambda_assigns */
    const Iron_Node *param;     /* stored in a global: param_to_global */
    const Iron_Node *found;
    const char      *name;
    int              nested;
} LambdaScan;

static bool lambda_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    LambdaScan *x = (LambdaScan *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->nested++;
    if (x->found || x->nested > 0) return true;
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
        if (!a->target || a->op != IRON_TOK_ASSIGN) return true;
        if (x->binding.decl) {
            if (a->target->kind == IRON_NODE_IDENT &&
                iron_flow_binding_eq(iron_flow_ident_binding(a->target), x->binding))
                x->found = n;
        } else if (a->value && a->value->kind == IRON_NODE_IDENT) {
            const Iron_Symbol *sym = ((const Iron_Ident *)a->value)->resolved_sym;
            const Iron_Node *root = root_of(a->target);
            if (sym && sym->decl_node == x->param && is_global_var(x->c, root)) {
                x->found = n;
                x->name = ((const Iron_Ident *)root)->name;
            }
        }
    } else if (n->kind == IRON_NODE_METHOD_CALL && !x->binding.decl) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        const Iron_Type *rt = mc->object ? strip(expr_type(mc->object)) : NULL;
        if (!rt || rt->kind != IRON_TYPE_ARRAY || !mc->method || mc->arg_count < 1 ||
            !iron_list_method_stores(mc->method))
            return true;
        const Iron_Node *arg = mc->args[mc->arg_count - 1];
        const Iron_Node *root = root_of(mc->object);
        const Iron_Symbol *sym = arg && arg->kind == IRON_NODE_IDENT
                                     ? ((const Iron_Ident *)arg)->resolved_sym : NULL;
        if (sym && sym->decl_node == x->param && is_global_var(x->c, root)) {
            x->found = n;
            x->name = ((const Iron_Ident *)root)->name;
        }
    }
    return true;
}

static void lambda_scan_leave(Iron_Visitor *v, Iron_Node *n) {
    LambdaScan *x = (LambdaScan *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) x->nested--;
}

/* Where the body of `lambda` assigns `binding` as a whole, or NULL. */
static const Iron_Node *lambda_assigns(const Loans *c, const Iron_Node *lambda,
                                       Iron_FlowBinding binding) {
    LambdaScan x = { c, binding, NULL, NULL, NULL, 0 };
    Iron_Visitor v = { &x, lambda_scan_visit, lambda_scan_leave };
    Iron_Node *body = ((const Iron_LambdaExpr *)lambda)->body;
    if (body) iron_ast_walk(body, &v);
    return x.found;
}

/* The global the body of `lambda` stores its parameter `param` in, or NULL. */
static const char *param_to_global(const Loans *c, const Iron_Node *lambda,
                                   const Iron_Node *param, Iron_Span *where) {
    Iron_FlowBinding none = { NULL, NULL };
    LambdaScan x = { c, none, param, NULL, NULL, 0 };
    Iron_Visitor v = { &x, lambda_scan_visit, lambda_scan_leave };
    Iron_Node *body = ((const Iron_LambdaExpr *)lambda)->body;
    if (body && param) iron_ast_walk(body, &v);
    if (x.found) *where = x.found->span;
    return x.found ? x.name : NULL;
}

/* For a forwarded callback, only a direct store of its entry parameter
 * proves an escape. A conditional store may depend on another argument. */
static const char *direct_global_store(const Loans *c, const Iron_LambdaExpr *le,
                                       const Iron_Node *param) {
    const Iron_Block *body = (const Iron_Block *)le->body;
    if (!body || body->kind != IRON_NODE_BLOCK || body->stmt_count != 1) return NULL;
    LambdaScan scan = { .c = c, .param = param };
    Iron_Visitor v = { &scan, lambda_scan_visit, NULL };
    lambda_scan_visit(&v, body->stmts[0]);
    return scan.name;
}

/* Argument `x` of a call that runs `lambda` while it holds `x`: has the
 * lambda ended what `x` is, or lives in? */
static void cells_stale(Loans *c, Iron_Flow *f, void *state, const uint64_t *loans, Iron_Span at,
                        const char *note, const Iron_Node *by);

static void check_in_use(Loans *c, Iron_Flow *f, void *state, const Iron_Node *call, const Callee *k,
                         const Iron_Node *lambda, const Iron_Node *x, bool receiver,
                         const Iron_Param *param, int slot,
                         const Iron_BorrowParamSummary *fn_param) {
    /* A scalar value parameter already holds its copy. A later use in the
     * callee does not read the field from which the caller obtained it. */
    const Iron_Type *value_type = param ? strip(param->resolved_type) : NULL;
    if (!receiver && param && !param->is_var && value_type &&
        (iron_type_is_numeric(value_type) || value_type->kind == IRON_TYPE_BOOL ||
         value_type->kind == IRON_TYPE_SIMD)) return;
    const Iron_Node *place = x;
    if (place->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)place)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        place = ((const Iron_UnaryExpr *)place)->operand;
    bool through, aggregates;
    int row = place ? place_root(c, place, &through, &aggregates) : -1;
    if (row < 0 || row >= c->n) return;
    const char *callee = decl_name(c, k->decl);
    char msg[400], label[160];

    /* An interface value is pinned while one of its methods runs. */
    const Iron_Type *xt = strip(var_decl_type(c, row));
    if (receiver && x->kind == IRON_NODE_IDENT && xt && xt->kind == IRON_TYPE_INTERFACE) {
        const Iron_Node *assign = lambda_assigns(c, lambda, iron_flow_binding_at(c->table, row));
        if (!assign || !claim(c, row)) return;
        snprintf(msg, sizeof(msg),
                 "`%s` is assigned by a closure that `%s` runs, while that method is still "
                 "running on the value `%s` held", row_name(c, row), callee, row_name(c, row));
        snprintf(label, sizeof(label), "`%s` is assigned here", row_name(c, row));
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                      call->span, msg, NULL, assign->span, label,
                                      "assign it after the call, or let the method return the "
                                      "new value");
        return;
    }

    /* A closure that runs after this one reads what this one left stale. */
    if (c->cell_count && (receiver || (slot >= 0 && slot < IRON_BORROW_SUMMARY_MAX_SLOTS &&
                                       ((fn_param->then_uses >> slot) & 1u))))
        cells_stale(c, f, state, row_loans(c, state, row), call->span, "a closure this call can run", lambda);

    /* What the lambda ended: the arena or the save point `x` depends on. */
    if (!test(dang_some(c, state), row)) return;
    const Dangle *d = &c->dangle[row];
    if (d->why != IRON_LOAN_END_RESET && d->why != IRON_LOAN_END_RESTORE) return;
    if (!span_within(d->where, lambda->span)) return;
    Iron_LoanEnd why = d->why;
    Iron_Span where = d->where;
    const char *o = d->origin ? d->origin : "?";
    /* The value itself is the receiver or a `var` argument: it is pinned
     * for the call. A pointer to it is the callee's to use or not. */
    bool is_value = !through && c->kind[row] == KIND_ARENA_VALUE;
    bool pinned = is_value && (receiver || (param && param->is_var));
    bool used = slot >= 0 && slot < IRON_BORROW_SUMMARY_MAX_SLOTS &&
                ((fn_param->then_uses >> slot) & 1u);
    if (!pinned && !used) return;
    if (!claim(c, row)) return;
    char what[200];
    if (why == IRON_LOAN_END_RESET) {
        snprintf(what, sizeof(what), "resets the arena `%s`, which holds its storage", o);
        snprintf(label, sizeof(label), "`%s` is reset here", o);
    } else {
        snprintf(what, sizeof(what), "restores its arena to `%s`, a save point taken before it",
                 o);
        snprintf(label, sizeof(label), "restored to `%s` here", o);
    }
    if (pinned)
        snprintf(msg, sizeof(msg),
                 "`%s` is in use by the call to `%s` when a closure that `%s` runs %s",
                 row_name(c, row), callee, callee, what);
    else
        snprintf(msg, sizeof(msg),
                 "`%s` uses `%s` after it ran the closure it is given, which %s", callee,
                 row_name(c, row), what);
    emit(c, call->span, msg, NULL, where, label,
         "do it after the call, or have the closure leave what the call still uses alone");
}

/* A summary being inferred (#4122): the lambda a call runs, by the name of
 * the `val` it is bound to (or of another `val` that is a copy of it), does
 * here what its body does. It may store a pointer in a variable it
 * captured, which the function then returns. */
static void run_bound_lambda(Iron_Flow *f, void *state, const Iron_Node *call,
                             const Iron_Node *fv, bool may_repeat) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    const Iron_Node *lambda = fv->kind == IRON_NODE_LAMBDA ? NULL : lambda_behind(c, fv);
    if (!lambda || !((const Iron_LambdaExpr *)lambda)->body) return;
    for (int i = 0; i < (int)arrlen(c->bound_running); i++)
        if (c->bound_running[i] == lambda) return;
    if (arrlen(c->bound_running) >= 256 || c->bound_steps >= 2048) {
        /* Too much to follow: any parameter may have been stored. */
        for (int i = 0; c->own && i < c->own->param_count; i++) {
            fact(c, i, IRON_BORROW_FACT_TO_RESULT, -1, false, lambda->span);
            fact(c, i, IRON_BORROW_FACT_ESCAPES, -1, false, lambda->span);
        }
        return;
    }
    /* The state it was last entered with, and the one it left. A lambda
     * that calls another twice enters it the second time as the first time
     * left it, so a chain of n such lambdas is not walked 2^n times. */
    BoundRun run = { NULL, NULL, false, false };
    ptrdiff_t at = hmgeti(c->bound_runs, lambda);
    if (at >= 0) run = c->bound_runs[at].value;
    bool final = iron_flow_final(f);
    if (run.in && run.final == final && run.may_repeat == may_repeat &&
        memcmp(run.in, state, c->state_bytes) == 0) {
        memcpy(state, run.out, c->state_bytes);
        return;
    }
    if (!run.in) {
        run.in = iron_arena_alloc(c->arena, c->state_bytes, _Alignof(uint64_t));
        run.out = iron_arena_alloc(c->arena, c->state_bytes, _Alignof(uint64_t));
    }
    void *entered = iron_arena_alloc(c->arena, c->state_bytes, _Alignof(uint64_t));
    if (entered) memcpy(entered, state, c->state_bytes);
    c->bound_steps++;
    arrput(c->bound_running, lambda);
    const Iron_Node *outer_call = c->run_call;
    c->run_call = call;
    if (may_repeat) iron_flow_invoke_lambda(f, state, (Iron_Node *)lambda);
    else iron_flow_call_lambda_once(f, state, (Iron_Node *)lambda);
    (void)arrpop(c->bound_running);
    c->run_call = outer_call;
    if (!run.in || !run.out || !entered) return;
    memcpy(run.in, entered, c->state_bytes);
    memcpy(run.out, state, c->state_bytes);
    run.final = final;
    run.may_repeat = may_repeat;
    hmput(c->bound_runs, lambda, run);
}
static bool run_lambda(Loans *c, Iron_Flow *f, void *state, const Iron_Node *lambda,
                       Iron_Node **args, int argc, Iron_Span at, bool given);

/* The closures a call runs before it returns: a lambda written as an
 * argument was followed in place, one passed by the name of its `val` (or
 * called by it) is applied here. Then what the callee still holds of its
 * other arguments is checked against what the closure ended. */
static void closure_args(Iron_Flow *f, void *state, Iron_Node *e, const Callee *k,
                         const Iron_Node *recv, Iron_Node **args, int argc) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    if (c->infer) {
        if (!k->decl) {
            if (is_fn_value_call(e)) run_bound_lambda(f, state, e, ((Iron_CallExpr *)e)->callee, false);
            return;
        }
        for (int i = 0; i < argc; i++) {
            const Iron_Param *fp;
            int slot = args[i] && args[i]->kind == IRON_NODE_IDENT ? arg_slot(k, i, &fp) : -1;
            if (slot >= 0 && iron_borrow_summary_param(k->s, slot)->calls)
                run_bound_lambda(f, state, e, args[i], true);
        }
        return;
    }
    const Iron_Node *kept = hmget(c->kept_calls, (const Iron_Node *)e);
    if (kept || !k->decl) {
        const Iron_Node *fv = e->kind == IRON_NODE_CALL ? ((Iron_CallExpr *)e)->callee : NULL;
        const Iron_Node *lambda = kept ? kept : !fv || !is_fn_value_call(e) ? NULL
                                : fv->kind == IRON_NODE_INDEX ? list_element_lambda(c, fv)
                                                              : held_lambda(c, fv);
        if (!lambda) return;
        if (c->ran == e) {
            /* Read already (run_closures). */
        } else if (!c->inside_known_lambda && (kept || hmgeti(c->copy_frame, lambda) >= 0)) {
            c->inside_known_lambda = true;
            iron_flow_call_lambda_once(f, state, (Iron_Node *)lambda);
            c->inside_known_lambda = false;
        } else apply_lambda_ends(c, state, lambda);
        /* B4: what the lambda does with its own parameters. */
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
        for (int i = 0; i < argc && i < le->param_count && iron_flow_final(f); i++) {
            Iron_Span where;
            const char *global = kept ? direct_global_store(c, le, le->params[i])
                                      : param_to_global(c, lambda, le->params[i], &where);
            uint64_t *given = global ? scratch(c) : NULL;
            if (!given) continue;
            if (kept && ((Iron_Param *)le->params[i])->resolved_type &&
                ((Iron_Param *)le->params[i])->resolved_type->kind == IRON_TYPE_PTR &&
                expr_type(args[i]) && expr_type(args[i])->kind != IRON_TYPE_PTR)
                place_loans(c, state, args[i], given);
            else loans_of(c, state, args[i], given, 0);
            const uint64_t *left = cells_leave(c, f, state, given, args[i]->span, "the closure given here");
            report_long(c, f, left, LONG_GLOBAL, global, args[i], args[i]->span, NULL);
        }
        return;
    }
    for (int i = 0; i < argc; i++) {
        if (!args[i]) continue;
        const Iron_Node *lambda = args[i]->kind == IRON_NODE_LAMBDA ? args[i]
                                                                    : held_lambda(c, args[i]);
        const Iron_Param *fp;
        int fslot = lambda ? arg_slot(k, i, &fp) : -1;
        if (fslot < 0) continue;
        const Iron_BorrowParamSummary *p = iron_borrow_summary_param(k->s, fslot);
        if (!p->calls) continue;
        if (p->short_args && iron_flow_final(f)) {
            const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
            for (int j = 0; j < le->param_count && j < IRON_BORROW_SUMMARY_MAX_SLOTS; j++) {
                if (!((p->short_args >> j) & 1u)) continue;
                const char *global = direct_global_store(c, le, le->params[j]);
                if (!global) continue;
                char msg[320];
                snprintf(msg, sizeof(msg), "a callback stores a pointer lent by `%s` in the global `%s`, "
                         "which outlives the call", decl_name(c, k->decl), global);
                iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_LONG_LIVED,
                    e->span, msg, NULL, lambda->span, "the callback keeps this parameter",
                    "copy the pointed-to value before storing it");
            }
        }
        if (lambda == args[i]) iron_flow_invoke_lambda(f, state, args[i]);
        else if (!run_lambda(c, f, state, lambda, NULL, 0, e->span, true))
            apply_lambda_ends(c, state, lambda);
        if (!iron_flow_final(f)) continue;
        for (int a = IRON_LOAN_RECEIVER; a < argc; a++) {
            const Iron_Node *x = a < 0 ? recv : args[a];
            if (!x || a == i) continue;
            const Iron_Param *param;
            int slot = arg_slot(k, a, &param);
            check_in_use(c, f, state, e, k, lambda, x, a < 0, param, slot, p);
        }
    }
}

/* Applies the callee's summary to the arguments of a call: what it keeps
 * in another argument or in its receiver, what it lets escape, the arenas
 * it resets. (What the result carries is loans_of's.) */
static const Iron_Node *lent_from(Loans *c, void *state, const Iron_Node *y);

/* `y` names a local object as a whole, and `sets` is that local alone:
 * not a pointer or a handle to it, not a part of it. */
static bool whole_local(Loans *c, const Iron_Node *y, const ArgSets *sets) {
    if (!y || y->kind != IRON_NODE_IDENT || sets->row_count != 1) return false;
    int row = sets->rows[0];
    const Iron_Type *t = strip(expr_type(y));
    return row == binding_of(c, y) && row >= 0 && row < c->n &&
           c->kind[row] != KIND_ARENA_VALUE && t && t->kind == IRON_TYPE_OBJECT;
}

static void apply_call(Iron_Flow *f, void *state, Iron_Node *e) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    Iron_Node **args;
    int argc;
    const Iron_Node *recv = NULL;
    if (e->kind == IRON_NODE_CALL) {
        if (((Iron_CallExpr *)e)->desugared) return;
        args = ((Iron_CallExpr *)e)->args;
        argc = ((Iron_CallExpr *)e)->arg_count;
    } else {
        recv = ((Iron_MethodCallExpr *)e)->object;
        args = ((Iron_MethodCallExpr *)e)->args;
        argc = ((Iron_MethodCallExpr *)e)->arg_count;
    }
    Callee k = callee_of(c, e);
    closure_args(f, state, e, &k, recv, args, argc);
    if (!k.decl) {
        /* A function value may keep what it is given anywhere. One that is
         * a parameter is the caller's: it knows what it passed. */
        const Iron_Node *fv = e->kind == IRON_NODE_CALL ? ((Iron_CallExpr *)e)->callee : NULL;
        int fv_row = fv ? binding_of(c, fv) : -1;
        bool own_param = fv_row >= 0 && fv_row < c->n && c->kind[fv_row] == KIND_PARAM;
        if (c->infer && iron_flow_final(f) && is_fn_value_call(e) && !own_param) {
            for (int i = 0; i < argc; i++) {
                uint64_t *given = scratch(c);
                if (!given) return;
                loans_of(c, state, args[i], given, 0);
                flow_facts(c, f, cells_leave(c, f, state, given, e->span, NULL),
                           IRON_BORROW_FACT_ESCAPES, -1, e->span);
            }
        }
        return;
    }
    for (int a = IRON_LOAN_RECEIVER; a < argc; a++) {
        const Iron_Node *x = a < 0 ? recv : args[a];
        const Iron_Param *param;
        int slot = x ? arg_slot(&k, a, &param) : -1;
        if (slot < 0) continue;
        const Iron_BorrowParamSummary *p = iron_borrow_summary_param(k.s, slot);
        if (p->resets && !c->infer) reset_by_call(c, state, x, e, &k, p);
        if (p->stale) {
            /* The callee left a stale element pointer in what this
             * argument reaches: a local holds it from here on, and storage
             * of this function's own caller is that caller's to know. */
            ArgSets into;
            if (!arg_sets(c, state, x, a < 0 || param_by_ref(param), &into, 0)) return;
            for (int r = 0; r < into.row_count; r++) {
                int row = into.rows[r];
                if (c->infer && c->slot_of_row[row] >= 0)
                    fact(c, c->slot_of_row[row], IRON_BORROW_FACT_STALE, -1, false, e->span);
                if (row >= c->n || c->infer) continue;
                cond_mark(c, state, row, -1, true);
                set(dang_some(c, state), row);
                c->dangle[row].where = e->span;
                c->dangle[row].origin = decl_name(c, k.decl);
                c->dangle[row].why = IRON_LOAN_END_LEFT;
                c->dangle[row].by = (Via){ k.decl, p->cause[IRON_BORROW_FACT_STALE],
                                           IRON_BORROW_FACT_STALE, p->name, NULL };
                c->dangle[row].swapped = false;
            }
        }
        if (!p->to_param && !p->escapes) continue;
        /* A pointer sent to another thread is B7's report (E0379), and the
         * channel is not followed as a holder of it. */
        if (a == 0 && !c->infer &&
            iron_borrow_send_crosses_threads(c->fn, c->program, c->summaries, (const Iron_Node *)e))
            continue;
        ArgSets from;
        if (!arg_sets(c, state, x, a < 0 || param_by_ref(param), &from, 0)) return;
        if (pointer_as_value(x, a, param)) or_into(c, from.carried, from.own);
        if (p->escapes) {
            uint64_t *out = scratch(c);
            if (!out) return;
            or_into(c, out, from.carried);
            if (iron_borrow_summary_direct(k.s, slot, IRON_BORROW_FACT_ESCAPES))
                or_into(c, out, from.own);
            const uint64_t *left = cells_leave(c, f, state, out, x->span, "the closure given here");
            flow_facts(c, f, left, IRON_BORROW_FACT_ESCAPES, -1, e->span);
            Via via = { k.decl, p->cause[IRON_BORROW_FACT_ESCAPES], IRON_BORROW_FACT_ESCAPES,
                        p->name, NULL };
            report_long(c, f, left, LONG_GLOBAL, NULL, x, x->span, &via);
        }
        if (!p->to_param) continue;
        uint64_t *kept = scratch(c);
        if (!kept) return;
        or_into(c, kept, from.carried);
        if (iron_borrow_summary_direct(k.s, slot, IRON_BORROW_FACT_TO_PARAM))
            or_into(c, kept, from.own);
        const char *field = iron_borrow_direct_store_field(k.decl);
        if (!any(c, kept) && !p->replaces && !field) continue;
        for (int b = IRON_LOAN_RECEIVER; b < argc; b++) {
            const Iron_Node *y = b < 0 ? recv : args[b];
            const Iron_Param *to_param;
            int to = (y && b != a) ? arg_slot(&k, b, &to_param) : -1;
            if (to < 0 || !iron_borrow_summary_flows(k.s, slot, to)) continue;
            ArgSets dst;
            if (!arg_sets(c, state, y, b < 0 || param_by_ref(to_param), &dst, 0)) return;
            /* `func put(var q: *Cell, c: *Cell) { q = c }`: the place that
             * holds the pointer takes the other one. */
            const Iron_Type *yt = strip(expr_type(y));
            if (b >= 0 && to_param && to_param->is_var && yt && yt->kind == IRON_TYPE_PTR && dst.row_count == 0)
                dst.row_count = store_rows(c, state, y, dst.rows, 8);
            /* The callee replaces all `y` held (`replaces(a>b)`): a local
             * named whole no longer borrows what it did. A summary keeps
             * what was there: it only ever grows. */
            if (!c->infer && to < IRON_BORROW_SUMMARY_MAX_SLOTS && ((p->replaces >> to) & 1u) &&
                whole_local(c, y, &dst)) {
                uint64_t *none = scratch(c);
                if (!none) return;
                rebind(c, state, dst.rows[0], none);
            }
            bool replaced = !c->infer && to < IRON_BORROW_SUMMARY_MAX_SLOTS &&
                            ((p->replaces >> to) & 1u);
            if (!any(c, kept) && !field && !replaced) continue;
            const char *destination;
            if (dst.row_count == 0 || (to_param && to_param->is_var &&
                long_lived(c, y, true, &destination) == LONG_CALLER)) {
                Via via = { k.decl, p->cause[IRON_BORROW_FACT_TO_PARAM], IRON_BORROW_FACT_TO_PARAM,
                            p->name, iron_borrow_summary_param(k.s, to)->name };
                store_outside(c, f, state, kept, y, true, x, x->span, &via);
            }
            for (int r = 0; r < dst.row_count; r++) {
                int row = dst.rows[r];
                const Iron_Node *dest = y;
                if (dest->kind == IRON_NODE_UNARY &&
                    ((const Iron_UnaryExpr *)dest)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
                    dest = ((const Iron_UnaryExpr *)dest)->operand;
                bool direct = dest->kind == IRON_NODE_IDENT && binding_of(c, dest) == row;
                const Iron_Type *target = strip(expr_type(y));
                if (target && target->kind == IRON_TYPE_PTR) target = strip(target->ptr.pointee);
                const Iron_Type *owner = row < c->n ? strip(c->type[row]) : NULL;
                bool same_object = owner && target && owner->kind == IRON_TYPE_OBJECT &&
                    target->kind == IRON_TYPE_OBJECT && owner->object.decl == target->object.decl;
                int fr = direct || same_object ? frow_of(c, row, field) : -1;
                if (fr >= 0) {
                    keep_rest(c, state, row);
                    if (direct) rebind(c, state, fr, kept);
                    else or_into(c, row_loans_mut(c, state, fr), kept);
                    sum_fields(c, state, row);
                } else if (field && direct && row < c->n && c->kind[row] == KIND_STACK &&
                           c->type[row] && c->type[row]->kind == IRON_TYPE_OBJECT &&
                           !ambiguous_fields(c->type[row])) {
                    rebind(c, state, row, kept);
                } else {
                    or_into(c, row_loans_mut(c, state, row), kept);
                    int part = binding_of(c, root_of(dest)) == row ? frow_of(c, row, first_field(dest)) : -1;
                    if (part >= 0) or_into(c, row_loans_mut(c, state, part), kept);
                }
                if (c->track_call_pointers && field && direct && same_object &&
                    c->kind[row] == KIND_STACK && !test(c->pinned, row) &&
                    (fr >= 0 || !ambiguous_fields(owner))) {
                    int src = narrowed_address(c, x);
                    if (src >= 0 && (test(c->assigned, src) || test(c->pinned, src)))
                        set(expired_rows(c, state), fr >= 0 ? fr : row);
                }
                c->store_field = dest->kind == IRON_NODE_IDENT ? field : first_field(dest);
                note_store(c, f, state, row, kept, e->span);
                c->store_field = NULL;
                c->via[row] = (Via){ k.decl, p->cause[IRON_BORROW_FACT_TO_PARAM],
                                     IRON_BORROW_FACT_TO_PARAM, p->name,
                                     iron_borrow_summary_param(k.s, to)->name };
                if (fr >= 0) c->via[fr] = c->via[row];
                probe_set(c, f, fr >= 0 ? fr : row, e->span);
            }
            /* A guard stands for its lock: the lock holds the value too. */
            const Iron_Node *lock = lent_from(c, state, y);
            for (int hop = 0; lock && hop < 4; hop++) {
                ArgSets held;
                if (!arg_sets(c, state, lock, true, &held, 0)) return;
                Via via = { k.decl, p->cause[IRON_BORROW_FACT_TO_PARAM], IRON_BORROW_FACT_TO_PARAM,
                            p->name, iron_borrow_summary_param(k.s, to)->name };
                if (held.row_count == 0 && is_global_var(c, root_of(lock)))
                    store_outside(c, f, state, kept, lock, true, x, x->span, &via);
                /* The lock holds one value, and the guard replaced it. */
                if (replaced && whole_local(c, lock, &held)) {
                    uint64_t *none = scratch(c);
                    if (!none) return;
                    rebind(c, state, held.rows[0], none);
                }
                for (int r = 0; r < held.row_count; r++) {
                    int row = held.rows[r];
                    or_into(c, row_loans_mut(c, state, row), kept);
                    note_store(c, f, state, row, kept, e->span);
                    c->via[row] = via;
                }
                lock = lent_from(c, state, lock);
            }
        }
    }
}

/* The argument a call stands for: the call's summary says `result>a` (a
 * lock guard). NULL when it stands for nothing else. */
static const Iron_Node *lent_arg(Loans *c, const Iron_Node *y) {
    if (!y || (y->kind != IRON_NODE_CALL && y->kind != IRON_NODE_METHOD_CALL)) return NULL;
    Callee k = callee_of(c, y);
    if (!k.decl || !k.s) return NULL;
    int argc = y->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)y)->arg_count
                                         : ((const Iron_MethodCallExpr *)y)->arg_count;
    for (int a = IRON_LOAN_RECEIVER; a < argc; a++) {
        const Iron_Node *x = a < 0 ? (y->kind == IRON_NODE_METHOD_CALL
                                          ? ((const Iron_MethodCallExpr *)y)->object : NULL)
                                   : call_arg(y, a);
        const Iron_Param *param;
        int slot = x ? arg_slot(&k, a, &param) : -1;
        if (slot >= 0 && iron_borrow_summary_param(k.s, slot)->lent) return x;
    }
    return NULL;
}

/* The argument a value stands for: `y` is the result of a call whose
 * summary says `result>a` (a lock guard), a `val` initialized with one,
 * or a `var` holding a guard of one known lock at this point. What is stored
 * in `y` is stored in that argument too. NULL when `y` stands for nothing
 * else. */
static const Iron_Node *lent_from(Loans *c, void *state, const Iron_Node *y) {
    if (!y) return NULL;
    if (y->kind == IRON_NODE_IDENT) {
        int idx = binding_of(c, y);
        if (idx < 0 || idx >= c->n) return NULL;
        const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
        if (d->kind == IRON_NODE_VAR_DECL) {
            ptrdiff_t at = hmgeti(c->guards, d);
            return at >= 0 && c->guards[at].value >= 0 && !test(c->pinned, idx)
                       ? guard_values(c, state)[c->guards[at].value] : NULL;
        }
        if (d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count > 0)
            return NULL;
        y = ((const Iron_ValDecl *)d)->init;
    }
    return lent_arg(c, y);
}

/* `val g = m.lock()`, `g = m.lock()`: the guard stands for the lock, so it
 * carries what the lock holds, including a borrow of it that has ended. The
 * lock itself is not read there (classify_ident): only a later use of the
 * guard reads what the lock holds. */
static void inherit_lent(Loans *c, void *state, int idx, const Iron_Node *value) {
    if (idx < 0 || idx >= c->n) return;
    const Iron_Node *lock = lent_arg(c, value);
    if (c->guards) {
        ptrdiff_t at = hmgeti(c->guards, iron_flow_binding_at(c->table, idx).decl);
        if (at >= 0 && c->guards[at].value >= 0)
            guard_values(c, state)[c->guards[at].value] =
                lock && lock->kind == IRON_NODE_IDENT ? lock : NULL;
    }
    if (c->infer) return;
    int from = lock && lock->kind == IRON_NODE_IDENT ? binding_of(c, lock) : -1;
    if (from < 0 || from == idx || !test(dang_some(c, state), from)) return;
    set(dang_some(c, state), idx);
    if (test(dang_all(c, state), from)) set(dang_all(c, state), idx);
    cond_copy(c, state, idx, from);
    c->dangle[idx] = c->dangle[from];
}

/* A local that is an arena of its own: declared with `Arena(...)`, so no
 * other binding names the same arena. */
static bool own_arena(const Loans *c, int idx) {
    if (idx < 0 || idx >= c->n || c->kind[idx] != KIND_STACK) return false;
    const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
    const Iron_Node *init = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
                          : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
    if (!init || (init->kind != IRON_NODE_CALL && init->kind != IRON_NODE_CONSTRUCT)) return false;
    const Iron_Type *t = strip(expr_type(init));
    return t && t->kind == IRON_TYPE_OBJECT && is_arena_type(t);
}

/* `b.restore(m)` where `m` is a save point of another arena: a save point
 * belongs to the arena that took it. Reported only when both arenas are
 * locals of their own and `m` can hold no save point of `b`. */
static void foreign_restore(Loans *c, Iron_Flow *f, void *state, int arena, int mark,
                            const Iron_Node *at) {
    if (c->infer || !iron_flow_final(f) || !own_arena(c, arena)) return;
    if (test(dang_some(c, state), mark)) return;
    const uint64_t *held = row_loans(c, state, mark);
    int from = -1;
    for (int col = 0; col < c->cols; col++) {
        if (!test(held, col)) continue;
        int owner = c->col_owner[col];
        if (owner == arena || !own_arena(c, owner) || col != c->col_of[owner]) return;
        from = owner;
    }
    if (from < 0 || !claim(c, mark)) return;
    char msg[320], label[160];
    snprintf(msg, sizeof(msg),
             "the arena `%s` is restored to `%s`, a save point of the arena `%s`",
             row_name(c, arena), row_name(c, mark), row_name(c, from));
    snprintf(label, sizeof(label), "`%s` is taken from `%s` here", row_name(c, mark),
             row_name(c, from));
    emit(c, at->span, msg, NULL, iron_flow_binding_at(c->table, mark).decl->span, label,
         "a save point belongs to the arena that took it: restore that arena, or take the save "
         "point from this one");
}

static void ls_expr_inner(Iron_Flow *f, void *state, Iron_Node *e);
static void end_payloads(Loans *c, void *state, Iron_Node *n);
static void end_dropped(Loans *c, void *state, const Iron_Node *scope, const Iron_Node *decl,
                        Iron_FlowExitKind kind);
static void stale_operands(Loans *c, Iron_Flow *f, void *state, Iron_Node *e);

/* How the result of the call `n` is consumed, read from the nodes around
 * it: a result that is given no name and is used where it is written
 * (an argument, a receiver, an operand, a returned value, what a pointer
 * in it points to) is listed in `used_results`. A result that is bound or
 * assigned is followed as the binding is, one that is a statement is not
 * used, and a part of it that can hold no pointer is a plain read, as for
 * a binding (classify_ident). */
static void classify_result(Loans *c, const Iron_Node *n) {
    const Iron_Node *cur = n;
    bool built = false;     /* `cur` is a value built around what can hold a pointer */
    for (int i = (int)arrlen(c->parents) - 1; i >= 0; i--) {
        const Iron_Node *p = c->parents[i];
        const Iron_Node *obj = p->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)p)->object
                             : p->kind == IRON_NODE_INDEX        ? ((const Iron_IndexExpr *)p)->object
                                                                 : NULL;
        if (obj == cur) {
            /* A step through a pointer reads the pointer. */
            if (!is_value_aggregate(expr_type(cur)) &&
                !(built && cur->kind == IRON_NODE_ARRAY_LIT))
                break;
            cur = p;
            built = false;
            continue;
        }
        /* A value built around it holds what it holds. */
        if (p->kind == IRON_NODE_CONSTRUCT || p->kind == IRON_NODE_ARRAY_LIT ||
            p->kind == IRON_NODE_ENUM_CONSTRUCT) {
            /* (The literal of a list has its type from where it is
             * written, which is not always on the node.) */
            built = built || can_carry(expr_type(cur), 0);
            cur = p;
            continue;
        }
        if (p->kind == IRON_NODE_BLOCK) return;
        /* What a loop goes through and what a `match` takes apart is used
         * through the variable of the loop and the bindings of the arms. */
        if (p->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)p)->iterable == cur) return;
        if (p->kind == IRON_NODE_MATCH && ((const Iron_MatchStmt *)p)->subject == cur) return;
        if (p->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)p)->init == cur) return;
        if (p->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)p)->init == cur) return;
        if (p->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)p)->value == cur &&
            ((const Iron_AssignStmt *)p)->op == IRON_TOK_ASSIGN)
            return;
        if (!built && !can_carry(expr_type(cur), 0)) return;
        break;
    }
    hmput(c->used_results, n, 1);
}

/* The result of a call that an element of a growable list was lent to,
 * used with no name: `f(g(xs[i]))` where `g` returns the pointer it was
 * given, `f(mk(xs[i]).p)` and `mk(xs[i]).show()` where `mk` returns a value
 * with the pointer in it, `return g(xs[i])`. The element was lent to that
 * call only (manual 6.4), so what is used is stale already. */
static void stale_result(Loans *c, Iron_Flow *f, void *state, Iron_Node *x) {
    if (c->elem_col < 0 || c->infer || !iron_flow_final(f)) return;
    if (hmgeti(c->used_results, (const Iron_Node *)x) < 0) return;
    if (x->kind == IRON_NODE_CALL && ((Iron_CallExpr *)x)->desugared) return;
    const Iron_Type *t = strip(expr_type(x));
    if (!t || (t->kind == IRON_TYPE_PTR && t->ptr.is_unchecked)) return;
    if (hmgeti(c->queued, x) >= 0) return;
    uint64_t *held = scratch(c);
    if (!held) return;
    loans_of(c, state, x, held, 0);
    if (!test(held, c->elem_col)) return;
    hmput(c->queued, x, 1);
    /* Reported where it was made: `f(Keep(g(xs[i])))` says it at `g`. */
    for (int k = 0; k < (int)arrlen(c->stale_results); k++)
        if (span_within(c->stale_results[k], x->span)) return;
    arrput(c->stale_results, x->span);
    const char *what = t->kind == IRON_TYPE_PTR ? "the pointer this call returns points to"
                                                : "the value this call returns holds a pointer to";
    char msg[320];
    if (c->elem_list)
        snprintf(msg, sizeof(msg), "%s an element of `%s`, which was lent to that call only",
                 what, c->elem_list);
    else
        snprintf(msg, sizeof(msg), "%s an element of a list, which was lent to that call only",
                 what);
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    emit(c, x->span, msg, "the element is borrowed for this call only", none, NULL,
         "a pointer to an element of a growable list is valid during the call it is passed "
         "to and stale afterwards: pass the element itself, or a copy of the value");
}

/* Attribute the end of the object to its last holder, which can differ
 * from the binding in which it was allocated. */
static void end_handle(Loans *c, void *state, int owner, int col, Iron_Span where, Iron_LoanEnd why) {
    const char *name = row_name(c, owner);
    if (c->rc_field[owner]) {
        char place[160];
        snprintf(place, sizeof(place), "%s.%s", name, c->rc_field[owner]);
        name = iron_arena_strdup(c->arena, place, strlen(place));
    }
    end_named_origin(c, state, col, where, why, name);
}

/* `f(&h.r.inner, &h)` where `f` may assign `h.r`, the only handle to the
 * object: the first argument is in use while the object is freed (B1), and
 * whatever points into the object is stale after the call. The receiver
 * of a method is one more argument: `h.renew()` assigns `self.r`. */
static void rc_released_by_call(Loans *c, Iron_Flow *f, void *state, Iron_Node *e) {
    if (c->infer || !c->rc_col) return;
    Iron_Node **args;
    int argc;
    const Iron_Node *recv = NULL;
    if (e->kind == IRON_NODE_CALL) {
        if (((Iron_CallExpr *)e)->desugared) return;
        args = ((Iron_CallExpr *)e)->args;
        argc = ((Iron_CallExpr *)e)->arg_count;
    } else {
        recv = ((Iron_MethodCallExpr *)e)->object;
        args = ((Iron_MethodCallExpr *)e)->args;
        argc = ((Iron_MethodCallExpr *)e)->arg_count;
    }
    for (int i = IRON_LOAN_RECEIVER; i < argc; i++) {
        const Iron_Node *x = i < 0 ? recv : args[i];
        if (!x) continue;
        const Iron_Node *id = iron_rc_release_arg(c->rc_locals, x);
        if (id) {
            int released = iron_rc_bind(c->rc_locals, rc_sets(c, state), iron_flow_ident_binding(id).decl, NULL);
            if (released >= 0)
                end_handle(c, state, binding_of(c, id), c->rc_first + released, e->span, IRON_LOAN_END_HANDLE);
            continue;
        }
        const Iron_Node *root = x;
        if (x->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)x)->op == IRON_OP_IMPLICIT_ADDRESS)
            root = ((const Iron_UnaryExpr *)x)->operand;
        if (!root || root->kind != IRON_NODE_IDENT) continue;
        int owner = binding_of(c, root);
        if (owner < 0 || owner >= c->n || c->rc_state[owner] != RC_SOLE_BORROWED ||
            c->rc_col[owner] < 0 || !c->rc_field[owner])
            continue;
        Iron_Span cause;
        memset(&cause, 0, sizeof(cause));
        bool kept = false;
        if (!iron_borrow_call_releases(e, ((const Iron_Ident *)root)->resolved_sym,
                                       c->rc_field[owner], &cause, &kept))
            continue;
        Callee k = callee_of(c, e);
        int col = c->rc_col[owner];
        /* A callee that keeps the handle in a `val` of its own frees the
         * object when it returns, not under its arguments. */
        for (int a = IRON_LOAN_RECEIVER; !kept && iron_flow_final(f) && a < argc; a++) {
            const Iron_Node *y = a < 0 ? recv : args[a];
            if (!y || y == x || hmgeti(c->queued, y) >= 0) continue;
            ArgSets from;
            if (!arg_sets(c, state, y, true, &from, 0)) return;
            if (!test(from.own, col)) continue;
            hmput(c->queued, y, 1);
            char msg[400], label[240];
            snprintf(msg, sizeof(msg),
                     "this argument points into the `shared` object that only `%s.%s` holds, and "
                     "the call may assign `%s.%s` while it uses the argument: the object is "
                     "freed under it", row_name(c, owner), c->rc_field[owner], row_name(c, owner),
                     c->rc_field[owner]);
            snprintf(label, sizeof(label), "`%s` assigns it here",
                     k.decl ? decl_name(c, k.decl) : "the callee");
            emit(c, y->span, msg, NULL, cause.line ? cause : x->span,
                 iron_arena_strdup(c->arena, label, strlen(label)),
                 "keep another handle to the object for the duration of the call "
                 "(`val keep = h.r`), or pass a copy of the value");
        }
        c->ending_by = (Via){ k.decl, cause, IRON_BORROW_FACT_COUNT, NULL, NULL };
        end_handle(c, state, owner, col, e->span, IRON_LOAN_END_HANDLE);
        c->ending_by.callee = NULL;
    }
}

/* ── Places of local aggregates (#1110) ──────────────────────────────────── */

/* An element of a confined local list (borrow_places.c) has a row of its
 * own when it holds one pointer: what it borrows from a `shared` object
 * is kept there, where the list's own row forgets it. An entry of a
 * confined map whose value has a `drop` has a row with everything its
 * value borrows: the entry's destructor runs at a `put` over it, at its
 * `remove`, at `clear` and when the map goes out of scope. A handle stored
 * in an element or a field is a holder of its object (borrow_rc.c). */

static bool type_has_drop(Loans *c, const Iron_Type *t, int depth);

/* The parts B1 keeps state for: an element that holds a pointer or a
 * handle, a field that holds a handle, an entry whose value has a `drop`
 * and can borrow (plan_place_rows). */
static bool place_wanted(Iron_PlaceKind kind, const Iron_Type *t, void *ctx) {
    Loans *c = ctx;
    t = strip(t);
    if (!t) return false;
    if (t->kind == IRON_TYPE_RC) return kind != IRON_PLACE_ENTRY;
    switch (kind) {
        case IRON_PLACE_ELEMENT:
            return t->kind == IRON_TYPE_PTR ||
                   (t->kind == IRON_TYPE_OBJECT && can_carry(t, 0) && !rc_aggregate(t, 0));
        case IRON_PLACE_FIELD:   return false;
        case IRON_PLACE_ENTRY:   return can_carry(t, 0) && type_has_drop(c, t, 0);
    }
    return false;
}

/* Does a value of this type hold a `shared` handle in place (not behind a
 * pointer)? */
static bool holds_rc_in_place(const Iron_Type *t, int depth) {
    t = strip(t);
    if (!t || depth > 6) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_RC:
            return true;
        case IRON_TYPE_ARRAY:
            return holds_rc_in_place(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_rc_in_place(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT:
            if (!t->object.decl || t->object.elem || t->object.elem2) return false;
            for (int i = 0; i < t->object.decl->field_count; i++) {
                const Iron_Field *fd = (const Iron_Field *)t->object.decl->fields[i];
                if (fd && fd->kind == IRON_NODE_FIELD && holds_rc_in_place(fd->resolved_type, depth + 1))
                    return true;
            }
            return false;
        default:
            return false;
    }
}

/* Could a place row of this function ever hold anything? Element rows and
 * holders keep the columns of `shared` objects, which only local handles
 * and objects holding one supply; entry rows need a map of `drop` values.
 * Without either, the places are not looked for. */
static bool places_matter(Loans *c) {
    for (int i = 0; i < c->n; i++) {
        const Iron_Node *d = iron_flow_binding_at(c->table, i).decl;
        const Iron_Type *t = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->declared_type
                           : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->declared_type
                           : d->kind == IRON_NODE_PARAM    ? ((const Iron_Param *)d)->resolved_type
                                                           : NULL;
        t = strip(t);
        if (!t) continue;
        if (holds_rc_in_place(t, 0)) return true;
        if (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
            strcmp(t->object.decl->name, "Map") == 0 && t->object.elem2 &&
            can_carry(t->object.elem2, 0) && type_has_drop(c, t->object.elem2, 0))
            return true;
    }
    return false;
}

static void plan_place_rows(Loans *c) {
    int count = iron_place_count(c->agg_places);
    if (!count) return;
    c->place_row = minus_ones(c->arena, count);
    if (!c->place_row) return;
    for (int i = 0; i < count; i++) {
        const Iron_Place *p = iron_place_at(c->agg_places, i);
        const Iron_Type *t = strip(p->type);
        bool row = p->kind == IRON_PLACE_ENTRY
                       ? can_carry(t, 0) && type_has_drop(c, t, 0)
                       : p->kind == IRON_PLACE_ELEMENT && t && t->kind != IRON_TYPE_RC &&
                             can_carry(t, 0) && !rc_aggregate(t, 0);
        if (!row) continue;
        int owner = iron_flow_binding_index(c->table, (Iron_FlowBinding){ p->owner, p->owner_name });
        if (owner < 0) continue;
        c->place_row[i] = c->frow_base + (int)arrlen(c->frows);
        struct FieldRow fr = { owner, "", p->type, p->name, -1 };
        arrput(c->frows, fr);
    }
}

/* The `shared` object a pointer stored in a place surely points into, as
 * its column, or -1. A pointer a helper may return besides, or one of
 * several in a value, is not sure: the row of a place holds a column only
 * for the pointer it holds on every path through the store. */
static int definite_rc(Loans *c, void *state, const Iron_Node *e, int depth) {
    if (!e || depth > 8 || !c->rc_locals) return -1;
    if (e->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
        /* `&h.c.d`: inside the object, through fields held in place. */
        const Iron_Node *x = ((const Iron_UnaryExpr *)e)->operand;
        while (x && x->kind == IRON_NODE_FIELD_ACCESS) {
            const Iron_Node *obj = ((const Iron_FieldAccess *)x)->object;
            const Iron_Type *t = obj ? strip(expr_type(obj)) : NULL;
            if (!t) return -1;
            if (t->kind == IRON_TYPE_RC) return rc_handle_col(c, state, obj);
            if (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_TUPLE) return -1;
            x = obj;
        }
        return -1;
    }
    Iron_Node **args;
    int argc;
    if (e->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)e;
        if (call->desugared) return -1;
        const Iron_BorrowSummary *sum =
            iron_borrow_summary_of(c->summaries, iron_borrow_callee_of(c->summaries, e));
        if (sum && sum->returns_pointer_arg && call->arg_count == 1)
            return definite_rc(c, state, call->args[0], depth + 1);
        args = call->args;
        argc = call->arg_count;
    } else if (e->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)e)->args;
        argc = ((const Iron_ConstructExpr *)e)->arg_count;
    } else {
        return -1;
    }
    /* A value whose one field that can hold a borrow is a pointer: the
     * pointer it is built with. */
    if (!is_positional_construction(c, e)) return -1;
    const Iron_Type *t = strip(expr_type(e));
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || t->object.elem ||
        t->object.elem2 || t->object.decl->field_count != argc)
        return -1;
    int at = -1;
    for (int i = 0; i < argc; i++) {
        const Iron_Field *fd = (const Iron_Field *)t->object.decl->fields[i];
        if (!fd || fd->kind != IRON_NODE_FIELD) return -1;
        const Iron_Type *ft = strip(fd->resolved_type ? fd->resolved_type : fd->field_type_cached);
        if (!ft) return -1;
        if (!can_carry(ft, 1)) continue;
        if (at >= 0 || ft->kind != IRON_TYPE_PTR) return -1;
        at = i;
    }
    return at >= 0 ? definite_rc(c, state, args[at], depth + 1) : -1;
}

/* Is `store` written in the declaration of its aggregate (an element of
 * the literal, an argument of the construction)? */
static bool stored_by_declaration(const Iron_Node *decl, const Iron_Node *store) {
    const Iron_Node *init = decl->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)decl)->init
                          : decl->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)decl)->init
                                                             : NULL;
    Iron_Node **parts = NULL;
    int count = 0;
    if (!init || !store) return false;
    if (init->kind == IRON_NODE_ARRAY_LIT) {
        parts = ((const Iron_ArrayLit *)init)->elements;
        count = ((const Iron_ArrayLit *)init)->element_count;
    } else if (init->kind == IRON_NODE_CONSTRUCT) {
        parts = ((const Iron_ConstructExpr *)init)->args;
        count = ((const Iron_ConstructExpr *)init)->arg_count;
    } else if (init->kind == IRON_NODE_CALL) {
        parts = ((const Iron_CallExpr *)init)->args;
        count = ((const Iron_CallExpr *)init)->arg_count;
    }
    for (int i = 0; i < count; i++)
        if (parts[i] == store) return true;
    return false;
}

/* A new instance of the aggregate: what it holds is what its declaration
 * stored, which ls_expr has just put in the rows. */
static void place_declare(Loans *c, void *state, const Iron_Node *decl) {
    if (!c->place_row || !iron_place_owner(c->agg_places, decl)) return;
    for (int i = 0; i < iron_place_count(c->agg_places); i++) {
        const Iron_Place *p = iron_place_at(c->agg_places, i);
        if (p->owner != decl || c->place_row[i] < 0 || stored_by_declaration(decl, p->store)) continue;
        uint64_t *none = scratch(c);
        if (none) rebind(c, state, c->place_row[i], none);
    }
}

/* The destructor of an entry runs: it reads what the entry borrows. Then
 * the entry holds `value`, or nothing. */
static void drop_entry(Loans *c, Iron_Flow *f, void *state, int slot, const Iron_Node *value,
                       Iron_Span at) {
    int row = c->place_row ? c->place_row[slot] : -1;
    if (row < 0) return;
    /* Whatever ended what it borrows: a scope, a `free`, an arena reset. */
    if (iron_flow_final(f) && (test(dang_some(c, state), row) || test(dang_all(c, state), row)))
        report_use(c, state, row, at, c->dangle[row].why == IRON_LOAN_END_SCOPE);
    uint64_t *loans = scratch(c);
    if (!loans) return;
    if (value) loans_of(c, state, value, loans, 0);
    rebind(c, state, row, loans);
}

static bool map_with_entry_rows(const Loans *c, const Iron_Node *decl) {
    if (!c->place_row || !iron_place_owner(c->agg_places, decl)) return false;
    for (int i = 0; i < iron_place_count(c->agg_places); i++) {
        const Iron_Place *p = iron_place_at(c->agg_places, i);
        if (p->owner == decl && p->kind == IRON_PLACE_ENTRY && c->place_row[i] >= 0) return true;
    }
    return false;
}

static void place_expr(Loans *c, Iron_Flow *f, void *state, Iron_Node *e) {
    int slot = iron_place_store(c->agg_places, e);
    if (slot >= 0) {
        const Iron_Place *p = iron_place_at(c->agg_places, slot);
        int row = c->place_row ? c->place_row[slot] : -1;
        if (p->kind != IRON_PLACE_ENTRY && row >= 0) {
            uint64_t *loans = scratch(c);
            int col = definite_rc(c, state, e, 0);
            if (loans && col >= 0) set(loans, col);
            if (loans) rebind(c, state, row, loans);
        }
        if (iron_rc_holder(c->rc_locals, e)) iron_rc_bind(c->rc_locals, rc_sets(c, state), e, e);
    }
    Iron_PlaceEvent ev = iron_place_event(c->agg_places, e);
    if (ev.use == IRON_PLACE_NO_USE) return;
    /* The aggregate's own row is reported where its name is used. */
    int owner = -1;
    for (int i = 0; i < iron_place_count(c->agg_places) && owner < 0; i++)
        if (iron_place_at(c->agg_places, i)->owner == ev.owner)
            owner = iron_flow_binding_index(c->table, (Iron_FlowBinding){ ev.owner,
                                                    iron_place_at(c->agg_places, i)->owner_name });
    bool reported = owner >= 0 && (test(dang_some(c, state), owner) || test(dang_all(c, state), owner));
    switch (ev.use) {
        case IRON_PLACE_THROUGH:
        case IRON_PLACE_CALL:
        case IRON_PLACE_COPY: {
            int row = c->place_row ? c->place_row[ev.slot] : -1;
            /* What is read holds the pointer: reading a plain field of an
             * element reads none. */
            if (row >= 0 && !reported && (ev.use != IRON_PLACE_COPY || can_carry(expr_type(ev.top), 0)))
                use(f, state, row, e);
            break;
        }
        case IRON_PLACE_EVERY:
            for (int i = 0; c->place_row && i < iron_place_count(c->agg_places) && !reported; i++)
                if (iron_place_at(c->agg_places, i)->owner == ev.owner && c->place_row[i] >= 0 &&
                    (test(dang_some(c, state), c->place_row[i]) || test(dang_all(c, state), c->place_row[i]))) {
                    use(f, state, c->place_row[i], e);
                    break;
                }
            break;
        case IRON_PLACE_PUT:
            drop_entry(c, f, state, ev.slot, ((const Iron_MethodCallExpr *)e)->args[1], e->span);
            break;
        case IRON_PLACE_REMOVE:
            drop_entry(c, f, state, ev.slot, NULL, e->span);
            break;
        case IRON_PLACE_CLEAR:
            for (int i = 0; i < iron_place_count(c->agg_places); i++)
                if (iron_place_at(c->agg_places, i)->owner == ev.owner) drop_entry(c, f, state, i, NULL, e->span);
            break;
        case IRON_PLACE_NO_USE:
        case IRON_PLACE_USE_COUNT:
            break;
    }
}

/* The aggregate `decl` is destroyed: its entries' destructors run, and the
 * handles it holds are released. */
static void place_scope_exit(Loans *c, Iron_Flow *f, void *state, const Iron_Node *decl,
                             Iron_Span at, bool returning) {
    if (!iron_place_owner(c->agg_places, decl)) return;
    for (int i = 0; i < iron_place_count(c->agg_places); i++) {
        const Iron_Place *p = iron_place_at(c->agg_places, i);
        if (p->owner != decl) continue;
        if (p->kind == IRON_PLACE_ENTRY) {
            drop_entry(c, f, state, i, NULL, decl->span);
            continue;
        }
        if (!iron_rc_holder(c->rc_locals, p->store)) continue;
        int released = iron_rc_bind(c->rc_locals, rc_sets(c, state), p->store, NULL);
        if (released < 0) continue;
        int col = c->rc_first + released;
        /* The result points into the object the aggregate held last. */
        bool returned = returning && iron_flow_final(f) && test(row_loans(c, state, c->n), col);
        end_named_origin(c, state, col, at, IRON_LOAN_END_SCOPE, p->name);
        int owner = iron_flow_binding_index(c->table, (Iron_FlowBinding){ decl, p->owner_name });
        if (returned && owner >= 0) report_return(c, owner, IRON_LOAN_END_SCOPE, at);
    }
}

typedef struct { Iron_Flow *f; void *state; const Iron_Node *closure; } UseCtx;

static bool capture_use_visit(Iron_Visitor *v, Iron_Node *n) {
    UseCtx *x = v->ctx;
    Loans *c = (Loans *)iron_flow_ctx(x->f);
    if (n->kind != IRON_NODE_IDENT) return true;
    Iron_FlowBinding b = iron_flow_ident_binding(n);
    int idx = iron_flow_binding_index(c->table, b);
    if (idx < 0 || idx >= c->n || inside(b.decl, x->closure)) return true;
    if (shares_cell(c, x->closure, b, idx)) return true;
    if (c->infer && c->dangle[idx].why == IRON_LOAN_END_PAYLOAD) return true;
    if (c->dangle[idx].why != IRON_LOAN_END_PAYLOAD) {
        /* A closure nothing names again never reads its copy. */
        ptrdiff_t at = hmgeti(c->held_by, x->closure);
        if (at >= 0 && !test(c->mentioned, c->held_by[at].value)) return true;
    }
    use(x->f, x->state, idx, n);
    return true;
}

/* ── Closures and the `var`s they share ──────────────────────────────────── */

/*     var p: *World = keep
 *     val f = func() -> Int { return p.seed }
 *     p = world
 *     free world
 *     f()                        -- reads what `p` holds now
 *
 * The closure has no copy of `p`, so its value says only that it reads `p`:
 * it carries the column cell_rd[p], and the row of `p` says at any point
 * what is read there. The column goes wherever a borrow goes: another name,
 * a field, a list, a closure that captured the closure. It never ends.
 *
 * Where a closure runs (run_closures), a `val` that holds a lambda is read
 * in place, from the state of the call: what it assigns before it reads is
 * assigned then. Of any other function value every `var` its columns name
 * is read, and may be given what a closure of the function stores in it
 * (cell_wr). A lambda that assigns the `var` before anything else of it
 * reads nothing there (lambda_reads). */

static bool shares_cell(const Loans *c, const Iron_Node *closure, Iron_FlowBinding b, int idx) {
    if (!c->cell_count || idx < 0 || idx >= c->n || c->cell_wr[idx] < 0) return false;
    return capture_how(closure, b) != CAPTURE_COPY;
}

typedef struct {
    Loans            *c;
    const Iron_Node  *lambda;
    uint64_t         *out;
    uint64_t         *assigned;   /* bindings assigned whole by a statement before this one */
    const Iron_Node **parents;    /* stb_ds */
} CellScan;

static bool cell_visit(Iron_Visitor *v, Iron_Node *n) {
    CellScan *x = (CellScan *)v->ctx;
    Loans *c = x->c;
    const Iron_Node *parent = arrlen(x->parents) ? arrlast(x->parents) : NULL;
    arrput(x->parents, n);
    if (n->kind != IRON_NODE_IDENT) return true;
    Iron_FlowBinding b = iron_flow_ident_binding(n);
    int idx = iron_flow_binding_index(c->table, b);
    if (idx < 0 || inside(b.decl, x->lambda) || !shares_cell(c, x->lambda, b, idx)) return true;
    const Iron_AssignStmt *a = parent && parent->kind == IRON_NODE_ASSIGN
                                   ? (const Iron_AssignStmt *)parent : NULL;
    if (a && a->target == n && a->op == IRON_TOK_ASSIGN) {
        set(x->out, c->cell_wr[idx]);
        return true;
    }
    ptrdiff_t only = hmgeti(c->nonuse, (const Iron_Node *)n);
    if (only >= 0 && c->nonuse[only].value == NONUSE_WRITE) set(x->out, c->cell_wr[idx]);
    if (only >= 0 && c->type[idx] && can_carry(c->type[idx], 0)) return true;
    ptrdiff_t field = hmgeti(c->field_of, (const Iron_Node *)n);
    int row = field >= 0 ? c->field_of[field].value : idx;
    if (test(x->assigned, idx) || (row >= 0 && test(x->assigned, row))) return true;
    if (row >= 0 && c->cell_rd[row] >= 0) set(x->out, c->cell_rd[row]);
    return true;
}

static void cell_leave(Iron_Visitor *v, Iron_Node *n) {
    (void)n;
    (void)arrpop(((CellScan *)v->ctx)->parents);
}

static uint64_t *row_set(Loans *c, const uint64_t *from) {
    uint64_t *s = (uint64_t *)zeroed(c->arena, sizeof(uint64_t) * (size_t)c->row_words,
                                     _Alignof(uint64_t));
    if (s && from) memcpy(s, from, sizeof(uint64_t) * (size_t)c->row_words);
    return s;
}

static bool ends_in_return(const Iron_Node *body) {
    if (body && body->kind == IRON_NODE_BLOCK) {
        const Iron_Block *b = (const Iron_Block *)body;
        body = b->stmt_count > 0 ? b->stmts[b->stmt_count - 1] : NULL;
    }
    return body && body->kind == IRON_NODE_RETURN;
}

/* The statements of a body in order: what each reads is read unless one
 * before it assigned it on every path. A nested lambda, a loop and a
 * `match` are looked at as a whole. */
static void cell_scan(CellScan *x, Iron_Node *stmt, int depth) {
    if (!stmt) return;
    Loans *c = x->c;
    Iron_Visitor v = { x, cell_visit, cell_leave };
    if (stmt->kind == IRON_NODE_BLOCK && depth < 32) {
        const Iron_Block *body = (const Iron_Block *)stmt;
        for (int i = 0; i < body->stmt_count; i++) cell_scan(x, body->stmts[i], depth + 1);
        return;
    }
    if (stmt->kind == IRON_NODE_IF && depth < 32) {
        const Iron_IfStmt *is = (const Iron_IfStmt *)stmt;
        if (is->condition) iron_ast_walk(is->condition, &v);
        uint64_t *before = x->assigned, *every = NULL;
        for (int i = 0; i < is->elif_count; i++)
            if (is->elif_conds[i]) iron_ast_walk(is->elif_conds[i], &v);
        for (int i = -1; i <= is->elif_count; i++) {
            Iron_Node *body = i < 0 ? is->body : i < is->elif_count ? is->elif_bodies[i] : is->else_body;
            x->assigned = row_set(c, before);
            if (!x->assigned) { x->assigned = before; return; }
            cell_scan(x, body, depth + 1);
            if (ends_in_return(body)) continue;   /* nothing after the `if` runs then */
            if (!every) every = x->assigned;
            else for (int w = 0; w < c->row_words; w++) every[w] &= x->assigned[w];
        }
        x->assigned = every ? every : before;
        return;
    }
    iron_ast_walk(stmt, &v);
    const Iron_AssignStmt *a = (const Iron_AssignStmt *)stmt;
    if (stmt->kind != IRON_NODE_ASSIGN || a->op != IRON_TOK_ASSIGN || !a->target) return;
    int idx = plain_root(c, a->target);
    if (idx < 0 || idx >= c->n) return;
    if (a->target->kind == IRON_NODE_IDENT) {
        set(x->assigned, idx);
    } else if (a->target->kind == IRON_NODE_FIELD_ACCESS &&
               ((const Iron_FieldAccess *)a->target)->object->kind == IRON_NODE_IDENT) {
        int row = frow_of(c, idx, ((const Iron_FieldAccess *)a->target)->field);
        if (row >= 0) set(x->assigned, row);
    }
}

/* The columns of the `var`s `lambda` reads and assigns when it runs, or
 * NULL when it shares none that is followed. */
static const uint64_t *cells_of_lambda(Loans *c, const Iron_Node *lambda) {
    if (!c->cell_count || !lambda || lambda->kind != IRON_NODE_LAMBDA) return NULL;
    ptrdiff_t at = hmgeti(c->lambda_cells, lambda);
    if (at < 0) {
        CellScan x = { c, lambda, scratch(c), row_set(c, NULL), NULL };
        if (!x.out || !x.assigned) return NULL;
        cell_scan(&x, ((const Iron_LambdaExpr *)lambda)->body, 0);
        arrfree(x.parents);
        int slot = any(c, x.out) ? (int)arrlen(c->cell_sets) : -1;
        for (int w = 0; slot >= 0 && w < c->col_words; w++) arrput(c->cell_sets, x.out[w]);
        hmput(c->lambda_cells, lambda, slot);
        at = hmgeti(c->lambda_cells, lambda);
    }
    int slot = c->lambda_cells[at].value;
    return slot >= 0 ? &c->cell_sets[slot] : NULL;
}

/* A field row says nothing of a value that came to its owner whole (from a
 * call, an `init`): the owner's row holds that. The row to ask for a cell:
 * the field's, or the owner's when the owner is stale and no field is. */
static bool row_stale(const Loans *c, void *state, int row) {
    return test(dang_some(c, state), row) || test(dang_all(c, state), row);
}
static int stale_row(const Loans *c, void *state, int row) {
    if (row_stale(c, state, row)) return row;
    if (!is_frow(c, row)) {
        /* Read whole: what a field may still have of an earlier value. */
        if (!c->rest_row || row >= c->n || c->frow_first[row] < 0) return -1;
        for (int r = c->frow_first[row]; r < c->rows && c->frows[r - c->frow_base].owner == row; r++)
            if (c->rest_row[r] >= 0 && row_stale(c, state, c->rest_row[r])) return c->rest_row[r];
        return -1;
    }
    int rest = rest_of_field(c, row);
    if (rest >= 0 && row_stale(c, state, rest)) return rest;
    int owner = c->frows[row - c->frow_base].owner;
    if (!row_stale(c, state, owner)) return -1;
    for (int r = c->frow_first[owner]; r < c->rows && c->frows[r - c->frow_base].owner == owner; r++)
        if (row_stale(c, state, r)) return -1;
    return owner;
}

/* What the cell of `row` holds, with what its owner holds and no field has. */
static void cell_holds(Loans *c, void *state, int row, uint64_t *out) {
    or_into(c, out, row_loans(c, state, row));
    if (!is_frow(c, row)) {
        if (!c->rest_row || row >= c->n || c->frow_first[row] < 0) return;
        for (int r = c->frow_first[row]; r < c->rows && c->frows[r - c->frow_base].owner == row; r++)
            if (c->rest_row[r] >= 0) or_into(c, out, row_loans(c, state, c->rest_row[r]));
        return;
    }
    int rest_at = rest_of_field(c, row);
    if (rest_at >= 0) or_into(c, out, row_loans(c, state, rest_at));
    int owner = c->frows[row - c->frow_base].owner;
    const uint64_t *whole = row_loans(c, state, owner);
    for (int w = 0; w < c->col_words; w++) {
        uint64_t rest = whole[w];
        for (int r = c->frow_first[owner];
             rest && r < c->rows && c->frows[r - c->frow_base].owner == owner; r++)
            rest &= ~row_loans(c, state, r)[w];
        out[w] |= rest;
    }
}

/* `loans`, and what each `var` a closure among them reads holds now: that
 * is what goes with the closure where the function no longer follows it. */
static const uint64_t *with_cells(Loans *c, void *state, const uint64_t *loans) {
    if (!c->cell_count) return loans;
    bool found = false;
    for (int k = 0; k < c->cell_count && !found; k++) found = test(loans, c->cell_first + k);
    if (!found) return loans;
    uint64_t *all = scratch(c), *done = scratch(c);
    if (!all || !done) return loans;
    or_into(c, all, loans);
    int from = c->cell_first / 64, to = (c->cell_first + c->cell_count - 1) / 64;
    for (bool more = true; more;) {
        more = false;
        for (int w = from; w <= to; w++) {
            uint64_t left;
            while ((left = all[w] & ~done[w]) != 0) {
                int col = w * 64 + __builtin_ctzll(left);
                set(done, col);
                if (!is_cell(c, col)) continue;
                int row = c->cell_row[col - c->cell_first];
                if (c->cell_rd[row] != col) continue;
                cell_holds(c, state, row, all);
                more = true;
            }
        }
    }
    return all;
}

/* A closure among `loans` runs at `at`, or leaves the function there: each
 * `var` it reads that holds a stale pointer is reported. `by`: only what
 * went stale inside this node (NULL: any). */
static void cells_stale(Loans *c, Iron_Flow *f, void *state, const uint64_t *loans, Iron_Span at,
                        const char *note, const Iron_Node *by) {
    if (!c->cell_count || c->infer || !iron_flow_final(f) || c->run_quiet) return;
    const uint64_t *all = with_cells(c, state, loans);
    const char *outer = c->run_note;
    c->run_note = note;
    for (int k = 0; k < c->cell_count; k++) {
        int row = c->cell_row[k];
        if (c->cell_rd[row] != c->cell_first + k || !test(all, c->cell_first + k)) continue;
        row = stale_row(c, state, row);
        if (row >= 0 && (!by || span_within(c->dangle[row].where, by->span)))
            report_use(c, state, row, c->run_depth ? c->run_at : at, false);
    }
    c->run_note = outer;
}

/* Is a `var` that a closure among `loans` reads stale because the block of
 * a local ended? */
static bool cells_ended_by_scope(Loans *c, void *state, const uint64_t *loans) {
    const uint64_t *all = with_cells(c, state, loans);
    for (int k = 0; k < c->cell_count; k++) {
        int row = c->cell_row[k];
        if (c->cell_rd[row] != c->cell_first + k || !test(all, c->cell_first + k)) continue;
        row = stale_row(c, state, row);
        if (row >= 0 && c->dangle[row].why == IRON_LOAN_END_SCOPE) return true;
    }
    return false;
}

/* `loans` go to a place that outlives the function, with what the closures
 * among them read. What is stored in those `var`s later goes there too:
 * out_row remembers the closures (kept_cell_stored, cells_at_return). */
static const uint64_t *cells_leave(Loans *c, Iron_Flow *f, void *state, const uint64_t *loans,
                                   Iron_Span at, const char *note) {
    if (!c->cell_count) return loans;
    if (note) cells_stale(c, f, state, loans, at, note, NULL);
    or_into(c, row_loans_mut(c, state, c->out_row), loans);
    return with_cells(c, state, loans);
}

/* A summary: `loans` were stored in `row`, a `var` that a closure kept in a
 * place that outlives the function, or in storage of the caller, reads. */
static void kept_cell_stored(Loans *c, Iron_Flow *f, void *state, int row, const uint64_t *loans,
                             Iron_Span cause) {
    if (!c->infer || row >= c->n || c->cell_rd[row] < 0 || !iron_flow_final(f) || !any(c, loans)) return;
    int col = c->cell_rd[row];
    const uint64_t *stored = NULL;
    for (int to = c->out_row; to < c->rows; to++) {
        const uint64_t *kept = row_loans(c, state, to);
        if ((to != c->out_row && c->slot_of_row[to] < 0) || !any(c, kept)) continue;
        if (!test(with_cells(c, state, kept), col)) continue;
        if (!stored) stored = with_cells(c, state, loans);
        if (to == c->out_row) flow_facts(c, f, stored, IRON_BORROW_FACT_ESCAPES, -1, cause);
        else flow_facts(c, f, stored, IRON_BORROW_FACT_TO_PARAM, c->slot_of_row[to], cause);
    }
    for (int to = 0; to < c->n; to++) {
        if (c->slot_of_row[to] < 0 || to == row || !any(c, row_loans(c, state, to)) ||
            !test(with_cells(c, state, row_loans(c, state, to)), col)) continue;
        flow_facts(c, f, with_cells(c, state, loans), IRON_BORROW_FACT_TO_PARAM, c->slot_of_row[to], cause);
    }
}

/* The function returns, and its locals have ended: a closure that is still
 * in a place that outlives it, in a `var` parameter or in the result may
 * run after that, and what it reads must be there. */
static void cells_at_return(Loans *c, Iron_Flow *f, void *state, bool returned) {
    if (!c->cell_count || c->infer) return;
    char note[200];
    for (int idx = 0; idx < c->n; idx++) {
        if (!test(c->var_params, idx)) continue;
        snprintf(note, sizeof(note), "a closure left in `%s`", row_name(c, idx));
        cells_stale(c, f, state, row_loans(c, state, idx), iron_flow_binding_at(c->table, idx).decl->span,
                    iron_arena_strdup(c->arena, note, strlen(note)), NULL);
    }
    /* (What the result holds of a local is reported where the local ends.) */
    if (returned && c->cur_return && !test(c->reported, c->n))
        cells_stale(c, f, state, row_loans(c, state, c->n), c->cur_return->span, "the returned closure", NULL);
    for (int k = 0; k < c->cell_count; k++) {
        int row = c->cell_row[k];
        if (c->cell_rd[row] != c->cell_first + k || is_frow(c, row)) continue;
        uint64_t *one = scratch(c);
        if (!one) return;
        const uint64_t *left = with_cells(c, state, row_loans(c, state, c->out_row));
        if (!test(left, c->cell_first + k)) continue;
        set(one, c->cell_first + k);
        cells_stale(c, f, state, one, iron_flow_binding_at(c->table, row).decl->span,
                    "a closure kept where it outlives the function", NULL);
    }
    /* The fields of one that are followed on their own. */
    cells_stale(c, f, state, row_loans(c, state, c->out_row), c->root->span,
                "a closure kept where it outlives the function", NULL);
}

/* The binding comes into scope again (the next round of a loop): closures
 * made before keep the variable of their own round, and with it what it
 * held at its end. */
static void fresh_cell(Loans *c, void *state, int idx) {
    if (!c->cell_count || idx >= c->n || c->cell_wr[idx] < 0) return;
    for (int k = 0; k < c->cell_count; k++) {
        int col = c->cell_first + k, cell = c->cell_row[k];
        int owner = is_frow(c, cell) ? c->frows[cell - c->frow_base].owner : cell;
        if (owner != idx) continue;
        int stale = c->cell_rd[cell] == col ? stale_row(c, state, cell) : -1;
        for (int row = 0; row < c->rows; row++) {
            if (!test(row_loans(c, state, row), col)) continue;
            row_loans_drop(c, state, row, col);
            if (c->cell_rd[cell] != col) continue;
            uint64_t *held = scratch(c);
            if (!held) return;
            cell_holds(c, state, cell, held);
            clear(held, col);
            or_into(c, row_loans_mut(c, state, row), held);
            if (stale < 0 || row == cell || (row >= c->n && !is_frow(c, row))) continue;
            cond_mark(c, state, row, -1, true);
            set(dang_some(c, state), row);
            c->dangle[row] = c->dangle[stale];
        }
    }
}

/* The lambda a function value is known to be: written there, or held by a
 * `val` (or a `val` that names that `val`). */
static const Iron_Node *known_lambda(const Loans *c, const Iron_Node *x) {
    for (int hop = 0; x && x->kind == IRON_NODE_IDENT && hop < 8; hop++) {
        const Iron_Node *lambda = held_lambda(c, x);
        if (lambda) return lambda;
        int idx = binding_of(c, x);
        if (idx < 0 || idx >= c->n) return NULL;
        const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
        if (d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count > 0) return NULL;
        x = ((const Iron_ValDecl *)d)->init;
        /* The other name must be a `val` too: a `var` may be something else by now. */
        int of = binding_of(c, x);
        if (of < 0 || of >= c->n || iron_flow_binding_at(c->table, of).decl->kind != IRON_NODE_VAL_DECL)
            return NULL;
    }
    return NULL;
}

/* The argument given for a parameter of a lambda being read at its call. */
static const Iron_Node *running_argument(const Loans *c, const Iron_Node *param) {
    if (!c->run_depth || param->kind != IRON_NODE_PARAM) return NULL;
    const struct Running *r = &c->running[c->run_depth - 1];
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)r->lambda;
    for (int i = 0; i < le->param_count && i < r->argc; i++)
        if (le->params[i] == param) return r->args[i];
    return NULL;
}

/* Reads `lambda` where it is called, from the state there. False when it
 * shares no `var` that is followed, or there are too many to read: nothing
 * was done. `given`: a callee runs it, any number of times. */
static bool run_lambda(Loans *c, Iron_Flow *f, void *state, const Iron_Node *lambda,
                       Iron_Node **args, int argc, Iron_Span at, bool given) {
    enum { DEPTH = (int)(sizeof(c->running) / sizeof(c->running[0])), READINGS = 2048 };
    if (c->infer || !c->cell_count) return false;
    /* One that only calls another closure shares what that one does. */
    uint64_t *holds = scratch(c);
    if (!holds) return false;
    loans_of(c, state, lambda, holds, 0);
    bool shares = false;
    for (int k = 0; k < c->cell_count && !shares; k++) shares = test(holds, c->cell_first + k);
    if (!shares) return false;
    if (c->run_depth >= DEPTH || c->run_count >= READINGS) return false;
    for (int i = 0; i < c->run_depth; i++)
        if (c->running[i].lambda == lambda) return false;
    c->run_count++;
    if (c->run_depth == 0) c->run_at = at;
    c->running[c->run_depth++] = (struct Running){ lambda, args, argc };
    bool inside_known = c->inside_known_lambda, quiet = c->run_quiet;
    c->inside_known_lambda = true;
    c->run_quiet = quiet || given;
    if (given) iron_flow_invoke_lambda(f, state, (Iron_Node *)lambda);
    else iron_flow_call_lambda_once(f, state, (Iron_Node *)lambda);
    c->run_quiet = quiet;
    c->inside_known_lambda = inside_known;
    c->run_depth--;
    return true;
}

/* A closure that is not known runs: each `var` it may assign may hold what
 * a closure of the function stores there. */
static void cells_written(Loans *c, Iron_Flow *f, void *state, const uint64_t *loans, Iron_Span at) {
    const uint64_t *all = with_cells(c, state, loans);
    for (int k = 0; k < (int)arrlen(c->cell_writes); k++) {
        const struct CellWrite *cw = &c->cell_writes[k];
        if (!test(all, c->cell_wr[cw->idx])) continue;
        uint64_t *given = scratch(c);
        if (!given) return;
        loans_of(c, state, cw->assign->value, given, 0);
        if (!any(c, given)) continue;
        int row = projected_row(c, cw->assign->target, cw->idx);
        if (row < 0) row = cw->idx;
        or_into(c, row_loans_mut(c, state, row), given);
        if (row != cw->idx) or_into(c, row_loans_mut(c, state, cw->idx), given);
        note_store(c, f, state, cw->idx, given, at);
    }
}

/* `o.f(x)` where `f` is a field that holds a function: what the field holds. */
static bool field_called(Loans *c, void *state, const Iron_Node *e, uint64_t *out) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    const Iron_Type *t = mc->object ? strip(expr_type(mc->object)) : NULL;
    if (t && t->kind == IRON_TYPE_PTR) t = strip(t->ptr.pointee);
    else if (t && t->kind == IRON_TYPE_RC) t = strip(t->rc.inner);
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    for (int i = 0; od && mc->method && i < od->field_count; i++) {
        const Iron_Field *fd = (const Iron_Field *)od->fields[i];
        if (!fd || fd->kind != IRON_NODE_FIELD || !fd->name || strcmp(fd->name, mc->method) != 0) continue;
        int own = mc->object->kind == IRON_NODE_IDENT ? frow_of(c, binding_of(c, mc->object), fd->name) : -1;
        ArgSets sets;
        if (own >= 0) or_into(c, out, row_loans(c, state, own));
        else if (arg_sets(c, state, mc->object, true, &sets, 0)) or_into(c, out, sets.carried);
        return true;
    }
    return false;
}

/* What the closures that the call `e` runs read and assign of the `var`s
 * they share. True when the lambda it calls was read in place. */
static bool run_closures(Loans *c, Iron_Flow *f, void *state, Iron_Node *e) {
    c->ran = NULL;
    if (!c->cell_count || (e->kind != IRON_NODE_CALL && e->kind != IRON_NODE_METHOD_CALL)) return false;
    Iron_Node **args;
    int argc;
    const Iron_Node *recv = NULL;
    if (e->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *call = (const Iron_CallExpr *)e;
        if (call->desugared) return false;
        args = call->args;
        argc = call->arg_count;
    } else {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
        if (mc->is_memberwise || mc->moves_binding || mc->take_rejected || mc->moves_place) return false;
        recv = mc->object;
        args = mc->args;
        argc = mc->arg_count;
    }
    if (is_positional_construction(c, e)) return false;
    uint64_t *runs = scratch(c);
    if (!runs) return false;
    bool value = is_fn_value_call(e);
    if (value) {
        const Iron_Node *callee = ((const Iron_CallExpr *)e)->callee;
        const Iron_Node *lambda = known_lambda(c, callee);
        if (!lambda) lambda = list_element_lambda(c, callee);
        if (lambda && run_lambda(c, f, state, lambda, args, argc, e->span, false)) {
            c->ran = e;
            return true;
        }
        loans_of(c, state, callee, runs, 0);
    }
    Callee k = callee_of(c, e);
    if (!k.decl && !value && recv) value = field_called(c, state, e, runs);
    for (int a = IRON_LOAN_RECEIVER; a < argc; a++) {
        const Iron_Node *x = a < 0 ? recv : args[a];
        if (value && a < 0) continue;
        if (!x || x->kind == IRON_NODE_LAMBDA) continue;   /* a lambda written here is read here */
        const Iron_Type *t = strip(expr_type(x));
        bool function = t && t->kind == IRON_TYPE_FUNC;
        bool by_ref = a < 0;
        if (k.decl) {
            const Iron_Param *param;
            int slot = arg_slot(&k, a, &param);
            if (slot < 0) continue;
            const Iron_BorrowParamSummary *p = iron_borrow_summary_param(k.s, slot);
            /* Kept, and not called: where it is kept it is followed. (A
             * function that is neither is taken to be run: a summary does
             * not say of every way to run it that it does.) */
            if (function && !p->calls && (p->to_result || p->to_param || p->escapes)) continue;
            by_ref = by_ref || param_by_ref(param);
        } else if (!value) {
            /* A method of a list or a table keeps what it stores, and calls
             * a function it is given otherwise. */
            Iron_LoanCallEffect eff = call_effect(c, e, a);
            if (a < 0 || eff.to_receiver || !function) continue;
        }
        ArgSets sets;
        if (!arg_sets(c, state, x, by_ref, &sets, 0)) return false;
        or_into(c, runs, sets.carried);
    }
    if (!any(c, runs)) return false;
    cells_stale(c, f, state, runs, e->span,
                value ? "the closure called here" : "a closure this call can run", NULL);
    cells_written(c, f, state, runs, e->span);
    return false;
}

static void ls_expr(Iron_Flow *f, void *state, Iron_Node *e) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    probe_event(c, f, state, e);
    if (e->kind == IRON_NODE_RC) {
        int site = iron_rc_site(c->rc_locals, e);
        if (site >= 0) forget_column(c, state, c->rc_first + site);
    }
    iron_rc_use(c->rc_locals, rc_sets(c, state), e);
    /* What the callee stores and returns, it does after it replaced the
     * place: the value that ends is the one from before the call. */
    stale_operands(c, f, state, e);
    struct Kept *kept = NULL;
    /* A lambda that was read here has told what it assigned itself. */
    if (!run_closures(c, f, state, e)) {
        own_fields_before(c, state, e, &kept);
        end_payloads(c, state, e);
    }
    if (c->track_call_pointers && iron_flow_final(f)) {
        const Iron_Node *ptr = NULL;
        if (e->kind == IRON_NODE_FIELD_ACCESS && ((Iron_FieldAccess *)e)->is_auto_deref)
            ptr = ((Iron_FieldAccess *)e)->object;
        if (e->kind == IRON_NODE_METHOD_CALL && ((Iron_MethodCallExpr *)e)->is_auto_deref)
            ptr = ((Iron_MethodCallExpr *)e)->object;
        int row = expired_pointer(c, state, ptr);
        if (row >= 0 && claim(c, row))
            emit(c, ptr->span, "this pointer into a narrowed variable expired when the storing call returned",
                 NULL, (Iron_Span){0}, NULL, "bind the narrowed value to a val and pass that binding");
    }
    if (e->kind == IRON_NODE_CALL || e->kind == IRON_NODE_METHOD_CALL) {
        /* A call may overwrite a field through another alias. A simple
         * setter establishes its new field fact in apply_call below. */
        if (c->track_call_pointers)
            forget_mutable_pointers(c, state);
        rc_released_by_call(c, f, state, e);
    }
    ls_expr_inner(f, state, e);
    into_stores(c, f, state, e);
    own_fields_after(c, state, e, kept);
    arrfree(kept);
    if (c->agg_places) place_expr(c, f, state, e);
    if (e->kind == IRON_NODE_CALL || e->kind == IRON_NODE_METHOD_CALL) {
        forget_aggregate_rc(c, state);
        stale_result(c, f, state, e);
        settle_elements(c, state, e->span);
    }
}

static void ls_expr_inner(Iron_Flow *f, void *state, Iron_Node *e) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    if (e->kind == IRON_NODE_IDENT) {
        /* A map whose entries are followed one by one is read only by
         * their destructors (place_expr). */
        if (map_with_entry_rows(c, iron_flow_ident_binding(e).decl)) return;
        use(f, state, binding_of(c, e), e);
        return;
    }
    if (e->kind == IRON_NODE_CALL) {
        apply_call(f, state, e);
        return;
    }
    if (e->kind == IRON_NODE_LAMBDA) {
        /* The closure takes a copy of what it captures by value: a
         * pointer that is stale already is read here (#2124, #2338). */
        UseCtx x = { f, state, e };
        Iron_Visitor v = { &x, capture_use_visit, NULL };
        if (((const Iron_LambdaExpr *)e)->body) iron_ast_walk(((const Iron_LambdaExpr *)e)->body, &v);
        return;
    }
    if (e->kind == IRON_NODE_AWAIT) {
        /* The task is over, and holds nothing any more. */
        const Iron_Node *h = ((const Iron_AwaitExpr *)e)->handle;
        int idx = h ? plain_root(c, h) : -1;
        uint64_t *none = scratch(c);
        if (idx < 0 || !none || !is_task_type(expr_type(h))) return;
        if (h->kind == IRON_NODE_IDENT) {
            rebind(c, state, idx, none);
        } else if (idx < c->n && h->kind == IRON_NODE_FIELD_ACCESS) {
            int row = projected_row(c, h, idx);
            const Iron_Node *object = ((const Iron_FieldAccess *)h)->object;
            if (row >= 0 && is_frow(c, row)) {
                rebind(c, state, row, none);
                sum_fields(c, state, idx);
            } else if (object->kind == IRON_NODE_IDENT && c->type[idx] && c->type[idx]->kind == IRON_TYPE_OBJECT &&
                       !ambiguous_fields(c->type[idx])) {
                rebind(c, state, idx, none);   /* nothing else in it holds a borrow */
            }
        }
        return;
    }
    if (e->kind == IRON_NODE_RC) {
        /* B4: the new `rc` object holds what its value carries. */
        const Iron_Node *inner = ((const Iron_RcExpr *)e)->inner;
        uint64_t *held = scratch(c);
        if (!held || !inner) return;
        loans_of(c, state, inner, held, 0);
        const uint64_t *left = cells_leave(c, f, state, held, e->span, "the closure kept here");
        flow_facts(c, f, left, IRON_BORROW_FACT_ESCAPES, -1, e->span);
        report_long(c, f, left, LONG_RC, NULL, inner, e->span, NULL);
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
    int restored = arena_call(c, e, "restore");
    if (restored >= 0) {
        int mark = mc->arg_count == 1 ? binding_of(c, mc->args[0]) : -1;
        if (mark >= 0 && c->kind[mark] == KIND_MARK && c->col_of[mark] >= 0) {
            foreign_restore(c, f, state, restored, mark, e);
            end_origin(c, state, c->col_of[mark], e->span, IRON_LOAN_END_RESTORE);
        }
        return;
    }
    /* `push`, `insert`, `set` and `set_unchecked` store their argument in
     * the list, `put` and `add` theirs in the table. */
    for (int i = 0; i < mc->arg_count; i++) {
        Iron_LoanCallEffect eff = call_effect(c, e, i);
        if (!eff.to_receiver || !eff.plain) continue;
        uint64_t *kept = scratch(c);
        if (!kept) return;
        loans_of(c, state, mc->args[i], kept, 0);
        int rows[8];
        int count = store_rows(c, state, mc->object, rows, 8);
        for (int r = 0; r < count; r++) {
            or_into(c, row_loans_mut(c, state, rows[r]), kept);
            const char *field = first_field(mc->object);
            int fr = binding_of(c, root_of(mc->object)) == rows[r] ? frow_of(c, rows[r], field) : -1;
            if (fr >= 0) or_into(c, row_loans_mut(c, state, fr), kept);
            c->store_field = field;
            note_store(c, f, state, rows[r], kept, e->span);
            c->store_field = NULL;
        }
        if (count == 0)
            store_outside(c, f, state, kept, mc->object, false, mc->args[i], mc->args[i]->span, NULL);
    }
    apply_call(f, state, e);
}

static void ls_stmt_inner(Iron_Flow *f, void *state, Iron_Node *n);

static void ls_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    probe_event(c, f, state, n);
    if (c->track_call_pointers && n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *target = ((const Iron_AssignStmt *)n)->target;
        if (!target || target->kind != IRON_NODE_IDENT)
            forget_mutable_pointers(c, state);
    }
    if (n->kind == IRON_NODE_ASSIGN)
        cond_declare(c, state, iron_flow_ident_binding(((const Iron_AssignStmt *)n)->target));
    ls_stmt_inner(f, state, n);
    c->store_field = NULL;
    /* After the store: `sh = wrap(sh.cell())` leaves in `sh` a pointer
     * into the value it held. */
    if (n->kind == IRON_NODE_ASSIGN || n->kind == IRON_NODE_FREE || n->kind == IRON_NODE_SPAWN)
        end_payloads(c, state, n);
    if (c->probe && n->kind == IRON_NODE_ASSIGN) {
        const Iron_Node *target = ((const Iron_AssignStmt *)n)->target;
        int row = plain_root(c, target);
        /* `t.p = x` gives its loans to the field's row only. */
        int fr = row >= 0 && row < c->n ? projected_row(c, target, row) : -1;
        if (row >= 0) probe_set(c, f, fr >= 0 && is_frow(c, fr) ? fr : row, n->span);
    }
    forget_aggregate_rc(c, state);
    const Iron_Node *value = n->kind == IRON_NODE_ASSIGN   ? ((Iron_AssignStmt *)n)->value
                           : n->kind == IRON_NODE_RETURN ? ((Iron_ReturnStmt *)n)->value
                                                         : NULL;
    if (value) settle_elements(c, state, value->span);
}

static void ls_stmt_inner(Iron_Flow *f, void *state, Iron_Node *n) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    agree_fields(c, state);
    if (n->kind == IRON_NODE_ASSIGN) {
        Iron_AssignStmt *a = (Iron_AssignStmt *)n;
        if (!a->target || a->op != IRON_TOK_ASSIGN) {
            if (a->target && a->target->kind == IRON_NODE_IDENT)
                use(f, state, binding_of(c, a->target), a->target);
            return;
        }
        uint64_t *loans = scratch(c);
        if (!loans) return;
        if (a->target->kind == IRON_NODE_IDENT) {
            int idx = binding_of(c, a->target);
            if (idx < 0) {
                /* Kept in a global: it outlives the call. */
                if (iron_flow_final(f) && is_global_var(c, a->target)) {
                    loans_of(c, state, a->value, loans, 0);
                    store_outside(c, f, state, loans, a->target, false, a->value, n->span, NULL);
                }
                return;
            }
            /* The value that was there ends, and its `drop` block runs. */
            if (!c->infer && iron_flow_final(f) && drop_reads_stale(c, state, idx))
                report_use(c, state, idx, a->target->span, true);
            int released = iron_rc_bind(c->rc_locals, rc_sets(c, state),
                                        iron_flow_ident_binding(a->target).decl, a->value);
            if (released >= 0) end_handle(c, state, idx, c->rc_first + released, n->span, IRON_LOAN_END_HANDLE);
            if (c->kind[idx] == KIND_MARK) {
                if (binding_of(c, a->value) == idx) return;
                forget_column(c, state, c->col_of[idx]);
                if (arena_call(c, a->value, "save") >= 0) loans_of(c, state, a->value, loans, 0);
                rebind(c, state, idx, loans);
                return;
            }
            /* B3: a nullable that may now be null has no payload to point into. */
            if (c->payload_col[idx] >= 0 && a->value) {
                const Iron_Type *vt = expr_type(a->value);
                const Iron_Type *dt = strip(var_decl_type(c, idx));
                /* An interface value is replaced as a whole. */
                bool face = dt && dt->kind == IRON_TYPE_INTERFACE;
                if (face || a->value->kind == IRON_NODE_NULL_LIT ||
                    (vt && vt->kind == IRON_TYPE_NULLABLE)) {
                    c->ending_swapped = face;
                    end_origin(c, state, c->payload_col[idx], n->span, IRON_LOAN_END_REPLACED);
                    c->ending_swapped = false;
                }
            }
            c->last_via.callee = NULL;
            if (c->kind[idx] == KIND_ARENA_VALUE || !c->type[idx] || can_carry(c->type[idx], 0))
                loans_of(c, state, a->value, loans, 0);
            rebind(c, state, idx, loans);
            inherit_lent(c, state, idx, a->value);
            c->via[idx] = c->last_via;
            refine_fields(c, state, idx, a->value);
            note_store(c, f, state, idx, loans, n->span);
            return;
        }
        /* The only handle to an `rc` object is replaced: the object is freed. */
        if (a->target->kind == IRON_NODE_FIELD_ACCESS &&
            strip(expr_type(a->target)) && strip(expr_type(a->target))->kind == IRON_TYPE_RC) {
            int col = rc_handle_col(c, state, a->target);
            if (col >= 0) end_handle(c, state, c->col_owner[col], col, n->span, IRON_LOAN_END_HANDLE);
        }
        /* A store into a part of an aggregate: it now also borrows what the
         * value does. Which part held the borrow that ended is not known,
         * so the store is taken to have replaced it. */
        c->last_via.callee = NULL;
        loans_of(c, state, a->value, loans, 0);
        c->store_field = first_field(a->target);
        int idx = plain_root(c, a->target);
        if (idx >= 0 && idx < c->n && c->kind[idx] == KIND_PARAM) {
            store_outside(c, f, state, loans, a->target, false, a->value, n->span, NULL);
        }
        if (idx < 0) {
            /* Through a pointer: the store lands in what it points to. */
            int rows[8];
            int count = store_rows(c, state, a->target, rows, 8);
            for (int r = 0; r < count; r++) {
                or_into(c, row_loans_mut(c, state, rows[r]), loans);
                note_store(c, f, state, rows[r], loans, n->span);
                if (c->last_via.callee) c->via[rows[r]] = c->last_via;
            }
            if (count == 0)
                store_outside(c, f, state, loans, a->target, false, a->value, n->span, NULL);
            return;
        }
        /* `x.f = v` with a row for `f`: the field holds what `v` does and
         * nothing of what it held before. */
        int fr = a->target->kind == IRON_NODE_FIELD_ACCESS &&
                 ((const Iron_FieldAccess *)a->target)->object &&
                 ((const Iron_FieldAccess *)a->target)->object->kind == IRON_NODE_IDENT
                     ? frow_of(c, idx, ((const Iron_FieldAccess *)a->target)->field) : -1;
        if (fr >= 0) {
            keep_rest(c, state, idx);
            rebind(c, state, fr, loans);
            sum_fields(c, state, idx);
            note_store(c, f, state, idx, loans, n->span);
            if (c->last_via.callee) c->via[idx] = c->last_via;
            return;
        }
        if (a->target->kind == IRON_NODE_FIELD_ACCESS &&
            ((const Iron_FieldAccess *)a->target)->object->kind == IRON_NODE_IDENT &&
            (c->kind[idx] == KIND_STACK || (!c->infer && test(c->var_params, idx))) &&
            can_carry(expr_type(a->target), 0) &&
            !ambiguous_fields(c->type[idx]) && c->type[idx] && c->type[idx]->kind == IRON_TYPE_OBJECT)
            rebind(c, state, idx, loans);
        else
            or_into(c, row_loans_mut(c, state, idx), loans);
        note_store(c, f, state, idx, loans, n->span);
        /* (`b.inner.p = v`: the field `inner` holds it.) */
        int part = frow_of(c, idx, c->store_field);
        const Iron_Node *in = a->target->kind == IRON_NODE_FIELD_ACCESS
                                  ? ((const Iron_FieldAccess *)a->target)->object : NULL;
        if (part >= 0 && in && in->kind == IRON_NODE_FIELD_ACCESS &&
            ((const Iron_FieldAccess *)in)->object->kind == IRON_NODE_IDENT && !ambiguous_fields(expr_type(in))) {
            /* The one pointer `inner` can hold: it holds this one now. */
            if (can_carry(expr_type(a->target), 0)) rebind(c, state, part, loans);
        } else if (part >= 0) {
            or_into(c, row_loans_mut(c, state, part), loans);
        }
        if (c->last_via.callee) c->via[idx] = c->last_via;
        if (c->kind[idx] != KIND_ARENA_VALUE && a->value &&
            (a->value->kind == IRON_NODE_NULL_LIT || can_carry(expr_type(a->target), 0))) {
            clear(dang_some(c, state), idx);
            clear(dang_all(c, state), idx);
            agree_fields(c, state);   /* (another field may be stale still) */
        }
    } else if (n->kind == IRON_NODE_RETURN) {
        /* The invocation has its own return value. */
        if (c->inside_known_lambda || outer_returns(f)) return;
        const Iron_Node *value = ((Iron_ReturnStmt *)n)->value;
        uint64_t *loans = scratch(c);
        if (!loans) return;
        /* `return &local` is E0271 already, and a returned view E0369. */
        bool direct = value && value->kind == IRON_NODE_UNARY &&
                      ((const Iron_UnaryExpr *)value)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS;
        const Iron_Type *vt = value ? strip(expr_type(value)) : NULL;
        if (vt && vt->kind == IRON_TYPE_VIEW) direct = true;
        /* For a summary those count too: the caller has to know. A `return`
         * in a closure is the closure's. */
        if (c->infer) {
            if (hmgeti(c->nonuse, (const Iron_Node *)n) >= 0) return;
            direct = false;
        }
        c->last_via.callee = NULL;
        if (value && !direct) loans_of(c, state, value, loans, 0);
        cells_stale(c, f, state, loans, value ? value->span : n->span, "the returned closure", NULL);
        rebind(c, state, c->n, with_cells(c, state, loans));
        c->via[c->n] = c->last_via;
        flow_facts(c, f, row_loans(c, state, c->n), IRON_BORROW_FACT_TO_RESULT, -1, n->span);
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

static bool type_has_drop(Loans *c, const Iron_Type *t, int depth) {
    t = strip(t);
    /* A list drops its elements when it is destroyed. */
    while (t && t->kind == IRON_TYPE_ARRAY) t = strip(t->array.elem);
    if (!t || depth > 6) return false;
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (type_has_drop(c, t->tuple.elem_types[i], depth + 1)) return true;
        return false;
    }
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
    /* A guard's `drop` only unlocks, and a lock's `drop` releases the OS
     * primitive: neither reads a pointer stored through a guard. What the
     * lock holds is destroyed with it, but its type is not part of the
     * lock's type here, so a held value with a `drop` of its own is not
     * followed. */
    const char *name = t->object.decl->name;
    if (strcmp(name, "MutexGuard") == 0 || strcmp(name, "RWReadGuard") == 0 ||
        strcmp(name, "RWWriteGuard") == 0)
        return false;
    if (strcmp(name, "Mutex") == 0 || strcmp(name, "RWLock") == 0)
        return t->object.elem && type_has_drop(c, t->object.elem, depth + 1);
    if (!c->drops_known) {
        c->drop_types = iron_flow_drop_types(c->program, c->arena, &c->drop_count);
        c->drops_known = true;
    }
    for (int i = 0; i < c->drop_count; i++)
        if (c->drop_types[i] && strcmp(c->drop_types[i], t->object.decl->name) == 0) return true;
    /* A value held in a field is destroyed with the value around it. */
    const Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Node *fn = od->fields[i];
        if (!fn || fn->kind != IRON_NODE_FIELD) continue;
        const Iron_Field *fd = (const Iron_Field *)fn;
        if (type_has_drop(c, fd->resolved_type ? fd->resolved_type : fd->field_type_cached,
                          depth + 1))
            return true;
    }
    return false;
}

static bool has_drop(Loans *c, int idx) {
    return type_has_drop(c, c->type[idx], 0);
}

static void ls_scope_exit(Iron_Flow *f, void *state, const Iron_Node *scope,
                          const Iron_FlowBinding *locals, int count, Iron_FlowExitKind kind) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    bool final = iron_flow_final(f);
    /* The body of the function, or of a lambda read in place, is left: the
     * `defer` blocks of every block that the `return` left have run. */
    bool lambda = scope->kind == IRON_NODE_LAMBDA && scope != c->run_root;
    bool result = (lambda || scope == c->run_root) && !c->inside_known_lambda && !outer_returns(f);
    if (result && final && !c->infer && kind == IRON_FLOW_EXIT_RETURN &&
        (test(dang_some(c, state), c->n) || test(dang_all(c, state), c->n)))
        report_deferred_return(c, state);
    /* In the order the locals are destroyed. */
    for (int k = 0; k < count; k++) {
        int idx = iron_flow_binding_index(c->table, locals[k]);
        if (idx < 0) continue;
        if (c->agg_places)
            place_scope_exit(c, f, state, locals[k].decl, end_of(scope), kind == IRON_FLOW_EXIT_RETURN);
        /* Its `drop` block runs now and may read what it holds. */
        if (final && (test(dang_some(c, state), idx) || test(dang_all(c, state), idx)) &&
            c->kind[idx] == KIND_STACK &&
            ((c->dangle[idx].why == IRON_LOAN_END_SCOPE && has_drop(c, idx)) ||
             (!c->infer && drop_reads_stale(c, state, idx))))
            report_use(c, state, idx, locals[k].decl->span, true);
        if (c->cell_count && final && c->kind[idx] == KIND_STACK && any(c, row_loans(c, state, idx)) &&
            has_drop(c, idx) && cells_ended_by_scope(c, state, row_loans(c, state, idx)))
            cells_stale(c, f, state, row_loans(c, state, idx), locals[k].decl->span,
                        "the closure its `drop` block can call", NULL);
        end_dropped(c, state, scope, locals[k].decl, kind);
        int released = iron_rc_bind(c->rc_locals, rc_sets(c, state), locals[k].decl, NULL);
        int rc_col = released >= 0 ? c->rc_first + released : c->rc_col[idx];
        if (rc_col >= 0) {
            bool returned = final && kind == IRON_FLOW_EXIT_RETURN &&
                            test(row_loans(c, state, c->n), rc_col);
            if (released >= 0)
                end_handle(c, state, idx, rc_col, end_of(scope), IRON_LOAN_END_SCOPE);
            else
                end_origin(c, state, rc_col, end_of(scope), IRON_LOAN_END_SCOPE);
            if (returned) report_return(c, idx, IRON_LOAN_END_SCOPE, end_of(scope));
        }
        int col = c->col_of[idx];
        if (col < 0 || c->kind[idx] != KIND_STACK) continue;
        bool returned = final && kind == IRON_FLOW_EXIT_RETURN &&
                        test(row_loans(c, state, c->n), col);
        /* A cell that a closure may keep past the block is not ended here.
         * One that no closure keeps past the function ends with its block:
         * every closure that holds it is a local declared inside that
         * block, or a lambda that does not outlive its call
         * (find_dying_cells). */
        if (test(c->pinned, idx) && !(c->cell_dies && test(c->cell_dies, idx))) continue;
        end_origin(c, state, col, end_of(scope), IRON_LOAN_END_SCOPE);
        if (returned) report_return(c, idx, IRON_LOAN_END_SCOPE, end_of(scope));
    }
    /* All local closures known to keep this cell have now been dropped.
     * A later scope end is a safe upper bound even after a reassignment. */
    for (ptrdiff_t i = 0; i < arrlen(c->cell_ends); i++) {
        int idx = c->cell_ends[i].cell;
        if (scope == c->cell_ends[i].scope)
            end_origin(c, state, c->col_of[idx], end_of(scope), IRON_LOAN_END_SCOPE);
    }
    /* What a lambda returned is no result of the function around it. */
    if (lambda && result) {
        uint64_t *none = scratch(c);
        if (none) rebind(c, state, c->n, none);
    }
    if (scope->kind == IRON_NODE_LAMBDA && c->copy_frame) {
        ptrdiff_t copy = hmgeti(c->copy_frame, scope);
        if (copy >= 0)
            end_named_origin(c, state, c->copy_frame[copy].value, end_of(scope),
                             IRON_LOAN_END_CAPTURE, NULL);
    }
    if (final && scope == c->root) cells_at_return(c, f, state, kind == IRON_FLOW_EXIT_RETURN);
    /* A borrow still stored in the caller's place survives this return. */
    if (final && !c->infer && scope == c->root && c->var_params) {
        for (int idx = 0; idx < c->n; idx++) {
            if (!test(c->var_params, idx) ||
                !(test(dang_some(c, state), idx) || test(dang_all(c, state), idx))) continue;
            const Dangle *d = &c->dangle[idx];
            if (d->why == IRON_LOAN_END_PAYLOAD) {
                /* What it points into is gone already: the caller would
                 * read it (#2124). */
                if (!claim(c, idx)) continue;
                const char *name = row_name(c, idx), *o = d->origin ? d->origin : "?";
                char msg[320], label[160];
                snprintf(msg, sizeof(msg),
                         "the `var` parameter `%s` %s a pointer into the value `%s` held before it "
                         "was replaced when the function returns, and its final value is the "
                         "caller's", name,
                         test(dang_all(c, state), idx) ? "still holds" : "may still hold", o);
                snprintf(label, sizeof(label), "the value of `%s` is replaced here", o);
                emit(c, iron_flow_binding_at(c->table, idx).decl->span, msg, NULL, d->where, label,
                     "store the pointer after the last change of the place it points into, or "
                     "store a copy of the value");
                continue;
            }
            if (d->why != IRON_LOAN_END_SCOPE) continue;
            /* A view of a local assigned to a `var` view parameter is E0369 on
             * every build (#2696), as for a view that outlives its block. */
            const Iron_Type *own = strip(c->type[idx]);
            if (own && own->kind == IRON_TYPE_VIEW) continue;
            if (!claim(c, idx)) continue;
            const char *name = row_name(c, idx), *o = d->origin ? d->origin : "?";
            char msg[320], label[160];
            snprintf(msg, sizeof(msg),
                     "the `var` parameter `%s` %s from `%s` when the function returns, and its "
                     "final value is the caller's", name,
                     test(dang_all(c, state), idx) ? "still borrows" : "may still borrow", o);
            snprintf(label, sizeof(label), "`%s` ends here", o);
            emit(c, iron_flow_binding_at(c->table, idx).decl->span, msg, NULL, d->where, label,
                 "assign the parameter a value that does not point to a local before returning");
        }
    }
}

typedef struct {
    Iron_Flow       *f;
    void            *state;
    const Iron_Node *task;
} TaskReads;

static bool task_reads_visit(Iron_Visitor *v, Iron_Node *n) {
    TaskReads *x = (TaskReads *)v->ctx;
    if (n->kind != IRON_NODE_IDENT) return true;
    Loans *c = (Loans *)iron_flow_ctx(x->f);
    int idx = binding_of(c, n);
    if (idx < 0) return true;
    const Iron_Node *decl = iron_flow_binding_at(c->table, idx).decl;
    if (decl && span_within(decl->span, x->task->span)) return true;
    use(x->f, x->state, idx, n);
    return true;
}

static Iron_FlowClosureAction ls_closure(Iron_Flow *f, void *state, Iron_Node *n,
                                         Iron_FlowClosureKind kind) {
    Loans *c = (Loans *)iron_flow_ctx(f);
    if (kind == IRON_FLOW_CLOSURE_PARALLEL_FOR) return IRON_FLOW_CLOSURE_INLINE;
    /* A task may start at once: what its body reads of the function's
     * locals is read here already, as far as their loans go. */
    if (kind == IRON_FLOW_CLOSURE_SPAWN && !c->infer && iron_flow_final(f)) {
        TaskReads x = { f, state, n };
        Iron_Visitor v = { &x, task_reads_visit, NULL };
        iron_ast_walk(((Iron_SpawnStmt *)n)->body, &v);
    }
    /* A lambda written as an argument runs during the call. Any other
     * closure runs at a time this pass does not follow: its body is
     * analyzed on its own, knowing nothing of what it captured. */
    if (kind == IRON_FLOW_CLOSURE_LAMBDA) {
        int action = hmget(c->arg_lambdas, (const Iron_Node *)n);
        /* What a `defer` of the lambda does to the value it returns is read
         * in a run of its own where the run in place has no row for it. */
        if (action && !c->infer && (action == LAMBDA_AT_CALL || outer_returns(f)) &&
            hmgeti(c->queued, (const Iron_Node *)n) < 0) {
            bool defers = false;
            Iron_Visitor dv = { &defers, defer_visit, NULL };
            iron_ast_walk(n, &dv);
            if (defers) {
                hmput(c->queued, (const Iron_Node *)n, 1);
                arrput(c->pending, n);
            }
        }
        if (action == LAMBDA_INLINE) return IRON_FLOW_CLOSURE_INLINE;
        if (action == LAMBDA_AT_CALL) return IRON_FLOW_CLOSURE_SKIP;
    }
    if (hmgeti(c->queued, (const Iron_Node *)n) < 0) {
        hmput(c->queued, (const Iron_Node *)n, 1);
        arrput(c->pending, n);
    }
    return IRON_FLOW_CLOSURE_SKIP;
}

/* ── The scan before the analysis ────────────────────────────────────────── */

static void *zeroed(Iron_Arena *arena, size_t size, size_t align);

static void add_column(Loans *c, int idx) {
    if (idx < 0 || c->col_of[idx] >= 0) return;
    c->col_of[idx] = (int)arrlen(c->col_owner);
    arrput(c->col_owner, idx);
    arrput(c->col_slot, -1);
    arrput(c->col_addr, 0);
}

/* A column for what a parameter stands for in the caller. */
static int param_column(Loans *c, int owner, int slot, bool own_storage) {
    int col = (int)arrlen(c->col_owner);
    arrput(c->col_owner, owner);
    arrput(c->col_slot, slot);
    arrput(c->col_addr, own_storage ? 1 : 0);
    return col;
}

static void own_flag(Loans *c, bool *flag) {
    if (*flag) return;
    *flag = true;
    c->own_changed = true;
}

/* Does the function touch any global at all, named or not, guarded or not? */
static bool touches_globals(const Iron_BorrowSummary *s) {
    return s->reads_globals || s->writes_globals || s->read_global_count ||
           s->written_global_count || s->touches_guarded;
}

/* A value nothing can be written through: a number, a `Bool`, a `String`. */
static bool global_value_is_plain(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL ||
                 t->kind == IRON_TYPE_STRING);
}

/* The function reads (or writes) the global `ident` names. */
static void own_global(Loans *c, const Iron_Node *ident, bool write) {
    const Iron_Symbol *sym = ((const Iron_Ident *)ident)->resolved_sym;
    if (iron_borrow_global_is_guarded(sym->decl_node, sym->name)) own_flag(c, &c->own->touches_guarded);
    if (iron_borrow_summary_add_global(c->own, sym->decl_node, sym->name, write, c->root,
                                       c->keep))
        c->own_changed = true;
}

/* A field of what parameter `slot` is rooted at is assigned. The object an
 * `init` builds is new: nobody else can see it yet. */
static void own_writes(Loans *c, int slot) {
    Iron_BorrowParamSummary *p = own_param(c, slot);
    if (!p || p->writes) return;
    if (slot == 0 && c->own->has_self && c->root->kind == IRON_NODE_METHOD_DECL &&
        ((const Iron_MethodDecl *)c->root)->is_init)
        return;
    p->writes = true;
    c->own_changed = true;
}

/* A list, a map or a set under what parameter `slot` is rooted at, or in
 * the global `ident` names, is changed where it is (#2435). */
static void own_changes(Loans *c, int slot) {
    Iron_BorrowParamSummary *p = own_param(c, slot);
    if (!p || p->changes) return;
    if (slot == 0 && c->own->has_self && c->root->kind == IRON_NODE_METHOD_DECL &&
        ((const Iron_MethodDecl *)c->root)->is_init)
        return;
    p->changes = true;
    c->own_changed = true;
}

static void own_changed_global(Loans *c, const Iron_Node *ident) {
    const Iron_Symbol *sym = ((const Iron_Ident *)ident)->resolved_sym;
    if (iron_borrow_global_is_guarded(sym->decl_node, sym->name)) own_flag(c, &c->own->touches_guarded);
    if (iron_borrow_summary_add_changed_global(c->own, sym->decl_node, sym->name, c->root, c->keep))
        c->own_changed = true;
}

/* The slot of the parameter whose caller-side storage `e` reaches into:
 * `self.items`, `p.x` for a pointer or `var` parameter. -1 when it is not
 * one; `shared` when the way goes through an `rc` handle or a global. */
static int root_slot_via(const Loans *c, const Iron_Node *e, bool *shared, bool lent) {
    *shared = false;
    if (e && e->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        e = ((const Iron_UnaryExpr *)e)->operand;
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX ||
                 (lent && iron_ast_get_lends(e)))) {
        const Iron_Node *obj = e->kind == IRON_NODE_FIELD_ACCESS
                                   ? ((const Iron_FieldAccess *)e)->object
                                   : e->kind == IRON_NODE_INDEX
                                         ? ((const Iron_IndexExpr *)e)->object
                                         : ((const Iron_MethodCallExpr *)e)->object;
        const Iron_Type *t = obj ? strip(expr_type(obj)) : NULL;
        if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC)) *shared = true;
        e = obj;
    }
    if (!e || e->kind != IRON_NODE_IDENT) return -1;
    if (is_global_var(c, e)) *shared = true;
    if (*shared) return -1;
    int row = binding_of(c, e);
    if (row < 0) return -1;
    if (c->slot_of_row[row] >= 0) return c->slot_of_row[row];
    if (c->pointee[row] >= 0) return c->param_slot[row];
    return -1;
}

static int root_slot(const Loans *c, const Iron_Node *e, bool *shared) {
    return root_slot_via(c, e, shared, false);
}

/* What `get` lends is a part of its collection (iron_ast_get_lends): a
 * callee that assigns or changes what it is given through one assigns or
 * changes the collection, as it does through `xs[i]` (#2410). Only what
 * the thread rule reads of a summary (`writes`, `changes`, the globals
 * written) is asked this way; the facts about pointers keep root_slot and
 * root_of. */
static int lent_root_slot(const Loans *c, const Iron_Node *e, bool *shared) {
    return root_slot_via(c, e, shared, true);
}

static const Iron_Node *lent_root_of(const Iron_Node *e) {
    while (e) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) e = ((const Iron_IndexExpr *)e)->object;
        else if (iron_ast_get_lends(e)) e = ((const Iron_MethodCallExpr *)e)->object;
        else break;
    }
    return e;
}

/* A place of interface type handed by reference to a callee whose result,
 * or another argument, may come to hold a pointer into its own storage:
 * that storage is the value the place holds (manual 6.4), which ends where
 * the place takes another one (#2124). The place gets a column for that
 * value; borrow_operands.c says which nodes end it. Nothing is inferred
 * from it: a summary speaks of the caller's place, and the caller reads
 * the same fact where it hands the place over. */
static int watch_column(Loans *c, int id) {
    if (id < 0) return -1;
    if (c->infer) {
        /* The caller watches the argument itself; what a summary has to say
         * is the way from it to another place, or a global. */
        Iron_BorrowInto in;
        if (!iron_payload_watch_named(c->watch, id, c->root, &in)) return -1;
    }
    while (id >= (int)arrlen(c->watch_col)) {
        arrput(c->watch_col, (int)arrlen(c->col_owner));
        arrput(c->col_owner, -1);
        arrput(c->col_slot, -1);
        arrput(c->col_addr, 0);
    }
    return c->watch_col[id];
}

static void watch_payload(Loans *c, const Iron_Node *x) {
    if (!x) return;
    const Iron_Node *place = x;
    if (place->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)place)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        place = ((const Iron_UnaryExpr *)place)->operand;
    const Iron_Type *t = place ? strip(expr_type(place)) : NULL;
    if (!t || t->kind != IRON_TYPE_INTERFACE) return;
    if (!c->watch) c->watch = iron_payload_watch_new(c->fn, c->summaries, c->arena);
    int col = watch_column(c, iron_payload_watch_place(c->watch, place));
    if (col >= 0) hmput(c->payload_at, x, col);
}

/* The argument of `call` that fills `slot` of its callee, or NULL. */
static const Iron_Node *slot_arg(const Callee *k, const Iron_Node *call, int slot, bool *by_ref) {
    if (k->ctor && slot == 0 && iron_borrow_summary_self_slot(k->s) == 0) return NULL;
    for (int a = IRON_LOAN_RECEIVER; a < 0 || call_arg(call, a); a++) {
        const Iron_Node *x = a >= 0 ? call_arg(call, a)
                           : call->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)call)->object
                                                                 : NULL;
        const Iron_Param *param;
        if (!x || arg_slot(k, a, &param) != slot) continue;
        *by_ref = a < 0 || param_by_ref(param);
        return x;
    }
    return NULL;
}

/* The pointers into the value of a place of interface type that the callee
 * of `call` makes and hands on (#2278): each place, named from the
 * arguments, gets its column, as one handed to the call itself does. */
static void watch_into(Loans *c, const Iron_Node *call, const Callee *k) {
    int first = (int)arrlen(c->into);
    for (int i = 0; i < k->s->into_count; i++) {
        const Iron_BorrowInto *in = &k->s->into[i];
        bool by_ref;
        const Iron_Node *arg = in->slot >= 0 ? slot_arg(k, call, in->slot, &by_ref) : NULL;
        if (!c->watch) c->watch = iron_payload_watch_new(c->fn, c->summaries, c->arena);
        int col = watch_column(c, iron_payload_watch_into(c->watch, in, arg));
        if (col < 0) continue;
        /* What an `init` leaves in `self` is in the value it makes. */
        struct IntoUse u = { call, in, k->ctor && in->to == 0 ? -1 : in->to, in->field, col,
                             in->to >= 0 && in->slot == in->to };
        arrput(c->into, u);
    }
    if ((int)arrlen(c->into) > first) hmput(c->into_at, call, first);
}

/* The locals a call hands over whose fields its callee says something of.
 * One that is handed over twice is left out: what the callee does by one
 * name is not in what it says of the other. */
static void own_calls(Loans *c, const Iron_Node *call, const Callee *k) {
    for (int a = IRON_LOAN_RECEIVER; a < 0 || call_arg(call, a); a++) {
        const Iron_Node *x = a >= 0 ? call_arg(call, a)
                           : call->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)call)->object
                                                                 : NULL;
        const Iron_Param *param;
        int slot = (x = own_place(x)) ? arg_slot(k, a, &param) : -1;
        int idx = slot >= 0 && slot < IRON_BORROW_SUMMARY_MAX_SLOTS && ((k->s->own_fields_known >> slot) & 1)
                      ? binding_of(c, x) : -1;
        if (idx < 0) continue;
        bool twice = false;
        for (int b = IRON_LOAN_RECEIVER; (b < 0 || call_arg(call, b)) && !twice; b++) {
            const Iron_Node *y = b >= 0 ? call_arg(call, b)
                               : call->kind == IRON_NODE_METHOD_CALL
                                     ? ((const Iron_MethodCallExpr *)call)->object : NULL;
            twice = b != a && y && (own_place(y) || !expr_type(y) || can_carry(expr_type(y), 0)) && binding_of(c, root_of(own_place(y) ? own_place(y) : y)) == idx;
        }
        struct OwnUse u = { x, { call, twice ? -1 : slot } };
        hmputs(c->own_call, u);
    }
}

/* Those the result of `call` holds. */
static void into_result(Loans *c, const Iron_Node *call, uint64_t *out) {
    ptrdiff_t at = c->into_at ? hmgeti(c->into_at, call) : -1;
    if (at < 0 || !can_carry(expr_type(call), 0)) return;
    for (int i = c->into_at[at].value; i < (int)arrlen(c->into) && c->into[i].call == call; i++)
        if (c->into[i].to < 0) set(out, c->into[i].col);
}

/* The first field of the place on the way from its root, or NULL. */
static const char *first_field(const Iron_Node *place) {
    if (place && place->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)place)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        place = ((const Iron_UnaryExpr *)place)->operand;
    const char *field = NULL;
    while (place && (place->kind == IRON_NODE_FIELD_ACCESS || place->kind == IRON_NODE_INDEX)) {
        field = place->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)place)->field : NULL;
        place = place->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)place)->object
                                                      : ((const Iron_IndexExpr *)place)->object;
    }
    return field;
}

/* `Book.mark` keeps a pointer into `self.sh` in `self.p`. */
static Via into_via(const Loans *c, const Callee *k, const Iron_BorrowInto *in) {
    char from[320], to[320];
    if (!iron_borrow_into_place(k->s, in, from, sizeof(from))) from[0] = '\0';
    snprintf(to, sizeof(to), "%s%s%s", k->s->params[in->to].name, in->field ? "." : "", in->field ? in->field : "");
    return (Via){ k->decl, (Iron_Span){0}, VIA_INTO, iron_arena_strdup(c->arena, from, strlen(from)),
                  iron_arena_strdup(c->arena, to, strlen(to)) };
}

static int watched_at(const Loans *c, int col) {
    for (int i = 0; i < (int)arrlen(c->watch_col); i++)
        if (c->watch_col[i] == col) return i;
    return -1;
}

/* The callee `k` leaves the pointer `u` in the field `field` of `row`
 * (`fr`: its own row, or -1), or in one not known. */
static void into_field(Loans *c, Iron_Flow *f, void *state, const Callee *k, const struct IntoUse *u,
                       int row, int fr, const char *field) {
    /* (Stored, and taken out again before it returned.) */
    const Iron_BorrowOwnField *left = fr >= 0 ? own_field(k->s, u->to, field) : NULL;
    if (fr >= 0 && ((k->s->own_fields_known >> u->to) & 1) && (!left || !left->stores)) return;
    uint64_t *kept = scratch(c);
    if (!kept) return;
    set(kept, u->col);
    if (fr >= 0) or_into(c, row_loans_mut(c, state, fr), kept);
    or_into(c, row_loans_mut(c, state, row), kept);
    c->store_field = field;
    note_store(c, f, state, row, kept, u->call->span);
    c->store_field = NULL;
    /* (The call may have said already that it keeps the argument.) */
    if (c->via[row].callee != k->decl) c->via[row] = into_via(c, k, u->in);
    if (fr >= 0) c->via[fr] = c->via[row];
    if (!left || !(u->own ? left_stale(left, u->in->depth ? u->in->steps[0] : NULL) : left->outlives)) return;
    /* The callee replaced the value after it stored the pointer. */
    c->ending_by = (Via){ k->decl, (Iron_Span){0}, IRON_BORROW_FACT_COUNT, NULL, NULL };
    c->ending_payload = IRON_PAYLOAD_CALLEE;
    const char *text = iron_payload_watch_text(c->watch, watched_at(c, u->col));
    end_in_row(c, state, fr, u->col, u->call->span, IRON_LOAN_END_PAYLOAD, text);
    end_in_row(c, state, row, u->col, u->call->span, IRON_LOAN_END_PAYLOAD, text);
    c->ending_payload = 0;
    c->ending_by.callee = NULL;
}

/* And those it leaves in an argument. */
static void into_stores(Loans *c, Iron_Flow *f, void *state, const Iron_Node *call) {
    ptrdiff_t at = c->into_at ? hmgeti(c->into_at, call) : -1;
    if (at < 0) return;
    Callee k = callee_of(c, call);
    if (!k.decl || !k.s) return;
    for (int i = c->into_at[at].value; i < (int)arrlen(c->into) && c->into[i].call == call; i++) {
        const struct IntoUse *u = &c->into[i];
        if (u->to < 0) continue;
        bool by_ref = false;
        const Iron_Node *y = slot_arg(&k, call, u->to, &by_ref);
        ArgSets dst;
        if (!y || !arg_sets(c, state, y, by_ref, &dst, 0)) continue;
        const Iron_Node *dest = y->kind == IRON_NODE_UNARY &&
                                ((const Iron_UnaryExpr *)y)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS
                                    ? ((const Iron_UnaryExpr *)y)->operand : y;
        for (int r = 0; r < dst.row_count; r++) {
            int row = dst.rows[r];
            bool whole = dest->kind == IRON_NODE_IDENT;
            const char *field = whole ? u->field : first_field(dest);
            int fr = binding_of(c, root_of(dest)) == row ? frow_of(c, row, field) : -1;
            /* A pointer the object keeps into a value of its own: followed
             * where each field has a row, so that a method that does not
             * read it is no use of it. */
            if (u->own && !c->infer && fr < 0) {
                /* (Stored through a view: in one of its lists.) */
                bool rows_of = whole && !field && row < c->n && c->frow_first && c->frow_first[row] >= 0;
                for (int o = rows_of ? c->frow_first[row] : c->rows;
                     o < c->rows && c->frows[o - c->frow_base].owner == row; o++) {
                    const Iron_Type *t = strip(c->frows[o - c->frow_base].type);
                    if (!t || t->kind == IRON_TYPE_INTERFACE) continue;
                    if (!test(row_loans(c, state, o), u->col)) set(row_loans_mut(c, state, o), u->col);
                    c->via[o] = into_via(c, &k, u->in);
                }
                continue;
            }
            into_field(c, f, state, &k, u, row, fr, field);
            if (c->infer) continue;
            const Iron_BorrowOwnField *from = whole && fr >= 0 ? own_field(k.s, u->to, field) : NULL;
            if (!from || !from->shares) continue;
            /* `self.p2 = self.p`: and what takes it from there has it. */
            for (int o = c->frow_first[row]; o < c->rows && c->frows[o - c->frow_base].owner == row; o++) {
                const Iron_BorrowOwnField *to = own_field(k.s, u->to, c->frows[o - c->frow_base].field);
                if (o != fr && to && to->takes) into_field(c, f, state, &k, u, row, o, to->name);
            }
            for (int b = IRON_LOAN_RECEIVER; b < 0 || call_arg(call, b); b++) {
                const Iron_Node *other = own_place(call_operand(call, b));
                int idx = other ? binding_of(c, other) : -1, to_slot;
                if (idx < 0 || idx == row || !own_fields_of(c, idx, other, &to_slot)) continue;
                struct IntoUse there = *u;
                there.to = to_slot;
                there.own = u->in->slot == to_slot;
                for (int o = c->frow_first[idx]; o < c->rows && c->frows[o - c->frow_base].owner == idx; o++) {
                    const Iron_BorrowOwnField *to = own_field(k.s, to_slot, c->frows[o - c->frow_base].field);
                    if (to && to->takes) into_field(c, f, state, &k, &there, idx, o, to->name);
                }
            }
        }
    }
    agree_fields(c, state);
}

typedef struct { Loans *c; void *state; } PayloadEnds;

static void payload_ended(void *ctx, const Iron_PayloadEnd *e) {
    PayloadEnds *x = ctx;
    Loans *c = x->c;
    if (e->place < 0 || e->place >= (int)arrlen(c->watch_col)) return;
    agree_fields(c, x->state);
    c->ending_by = (Via){ e->callee, e->cause, IRON_BORROW_FACT_COUNT, NULL, NULL };
    c->ending_payload = (int)e->kind;
    c->ending_other = e->other;
    c->ending_around = e->around;
    end_named_origin(c, x->state, c->watch_col[e->place], e->at ? e->at->span : (Iron_Span){0},
                     IRON_LOAN_END_PAYLOAD, iron_payload_watch_text(c->watch, e->place));
    c->ending_payload = 0;
    c->ending_other = c->ending_around = false;
    c->ending_by.callee = NULL;
}

/* A lambda written as an argument whose body the flow reads in place. */
static bool payload_lambda_followed(void *ctx, const Iron_Node *lambda) {
    PayloadEnds *x = ctx;
    return x->c->arg_lambdas && hmgeti(x->c->arg_lambdas, lambda) >= 0 &&
           hmget(x->c->arg_lambdas, lambda) == LAMBDA_INLINE;
}

/* The operands of an operation that takes more than one, in the order
 * they are evaluated. */
static int payload_operands(const Iron_Node *e, const Iron_Node **out, int max) {
    Iron_Node **list = NULL;
    int count = 0, n = 0;
    switch ((int)e->kind) {
        case IRON_NODE_CALL: {
            /* A function value that is called is held while its arguments
             * are evaluated: `g(bump(sh))`. */
            const Iron_Node *callee = ((const Iron_CallExpr *)e)->callee;
            if (callee && callee->kind != IRON_NODE_IDENT) out[n++] = callee;
            else if (callee && iron_flow_ident_binding(callee).decl) out[n++] = callee;
            list = ((const Iron_CallExpr *)e)->args;
            count = ((const Iron_CallExpr *)e)->arg_count;
            break;
        }
        case IRON_NODE_INDEX:
            if (((const Iron_IndexExpr *)e)->object) out[n++] = ((const Iron_IndexExpr *)e)->object;
            if (((const Iron_IndexExpr *)e)->index) out[n++] = ((const Iron_IndexExpr *)e)->index;
            break;
        case IRON_NODE_METHOD_CALL:
            if (((const Iron_MethodCallExpr *)e)->object) out[n++] = ((const Iron_MethodCallExpr *)e)->object;
            list = ((const Iron_MethodCallExpr *)e)->args;
            count = ((const Iron_MethodCallExpr *)e)->arg_count;
            break;
        case IRON_NODE_CONSTRUCT:
            list = ((const Iron_ConstructExpr *)e)->args;
            count = ((const Iron_ConstructExpr *)e)->arg_count;
            break;
        case IRON_NODE_ENUM_CONSTRUCT:
            list = ((const Iron_EnumConstruct *)e)->args;
            count = ((const Iron_EnumConstruct *)e)->arg_count;
            break;
        case IRON_NODE_ARRAY_LIT:
            list = ((const Iron_ArrayLit *)e)->elements;
            count = ((const Iron_ArrayLit *)e)->element_count;
            break;
        case IRON_NODE_INTERP_STRING:
            list = ((const Iron_InterpString *)e)->parts;
            count = ((const Iron_InterpString *)e)->part_count;
            break;
        case IRON_NODE_BINARY:
            if (((const Iron_BinaryExpr *)e)->left) out[n++] = ((const Iron_BinaryExpr *)e)->left;
            if (((const Iron_BinaryExpr *)e)->right) out[n++] = ((const Iron_BinaryExpr *)e)->right;
            break;
        default:
            break;
    }
    for (int i = 0; i < count && n < max; i++)
        if (list[i]) out[n++] = list[i];
    return n;
}

typedef struct {
    Loans           *c;
    const uint64_t  *held;       /* the columns an earlier operand carries */
    Iron_PayloadEnd  end;
    bool             found;
} OperandEnds;

static void operand_ended(void *ctx, const Iron_PayloadEnd *e) {
    OperandEnds *x = ctx;
    if (x->found || e->place < 0 || e->place >= (int)arrlen(x->c->watch_col)) return;
    if (!test(x->held, x->c->watch_col[e->place])) return;
    x->end = *e;
    x->found = true;
}

static bool operand_lambda_followed(void *ctx, const Iron_Node *lambda) {
    (void)ctx;
    (void)lambda;
    return true;   /* the walk below reads every node, a lambda's body too */
}

static bool operand_ends_visit(Iron_Visitor *v, Iron_Node *n) {
    OperandEnds *x = v->ctx;
    if (!x->found)
        iron_payload_watch_node(x->c->watch, n, operand_lambda_followed, operand_ended, x);
    return !x->found;
}

/* An operand of the operation `e` that carries a pointer into the value of
 * an interface place, and a later operand, or the operation itself, that
 * gives the place another value: the pointer is used by the operation
 * after the value it points into is gone (#2124). The operand is no
 * binding, so nothing else follows it:
 *
 *     show(sh.cell(), bump(sh))      bump assigns its `var` parameter
 */
/* Is a value of this type read where it is when it is an operand, and not
 * copied: a list, a map, or an object, a tuple or an enum that owns one. A
 * number, a string and an object of plain fields are copied where they
 * are read. */
static bool read_in_place(const Iron_Type *t, int depth) {
    t = strip(t);
    if (!t) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_ARRAY: return true;
        case IRON_TYPE_ENUM:  return !t->enu.decl || t->enu.decl->has_payloads;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (read_in_place(t->tuple.elem_types[i], depth)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            /* A built-in collection: `Map[K, V]`. */
            if (t->object.elem || t->object.elem2) return true;
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return false;
            if (depth >= 6) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Node *fn = od->fields[i];
                if (!fn || fn->kind != IRON_NODE_FIELD) continue;
                const Iron_Field *fd = (const Iron_Field *)fn;
                const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
                if (!ft && fd->type_ann) return true;   /* not resolved: assume it is */
                if (read_in_place(ft, depth + 1)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* The pointer a value read as an operand is behind, when the value is read
 * where it is while later operands run: `a.marks`, `a.sub` with a list in
 * it, as an argument or as the receiver of a method. A number, a string
 * and an object of plain fields are copied (a method of such an object is
 * `readonly`, a pointer being read-only, and runs on the copy). */
static const Iron_Node *place_behind_pointer(const Iron_Node *op) {
    if (op && op->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)op)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        op = ((const Iron_UnaryExpr *)op)->operand;
    if (!op) return NULL;
    const Iron_Type *t = strip(expr_type(op));
    if (!t) return NULL;
    if (!read_in_place(t, 0)) return NULL;
    for (const Iron_Node *e = op; e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX);) {
        const Iron_Node *obj = e->kind == IRON_NODE_FIELD_ACCESS
                                   ? ((const Iron_FieldAccess *)e)->object
                                   : ((const Iron_IndexExpr *)e)->object;
        const Iron_Type *ot = obj ? strip(expr_type(obj)) : NULL;
        if (ot && ot->kind == IRON_TYPE_PTR) return obj;
        e = obj;
    }
    return NULL;
}

/* Can the operand carry a pointer? By its type, and for an array literal
 * or an enum construction written as the operand (the type of the literal
 * is the one its context gives it, which is not on the node) by what its
 * elements are. */
static bool operand_carries(const Iron_Node *op, int depth) {
    if (!op || depth > 8) return false;
    if (can_carry(expr_type(op), 0)) return true;
    if (op->kind == IRON_NODE_ARRAY_LIT) {
        const Iron_ArrayLit *a = (const Iron_ArrayLit *)op;
        for (int i = 0; i < a->element_count; i++)
            if (operand_carries(a->elements[i], depth + 1)) return true;
    } else if (op->kind == IRON_NODE_ENUM_CONSTRUCT) {
        const Iron_EnumConstruct *ec = (const Iron_EnumConstruct *)op;
        for (int i = 0; i < ec->arg_count; i++)
            if (operand_carries(ec->args[i], depth + 1)) return true;
    }
    return false;
}

static bool operand_reads_pointer(const Iron_Node *op) {
    return operand_carries(op, 0) || place_behind_pointer(op);
}

/* What the operand `op` holds of the values of interface places while
 * what follows it runs: the pointers it carries, and for a value read
 * through a pointer where it is (`a.marks`, `sh.cell().sub`: not copied)
 * what that pointer carries. False when it holds none. */
static bool operand_holds_payload(Loans *c, void *state, const Iron_Node *op, uint64_t *held) {
    const Iron_Node *place = own_place(op);
    int own = place ? binding_of(c, place) : -1, slot;
    const Iron_BorrowSummary *s = own_fields_of(c, own, place, &slot);
    if (s) {
        /* The callee reads the pointers of the fields it says it does,
         * those it reads after a change of the object. */
        for (int r = c->frow_first[own]; r < c->rows && c->frows[r - c->frow_base].owner == own; r++) {
            const Iron_BorrowOwnField *f = own_field(s, slot, c->frows[r - c->frow_base].field);
            if (!f || !f->reads) continue;
            if (f->late) or_into(c, held, row_loans(c, state, r));
            /* (`late` is said of changes of the object itself.) */
            for (int i = 0; i < (int)arrlen(c->watch_col); i++)
                if (test(row_loans(c, state, r), c->watch_col[i]) && !watched_inside(c, i, own))
                    set(held, c->watch_col[i]);
        }
        /* What came with a value given to the local whole is in no field. */
        for (int i = 0; i < (int)arrlen(c->watch_col); i++) {
            bool in_field = false;
            if (!test(row_loans(c, state, own), c->watch_col[i])) continue;
            for (int r = c->frow_first[own]; r < c->rows && c->frows[r - c->frow_base].owner == own; r++)
                in_field = in_field || test(row_loans(c, state, r), c->watch_col[i]);
            if (!in_field) set(held, c->watch_col[i]);
        }
    } else if (operand_carries(op, 0)) {
        loans_of(c, state, op, held, 0);
    } else if (place_behind_pointer(op)) {
        loans_of(c, state, place_behind_pointer(op), held, 0);
    } else {
        return false;
    }
    for (int k = 0; k < (int)arrlen(c->watch_col); k++)
        if (test(held, c->watch_col[k])) return true;
    return false;
}

static void report_stale_operand(Loans *c, const Iron_Node *op, const Iron_PayloadEnd *end,
                                 Iron_Span fallback, const char *user, const char *who) {
    if (hmgeti(c->stale_operands, op) >= 0) return;
    hmput(c->stale_operands, op, 1);
    const char *o = iron_payload_watch_text(c->watch, end->place);
    const char *callee = end->callee ? decl_name(c, end->callee) : NULL;
    bool made = op->kind == IRON_NODE_CALL || op->kind == IRON_NODE_METHOD_CALL;
    char msg[400], label[200];
    snprintf(msg, sizeof(msg),
             "%s points into the value of `%s`, which %s%s%s may replace before %s uses it",
             made ? "the pointer made here" : "what is read here", o, callee ? "`" : "",
             callee ? callee : who,
             callee ? "`" : "", user);
    snprintf(label, sizeof(label), "`%s` may be assigned here", o);
    emit(c, op->span, msg, NULL, end->at ? end->at->span : fallback, label,
         "bind the pointer after the change, or bind a copy of what it points to before it");
}

/* A binding, or a part of one, that held the pointer when it was read as
 * the operand `read` (or as a part of the array or the enum value that is
 * built there, or as an argument of a call or a construction there whose
 * result takes it) and has lost the value since: its row, or -1. */
static int bound_stale_read(Loans *c, void *state, const Iron_Node *read, int depth) {
    if (!read || depth > 8) return -1;
    const Iron_Node *operand = read;   /* as written: `&p.sub` is a pointer */
    if (read->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)read)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS &&
        ((const Iron_UnaryExpr *)read)->operand)
        read = ((const Iron_UnaryExpr *)read)->operand;
    Iron_Node **parts = NULL;
    int part_count = 0;
    if (read->kind == IRON_NODE_ARRAY_LIT) {
        parts = ((const Iron_ArrayLit *)read)->elements;
        part_count = ((const Iron_ArrayLit *)read)->element_count;
    } else if (read->kind == IRON_NODE_ENUM_CONSTRUCT) {
        parts = ((const Iron_EnumConstruct *)read)->args;
        part_count = ((const Iron_EnumConstruct *)read)->arg_count;
    } else if (read->kind == IRON_NODE_CALL || read->kind == IRON_NODE_METHOD_CALL ||
               read->kind == IRON_NODE_CONSTRUCT) {
        /* What the result of a call or a construction takes from its
         * arguments (`Wrap(p, 1)`, `same(p)`), it took before the later
         * operand ran. */
        if (!can_carry(expr_type(read), 0)) return -1;
        if (read->kind == IRON_NODE_METHOD_CALL &&
            call_effect(c, read, IRON_LOAN_RECEIVER).to_result) {
            int row = bound_stale_read(c, state, ((const Iron_MethodCallExpr *)read)->object, depth + 1);
            if (row >= 0) return row;
        }
        for (int i = 0; call_arg(read, i); i++) {
            if (!call_effect(c, read, i).to_result) continue;
            int row = bound_stale_read(c, state, call_arg(read, i), depth + 1);
            if (row >= 0) return row;
        }
        return -1;
    }
    for (int i = 0; i < part_count; i++) {
        int row = bound_stale_read(c, state, parts[i], depth + 1);
        if (row >= 0) return row;
    }
    if (parts) return -1;
    bool through, aggregates;
    int row = place_root(c, read, &through, &aggregates);
    if (row >= 0) row = projected_row(c, read, row);
    if (row >= 0 && row < c->rows && c->dangle[row].why == IRON_LOAN_END_PAYLOAD &&
        (test(dang_some(c, state), row) || test(dang_all(c, state), row)) &&
        (operand_reads_pointer(operand) || operand_reads_pointer(read)))
        return row;
    return -1;
}

static void stale_operands(Loans *c, Iron_Flow *f, void *state, Iron_Node *e) {
    if (!c->watch || c->infer || !iron_flow_final(f)) return;
    /* The list a `for` loop goes through is read in every turn. */
    ptrdiff_t loop = c->for_iterable ? hmgeti(c->for_iterable, (const Iron_Node *)e) : -1;
    if (loop >= 0) {
        const Iron_ForStmt *fs = (const Iron_ForStmt *)c->for_iterable[loop].value;
        uint64_t *held = scratch(c);
        if (!held) return;
        if (fs->body && operand_holds_payload(c, state, e, held)) {
            OperandEnds x = { c, held, { 0 }, false };
            Iron_Visitor v = { &x, operand_ends_visit, NULL };
            iron_ast_walk(fs->body, &v);
            if (x.found) report_stale_operand(c, e, &x.end, e->span, "a later turn of the loop", "the body of the loop");
        }
    }
    const Iron_Node *ops[64];
    int count = payload_operands(e, ops, 64);
    bool call = e->kind == IRON_NODE_CALL || e->kind == IRON_NODE_METHOD_CALL ||
                e->kind == IRON_NODE_CONSTRUCT;
    if (count < 2 && !(call && count == 1)) return;
    for (int i = 0; i < count; i++) {
        /* A binding that held the pointer when it was read as this
         * operand, and lost the value while a later operand ran (the
         * operands are behind us here): the operation uses it after. */
        int row = bound_stale_read(c, state, ops[i], 0);
        /* (An object whose callee says which fields it reads is looked at
         * field by field.) */
        if (row >= 0 && own_place(ops[i]) &&
            stale_fields_unread(c, state, binding_of(c, own_place(ops[i])), own_place(ops[i])))
            row = -1;
        if (row >= 0) {
            for (int j = i + 1; j < count; j++) {
                if (!span_within(c->dangle[row].where, ops[j]->span)) continue;
                report_use(c, state, row, ops[i]->span, false);
                break;
            }
            continue;
        }
        uint64_t *held = scratch(c);
        if (!held) return;
        if (!operand_holds_payload(c, state, ops[i], held)) continue;
        OperandEnds x = { c, held, { 0 }, false };
        Iron_Visitor v = { &x, operand_ends_visit, NULL };
        for (int j = i + 1; j < count && !x.found; j++) iron_ast_walk((Iron_Node *)ops[j], &v);
        /* A lambda written as an earlier operand runs, if it does, while
         * the operation holds the pointer: `run_then_show(func() { sh =
         * mk(3) }, sh.cell())`. */
        bool earlier = false;
        for (int j = 0; j < i && call && !x.found; j++)
            if (ops[j]->kind == IRON_NODE_LAMBDA && ((const Iron_LambdaExpr *)ops[j])->body) {
                iron_ast_walk(((const Iron_LambdaExpr *)ops[j])->body, &v);
                earlier = x.found;
            }
        if (earlier) {
            report_stale_operand(c, ops[i], &x.end, e->span, "the operation", "a function written at the call");
            continue;
        }
        /* The operation's own callee, while it holds the pointer. */
        if (!x.found && call)
            iron_payload_watch_node(c->watch, e, operand_lambda_followed, operand_ended, &x);
        if (x.found) report_stale_operand(c, ops[i], &x.end, e->span, "the operation", "a later operand");
    }
}

/* The values of interface places that the node `n` ends. */
static void end_payloads(Loans *c, void *state, Iron_Node *n) {
    /* (What a summary says is of a pointer that is still good: one that is
     * not is reported where the function itself is checked.) */
    if (!c->watch || c->infer) return;
    PayloadEnds x = { c, state };
    iron_payload_watch_node(c->watch, n, payload_lambda_followed, payload_ended, &x);
}

/* `e.take()` of the local `decl`. */
static bool takes(const Iron_Node *e, const Iron_Node *decl) {
    if (!e || e->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    return mc->method && strcmp(mc->method, "take") == 0 && mc->arg_count == 0 &&
           mc->object && mc->object->kind == IRON_NODE_IDENT &&
           iron_flow_ident_binding(mc->object).decl == decl;
}

/* The value `e` is, or is made of, what the local `decl` held. */
static bool made_of_taken(const Iron_Node *e, const Iron_Node *decl) {
    if (!e) return false;
    if (e->kind == IRON_NODE_ARRAY_LIT) {
        const Iron_ArrayLit *al = (const Iron_ArrayLit *)e;
        for (int i = 0; i < al->element_count; i++)
            if (takes(al->elements[i], decl)) return true;
        return false;
    }
    return takes(e, decl);
}

/* The statement `st` leaves nothing in the local `decl`: the object is
 * freed (and its `drop` block has run there), leaked, or moved into a place
 * that is read by its own type. */
static bool gives_away(const Iron_Node *st, const Iron_Node *decl) {
    const Iron_Node *x = NULL;
    switch ((int)st->kind) {
        case IRON_NODE_FREE: x = ((const Iron_FreeStmt *)st)->expr; break;
        case IRON_NODE_LEAK: x = ((const Iron_LeakStmt *)st)->expr; break;
        case IRON_NODE_ASSIGN:
            return ((const Iron_AssignStmt *)st)->op == IRON_TOK_ASSIGN &&
                   made_of_taken(((const Iron_AssignStmt *)st)->value, decl);
        case IRON_NODE_VAL_DECL: return made_of_taken(((const Iron_ValDecl *)st)->init, decl);
        case IRON_NODE_VAR_DECL: return made_of_taken(((const Iron_VarDecl *)st)->init, decl);
        case IRON_NODE_METHOD_CALL: {
            /* `xs.push(e.take())` */
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)st;
            const Iron_Type *t = mc->object ? strip(expr_type(mc->object)) : NULL;
            return t && t->kind == IRON_TYPE_ARRAY && mc->method && strcmp(mc->method, "push") == 0 &&
                   mc->arg_count == 1 && takes(mc->args[0], decl);
        }
        default: return false;
    }
    return x && x->kind == IRON_NODE_IDENT && iron_flow_ident_binding(x).decl == decl;
}

static bool try_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = v->ctx;
    if (n->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_TRY)
        *found = true;
    return !*found;
}

/* Is the `val` `decl` surely empty where its block `scope` is left this
 * way? Only what the block itself does, in a statement of its own before
 * the one that leaves it, is counted: that ran on every path. */
static bool surely_empty(const Loans *c, const Iron_Node *scope, const Iron_Node *decl,
                         Iron_FlowExitKind kind) {
    if (decl->kind != IRON_NODE_VAL_DECL) return false;
    const Iron_Node *init = ((const Iron_ValDecl *)decl)->init;
    if (init && (init->kind == IRON_NODE_NULL_LIT ||
                 (init->kind == IRON_NODE_ARRAY_LIT && !((const Iron_ArrayLit *)init)->size &&
                  ((const Iron_ArrayLit *)init)->element_count == 0)))
        return true;
    if (scope->kind != IRON_NODE_BLOCK || c->inside_known_lambda) return false;
    const Iron_Block *b = (const Iron_Block *)scope;
    int end = b->stmt_count;
    if (kind == IRON_FLOW_EXIT_RETURN) {
        /* (A `try` leaves the block from a place that is not known here.) */
        bool tries = false;
        Iron_Visitor v = { &tries, try_visit, NULL };
        iron_ast_walk((Iron_Node *)scope, &v);
        if (tries || !c->cur_return || !inside(c->cur_return, scope)) return false;
        if (made_of_taken(((const Iron_ReturnStmt *)c->cur_return)->value, decl)) return true;
        for (end = 0; end < b->stmt_count && !inside(c->cur_return, b->stmts[end]);) end++;
    } else if (kind != IRON_FLOW_EXIT_FALL) {
        return false;
    }
    bool seen = false;
    for (int i = 0; i < end; i++) {
        if (b->stmts[i] == decl) seen = true;
        else if (seen && gives_away(b->stmts[i], decl)) return true;
    }
    return false;
}

/* The block `scope` of the local `decl` ends, and its `drop` block runs. */
static void end_dropped(Loans *c, void *state, const Iron_Node *scope, const Iron_Node *decl,
                        Iron_FlowExitKind kind) {
    if (!c->watch || c->infer || decl == c->root || surely_empty(c, scope, decl, kind)) return;
    PayloadEnds x = { c, state };
    iron_payload_watch_dropped(c->watch, decl, payload_ended, &x);
}

static bool is_structural(const char *method) {
    static const char *const names[] = { "push", "insert", "remove", "pop", "clear", "take", NULL };
    for (int i = 0; method && names[i]; i++)
        if (strcmp(method, names[i]) == 0) return true;
    return false;
}

static bool is_growable_list(const Iron_Type *t) {
    t = strip(t);
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0;
}

/* A shared list (reached through an `rc` handle or a global) of this
 * element type may be structurally changed. */
static void shared_change(Loans *c, const Iron_Type *list) {
    list = strip(list);
    if (!c->own || !list || list->kind != IRON_TYPE_ARRAY || !list->array.elem) return;
    const char *name = iron_type_to_string(list->array.elem, c->arena);
    if (name && iron_borrow_summary_add_shared(c->own, name, c->keep)) c->own_changed = true;
}

/* The value at the place `recv` is changed by a method that no body shows.
 * What `get` lends is a part of its collection. A handle names the object
 * it shares: that of a global is changed with the global, that of another
 * name is followed by borrow_handles.c. */
static void lent_change(Loans *c, const Iron_Node *recv) {
    bool shared;
    const Iron_Type *t = strip(expr_type(recv));
    bool handle = t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
    int slot = handle ? -1 : lent_root_slot(c, recv, &shared);
    if (slot >= 0) own_changes(c, slot);
    else if (is_global_var(c, lent_root_of(recv))) own_changed_global(c, lent_root_of(recv));
}

/* A method of the library hands a part of `self` to native code, which may
 * change the state it names (#2446). */
static void native_change(Loans *c, const Iron_Node *callee, const Iron_Node *recv,
                          Iron_Node **args, int argc) {
    if (!iron_native_call_changes_self(c->summaries, c->root, callee)) return;
    int self = iron_borrow_summary_self_slot(c->own);
    for (int i = -1; i < argc; i++) {
        bool shared;
        const Iron_Node *x = i < 0 ? recv : args[i];
        if (x && self >= 0 && lent_root_slot(c, x, &shared) == self) own_changes(c, self);
    }
}

/* A call seen before the analysis: the columns its summary needs, and, for
 * a summary being inferred, what follows from the callee's without
 * following any value. */
static void scan_call(Loans *c, Iron_Node *n) {
    Iron_Node **args;
    int argc;
    const Iron_Node *recv = NULL;
    if (n->kind == IRON_NODE_CALL) {
        args = ((Iron_CallExpr *)n)->args;
        argc = ((Iron_CallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)n)->args;
        argc = ((const Iron_ConstructExpr *)n)->arg_count;
    } else {
        Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
        recv = mc->object;
        args = mc->args;
        argc = mc->arg_count;
        if (c->infer && recv) {
            bool shared;
            if (is_growable_list(expr_type(recv)) && is_structural(mc->method)) {
                int slot = root_slot(c, recv, &shared);
                if (slot >= 0) {
                    fact(c, slot, IRON_BORROW_FACT_RESTRUCTURES, -1, false, n->span);
                } else if (shared) {
                    shared_change(c, expr_type(recv));
                    c->stores_global = true;
                    if (is_global_var(c, root_of(recv))) own_global(c, root_of(recv), true);
                }
                if (slot < 0 && !shared) lent_change(c, recv);
            } else if (iron_builtin_receiver_use(expr_type(recv), mc->method) == IRON_RECEIVER_CHANGED) {
                /* A list, a map, a set or a StringBuilder changed where it
                 * is: for the thread rule a write of what holds it (a
                 * parameter's object, a global), as an assignment of one of
                 * its fields is (#2435, #2586). A fact of its own: the
                 * rules about pointers read what moves from their own
                 * lists. */
                lent_change(c, recv);
                /* `set`, `set_unchecked` and `put` keep what they are
                 * given, in a place that outlives the call (#2782): the
                 * flow says what that is. A StringBuilder keeps bytes. */
                const Iron_Type *t = strip(expr_type(recv));
                if (t && t->kind != IRON_TYPE_RC && t->kind != IRON_TYPE_WEAK_RC && !mc->intrinsic &&
                    root_slot(c, recv, &shared) < 0 && shared)
                    c->stores_global = true;
            } else if (is_arena_type(expr_type(recv)) && mc->method &&
                       strcmp(mc->method, "reset") == 0) {
                int slot = root_slot(c, recv, &shared);
                if (slot >= 0) fact(c, slot, IRON_BORROW_FACT_RESETS, -1, false, n->span);
            }
        }
    }
    Callee k = callee_of(c, n);
    if (k.decl && k.s && k.s->into_count) watch_into(c, n, &k);
    if (!c->infer && k.decl && k.s && k.s->own_fields_known) own_calls(c, n, &k);
    /* A function value nothing shows the function of, run here or handed
     * to what runs it (#1763): whoever calls this function makes the call. */
    if (c->infer && c->own && !c->own->unfollowed_call &&
        iron_borrow_call_unfollowed(c->summaries, n, c->root, NULL) &&
        iron_borrow_summary_set_unfollowed(c->own, c->root, false, c->keep))
        c->own_changed = true;
    if (c->infer && c->own && !c->own->unfollowed_field &&
        iron_borrow_call_unfollowed_field(c->summaries, n, c->root, c->root, NULL) &&
        iron_borrow_summary_set_unfollowed(c->own, c->root, true, c->keep))
        c->own_changed = true;
    if (c->infer && c->own && !c->own->runs_unknown &&
        iron_borrow_call_runs_unknown(c->summaries, n, c->root))
        own_flag(c, &c->own->runs_unknown);
    if (c->infer && c->own && !c->own->runs_any && iron_borrow_call_runs_any(c->summaries, n, c->root))
        own_flag(c, &c->own->runs_any);
    bool field_call = !c->infer && !k.decl && iron_borrow_field_call(c->summaries, n);
    if (!c->infer && ((k.s && k.s->calls_field) || field_call)) {
        Iron_Node *lambda = field_call ? iron_borrow_field_call_lambda(c->root, n, c->summaries)
                                       : iron_borrow_kept_lambda(c->root, n, c->summaries, k.s);
        if (lambda) {
            hmput(c->kept_calls, (const Iron_Node *)n, (const Iron_Node *)lambda);
            for (int i = 0; i < argc; i++) {
                int row = plain_root(c, args[i]);
                if (row >= 0 && row < c->n) add_column(c, row);
            }
        }
    }
    if (!k.decl) {
        if (c->infer && is_fn_value_call(n)) c->calls_escaping = true;
        return;
    }
    if (c->infer) {
        if (k.s->reads_globals) own_flag(c, &c->own->reads_globals);
        if (k.s->writes_globals) own_flag(c, &c->own->writes_globals);
        if (k.s->detaches) own_flag(c, &c->own->detaches);
        if (k.s->touches_guarded) own_flag(c, &c->own->touches_guarded);
        if (k.s->handle_lock) own_flag(c, &c->own->handle_lock);
        if (k.s->takes_held) own_flag(c, &c->own->takes_held);
        if (k.s->runs_unknown) own_flag(c, &c->own->runs_unknown);
        if (k.s->runs_any) own_flag(c, &c->own->runs_any);
        /* Not through `AtomicInt` and `AtomicBool`: what orders two
         * threads there is the object, which its type shows where it is
         * shared, and one a function makes for itself orders nothing. */
        if (k.s->calls_foreign ||
            (iron_borrow_callee_foreign(k.s, k.decl) &&
             !(c->root && iron_stdlib_origin_is_stub_file(c->root->span.filename))))
            own_flag(c, &c->own->calls_foreign);
        /* A call in a closure or a task of the function's own is not made
         * by whoever calls the function: the closure may be handed to the
         * main thread, and the task is reported where it is started. */
        if (k.s->main_thread && !c->own->main_thread && arrlen(c->closures) == 0) {
            c->own->main_thread = k.s->main_thread;
            c->own_changed = true;
        }
        if (k.s->unfollowed_call && !c->own->unfollowed_call) {
            c->own->unfollowed_call = k.s->unfollowed_call;
            c->own_changed = true;
        }
        if (k.s->unfollowed_field && !c->own->unfollowed_field) {
            c->own->unfollowed_field = k.s->unfollowed_field;
            c->own_changed = true;
        }
        if (iron_borrow_summary_join_globals(c->own, k.s, c->keep)) c->own_changed = true;
        for (int i = 0; i < k.s->shared_type_count; i++)
            if (iron_borrow_summary_add_shared(c->own, k.s->shared_types[i], c->keep))
                c->own_changed = true;
        /* A method that changes or stores into its receiver, called on a
         * global (`g.m()`, `T.m(g)`): the global is written. */
        const Iron_Node *self = recv ? iron_call_receiver(n, k.decl) : NULL;
        if (self && k.decl->kind == IRON_NODE_METHOD_DECL && is_global_var(c, lent_root_of(self)) &&
            iron_borrow_summary_writes_slot(k.s, iron_borrow_summary_self_slot(k.s)))
            own_global(c, lent_root_of(self), true);
        /* Through an interface, by what its implementations do, joined: a
         * fact for the thread rule alone, as the change of a list is. The
         * rules about pointers follow the implementations themselves. */
        if (self && is_global_var(c, lent_root_of(self)) &&
            (k.decl->kind == IRON_NODE_METHOD_DECL
                 ? iron_borrow_summary_self_slot(k.s) >= 0 &&
                       iron_borrow_summary_param(k.s, iron_borrow_summary_self_slot(k.s))->changes
                 : iron_call_changes_receiver(c->summaries, n, k.decl)))
            own_changed_global(c, lent_root_of(self));
        native_change(c, k.decl, recv, args, argc);
    }
    for (int a = IRON_LOAN_RECEIVER; a < argc; a++) {
        const Iron_Node *x = a < 0 ? recv : args[a];
        const Iron_Param *param;
        int slot = x ? arg_slot(&k, a, &param) : -1;
        if (slot < 0) continue;
        const Iron_BorrowParamSummary *p = iron_borrow_summary_param(k.s, slot);
        if (param && param->is_var) {
            int root = plain_root(c, x);
            if (root >= 0 && root < c->n) add_column(c, root);
        }
        if (!c->infer && iron_borrow_direct_store_field(k.decl)) {
            if (p->to_param && narrowed_address(c, x) >= 0) c->track_call_pointers = true;
            /* Taking the address of a local to overwrite a field does not
             * read the previous contents of that field or its siblings. */
            if (iron_borrow_summary_writes_slot(k.s, slot)) {
                const Iron_Node *dest = x;
                if (x->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)x)->op == IRON_OP_IMPLICIT_ADDRESS)
                    dest = ((const Iron_UnaryExpr *)x)->operand;
                const Iron_Type *dt = expr_type(dest);
                if (dest->kind == IRON_NODE_IDENT && dt && dt->kind == IRON_TYPE_OBJECT)
                    hmput(c->nonuse, dest, NONUSE_WRITE);
            }
        }
        if (c->infer && param && param->is_var && is_global_var(c, root_of(x)))
            own_global(c, root_of(x), true);
        if (c->infer && p->stale) {
            /* What the callee left in the argument, it left in what this
             * function was given. */
            bool shared;
            int to = root_slot(c, x, &shared);
            if (to >= 0) fact(c, to, IRON_BORROW_FACT_STALE, -1, false, n->span);
        }
        if (p->short_args && !c->infer) c->checks_short_args = true;
        if (c->infer && p->changes) {
            /* As for `writes` below. */
            bool shared;
            int to = lent_root_slot(c, x, &shared);
            if (to >= 0) own_changes(c, to);
            const Iron_Node *g = x;
            if (g->kind == IRON_NODE_UNARY &&
                ((const Iron_UnaryExpr *)g)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
                g = ((const Iron_UnaryExpr *)g)->operand;
            if (a >= 0 && g != x && g && is_global_var(c, lent_root_of(g)))
                own_changed_global(c, lent_root_of(g));
        }
        bool flows = p->to_result || p->to_param || p->escapes;
        if (!flows && !p->restructures && !p->resets && !p->writes) continue;
        /* The summary may speak of the argument's own storage: it needs a
         * column to be borrowed from. */
        const Iron_Type *t = strip(expr_type(x));
        bool pointer = t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW ||
                             t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
        if (flows && !pointer && (a < 0 || param_by_ref(param))) {
            int root = plain_root(c, x);
            if (root >= 0 && root < c->n) add_column(c, root);
            int narrowed = narrowed_var(c, x);
            if (narrowed >= 0 && c->payload_col[narrowed] < 0) {
                c->payload_col[narrowed] = (int)arrlen(c->col_owner);
                arrput(c->col_owner, narrowed);
                arrput(c->col_slot, -1);
                arrput(c->col_addr, 0);
            }
            watch_payload(c, x);
        }
        if (c->infer && p->writes) {
            /* What the callee assigns in its argument, this function
             * assigns in what it was given, or in the global it names. */
            bool shared;
            int to = lent_root_slot(c, x, &shared);
            if (to >= 0) own_writes(c, to);
            const Iron_Node *g = x;
            if (g->kind == IRON_NODE_UNARY &&
                ((const Iron_UnaryExpr *)g)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
                g = ((const Iron_UnaryExpr *)g)->operand;
            if (a >= 0 && g != x && g && is_global_var(c, lent_root_of(g))) own_global(c, lent_root_of(g), true);
        }
        if (!c->infer) continue;
        if (p->escapes || p->to_param) c->calls_escaping = true;
        if (p->restructures || p->resets) {
            bool shared;
            int to = root_slot(c, x, &shared);
            if (to >= 0 && p->restructures)
                fact(c, to, IRON_BORROW_FACT_RESTRUCTURES, -1, false, n->span);
            /* A list of a global or behind a handle, handed to a callee
             * that restructures it: a shared list of that type changes. */
            if (to < 0 && shared && p->restructures) {
                const Iron_Node *list = x;
                if (list->kind == IRON_NODE_UNARY &&
                    ((const Iron_UnaryExpr *)list)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
                    list = ((const Iron_UnaryExpr *)list)->operand;
                const Iron_Type *lt = strip(expr_type(list));
                if (lt && lt->kind == IRON_TYPE_PTR) lt = strip(lt->ptr.pointee);
                if (is_growable_list(lt)) shared_change(c, lt);
            }
            if (p->resets) {
                /* ArenaSave is passed by value. Only an incoming save
                 * point can rewind storage allocated before this call. */
                int idx = binding_of(c, x);
                if (idx >= 0 && idx < c->n && c->param_slot[idx] >= 0)
                    to = c->param_slot[idx];
                if (to >= 0) fact(c, to, IRON_BORROW_FACT_RESETS, -1, false, n->span);
            }
        }
    }
}

/* B3: `&opt.field` where `opt` is a nullable `var`: the pointer is good
 * only while `opt` holds the value it was taken from. */
static void add_payload_column(Loans *c, int idx, const Iron_Node *operand) {
    if (idx < 0 || c->payload_col[idx] >= 0 || !operand) return;
    const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
    const Iron_Type *t = NULL;
    if (d->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *vd = (const Iron_VarDecl *)d;
        t = vd->declared_type ? vd->declared_type : (vd->init ? expr_type(vd->init) : NULL);
    } else if (d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var) {
        t = ((const Iron_Param *)d)->resolved_type;
    }
    if (!t || (t->kind != IRON_TYPE_NULLABLE && t->kind != IRON_TYPE_INTERFACE)) return;
    if (operand->kind == IRON_NODE_IDENT && narrowed_var(c, operand) < 0) return;
    c->payload_col[idx] = (int)arrlen(c->col_owner);
    arrput(c->col_owner, idx);
    arrput(c->col_slot, -1);
    arrput(c->col_addr, 0);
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
/* A direct guard setter takes an immutable guard binding by loan.
 * It replaces the lock's value and cannot replace the guard binding. */
static bool passed_to_guard_setter(Loans *c, const Iron_Node *parent, const Iron_Node *id) {
    if (!parent || parent->kind != IRON_NODE_CALL) return false;
    Callee k = callee_of(c, parent);
    if (!k.s || !k.decl || k.decl->kind != IRON_NODE_FUNC_DECL) return false;
    const Iron_CallExpr *call = (const Iron_CallExpr *)parent;
    for (int i = 0; i < call->arg_count; i++) {
        if (call->args[i] != id) continue;
        const Iron_Param *param;
        int slot = arg_slot(&k, i, &param);
        if (slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS || !param || param->is_var) return false;
        for (int j = 0; j < k.s->param_count; j++)
            if ((k.s->params[j].replaces >> slot) & 1u) return true;
    }
    return false;
}

static void classify_ident(Loans *c, const Iron_Node *ident) {
    const Iron_Node *cur = ident;
    int i = (int)arrlen(c->parents) - 1;
    if (!c->infer && i >= 0 && passed_to_guard_setter(c, c->parents[i], ident)) {
        hmput(c->nonuse, ident, NONUSE_WRITE);
        return;
    }
    /* The lock of `val g = m.lock()` or `g = m.lock()`: the guard takes
     * over what the lock holds (inherit_lent), the lock is not read. */
    if (!c->infer && i >= 1 && c->parents[i]->kind == IRON_NODE_METHOD_CALL &&
        ((const Iron_MethodCallExpr *)c->parents[i])->object == ident &&
        lent_arg(c, c->parents[i]) == ident) {
        const Iron_Node *call = c->parents[i], *holder = c->parents[i - 1];
        bool bound =
            (holder->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)holder)->init == call &&
             ((const Iron_ValDecl *)holder)->binding_count == 0) ||
            (holder->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)holder)->init == call) ||
            (holder->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)holder)->value == call &&
             ((const Iron_AssignStmt *)holder)->op == IRON_TOK_ASSIGN &&
             binding_of(c, ((const Iron_AssignStmt *)holder)->target) >= 0);
        if (bound && binding_of(c, ident) >= 0) {
            hmput(c->nonuse, ident, NONUSE_PLAIN_READ);
            return;
        }
    }
    /* The receiver of a setter that replaces all it held without reading
     * it (`replaces(a>self)`): the call overwrites the local, as an
     * assignment to it would. */
    if (!c->infer && i >= 0 && c->parents[i]->kind == IRON_NODE_METHOD_CALL &&
        ((const Iron_MethodCallExpr *)c->parents[i])->object == ident) {
        const Iron_Type *rt = strip(expr_type(ident));
        Callee k = callee_of(c, c->parents[i]);
        int self = k.decl && k.s && !k.ctor ? iron_borrow_summary_self_slot(k.s) : -1;
        if (rt && rt->kind == IRON_TYPE_OBJECT && self >= 0 && self < IRON_BORROW_SUMMARY_MAX_SLOTS)
            for (int s = 0; s < k.s->param_count; s++)
                if ((k.s->params[s].replaces >> self) & 1u) {
                    hmput(c->nonuse, ident, NONUSE_WRITE);
                    return;
                }
    }
    for (; i >= 0; i--) {
        const Iron_Node *p = c->parents[i];
        const Iron_Node *obj = p->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)p)->object
                             : p->kind == IRON_NODE_INDEX        ? ((const Iron_IndexExpr *)p)->object
                                                                 : NULL;
        if (obj != cur) break;
        if (!is_value_aggregate(expr_type(cur))) break;
        cur = p;
    }
    if (cur == ident) return;
    int idx = binding_of(c, ident);
    if (idx >= 0) {
        int selected = projected_row(c, cur, idx);
        if (selected != idx) hmput(c->field_of, ident, selected);
    }
    /* A further step through a pointer reads the pointer itself, even
     * if the ultimate field is plain or is being assigned. */
    if (i >= 0 && (c->parents[i]->kind == IRON_NODE_FIELD_ACCESS ||
                   c->parents[i]->kind == IRON_NODE_INDEX)) return;
    const Iron_Node *parent = i >= 0 ? c->parents[i] : NULL;
    if (parent && parent->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)parent)->target == cur)
        hmput(c->nonuse, ident, NONUSE_WRITE);
    else if (!can_carry(expr_type(cur), 0))
        hmput(c->nonuse, ident, NONUSE_PLAIN_READ);
}

/* How a closure holds a binding of the frame around it. */
static int capture_how(const Iron_Node *closure, Iron_FlowBinding b) {
    if (!closure || closure->kind != IRON_NODE_LAMBDA) return CAPTURE_UNKNOWN;
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)closure;
    for (int i = 0; i < le->capture_count; i++) {
        const Iron_CaptureEntry *e = &le->captures[i];
        if (!e->sym || e->sym->decl_node != b.decl || !e->sym->name || !b.name ||
            strcmp(e->sym->name, b.name) != 0)
            continue;
        if (e->is_borrowed) return CAPTURE_BORROW;
        return e->is_mutable ? CAPTURE_CELL : CAPTURE_COPY;
    }
    return CAPTURE_UNKNOWN;
}

/* Does `closure` end with the function: it is an argument of a callee that
 * keeps nothing of it, or the value of a `val` that is only ever called? */
static bool confined(Loans *c, const Iron_Node *closure, int depth) {
    if (!closure || closure->kind != IRON_NODE_LAMBDA || depth > 8) return false;
    ptrdiff_t at = hmgeti(c->lambda_call, closure);
    if (at >= 0) {
        const Iron_Node *call = c->lambda_call[at].value;
        Iron_Node **args = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->args
                                                        : ((const Iron_MethodCallExpr *)call)->args;
        int argc = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->arg_count
                                                : ((const Iron_MethodCallExpr *)call)->arg_count;
        Callee k = callee_of(c, call);
        if (!k.decl || k.s->detaches) return false;
        for (int i = 0; i < argc; i++) {
            if (args[i] != closure) continue;
            const Iron_Param *param;
            int slot = arg_slot(&k, i, &param);
            if (slot < 0) return false;
            const Iron_BorrowParamSummary *p = iron_borrow_summary_param(k.s, slot);
            return !p->to_result && !p->to_param && !p->escapes;
        }
        return false;
    }
    at = hmgeti(c->held_by, closure);
    if (at < 0) return false;
    int holder = c->held_by[at].value;
    if (test(c->fn_used, holder)) return false;
    if (c->assigned && test(c->assigned, holder)) return false;
    /* A closure that calls it holds it too. */
    for (int i = 0; i < (int)arrlen(c->cell_uses); i++)
        if (c->cell_uses[i].idx == holder && !confined(c, c->cell_uses[i].closure, depth + 1))
            return false;
    return true;
}

/* ── Lambdas kept in a local list or object ──────────────────────────────── */

static bool func_part(Iron_PlaceKind kind, const Iron_Type *t, void *ctx) {
    (void)kind;
    (void)ctx;
    return t && t->kind == IRON_TYPE_FUNC;
}

/* The places of the function's local lists and objects of functions. */
static const Iron_LocalPlaces *func_places(Loans *c) {
    if (!c->places_walked) {
        c->places_walked = true;
        c->places = iron_local_places(c->root, c->table, c->program, c->summaries, func_part, NULL,
                                      c->arena);
    }
    return c->places;
}

/* The block of the local list or object that `closure` is stored in where
 * it is written (an element of its list literal, an argument of a `push`
 * statement of its block, an argument of its positional construction),
 * when that local keeps it until its block ends and nothing else can:
 * every use of the local is a call of one of its parts (borrow_places.h).
 * NULL otherwise. */
static const Iron_Node *aggregate_scope(Loans *c, const Iron_Node *closure) {
    const Iron_LocalPlaces *places = func_places(c);
    int slot = iron_place_store(places, closure);
    if (slot < 0) return NULL;
    const Iron_Place *pl = iron_place_at(places, slot);
    if (pl->kind != IRON_PLACE_ELEMENT && pl->kind != IRON_PLACE_FIELD) return NULL;
    /* A part only called: copying it out, or any use the module adds
     * later, may keep the closure elsewhere. */
    if (iron_place_owner_uses(places, pl->owner) & ~(1u << IRON_PLACE_CALL)) return NULL;
    return hmget(c->decl_block, pl->owner);
}

/* The captured `var`s whose cell no closure keeps past the function. */
static void find_dying_cells(Loans *c) {
    uint64_t *kept = (uint64_t *)zeroed(c->arena, sizeof(uint64_t) * (size_t)c->row_words,
                                        _Alignof(uint64_t));
    c->cell_dies = (uint64_t *)zeroed(c->arena, sizeof(uint64_t) * (size_t)c->row_words,
                                      _Alignof(uint64_t));
    if (!kept || !c->cell_dies) { c->cell_dies = NULL; return; }
    NodeNode *ends = NULL;
    for (int i = 0; i < (int)arrlen(c->cell_uses); i++) {
        const struct CellUse *use = &c->cell_uses[i];
        if (confined(c, use->closure, 0)) continue;
        set(kept, use->idx);
        const Iron_Node *cell = iron_flow_binding_at(c->table, use->idx).decl;
        if (c->col_of[use->idx] < 0 || cell->kind != IRON_NODE_VAR_DECL ||
            c->kind[use->idx] != KIND_STACK) continue;
        const Iron_Node *holder = hmget(c->cell_holder, use->closure);
        const Iron_Node *scope = holder ? hmget(c->fn_scope, holder)
                                        : aggregate_scope(c, use->closure);
        /* The original frame must also have released the cell. If any
         * closure escapes or belongs to an unrelated scope, stay silent. */
        if (scope && !inside(cell, scope)) scope = NULL;
        ptrdiff_t at = hmgeti(ends, cell);
        if (at >= 0 && scope != ends[at].value) scope = NULL;
        hmput(ends, cell, scope);
    }
    for (ptrdiff_t i = 0; i < hmlen(ends); i++) {
        if (!ends[i].value) continue;
        const Iron_VarDecl *cell = (const Iron_VarDecl *)ends[i].key;
        int idx = iron_flow_binding_index(c->table, (Iron_FlowBinding){ ends[i].key, cell->name });
        struct CellEnd end = { idx, ends[i].value };
        arrput(c->cell_ends, end);
    }
    hmfree(ends);
    for (int idx = 0; idx < c->n; idx++) {
        const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
        if (test(c->pinned, idx) && !test(kept, idx) && d->kind == IRON_NODE_VAR_DECL &&
            c->kind[idx] == KIND_STACK)
            set(c->cell_dies, idx);
    }
}

/* A list, or the object a `shared [T]` keeps its list in. */
static bool is_list(const Iron_Type *t) {
    return t->kind == IRON_TYPE_ARRAY || (t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name &&
                                          strncmp(t->object.decl->name, "__RcList", 8) == 0);
}

/* Can a value of this type hold a handle to anything: a pointer, a view,
 * a closure, an `rc` or `weak` handle, an interface value, a lock or a
 * channel? Unknown types can. An enum holds what its payloads hold, a map
 * and a set what their keys and values hold (#1839). A type the walk has
 * been in adds nothing.
 * With `only`, a handle to an object of that type: what the other handles
 * and the locks reach is walked. */
static bool holds_handle_in(const Iron_Type *t, const Iron_Type *only, Iron_TypeSeen *seen) {
    if (!t) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_PTR: case IRON_TYPE_VIEW: case IRON_TYPE_FUNC:
        case IRON_TYPE_INTERFACE: case IRON_TYPE_GENERIC_PARAM:
            return true;
        case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC: {
            const Iron_Type *in = t->kind == IRON_TYPE_RC ? t->rc.inner : t->weak_rc.inner;
            return !only || !in || (is_list(in) && is_list(only)) || iron_type_equals(in, only) ||
                   holds_handle_in(in, only, seen);
        }
        case IRON_TYPE_NULLABLE: return holds_handle_in(t->nullable.inner, only, seen);
        case IRON_TYPE_ARRAY:    return holds_handle_in(t->array.elem, only, seen);
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            if (!ed) return true;
            if (!ed->has_payloads) return false;
            if (!t->enu.variant_payload_types) return true;
            if (!iron_type_enter(seen, t)) return false;
            for (int v = 0; v < ed->variant_count; v++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[v];
                if (!ev || ev->payload_count == 0) continue;
                if (!t->enu.variant_payload_types[v]) return true;
                for (int k = 0; k < ev->payload_count; k++)
                    if (holds_handle_in(t->enu.variant_payload_types[v][k], only, seen)) return true;
            }
            return false;
        }
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (holds_handle_in(t->tuple.elem_types[i], only, seen)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return true;
            if (iron_sync_type(t)) {
                if (!only || !od->name) return true;
                if (strncmp(od->name, "Atomic", 6) == 0 && !t->object.elem) return false;
                if (strcmp(od->name, "Mutex") != 0 && strcmp(od->name, "RWLock") != 0 &&
                    strcmp(od->name, "Channel") != 0) return true;
                return holds_handle_in(t->object.elem, only, seen);
            }
            if (t->object.elem || t->object.elem2) {
                if (!od->name || (strcmp(od->name, "Map") != 0 && strcmp(od->name, "Set") != 0)) return true;
                return (t->object.elem && holds_handle_in(t->object.elem, only, seen)) ||
                       (t->object.elem2 && holds_handle_in(t->object.elem2, only, seen));
            }
            if (!iron_type_enter(seen, t)) return false;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Node *fn = od->fields[i];
                if (!fn || fn->kind != IRON_NODE_FIELD) return true;
                const Iron_Field *fd = (const Iron_Field *)fn;
                const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
                if (holds_handle_in(ft, only, seen)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

static bool holds_handle(const Iron_Type *t) {
    Iron_TypeSeen seen = {0};
    bool any = holds_handle_in(t, NULL, &seen);
    iron_seen_free(&seen);
    return any;
}

/* Is there a place in what `t` reaches, through handles and locks too, for a
 * handle to an object of the type `to`? A `Mutex[Int]` has none. Asked for an
 * object that holds no handle itself, so that no other handle leads into it. */
static bool has_place_for(const Iron_Type *t, const Iron_Type *to) {
    if (!to || holds_handle(to)) return holds_handle(t);
    Iron_TypeSeen seen = {0};
    bool any = holds_handle_in(t, to, &seen);
    iron_seen_free(&seen);
    return any;
}

/* The same, where the program shows every object an interface value can be:
 * one whose implementations hold no handle holds none either (#2278). */
static bool may_hold_handle(const Iron_Program *program, const Iron_Type *t, int depth) {
    if (!holds_handle(t)) return false;
    if (!t || depth >= 6 || !iron_borrow_whole_program(program)) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return may_hold_handle(program, t->nullable.inner, depth);
        case IRON_TYPE_ARRAY:    return may_hold_handle(program, t->array.elem, depth);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (may_hold_handle(program, t->tuple.elem_types[i], depth)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || t->object.elem || t->object.elem2) return true;
            return decl_may_hold_handle(program, od, depth);
        }
        case IRON_TYPE_INTERFACE: {
            const Iron_InterfaceDecl *id = t->interface.decl;
            if (!id || !id->name || iron_stdlib_origin_classify(id->span.filename) != 0 ||
                iron_origin_is_library_stub(id->span.filename))
                return true;
            int total = program->decl_count + program->prelude_decl_count;
            for (int i = 0; i < total; i++) {
                const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)program->decls[i];
                if (!od || od->kind != IRON_NODE_OBJECT_DECL) continue;
                for (int k = 0; od->implements_names && k < od->implements_count; k++)
                    if (od->implements_names[k] && strcmp(od->implements_names[k], id->name) == 0 &&
                        (od->is_patch || decl_may_hold_handle(program, od, depth + 1)))
                        return true;
            }
            return false;
        }
        default:
            return true;
    }
}

static bool decl_may_hold_handle(const Iron_Program *program, const Iron_ObjectDecl *od, int depth) {
    if (od->generic_param_count > 0 || od->extends_name) return true;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *fd = (const Iron_Field *)od->fields[i];
        if (!fd || fd->kind != IRON_NODE_FIELD ||
            may_hold_handle(program, fd->resolved_type ? fd->resolved_type : fd->field_type_cached, depth + 1))
            return true;
    }
    return false;
}

bool iron_borrow_may_hold_handle(const Iron_Program *program, const Iron_Type *t) {
    return may_hold_handle(program, t, 0);
}

/* Does the local `idx` hold, from its declaration on, the only handle to
 * an `rc` object? It does when
 *   - its type is an object with one `rc` field and nothing else that can
 *     hold a handle, and the object behind that field can hold none (so
 *     it cannot refer to itself);
 *   - it is built in place from a new `rc` object and values that hold no
 *     handle, by a positional construction or by an `init` that reads and
 *     writes no global and starts no task: the handle has nowhere else to
 *     go.
 * How the local is used afterwards is rc_note_use's. */
static bool rc_candidate(Loans *c, int idx, const char **field) {
    const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
    const Iron_Node *init = NULL;
    if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0)
        init = ((const Iron_ValDecl *)d)->init;
    else if (d->kind == IRON_NODE_VAR_DECL)
        init = ((const Iron_VarDecl *)d)->init;
    *field = NULL;
    if (!init || (init->kind != IRON_NODE_CONSTRUCT && init->kind != IRON_NODE_CALL)) return false;
    const Iron_Type *t = init->kind == IRON_NODE_CONSTRUCT
                             ? ((const Iron_ConstructExpr *)init)->resolved_type
                             : ((const Iron_CallExpr *)init)->resolved_type;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || t->object.elem || t->object.elem2)
        return false;
    const Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Node *fn = od->fields[i];
        if (!fn || fn->kind != IRON_NODE_FIELD) return false;
        const Iron_Field *fd = (const Iron_Field *)fn;
        const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
        if (ft && ft->kind == IRON_TYPE_RC) {
            if (*field || !fd->name || holds_handle(ft->rc.inner)) return false;
            *field = fd->name;
        } else if (holds_handle(ft)) {
            return false;
        }
    }
    if (!*field) return false;

    Iron_Node **args;
    int argc;
    if (init->kind == IRON_NODE_CONSTRUCT) {
        if (((const Iron_ConstructExpr *)init)->desugared) return false;
        args = ((const Iron_ConstructExpr *)init)->args;
        argc = ((const Iron_ConstructExpr *)init)->arg_count;
    } else {
        if (((const Iron_CallExpr *)init)->desugared) return false;
        args = ((const Iron_CallExpr *)init)->args;
        argc = ((const Iron_CallExpr *)init)->arg_count;
    }
    int fresh = 0;
    for (int i = 0; i < argc; i++) {
        const Iron_Node *a = args[i];
        if (!a) return false;
        if (a->kind == IRON_NODE_RC) { fresh++; continue; }
        if (a->kind == IRON_NODE_INT_LIT || a->kind == IRON_NODE_FLOAT_LIT ||
            a->kind == IRON_NODE_STRING_LIT || a->kind == IRON_NODE_BOOL_LIT)
            continue;
        if (holds_handle(expr_type(a))) return false;
    }
    if (fresh != 1) return false;
    if (is_positional_construction(c, init)) return true;
    Callee k = callee_of(c, init);
    return k.decl && k.ctor && k.s && !touches_globals(k.s) && !k.s->detaches;
}

/* `f(&h, ...)`: can the handle `h` holds be anywhere but in `h` once the
 * call is over? Not when the callee reads and writes no global and starts
 * no task, and neither its result nor what its other arguments reach can
 * hold a handle: a copy it makes dies with its locals. (It may put a new
 * object in `h`: iron_borrow_call_releases.) */
static bool rc_call_keeps_sole(Callee k, const Iron_Node *call, const Iron_Node *given) {
    if (!k.decl || k.ctor || !k.s || touches_globals(k.s) || k.s->detaches) return false;
    const Iron_Node *ret = k.decl->kind == IRON_NODE_FUNC_DECL
                               ? ((const Iron_FuncDecl *)k.decl)->return_type
                               : ((const Iron_MethodDecl *)k.decl)->return_type;
    if (ret && holds_handle(expr_type(call))) return false;
    Iron_Node **args;
    int argc;
    const Iron_Node *recv = NULL;
    if (call->kind == IRON_NODE_CALL) {
        if (((const Iron_CallExpr *)call)->desugared) return false;
        args = ((const Iron_CallExpr *)call)->args;
        argc = ((const Iron_CallExpr *)call)->arg_count;
    } else {
        recv = ((const Iron_MethodCallExpr *)call)->object;
        args = ((const Iron_MethodCallExpr *)call)->args;
        argc = ((const Iron_MethodCallExpr *)call)->arg_count;
    }
    bool seen = false;
    const Iron_Type *to = strip(expr_type(given));
    for (int i = IRON_LOAN_RECEIVER; i < argc; i++) {
        const Iron_Node *x = i < 0 ? recv : args[i];
        if (!x) { if (i < 0) continue; return false; }
        if (x == given) { seen = true; continue; }
        if (x->kind == IRON_NODE_INT_LIT || x->kind == IRON_NODE_FLOAT_LIT ||
            x->kind == IRON_NODE_STRING_LIT || x->kind == IRON_NODE_BOOL_LIT)
            continue;
        const Iron_Type *t = strip(expr_type(x));
        if (!t) return false;
        /* Another by-value strong handle can only keep this handle in
         * its payload. A var argument could also keep it by writeback. */
        if (given->kind == IRON_NODE_IDENT && t->kind == IRON_TYPE_RC && i >= 0) {
            const Iron_Param *param;
            if (arg_slot(&k, i, &param) >= 0 && param && !param->is_var)
                t = t->rc.inner;
        } else if (t->kind == IRON_TYPE_PTR) {
            t = t->ptr.pointee;
        }
        if (given->kind == IRON_NODE_IDENT && to && to->kind == IRON_TYPE_RC ? has_place_for(t, to->rc.inner)
                                                                             : holds_handle(t))
            return false;
    }
    return seen;
}

bool iron_loan_rc_factory(const Iron_BorrowSummaries *table, const Iron_Node *value) {
    if (value->kind != IRON_NODE_CALL) return false;
    const Iron_CallExpr *call = (const Iron_CallExpr *)value;
    if (call->desugared || !call->resolved_type || call->resolved_type->kind != IRON_TYPE_RC)
        return false;
    const Iron_Node *decl = iron_borrow_call_target(table, value);
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, decl);
    if (!s || s->incomplete || s->detaches || touches_globals(s)) return false;
    /* A factory with no handle-bearing inputs can supply an identity at
     * the call. An unknown getter could return a handle already escaped. */
    for (int i = 0; i < call->arg_count; i++) {
        const Iron_Node *arg = call->args[i];
        if (!arg) return false;
        if (arg->kind == IRON_NODE_INT_LIT || arg->kind == IRON_NODE_FLOAT_LIT ||
            arg->kind == IRON_NODE_STRING_LIT || arg->kind == IRON_NODE_BOOL_LIT) continue;
        if (holds_handle(expr_type(arg))) return false;
    }
    return true;
}

/* A built-in method called on the handle `id` to a map, a set or a
 * StringBuilder runs on the object it shares and keeps no handle to it, as
 * a method of an object does. Not one whose result holds a handle: it may
 * be the handle itself (`copy()`), or lead to what the table holds
 * (`get(k)`, `values()`). */
bool iron_loan_rc_table_call(const Iron_Node *call, const Iron_Node *id) {
    if (!call || !id || call->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Type *t = expr_type(id);
    if (mc->object != id || !t || t->kind != IRON_TYPE_RC ||
        iron_builtin_receiver_use(t, mc->method) == IRON_RECEIVER_UNKNOWN)
        return false;
    const Iron_Type *r = expr_type(call);
    Iron_ThreadPart part;
    return !r || !iron_thread_unsafe_type(r, false, false, &part);
}

/* Loan summaries describe the pointers carried by a value. For an inferred
 * summary, a handle to a pointer-free object need not appear in those
 * facts at all. Also require that there is nowhere to put a handle. */
bool iron_loan_rc_local_call(const Iron_BorrowSummaries *table, const Iron_Node *call,
                             const Iron_Node *id) {
    if (iron_loan_rc_table_call(call, id)) return true;
    Callee k = {0};
    k.decl = iron_borrow_call_target(table, call);
    k.s = iron_borrow_summary_of(table, k.decl);
    if (!k.s || k.s->incomplete || k.s->detaches) return false;
    if (k.decl->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)k.decl;
        if (md->is_init) return false;
        /* A method receives the object itself, not its strong handle. */
        if (call->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)call)->object == id)
            return !md->is_static;
    }
    int argc = call->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)call)->arg_count
                                            : ((const Iron_MethodCallExpr *)call)->arg_count;
    for (int i = 0; i < argc; i++) {
        if (call_arg(call, i) != id) continue;
        const Iron_Param *param;
        int slot = arg_slot(&k, i, &param);
        if (!param || param->is_var || slot < 0 || slot >= IRON_BORROW_SUMMARY_MAX_SLOTS)
            return false;
        const Iron_BorrowParamSummary *p = iron_borrow_summary_param(k.s, slot);
        return !p->escapes && !p->to_param && !p->to_result &&
               /* (A library says that it leaves the handle somewhere, and that
                * it runs a function it does not name, which may.) */
               (k.s->declared ? !p->hands && !k.s->unfollowed_call : rc_call_keeps_sole(k, call, id));
    }
    return false;
}

/* One mention of a local that may be the only holder of an `rc` object.
 * It stays the only one while it is mentioned in no other way than
 *   h.r.x ...        a place inside the object
 *   h.r = v          the handle is replaced
 *   h.r.m(...)       a method of the object runs on it
 *   h.plain ...      a field that holds no handle
 *   f(&h, ...)       when `f` cannot keep the handle (rc_call_keeps_sole)
 * Anything else may copy the handle (passing `h`, `&h`, reading `h.r`, a
 * closure that mentions `h`), and the object is then not followed. */
static void rc_note_use(Loans *c, const Iron_Node *ident, int idx) {
    if (c->infer || !c->rc_state || idx < 0 || idx >= c->n || c->rc_state[idx] == RC_SHARED) return;
    if (c->rc_state[idx] == RC_UNKNOWN) {
        c->rc_state[idx] = rc_candidate(c, idx, &c->rc_field[idx]) ? RC_SOLE : RC_SHARED;
        if (c->rc_state[idx] == RC_SHARED) return;
    }
    Iron_FlowBinding b = iron_flow_binding_at(c->table, idx);
    int depth = (int)arrlen(c->parents);
    const Iron_Node *p1 = depth >= 1 ? c->parents[depth - 1] : NULL;
    const Iron_Node *p2 = depth >= 2 ? c->parents[depth - 2] : NULL;
    bool ok = false;
    if (arrlen(c->closures) > 0 && !inside(b.decl, c->closures[arrlen(c->closures) - 1])) {
        ok = false;
    } else if (p1 && p2 && p1->kind == IRON_NODE_UNARY &&
               ((const Iron_UnaryExpr *)p1)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS &&
               ((const Iron_UnaryExpr *)p1)->operand == ident &&
               (p2->kind == IRON_NODE_CALL || p2->kind == IRON_NODE_METHOD_CALL)) {
        ok = rc_call_keeps_sole(callee_of(c, p2), p2, p1);
    } else if (p1 && (p1->kind == IRON_NODE_CALL || p1->kind == IRON_NODE_METHOD_CALL)) {
        Callee k = callee_of(c, p1);
        ok = rc_call_keeps_sole(k, p1, ident);
    } else if (p1 && p1->kind == IRON_NODE_FIELD_ACCESS &&
               ((const Iron_FieldAccess *)p1)->object == ident &&
               ((const Iron_FieldAccess *)p1)->field) {
        if (strcmp(((const Iron_FieldAccess *)p1)->field, c->rc_field[idx]) != 0) {
            ok = true;
        } else if (p2 && p2->kind == IRON_NODE_FIELD_ACCESS &&
                   ((const Iron_FieldAccess *)p2)->object == p1) {
            ok = true;
            c->rc_state[idx] = RC_SOLE_BORROWED;
        } else if (p2 && p2->kind == IRON_NODE_ASSIGN &&
                   ((const Iron_AssignStmt *)p2)->target == p1 &&
                   ((const Iron_AssignStmt *)p2)->op == IRON_TOK_ASSIGN) {
            ok = true;
        } else if (p2 && p2->kind == IRON_NODE_METHOD_CALL &&
                   ((const Iron_MethodCallExpr *)p2)->object == p1) {
            Callee k = callee_of(c, p2);
            ok = k.decl && k.decl->kind == IRON_NODE_METHOD_DECL &&
                 !((const Iron_MethodDecl *)k.decl)->is_static;
            if (ok) c->rc_state[idx] = RC_SOLE_BORROWED;
        }
    }
    if (!ok) c->rc_state[idx] = RC_SHARED;
}

/* A mutable checkpoint passed by value still names the original save.
 * Direct assignments are handled in flow. An address taken or an
 * unresolved call can hide a later replacement. */
static bool original_mark_use(Loans *c, const Iron_Node *id, const Iron_Node *parent) {
    if (!parent) return false;
    if (parent->kind == IRON_NODE_ASSIGN) return true;
    if (parent->kind == IRON_NODE_VAL_DECL || parent->kind == IRON_NODE_VAR_DECL ||
        parent->kind == IRON_NODE_RETURN) return true;
    if (parent->kind != IRON_NODE_CALL && parent->kind != IRON_NODE_METHOD_CALL) return false;
    Callee k = callee_of(c, parent);
    if (!k.decl) return false;
    int count = parent->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)parent)->arg_count
                                               : ((const Iron_MethodCallExpr *)parent)->arg_count;
    for (int i = 0; i < count; i++) {
        if (call_arg(parent, i) != id) continue;
        const Iron_Param *param;
        return arg_slot(&k, i, &param) >= 0 && param && !param_by_ref(param);
    }
    return false;
}

/* A may-flow from pointer to result or list is insufficient for a
 * definite shared origin. Identify the operations with exact effects. */
void iron_borrow_list_operations(const Iron_Node *decl, Iron_BorrowSummary *s,
                                 const Iron_BorrowSummaries *table) {
    if (decl->kind != IRON_NODE_FUNC_DECL || s->has_self) return;
    const Iron_FuncDecl *fn = (const Iron_FuncDecl *)decl;
    const Iron_Block *body = (const Iron_Block *)fn->body;
    if (!body || body->kind != IRON_NODE_BLOCK || !body->stmt_count || !fn->param_count) return;
    const Iron_Node *first = body->stmts[0];
    if (body->stmt_count == 1 && fn->param_count == 1 && first->kind == IRON_NODE_RETURN &&
        s->params[0].pointer) {
        const Iron_Node *v = ((const Iron_ReturnStmt *)first)->value;
        s->returns_pointer_arg = iron_flow_ident_binding(v).decl == fn->params[0];
    }
    const Iron_Type *t = ((const Iron_Param *)fn->params[0])->resolved_type;
    if (!t || t->kind != IRON_TYPE_ARRAY || !t->array.elem || t->array.elem->kind != IRON_TYPE_PTR) return;
    if (body->stmt_count == 1 && fn->param_count == 2 && first->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *m = (const Iron_MethodCallExpr *)first;
        s->appends_element = m->arg_count == 1 && m->method && !strcmp(m->method, "push") &&
            !iron_borrow_method_decl(table, "__Array", m->method) &&
            iron_flow_ident_binding(m->object).decl == fn->params[0] &&
            iron_flow_ident_binding(m->args[0]).decl == fn->params[1];
    }
    /* A scalar reduction: its unconditional loop reads a field through
     * each pointer. It neither reorders the list nor exits early. */
    if (fn->param_count != 1 || body->stmt_count != 3 || first->kind != IRON_NODE_VAR_DECL ||
        body->stmts[1]->kind != IRON_NODE_FOR || body->stmts[2]->kind != IRON_NODE_RETURN) return;
    const Iron_VarDecl *acc = (const Iron_VarDecl *)first;
    const Iron_ForStmt *loop = (const Iron_ForStmt *)body->stmts[1];
    const Iron_Block *block = (const Iron_Block *)loop->body;
    if (!acc->init || acc->init->kind != IRON_NODE_INT_LIT || !iron_type_is_integer(acc->declared_type) ||
        loop->is_parallel || loop->var_name2 || iron_flow_ident_binding(loop->iterable).decl != fn->params[0] ||
        !block || block->kind != IRON_NODE_BLOCK || block->stmt_count != 1 ||
        block->stmts[0]->kind != IRON_NODE_ASSIGN ||
        iron_flow_ident_binding(((const Iron_ReturnStmt *)body->stmts[2])->value).decl != first) return;
    const Iron_AssignStmt *step = (const Iron_AssignStmt *)block->stmts[0];
    if (iron_flow_ident_binding(step->target).decl != first ||
        !step->value || step->value->kind != IRON_NODE_FIELD_ACCESS) return;
    const Iron_FieldAccess *field = (const Iron_FieldAccess *)step->value;
    s->reads_elements = field->is_auto_deref &&
                        iron_flow_ident_binding(field->object).decl == body->stmts[1];
}

/* Keep the list row's shared origin only for an empty local populated
 * once and observed through proven element reads. A different projection,
 * second append, replacement or escape makes the entire row imprecise. */
static void rc_list_use(Loans *c, Iron_FlowBinding b, const Iron_Node *id) {
    if (c->infer || b.decl->kind != IRON_NODE_VAR_DECL || hmget(c->rc_list_pushes, b.decl) < 0) return;
    const Iron_VarDecl *list = (const Iron_VarDecl *)b.decl;
    if (list->is_global || !list->init || list->init->kind != IRON_NODE_ARRAY_LIT ||
        ((const Iron_ArrayLit *)list->init)->element_count) return;
    int i = (int)arrlen(c->parents) - 1;
    const Iron_Node *arg = id;
    if (i >= 0 && c->parents[i]->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)c->parents[i])->op == IRON_OP_IMPLICIT_ADDRESS)
        arg = c->parents[i--];
    const Iron_Node *call = i >= 0 ? c->parents[i] : NULL;
    const Iron_Node *value = NULL;
    if (call && call->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)call;
        const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, iron_borrow_callee_of(c->summaries, call));
        if (s && s->reads_elements && ce->arg_count == 1 && ce->args[0] == arg && !arrlen(c->closures)) return;
        if (s && s->appends_element && ce->arg_count == 2 && ce->args[0] == arg) value = ce->args[1];
    } else if (call && call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        /* `len()` changes nothing, and is a use of the list as after any
         * other storage ended. */
        if (mc->object == id && mc->arg_count == 0 && mc->method && !strcmp(mc->method, "len") &&
            !iron_borrow_method_decl(c->summaries, "__Array", mc->method) && !arrlen(c->closures))
            return;
        if (mc->object == id && mc->arg_count == 1 && mc->method && !strcmp(mc->method, "push") &&
            !iron_borrow_method_decl(c->summaries, "__Array", mc->method)) value = mc->args[0];
    }
    if (value && value->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)value;
        const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, iron_borrow_callee_of(c->summaries, value));
        value = s && s->returns_pointer_arg && ce->arg_count == 1 ? ce->args[0] : NULL;
    }
    /* The append is an ordinary statement of the function body and the
     * element directly addresses a field of the shared allocation. */
    bool direct = i >= 2 && c->parents[i - 2] == c->root && c->parents[i - 1]->kind == IRON_NODE_BLOCK;
    const Iron_Node *place = value && value->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)value)->op == IRON_OP_IMPLICIT_ADDRESS ? ((const Iron_UnaryExpr *)value)->operand : NULL;
    const Iron_Node *owner = place && place->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)place)->object : NULL;
    const Iron_Type *t = owner && owner->kind == IRON_NODE_IDENT ? expr_type(owner) : NULL;
    int seen = hmget(c->rc_list_pushes, b.decl);
    hmput(c->rc_list_pushes, b.decl, direct && t && t->kind == IRON_TYPE_RC && seen == 0 ? 1 : -1);
}

/* A named function passed as a value may be called by whoever receives
 * it: what it does to globals, to shared lists and to tasks, this function
 * may do through what it calls (6.9.9). Running on the main thread is not
 * passed on, as for a lambda. */
/* `fields`: what it says of functions held in a field counts too. */
static void fn_value_effects(Loans *c, const Iron_Node *decl, bool fields) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, decl);
    if (!s || !c->own) return;
    if (s->reads_globals) own_flag(c, &c->own->reads_globals);
    if (s->writes_globals) own_flag(c, &c->own->writes_globals);
    if (s->detaches) own_flag(c, &c->own->detaches);
    if (s->touches_guarded) own_flag(c, &c->own->touches_guarded);
    if (s->handle_lock) own_flag(c, &c->own->handle_lock);
    if (s->takes_held) own_flag(c, &c->own->takes_held);
    if (s->runs_unknown) own_flag(c, &c->own->runs_unknown);
    if (s->runs_any) own_flag(c, &c->own->runs_any);
    if (s->calls_foreign || iron_borrow_callee_foreign(s, decl)) own_flag(c, &c->own->calls_foreign);
    if (s->unfollowed_call && !c->own->unfollowed_call) {
        c->own->unfollowed_call = s->unfollowed_call;
        c->own_changed = true;
    }
    if (fields && s->unfollowed_field && !c->own->unfollowed_field) {
        c->own->unfollowed_field = s->unfollowed_field;
        c->own_changed = true;
    }
    if (iron_borrow_summary_join_globals(c->own, s, c->keep)) c->own_changed = true;
    for (int i = 0; i < s->shared_type_count; i++)
        if (iron_borrow_summary_add_shared(c->own, s->shared_types[i], c->keep))
            c->own_changed = true;
}

/* The `drop` and `copy` blocks a value may run where it is copied,
 * replaced or ended are calls the compiler inserts: what they do to
 * globals, to shared lists and to tasks, the function does (#1755). A block
 * that must run on the main thread makes the function one that must,
 * unless a closure or a task of the function's own runs it. */
static void block_effects(Loans *c, const Iron_Node *n) {
    iron_borrow_blocks_note(c->summaries, n, &c->block_reads);
    const Iron_Node **blocks = NULL;
    iron_borrow_blocks_at(n, c->block_reads, &blocks);
    for (int i = 0; i < (int)arrlen(blocks); i++) {
        if (blocks[i] == c->root) continue;
        fn_value_effects(c, blocks[i], iron_borrow_block_shown(n, blocks[i]));
        const Iron_BorrowSummary *s = iron_borrow_summary_of(c->summaries, blocks[i]);
        if (s && s->main_thread && !c->own->main_thread && arrlen(c->closures) == 0) {
            c->own->main_thread = s->main_thread;
            c->own_changed = true;
        }
    }
    arrfree(blocks);
}

static bool scan_visit(Iron_Visitor *v, Iron_Node *n) {
    Loans *c = (Loans *)v->ctx;
    if (c->blocks) block_effects(c, n);
    if (c->infer && c->own && iron_borrow_takes_held(n)) own_flag(c, &c->own->takes_held);
    if (n->kind == IRON_NODE_FOR && !c->infer && ((const Iron_ForStmt *)n)->iterable)
        hmput(c->for_iterable, (const Iron_Node *)((const Iron_ForStmt *)n)->iterable, (const Iron_Node *)n);
    if (!c->infer && (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL))
        classify_result(c, n);
    switch ((int)n->kind) {
        case IRON_NODE_IDENT: {
            Iron_FlowBinding b = iron_flow_ident_binding(n);
            int idx = binding_of(c, n);
            if (idx < 0) {
                const Iron_Symbol *sym = ((Iron_Ident *)n)->resolved_sym;
                /* A `val` global of a number, a `Bool` or a `String` is
                 * written by nobody and read by any thread. Any other
                 * is listed: a `var` is assigned, what a function or
                 * interface value hides is the thread rule's to ask
                 * about (#1467), and what a `val` reaches through a
                 * handle it holds is written through it (`g.v = 1`),
                 * which is a write of the global (#1725). */
                if (c->infer && sym && is_global_var(c, n) &&
                    (sym->is_mutable || !global_value_is_plain(sym->type)) &&
                    hmgeti(c->nonuse, (const Iron_Node *)n) < 0)
                    own_global(c, n, false);
                if (c->infer && c->own && sym && is_global_var(c, n) &&
                    iron_borrow_global_holds_handle(sym->decl_node, sym->name))
                    own_flag(c, &c->own->handle_lock);
                if (c->infer && sym && sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node &&
                    hmgeti(c->callee_ids, (const Iron_Node *)n) < 0)
                    fn_value_effects(c, sym->decl_node, true);
                break;
            }
            if (idx >= c->n) {      /* the implicit `self` */
                c->self_seen = true;
                if (!c->type[idx]) c->type[idx] = ((Iron_Ident *)n)->resolved_type;
                if (!c->type[idx] && ((Iron_Ident *)n)->resolved_sym)
                    c->type[idx] = ((Iron_Ident *)n)->resolved_sym->type;
                break;
            }
            if (b.decl->kind == IRON_NODE_VAR_DECL &&
                arena_call(c, ((const Iron_VarDecl *)b.decl)->init, "save") >= 0) {
                const Iron_Node *parent = arrlen(c->parents) ? c->parents[arrlen(c->parents) - 1] : NULL;
                if (!original_mark_use(c, n, parent)) hmput(c->changed_marks, b.decl, 1);
            }
            const Iron_Type *list = expr_type(n);
            if (list && list->kind == IRON_TYPE_ARRAY && can_carry(list->array.elem, 0)) {
                rc_list_use(c, b, n);
                const Iron_Node *parent = arrlen(c->parents) ? c->parents[arrlen(c->parents)-1] : NULL;
                const Iron_MethodCallExpr *mc = parent && parent->kind == IRON_NODE_METHOD_CALL
                                                 ? (const Iron_MethodCallExpr *)parent : NULL;
                if (mc && mc->object == n && mc->method &&
                    !iron_borrow_method_decl(c->summaries, "__Array", mc->method) &&
                    (list_result(mc) || strcmp(mc->method, "len") == 0)) {
                    if (list_result(mc) && hmgeti(c->item_sets, b.decl) < 0) {
                        int next = (int)hmlen(c->item_sets);
                        hmput(c->item_sets, b.decl, next);
                    }
                } else {
                    /* A replacement, an alias, or a call that may add a new element. */
                    hmput(c->list_escapes, b.decl, 1);
                }
            }
            if (!c->type[idx]) c->type[idx] = ((Iron_Ident *)n)->resolved_type;
            set(c->mentioned, idx);
            if (hmgeti(c->callee_ids, (const Iron_Node *)n) < 0) {
                set(c->fn_used, idx);
                const Iron_Node *parent = arrlen(c->parents) ? arrlast(c->parents) : NULL;
                if (c->fn_scope && hmgeti(c->fn_scope, b.decl) >= 0 &&
                    !(parent && parent->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)parent)->target == n))
                    hmput(c->fn_scope, b.decl, NULL);
            }
            if (c->fn_scope && arrlen(c->closures) && hmgeti(c->fn_scope, b.decl) >= 0 &&
                !inside(b.decl, arrlast(c->closures))) hmput(c->fn_scope, b.decl, NULL);
            if (arrlen(c->closures) > 0 &&
                !inside(b.decl, c->closures[arrlen(c->closures) - 1])) {
                /* The outermost closure that does not hold the declaration
                 * is the one that captures from the frame. A `val` a lambda
                 * captures by value stays an ordinary local. */
                const Iron_Node *outer = NULL;
                for (int k = (int)arrlen(c->closures) - 1;
                     k >= 0 && !inside(b.decl, c->closures[k]); k--) {
                    outer = c->closures[k];
                    struct CellUse cu = { idx, outer };
                    arrput(c->cell_uses, cu);
                }
                const Iron_Node *top = arrlast(c->closures);
                const Iron_Node *parent = arrlen(c->parents) ? arrlast(c->parents) : NULL;
                bool addressed = parent && parent->kind == IRON_NODE_UNARY &&
                    ((const Iron_UnaryExpr *)parent)->op == IRON_OP_IMPLICIT_ADDRESS;
                if (!c->infer && addressed && capture_how(top, b) == CAPTURE_COPY) {
                    ptrdiff_t at = hmgeti(c->copy_frame, top);
                    int col = at >= 0 ? c->copy_frame[at].value : param_column(c, -1, -1, false);
                    if (at < 0) hmput(c->copy_frame, top, col);
                    hmput(c->copy_use, (const Iron_Node *)n, col);
                }
                if (capture_how(outer, b) != CAPTURE_COPY) set(c->pinned, idx);
            }
            {
                int pd = (int)arrlen(c->parents);
                const Iron_Node *par = pd >= 1 ? c->parents[pd - 1] : NULL;
                if (par && par->kind == IRON_NODE_ASSIGN && c->assigned &&
                    ((const Iron_AssignStmt *)par)->target == n)
                    set(c->assigned, idx);
            }
            /* A use other than rebinding or calling a guard method can
             * hand the guard itself to code that replaces it. */
            if (c->guards) {
                ptrdiff_t at = hmgeti(c->guards, b.decl);
                const Iron_Node *parent = arrlen(c->parents) ? arrlast(c->parents) : NULL;
                if (at >= 0 && !passed_to_guard_setter(c, parent, n) &&
                    !(parent && parent->kind == IRON_NODE_METHOD_CALL &&
                    ((const Iron_MethodCallExpr *)parent)->object == n) &&
                    !(parent && parent->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)parent)->target == n))
                    c->guards[at].value = -1;
            }
            classify_ident(c, n);
            rc_note_use(c, n, idx);
            break;
        }
        case IRON_NODE_UNARY: {
            Iron_UnaryExpr *u = (Iron_UnaryExpr *)n;
            Iron_FlowPlace place;
            /* `try r`: the value and the returned error come out of r, and
             * what r borrows is not followed through them yet (#2037). A
             * Result that can hold no borrow is exact; any other is
             * reported rather than accepted. */
            if ((int)u->op == IRON_TOK_TRY && u->operand &&
                may_hold_borrow(((const Iron_ExprNode *)u->operand)->resolved_type)) {
                emit(c, u->span,
                     "the borrow checker does not follow a borrow through 'try' yet: this Result "
                     "can hold a pointer, a function value or an interface value",
                     NULL, (Iron_Span){0}, NULL,
                     "`match` on the Result and return the Err from its arm");
            }
            if (u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS && u->operand &&
                iron_flow_place_of(u->operand, &place)) {
                int top = (int)arrlen(c->closures) - 1;
                if (top >= 0 && !inside(place.root.decl, c->closures[top]) &&
                    plain_root(c, u->operand) >= 0 &&
                    capture_how(c->closures[top], place.root) == CAPTURE_COPY)
                    hmput(c->copy_addr, (const Iron_Node *)n, 1);
                add_column(c, iron_flow_binding_index(c->table, place.root));
                add_payload_column(c, iron_flow_binding_index(c->table, place.root), u->operand);
            }
            break;
        }
        case IRON_NODE_CONSTRUCT:
            scan_call(c, n);
            break;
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
                if (args[i] && args[i]->kind == IRON_NODE_LAMBDA) {
                    /* A known callee invokes its callbacks after argument evaluation.
                     * Inference and intrinsic calls keep their inline traversal. */
                    Callee k = callee_of(c, n);
                    if (c->infer || !k.decl)
                        hmput(c->arg_lambdas, (const Iron_Node *)args[i], LAMBDA_INLINE);
                    else {
                        const Iron_Param *param;
                        int slot = arg_slot(&k, i, &param);
                        if (iron_borrow_summary_param(k.s, slot)->calls)
                            hmput(c->arg_lambdas, (const Iron_Node *)args[i], LAMBDA_AT_CALL);
                    }
                    hmput(c->lambda_call, (const Iron_Node *)args[i], (const Iron_Node *)n);
                    /* A closure run by a method of an interface `var` may
                     * replace it: the call is looked at even when nothing
                     * else is borrowed. */
                    const Iron_Node *obj = n->kind == IRON_NODE_METHOD_CALL
                                               ? ((Iron_MethodCallExpr *)n)->object : NULL;
                    int recv_row = obj ? binding_of(c, obj) : -1;
                    const Iron_Type *rt = strip(var_decl_type(c, recv_row));
                    if (rt && rt->kind == IRON_TYPE_INTERFACE) add_column(c, recv_row);
                }
            if (n->kind == IRON_NODE_CALL && ((Iron_CallExpr *)n)->callee &&
                ((Iron_CallExpr *)n)->callee->kind == IRON_NODE_IDENT)
                hmput(c->callee_ids, (const Iron_Node *)((Iron_CallExpr *)n)->callee, 1);
            scan_call(c, n);
            break;
        }
        case IRON_NODE_ASSIGN: {
            if (!c->infer) break;
            Iron_AssignStmt *a = (Iron_AssignStmt *)n;
            const Iron_Node *root = root_of(a->target);
            bool in_rc;
            int written = root_slot(c, a->target, &in_rc);
            if (in_rc) c->stores_global = true;
            if (written >= 0) own_writes(c, written);
            if (is_global_var(c, root)) {
                own_global(c, root, true);
                c->stores_global = true;
                /* `g = v` writes the global and does not read it. */
                if (a->target == root && a->op == IRON_TOK_ASSIGN) {
                    hmput(c->nonuse, root, NONUSE_WRITE);
                    /* It replaces the whole value: an interface value whose
                     * method is running, for one (B3). */
                    const Iron_Symbol *sym = ((const Iron_Ident *)root)->resolved_sym;
                    if (iron_borrow_summary_assign_global(c->own, sym->decl_node, sym->name,
                                                          c->root, c->keep))
                        c->own_changed = true;
                }
            }
            /* Replacing a list the caller can see is a structural change. */
            if (a->target && a->op == IRON_TOK_ASSIGN && is_growable_list(expr_type(a->target))) {
                bool shared;
                int slot = root_slot(c, a->target, &shared);
                int row = a->target->kind == IRON_NODE_IDENT ? binding_of(c, a->target) : -1;
                if (a->target->kind == IRON_NODE_IDENT && (row < 0 || c->slot_of_row[row] < 0))
                    slot = -1;
                if (slot >= 0) fact(c, slot, IRON_BORROW_FACT_RESTRUCTURES, -1, false, n->span);
                else if (shared) shared_change(c, expr_type(a->target));
            }
            break;
        }
        case IRON_NODE_SPAWN: {
            if (!c->infer) break;
            if (!((Iron_SpawnStmt *)n)->handle_name) {
                own_flag(c, &c->own->detaches);
            } else {
                struct SpawnSite site = {
                    n, arrlen(c->parents) ? arrlast(c->parents) : NULL,
                    arrlen(c->closures) ? arrlast(c->closures) : NULL };
                arrput(c->spawned, site);
            }
            break;
        }
        case IRON_NODE_INDEX: {
            /* An element that may be lent to a call: one column stands for
             * every such borrow, since none outlives its statement. */
            const Iron_Node *obj = ((Iron_IndexExpr *)n)->object;
            if (c->elem_col < 0 && obj && is_element_step(expr_type(obj))) {
                c->elem_col = (int)arrlen(c->col_owner);
                arrput(c->col_owner, -1);
                arrput(c->col_slot, -1);
                arrput(c->col_addr, 0);
            }
            break;
        }
        case IRON_NODE_RETURN:
            /* Marked so that a summary does not take a closure's `return`
             * for the function's. */
            if (c->infer && arrlen(c->closures) > 0) hmput(c->nonuse, (const Iron_Node *)n, 1);
            break;
        case IRON_NODE_RC:
            c->has_rc_alloc = true;
            if (c->infer) c->stores_global = true;
            break;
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
            if (!c->infer && arrlen(c->parents) && arrlast(c->parents)->kind == IRON_NODE_BLOCK)
                hmput(c->decl_block, (const Iron_Node *)n, arrlast(c->parents));
            if (!c->infer && n->kind == IRON_NODE_VAR_DECL && arrlen(c->parents) &&
                arrlast(c->parents)->kind == IRON_NODE_BLOCK) {
                const Iron_Type *t = ((const Iron_VarDecl *)n)->declared_type;
                if ((t && t->kind == IRON_TYPE_FUNC) || (init && init->kind == IRON_NODE_LAMBDA))
                    hmput(c->fn_scope, (const Iron_Node *)n, arrlast(c->parents));
            }
            if (n->kind == IRON_NODE_VAR_DECL && lent_arg(c, init)) {
                int slot = (int)hmlen(c->guards);
                hmput(c->guards, (const Iron_Node *)n, slot);
            }
            if (name && init && init->kind == IRON_NODE_LAMBDA &&
                (n->kind == IRON_NODE_VAR_DECL || ((Iron_ValDecl *)n)->binding_count == 0)) {
                Iron_FlowBinding hb = { n, name };
                int holder = iron_flow_binding_index(c->table, hb);
                if (holder >= 0) hmput(c->held_by, init, holder);
            }
            if (!name || arena_call(c, init, "save") < 0) break;
            Iron_FlowBinding b = { n, name };
            int idx = iron_flow_binding_index(c->table, b);
            if (idx < 0) break;
            /* The save point borrows from its arena, allocated in or not. */
            add_column(c, arena_call(c, init, "save"));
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
            const Iron_Node *parent = arrlen(c->parents) ? arrlast(c->parents) : NULL;
            if (!c->infer && parent && parent->kind == IRON_NODE_ASSIGN) {
                const Iron_AssignStmt *as = (const Iron_AssignStmt *)parent;
                if (as->op == IRON_TOK_ASSIGN && as->value == n) {
                    const Iron_Node *holder = iron_flow_ident_binding(as->target).decl;
                    if (holder && hmget(c->fn_scope, holder)) hmput(c->cell_holder, (const Iron_Node *)n, holder);
                }
            }
            Iron_LambdaExpr *le = (Iron_LambdaExpr *)n;
            for (int i = 0; c->infer && i < le->param_count; i++)
                hmput(c->param_lambda, (const Iron_Node *)le->params[i], (const Iron_Node *)n);
            for (int i = 0; i < le->capture_count; i++)
                if (le->captures[i].is_borrowed) add_column(c, capture_binding(c, &le->captures[i]));
            break;
        }
        default:
            break;
    }
    if (arrlen(c->closures) > 0 &&
        c->closures[arrlen(c->closures) - 1]->kind == IRON_NODE_LAMBDA) {
        /* What a lambda ends of the frame around it, for the call that runs
         * it. (`free` of a captured binding in a lambda is E0212.) */
        const Iron_Node *top = c->closures[arrlen(c->closures) - 1];
        const Iron_Node *target = NULL;
        if (n->kind == IRON_NODE_METHOD_CALL) {
            Iron_MethodCallExpr *mc = (Iron_MethodCallExpr *)n;
            if (mc->object && mc->method && is_arena_type(expr_type(mc->object)) &&
                (strcmp(mc->method, "reset") == 0 || strcmp(mc->method, "restore") == 0))
                target = mc->object;
        }
        if (target && target->kind == IRON_NODE_IDENT) {
            Iron_FlowBinding tb = iron_flow_ident_binding(target);
            if (tb.decl && !inside(tb.decl, top)) {
                struct LambdaEnd le = { top, n };
                arrput(c->lambda_ends, le);
            }
        }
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

static OriginKind kind_of(Loans *c, int idx) {
    if (idx == c->self_row && idx >= 0) return KIND_PARAM;
    Iron_FlowBinding b = iron_flow_binding_at(c->table, idx);
    if (!b.decl) return KIND_OTHER;
    if (b.decl == c->root) return KIND_OTHER;   /* the global of this initializer */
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
    /* A binding initialized from a heap or arena object holds its own
     * value copy. A pointer to that copy borrows the binding's storage. */
    return KIND_STACK;
}

static void loans_free(Loans *c) {
    hmfree(c->heap_arena);
    hmfree(c->nonuse);
    hmfree(c->subject_of);
    hmfree(c->guards);
    hmfree(c->arg_lambdas);
    arrfree(c->bound_running);
    arrfree(c->cells);
    arrfree(c->ifaces_asked);
    hmfree(c->param_lambda);
    hmfree(c->bound_runs);
    hmfree(c->kept_calls);
    hmfree(c->queued);
    hmfree(c->used_results);
    arrfree(c->stale_results);
    hmfree(c->constructs);
    hmfree(c->block_reads);
    hmfree(c->item_sets);
    hmfree(c->rc_list_pushes);
    hmfree(c->list_escapes);
    hmfree(c->field_of);
    arrfree(c->cell_row);
    hmfree(c->lambda_cells);
    arrfree(c->cell_sets);
    arrfree(c->cell_writes);
    arrfree(c->frows);
    hmfree(c->copy_addr);
    hmfree(c->copy_frame);
    hmfree(c->copy_use);
    hmfree(c->lambda_call);
    hmfree(c->held_by);
    hmfree(c->callee_ids);
    arrfree(c->cell_uses);
    arrfree(c->cell_ends);
    hmfree(c->fn_scope);
    hmfree(c->cell_holder);
    hmfree(c->decl_block);
    arrfree(c->lambda_ends);
    arrfree(c->pending);
    hmfree(c->changed_marks);
    arrfree(c->marks);
    arrfree(c->rc_aggregates);
    arrfree(c->col_owner);
    arrfree(c->col_slot);
    arrfree(c->col_addr);
    iron_payload_watch_free(c->watch);
    arrfree(c->watch_col);
    hmfree(c->payload_at);
    arrfree(c->into);
    hmfree(c->into_at);
    hmfree(c->own_call);
    arrfree(c->taken_out);
    hmfree(c->for_iterable);
    hmfree(c->stale_operands);
    arrfree(c->spawned);
    arrfree(c->parents);
    arrfree(c->arenas);
    arrfree(c->closures);
}

static void *zeroed(Iron_Arena *arena, size_t size, size_t align) {
    void *p = iron_arena_alloc(arena, size ? size : 1, align);
    if (p) memset(p, 0, size);
    return p;
}

static int *minus_ones(Iron_Arena *arena, int count) {
    int *p = BORROW_ARRAY(arena, int, (size_t)count);
    for (int i = 0; i < count; i++) p[i] = -1;
    return p;
}

/* A guard whose `set` replaces the value its lock holds. */
static bool write_guard(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || !t->object.decl->name) return false;
    return strcmp(t->object.decl->name, "MutexGuard") == 0 ||
           strcmp(t->object.decl->name, "RWWriteGuard") == 0;
}

/* The rows and slots of the parameters of the function being summarized. */
static void param_rows(Loans *c, Iron_Node **params, int param_count, int recv, bool implicit_self) {
    int next = c->n + 2;
    if (implicit_self) {
        c->self_row = next++;
        c->param_slot[c->self_row] = 0;
        c->slot_of_row[c->self_row] = 0;
        c->kind[c->self_row] = KIND_PARAM;
    }
    for (int i = 0; i < param_count; i++) {
        const Iron_Param *p = (const Iron_Param *)params[i];
        if (!p || p->kind != IRON_NODE_PARAM || !p->name) continue;
        Iron_FlowBinding b = { params[i], p->name };
        int idx = iron_flow_binding_index(c->table, b);
        int slot = idx >= 0 ? iron_borrow_summary_slot(c->own, c->root, i) : -1;
        if (slot < 0) continue;
        c->param_slot[idx] = slot;
        const Iron_Type *t = strip(c->type[idx]);
        if (p->is_var) {
            /* In-out: the caller’s place now contains the final value. */
            c->slot_of_row[idx] = slot;
        } else if (t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW)) {
            c->pointee[idx] = next;
            c->slot_of_row[next] = slot;
            c->kind[next] = KIND_PARAM;
            c->type[next] = t->kind == IRON_TYPE_PTR ? t->ptr.pointee : t->view.elem;
            next++;
        } else if (i < recv || write_guard(t)) {
            /* A write guard is lent, not copied: what the body stores
             * through it reaches the caller's lock. */
            c->slot_of_row[idx] = slot;
        }
    }
}

/* One column for the storage a parameter stands for in the caller, one for
 * what the caller's value carried. Made after the scan, which finds the
 * type of the implicit `self` and whether it is mentioned at all. */
static void param_columns(Loans *c) {
    for (int row = 0; row < c->rows; row++) {
        int slot = c->param_slot[row];
        if (slot < 0) continue;
        const Iron_Type *t = strip(c->type[row]);
        if (c->pointee[row] >= 0) {
            int to = c->pointee[row];
            c->acol[row] = param_column(c, to, slot, true);
            if (!c->type[to] || can_carry(c->type[to], 0))
                c->ccol[to] = param_column(c, -1, slot, false);
            c->has_target = true;
        } else if (c->slot_of_row[row] >= 0) {
            if (row == c->self_row && !c->self_seen) continue;
            if (c->col_of[row] < 0) {
                c->col_of[row] = param_column(c, row, slot, true);
            } else {
                c->col_slot[c->col_of[row]] = slot;
                c->col_addr[c->col_of[row]] = 1;
            }
            if (!t || can_carry(t, 0)) c->ccol[row] = param_column(c, -1, slot, false);
            c->has_target = true;
        } else if (t && can_carry(t, 0)) {
            c->ccol[row] = param_column(c, -1, slot, false);
        }
    }
}

/* Can following values add anything to the summary? Only if something a
 * parameter carries can reach the result, another parameter, or a place
 * that outlives the call. */
static bool flow_needed(const Loans *c) {
    uint64_t slots = 0;
    for (int col = 0; col < (int)arrlen(c->col_slot); col++)
        if (c->col_slot[col] >= 0)
            slots |= (uint64_t)1 << (c->col_slot[col] < 63 ? c->col_slot[col] : 63);
    bool into = arrlen(c->watch_col) > 0;
    if (!slots && !into) return false;
    if (into && c->has_target) return true;
    /* An element lent to a call may be left in storage of the caller. */
    if (c->elem_col >= 0 && c->has_target) return true;
    const Iron_Node *ret_ann;
    const Iron_Type *ret;
    if (c->root->kind == IRON_NODE_FUNC_DECL) {
        ret_ann = ((const Iron_FuncDecl *)c->root)->return_type;
        ret = ((const Iron_FuncDecl *)c->root)->resolved_return_type;
    } else {
        ret_ann = ((const Iron_MethodDecl *)c->root)->return_type;
        ret = ((const Iron_MethodDecl *)c->root)->resolved_return_type;
    }
    if (ret_ann && (!ret || can_carry(ret, 0))) return true;
    if (c->stores_global || c->calls_escaping) return true;
    return c->has_target && (slots & (slots - 1)) != 0;
}

/* The analysis stopped before its end: what it found, or did not find, is
 * not a result. */
static void loans_incomplete(Loans *c) {
    if (c->infer) { if (c->own) c->own->incomplete = true; }
    else if (c->fn) c->fn->incomplete = true;
}

static const Iron_Type *binding_decl_type(const Iron_Node *d) {
    if (d->kind == IRON_NODE_VAL_DECL)
        return ((const Iron_ValDecl *)d)->binding_count > 0 ? NULL
                                                            : ((const Iron_ValDecl *)d)->declared_type;
    if (d->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)d)->declared_type;
    if (d->kind == IRON_NODE_PARAM) return ((const Iron_Param *)d)->resolved_type;
    return NULL;
}

enum { FIELD_ROWS_PER_LOCAL = 8, FIELD_ROWS_MAX = 192 };

/* Which locals get a row per field: an object stored in place (not a
 * nullable, not a container), with at most a few fields that can hold a
 * borrow. The others keep the one row, and the rule says less of them. */
static void plan_field_rows(Loans *c) {
    c->frow_first = minus_ones(c->arena, c->n > 0 ? c->n : 1);
    if (!c->frow_first) return;
    for (int i = 0; i < c->n; i++) {
        Iron_FlowBinding b = iron_flow_binding_at(c->table, i);
        const Iron_Type *t = b.decl ? binding_decl_type(b.decl) : NULL;
        if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl || t->object.elem ||
            t->object.elem2 || is_arena_type(t))
            continue;
        const Iron_ObjectDecl *od = t->object.decl;
        int carriers = 0;
        bool known = true;
        for (int k = 0; k < od->field_count && known; k++) {
            const Iron_Node *fn = od->fields[k];
            if (!fn || fn->kind != IRON_NODE_FIELD) continue;
            const Iron_Field *fd = (const Iron_Field *)fn;
            const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
            if (!ft || !fd->name) known = false;
            else if (can_carry(ft, 1)) carriers++;
        }
        if (!known || carriers < 2 || carriers > FIELD_ROWS_PER_LOCAL ||
            (int)arrlen(c->frows) + carriers > FIELD_ROWS_MAX)
            continue;
        c->frow_first[i] = c->frow_base + (int)arrlen(c->frows);
        for (int k = 0; k < od->field_count; k++) {
            const Iron_Node *fn = od->fields[k];
            if (!fn || fn->kind != IRON_NODE_FIELD) continue;
            const Iron_Field *fd = (const Iron_Field *)fn;
            const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
            if (!can_carry(ft, 1)) continue;
            char place[256];
            snprintf(place, sizeof(place), "%s.%s", b.name ? b.name : "?", fd->name);
            struct FieldRow fr = { i, fd->name, ft, iron_arena_strdup(c->arena, place, strlen(place)), -1 };
            arrput(c->frows, fr);
        }
    }
}

static bool lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA) *(bool *)v->ctx = true;
    return !*(bool *)v->ctx;
}
static void lambda_leave(Iron_Visitor *v, Iron_Node *n) { (void)v; (void)n; }

/* A closure that reads `x.b` of a `var` runs later, and what `x` was given
 * whole counts then even when `x.a` was stored between: each field row gets
 * a second one, its rest row, that only the cells read (keep_rest). */
static void plan_rest_rows(Loans *c) {
    int count = (int)arrlen(c->frows);
    bool found = false;
    Iron_Visitor v = { &found, lambda_visit, lambda_leave };
    if (count) iron_ast_walk(c->root, &v);
    if (!found) return;
    c->rest_row = minus_ones(c->arena, c->frow_base + 2 * count);
    if (!c->rest_row) return;
    for (int k = 0; k < count; k++) {
        struct FieldRow fr = c->frows[k];
        if (!*fr.field) continue;   /* the row of a place */
        c->rest_row[c->frow_base + k] = c->frow_base + (int)arrlen(c->frows);
        fr.rest_of = fr.owner;
        fr.owner = -1;
        arrput(c->frows, fr);
    }
}

/* Does the row merge origins from more than one possible pointer slot? */
static bool rc_aggregate(const Iron_Type *t, int depth) {
    t = strip(t);
    if (!t || depth >= 6) return true;
    if (t->kind == IRON_TYPE_PTR || !can_carry(t, depth)) return false;
    /* A closure is read as a whole: when it runs, by what it captured. So
     * is a task, which reads what it uses until it is awaited. */
    if (t->kind == IRON_TYPE_FUNC || is_task_type(t)) return false;
    /* A tuple with one part that can hold a pointer, and an enum none of
     * whose variants has more than one such payload, hold one pointer at a
     * time: the row is that pointer's. */
    if (t->kind == IRON_TYPE_TUPLE) {
        const Iron_Type *slot = NULL;
        for (int i = 0; i < t->tuple.elem_count; i++) {
            if (!can_carry(t->tuple.elem_types[i], depth + 1)) continue;
            if (slot) return true;
            slot = t->tuple.elem_types[i];
        }
        return slot && rc_aggregate(slot, depth + 1);
    }
    if (t->kind == IRON_TYPE_ENUM) {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed || !t->enu.variant_payload_types) return true;
        for (int v = 0; v < ed->variant_count; v++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[v];
            if (!ev || ev->kind != IRON_NODE_ENUM_VARIANT) return true;
            if (ev->payload_count && !t->enu.variant_payload_types[v]) return true;
            const Iron_Type *slot = NULL;
            for (int p = 0; p < ev->payload_count; p++) {
                const Iron_Type *pt = t->enu.variant_payload_types[v][p];
                if (!pt) return true;
                if (!can_carry(pt, depth + 1)) continue;
                if (slot) return true;
                slot = pt;
            }
            if (slot && rc_aggregate(slot, depth + 1)) return true;
        }
        return false;
    }
    if (t->kind != IRON_TYPE_OBJECT || !t->object.decl || t->object.elem || t->object.elem2)
        return true;
    const Iron_Type *slot = NULL;
    for (int i = 0; i < t->object.decl->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)t->object.decl->fields[i];
        if (!f || f->kind != IRON_NODE_FIELD) continue;
        const Iron_Type *ft = f->resolved_type ? f->resolved_type : f->field_type_cached;
        if (!ft) return true;
        if (!can_carry(ft, depth + 1)) continue;
        if (slot) return true;
        slot = ft;
    }
    return slot && rc_aggregate(slot, depth + 1);
}

static void probe_start(Loans *c, const Iron_Node *run_root);
static void probe_done(Loans *c, bool ok);

/* Does a call of the body hand over a place of interface type, or give a
 * pointer into the value of one? */
typedef struct { const Iron_BorrowSummaries *summaries; bool found; } PlaceScan;

static bool interface_place_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = &((PlaceScan *)v->ctx)->found;
    if (*found) return false;
    Iron_Node **args = NULL;
    int argc = 0;
    const Iron_Node *recv = NULL;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        recv = ((const Iron_MethodCallExpr *)n)->object;
        args = ((const Iron_MethodCallExpr *)n)->args;
        argc = ((const Iron_MethodCallExpr *)n)->arg_count;
    } else if (n->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)n)->args;
        argc = ((const Iron_CallExpr *)n)->arg_count;
    } else {
        return true;
    }
    const Iron_BorrowSummaries *table = ((PlaceScan *)v->ctx)->summaries;
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, iron_borrow_callee_of(table, n));
    if (s && s->into_count) *found = true;
    for (int i = -1; i < argc && !*found; i++) {
        const Iron_Node *x = i < 0 ? recv : args[i];
        if (x && x->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)x)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
            x = ((const Iron_UnaryExpr *)x)->operand;
        const Iron_Type *t = x && x->kind != IRON_NODE_LAMBDA ? strip(expr_type(x)) : NULL;
        if (t && t->kind == IRON_TYPE_INTERFACE) *found = true;
        /* An element of a growable list that is lent to the call: what the
         * call leaves behind is stale when it has returned. */
        while (x && !*found && (x->kind == IRON_NODE_FIELD_ACCESS || x->kind == IRON_NODE_INDEX)) {
            const Iron_Node *obj = x->kind == IRON_NODE_FIELD_ACCESS
                                       ? ((const Iron_FieldAccess *)x)->object
                                       : ((const Iron_IndexExpr *)x)->object;
            if (x->kind == IRON_NODE_INDEX && obj && is_element_step(expr_type(obj))) *found = true;
            x = obj;
        }
    }
    return !*found;
}

static bool hands_interface_place(const Iron_BorrowSummaries *summaries, Iron_Node *root) {
    PlaceScan scan = { summaries, false };
    Iron_Visitor v = { &scan, interface_place_visit, NULL };
    iron_ast_walk(root, &v);
    return scan.found;
}

/* The assignments a lambda makes to a `var` it shares. */
static bool cell_write_visit(Iron_Visitor *v, Iron_Node *n) {
    CellScan *x = (CellScan *)v->ctx;
    Loans *c = x->c;
    if (n->kind == IRON_NODE_LAMBDA) arrput(x->parents, n);
    if (n->kind != IRON_NODE_ASSIGN || !arrlen(x->parents)) return true;
    const Iron_AssignStmt *a = (const Iron_AssignStmt *)n;
    if (a->op != IRON_TOK_ASSIGN || !a->target || !a->value) return true;
    int idx = plain_root(c, a->target);
    if (idx < 0 || idx >= c->n || c->cell_wr[idx] < 0 ||
        inside(iron_flow_binding_at(c->table, idx).decl, arrlast(x->parents))) return true;
    struct CellWrite cw = { idx, arrlast(x->parents), a };
    arrput(c->cell_writes, cw);
    return true;
}

static void cell_write_leave(Iron_Visitor *v, Iron_Node *n) {
    CellScan *x = (CellScan *)v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) (void)arrpop(x->parents);
}

static int cell_column(Loans *c, int row) {
    arrput(c->cell_row, row);
    c->cell_count++;
    return param_column(c, -1, -1, false);
}

/* The columns of the `var`s that closures share and that can hold a borrow:
 * made after the scan, before those of the `rc` objects, which stay last. */
static void plan_cells(Loans *c) {
    c->cell_rd = minus_ones(c->arena, c->rows);
    c->cell_wr = minus_ones(c->arena, c->rows);
    c->cell_first = (int)arrlen(c->col_owner);
    for (int idx = 0; idx < c->n; idx++) {
        if (!test(c->pinned, idx)) continue;
        const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
        bool variable = d->kind == IRON_NODE_VAR_DECL ||
                        (d->kind == IRON_NODE_PARAM && ((const Iron_Param *)d)->is_var);
        OriginKind kind = kind_of(c, idx);
        if (!variable || kind == KIND_MARK || is_arena_type(c->type[idx])) continue;
        if (kind != KIND_ARENA_VALUE && c->type[idx] && !can_carry(c->type[idx], 0)) continue;
        c->cell_rd[idx] = cell_column(c, idx);
        c->cell_wr[idx] = cell_column(c, idx);
        for (int r = c->frow_first ? c->frow_first[idx] : -1;
             r >= 0 && r < c->rows && c->frows[r - c->frow_base].owner == idx; r++)
            c->cell_rd[r] = cell_column(c, r);
    }
    if (!c->cell_count) return;
    CellScan x = { .c = c };
    Iron_Visitor v = { &x, cell_write_visit, cell_write_leave };
    iron_ast_walk(c->root, &v);
    arrfree(x.parents);
}

static void loans_run(Loans *c) {
    Iron_Node *root = c->root;
    Iron_Arena *arena = c->arena;
    c->self_row = -1;
    c->elem_col = -1;
    c->table = iron_flow_bindings(root, arena);
    if (!c->table) return;
    c->n = iron_flow_binding_count(c->table);
    /* Nothing to follow without a binding, but an operand that points into
     * the value of an interface place (stale_operands). */
    if (c->n == 0 && !c->infer && !hands_interface_place(c->summaries, root)) return;

    Iron_Node **params;
    int param_count, recv = 0;
    bool implicit_self = false;
    if (root->kind == IRON_NODE_FUNC_DECL) {
        params = ((Iron_FuncDecl *)root)->params;
        param_count = ((Iron_FuncDecl *)root)->param_count;
    } else if (root->kind == IRON_NODE_METHOD_DECL) {
        Iron_MethodDecl *md = (Iron_MethodDecl *)root;
        params = md->params;
        param_count = md->param_count;
        recv = iron_method_recv_count(md);
        implicit_self = !md->is_static && recv == 0;
    } else {
        /* The initializer of a global: no parameter and no receiver. */
        params = NULL;
        param_count = 0;
    }

    /* The bindings, the returned value, what the function left outside, and
     * for a summary what its parameters stand for. */
    uint64_t row_count = (uint64_t)c->n + 2 + (c->infer ? (uint64_t)param_count + 1 : 0);
    c->out_row = c->n + 1;
    if (row_count > (uint64_t)INT_MAX - 2 * FIELD_ROWS_MAX - IRON_PLACE_LIMIT)
        iron_oom_abort("borrow loan rows");
    c->rows = (int)row_count;
    c->frow_base = c->rows;
    if (!c->infer) {
        plan_field_rows(c);
        if ((!c->fn || !iron_places_generic(c->fn->decl)) && places_matter(c))
            c->agg_places = iron_local_places(root, c->table, c->program, c->summaries, place_wanted,
                                          c, arena);
        plan_place_rows(c);
        plan_rest_rows(c);
    }
    c->rows = c->frow_base + (int)arrlen(c->frows);
    c->row_words = c->rows / 64 + (c->rows % 64 != 0);
    size_t rows = (size_t)c->rows;
    c->col_of = minus_ones(arena, c->rows);
    c->pointee = minus_ones(arena, c->rows);
    c->payload_col = minus_ones(arena, c->rows);
    c->rc_col = minus_ones(arena, c->rows);
    c->rc_state = BORROW_ARRAY(arena, uint8_t, rows);
    c->rc_field = BORROW_ARRAY(arena, const char *, rows);
    c->param_slot = minus_ones(arena, c->rows);
    c->slot_of_row = minus_ones(arena, c->rows);
    c->acol = minus_ones(arena, c->rows);
    c->ccol = minus_ones(arena, c->rows);
    c->kind = BORROW_ARRAY(arena, uint8_t, rows);
    c->type = BORROW_ARRAY(arena, const Iron_Type *, rows);
    c->pinned = BORROW_ARRAY(arena, uint64_t, (size_t)c->row_words);
    c->fn_used = BORROW_ARRAY(arena, uint64_t, (size_t)c->row_words);
    c->mentioned = BORROW_ARRAY(arena, uint64_t, (size_t)c->row_words);
    c->assigned = BORROW_ARRAY(arena, uint64_t, (size_t)c->row_words);
    c->var_params = BORROW_ARRAY(arena, uint64_t, (size_t)c->row_words);
    for (int i = 0; i < param_count; i++) {
        const Iron_Param *p = (const Iron_Param *)params[i];
        if (!p || p->kind != IRON_NODE_PARAM || !p->name || !p->is_var) continue;
        Iron_FlowBinding b = { params[i], p->name };
        int idx = iron_flow_binding_index(c->table, b);
        if (idx >= 0) set(c->var_params, idx);
    }
    for (int i = 0; i < c->n; i++) {
        const Iron_Node *d = iron_flow_binding_at(c->table, i).decl;
        c->type[i] = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->declared_type
                   : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->declared_type
                   : d->kind == IRON_NODE_PARAM    ? ((const Iron_Param *)d)->resolved_type
                                                   : NULL;
        if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count > 0)
            c->type[i] = NULL;   /* the tuple's type, not the binding's */
    }
    if (c->infer) param_rows(c, params, param_count, recv, implicit_self);

    /* Nothing is borrowed in most functions: look before building a state. */
    Iron_Visitor scan = { c, scan_visit, scan_leave };
    iron_ast_walk(root, &scan);
    for (int i = (int)arrlen(c->marks) - 1; i >= 0; i--) {
        const Iron_Node *decl = iron_flow_binding_at(c->table, c->marks[i]).decl;
        if (hmgeti(c->changed_marks, decl) >= 0) arrdelswap(c->marks, i);
    }
    if (c->infer) {
        /* `detaches`: a task not awaited on every way out (6.9.9). */
        for (int i = 0; i < (int)arrlen(c->spawned) && !c->own->detaches; i++) {
            const struct SpawnSite *site = &c->spawned[i];
            Iron_Node *body = (Iron_Node *)(site->body ? site->body : root);
            if (!iron_borrow_task_awaited(body, site->spawn, site->handle, c->cancel))
                own_flag(c, &c->own->detaches);
        }
        param_columns(c);
        if (!flow_needed(c)) return;
    }
    if (arrlen(c->col_owner) > 0 || c->has_rc_alloc) plan_cells(c);
    /* An `rc` object one local alone holds, and that something borrows from. */
    for (int i = 0; !c->infer && i < c->n; i++) {
        if (c->rc_state[i] != RC_SOLE_BORROWED) continue;
        c->rc_col[i] = (int)arrlen(c->col_owner);
        arrput(c->col_owner, i);
        arrput(c->col_slot, -1);
        arrput(c->col_addr, 0);
    }
    if (!c->infer && c->has_rc_alloc) {
        c->rc_locals = iron_rc_locals(root, NULL, c->summaries, c->agg_places, arena);
        c->rc_first = (int)arrlen(c->col_owner);
        for (int i = 0; i < iron_rc_sites(c->rc_locals); i++) {
            const Iron_Node *d = iron_rc_owner(c->rc_locals, i);
            const char *name = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->name
                                                             : ((const Iron_VarDecl *)d)->name;
            int owner = iron_flow_binding_index(c->table, (Iron_FlowBinding){d, name});
            arrput(c->col_owner, owner);
            arrput(c->col_slot, -1);
            arrput(c->col_addr, 0);
        }
    }
    if (iron_rc_sites(c->rc_locals)) {
        for (int row = 0; row < c->rows; row++) {
            if (row == c->n) continue;
            const Iron_Type *t = is_frow(c, row) ? c->frows[row - c->frow_base].type : c->type[row];
            const Iron_Node *d = row < c->n ? iron_flow_binding_at(c->table, row).decl : NULL;
            /* A weak handle does not change which object the list's one
             * pointer is into: a strong handle made from it later is not
             * counted as a holder, as for a pointer held directly. */
            if (d && hmget(c->rc_list_pushes, d) == 1) continue;
            if (rc_aggregate(t, 0)) arrput(c->rc_aggregates, row);
        }
    }
    if (arrlenu(c->col_owner) > INT_MAX) iron_oom_abort("borrow loan columns");
    c->cols = (int)arrlen(c->col_owner);
    if (c->cols == 0 && !c->checks_short_args) return;
    c->col_words = c->cols / 64 + (c->cols % 64 != 0);
    if (!c->col_words) c->col_words = 1;  /* a callback check can run without any caller loans */
    /* The common-element sets of lists follow the matrix, one column set each. */
    c->state_bytes = iron_loan_state_bytes(rows + (size_t)hmlen(c->item_sets), (size_t)c->col_words,
                                           (size_t)c->row_words);
    if (c->track_call_pointers) {
        c->stable_ptrs = BORROW_ARRAY(arena, uint64_t, (size_t)c->row_words);
        for (int i = 0; i < c->n; i++) {
            const Iron_Type *type = strip(c->type[i]);
            if (iron_flow_binding_at(c->table, i).decl->kind == IRON_NODE_VAL_DECL &&
                type && type->kind == IRON_TYPE_PTR) set(c->stable_ptrs, i);
        }
        c->expired_offset = c->state_bytes / sizeof(uint64_t);
        size_t bytes = (size_t)c->row_words * sizeof(uint64_t);
        if (c->state_bytes > SIZE_MAX - bytes) iron_oom_abort("borrow call pointer rows");
        c->state_bytes += bytes;
    }
    c->guard_offset = c->state_bytes;
    size_t guards = (size_t)hmlen(c->guards);
    if (guards > (SIZE_MAX - c->state_bytes) / sizeof(const Iron_Node *))
        iron_oom_abort("borrow guard slots");
    c->state_bytes += guards * sizeof(const Iron_Node *);
    c->rc_offset = c->state_bytes;
    size_t rc_bytes = iron_rc_bytes(c->rc_locals);
    if (rc_bytes > SIZE_MAX - c->state_bytes) iron_oom_abort("borrow rc holder sets");
    c->state_bytes += rc_bytes;
    cond_plan(c);
    for (int i = 0; i < c->n; i++) c->kind[i] = (uint8_t)kind_of(c, i);
    if (!c->infer) find_dying_cells(c);

    c->reported = BORROW_ARRAY(arena, uint64_t, (size_t)c->row_words);
    c->dangle = BORROW_ARRAY(arena, Dangle, rows);
    c->via = BORROW_ARRAY(arena, Via, rows);
    Iron_FlowClient client = { c, c->state_bytes,
                               ls_init, ls_copy, ls_join, ls_declare, ls_expr, ls_stmt,
                               ls_scope_exit, ls_closure, NULL, NULL, NULL };
    probe_start(c, root);
    c->run_root = root;
    bool ok = iron_flow_run_assuming(&client, root, arena, c->cancel, ls_assume);
    /* Closures found on the way; analyzing one may find more. What a
     * closure does when it runs later says nothing about the call that
     * made it, so a summary does not look. */
    for (int i = 0; ok && !c->infer && i < (int)arrlen(c->pending); i++) {
        c->cur_return = NULL;
        c->run_root = c->pending[i];
        probe_start(c, c->pending[i]);
        ok = iron_flow_run_assuming(&client, c->pending[i], arena, c->cancel, ls_assume);
    }
    probe_done(c, ok);
    if (!ok) loans_incomplete(c);
}

void iron_borrow_rule_loans(Iron_BorrowFunc *fn, Iron_Program *program,
                            Iron_BorrowSummaries *summaries, Iron_Arena *arena,
                            Iron_DiagList *diags, const _Atomic bool *cancel_flag) {
    if (!fn || !fn->decl || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    Iron_Node *root = (Iron_Node *)fn->decl;
    if (root->kind != IRON_NODE_FUNC_DECL && root->kind != IRON_NODE_METHOD_DECL &&
        root->kind != IRON_NODE_VAL_DECL && root->kind != IRON_NODE_VAR_DECL) return;

    Loans c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.program = program;
    c.summaries = summaries;
    c.arena = arena;
    c.diags = diags;
    c.cancel = cancel_flag;
    c.root = root;
    loans_run(&c);
    loans_free(&c);
}

/* ── A setter that replaces what its receiver held ───────────────────────── */

static bool has_return_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_RETURN) *(bool *)v->ctx = true;
    return !*(bool *)v->ctx;
}

static bool has_return(const Iron_Node *n) {
    bool found = false;
    Iron_Visitor v = { &found, has_return_visit, NULL };
    if (n) iron_ast_walk((Iron_Node *)n, &v);
    return found;
}

typedef struct { const char *field; bool found; } SelfRead;

/* A mention of `self` that is not `self.g` for another field `g`. */
static bool self_read_visit(Iron_Visitor *v, Iron_Node *n) {
    SelfRead *r = (SelfRead *)v->ctx;
    if (r->found) return false;
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)n;
        if (fa->object && fa->object->kind == IRON_NODE_IDENT &&
            ((const Iron_Ident *)fa->object)->name &&
            strcmp(((const Iron_Ident *)fa->object)->name, "self") == 0) {
            if (!fa->field || strcmp(fa->field, r->field) == 0) r->found = true;
            return false;               /* `self.g`: not a use of `self` as a whole */
        }
        return true;
    }
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->name &&
        strcmp(((const Iron_Ident *)n)->name, "self") == 0)
        r->found = true;
    return !r->found;
}

/* `self.f = p` as the last thing a method does (a `return` without a call
 * may follow), with no `return` before it, where `f` is the only field of
 * the object that can hold a borrow and `p` is a parameter: whatever the
 * receiver carried before the call is gone, and it carries what `p` does.
 * The caller then replaces the receiver's loans instead of adding to them
 * (`s.set(&inner)` then `s.set(&outer)` no longer borrows from `inner`).
 * Nothing is claimed for an object another one extends: a value of the
 * extending type has fields this body does not assign. */
void iron_borrow_replaces_infer(const Iron_Node *decl, Iron_BorrowSummary *s,
                                const Iron_Program *program) {
    if (!decl || !s || s->declared || decl->kind != IRON_NODE_METHOD_DECL || !program) return;
    const Iron_MethodDecl *md = (const Iron_MethodDecl *)decl;
    if (md->is_init || md->is_static || md->is_drop || md->is_copy || !md->type_name ||
        !md->body || md->body->kind != IRON_NODE_BLOCK)
        return;
    int self = iron_borrow_summary_self_slot(s);
    if (self < 0 || self >= IRON_BORROW_SUMMARY_MAX_SLOTS) return;

    const Iron_ObjectDecl *od = NULL;
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *cand = (const Iron_ObjectDecl *)d;
        if (cand->extends_name && strcmp(cand->extends_name, md->type_name) == 0) return;
        if (cand->name && strcmp(cand->name, md->type_name) == 0) {
            if (od) return;             /* two declarations of the name: a patch */
            od = cand;
        }
    }
    if (!od || od->extends_name) return;
    const char *only = NULL;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Node *fn = od->fields[i];
        if (!fn || fn->kind != IRON_NODE_FIELD) continue;
        const Iron_Field *fd = (const Iron_Field *)fn;
        const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
        if (!ft) return;                /* not resolved: nothing is claimed */
        if (!can_carry(ft, 1)) continue;
        if (only) return;
        only = fd->name;
    }
    if (!only) return;

    const Iron_Block *body = (const Iron_Block *)md->body;
    int last = body->stmt_count - 1;
    if (last >= 0 && body->stmts[last] && body->stmts[last]->kind == IRON_NODE_RETURN) {
        const Iron_Node *v = ((const Iron_ReturnStmt *)body->stmts[last])->value;
        if (v && v->kind != IRON_NODE_IDENT && v->kind != IRON_NODE_INT_LIT &&
            v->kind != IRON_NODE_BOOL_LIT)
            return;
        last--;
    }
    if (last < 0) return;
    const Iron_Node *st = body->stmts[last];
    if (!st || st->kind != IRON_NODE_ASSIGN) return;
    const Iron_AssignStmt *as = (const Iron_AssignStmt *)st;
    if (as->op != IRON_TOK_ASSIGN || !as->target || !as->value ||
        as->target->kind != IRON_NODE_FIELD_ACCESS || as->value->kind != IRON_NODE_IDENT)
        return;
    const Iron_FieldAccess *fa = (const Iron_FieldAccess *)as->target;
    if (!fa->field || strcmp(fa->field, only) != 0 || !fa->object ||
        fa->object->kind != IRON_NODE_IDENT)
        return;
    const Iron_Ident *recv = (const Iron_Ident *)fa->object;
    /* `self` is a keyword: no other binding has the name. */
    if (!recv->name || strcmp(recv->name, "self") != 0) return;
    /* Nothing before it leaves early, reads the field or hands `self` on:
     * what the receiver held is replaced without having been looked at. */
    for (int i = 0; i < last; i++) {
        if (has_return(body->stmts[i])) return;
        SelfRead r = { only, false };
        Iron_Visitor v = { &r, self_read_visit, NULL };
        iron_ast_walk(body->stmts[i], &v);
        if (r.found) return;
    }
    const Iron_Symbol *sym = ((const Iron_Ident *)as->value)->resolved_sym;
    if (!sym || !sym->decl_node) return;
    for (int i = 0; i < md->param_count; i++) {
        if (md->params[i] != sym->decl_node) continue;
        int slot = iron_borrow_summary_slot(s, decl, i);
        if (slot < 0 || slot == self) return;
        s->params[slot].replaces |= (uint64_t)1 << self;
        return;
    }
}

bool iron_borrow_loans_infer(const Iron_Node *decl, Iron_Program *program,
                             Iron_BorrowSummaries *summaries, Iron_Arena *keep,
                             Iron_Arena *scratch_arena, const _Atomic bool *cancel_flag) {
    if (!decl || (decl->kind != IRON_NODE_FUNC_DECL && decl->kind != IRON_NODE_METHOD_DECL))
        return false;
    Iron_BorrowSummary *own = iron_borrow_summary_mut(summaries, decl);
    if (!own || own->declared) return false;

    Loans c;
    memset(&c, 0, sizeof(c));
    c.infer = true;
    c.blocks = iron_borrow_operand_any_blocks();
    c.own = own;
    c.keep = keep;
    c.program = program;
    c.summaries = summaries;
    c.arena = scratch_arena;
    c.cancel = cancel_flag;
    c.root = (Iron_Node *)decl;
    loans_run(&c);
    loans_free(&c);
    return c.own_changed;
}

/* ── `iron check --why`: the live loans at a line ────────────────────────── */

/* The state the flow has right after the code of the line: the state at the
 * first event of the code after it, in the order the final pass runs, that
 * is not in a block the line is outside of (the other branch of an `if`, a
 * later block). When the line is the last code of the body, the state at
 * the last event before it. */
typedef struct Probe {
    uint32_t         line, col;     /* col 0: the whole line */
    uint32_t         at_line, at_col;   /* the position asked about (the closure it is in) */
    const Iron_Node *closure;       /* the innermost closure holding the line, or NULL */
    bool             active, started;
    const Iron_Node **outside;      /* stb_ds: blocks that do not contain the line */
    void            *after, *before;
    bool             have_after, have_before;
    uint32_t         before_line, before_col;
    Iron_Span       *set_at, *after_set, *before_set;   /* per row */
    bool             incomplete;
} Probe;

static bool pos_le(uint32_t l1, uint32_t c1, uint32_t l2, uint32_t c2) {
    return l1 < l2 || (l1 == l2 && c1 <= c2);
}

static bool span_has_line(Iron_Span s, uint32_t line, uint32_t col) {
    uint32_t el = s.end_line ? s.end_line : s.line;
    if (line < s.line || line > el) return false;
    if (col && line == s.line && col < s.col) return false;
    if (col && line == el && col > s.end_col) return false;
    return true;
}

typedef struct { Probe *p; const Iron_Node *closure; } ProbeScan;

static bool probe_visit(Iron_Visitor *v, Iron_Node *n) {
    ProbeScan *ps = (ProbeScan *)v->ctx;
    bool holds = span_has_line(n->span, ps->p->line, ps->p->col);
    if (n->kind == IRON_NODE_BLOCK && !holds) arrput(ps->p->outside, n);
    if ((n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) &&
        span_has_line(n->span, ps->p->at_line, ps->p->at_col))
        ps->closure = n;
    return true;
}

static void probe_start(Loans *c, const Iron_Node *run_root) {
    Probe *p = c->probe;
    if (!p) return;
    if (!p->started) {
        p->started = true;
        ProbeScan ps = { p, NULL };
        Iron_Visitor v = { &ps, probe_visit, NULL };
        iron_ast_walk(c->root, &v);
        p->closure = ps.closure;
        size_t rows = (size_t)c->rows;
        p->after = iron_arena_alloc(c->arena, c->state_bytes, 8);
        p->before = iron_arena_alloc(c->arena, c->state_bytes, 8);
        p->set_at = BORROW_ARRAY(c->arena, Iron_Span, rows);
        p->after_set = BORROW_ARRAY(c->arena, Iron_Span, rows);
        p->before_set = BORROW_ARRAY(c->arena, Iron_Span, rows);
    }
    p->active = p->closure ? run_root == p->closure : run_root == c->root;
}

static void probe_done(Loans *c, bool ok) {
    if (c->probe) c->probe->incomplete = !ok;
}

static void probe_set(Loans *c, Iron_Flow *f, int row, Iron_Span at) {
    Probe *p = c->probe;
    if (!p || !p->set_at || !iron_flow_final(f) || row < 0 || row >= c->rows) return;
    p->set_at[row] = at;
    if (row < c->n && c->frow_first && c->frow_first[row] >= 0)
        for (int r = c->frow_first[row]; r < c->rows && c->frows[r - c->frow_base].owner == row; r++)
            p->set_at[r] = at;
}

static void probe_event(Loans *c, Iron_Flow *f, const void *state, const Iron_Node *n) {
    Probe *p = c->probe;
    if (!p || !p->active || !p->after || !n || !iron_flow_final(f) || n->span.line == 0) return;
    size_t rows = (size_t)c->rows;
    uint32_t sl = n->span.line, sc = n->span.col;
    bool after = p->col ? !pos_le(sl, sc, p->line, p->col) : sl > p->line;
    if (after) {
        if (p->have_after) return;
        for (int i = 0; i < (int)arrlen(p->outside); i++)
            if (inside(n, p->outside[i])) return;
        memcpy(p->after, state, c->state_bytes);
        memcpy(p->after_set, p->set_at, rows * sizeof(Iron_Span));
        p->have_after = true;
        return;
    }
    if (p->have_before && !pos_le(p->before_line, p->before_col, sl, sc)) return;
    memcpy(p->before, state, c->state_bytes);
    memcpy(p->before_set, p->set_at, rows * sizeof(Iron_Span));
    p->have_before = true;
    p->before_line = sl;
    p->before_col = sc;
}

/* Every identifier of the body after the line that reads binding `idx`;
 * those in a `defer` registered before it run when its block ends. */
typedef struct {
    Loans           *c;
    int              idx;
    uint32_t         line, col;
    const Iron_Node *use, *deferred;
    const Iron_Node *in_defer;
} UseScan;

static bool use_visit(Iron_Visitor *v, Iron_Node *n) {
    UseScan *u = (UseScan *)v->ctx;
    if (n->kind == IRON_NODE_DEFER && !u->in_defer) u->in_defer = n;
    if (n->kind != IRON_NODE_IDENT || binding_of(u->c, n) != u->idx) return true;
    bool later = u->col ? !pos_le(n->span.line, n->span.col, u->line, u->col)
                        : n->span.line > u->line;
    if (u->in_defer && inside(n, u->in_defer)) {
        if (u->in_defer->span.line <= u->line && !u->deferred) u->deferred = n;
        if (!later) return true;
    }
    if (later && (!u->use || !pos_le(u->use->span.line, u->use->span.col, n->span.line,
                                     n->span.col)))
        u->use = n;
    return true;
}

static void use_leave(Iron_Visitor *v, Iron_Node *n) {
    UseScan *u = (UseScan *)v->ctx;
    if (n == u->in_defer) u->in_defer = NULL;
}

/* The innermost block of the body that holds `decl`. */
typedef struct { const Iron_Node *decl, *best; } BlockScan;

static bool block_visit(Iron_Visitor *v, Iron_Node *n) {
    BlockScan *b = (BlockScan *)v->ctx;
    if (n->kind == IRON_NODE_BLOCK && inside(b->decl, n) && (!b->best || inside(n, b->best)))
        b->best = n;
    return true;
}

static const char *origin_kind(const Loans *c, int col, int owner) {
    if (col >= 0 && c->col_slot && col < (int)arrlen(c->col_slot) && c->col_slot[col] >= 0)
        return "caller";
    if (col >= 0 && col == c->elem_col) return "element";
    if (col >= 0 && c->rc_first && col >= c->rc_first) return "shared";
    if (owner < 0 || owner >= c->n) return "unknown";
    switch ((OriginKind)c->kind[owner]) {
    case KIND_STACK: return "local";
    case KIND_PARAM: return "parameter";
    case KIND_HEAP: return "heap";
    case KIND_ARENA_VALUE: return "arena value";
    case KIND_MARK: return "save point";
    case KIND_OTHER: return "unknown";
    }
    return "unknown";
}

static const char *carrier_of(const Loans *c, int row) {
    if (is_frow(c, row)) return "field";
    if (row >= c->n) return "binding";
    const Iron_Node *d = iron_flow_binding_at(c->table, row).decl;
    const Iron_Node *init = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
                          : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
    if (init && init->kind == IRON_NODE_SPAWN) return "task";
    if (init && init->kind == IRON_NODE_LAMBDA) return "closure";
    const Iron_Type *t = strip(c->type[row]);
    if (t && t->kind == IRON_TYPE_FUNC) return "closure";
    return "binding";
}

/* Is binding `idx` in scope at the line, and read after it? Sets the
 * reason it is still live. */
static bool live_after(Loans *c, int idx, Iron_WhyLoan *w) {
    Probe *p = c->probe;
    const Iron_Node *decl = iron_flow_binding_at(c->table, idx).decl;
    BlockScan bs = { decl, NULL };
    Iron_Visitor bv = { &bs, block_visit, NULL };
    iron_ast_walk(c->root, &bv);
    if (decl->kind != IRON_NODE_PARAM) {
        if (bs.best && !span_has_line(bs.best->span, p->line, 0)) return false;
        if (decl->span.line > p->line) return false;
    }
    UseScan u = { c, idx, p->line, p->col, NULL, NULL, NULL };
    Iron_Visitor uv = { &u, use_visit, use_leave };
    iron_ast_walk(c->root, &uv);
    if (u.use) {
        w->live = "use";
        w->live_at = u.use->span;
    } else if (u.deferred) {
        w->live = "defer";
        w->live_at = u.deferred->span;
    } else if (idx < c->n && has_drop(c, idx)) {
        w->live = "drop";
        w->live_at = bs.best ? end_of(bs.best) : decl->span;
    } else {
        return false;   /* nothing reads it again: the loan is over */
    }
    return true;
}

static Iron_WhyOrigin origin_of_binding(Loans *c, int owner, int col) {
    Iron_WhyOrigin o;
    memset(&o, 0, sizeof(o));
    o.kind = origin_kind(c, col, owner);
    if (owner >= 0 && owner < c->n) {
        o.name = iron_flow_binding_at(c->table, owner).name;
        o.decl = iron_flow_binding_at(c->table, owner).decl->span;
    } else {
        o.name = col >= 0 && col == c->elem_col && c->elem_list ? c->elem_list : "?";
    }
    return o;
}

static void put_loan(Loans *c, Iron_WhyLoan **loans, Iron_WhyLoan *w, Iron_WhyOrigin *origins) {
    int n = (int)arrlen(origins);
    w->origins = BORROW_ARRAY(c->arena, Iron_WhyOrigin, (size_t)(n ? n : 1));
    if (n) memcpy(w->origins, origins, sizeof(Iron_WhyOrigin) * (size_t)n);
    w->origin_count = n;
    arrput(*loans, *w);
}

static void probe_collect(Loans *c, Iron_BorrowWhy *out) {
    Probe *p = c->probe;
    const void *state = p->have_after ? p->after : p->have_before ? p->before : NULL;
    const Iron_Span *set_at = p->have_after ? p->after_set : p->before_set;
    out->incomplete = p->incomplete;
    Iron_WhyLoan *loans = NULL;
    uint64_t *listed = BORROW_ARRAY(c->arena, uint64_t, (size_t)c->row_words);
    for (int row = 0; state && row < c->rows; row++) {
        if (row == c->n || (row > c->n && !is_frow(c, row) && row != c->self_row)) continue;
        const uint64_t *l = row_loans(c, (void *)state, row);
        if (!any(c, l)) continue;
        int idx = is_frow(c, row) ? c->frows[row - c->frow_base].owner : row;
        if (idx < 0 || idx >= c->n) continue;
        Iron_WhyLoan w;
        memset(&w, 0, sizeof(w));
        /* A binding with field rows: its row is what the fields hold
         * between them, listed field by field. What none of them holds
         * came with a value assigned to it whole. */
        bool whole = false;
        if (row < c->n && c->frow_first && c->frow_first[row] >= 0) {
            bool covered = true;
            for (int col = 0; col < c->cols && covered; col++) {
                if (!test(l, col)) continue;
                bool held = false;
                for (int r = c->frow_first[row];
                     r < c->rows && c->frows[r - c->frow_base].owner == row && !held; r++)
                    held = test(row_loans(c, (void *)state, r), col);
                covered = held;
            }
            if (covered) continue;
            whole = true;
        }
        if (!live_after(c, idx, &w)) continue;
        const Iron_Node *decl = iron_flow_binding_at(c->table, idx).decl;
        bool loan = false;
        for (int col = 0; col < c->cols && !loan; col++) loan = test(l, col) && !is_cell(c, col);
        if (!loan) continue;   /* only closures that share a `var`: below */
        set(listed, idx);
        Place pl = place_of(c, row);
        w.carrier = pl.field && strcmp(carrier_of(c, row), "binding") == 0 ? "field"
                                                                           : carrier_of(c, row);
        w.name = pl.name;
        w.whole = pl.whole || whole;
        w.decl = decl->span;
        w.created = set_at[row].line ? set_at[row] : decl->span;
        if (c->via[row].callee) {
            w.callee = decl_name(c, c->via[row].callee);
            w.via = via_label(c, &c->via[row]);
            w.cause = c->via[row].cause;
        }
        Iron_WhyOrigin *origins = NULL;
        for (int col = 0; col < c->cols; col++)
            if (test(l, col) && !is_cell(c, col))
                arrput(origins, origin_of_binding(c, c->col_owner[col], col));
        put_loan(c, &loans, &w, origins);
        arrfree(origins);
    }
    /* A closure or a task holds the locals it captured for as long as it
     * can still run. */
    for (int idx = 0; idx < c->n; idx++) {
        if (test(listed, idx)) continue;
        const Iron_Node *d = iron_flow_binding_at(c->table, idx).decl;
        const Iron_Node *init = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
                              : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init
                                                              : NULL;
        const Iron_CaptureEntry *caps = NULL;
        int ncaps = 0;
        if (init && init->kind == IRON_NODE_LAMBDA) {
            caps = ((const Iron_LambdaExpr *)init)->captures;
            ncaps = ((const Iron_LambdaExpr *)init)->capture_count;
        } else if (init && init->kind == IRON_NODE_SPAWN) {
            caps = ((const Iron_SpawnStmt *)init)->captures;
            ncaps = ((const Iron_SpawnStmt *)init)->capture_count;
        }
        if (!ncaps || init->span.line > p->line) continue;
        Iron_WhyLoan w;
        memset(&w, 0, sizeof(w));
        if (!live_after(c, idx, &w)) continue;
        Iron_WhyOrigin *origins = NULL;
        for (int k = 0; k < ncaps; k++) {
            int owner = capture_binding(c, &caps[k]);
            if (owner < 0 || owner == idx) continue;
            /* A capture that refers to the binding itself borrows it; one
             * that copies it carries what the copy borrows. */
            if (caps[k].is_borrowed || caps[k].is_boxed) {
                arrput(origins, origin_of_binding(c, owner, c->col_of[owner]));
                continue;
            }
            const uint64_t *l = state ? row_loans(c, (void *)state, owner) : NULL;
            for (int col = 0; l && col < c->cols; col++)
                if (test(l, col) && !is_cell(c, col))
                    arrput(origins, origin_of_binding(c, c->col_owner[col], col));
        }
        if (arrlen(origins)) {
            w.carrier = carrier_of(c, idx);
            w.name = iron_flow_binding_at(c->table, idx).name;
            w.decl = d->span;
            w.created = init->span;
            put_loan(c, &loans, &w, origins);
        }
        arrfree(origins);
    }
    int n = (int)arrlen(loans);
    out->loans = BORROW_ARRAY(c->arena, Iron_WhyLoan, (size_t)(n ? n : 1));
    if (n) memcpy(out->loans, loans, sizeof(Iron_WhyLoan) * (size_t)n);
    out->count = n;
    arrfree(loans);
}

static bool same_file(const char *a, const char *b) {
    if (!a || !b) return true;
    if (strcmp(a, b) == 0) return true;
    const char *sa = strrchr(a, '/'), *sb = strrchr(b, '/');
    return strcmp(sa ? sa + 1 : a, sb ? sb + 1 : b) == 0;
}

/* `--why=file:line:col`: the expression under the column is the innermost
 * call that holds it (a call, a method call, a construction), or failing
 * that the innermost statement; the state asked about is the one right
 * after it, so the probe stops at its last column. */
typedef struct {
    uint32_t         line, col;
    const Iron_Node *call, *stmt;
} AtScan;

static bool is_stmt_kind(Iron_NodeKind k) {
    return k == IRON_NODE_VAL_DECL || k == IRON_NODE_VAR_DECL || k == IRON_NODE_ASSIGN ||
           k == IRON_NODE_RETURN || k == IRON_NODE_DEFER || k == IRON_NODE_FREE ||
           k == IRON_NODE_LEAK || k == IRON_NODE_BREAK || k == IRON_NODE_CONTINUE;
}

static bool at_visit(Iron_Visitor *v, Iron_Node *n) {
    AtScan *a = (AtScan *)v->ctx;
    Iron_Span s = n->span;
    uint32_t el = s.end_line ? s.end_line : s.line;
    if (!s.line || !pos_le(s.line, s.col, a->line, a->col) ||
        pos_le(el, s.end_col ? s.end_col : s.col, a->line, a->col))
        return true;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
        n->kind == IRON_NODE_CONSTRUCT) {
        if (!a->call || inside(n, a->call)) a->call = n;
    } else if (is_stmt_kind(n->kind)) {
        if (!a->stmt || inside(n, a->stmt)) a->stmt = n;
    }
    return true;
}

static void why_point(Iron_Node *fn, uint32_t *line, uint32_t *col) {
    AtScan a = { *line, *col, NULL, NULL };
    Iron_Visitor v = { &a, at_visit, NULL };
    iron_ast_walk(fn, &v);
    const Iron_Node *at = a.call ? a.call : a.stmt;
    if (!at) return;
    uint32_t el = at->span.end_line ? at->span.end_line : at->span.line;
    uint32_t ec = at->span.end_col > 1 ? at->span.end_col - 1 : 1;
    *line = el;
    *col = ec;
}

bool iron_borrow_why(Iron_Program *program, Iron_BorrowResult *result, const char *file,
                     uint32_t line, uint32_t col, Iron_Arena *arena, Iron_BorrowWhy *out) {
    memset(out, 0, sizeof(*out));
    out->at = iron_span_make(file, line, col ? col : 1, line, col ? col : 1);
    if (!result) return false;
    Iron_BorrowFunc *fn = NULL;
    for (int i = 0; i < result->count; i++) {
        Iron_BorrowFunc *f = &result->funcs[i];
        if (!f->decl || (f->decl->kind != IRON_NODE_FUNC_DECL &&
                         f->decl->kind != IRON_NODE_METHOD_DECL))
            continue;
        if (!span_has_line(f->decl->span, line, 0) || !same_file(file, f->decl->span.filename))
            continue;
        if (!fn || inside(f->decl, fn->decl)) fn = f;
    }
    if (!fn) return false;
    out->function = fn->name;
    if (fn->stamp == IRON_BORROW_STAMP_FOREIGN) return true;
    Iron_BorrowFunc copy = *fn;
    copy.log = NULL;
    copy.noted_count = 0;
    Iron_DiagList scratch = iron_diaglist_create();
    Probe probe;
    memset(&probe, 0, sizeof(probe));
    probe.at_line = line;
    probe.at_col = col;
    if (col) why_point((Iron_Node *)fn->decl, &line, &col);
    probe.line = line;
    probe.col = col;
    Loans c;
    memset(&c, 0, sizeof(c));
    c.fn = &copy;
    c.program = program;
    c.summaries = result->summaries;
    c.arena = arena;
    c.diags = &scratch;
    c.root = (Iron_Node *)fn->decl;
    c.probe = &probe;
    loans_run(&c);
    if (probe.after || probe.before) probe_collect(&c, out);
    arrfree(probe.outside);
    loans_free(&c);
    iron_diaglist_free(&scratch);
    return true;
}
