/* borrow_summary.h — function summaries (#964).
 *
 * What a call may do with the loans its arguments carry, in the terms the
 * loan rules need: there is no lifetime syntax, so a rule that reaches a
 * call applies the callee's summary to the arguments.
 *
 * A function with no Iron body of the standard library (a runtime stub) or
 * of a `.iron-stub` may declare its summary with `//iron:summary`; nothing
 * else may (#1132). Without one it has the default: it borrows its
 * arguments for the call and keeps, ends and restructures nothing. A user
 * `extern func` always has the default.
 *
 * Every fact is "may": the join is the union and the bottom is the default. */
#ifndef IRON_BORROW_SUMMARY_H
#define IRON_BORROW_SUMMARY_H

#include "parser/ast.h"
#include "diagnostics/diagnostics.h"
#include "util/arena.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

/* The facts a summary states about one parameter. */
typedef enum {
    IRON_BORROW_FACT_TO_RESULT = 0, /* the result may carry its loans */
    IRON_BORROW_FACT_TO_PARAM,      /* another parameter may come to carry them */
    IRON_BORROW_FACT_ESCAPES,       /* it may be stored in a long-lived place (B4) */
    IRON_BORROW_FACT_RESTRUCTURES,  /* a list reached from it may change structurally (B3) */
    IRON_BORROW_FACT_RESETS,        /* an arena reached from it may be reset or restored (B1) */
    IRON_BORROW_FACT_STALE,         /* it may be left holding a stale pointer to a list element (B1) */
    IRON_BORROW_FACT_COUNT
} Iron_BorrowFact;

/* to_param is one bit per slot: a summary describes the first 64 slots. */
#define IRON_BORROW_SUMMARY_MAX_SLOTS 64

/* Which object behind the handles of a parameter is written: the one the
 * parameter itself is a handle to, or one reached from its value. */
#define IRON_BORROW_SHARED_OWN    1u
#define IRON_BORROW_SHARED_WITHIN 2u

/* Iron_BorrowParamSummary.behind (borrow_tensors.c). */
#define IRON_BORROW_BEHIND_LOCKED_READS  1u
#define IRON_BORROW_BEHIND_LOCKED_WRITES 2u
#define IRON_BORROW_BEHIND_READS         4u
#define IRON_BORROW_BEHIND_WRITES        8u
#define IRON_BORROW_BEHIND_OPEN_READS    16u   /* of a parameter with a lock, what is beside the lock */
#define IRON_BORROW_BEHIND_OPEN_WRITES   32u
/* More that a function does with the tensors of a parameter (#4196). */
#define IRON_BORROW_TENSOR_RUNS          64u   /* runs function values and layers found in it */
#define IRON_BORROW_TENSOR_ADDS          128u  /* `backward`: adds to the gradients of what it was computed from */
#define IRON_BORROW_TENSOR_GRADIENT      256u  /* uses its gradient, and hands that on where it hands it on */
#define IRON_BORROW_TENSOR_GAINS         512u  /* puts in it what changes, when it is run, a tensor made here */
/* What the caller must see to: the code runs two things at once that are one
 * storage only for some arguments. */
#define IRON_BORROW_TENSOR_APART         1024u /* what it has in its lock is not what it has beside it */
#define IRON_BORROW_TENSOR_READS_GIVEN   2048u /* a function in it does not change what it is given */
/* Of the result (Iron_BorrowSummary.result_tensors): GAINS, and */
#define IRON_BORROW_TENSOR_TANGLED       4096u /* has one tensor in its lock and beside it */
#define IRON_BORROW_TENSOR_WRITES_GIVEN  8192u /* is a function that changes what it is given */
/* Of a parameter again: the same under its own lock, and */
#define IRON_BORROW_TENSOR_RUNS_LOCKED     16384u
#define IRON_BORROW_TENSOR_ADDS_LOCKED     32768u
#define IRON_BORROW_TENSOR_GRADIENT_LOCKED 65536u
#define IRON_BORROW_TENSOR_WRITES_NOW      131072u /* changes it itself, not a function value that it makes */
#define IRON_BORROW_TENSOR_USES_NOW        262144u /* uses it itself */
#define IRON_BORROW_TENSOR_READS_EACH      524288u /* READS_GIVEN, when a list that is given has a tensor twice */
/* (#4205) */
#define IRON_BORROW_TENSOR_KEEPS_MADE      1048576u  /* puts in its lock, or sends on it, a tensor made here that it also hands elsewhere */
#define IRON_BORROW_TENSOR_USES_SENT       2097152u  /* uses a tensor after it sent it on this channel.. */
#define IRON_BORROW_TENSOR_WRITES_SENT     4194304u  /* ..and changes it */
#define IRON_BORROW_TENSOR_LOCKS_APART     8388608u  /* two locks in it do not hold one tensor (the caller must see to it) */
#define IRON_BORROW_TENSOR_RELOCKS         16777216u /* puts another lock in the place of one in it */
#define IRON_BORROW_TENSOR_SENDS_TWICE     67108864u /* sends one tensor on it more than once */
#define IRON_BORROW_TENSOR_LOCKS_TANGLED   33554432u /* of the result: has one tensor in two locks */
#define IRON_BORROW_TENSOR_SENDS_EACH      134217728u  /* SENDS_TWICE, when a list that is given has a tensor twice */
#define IRON_BORROW_TENSOR_GIVES_RUN       268435456u  /* what a function value in it gives when it is run may be in the result */
#define IRON_BORROW_TENSOR_USES_RUN        536870912u  /* uses what a function value in it gives.. */
#define IRON_BORROW_TENSOR_WRITES_RUN      1073741824u /* ..and changes it */
#define IRON_BORROW_TENSOR_PUT_APART       2147483648u /* is put in one of two locks that two threads use at once */

/* Where a handle goes: it is the result, it can be reached from the result,
 * or it is stored under a parameter, which has the bit of its slot. */
#define IRON_BORROW_HANDS_RESULT    ((uint64_t)1 << 63)
#define IRON_BORROW_HANDS_IN_RESULT ((uint64_t)1 << 62)
#define IRON_BORROW_HANDS_OUT_OF    ((uint64_t)1 << 61)   /* the result is a handle found in it */
#define IRON_BORROW_ANY_FIELD "*"

#define IRON_BORROW_HANDS_SLOTS     61

/* The same place on every call (#3788): the way from the parameter, or from
 * the global, goes by fields and by elements that no parameter chooses
 * (#3794: `[0]`, each one in a loop), with no new value on it. What two
 * turns of a parallel `for` write that way is one place, whatever the turns
 * do. Each is said beside the fact it narrows. */
typedef enum {
    IRON_BORROW_FIXED_STORAGE,   /* a write of the parameter's own storage; of the global */
    IRON_BORROW_FIXED_OWN,       /* of the object it is a handle to */
    IRON_BORROW_FIXED_WITHIN,    /* of one reached from it */
    IRON_BORROW_FIXED_RESULT,    /* the result is this handle */
    IRON_BORROW_FIXED_OUT_OF,    /* the result is a handle found in it */
    IRON_BORROW_FIXED_IN_RESULT, /* the part `at` of the result is found in it */
    IRON_BORROW_FIXED_SELF       /* it is left in the field `at` of `self` */
} Iron_BorrowFixedKind;

/* In `when`: something that is not a parameter. */
#define IRON_BORROW_BY_OTHER ((uint64_t)1 << 63)

typedef struct {
    Iron_BorrowFixedKind what;
    /* The part of the result: a field, the number of a part of a tuple or
     * of an element ("0"), a variant with one payload; NULL: all of it. */
    const char *at;
    /* The first field on the way from the parameter; NULL: the parameter
     * itself, IRON_BORROW_ANY_FIELD: something else within it. Of a global
     * it is `at`. */
    const char *field;
    /* The parameters that say which place it is, as the bits of `hands`
     * (#3806): `xs[k]` is one place for the callers that give one `k`. */
    uint64_t    by;
    /* What else decides whether it happens (#3794): a caller that gives
     * each element of a list in a loop looks here for what tells one from
     * another. */
    uint64_t    when;
    /* The way goes by one element (`xs[0]`, `xs[k]`): a caller whose turns
     * choose between two such calls gives each turn its own. */
    bool        element;
    /* Into what how many handles share the way goes before its end, at
     * least: a change that lies deeper is not one of the way. */
    uint8_t     inside;
} Iron_BorrowFixed;

/* Never changed in place: summaries share the items. */
typedef struct { const Iron_BorrowFixed *items; int count; } Iron_BorrowFixedSet;

typedef struct Iron_BorrowParamSummary {
    const char *name;         /* `self` for the receiver */
    bool        to_result;
    uint64_t    to_param;     /* bit j: may be stored in something reached from slot j */
    bool        escapes;
    Iron_Span   task;  /* line of the task, or its foreign declaration */
    bool        restructures;
    bool        resets;
    bool        releases;      /* replaces the whole shared handle without keeping it */
    bool        consumes;      /* this call ends the resource in this slot */
    /* When the call returns, storage reached from it may hold a pointer to
     * an element of a growable list that was lent only to a call the
     * function made: `stale(a)`. The pointer is stale already (manual 6.4). */
    bool        stale;
    /* One bit per Iron_BorrowFact, for to_result, to_param and escapes:
     * set when the parameter's own storage may flow there (what a pointer
     * or view parameter points to, the receiver itself, a `var` parameter's
     * variable), clear when only what its value carries does. In the hint
     * syntax `a>result` is the carried form and `&a>result` the direct
     * one; for a pointer or view parameter the plain form is already
     * direct, since the pointer is what its value carries. */
    uint8_t     direct;
    /* The parameter is a pointer or a view (after any `?`). */
    bool        pointer;
    /* A parameter that holds a function: the body may call it (`calls`),
     * and bit j of `then_uses`: slot j may be used after it returned. Read
     * off the body (borrow_callorder.c); in the hint syntax `calls(f)` and
     * `calls(f: a b)`, which is how they reach the stub of a library. */
    bool        calls;
    uint64_t    then_uses;
    /* Callback argument i is a pointer lent for this invocation only. */
    uint64_t    short_args;
    /* A field of what it is rooted at may be assigned (the receiver of a
     * method that sets a field, what a pointer parameter points to):
     * `writes(a)`. Only B7 reads it: called on a global, the global is
     * written. */
    bool        writes;
    /* A list, a map or a set reached from it may be changed where it is
     * (`self.seen.add(x)`, `p.rows.sort()`): the thread rule's alone
     * (#2435). The rules about pointers have their own lists of such
     * changes, which say what each one moves. Inferred only. */
    bool        changes;
    /* An object behind a `shared` handle the parameter is, or leads to,
     * may be written (IRON_BORROW_SHARED_*), and where such a handle may be
     * handed on (IRON_BORROW_HANDS_*, and a bit for each parameter). The
     * thread rule's alone, as `changes` is (#3664, borrow_handles.c). In
     * the hint syntax `writes-shared(a)`, `writes-within(a)`,
     * `hands(a>result)`, `hands(a.part>result)`, `hands-part(a>result)`,
     * `hands-part(a>b)` and
     * `hands-part(a>self.f)`. */
    uint8_t     shared_writes;
    /* What is written in it, or behind a handle in it, may be a handle or
     * hold one, so that the way to something else is another afterwards:
     * `h.next = x`, not `h.n += 1` (#3806). Inferred only. */
    bool        moves;
    /* A layer in it may update the statistics it keeps (`updates(m)`,
     * #4184): it does while the model trains and does not after `eval()`. Not
     * joined for a call through an interface: one such layer anywhere in the
     * program would make every model that is reached that way a written one. */
    bool        updates;
    /* Of a parameter that keeps tensors behind a lock or in a channel
     * (#4184): what the function does with them under that lock
     * (`locked(m)`, `locked-writes(m)`), and out of it or received
     * (`unlocked(m)`, `unlocked-writes(m)`). And of any parameter, the
     * other IRON_BORROW_TENSOR_* facts (#4196). */
    uint32_t    behind;
    /* Where a tensor goes out of the lock or the channel of this parameter,
     * or into that of another: as `hands` (`hands-locked(a>b)`). */
    uint64_t    behind_hands;
    /* Where a function value goes that changes a tensor of this parameter
     * when it is run (`hands-run(a>b)`), and one that does so under a lock
     * (`hands-run-locked(a>b)`), #4196. */
    uint64_t    run_hands;
    uint64_t    run_hands_locked;
    /* Where a function value goes that captured it (`hands-caught(a>b)`), and
     * one that uses it only under a lock of it (`hands-caught-locked(a>b)`). */
    uint64_t    caught_hands;
    uint64_t    caught_hands_locked;
    /* `backward` of what is there adds to its gradient (`hands-graph(a>b)`). */
    uint64_t    graph_hands;
    /* Where a function value goes that does more with it when it is run
     * (#4205): it gives a tensor of it back (`hands-gives(a>b)`), or one that
     * was computed from it (`hands-gives-graph(a>b)`); it runs `backward` of
     * it (`hands-adds(a>b)`); it puts the tensors that it is run with in the
     * lock or on the channel that is there (`hands-takes(a>b)`). */
    uint64_t    gives_hands, gives_graph_hands, adds_hands, takes_hands;
    /* Bit j: a function value or a layer in this parameter runs while
     * another thread uses, or runs, what slot j has (`beside(a>b)`). */
    uint64_t    beside;
    uint64_t    hands;
    /* Of what goes to `self`: the one field it is stored under, NULL when
     * nothing was, or IRON_BORROW_ANY_FIELD. */
    const char *hands_field;
    /* The one field that has the function values that it runs: `runs-field(a.f)`
     * (#4205). `*`: several, or what the parameter is itself. */
    const char *runs_field;
    /* Which of these are of one place on every call. Inferred only: no stub
     * says it, since a function of a library is not in view of the one rule
     * that asks (turn_callee). */
    Iron_BorrowFixedSet fixed;
    /* The result stands for it: what is later stored in the result is
     * stored in the parameter too (a lock guard and its lock). In the hint
     * syntax `result>a`. */
    bool        lent;
    /* Bit j: whatever slot j carried before the call is gone when it
     * returns, replaced by what this parameter carries: the body assigns
     * the parameter to the only field of j that can hold a borrow, on every
     * path. In the hint syntax `replaces(a>b)`, beside `a>b`. Read off the
     * body of that one function (borrow_loans.c); it is not joined into an
     * interface signature, where another implementation may not do so. */
    uint64_t    replaces;
    /* Where each fact comes from, for the note of a diagnostic that depends
     * on it: the `//iron:summary` line of a declared summary (line 0 when
     * the fact does not hold). */
    Iron_Span   cause[IRON_BORROW_FACT_COUNT];
} Iron_BorrowParamSummary;

/* A global a function may touch: named by its declaration when the program
 * has it, by name alone when a `//iron:summary` of a library names one the
 * program cannot see. The names of a destructuring `val (a, b) = e` are
 * separate entries with the same declaration. `in` is the function that touches it itself, which a
 * caller's summary keeps as it is handed up (NULL when not known). */
typedef struct Iron_BorrowGlobal {
    const char      *name;
    const Iron_Node *decl;
    const char      *in;
    /* Written: the function, or something it calls, may assign the global
     * as a whole (`g = v`), not only a field or an element of it. Inferred
     * only: a declared summary and a stub leave it false. */
    bool             assigned;
    /* In `changed_globals`: the writes known are of an object the global
     * shares, all under another name (#3664). What every build says of the
     * turns of a parallel `for` leaves them out unless one is `fixed`: each
     * turn may write an object of its own. Inferred only. */
    bool             renamed;
    /* Such a write is of one place on every call (#3788): for every caller
     * when an item has no `by`, else for those that give the same
     * (IRON_BORROW_FIXED_STORAGE). In `handed_globals`, what is handed on
     * is (.._RESULT, .._IN_RESULT, .._SELF). */
    Iron_BorrowFixedSet fixed;
    /* In `handed_globals`: where the handle goes (IRON_BORROW_HANDS_*). */
    uint64_t         hands;
    /* In `tensor_globals`: as of a parameter. */
    uint32_t         behind;
    uint64_t         behind_hands, run_hands, run_hands_locked, caught_hands, caught_hands_locked, beside, graph_hands;
    uint64_t         gives_hands, gives_graph_hands, adds_hands, takes_hands;
    /* slots of tensors that a function value sent on it, or put in its lock, changes or uses */
    uint64_t         gets_run, gets_caught;
    /* And the slots of the parameters whose tensors are put in its lock, or
     * sent on it. */
    uint64_t         gets;
    /* It is touched at a place where no lock can order two threads
     * (IRON_OPEN_*, borrow_turn_locks.h). Inferred only, and only in a
     * program with a parallel `for`, whose turns are the one reader. */
    uint8_t          open;
} Iron_BorrowGlobal;

/* Two globals: see `tensor_moves`. No declaration: as in Iron_BorrowGlobal. */
typedef struct {
    const char      *from, *to;
    const Iron_Node *from_decl, *to_decl;
} Iron_BorrowMove;

/* READS and WRITES: a task the function may leave running, or that a
 * function value it makes may start, reads (writes) an object of the named
 * type which the caller may hold too: one it reached through what it was
 * given, or one it hands back (#2555, #2557). LOCKED: it does so, reading
 * or writing, under a lock the caller gave it or a global one. The RESULT forms say the same
 * of the one task whose handle is the function's result: an `await` of the
 * result ends it.
 *
 * `alone`: each access the fact stands for is made with the lock held that
 * holds the object, whichever lock that is, also when no caller can name it
 * (#3702). Two such accesses are ordered when no object of the type is in
 * two locks, which only the whole program shows (lone_object in
 * borrow_threads.c). The text of a summary leaves it out: who reads a stub
 * has the plain fact, which refuses more. */
typedef enum { IRON_TASK_TYPE, IRON_TASK_FIELD, IRON_TASK_INTERFACE, IRON_TASK_READS,
               IRON_TASK_WRITES, IRON_TASK_LOCKED,
               IRON_TASK_RESULT_READS, IRON_TASK_RESULT_WRITES, IRON_TASK_RESULT_LOCKED } Iron_TaskFactKind;
static inline bool iron_task_fact_object(Iron_TaskFactKind k) { return k >= IRON_TASK_READS; }
static inline bool iron_task_fact_result(Iron_TaskFactKind k) { return k >= IRON_TASK_RESULT_READS; }
typedef struct {
    Iron_TaskFactKind kind;
    const char *name;
    Iron_Span at;
    bool alone;
} Iron_TaskFact;

/* A task handle the function ends, on every way out, in a place the
 * caller passed: `place`
 * is the expression in the function's body (`jobs[i]`, `h.job`), rooted at
 * the parameter of `slot`. Its index is a literal, or the value parameter
 * of `index_slot`. */
#define IRON_BORROW_TAKE_MAX 8
typedef struct Iron_BorrowTake {
    const Iron_Node *place;
    int              slot;
    int              index_slot;   /* -1: no index, or a literal */
    int              condition;    /* 0: unconditional; +/- (Bool slot + 1) */
    bool             awaited;      /* by `await`; else moved out by `take()` */
} Iron_BorrowTake;

/* Where a pointer the function makes leads, when it is into the value a place
 * of interface type holds (#2278): the place, named from what the caller
 * gave (`self`, a parameter) or from a global. The pointer ends where the
 * place takes another value, which `to_result` does not say: it speaks of
 * the storage of the parameter, which lives on. */
#define IRON_BORROW_INTO_STEPS 6
typedef struct Iron_BorrowInto {
    int              to;       /* the slot it is left in, or -1: it is (in) the result */
    /* The first field on the way from that slot to where it is left; NULL:
     * the slot itself, or not known. */
    const char      *field;
    int              slot;     /* the root of the place; -1: `global` */
    const Iron_Node *global;
    const char      *global_name;
    int              depth;
    const char      *steps[IRON_BORROW_INTO_STEPS];   /* a field; NULL: an element */
    int              index[IRON_BORROW_INTO_STEPS];   /* the literal index of an element, or -1 */
    /* types[i]: of the value step i is taken from; types[depth]: of the
     * place. NULL: not known. */
    const struct Iron_Type *types[IRON_BORROW_INTO_STEPS + 1];
} Iron_BorrowInto;

/* What a function does with one field of an object it is given (`self`, or
 * a parameter of object type) that can hold a pointer (borrow_fields.c). Of
 * an object that also holds an interface value only:
 * Iron_BorrowSummary.own_fields_known. */
typedef struct {
    int         slot;    /* of the object */
    const char *name;
    bool        reads;   /* it may read what the field held when it was called */
    bool        late;    /* and use it after it replaced an interface value of the object */
    bool        passes;  /* and leave it somewhere: in another field, a parameter, a global */
    bool        sets;    /* the field has another value whenever it returns */
    bool        leaves_stale;  /* the field may hold a pointer older than the last such change */
    bool        shares;  /* what it stored in the field may be in another place too */
    bool        takes;   /* the field may be left with what another field, or another argument, held */
    bool        outlives;  /* and with a pointer it stored before it replaced an interface
                            * value outside the object */
    bool        stores;  /* the field may hold a pointer it stored when it returns */
    bool        returns;  /* the result may hold what the field held, before the call or since */
    const char *stale_by;  /* with leaves_stale: only of the value of this field; NULL: of any */
} Iron_BorrowOwnField;

typedef struct Iron_BorrowSummary {
    Iron_TaskFact *task_facts;
    int task_fact_count;
    /* One slot per parameter. Slot 0 is the receiver when has_self; the
     * declared parameters follow in order. The receiver is a slot whether
     * the method writes it (receiver form, a method in an object body) or
     * leaves it implicit (`func T.m()`): use iron_borrow_summary_slot to
     * go from an index into the declaration's params[] to a slot. */
    Iron_BorrowParamSummary *params;
    int                      param_count;
    bool                     has_self;
    bool                     has_result;
    /* In the hint syntax `into(self.a>result)`, `into(self.a>b)`,
     * `into(self.a>self.p)`, `into(global g.a>result)`. */
    const Iron_BorrowInto   *into;
    int                      into_count;
    /* `reads(self.p)`, `reads-late(self.p)`, `passes(self.p)`, `sets(self.p)`,
     * `leaves-stale(self.p)`, `shares(self.p)`, `takes(self.p)`, `outlives(self.p)`, `stores(self.p)`,
     * `returns(self.p)`, and `reads(self)` with no field when there is
     * none; `revalues(self)`: it may replace a value of interface type. Not joined into an
     * interface signature. Nothing is said of a slot whose bit is not in
     * `own_fields_known`: any field of it may be read. */
    uint64_t                 own_fields_known;
    uint64_t                 own_changes;
    uint64_t                 own_fields_pending;   /* they will be known: the body was not read yet */
    const Iron_BorrowOwnField *own_fields;
    int                      own_field_count;
    /* Element types of the shared lists (reached through an `rc` handle or
     * a global) it may structurally change, as written, sorted. */
    const char             **shared_types;
    int                      shared_type_count;
    /* The globals it may read and may write, itself or through what it
     * calls, sorted by name. Only globals with no lock of their own are
     * listed: a `Mutex`, a `Channel` or an atomic synchronizes its users
     * (iron_borrow_global_is_guarded). */
    const Iron_BorrowGlobal *read_globals;
    int                      read_global_count;
    const Iron_BorrowGlobal *written_globals;
    int                      written_global_count;
    /* Globals in which a list, a map or a set may be changed where it is,
     * by the function or what it calls (#2435), or whose shared object it
     * may write under another name (#3664): writes for the thread rule,
     * which is the only reader. In the hint syntax `globals(c: g h)`. */
    const Iron_BorrowGlobal *changed_globals;
    int                      changed_global_count;
    /* Globals a handle of which may be the result, be reached from it, or
     * be left under a parameter (borrow_handles.c). In the hint syntax
     * `globals(o: g)` for the first and `globals(h: g)` for the others. */
    const Iron_BorrowGlobal *handed_globals;
    int                      handed_global_count;
    /* What the function does with tensors that a global has in a lock or in a
     * channel, or that a function value or a layer in it changes (#4196):
     * `tensors(g: locked-writes hands-locked>result)`. A global that has a
     * tensor and no lock is in the lists above. */
    const Iron_BorrowGlobal *tensor_globals;
    int                      tensor_global_count;
    /* A tensor out of the lock or the channel of one global goes into that of
     * another: `tensors-move(g>h)` (#4205). */
    const Iron_BorrowMove   *tensor_moves;
    int                      tensor_move_count;
    /* IRON_BORROW_TENSOR_* of what it returns: `result-gains`,
     * `result-tangled`, `result-writes-given`. */
    uint32_t                 result_tensors;
    /* What the function does, and gives, is up to what it is given and to
     * the globals alone: two calls that give the same do the same. False
     * for one that calls itself, a function value, a method of an interface
     * or code that is not in view, or starts a task (#3806). Inferred only. */
    bool                     steady;
    /* A function of the standard library with no Iron body that waits for no
     * other thread and orders none when it is given plain values: a clock, a
     * random number, `Math.sqrt`, a line in the log (#4155). One that is not
     * `steady` gives something else each time. */
    bool                     passes;
    /* It may read, or write, mutable globals the summary cannot name: what
     * `globals(r)`, `globals(w)` and `globals(rw)` declare, handed up to
     * every caller. */
    bool                     reads_globals;
    bool                     writes_globals;
    bool                     detaches;        /* starts a task it does not await */
    /* Of a `drop` or `copy` block of a library, or of all of them, read
     * from its stub (`touches(r)`, `touches(w)`): the most it does to an
     * object its value reaches through a handle (#3684). */
    uint8_t                  block_touches;
    /* It touches, itself or through what it calls, a global that
     * synchronizes its users and so is in neither list above: in the hint
     * syntax `globals(guarded)`. Only B1's "one local alone holds the
     * handle" reads it. */
    bool                     touches_guarded;
    /* It uses, itself or through what it calls, a global `Mutex` or
     * `RWLock` whose contents hold a `shared` or `weak` handle
     * (iron_borrow_global_holds_handle). Inferred only; B7 reads it: a
     * handle to the same object may be held outside the lock (#1318). */
    bool                     handle_lock;
    /* It takes a value with a handle in it out of a guard, itself or through
     * what it calls (`g.get()`). A function that does not only replaces what
     * a lock holds: it uses none of the objects in it (#3700). Inferred
     * only; meaningful when the summary is complete. */
    bool                     takes_held;
    /* It runs, itself or through what it calls, a function value that
     * nothing in it shows the function of, whatever the value's type
     * (iron_borrow_call_runs_unknown). Inferred only; B7's rule for a lock
     * global that holds a handle reads it: the function run may be one
     * that uses such a lock (#1318, #1763). */
    bool                     runs_unknown;
    /* It uses a lock, itself or through what it calls, one it was given
     * included; one that it was not given; one made by hand, which it may
     * leave held: a channel, an atomic, code not in view, a `Mutex` it asks
     * in a loop. Inferred only, as `Iron_BorrowGlobal.open` is, for the same
     * reader (#3811). */
    bool                     locks;
    bool                     shared_lock;
    bool                     by_hand;
    /* It calls, itself or through what it calls or names as a value, code
     * that is not in view and may take a lock: an `extern func`, a
     * function of a library's stub, an atomic operation on a bare handle
     * (iron_borrow_callee_foreign). Inferred only; B7's rule for the turns
     * of a parallel `for` in a default build reads it: such a function
     * may take a lock that orders the turns (#2325). */
    bool                     calls_foreign;
    /* The signature of an interface method, when every method it can run is
     * in view: the program has a `main`, the interface and the types that
     * implement it are its own, and each of their methods has a body here.
     * The summary is then what those methods do, and the call is not one
     * of code that is not shown (#2445). */
    bool                     all_in_view;
    /* It must run on the main thread, itself or through what it calls
     * outside a closure or a task of its own: the label of the function
     * that says so (`Window.init`), NULL when it runs anywhere. A library
     * that owns a window or a graphics context declares it on its stubs,
     * in the hint syntax `main-thread`; a task is never the main thread
     * (B7). */
    const char              *main_thread;
    /* It calls, itself or through what it calls, a function value that
     * nothing shows the function of and whose type carries no promise
     * (iron_borrow_call_unfollowed): the label of the function that makes
     * the call, NULL when it makes none. In the hint syntax
     * `calls-unfollowed`. B7 reads it: a task may not make such a call
     * (#1763). */
    const char              *unfollowed_call;
    /* One of those calls runs a function nothing in the program names at the
     * call: not only the function a global `val` is bound to
     * (iron_borrow_global_callee), whose summary says what it does. What it
     * runs may write any global (#3673). A stub that says `calls-unfollowed`
     * says this too. */
    bool                     runs_any;
    /* The same for a function value held in a field (#2437): the turns of
     * a parallel `for` may not make such a call in any build. A summary
     * that was declared does not say where the value is held and has both. */
    const char              *unfollowed_field;
    /* Body-proven: a single integer return computed from value parameters
     * and literals. An opaque or effect-free declaration is insufficient. */
    bool                     integer_function;
    /* Body-proven operations on pointer lists. The reader visits every
     * element, the writer appends its second argument to its first. */
    bool                     reads_elements, appends_element, returns_pointer_arg;
    /* The task handles the body ends in what its parameters hold, by
     * `await` or `take()`, itself or through what it calls
     * (borrow_takes.c). Body-proven; not in the text of a summary. */
    Iron_BorrowTake          takes[IRON_BORROW_TAKE_MAX];
    int                      take_count;
    /* Bit per slot: the body uses the parameter only in those takes, so a
     * call changes nothing else under the argument. */
    uint64_t                 takes_only;
    /* The method forwards its arguments in order to its entry value of
     * this function field. Not joined across interface implementations. */
    const char              *calls_field;
    /* Stated by `//iron:summary` (hint_span is its first line). */
    bool                     declared;
    Iron_Span                hint_span;
    /* Inference did not finish for this function, or for one it depends
     * on (the flow engine's loop limit, cancellation, memory): the
     * summary may lack facts. Not part of the summary's text. A function
     * with such a summary, and every function that calls it, is reported
     * unverified and is not cached (Iron_BorrowFunc.incomplete). */
    bool                     incomplete;
} Iron_BorrowSummary;

/* Adds one such pointer. True when it was not there. */
bool iron_borrow_summary_add_into(Iron_BorrowSummary *s, const Iron_BorrowInto *into, Iron_Arena *arena);

/* The place as it is written: `self.a[0]`, `global g.a`. False when it does
 * not fit in `size`. */
bool iron_borrow_into_place(const Iron_BorrowSummary *s, const Iron_BorrowInto *in, char *out, size_t size);

/* Adds what is said of a field to what is known of it. True when it grew. */
bool iron_borrow_summary_own_field(Iron_BorrowSummary *s, const Iron_BorrowOwnField *f, Iron_Arena *arena);

/* The summaries of one program. */
typedef struct Iron_BorrowSummaries Iron_BorrowSummaries;

/* Iron_BorrowSummary.block_touches */
#define IRON_BORROW_BLOCK_READS  1u
#define IRON_BORROW_BLOCK_WRITES 2u

/* E0382 on a `//iron:summary` outside the standard library and library
 * stubs (#1132): the reason, and what to do instead. */
#define IRON_SUMMARY_USER_REASON \
    "summaries are inferred for Iron code and declared only by the standard library"
#define IRON_SUMMARY_USER_HELP                                                    \
    "remove it; call C code from a `//iron:noborrow` function, whose summary is " \
    "inferred with the `extern func` taken to keep nothing"

/* Reads and validates every `//iron:summary` of the program (E0382, an
 * error whatever the borrow-check mode) and builds the table. Never NULL.
 * A hint that is rejected leaves its function with the default. */
Iron_BorrowSummaries *iron_borrow_summaries_build(Iron_Program *program, Iron_Arena *arena,
                                                  Iron_DiagList *diags);

/* The summary of a function or method declaration of the program: the
 * declared one, else the default. NULL for anything else (a lambda, a
 * declaration of another program); every accessor below reads NULL as the
 * default. While a caller is set (iron_borrow_summaries_set_caller), a
 * callee with a contract that applies to that caller gives its contract. */
const Iron_BorrowSummary *iron_borrow_summary_of(const Iron_BorrowSummaries *table,
                                                 const Iron_Node *callee_decl);

/* The same, writable, and always the declaration's own summary, never a
 * contract: inference (#964) joins what it finds into it. */
Iron_BorrowSummary *iron_borrow_summary_mut(Iron_BorrowSummaries *table,
                                            const Iron_Node *callee_decl);

/* The slot of the receiver: 0, or -1 when the callee has none. */
int iron_borrow_summary_self_slot(const Iron_BorrowSummary *s);

/* The slot of params[param_index] of the callee's declaration; -1 when it
 * is out of range. */
int iron_borrow_summary_slot(const Iron_BorrowSummary *s, const Iron_Node *callee_decl,
                             int param_index);

/* The facts of one slot; those of the default when `s` is NULL or the slot
 * is out of range. Never NULL. */
const Iron_BorrowParamSummary *iron_borrow_summary_param(const Iron_BorrowSummary *s, int slot);

/* May the loans of slot `from` end up in something reached from slot `to`? */
bool iron_borrow_summary_flows(const Iron_BorrowSummary *s, int from, int to);

/* May the parameter's own storage take part in `fact`, and not only what
 * its value carries? */
bool iron_borrow_summary_direct(const Iron_BorrowSummary *s, int slot, Iron_BorrowFact fact);

/* May a call write what the slot's argument is rooted at: a list reached
 * from it changes structurally, another argument is stored into it, or a
 * field of it is assigned? */
bool iron_borrow_summary_writes_slot(const Iron_BorrowSummary *s, int slot);

/* Nothing but the default. */
bool iron_borrow_summary_is_default(const Iron_BorrowSummary *s);

/* A default summary shaped for a declaration (a function, a method, an
 * interface method signature), allocated from the arena. NULL for any
 * other node. A signature read on its own has no receiver slot: take the
 * one of the table, which knows it belongs to an interface. */
Iron_BorrowSummary *iron_borrow_summary_default(const Iron_Node *decl, Iron_Arena *arena);

/* dst becomes the union of dst and src, slot by slot (for an interface
 * call: the join over the implementors, whose slots line up). True when
 * dst changed. */
bool iron_borrow_summary_join(Iron_BorrowSummary *dst, const Iron_BorrowSummary *src,
                              Iron_Arena *arena);

bool iron_borrow_add_task_fact(Iron_BorrowSummary *s, Iron_TaskFactKind kind, const char *name, bool alone,
                               Iron_Span at, Iron_Arena *arena);

/* Adds an element type to the shared lists the function may structurally
 * change (the string is copied). True when it was not there. */
bool iron_borrow_summary_add_shared(Iron_BorrowSummary *s, const char *type, Iron_Arena *arena);

/* Adds the global `name` of `global_decl` to the ones the function may read
 * (or write); `toucher` is the function whose body does it. A destructuring
 * `val (a, b) = e` is one declaration of several globals, so the name says
 * which. A global that guards itself is not added. True when it was not
 * there. */
bool iron_borrow_summary_add_global(Iron_BorrowSummary *s, const Iron_Node *global_decl,
                                    const char *name, bool write, const Iron_Node *toucher,
                                    Iron_Arena *arena);
/* A list, a map or a set in the global is changed where it is. */
bool iron_borrow_summary_add_changed_global(Iron_BorrowSummary *s, const Iron_Node *global_decl,
                                            const char *name, const Iron_Node *toucher,
                                            Iron_Arena *arena);
/* `writer` changes an object the global `g` shares under another name. The
 * global may be a library's, which has no declaration here. `fixed`: how
 * the write is of one place on every call, or NULL. */
bool iron_borrow_summary_add_renamed_write(Iron_BorrowSummary *s, const Iron_BorrowGlobal *g,
                                           const Iron_BorrowFixed *fixed, const Iron_Node *writer,
                                           Iron_Arena *arena);
/* One more way. True when the set did not say as much. */
bool iron_borrow_fixed_add(Iron_BorrowFixedSet *set, const Iron_BorrowFixed *f, Iron_Arena *arena);
/* The write of the global is of one place, whoever makes it. */
bool iron_borrow_global_is_one_place(const Iron_BorrowGlobal *g);
/* What the parameter leaves in `self` goes under `field` (NULL: any). */
bool iron_borrow_summary_hand_field(Iron_BorrowParamSummary *p, const char *field);
/* One more field in a fact that has room for one: `*have` becomes `field`,
 * or IRON_BORROW_ANY_FIELD when it was another. */
bool iron_borrow_summary_join_field(const char **have, const char *field);
/* A handle of the global `g` goes where `g->hands` says. */
bool iron_borrow_summary_tensor_global(Iron_BorrowSummary *s, const Iron_BorrowGlobal *g,
                                       Iron_Arena *arena);
bool iron_borrow_summary_tensor_move(Iron_BorrowSummary *s, const Iron_BorrowMove *m, Iron_Arena *arena);
bool iron_borrow_summary_hand_global(Iron_BorrowSummary *s, const Iron_BorrowGlobal *g,
                                     Iron_Arena *arena);
/* The function assigns the global as a whole (`g = v`): a write that is
 * marked `assigned`. */
bool iron_borrow_summary_assign_global(Iron_BorrowSummary *s, const Iron_Node *global_decl,
                                       const char *name, const Iron_Node *toucher,
                                       Iron_Arena *arena);
/* A function `s` describes may assign the global `decl` as a whole. */
bool iron_borrow_summary_assigns_global(const Iron_BorrowSummary *s, const Iron_Node *decl);

/* dst comes to list the globals of src as well (a call: what the callee
 * touches, its caller does). True when dst changed. */
bool iron_borrow_summary_join_globals(Iron_BorrowSummary *dst, const Iron_BorrowSummary *src,
                                      Iron_Arena *arena);

/* The summary in the syntax of the hint, in a fixed order, `none` for the
 * default: what `--report-borrow` prints. Arena-owned. */
const char *iron_borrow_summary_text(const Iron_BorrowSummary *s, Iron_Arena *arena);

/* The same items one by one, in the same order, each with where its fact
 * comes from (line 0 when that is not recorded); their number, 0 for the
 * default. Arena-owned. */
int iron_borrow_summary_items(const Iron_BorrowSummary *s, Iron_Arena *arena,
                              const char ***items, Iron_Span **spans);

/* A summary in the syntax of the hint, read for `decl` as a library stub's
 * `//iron:summary` is read: from a contract file (borrow_contract.h). Its
 * facts come from the declaration's line. NULL, with `error` set, when the
 * text is not one the compiler writes for that declaration. */
Iron_BorrowSummary *iron_borrow_summary_parse(const Iron_Node *decl, const char *text,
                                              Iron_Program *program, Iron_Arena *arena,
                                              const char **error);

/* ── Contracts (borrow_contract.h) ───────────────────────────────────────── */

/* `contract` is what a call of `decl` reads when it is made from outside
 * `package` (borrow_contract.h numbers them), or, with `files`, from
 * another file than the declaration's. The facts the text of a summary
 * cannot state are taken from the inferred summary when it is read. */
void iron_borrow_summaries_set_contract(Iron_BorrowSummaries *table, const Iron_Node *decl,
                                        Iron_BorrowSummary *contract, int package, bool files);

/* The contract of `decl`, or NULL when it has none. */
const Iron_BorrowSummary *iron_borrow_summary_contract_of(const Iron_BorrowSummaries *table,
                                                          const Iron_Node *decl);

/* The function whose body is read next, by a rule or by inference: a call
 * in it reads the callee's contract when the call is made from outside it.
 * NULL: every call reads the inferred summary. */
void iron_borrow_summaries_set_caller(Iron_BorrowSummaries *table, const Iron_Node *caller);

/* ── Calls ───────────────────────────────────────────────────────────────── */

/* The declaration a call resolves to, from what the analyzer recorded: a
 * function, a method of the receiver's static type (for a list, one the
 * library declares as `func [T].m`), or, for a call through
 * an interface, the method's signature in the interface (whose summary is
 * the join over the implementors). `call` is an IRON_NODE_CALL or an
 * IRON_NODE_METHOD_CALL. NULL when the callee is not a declaration of the
 * program: a function value, a built-in operation. */
/* Field receiving a direct parameter-to-parameter store, when known. */
const char *iron_borrow_direct_store_field(const Iron_Node *decl);

const Iron_Node *iron_borrow_callee_of(const Iron_BorrowSummaries *table, const Iron_Node *call);

/* A method of the standard library whose view is a view of its receiver
 * (`//iron:lends`): `r.key_bytes()`. `method` may be NULL. */
static inline bool iron_method_lends_receiver(const Iron_Node *method) {
    return method && method->kind == IRON_NODE_METHOD_DECL &&
           !((const Iron_MethodDecl *)method)->is_static &&
           (((const Iron_MethodDecl *)method)->hints & IRON_HINT_LENDS) != 0;
}

/* The arguments of `call` (an IRON_NODE_CALL or an IRON_NODE_METHOD_CALL
 * that returns a view) that its result may be a view of: the positions
 * are written to `at` (up to `max`) and their number is returned. E0369
 * holds a function that returns a view to exactly one view, String or
 * list parameter, counted by the types of its parameters, so the call
 * counts the same way (#2681): an argument is a candidate when its type
 * is a view, a String or a list and the parameter it is given for is one
 * too. A String given for a `String?` or an interface parameter is none.
 * `method`: the declaration a method call runs, NULL when it is not known
 * (then, and for a parameter whose type is a type parameter, the type of
 * the argument decides alone). One candidate is the source. */
int iron_borrow_view_result_sources(const Iron_Node *call, const Iron_Node *method, int *at, int max);
/* Can a view of type `view` be a view of a value of type `given`, or of
 * something stored under it? A list of Int holds nothing a Bytes is a
 * view of. */
bool iron_borrow_view_source_in(const struct Iron_Type *given, const struct Iron_Type *view);
/* A call was given a value of type `given` (a view, a String or a list)
 * and returned, or left in a `var` view parameter, a view of type `view`:
 * can that be a view of something stored under the value, and not of the
 * value itself? `f(l: [String]) -> View[String]` cannot: a String holds
 * no list of Strings. `f(l: [String]) -> Bytes` can (`l[0].bytes()`). */
bool iron_borrow_part_yields(const struct Iron_Type *given, const struct Iron_Type *view);

/* Is the list or the array at path[0..depth) of a place whose root has the
 * type `root` known to be none that a view of elements of type `elem` is a
 * view of? `element` is the step of an element in `path`. False when the types
 * do not say (borrow_structural.c, #2906). */
bool iron_borrow_other_elements(const struct Iron_Type *root, const char *const *path, int depth,
                                const char *element, const struct Iron_Type *elem);
/* May what is at path[0..depth) of such a place be that list, or have it
 * somewhere under it? True when the types do not say. */
bool iron_borrow_may_hold_elements(const struct Iron_Type *root, const char *const *path, int depth,
                                   const char *element, const struct Iron_Type *elem);
/* Two types of elements that no list has both of. */
bool iron_borrow_elements_differ(const struct Iron_Type *a, const struct Iron_Type *b);
/* The signature of `method` in the interface `t`; NULL when `t` is no
 * interface or declares no such method. */
const Iron_Node *iron_borrow_interface_signature(const struct Iron_Type *t, const char *method);

/* The function a function-valued expression is, where the function that
 * holds it shows it (#1763): a function named (its IRON_NODE_FUNC_DECL), a
 * lambda written there (its IRON_NODE_LAMBDA), a parameter (its
 * IRON_NODE_PARAM), or a local `val` initialized with one of these or with
 * another such `val`. A `val` is bound once, so the binding is that
 * function wherever it is named. NULL for anything else: a `var`, a
 * global, a field, an element, the result of a call. */
const Iron_Node *iron_borrow_function_value(const Iron_Node *e);
/* ── Functions held by globals (#3673) ───────────────────────────────────── */

/* A global that holds functions has a declaration of its own in the table,
 * made when it is built, and a summary: what the functions its initializer
 * names or writes do, as for a function that names them. For
 * `val f = func(c: shared Cell) {..}` it has the parameters and the body of
 * the lambda. `e` names the global, or a local `val` bound to it; NULL when
 * it names none that holds functions. */
const Iron_Node *iron_borrow_global_code(const Iron_BorrowSummaries *table, const Iron_Node *e);
/* The same for the global itself, by its declaration. */
const Iron_Node *iron_borrow_code_of_global(const Iron_BorrowSummaries *table, const Iron_Node *global);
/* The function `e` is when it is held by a global `val` bound to one: the
 * function named, or the declaration above for a lambda. NULL for a `var`, a
 * list, a field: which function that is depends on the run. */
const Iron_Node *iron_borrow_global_callee(const Iron_BorrowSummaries *table, const Iron_Node *e);
/* What inference runs over: the declarations, `*count` of them. */
const Iron_Node *const *iron_borrow_global_codes(const Iron_BorrowSummaries *table, int *count);
/* Can a value of the type hold a function? */
bool iron_borrow_type_holds_function(const struct Iron_Type *t);
/* Does the call, whose `calls-unfollowed` is known, run a function that no
 * name in the program shows (Iron_BorrowSummary.runs_any)? */
bool iron_borrow_call_runs_any(const Iron_BorrowSummaries *table, const Iron_Node *call,
                               const Iron_Node *owner);

/* The function a value made a `threadsafe func` is (#2175): what
 * iron_borrow_function_value shows, and also the function or the lambda a
 * global `val` of a plain function type is bound to, itself or through
 * other such globals, since the promise is accepted on that initializer
 * (iron_thread_unsafe_value). NULL when the value is none of these: its
 * type then carries the promise, and it was checked where it was made. */
const Iron_Node *iron_borrow_promised_function(const Iron_Node *e);
/* A function value that is not followed (#1763): its type is a function
 * type without `threadsafe`, it is not read from a field declared
 * `threadsafe`, and it is neither a named function, nor a lambda, nor a
 * `val` bound to one, nor a parameter of `owner` (which a caller follows
 * through the summary's `calls`). With `owner` NULL every parameter is
 * unfollowed: a task is checked where it is written, and what the
 * function around it is given is not in view there. */
bool iron_borrow_unfollowed_value(const Iron_Node *e, const Iron_Node *owner);
/* Does the call run a function value that is not followed, or hand one to
 * something that may run it? The callee itself (`f()`, `fs[0]()`,
 * `make()()`, `h.field()`); an argument in a slot the callee's summary
 * `calls`; and an argument that is a function value, a named function and
 * a lambda aside, of a call whose callee is itself a value, which may run
 * what it is given. `*what` is the expression (the call for a field
 * called as `h.f()`). */
/* Does the call run a function value: a callee that is not a function or
 * a method named at the call (`f()`, `fs[0]()`, `make()()`, a field called
 * as `h.f()`)? `*held` is then the function it is where the code shows it
 * (iron_borrow_function_value: a named function behind a `val`, a lambda,
 * a parameter), NULL when nothing does. */
bool iron_borrow_value_call(const Iron_BorrowSummaries *table, const Iron_Node *call,
                            const Iron_Node **held);
/* Does the call run a function value that the function `owner` does not
 * show the function of: iron_borrow_value_call with nothing held, or a
 * parameter that is not one of `owner` (of a lambda)? A parameter of
 * `owner` is the caller's to answer for. */
bool iron_borrow_call_runs_unknown(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                   const Iron_Node *owner);
/* Notes that `caller` makes such a call itself; false when the summary
 * already has the fact. */
bool iron_borrow_summary_set_unfollowed(Iron_BorrowSummary *s, const Iron_Node *caller,
                                        bool field, Iron_Arena *arena);
bool iron_borrow_call_unfollowed(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                 const Iron_Node *owner, const Iron_Node **what);
/* The same, only for a value that is held in a field: `h.f(x)`, `h.fs[0](x)`,
 * `run(h.f)`, and `g(x)` for a local that was given one of these. `body` is
 * the function the call is written in, read for what a `var` is given. */
bool iron_borrow_call_unfollowed_field(const Iron_BorrowSummaries *table, const Iron_Node *call,
                                       const Iron_Node *owner, const Iron_Node *body,
                                       const Iron_Node **what);
/* The lambda a name is bound to (iron_borrow_function_value through a
 * `val`), NULL for a lambda written in place and for anything else. */
const Iron_Node *iron_borrow_bound_lambda(const Iron_Node *e);
/* The lambda a call runs when `callee` is its callee: one bound to a `val`
 * the callee names, or a lambda that is called where it is written
 * (`func() { ... }()`), which runs there and nowhere else (#2658). */
const Iron_Node *iron_borrow_called_lambda(const Iron_Node *callee);
/* The declaration with a body that a call of a `val` bound to a named
 * function runs (`val f = wipe`, then `f()`); NULL otherwise, and for a
 * call that names its function itself. */
const Iron_Node *iron_borrow_bound_callee(const Iron_Node *call);
const Iron_Node *iron_borrow_call_target(const Iron_BorrowSummaries *table, const Iron_Node *n);
/* Is the declaration code that is not in view and may take a lock: code
 * that is not Iron and not the standard library's runtime (an `extern
 * func`, a function or method of a library's `.iron-stub`), or one of the
 * standard library's atomic operations on a bare handle (#2325)? */
bool iron_borrow_callee_foreign(const Iron_BorrowSummary *s, const Iron_Node *decl);
/* Has the program a `main`? Then every type of it is in view; a library's
 * interface may be implemented by the program that uses it. */
bool iron_borrow_whole_program(const Iron_Program *program);

/* The method `type_name.method_name`, or the signature of that name in the
 * interface `type_name`; NULL when there is none. */
const Iron_Node *iron_borrow_method_decl(const Iron_BorrowSummaries *table, const char *type_name,
                                         const char *method_name);

/* The anonymous `init` of a type that takes `arg_count` arguments, or for
 * a type of the runtime its `new` stub (`Mutex(v)` is `Mutex.new(v)`);
 * NULL when the type has neither (construction is then positional). */
const Iron_Node *iron_borrow_init_decl(const Iron_BorrowSummaries *table, const char *type_name,
                                       int arg_count);

/* ── Call order ──────────────────────────────────────────────────────────── */

void iron_borrow_handle_replacement(const Iron_Node *decl, Iron_BorrowSummary *s);
void iron_borrow_guard_setter(const Iron_Node *decl, Iron_BorrowSummary *s, const Iron_BorrowSummaries *table);
const char *iron_borrow_forwarded_field(const Iron_Node *decl, const Iron_BorrowSummaries *table);
Iron_Node *iron_borrow_kept_lambda(Iron_Node *root, Iron_Node *call, const Iron_BorrowSummaries *table,
                                   const Iron_BorrowSummary *runner);
/* `h.f(...)` on a function-typed field `f` of an object: the field's name,
 * or NULL. */
const char *iron_borrow_field_call(const Iron_BorrowSummaries *table, const Iron_Node *call);
/* The lambda `h.f(...)` runs: the one stored in `f` of the local `h` on
 * every path to the call, when every use of `h` is known (as for
 * iron_borrow_kept_lambda); NULL otherwise. */
Iron_Node *iron_borrow_field_call_lambda(Iron_Node *root, Iron_Node *call,
                                         const Iron_BorrowSummaries *table);

void iron_borrow_resource_exit(const Iron_Node *decl, Iron_BorrowSummary *s,
                               const Iron_BorrowSummaries *table, const _Atomic bool *cancel);

bool iron_borrow_integer_function(const Iron_Node *decl, const Iron_BorrowSummaries *table);
void iron_borrow_list_operations(const Iron_Node *decl, Iron_BorrowSummary *s, const Iron_BorrowSummaries *table);
/* Fills `takes` and `takes_only` of `s` from the body of `decl`, reading
 * the takes of the functions it calls: callees first. */
void iron_borrow_takes_infer(const Iron_Node *decl, Iron_BorrowSummary *s,
                             const Iron_BorrowSummaries *table, Iron_Arena *arena,
                             const _Atomic bool *cancel);
/* The argument of `call` in the callee's `slot` (the receiver for the
 * receiver's slot), without an implicit address; NULL when the call does
 * not line up with the summary. */
const Iron_Node *iron_borrow_take_arg(const Iron_BorrowSummary *s, int slot,
                                      const Iron_Node *call);
bool iron_borrow_take_applies(const Iron_BorrowSummary *s, const Iron_BorrowTake *take,
                              const Iron_Node *call);
/* A conditional take whose Bool argument at `call` is a local `val` or a
 * value parameter: that binding's declaration, and in `truth` the value
 * for which the callee ends the place. NULL otherwise. */
const Iron_Node *iron_borrow_take_condition(const Iron_BorrowSummary *s,
                                            const Iron_BorrowTake *take,
                                            const Iron_Node *call, bool *truth);
/* `place` of a take with its root replaced by `root` and, when `index` is
 * not NULL, its index by `index`: the place as the caller names it. */
const Iron_Node *iron_borrow_take_place(const Iron_Node *place, const Iron_Node *root,
                                        const Iron_Node *index, Iron_Span span,
                                        Iron_Arena *arena);

/* Fills `calls` and `then_uses` of the function-typed parameters of `decl`
 * (a function or a method with a body) in its summary `s`. */
bool iron_borrow_call_order_infer(const Iron_Node *decl, Iron_BorrowSummary *s,
                                  const Iron_BorrowSummaries *table);

/* Fills `replaces` of the parameters of the method `decl` in its summary
 * `s`: a setter whose receiver has one field that can hold a borrow
 * (borrow_loans.c). */
void iron_borrow_replaces_infer(const Iron_Node *decl, Iron_BorrowSummary *s,
                                const Iron_Program *program);

/* ── Inference ───────────────────────────────────────────────────────────── */

/* Infers the summary of every function and method that has an Iron body,
 * whatever its stamp, and the join for every interface method: a fixed
 * point over the call graph (borrow_infer.c). Declared summaries are left
 * as stated. */
bool iron_borrow_task_infer(const Iron_Node *decl, Iron_Node *body, Iron_Program *program,
                            Iron_BorrowSummaries *table, Iron_Arena *arena, bool symbolic,
                            const _Atomic bool *cancel_flag);
/* Is the task `spawn` starts, held by the `val` declared by `handle`,
 * awaited on every way out of `root` (the function, lambda or task body
 * the spawn is written in)? False when unsure: `detaches` (6.9.9). */
bool iron_borrow_task_awaited(Iron_Node *root, const Iron_Node *spawn, const Iron_Node *handle,
                              const _Atomic bool *cancel_flag);
/* The values a `var` of the body of `root`, declared by `binding`, is given
 * (`values`, an stb_ds array in the order of the text), and for each read of
 * it, and for the node `also` (may be NULL), which of them it may have there
 * (`reads`, an stb_ds map from the node to an array of positions in
 * `values`). A read in a lambda or a task has no entry, and what one assigns
 * is in `values` alone. Both are the caller's to free. */
typedef struct { const Iron_Node *key; int *value; } Iron_DefinitionReads;
void iron_borrow_definition_reads(const Iron_Node *root, const Iron_Node *binding,
                                  const Iron_Node *also, const Iron_Node ***values,
                                  Iron_DefinitionReads **reads);
void iron_borrow_summaries_infer(Iron_Program *program, Iron_BorrowSummaries *table,
                                 Iron_Arena *arena, const _Atomic bool *cancel_flag);

/* ── The pointers an object keeps (borrow_fields.c) ─────────────────────── */

/* Reads the body of a function. True when its summary grew. */
bool iron_borrow_own_fields_infer(const Iron_Node *decl, Iron_Program *program, const Iron_BorrowSummaries *table,
                                  Iron_BorrowSummary *own, Iron_Arena *arena, bool start);

#endif /* IRON_BORROW_SUMMARY_H */
