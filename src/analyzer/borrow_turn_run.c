/* borrow_turn_run.c: what the first turns of a parallel `for` surely do to
 * the objects of globals (#3818).
 *
 * borrow_handles.c says of a write that it is of one place for every turn,
 * whatever the turns are. That is a fact about the way to the object, and
 * two turns can meet without it: at `pages[i % 2]`, in the two branches of
 * `if i % 2 == 0 { poke(pages[0]) } else { poke(pages[1]) }`, or at an
 * object that a callee pushed into a list, left in a `var` parameter or put
 * two parts deep in a tuple. Which object that is, is a question about
 * values, and here it is answered with values: the first turns are followed
 * statement by statement, each on its own, with the numbers it has. Two of
 * them that write one place of a global race.
 *
 * Only what surely happens is said, so a turn is followed for as long as
 * everything about it is known, and what it wrote until then stands:
 *
 *   - a number, a `Bool` and an object that the turn makes are what they
 *     are. So is what a global was declared with, while nothing changes it
 *     (borrow_turn_facts.c). What else it holds is known by its place alone
 *     (`pages[0].n`), the same for every turn that names it. A handle is
 *     read from there once; had another turn put a new one there meanwhile,
 *     the two would race on that place;
 *   - a value that is not known has a name, made of what it was computed
 *     from (`Val.key`): `pages[0].n < 9` is one question for every turn that
 *     asks it. A condition on one is taken both ways: what one path writes
 *     counts, as for a global written by its name. It counts when the answer
 *     says whether the turn writes, not when it says which object: with
 *     `if h.last or k == 0 { return h }` a turn may be at any object of the
 *     chain. And two turns are compared only when both assumed the same, or
 *     when there is a number for which all is so that they assumed about it
 *     (some_number): `if h.id == i` asks another question in each turn;
 *   - a guard of a `Mutex` or an `RWLock` is held to the end of its block or
 *     of its expression, as the language has it (manual 7.3), and a write
 *     keeps the locks that were held at it (#3829, "Locks" below);
 *   - a task is run where it is started, as the scheduler may do, and the
 *     `drop` block of a value where the value ends (#3868), whether it has a
 *     name, lies in another value or has no name at all (#3879, "Where
 *     values end" below);
 *   - the turn is left where something cannot be followed: code that is not
 *     in view, a function value nothing shows, a write through a value that
 *     is not known, the end of a value where the language or the compiler
 *     has no one order for it.
 *     What stands was done before that, so only the locks it kept can order
 *     it.
 *
 * Two more readings of the loop come after that one, when it found nothing.
 * Where it had to assume an answer, all the answers are taken in turn, for
 * all turns alike ("Every answer"). Where it left a turn, as it does at an
 * atomic, a channel and a value that another turn changes under a lock, two
 * turns are run in one state against each other ("Two turns against each
 * other"), from what `main` did before the loop where that can be followed.
 * All three only add findings (#3835).
 *
 * How many turns there are is read off the range when it says so. When it
 * does not, there are as many as it takes. */
#include "analyzer/borrow_turn_run.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/borrow_runs.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_turn_answers.h"
#include "analyzer/borrow_turn_facts.h"
#include "analyzer/borrow_turn_library.h"
#include "analyzer/borrow_turn_locks.h"
#include "analyzer/borrow_turn_numbers.h"
#include "analyzer/channel_methods.h"
#include "analyzer/concurrency.h"
#include "analyzer/intrinsics.h"
#include "analyzer/method_index.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    TURNS_MAX = 64,      /* turns that are followed */
    TURNS_DEEP = 256,    /* the same in the last reading, when `main` surely leaves no more and more than those (turns_there) */
    WAYS_BITS = 3,       /* the first conditions that are taken both ways */
    ASSUMED_MAX = 32,    /* answers of a way that are weighed against those of another turn */
    WAYS_DEEP = 7,       /* the same in a second reading, when a turn asked more and nothing was found */
    STEPS_TURN = 4000,   /* nodes looked at in one turn, and for the loop */
    STEPS_LONG = 120000, /* the same once more, when a turn had more and nothing was found (#4251) */
    STEPS_LOOP = 60000,
    STEPS_DEEP = 150000, /* and for the loop in a second reading */
    CALLS_MAX = 48,      /* calls inside each other */
    ROUNDS_MAX = 24,     /* of a loop that nothing says the end of */
    LOCKS_MAX = 256,     /* taken by one turn */
    WRITES_MAX = 512,    /* writes kept of one turn */
    WORLD_BITS = 6,      /* questions that are answered both ways for all turns at once */
    WORLD_TURNS = 16,    /* turns that are followed for each such answer */
    PAIR_TURNS = 4,      /* turns that are run against each other */
    PAIR_CUTS = 6,       /* places of a turn where another one comes in between */
    PAIR_WRITES = 6,     /* writes of a turn where it waits for another one */
    PAIR_USES = 12,      /* and uses, where reads count */
    STEPS_PAIR = 1000,   /* nodes looked at in one turn of these, and for the loop */
    STEPS_PAIRS = 150000,
    LIST_MAX = 64,       /* elements of a list of numbers that have a slot each */
    ELEMENTS_MAX = 1000, /* and those of any list that is shifted or sorted one by one */
    TEXT_MAX = 256,      /* bytes of a string whose text is known */
    STEPS_MAIN = 20000,  /* nodes looked at in `main` before the loop */
    NUMBERS_MAIN = 4000000,   /* and in its loops that only calculate (borrow_turn_numbers.c) */
    NUMBERS_WAYS = 30000000,  /* ... on all the ways to the loop (all_paths), ... */
    NUMBERS_TURNS = 20000000,  /* the same for all that the turns do */
    NUMBERS_SOON = 100000,     /* a `while` that looked at more than these is run at once */
    START_MAX = 1024,    /* objects and places that `main` may have made by then: each order starts from a copy */
    PACK_AFTER = 128,    /* objects that the rounds of a loop of `main` made, before the ones that nothing leads to are left out */
    ALIKE_AFTER = 64,    /* rounds of a loop that only fills a list or a channel, before the rest is counted */
    WAITS_AFTER = 4,     /* rounds of a `while` in a turn of a loop before this one: one of them leaves all as it was, or it is no wait for others */
    TRIED_ALL = 400000,  /* values that are tried for what two turns assumed (borrow_turn_answers.c), in all */
    PATHS_MAX = 512,     /* ways to the loop that are followed, of `main` and of the function that has it (follow_paths) */
    ORDERS_MAIN = 20000, /* orders of the steps of `main` and the tasks before the loop, as far as they come to other places (was_here) */
    ORDERS_OTHER = 1000, /* and others of these, at random, when there are more */
    PATHS_OTHER = 64,    /* and others, when there are more than those (other_answer) */
    PATH_ASKS = 160,      /* questions on one of them */
    PATH_ROUNDS = 128,   /* rounds of a loop that nothing says the end of, there (no fewer than TURNS_MAX) */
    PATH_OBJS = 8192,    /* objects and places that one of them may have made */
    TRIED_PATHS = 2000000,  /* values that are tried for what they leave, in all */
    STEPS_PATHS = 300000,   /* nodes looked at on all of them */
    STEPS_WAYS = 600000,    /* and in the turns that are run against each other from these (from_each_way) */
    WAYS_SHARE = 6,         /* a way has this part of these, when there are many */
    WAY_TURNS = 24,         /* turns that are looked at there, beside the late ones */
    WAY_VALUES = 10,        /* how often each clock on the way is given a value, for what the turns ask (next_values) */
    WAY_FEW = 8,            /* and after many others, whose steps are taken anew for each */
    WAY_AFTER = 6,          /* turns, each of which leaves something else, that may run before the two */
    WAY_PAIRS = 4,          /* and twos that are tried after these */
    WAY_ROUNDS = 6,         /* rounds of a long loop that are followed there, before it is passed over */
    ORDER_TURNS = 12,       /* turns whose steps are put in every order (in_every_order) */
    ORDERS_MAX = 20000,     /* states that they come to, from one way with one way to answer */
    ORDERS_ALL = 400000,    /* and where it is asked whether no two turns meet in any (never_together) */
    STEPS_ONE = 4000,       /* nodes looked at in one turn of these, ... */
    STEPS_ORDER = 60000,    /* ... for one way with one way to answer, ... */
    STEPS_ORDERS = 600000,  /* ... and for all of them */
    STEPS_PROOF = 1500000,  /* the same for never_together: only a loop that is refused else is looked at */
    OUTLIVES_MAX = 4,       /* uses of locks and atomics by a turn before which a task of it may start (tasks_outlive) */
    TURNED_MAX = 3,         /* other orders of the turns of a loop on the way (turned_round) */
    ASKED_MAX = 12,         /* conditions of a turn that its number alone tells (turns_apart), ... */
    ASKED_ALL = 400000,     /* ... and how often they are looked at */
    READS_STEP = 48,        /* places that a turn reads on the way to a pause */
    APART_MAX = 12,         /* conditions of a loop that the number of a round tells (rounds_apart), ... */
    APART_ALL = 6000000,    /* ... and how often they are looked at */
    PART_ALL = 40000000,    /* the same where the rounds may do more than to set names (calculated_part) */
    COUNT_ALL = 4000000,    /* nodes that are looked at to calculate what the rounds before set */
    LATE_MAX = 48,          /* turns after the ones that are followed, for a number that the program names (late_turns) */
    IN_ENV = 1 << 16     /* a binding of Run.envs, and not of Run.bindings */
};

/* ── Values ──────────────────────────────────────────────────────────────── */

typedef enum {
    V_UNKNOWN,
    V_INT,
    V_BOOL,
    V_NULL,
    V_REF,    /* a handle to the object `obj` */
    V_OBJ,    /* the value `obj` itself: an object, a list, a map, a tuple, an enum */
    V_FUNC,   /* a function or a lambda */
    V_LOCK,   /* a `Mutex` or an `RWLock`, or a handle to one: `obj` */
    V_GUARD,  /* a guard of the lock `obj` */
    V_SYNC,   /* an atomic or a channel: `obj` */
    V_POINTER, /* a checked pointer: `obj` says where it leads (Obj.points) */
    V_VIEW    /* a view of a part of the list `obj`: `count` elements from `n` on (one of all is a V_REF); or `as_given` */
} ValKind;

typedef struct {
    ValKind          kind;
    bool             negated;   /* V_UNKNOWN: a `Bool`, the opposite of what `key` names */
    bool             may_be_null;
    int              obj;
    long long        n;
    int              count;     /* V_VIEW; V_FUNC: the object that has what the lambda captured and that ends with it, plus one */
    uint64_t         key;       /* V_UNKNOWN: its name, 0 for none; `may_be_null`: of that question */
    bool             capped;    /* V_UNKNOWN: a number, `n` at the most */
    bool             literal;   /* V_UNKNOWN: a string as it is written; another one is another string */
    bool             real;      /* V_UNKNOWN: a `Float` that is known, whose bits are `n` (real_of) */
    bool             rough;     /* ... but for its last digits: another C library may give others (Math.sin) */
    bool             raw;       /* V_UNKNOWN: what a place held before the loop, and not computed */
    bool             drawn;     /* V_UNKNOWN: computed from what a clock or a random number was, which each turn asks for itself (read_out_of) */
    bool             natural;   /* V_UNKNOWN: a number that is never below 0: what a clock says ... */
    long long        below;     /* ... and below this (`t % 3`); 0: that is not told */
    uint64_t         mask;      /* V_UNKNOWN: the places it was computed from, a bit for each; 0: any */
    uint64_t         from;      /* V_UNKNOWN: it is `n` more than the `Int` with this name (0: not told), ... */
    bool             from_raw;  /* ... which is `raw` */
    const Iron_Node *func;
    int              frame;     /* V_FUNC, a lambda: the frame it was written in */
    int              own;       /* V_FUNC, a lambda: the object that has the copies of what it captured which their `copy` blocks changed, plus one (0: none) */
    bool             weak;      /* V_REF: a weak handle, which does not keep the object */
    bool             as_given;  /* V_VIEW: no view but a list, as a call was given it before it grew (grows) */
} Val;

typedef struct { const char *name; Val v; } Slot;

/* The object that the value has, whether it keeps it or not; -1. */
static int object_of(Val v) { return v.kind < V_REF ? -1 : v.kind == V_FUNC ? v.count - 1 : v.obj; }

/* Two places that are written differently are two locks when both are
 * REACH_SURE: a lock is never copied, so nothing but its own name leads to
 * one that lies in a global, or in a local that made it. */
typedef enum {
    REACH_SURE,
    REACH_OWN,       /* in an object that a declaration made: other handles may lead there, no other such place does */
    REACH_HANDLE,    /* through a `shared` handle: any lock that has one */
    REACH_UNKNOWN    /* a parameter, an element nothing says the index of */
} Reach;

typedef struct { bool local; int at; const char *name; } Place;   /* a binding, or a slot of an object */

/* From a place to a part of what lies in it: `name` of the value, of the type
 * `of`, that `from` leads to (NULL: that is the value in the place). */
typedef struct Part { const struct Part *from; const Iron_Type *of; const char *name; } Part;

typedef struct {
    /* What a global holds, known by its place; else the turn's own. */
    bool             shared;
    const char      *path;
    const Iron_Node *global;
    const Iron_Node *outer;     /* no global: the name from outside the loop that leads there (#4129) */
    const char      *global_name;   /* of either */
    const Iron_Node *root;      /* the declaration whose value its slot "" is */
    bool             list;
    bool             fixed;     /* a list of a fixed length, which is copied as an object is */
    bool             copies;    /* something is a copy of it */
    bool             renews;    /* an object whose copy a `copy` block changes */
    bool             read;      /* what a call or a loop was lent: no `copy` block ran for it (lent_copy) */
    bool             exact;     /* a copy whose blocks are run one by one: until then it has what `base` has */
    bool             lent;      /* holds a `nocopy` value: a call has the object itself */
    bool             built;     /* holds a builder: a parameter has the object or a copy */
    int              looped;    /* loops that go over it now */
    bool             lost;      /* what it holds is not known any more */
    int              again;     /* ... since others_run: what it holds has a new name, with this number (0: none) */
    bool             deep;      /* a copy() of `base`: its lists are copied too */
    Reach            reach;     /* of what is shared: how it was come to */
    bool             given;     /* the turn's own, and put where others find it */
    bool             by_hand;   /* an atomic or a channel */
    bool             whole;     /* a map or a set: its slots are all that it holds */
    bool             in_call;   /* a call has it, or a view is of it: not known there any more once another object is put in its place */
    bool             either;    /* a call has `base` itself or a copy: what changes there is not known here */
    bool             handed;    /* a call was given it: a list in it has the length from then (grows) */
    bool             with_call; /* a list: a call was given it, or a value that it is a part of, since it grew */
    int              maker;     /* in Run.made: the declaration whose initializer made it */
    int              base;      /* what it is a copy of, where it has no slot; -1 */
    int              lent_of;   /* it is only lent: the one that the turns share and that is read in its place, plus one (read_there); 0 */
    int              len;       /* of a list; -1: not known */
    const char      *variant;   /* of an enum */
    const Iron_ObjectDecl *type;   /* what it is, behind an interface too; NULL: not known */
    const Iron_Type *elem;     /* a list of a fixed length that a global holds: what is in it; NULL: not told */
    int              from;      /* what is shared: the object it was declared as, in Run.made; -1 */
    bool             jumbled;   /* a list whose elements are known, and not which one is where */
    bool             stirred;   /* a list whose elements may not lie in memory in the order they are numbered in */
    bool             heap;      /* made with `shared`: a capture is a handle to it, and no copy */
    bool             ended;     /* its `drop` block ran, and nothing may read it */
    int              of_name, of_frame;   /* what a lambda captured: the binding it is a copy of, and its frame (0: none) */
    bool             task;      /* what a task returned is in it, until it is awaited */
    bool             part;      /* a name from outside the loop that is no global, or what lies in its value: no turn writes it (E0208) */
    bool             picked;    /* a list of parts of what is shared, whose length is not known */
    uint64_t         as_many;   /* ... the name of that length; 0: not told */
    int              order;     /* of a map or a set, and of a list of its entries: the order they are in has this number (0: none) */
    int              room, head;   /* of a channel: how many it takes; the first one is "[head]", `len` the count */
    const Iron_ListNumber *many;   /* arena: a long list of numbers, `many_count` of them, where it has no slot (#3937) */
    int              many_count;
    const Iron_TableEntry *entries;   /* arena, by their key: all `entry_count` of a map or a set of many numbers, which is `lost` else (#4012) */
    int              entry_count;
    int              crew;      /* a Pool or a TaskGroup: how many of its tasks may run at a time; 0: it is none */
    int              busy;      /* ... and how many of them run now */
    int              keys;      /* of a map or a set of the turn whose keys are objects: the object that has these, each under the name of its entry, plus one (0: none) */
    Slot            *slots;     /* stb_ds: fields, elements ("[0]"), entries, payloads */
    bool             points;    /* no object: where a V_POINTER leads, as a Binding says it */
    Place            place;
    const Part      *to_part;
    int              own_copy, place_born;
} Obj;

typedef struct {
    const Iron_Node *decl;
    const char      *name;
    Val              v;
    bool             is_place;   /* a `var` parameter: the place it was given */
    Place            place;
    bool             pointer;    /* a checked pointer: `is_place`, and it leads to `part` of what lies there; else it is `null` */
    const Part      *part;       /* arena; NULL: to all of it */
    int              own_copy;   /* ... of the copy that a lambda or a task has of it: the frame of that; 0 */
    int              place_born; /* ... `born` of the binding that is its place: another one may have the number later */
    int              depth;      /* the block that it is a name of (0: not told) */
    bool             over;       /* that block is done (names_end) */
    bool             gone;       /* the same, for the pointers that lead there (Run.points) */
    int              born;       /* Run.born when it was declared the last time; 0: not told */
} Binding;

/* Its bindings; for a lambda, a task and a turn: the frame around it, else -1.
 * `kept`: a lambda names them, and may be there after the function is done.
 * `temps`: the values with no name that its callers have. `depth`: of what calls it. */
typedef struct { int first, id, below; bool kept; int temps, depth; } Frame;

/* The bindings of a function that is done, which a lambda still has. */
typedef struct { int id, below; Binding *bindings; } Env;

/* A value with a `drop` block, and where it ends: with the block `depth`,
 * when the guards taken after the first `held` have ended. It is what the
 * binding `at` has then, or `v` when no name has it (-1). */
typedef struct { int depth, frame, at, held; Val v; const Iron_Type *type; const Iron_Node *call; } End;

/* Such a value that the statement made, and that nothing keeps yet. It ends
 * with what uses it, or with the whole expression (`late`; see "Where values
 * end"). `odd`: it is not known which. `guard`: it is only named here so
 * that it is not taken to be gone. */
typedef struct { Val v; const Iron_Type *type; bool late, odd, guard; } Temp;

/* A loop over entries that are in no order the language says. Nothing that
 * one round does may be up to another: what is older than the loop stays as
 * it is, but for what globals hold, which no two rounds may ask. Else what
 * the loop did is not said (`clash`). `ends`: the rounds are the ends of the
 * values that lie in a table, which are as old as the table is. */
typedef struct { int objs, bindings, stores, taken, writes; bool on, clash, ends; } Apart;

typedef struct { int obj; const char *name; } SlotName;

/* A task that was started and did nothing until now (starts_later). `obj`: its handle;
 * `uses`: how often a lock or an atomic is used before it runs. */
/* `log`: where it may be interrupted (Run.scheduled), what was there when it started and before
 * each use of a lock or an atomic that it made. `found`: what it may have read of that.
 * `has`: the locks it holds where it waits. `names`: each `var` that it uses, which the log has
 * as well. */
typedef struct { int at; const Iron_Node *decl; } OwnName;
typedef struct { const Iron_SpawnStmt *task; int around, depth, obj, uses; Obj **log; uint64_t found; struct Lock *has; OwnName *names; int crew, own, home; } Waiting;   /* `depth`: of the block its handle ends with, in the function `around`; -1: it has none. `home`: the function that started it */
/* `crew`: the Pool or the TaskGroup it was started in; -1. `own`: the object that has what it
 * captured. */
/* `around`: the handle is given back by the function that has the task; or the statement moves it,
 * and who has it then is looked for when that is done (settles). */
enum { WITH_CALLER = -2, AT_STATEMENT = -3 };
enum { CHANGED = -1 };   /* Run.oldest */
typedef struct { const char *path, *name; } PathName;

/* What `main` left when it came to the loop. */
typedef struct {
    bool     known;
    Obj     *objs;       /* stb_ds, and the rest */
    Env     *envs;
    int     *twins;
    SlotName *stores;
    int      env;        /* that of the function that has the loop */
    int      orders;     /* the last number it gave to the order of a table */
} Start;

/* The fields that the `copy` block of an object changes. */
typedef struct { const Iron_ObjectDecl *decl; const char **fields; bool all, outside; } Renewed;

/* What was answered. Of a question about one value and a constant also both
 * of these, since one answer may settle another: `n == 1` says that `n < 5`
 * and that not `n == 2`. */
typedef enum { ASK_YES, ASK_EQUAL, ASK_LESS, ASK_MORE } AskKind;
typedef struct {
    uint64_t  key;
    uint64_t  of;
    long long n;
    AskKind   ask;
    bool      value;
    bool      raw;     /* of the place `datum` itself */
    bool      type;    /* which object is behind an interface */
    bool      content; /* is there anything in a value at all (holds_some) */
    bool      there;   /* the program asks whether a value is null, or which variant it is */
    bool      order;   /* which one goes on, and nothing about a value (stays_back) */
    bool      own;     /* of what others left under a lock: the turn took both answers, and it may be that only one can be */
    uint64_t  datum, mask;
} Assumed;

/* One way to the loop (#4187): what was there then, and what was answered on it.
 * `guessed`: something was asked that has no name, so there may be no such way. */
typedef struct { Iron_TurnPinned is; int left; uint64_t *in; } AtPlace;   /* what is there (left_on), and the places that it was calculated from: stb_ds */
typedef struct {
    Start      start;
    Assumed   *assumed;   /* stb_ds */
    uint64_t **about;     /* stb_ds, beside it: the places of the question; NULL: not told (or none) */
    bool       guessed;
    bool       others_ran;   /* Run.others_ran */
    int        came;         /* how often the loop ran before on this way */
    bool       tasks;        /* Run.tasks */
    bool       held;         /* a lock is held while the turns run */
    signed char possible;    /* there are values for which it is come to: 1, not told: -1, not looked up: 0 (way_is_possible) */
    struct { uint64_t key; AtPlace value; } *at;   /* stb_ds: those that were looked up */
} Path;

/* A lock that was taken. */
typedef struct Lock {
    const char *path;    /* NULL: one that the turn made */
    int         obj;
    Reach       reach;
    bool        read;    /* the read guard of an `RWLock` */
    int         since;   /* of one that is held: where Run.taken goes on after it */
    bool        kept;    /* the turn made it, and never gave others anything */
} Lock;

/* What a turn says by being there: when it is not known how many there are, there
 * is more than `over` of what has the name `of`, and more than `from_over` of what
 * that was computed from by adding (Val.from). 0: nothing says so. `mask`: the
 * places the number was computed from. */
typedef struct { uint64_t of, from, mask; long long over, from_over; } Turns;

typedef struct {
    const char      *path;
    const Iron_Node *global, *call, *callee;
    Lock            *held, *taken;   /* arena: the locks held at it, and all that were taken */
    int              held_count, taken_count;
    const char      *global_name;
    bool             read;        /* it reads the place (two turns against each other alone) */
    int              turn, way;   /* `way`: of Run.followed */
    Turns            turns;
    int              times;       /* on this way; the rest is of the first */
    Assumed         *assumed;   /* arena */
    int              assumed_count;
    uint64_t         answers;   /* what it assumed, and what says how many turns there are, as one number (answers_of) */
} Write;

/* One way of a turn: its writes, and whether it was followed to the end with
 * every condition of it taken the other way too. */
typedef struct { int turn, first, end; bool whole, empty, absent, tired; Assumed *assumed; int assumed_count; } Way;   /* `empty`: a value held nothing (holds_some); `absent`: one was null; `tired`: it was left for its length alone */

/* What a global was declared with: a value of Run.made. */
typedef struct { const Iron_Node *decl; const char *name; bool known, busy; Val v; } Declared;

typedef struct { const Iron_Node *expr; int depth; } Deferred;
typedef struct { uint64_t key; const char *value; } Text;
typedef struct { int frame; const Iron_Node *decl; const char *name; } Captured;   /* `decl` NULL: any of the frame */

typedef enum { GO_ON, GO_BREAK, GO_CONTINUE, GO_RETURN } Go;

/* What rounds that were calculated set (calculated_part). `at`: the name or the field, as the
 * loop has it; of the first one NULL, and `n` the round that they ended before. */
typedef struct { const Iron_Node *at; bool known, real, truth; long long n; } PartLeft;

/* May any turn change the global, or what the lock holds? (may_change) */
typedef struct { const Iron_Node *decl; const char *name; bool lock, changes; } Used;

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Program         *program;
    const Iron_ForStmt         *loop;
    Iron_Arena                 *arena;
    Iron_TurnFacts             *facts;      /* read when they are asked for */
    bool                        facts_read;
    Iron_MethodIndex           *methods;    /* made when an interface is met */
    Declared                   *declared;   /* stb_ds */
    Obj                        *made;       /* stb_ds: the objects of `declared` */
    int                        *twins;      /* stb_ds, beside `made`: the shared object that is this one, -1 */
    bool                        vague_paths; /* a way in `objs` goes through an index that is not known */
    int                         crowded;    /* places that an object got while it had half of START_MAX or more, `full`: nearly all */
    int                         full;
    int                         packed;     /* how many of `objs` there were when they were packed (pack) */
    int                         declaring;  /* an initializer is being run */
    int                         maker;      /* the one: an index of `declared` */
    bool                        either;     /* what is copied now is Obj.either */
    bool                        handing;    /* ... and Obj.handed */
    Binding                    *pending;    /* stb_ds: arguments that wait for the later ones, and for the call */
    bool                        lending;    /* ... and Obj.read */
    bool                        exact;      /* ... and Obj.exact */
    int                         own_from;   /* `copy` blocks run on the new value that has the objects from here on, ... */
    bool                        own_changed;   /* ... and changed one of them: it is not what it was copied from any more */
    int                         made_of, made_by;   /* the value `made_of` was copied last, blocks and all, which gave `made_by` (copy_made); -1 */
    Assumed                    *world;      /* stb_ds: answered for all turns alike */
    bool                        worlds;     /* it is asked there */
    bool                        joint;      /* the turns run in one state, one after or in the other */
    bool                        trusts;     /* what is declared is taken to be there at the start of the loop */
    bool                        unsure;     /* something else than the turns changes what was asked for */
    bool                        set_by_hand;   /* and that is an atomic or a channel */
    bool                        asks;       /* something was assumed at all */
    bool                        content;    /* what is asked now is an Assumed.content */
    bool                        there;      /* ... an Assumed.there */
    bool                        leaves;     /* a turn was left somewhere */
    bool                        ended;      /* a turn was followed to its end, with each answer; or there are no two */
    bool                        unsaid;     /* something was asked but whether a value holds anything */
    bool                        told;       /* from what `main` made, every turn was followed to its end, with nothing `unsaid` */
    bool                        cut_short;  /* one of a world was not */
    const Iron_Node          ***quiet;      /* stb_ds, the caller's: copies whose blocks ran and did nothing, whatever is asked; NULL */
    struct Pair                *pair;       /* two turns that are run against each other */
    SlotName                   *stores;     /* stb_ds: changes of what is shared */
    SlotName                   *redone;     /* stb_ds: elements of a fixed length that changed while a loop goes over them */
    Env                        *envs;       /* stb_ds */
    End                        *ends;       /* stb_ds */
    Temp                       *temps;      /* stb_ds */
    int                         how;        /* how the next expression is used (Use) */
    int                         bound_at;   /* the binding that was bound last */
    int                         held_before;   /* how many guards there were at the start of the statement */
    Captured                   *captured;   /* stb_ds: what the lambdas name */
    int                         read_out;   /* the times a part was copied out of a value with no name */
    Text                       *texts;      /* stb_ds: the strings that are known, by their name */
    Renewed                    *renewed;    /* stb_ds */
    Apart                       apart;
    Start                       start;
    bool                        in_main;    /* `main` is run to the loop */
    bool                        reached;    /* and got there */
    bool                        points;     /* a pointer is a value somewhere: V_POINTER */
    bool                        vague;      /* an element was named by a value that is not known */
    int                         task_objs;  /* a task runs: what is older is not its own; 0: none */
    int                         oldest;     /* the oldest object that was changed (CHANGED: a binding, or what is shared) */
    bool                        numbered;   /* ... and a number of a name of the turn was (number_set) */
    int                         round_names;   /* ... for a round of a loop: how many names there were before it, plus one; 0: none runs */
    int                         round_born, born;   /* ... and Run.born then, which counts what was declared */
    int                         wrote;      /* how many writes there were */
    int                         events;     /* uses of a lock, an atomic or a channel */
    int                         events_before;   /* those before the turn */
    int                         came_between;    /* how often another turn did something while this one was in the middle */
    Deferred                   *defers;     /* stb_ds */
    Lock                       *others;     /* stb_ds: held by a turn that waits */
    int                         steps_max;
    Obj                        *objs;       /* stb_ds */
    Binding                    *bindings;   /* stb_ds */
    Frame                      *frames;     /* stb_ds */
    Assumed                    *assumed;    /* stb_ds, of the way being followed */
    ptrdiff_t                   sifted;     /* so many of them are in `sieve` (answer_to); 0 wherever there are fewer, or others */
    uint64_t                    sieve[1024];
    Write                      *writes;     /* stb_ds, of the loop */
    int                         written;    /* those of the way being followed start here */
    Way                        *followed;   /* stb_ds */
    Lock                       *held;       /* stb_ds, the last one taken last */
    Lock                       *taken;      /* stb_ds, by the turn until now */
    Used                       *used;       /* stb_ds: what the turns do to a global or a lock */
    int                         turn;
    Turns                       turns;      /* what this turn says of how many there are */
    int                         ways;       /* how the first conditions are taken, a bit each */
    int                         bits;       /* how many of them are: WAYS_BITS or WAYS_DEEP */
    bool                        deep;       /* the second reading of the loop: it asks more, and weighs sums (Val.from) */
    bool                        asks_more;  /* the first one was left at what the second one follows */
    int                         frame_ids, orders;
    PathName                   *asked_for;  /* stb_ds: elements and entries that a turn named, of values that are not known */
    bool                        walks;      /* has_element is asked for a copy or an end of all, and not of the one that the program reads */
    bool                        whole_used; /* a turn copied or ended such a value, or went over it */
    bool                        tired;      /* the turn was left in a loop that asks something new in each round */
    uint64_t                   *open;       /* stb_ds: the names of numbers and flags that may be any, for what the function says (is_given) */
    Iron_TurnTermOf            *terms;      /* stb_ds: what the names of numbers, flags and lengths stand for */
    struct { uint64_t key; int value; } *tried_before;   /* stb_ds: what came of claims (meeting) */
    struct { uint64_t key; bool value; } *comes;     /* stb_ds: of the writes that are being compared (writes_anyway) */
    struct { uint64_t key; bool value; } *apart_of;  /* stb_ds: of two parameters (are_apart) */
    long long                   tries;      /* how many values may still be tried for them */
    long long                   path_tries; /* and with what the ways to the loop leave; after that nothing is said of these */
    bool                        too_long;   /* a turn on its own had more steps than it may have */
    bool                        long_turns;   /* ... and may have STEPS_LONG now */
    bool                        reads;      /* what each turn reads is kept too, and held against what the others write */
    bool                        some_read;      /* not each place that a turn reads was held against the writes of the other one (run_worlds) */
    int                         none_met, none_after_main;   /* of so many turns no two came to one place, whatever the answers; ... from what `main` left */
    bool                        two_names;  /* ... and what `main` left says more: two places that were taken for two may be one, two locks that were taken for one may be two (look_for_twins) */
    bool                        weighs;     /* the last reading: each turn may ask about something else (sum_of_answers) */
    bool                        outlasts;   /* a loop that is too long is passed over: what others hold is there, and not known (passed_over) */
    bool                        asks_apart; /* two turns that may race did so */
    Start                       was;        /* what `main` left, for the last reading */
    int                         reached_once;   /* how often the program comes to the loop at the most, MANY_TIMES: that is not told; -1: that was not looked up */
    bool                        ahead;      /* the way to the loop is followed with each answer (follow_paths); `in_main` too */
    int                         turned;     /* the turns of the loops on it run in another order (turned_round), and its tasks later (starts_later) */
    int                         within;     /* so many turns on it wait for the one that runs (others_while_waiting) */
    struct Rest                *rest;       /* the turns of one of them that did not run yet (others_while_waiting) */
    int                         beside;     /* turns of a parallel loop run on it: what they read of a clock is in no order */
    bool                        any_order;  /* one of the ways was `one_order` */
    Waiting                    *waiting;    /* stb_ds */
    bool                        scheduled;  /* they go on step by step, in each order (tasks_go_on) */
    bool                        asked_twice;   /* a turn asked again about what it cannot be told of (is_free) */
    bool                        recalls;    /* ... and what it read of a clock is a number then (two_questions) */
    bool                        outlives;   /* a task that a turn starts runs as late as its handle ends (tasks_outlive) */
    int                         outlives_uses;   /* ... or before the turn uses a lock or an atomic for this time; 0: not before that */
    bool                        waited;     /* ... and one was still waiting then */
    bool                        in_turn;    /* ... and a turn started one */
    bool                        may_wait;   /* there is a task that could start later */
    int                         reads_now;  /* the lock or the atomic that is used next, when that reads what is in it; -1 */
    struct Piece               *piece;      /* the task that runs a part of its way */
    struct { uint64_t key; bool value; } *orders_seen;   /* stb_ds: where `main` was, with what was there: other orders that come there do nothing else (was_here) */
    bool                        any_answers;   /* the answers are not each in turn (other_answer) */
    int                         uses_main;  /* how often `main` used a lock or an atomic on this way */
    bool                        asked_again;   /* the function that has the loop used a lock or an atomic twice before it */
    bool                        at_home;    /* ... from the start of the function that has the loop */
    bool                       *answers;    /* stb_ds: those of this way */
    bool                        together_known, together_never;   /* never_together */
    long long                   ordered;    /* nodes looked at to put steps in every order (in_every_order) */
    bool                        guessed;    /* Path.guessed */
    bool                        never;      /* no number makes the answers of this way right */
    bool                        around;     /* the loop is in another one of its function */
    bool                        by_value;   /* a function value may come to it */
    const Iron_Node           **leading;    /* stb_ds: the functions that may, and this one (times_come) */
    bool                        passes, passed;   /* the turns of other loops are not run on the way (pass_turns); there are such loops */
    bool                        by_global;  /* what a global is declared with may come to the loop, before `main` */
    bool                        one_order;  /* turns or tasks that use a lock, an atomic or a channel ran on it, one after the other: they may do so in another order */
    int                         watched;    /* objects that were there before such turns, ... */
    bool                        stirs;      /* ... and one of them changed under a lock */
    uint64_t                    stirred;    /* ... which, and to what */
    const Path                 *way;        /* the turns are run from what it left (from_way) */
    Iron_TurnPinned            *values;     /* stb_ds: what the places have that the answers on it were calculated from, with `drawn` */
    int                         drawn;      /* the turns get the answers of these; 0: each answer in turn */
    bool                        was_ordered;   /* ... on the way of Run.was */
    bool                        tasks;      /* a task was started on it, which may still run beside the turns */
    bool                        others_ran; /* ... and there were turns or calls on it that were not run: a global that is first named after them is not what it was declared with */
    bool                        stirred_first;   /* what a global is declared with changes another one (run_initializers) */
    int                         came;       /* how often this way came to the loop */
    Path                       *from_main, *from_home;   /* stb_ds */
    Path                      **paths;      /* the one that is being filled */
    struct { uint64_t key; unsigned char *value; } *alone;   /* stb_ds, the values in the arena: alone_on */
    struct { uint64_t key; int value; } *on_paths;   /* stb_ds: what came of the answers of two turns (on_some_path) */
    Write                       met[2];     /* the two that run_worlds reported last */
    Write                       aside[2];   /* two writes that were not reported (set_aside) */
    bool                        withheld;   /* ... there are such */
    bool                        paths_known;
    bool                        main_told, home_told;    /* these are all the ways that there are */
    bool                        own_order;  /* the loop itself ran on the way, in one order of many */
    bool                        told_but;   /* all that is not told of the ways is for that (all_paths) */
    int                         first_ways; /* so many of `in_order` are these ways, when `told_but` holds of those of `main`; 0 */
    bool                        one_end;    /* each order of the steps left the same (in_every_order) */
    long long                   turn_count; /* how many turns the loop has; -1: not known */
    int                         turns_max;  /* how many are followed */
    long long                  *late;       /* stb_ds: turns after these that are followed too (late_turns) */
    long long                   late_value[LATE_MAX];   /* beside it: what the loop variable is there */
    long long                   first;      /* what it is in the first turn */
    bool                        late_known;
    long long                   count_used;    /* nodes looked at to calculate what such rounds set (counts_all) */
    long long                   part_used;     /* nodes looked at in calculated_part */
    struct { uint64_t key; PartLeft *value; } *parts;   /* stb_ds, the values too: what such rounds left */
    long long                  *written_numbers;   /* stb_ds: those that the loop and what it calls are written with (numbers_written) */
    bool                        many_orders;   /* not all of them were looked at (in_every_order) */
    bool                        folds;      /* a round of a wait that only set such numbers leaves the turn where it was (round_over) */
    bool                        counted_on; /* ... there was one */
    bool                        gives_up;   /* ... and its rounds are calculated up to the one that does something else (passes_wait) */
    bool                        by_itself;  /* ... which is done now: nobody else does anything */
    bool                        silent;     /* ... and is asked (asked_alone) */
    ptrdiff_t                   taken_before;   /* Run.taken before the round that came before */
    Used                       *unread;     /* stb_ds: names of numbers; `changes`: they are read */
    bool                        hurries;    /* rounds that only count with locks and atomics are passed over, but for some (pass_syncs) */
    long long                   apart_asked;   /* how often conditions of rounds were looked at (next_apart) */
    struct { uint64_t key; long long value; } *apart_rounds;   /* stb_ds: what that said */
    Path                       *in_order;   /* stb_ds: ways of `main` on which turns that use a lock ran one after the other. There are such, but not only these. */
    int                         beyond;     /* may it have more than are followed? -1: that was not looked up (all_followed) */
    bool                        not_ever;   /* the last two that were compared never write together, on any of them */
    bool                        proved;     /* and so it was for all, with every turn followed to its end */
    Used                       *calculated; /* stb_ds: parameters; `changes`: more is done with it before the loop than to calculate */
    Used                       *free_params;   /* stb_ds: what given_free said of parameters, `changes` when not */
    Used                       *given;      /* stb_ds: parameters; `changes`: the function names it before the loop */
    uint64_t                   *lengths;    /* stb_ds: the names of how many there are in a list or a map */
    int                         readings;   /* how often the turn asked a clock, or for a random number */
    int                         agains;     /* how often others_run lost what others hold */
    int                         steps, total;
    long long                   numbers;    /* nodes of loops that only calculate which may still be looked at */
    int                         depth;      /* blocks around the statement */
    const Iron_Type            *gives;      /* the last `return` gave a value of this type, which has a `drop` block */
    bool                        gave;       /* something the turn made is where others find it */
    bool                        blocks;     /* the program has such blocks */
    bool                       *meets;      /* and a turn has a value with one that others see */
    bool                        closures;   /* a lambda was made: it names the bindings as they are */
    bool                        counted;    /* it is known how many turns there are */
    bool                        left;       /* the turn is not followed any further */
    bool                        tried;      /* ... than this statement: a `try` met an `Err`, and the function returns */
    const Iron_Node            *call, *callee;   /* in the body of the loop, being run */
    const Iron_Node            *doing;      /* the statement */
    const Iron_ForStmt         *round_of;   /* the loop whose body was come to last */
    Val                         result, bound;   /* `bound`: what was bound last */
    bool                        over_pointers;   /* an argument of a function value is evaluated: a call in it that only reads, and is not followed through a pointer, gives an unknown number (call_value) */
    Val                         parsed;     /* what `String._parse_status()` says now */
} Run;

static uint64_t hash_u64(uint64_t h, uint64_t x) {
    h ^= x + 0x9e3779b97f4a7c15u + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdu;
    return h ^ (h >> 32);
}

static uint64_t hash_str(uint64_t h, const char *s) {
    for (; s && *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3u;
    return hash_u64(h, 1);
}

/* The name of a value made of others by `what`; none when one has none. */
static uint64_t name_of(uint64_t what, uint64_t a, uint64_t b) {
    if (!a || !b) return 0;
    uint64_t h = hash_u64(hash_u64(hash_u64(0x7475726e, what), a), b);
    return h ? h : 1;
}

static Val unknown(uint64_t key) { return (Val){ .kind = V_UNKNOWN, .key = key }; }

static uint64_t bit_of(uint64_t key) { return (uint64_t)1 << ((key ^ (key >> 17)) & 63); }

/* What a place held before the loop. */
static Val datum(uint64_t key) { return (Val){ .kind = V_UNKNOWN, .key = key, .raw = true, .mask = bit_of(key) }; }

static uint64_t mask_of(Val v) { return v.kind != V_UNKNOWN || v.literal ? 0 : v.mask ? v.mask : ~(uint64_t)0; }

/* A value computed from `a` and `b`. */
static Val computed(uint64_t key, Val a, Val b) {
    Val v = unknown(key);
    v.mask = mask_of(a) | mask_of(b);
    v.drawn = a.drawn || b.drawn;
    return v;
}

/* Is it a number with a name, and nothing else that is told of it? */
static bool is_named_number(Val v) { return v.kind == V_UNKNOWN && v.key && !v.literal && !v.real && !v.negated && !v.capped; }

/* `x + by`: `by` is added to what `x` was computed from by adding. */
static bool added(Val x, long long by, Val *out) {
    long long n;
    if (!is_named_number(x) || __builtin_add_overflow(x.from ? x.n : 0, by, &n)) return false;
    const uint64_t from = x.from ? x.from : x.key;
    const bool raw = x.from ? x.from_raw : x.raw;
    Val v = unknown(n ? name_of(61, from, (uint64_t)n) : from);
    v.mask = mask_of(x);
    v.drawn = x.drawn;
    v.raw = !n && raw;
    if (n) v.from = from, v.n = n, v.from_raw = raw;
    *out = v;
    return true;
}

/* The same in the first reading: it has a name of its own there. */
static Val as_computed(Val sum, uint64_t key) {
    sum.key = key;
    sum.raw = false;
    return sum;
}
static Val number(long long n) { return (Val){ .kind = V_INT, .n = n }; }
static Val truth_of(bool b) { return (Val){ .kind = V_BOOL, .n = b }; }

/* A string whose bytes are known. */
static Val written(Run *r, const char *s, size_t n) {
    Val v = unknown(iron_turn_text_key(s, n));
    v.literal = true;
    if (n <= TEXT_MAX && !memchr(s, 0, n) && hmgeti(r->texts, v.key) < 0) {
        const char *text = iron_arena_strdup(r->arena, s, n);
        if (text) hmput(r->texts, v.key, text);
    }
    return v;
}

/* The text of the value where it is put into a string, or where it is one;
 * NULL when it is not known. */
static double real_of(Val v);
static const char *text_of(Run *r, Val v, const Iron_Type *type, char *buf, size_t n) {
    if (v.kind == V_UNKNOWN && v.real) return buf && !v.rough && iron_turn_real_text(real_of(v), type && type->kind == IRON_TYPE_FLOAT32, buf, n) ? buf : NULL;
    if (v.kind == V_BOOL) return v.n ? "true" : "false";
    if (v.kind == V_INT) {
        snprintf(buf, n, "%lld", v.n);
        return buf;
    }
    ptrdiff_t at = v.kind == V_UNKNOWN && v.literal ? hmgeti(r->texts, v.key) : -1;
    return at >= 0 ? r->texts[at].value : NULL;
}

/* The same of a string whose bytes and characters are one. */
static const char *ascii_of(Run *r, Val v) {
    const char *s = v.kind == V_UNKNOWN ? text_of(r, v, NULL, NULL, 0) : NULL;
    for (const char *p = s; p && *p; p++)
        if ((unsigned char)*p >= 0x80) return NULL;
    return s;
}

static bool in_proof(const Run *r);
static void name_changes(Run *r, int at);
static void tasks_start(Run *r, const Lock *want);

static Val stop(Run *r) {
    r->left = true;
    return unknown(0);
}

static const Iron_Type *type_of(const Iron_Node *e) {
    return e && e->kind >= IRON_NODE_INT_LIT && e->kind <= IRON_NODE_AWAIT ? ((const Iron_ExprNode *)e)->resolved_type
         : e && e->kind == IRON_NODE_ENUM_CONSTRUCT ? ((const Iron_EnumConstruct *)e)->resolved_type : NULL;
}

static const Iron_Type *bare(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t;
}

static const Iron_Type *behind(const Iron_Type *t) {
    t = bare(t);
    if (t && t->kind == IRON_TYPE_RC) return bare(t->rc.inner);
    if (t && t->kind == IRON_TYPE_WEAK_RC) return bare(t->weak_rc.inner);
    return t;
}

/* `*T` and `?*T`. */
static bool is_pointer(const Iron_Type *t) {
    t = bare(t);
    return t && t->kind == IRON_TYPE_PTR && !t->ptr.is_unchecked;
}

/* What the value is of, or what the pointer leads to. */
static const Iron_Type *pointed(const Iron_Type *t) { return is_pointer(t) ? bare(t)->ptr.pointee : t; }

static bool is_scalar(const Iron_Type *t) {
    t = bare(t);
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING);
}

static bool is_string(const Iron_Type *t) {
    t = bare(t);
    return t && t->kind == IRON_TYPE_STRING;
}

/* 64 bits, which wrap (manual 3.2). */
static bool is_int(const Iron_Type *t) { return t && (t->kind == IRON_TYPE_INT || t->kind == IRON_TYPE_INT64); }

/* A `Float` as it is written. It may be put where a `Float32` is, and then
 * two that differ may be one: such a one is no `literal`. */
static Val real(double d) {
    if (d == 0) d = 0;   /* (and not -0.0) */
    Val v = unknown(0);
    memcpy(&v.n, &d, sizeof(d));
    v.key = name_of(25, (uint64_t)v.n | 1, ((uint64_t)v.n >> 1) + 1);   /* (0.0 has a name, too) */
    v.real = true;
    v.literal = (double)(float)d == d;
    return v;
}

static double real_of(Val v) {
    double d;
    memcpy(&d, &v.n, sizeof(d));
    return d;
}

static Val rough_real(double d, bool rough) {
    Val v = real(d);
    if (!rough) return v;
    v.rough = true;
    v.literal = false;
    v.key = name_of(26, v.key, 1);
    return v;
}

/* Are the two one item of a list, or is `a` the lesser one? 1: yes, 0: no,
 * -1: that is not known. */
static int compared(Val a, Val b, bool less) {
    if (a.kind == V_INT && b.kind == V_INT) return less ? a.n < b.n : a.n == b.n;
    if (a.kind == V_BOOL && b.kind == V_BOOL && !less) return a.n == b.n;
    if (a.kind != V_UNKNOWN || b.kind != V_UNKNOWN || a.real != b.real) return -1;
    if (a.real) {
        double x = real_of(a), y = real_of(b);
        if ((a.rough || b.rough) && fabs(x - y) <= 1e-9 * fmax(fabs(x), fabs(y)) + 1e-12) return -1;
        if (x == y) return !less;
        return (float)x == (float)y ? -1 : less && x < y;
    }
    return a.literal && b.literal && !less ? a.key == b.key : -1;
}

static bool orders(const Iron_Type *t) {
    t = behind(t);
    return t && t->kind == IRON_TYPE_OBJECT && iron_sync_type(t);
}

static bool named_sync(const Iron_Type *t, const char *name) {
    t = behind(t);
    return orders(t) && strcmp(t->object.decl->name, name) == 0;
}

static bool is_lock(const Iron_Type *t) { return named_sync(t, "Mutex") || named_sync(t, "RWLock"); }

static bool is_guard(const Iron_Type *t) {
    return named_sync(t, "MutexGuard") || named_sync(t, "RWReadGuard") || named_sync(t, "RWWriteGuard");
}

/* One that is not followed: a channel, an atomic. */
static bool is_task(const Iron_Type *t) {
    t = behind(t);
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name && (strcmp(t->object.decl->name, "Task") == 0 || strcmp(t->object.decl->name, "IronTaskHandle") == 0);
}
/* `had`: the types that were looked at. Each is looked at once: an enum may have itself in many places. */
typedef struct { const void *had[64]; int count; } TypesSeen;

static bool tasks_in(const Iron_Type *t, TypesSeen *seen) {
    for (int k = 0; t && k < 8 && bare(t)->kind == IRON_TYPE_ARRAY; k++) t = bare(t)->array.elem;
    if (!t) return false;
    if (is_task(t)) return true;
    t = behind(t);
    const Iron_ObjectDecl *od = t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    const Iron_EnumDecl *ed = t->kind == IRON_TYPE_ENUM ? t->enu.decl : NULL;
    if (!od && !ed && t->kind != IRON_TYPE_TUPLE) return false;
    const void *is = od && !od->generic_param_count ? (const void *)od : ed && !t->enu.type_args ? (const void *)ed : (const void *)t;
    for (int i = 0; i < seen->count; i++)
        if (seen->had[i] == is) return false;
    if (seen->count == (int)(sizeof(seen->had) / sizeof(*seen->had))) return true;   /* (that is not told) */
    seen->had[seen->count++] = is;
    for (int i = 0; od && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *in = f && f->resolved_type ? f->resolved_type : f ? f->field_type_cached : NULL;
        if (in && tasks_in(in, seen)) return true;
    }
    if (od && ((t->object.elem && tasks_in(t->object.elem, seen)) || (t->object.elem2 && tasks_in(t->object.elem2, seen)))) return true;   /* (the values of a map, too) */
    for (int i = 0; t->kind == IRON_TYPE_TUPLE && i < t->tuple.elem_count; i++)
        if (t->tuple.elem_types[i] && tasks_in(t->tuple.elem_types[i], seen)) return true;
    for (int i = 0; ed && t->enu.variant_payload_types && i < ed->variant_count; i++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
        for (int k = 0; ev && t->enu.variant_payload_types[i] && k < ev->payload_count; k++)
            if (t->enu.variant_payload_types[i][k] && tasks_in(t->enu.variant_payload_types[i][k], seen)) return true;
    }
    return false;
}
/* A handle, or a list, an object, a map, a tuple or an enum that may have some. */
static bool has_tasks(const Iron_Type *t) {
    TypesSeen seen = { .count = 0 };
    return tasks_in(t, &seen);
}
static bool orders_by_hand(const Iron_Type *t) { return orders(t) && !is_lock(t) && !is_guard(t) && !is_task(t); }

typedef struct { const Iron_BorrowSummaries *table; bool ends; } BlockScan;

/* A call of a function of the program, or a value that has blocks of its
 * own: what these do when the value ends is in no summary of the block. */
static bool block_visit(Iron_Visitor *v, Iron_Node *n) {
    BlockScan *b = v->ctx;
    const Iron_Node *made = n->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)n)->init
                          : n->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)n)->init
                          : n->kind == IRON_NODE_CONSTRUCT || n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ? n : NULL;
    if (!made) return true;
    const Iron_Node **run = iron_borrow_end_blocks_of(type_of(made));
    for (ptrdiff_t i = 0; i < arrlen(run); i++) b->ends |= !iron_borrow_decl_is_foreign(run[i]) && iron_stdlib_origin_classify(run[i]->span.filename) != 1;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_Node *to = iron_borrow_call_target(b->table, n);
        b->ends |= to && !iron_borrow_decl_is_foreign(to) && iron_stdlib_origin_classify(to->span.filename) != 1;
    }
    return !b->ends;
}

/* Does the `drop` or `copy` block do something to what others hold? */
static bool reaches_out(const Run *r, const Iron_Node *block) {
    /* (Where it is asked what each turn reads, one that only reads counts too.) */
    if (in_proof(r) && iron_stdlib_origin_classify(block->span.filename) != 1) {
        const Iron_Node *body = block->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)block)->body : NULL;
        if (!body || body->kind != IRON_NODE_BLOCK || ((const Iron_Block *)body)->stmt_count > 0) return true;
    }
    const Iron_BorrowSummary *s = iron_borrow_summary_of(r->table, block);
    if (!s || !s->steady || s->changed_global_count > 0) return true;
    for (int k = 0; k < s->param_count; k++)
        if (s->params[k].shared_writes) return true;
    /* (One of the library ends what is its own.) */
    if (iron_stdlib_origin_classify(block->span.filename) == 1) return false;
    if (s->written_global_count > 0 || s->writes_globals || s->touches_guarded || s->locks || s->by_hand) return true;
    BlockScan scan = { r->table, false };
    Iron_Visitor v = { &scan, block_visit, NULL };
    if (block->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)block)->body) return true;
    iron_ast_walk(((const Iron_MethodDecl *)block)->body, &v);
    return scan.ends;
}

/* Does one of the `copy` blocks among these change the copy itself? */
static bool some_change_copy(const Run *r, const Iron_Node **run) {
    for (ptrdiff_t i = 0; i < arrlen(run); i++) {
        if (run[i]->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)run[i])->is_copy || iron_borrow_decl_is_foreign(run[i])) continue;
        const Iron_BorrowSummary *s = iron_borrow_summary_of(r->table, run[i]);
        const Iron_BorrowParamSummary *self = s && s->has_self ? iron_borrow_summary_param(s, 0) : NULL;
        if (!self || self->writes || self->changes || self->moves) return true;
    }
    return false;
}

/* ... one of those that a copy of a value of the type runs? */
static bool changes_copy(const Run *r, const Iron_Type *t) {
    return r->blocks && t && some_change_copy(r, iron_borrow_copy_blocks_of(t));
}

/* Does one of the `copy` blocks that a copy of a value of the type runs do so,
 * or one of the others, when the value ends? The type of a function value says
 * nothing of what was captured. A copy of it runs no block, whatever that is:
 * it shares what it has with the first one. Its end runs those of what some
 * lambda of the program captured, and no others (#4353). */
static bool some_reach_out(const Run *r, const Iron_Type *t, bool copy) {
    const Iron_Node **run = !r->blocks || !t ? NULL : copy ? iron_borrow_copy_blocks_of(t) : iron_borrow_end_blocks_of(t);
    for (ptrdiff_t i = 0; i < arrlen(run); i++) {
        bool is = run[i]->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)run[i])->is_copy;
        if (is == copy && !iron_borrow_decl_is_foreign(run[i]) && reaches_out(r, run[i])) return *r->meets = true;
    }
    return false;
}

/* May a value of the type run such a block, when it ends or is copied, or when
 * a part of it is: what lies behind a handle is copied where it is read out
 * (`made().c`). One that is not Iron ends what is its own. */
static bool runs_blocks(const Run *r, const Iron_Type *t) {
    const Iron_Node **run = r->blocks && t ? iron_borrow_end_blocks_of(t) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(run); i++)
        if (!iron_borrow_decl_is_foreign(run[i]) && reaches_out(r, run[i])) return *r->meets = true;
    return some_change_copy(r, run);
}
static bool has_copy_block(const Run *r, const Iron_Type *t) { return r->blocks && t && iron_borrow_copy_block_in(t); }

/* Is what a copy of the type does followed? Others see it, or it is what the
 * copy holds then. */
static bool copies_out(const Run *r, const Iron_Type *t) { return some_reach_out(r, t, true) || changes_copy(r, t); }
static bool ends_out(const Run *r, const Iron_Type *t) { return some_reach_out(r, t, false); }

/* A name, an element, or a field of one: what keeps it copies it. A field of
 * a new object is moved out of it (`P(x).a`). */
static bool is_place(const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
    return e && (e->kind == IRON_NODE_IDENT || e->kind == IRON_NODE_INDEX);
}

/* Does the list or the map keep the argument `i` of the method, or give it
 * back? A key that is asked for is only looked at. */
static bool keeps_argument(const Iron_MethodCallExpr *mc, const Iron_Type *t, int i) {
    const char *m = mc->method;
    if (t->kind == IRON_TYPE_ARRAY)
        return i == 0 ? strcmp(m, "push") == 0 : i == 1 && (strcmp(m, "insert") == 0 || strcmp(m, "set") == 0 || strcmp(m, "set_unchecked") == 0);
    if (t->kind != IRON_TYPE_OBJECT) return false;
    return t->object.elem2 ? strcmp(m, "put") == 0 || (i == 1 && strcmp(m, "get_or") == 0) : i == 0 && strcmp(m, "add") == 0;
}

/* Has the lambda or the task a copy of what it names? A list it only
 * borrows. */
static bool copies_capture(const Iron_CaptureEntry *c) {
    const Iron_Type *t = bare(c->type);
    if (t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0) return false;
    return !c->is_borrowed && !c->is_mutable && !iron_type_holds_interface(c->type) && !iron_type_nocopy_part(c->type);
}

/* The statement made a value that ends in a way that others see. (A function
 * does by what it captured.) What a global holds does not end with a name
 * for it. */
static void made_one(Run *r, Val v, const Iron_Type *t) {
    if (r->left || (v.kind == V_FUNC && !v.count) || v.kind == V_NULL || v.kind == V_INT || v.kind == V_BOOL || v.kind == V_GUARD || v.weak) return;
    if (v.kind == V_REF && r->objs[v.obj].shared) return;
    for (ptrdiff_t i = 0; v.kind == V_OBJ && i < arrlen(r->temps); i++)
        if (r->temps[i].v.kind == V_OBJ && r->temps[i].v.obj == v.obj && !r->temps[i].guard) return;
    const Iron_Type *is = bare(t);
    bool one = iron_type_nocopy_part(t) != NULL && is && is->kind != IRON_TYPE_ARRAY && is->kind != IRON_TYPE_RC;
    arrput(r->temps, ((Temp){ .v = v, .type = t, .late = one, .odd = one && (is != t || is->kind != IRON_TYPE_OBJECT) }));
}

/* Does one of the values with no name from `from` on end in a way that others
 * see? One that has only a `copy` block does not. */
static bool temps_end(const Run *r, ptrdiff_t from) {
    for (ptrdiff_t i = from; i < arrlen(r->temps); i++)
        if (ends_out(r, r->temps[i].type)) return true;
    return false;
}

static ptrdiff_t temp_of(const Run *r, Val v) {
    for (ptrdiff_t i = arrlen(r->temps) - 1; i >= 0; i--) {
        const Temp *t = &r->temps[i];
        if (!t->guard && t->v.kind == v.kind && (v.kind == V_UNKNOWN || (v.kind == V_FUNC ? t->v.count == v.count : v.kind >= V_REF && t->v.obj == v.obj))) return i;
    }
    return -1;
}

/* Something keeps the value now, and it ends with that. */
static bool taken_up(Run *r, Val v) {
    ptrdiff_t i = arrlen(r->temps) ? temp_of(r, v) : -1;
    if (i >= 0) arrdel(r->temps, i);
    return i >= 0;
}

/* What a local of this function holds does not end with the block of the
 * local, but where it is moved to. False when it is no such value. */
static bool moved_on(Run *r, Val v) {
    for (ptrdiff_t i = arrlen(r->ends) - 1; !r->left && (v.kind == V_OBJ || v.kind == V_REF) && i >= 0; i--) {
        const End e = r->ends[i];
        if (e.at < 0 || e.frame != arrlast(r->frames).id || r->bindings[e.at].v.kind != v.kind || r->bindings[e.at].v.obj != v.obj) continue;
        r->bindings[e.at].v = unknown(0);
        arrdel(r->ends, i);
        return true;
    }
    return false;
}

/* ── Objects ─────────────────────────────────────────────────────────────── */

static int new_obj(Run *r, bool list) {
    arrput(r->objs, ((Obj){ .base = -1, .from = -1, .list = list, .len = list ? 0 : -1, .maker = r->declaring ? r->maker : -1 }));
    return (int)arrlen(r->objs) - 1;
}

static void read_there(Run *r, int obj, const char *name);

static Slot *slot_in(Run *r, int obj, const char *name) {
    if (r->pair) read_there(r, obj, name);   /* (also who looks at it in another way than slot_get) */
    Slot *s = r->objs[obj].slots;
    for (ptrdiff_t i = 0; i < arrlen(s); i++)
        if (s[i].name == name || strcmp(s[i].name, name) == 0) return &s[i];
    return NULL;
}

static const char *joined(Run *r, const char *a, const char *b) {
    size_t n = strlen(a), m = strlen(b);
    char *s = iron_arena_alloc(r->arena, n + m + 1, 1);
    if (!s) return "";
    memcpy(s, a, n);
    memcpy(s + n, b, m + 1);
    return s;
}

/* The path of a slot of what a global holds. */
static const char *path_of(Run *r, const Obj *o, const char *name) {
    if (!*name) return o->path;
    return *name == '[' || *name == '#' ? joined(r, o->path, name) : joined(r, joined(r, o->path, "."), name);
}

static bool stays(Run *r, int obj);
static bool made_there(const Iron_Node *d);
static bool from_declared(Run *r, int obj, const char *name, const Iron_Type *type, Val *v);
static bool declared_of(Run *r, const Iron_Symbol *sym, Val *v);
static bool stale(const Run *r, int obj, const char *name);
static bool slot_changes(Run *r, int obj, const char *name, const Iron_Type *type);
static bool declared_there(Run *r, int obj, const char *name);
static bool changed_before(Run *r, int obj, const char *name, const Iron_Type *type);
static const Iron_TurnFacts *facts_of(Run *r);
static bool up_to_order(Run *r, int obj, const char *name, const Iron_Type *type);
static bool among_many(const Obj *o, const char *name, const Iron_Type *type, Val *v);
static bool is_whole(const Run *r, int obj);

/* What is at a place of a global that the turn did not write yet. */
static void blur(Run *r, int obj, const char *name);
static bool may_be_one(const char *a, const char *b);

/* The object was not come to until now: what was written where it may be? */
static void written_before(Run *r, int obj) {
    const char *path = r->objs[obj].path;
    r->vague_paths |= strstr(path, "?]") != NULL;
    for (ptrdiff_t i = 0; r->vague_paths && i < arrlen(r->stores); i++) {
        const Obj *w = &r->objs[r->stores[i].obj];
        if (r->stores[i].obj != obj && w->shared && w->path && may_be_one(path, w->path)) blur(r, obj, r->stores[i].name);
    }
}

static bool is_open_number(const Run *r, uint64_t key) {
    for (ptrdiff_t i = 0; i < arrlen(r->open); i++)
        if (r->open[i] == key) return true;
    return false;
}

typedef struct {
    const Iron_ForStmt *loop;
    const char         *name;     /* NULL: the loop is looked for */
    int                 loops;    /* around what is visited */
    const Iron_Node    *around;   /* the first of those around the loop */
    const Iron_Node    *outer;    /* ... while it is looked for */
    bool                found, named;
} BeforeLoop;

static bool is_loop(const Iron_Node *n) { return n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_WHILE; }

static bool find_loop_visit(Iron_Visitor *v, Iron_Node *n) {
    BeforeLoop *b = v->ctx;
    if (n == (const Iron_Node *)b->loop) {
        b->found = true;
        b->around = b->loops ? b->outer : NULL;
    }
    if (is_loop(n) && b->loops++ == 0) b->outer = n;
    return !b->found;
}

static void find_loop_after(Iron_Visitor *v, Iron_Node *n) {
    if (is_loop(n)) ((BeforeLoop *)v->ctx)->loops--;
}

static bool named_before_visit(Iron_Visitor *v, Iron_Node *n) {
    BeforeLoop *b = v->ctx;
    const Iron_Span at = b->loop->span;
    if (n == (const Iron_Node *)b->loop || b->named) return false;
    if (n->kind == IRON_NODE_IDENT && strcmp(((const Iron_Ident *)n)->name, b->name) == 0)
        b->named |= b->loops > 0 || n->span.line < at.line || (n->span.line == at.line && n->span.col < at.col);
    return true;
}

/* Is what the object holds up to the caller alone? `work(m, n)` may be given any
 * `n`, but `val last = n - 1` is no number of its own, and after `if n > 1 {
 * return }` it is not any number. So it is a parameter that the function names
 * nowhere before the loop, nor in a loop around it. */
static bool is_given(Run *r, int obj) {
    const Iron_Node *d = r->objs[obj].outer;
    const char *name = r->objs[obj].global_name;
    if (!d || !name || d->kind != IRON_NODE_PARAM || ((const Iron_Param *)d)->is_var || !r->program) return false;
    for (ptrdiff_t i = 0; i < arrlen(r->given); i++)
        if (r->given[i].decl == d) return !r->given[i].changes;
    BeforeLoop b = { .loop = r->loop };
    const Iron_Node *home = NULL;
    const Iron_Span at = r->loop->span;
    for (int i = 0; i < r->program->decl_count && !home; i++) {
        Iron_Node *of = r->program->decls[i];
        if (!of || of->span.filename != at.filename || of->span.line > at.line || of->span.end_line < at.line) continue;
        b.loops = 0;
        Iron_Visitor v = { &b, find_loop_visit, find_loop_after };
        iron_ast_walk(of, &v);
        if (b.found) home = of;
    }
    b.name = name;
    b.loops = 0;
    b.named = !home;
    Iron_Visitor v = { &b, named_before_visit, NULL };
    if (home) iron_ast_walk((Iron_Node *)home, &v);
    b.loops = 1;
    if (b.around && !b.named) iron_ast_walk((Iron_Node *)b.around, &v);
    arrput(r->given, ((Used){ .decl = d, .name = name, .changes = b.named }));
    return !b.named;
}

/* ── What a name stands for ──────────────────────────────────────────────── */

#define ANY_READING (-2)   /* which one it is a reading of is not told */
#define EACH_TURNS (-3)    /* each turn reads the same there (read_out_of) */

/* `of` is this. Two things with one name are neither. */
static void term_put(Run *r, uint64_t key, Iron_TurnTerm t) {
    if (!key) return;
    const ptrdiff_t at = hmgeti(r->terms, key);
    if (at >= 0) {
        Iron_TurnTerm was = r->terms[at].value;
        /* (the readings that each turn makes, one after the other, have the same names in each) */
        if (was.part == IRON_PART_OUTSIDE && t.part == IRON_PART_OUTSIDE && was.n != t.n) was.n = t.n = ANY_READING, r->terms[at].value.n = ANY_READING;
        if (was.kind == t.kind && was.op == t.op && was.a == t.a && was.b == t.b && was.c == t.c && was.n == t.n && was.decl == t.decl) {
            /* (another clock on another way: which one says more is not told) */
            if (t.part == IRON_PART_ANY && was.path != t.path) r->terms[at].value.path = NULL;
            if (t.part != IRON_PART_OUTSIDE || was.path == t.path || (was.path && t.path && strcmp(was.path, t.path) == 0)) return;
        }
        t = (Iron_TurnTerm){ .kind = IRON_TERM_NONE };
    }
    hmput(r->terms, key, t);
}

static void term_place(Run *r, uint64_t key, Iron_TermKind kind, Iron_TermPart part, const Obj *o, const char *path, const Iron_Type *type) {
    term_put(r, key, (Iron_TurnTerm){ .kind = kind, .part = part, .decl = o->outer, .path = path, .type = type });
}

static uint64_t key_of_number(long long n) { return name_of(4, 1, (uint64_t)n * 2 + 1); }

static uint64_t term_number(Run *r, long long n) {
    const uint64_t key = key_of_number(n);
    term_put(r, key, (Iron_TurnTerm){ .kind = IRON_TERM_CONSTANT, .n = n });
    return key;
}

/* `a op b`, a whole number with a sign, or what a comparison says. */
static void term_sum(Run *r, uint64_t key, int op, uint64_t a, uint64_t b, const Iron_Type *type) {
    const bool asks = op == IRON_TOK_EQUALS || op == IRON_TOK_LESS;
    if (type && a && b && !asks && (type->kind == IRON_TYPE_FLOAT || type->kind == IRON_TYPE_FLOAT32)) {
        term_put(r, key, (Iron_TurnTerm){ .kind = IRON_TERM_SUM, .op = op, .a = a, .b = b, .type = type });
        return;
    }
    if (!asks && op != IRON_TOK_PLUS && op != IRON_TOK_MINUS && op != IRON_TOK_STAR && op != IRON_TOK_SLASH && op != IRON_TOK_PERCENT) return;
    if (!a || !b || (!asks && !iron_turn_fits(type, -1))) return;
    term_put(r, key, (Iron_TurnTerm){ .kind = IRON_TERM_SUM, .op = op, .a = a, .b = b, .type = asks ? NULL : type });
}

static const Iron_Type TEXT_TYPE = { .kind = IRON_TYPE_STRING }, REAL_TYPE = { .kind = IRON_TYPE_FLOAT };

/* What a value that is known is, by its name. */
static void term_known(Run *r, Val v) {
    if (v.kind == V_INT) (void)term_number(r, v.n);
    else if (v.kind == V_BOOL) term_put(r, name_of(5, 1, (uint64_t)v.n + 1), (Iron_TurnTerm){ .kind = IRON_TERM_CONSTANT, .n = v.n });
    else if (v.kind == V_UNKNOWN && v.real) term_put(r, v.key, (Iron_TurnTerm){ .kind = IRON_TERM_CONSTANT, .op = v.rough, .n = iron_turn_number_of(real_of(v)), .type = &REAL_TYPE });
    else if (v.kind == V_UNKNOWN && v.literal && !v.real) term_put(r, v.key, (Iron_TurnTerm){ .kind = IRON_TERM_CONSTANT, .n = (long long)(v.key >> 2), .type = &TEXT_TYPE, .path = ascii_of(r, v) });
}

/* `function` of the library is called with these; `key`: the name of what it gives. */
static void term_call(Run *r, uint64_t key, const char *function, uint64_t a, uint64_t b, uint64_t c, const Iron_Type *type) {
    if (key && a) term_put(r, key, (Iron_TurnTerm){ .kind = IRON_TERM_CALL, .path = function, .a = a, .b = b, .c = c, .type = type });
}

static uint64_t key_of_place(const char *path) {
    const uint64_t key = hash_str(0x70617468, path);
    return key ? key : 1;
}
static uint64_t key_of_length(const char *path) { return name_of(10, hash_str(11, path) | 1, 1); }

/* What a scalar at a place is. */
static void term_scalar(Run *r, uint64_t key, const Obj *o, const char *path, const Iron_Type *type) {
    const Iron_Type *t = bare(type);
    const Iron_TermKind kind = t->kind == IRON_TYPE_BOOL ? IRON_TERM_FLAG : t->kind == IRON_TYPE_STRING ? IRON_TERM_WORD : iron_type_is_float(t) ? IRON_TERM_REAL : iron_turn_fits(t, -1) ? IRON_TERM_NUMBER : IRON_TERM_NONE;
    if (kind == IRON_TERM_NONE) return;
    term_place(r, key, kind, IRON_PART_VALUE, o, path, t);
    if (type->kind == IRON_TYPE_NULLABLE) term_place(r, name_of(3, key, 1), IRON_TERM_FLAG, IRON_PART_THERE, o, path, NULL);
}

static bool constant(const Iron_Node *e, long long *n, int depth);
static bool is_table(const Iron_Type *t);
static bool is_global(const Iron_Node *d);

/* What `val most = n * 2` is calculated from: numbers, parameters, lengths of
 * these and other such `val`s, which are all the same whenever they are asked
 * for. (A divisor is written there, and is not 0.) `names`: put them into
 * Run.terms, and give the name of the whole; else 1 is given. 0: it is
 * calculated in another way. */
static uint64_t calculated_from(Run *r, const Iron_Node *e, bool names, int depth) {
    long long n;
    if (!e || depth > 8) return 0;
    if (constant(e, &n, 0)) return names ? term_number(r, n) : 1;
    if (e->kind == IRON_NODE_IDENT || e->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = e->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)e : NULL;
        if (mc && (!mc->method || strcmp(mc->method, "len") != 0 || mc->arg_count || !mc->object)) return 0;
        const Iron_Node *of = mc ? mc->object : e;
        while (of->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)of)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) of = ((const Iron_UnaryExpr *)of)->operand;
        const Iron_Symbol *sym = of->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)of)->resolved_sym : NULL;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        const Iron_Type *t = type_of(of);
        const bool param = d && d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var;
        const Iron_ValDecl *val = d && d->kind == IRON_NODE_VAL_DECL && !is_global(d) && ((const Iron_ValDecl *)d)->binding_count == 0 ? (const Iron_ValDecl *)d : NULL;
        if (!sym || !sym->name || !t || (!param && !val)) return 0;
        if (mc ? !param || !((t->kind == IRON_TYPE_ARRAY && t->array.size < 0) || is_table(t)) : !iron_turn_fits(t, -1)) return 0;
        const uint64_t is = param ? 1 : calculated_from(r, val->init, names, depth + 1);
        if (!is || !names) return is;
        const Obj o = { .outer = d };
        const char *path = joined(r, "outer ", sym->name);
        const uint64_t key = mc ? key_of_length(path) : key_of_place(path);
        if (!param) term_put(r, key, (Iron_TurnTerm){ .kind = IRON_TERM_SUM, .op = IRON_TOK_PLUS, .a = is, .b = term_number(r, 0), .type = t, .decl = d });
        else term_place(r, key, mc ? IRON_TERM_LENGTH : IRON_TERM_NUMBER, mc ? IRON_PART_LENGTH : IRON_PART_VALUE, &o, path, mc ? NULL : t);
        return key;
    }
    const Iron_BinaryExpr *b = e->kind == IRON_NODE_BINARY ? (const Iron_BinaryExpr *)e : NULL;
    if (!b || !iron_turn_fits(type_of(e), -1)) return 0;
    const int op = (int)b->op;
    if (op != IRON_TOK_PLUS && op != IRON_TOK_MINUS && op != IRON_TOK_STAR && op != IRON_TOK_SLASH && op != IRON_TOK_PERCENT) return 0;
    if ((op == IRON_TOK_SLASH || op == IRON_TOK_PERCENT) && (!constant(b->right, &n, 0) || n == 0)) return 0;
    const uint64_t left = calculated_from(r, b->left, names, depth + 1), right = left ? calculated_from(r, b->right, names, depth + 1) : 0;
    if (!left || !right || !names) return left && right;
    const uint64_t key = name_of(100 + (uint64_t)op, left, right);
    term_sum(r, key, op, left, right, type_of(e));
    return key;
}

/* The number that a name from outside the loop has: the one it was calculated
 * from, or one of its own. */
static void term_outer(Run *r, uint64_t key, const Obj *o, const char *path, const Iron_Type *type) {
    const Iron_ValDecl *v = o->outer && o->outer->kind == IRON_NODE_VAL_DECL && strncmp(path, "outer ", 6) == 0 && strcmp(path + 6, o->global_name) == 0 ? (const Iron_ValDecl *)o->outer : NULL;
    const uint64_t is = v && v->binding_count == 0 && iron_turn_fits(type, -1) ? calculated_from(r, v->init, true, 0) : 0;
    if (is) term_put(r, key, (Iron_TurnTerm){ .kind = IRON_TERM_SUM, .op = IRON_TOK_PLUS, .a = is, .b = term_number(r, 0), .type = type, .decl = o->outer });
    else term_scalar(r, key, o, path, type);
}

/* `v` was read out of the object: note when any number may be there. */
static Val any_number(Run *r, int obj, Val v) {
    if (r->deep && !is_open_number(r, v.key) && is_given(r, obj)) arrput(r->open, v.key);
    return v;
}

static Val shared_at(Run *r, int obj, const char *name, const Iron_Type *type) {
    const Obj of = r->objs[obj];
    const char *path = path_of(r, &of, name);
    const Iron_Type *t = bare(type);
    if (!t) return unknown(0);
    /* The name of the place is that of the object that was declared there,
     * which others may still have. This one came later. (`shown` leaves out
     * the mark.) */
    if (!is_scalar(t) && declared_there(r, obj, name)) path = joined(r, path, "#");
    uint64_t key = hash_str(0x70617468, path);
    if (is_scalar(t)) {
        term_outer(r, key ? key : 1, &of, path, type);
        return any_number(r, obj, datum(key ? key : 1));
    }
    if (type->kind == IRON_TYPE_NULLABLE && t->kind != IRON_TYPE_WEAK_RC) term_place(r, name_of(2, key ? key : 1, 1), IRON_TERM_FLAG, IRON_PART_THERE, &of, path, NULL);
    bool handle = t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC;
    const Iron_Type *in = behind(t);
    Reach reach = *name == '[' && name[1] == '#' ? REACH_UNKNOWN : !handle || of.reach == REACH_UNKNOWN ? of.reach
                : of.root && of.root->kind == IRON_NODE_VAL_DECL && made_there(of.root) ? REACH_OWN : REACH_HANDLE;
    if (is_lock(in) || (r->joint && orders(in) && !is_guard(in))) {
        int at = new_obj(r, false);
        r->objs[at].shared = true;
        r->objs[at].path = path;
        r->objs[at].root = *name ? NULL : of.root;
        r->objs[at].global_name = of.global_name;
        r->objs[at].reach = is_lock(in) ? reach : REACH_UNKNOWN;   /* a copy of an atomic is the same one */
        r->objs[at].by_hand = !is_lock(in);
        written_before(r, at);
        return (Val){ .kind = is_lock(in) ? V_LOCK : V_SYNC, .obj = at, .key = name_of(2, key ? key : 1, 1), .may_be_null = type->kind == IRON_TYPE_NULLABLE };
    }
    if (!in || orders(in)) return unknown(0);
    if (in->kind != IRON_TYPE_OBJECT && in->kind != IRON_TYPE_INTERFACE && in->kind != IRON_TYPE_ARRAY && in->kind != IRON_TYPE_TUPLE && in->kind != IRON_TYPE_ENUM)
        return unknown(0);
    int at = new_obj(r, in->kind == IRON_TYPE_ARRAY);
    Obj *o = &r->objs[at];
    o->shared = true;
    o->path = path;
    o->global = of.global;
    o->outer = of.outer;
    o->global_name = of.global_name;
    o->part = of.part && !handle;
    o->reach = reach;
    /* Come to while a lock is held: what others may change under it is not known. */
    o->lost = !r->joint && arrlen(r->held) > 0 && !stays(r, at);
    o = &r->objs[at];
    if (in->kind == IRON_TYPE_OBJECT && in->object.decl && in->object.decl->generic_param_count == 0) o->type = in->object.decl;
    o->renews = r->blocks && (in->kind == IRON_TYPE_OBJECT || in->kind == IRON_TYPE_TUPLE || in->kind == IRON_TYPE_ENUM ||
                              (in->kind == IRON_TYPE_ARRAY && in->array.size >= 0)) && iron_borrow_copy_block_in(in);
    o->lent = in->kind == IRON_TYPE_INTERFACE || iron_type_nocopy_part(in) != NULL;
    o->built = iron_type_reaches_builder(in);
    o->fixed = in->kind == IRON_TYPE_ARRAY && in->array.size >= 0;
    o->elem = o->fixed ? in->array.elem : NULL;
    o->len = o->fixed && !in->array.is_bounded ? in->array.size : -1;
    written_before(r, at);
    return (Val){ .kind = handle ? V_REF : V_OBJ, .obj = at, .key = name_of(2, key ? key : 1, 1),
                  .may_be_null = type->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_WEAK_RC };
}

static Val copied(Run *r, Val v, bool deep);
static Val part_copied(Run *r, int obj, Val v);
static int renewed_of(Run *r, const Iron_ObjectDecl *od);

static const char *element_name(Run *r, long long k);

/* An element whose index or key is not known: it may be any of them. */
static bool is_vague(const char *name) {
    size_t n = strlen(name);
    return n > 2 && *name == '[' && name[n - 2] == '?';
}

/* A slot of `obj` that was not known until now; what is a copy of the object
 * has its own from here on. */
static void slot_add(Run *r, int obj, const char *name, Val v) {
    arrput(r->objs[obj].slots, ((Slot){ name, v }));
    for (ptrdiff_t i = 0; r->objs[obj].copies && i < arrlen(r->objs); i++)
        if (r->objs[i].base == obj && !r->objs[i].lost && !slot_in(r, (int)i, name))
            slot_add(r, (int)i, name, part_copied(r, (int)i, v));
}

/* An initializer is run when what it gave is asked for, and not in its turn.
 * So what other declarations made must be the same at any time: is it? */
static bool same_at_any_time(Run *r, int obj, const char *name, const Iron_Type *type);

/* Has the turn used nothing until here that may order it against others? */
static bool in_no_order(const Run *r) { return arrlen(r->taken) == 0 && r->events == r->events_before; }

static Val slot_get(Run *r, int obj, const char *name, const Iron_Type *type) {
    read_there(r, obj, name);
    if (!same_at_any_time(r, obj, name, type) || r->objs[obj].ended) return stop(r);
    Slot *s = slot_in(r, obj, name);
    const Obj o = r->objs[obj];
    if (o.shared && (r->worlds || r->joint) && stale(r, obj, name)) return unknown(0);
    if (o.jumbled && *name == '[') return unknown(0);
    if (r->apart.on && is_scalar(bare(type)) && up_to_order(r, obj, name, type)) return unknown(0);
    if (s) return s->v;
    if (o.shared && is_vague(name))   /* (or what was there is no more) */
        for (ptrdiff_t i = 0; i < arrlen(r->stores); i++)
            if (r->stores[i].obj == obj && *r->stores[i].name == '[') return unknown(0);
    Val was;
    if (!o.lost && among_many(&o, name, type, &was)) return was;
    /* (What is lost under a lock may still be what nothing changes. Where the
     * changes are seen, it is lost to one of them.) */
    if (o.shared && !r->declaring && !(r->joint && o.lost) && from_declared(r, obj, name, type, &was)) {
        slot_add(r, obj, name, was);
        return was;
    }
    /* (a lock stays the one it is, but whether there is one may change, and
     * which one a handle leads to) */
    if (o.lost && !((o.shared || o.base >= 0) && is_lock(type) && type->kind != IRON_TYPE_NULLABLE &&
                    (type->kind != IRON_TYPE_RC || !slot_changes(r, obj, name, type)))) {
        if (!o.shared || !o.again || !in_no_order(r) || !o.path || !is_scalar(bare(type)) || is_vague(name)) return unknown(0);
        const Val v = datum(name_of(60, hash_str((uint64_t)o.again, path_of(r, &o, name)) | 1, 1));
        slot_add(r, obj, name, v);
        return v;
    }
    if (o.base >= 0) {
        Val v = slot_get(r, o.base, name, type);
        s = slot_in(r, obj, name);
        if (s) return s->v;
        v = part_copied(r, obj, v);
        slot_add(r, obj, name, v);
        return v;
    }
    /* Two places may have one object by then. */
    if (o.shared && !r->joint && !r->declaring && !r->vague && type && bare(type)->kind == IRON_TYPE_RC) r->vague = changed_before(r, obj, name, type);
    Val v = o.shared ? shared_at(r, obj, name, type) : unknown(0);
    slot_add(r, obj, name, v);
    return v;
}

/* Does it lie in a lock, or in an object that others have a handle to? A task that
 * captured these has no copy of it (#4223). */
static bool lies_in_common(const Run *r, int obj, int depth) {
    for (ptrdiff_t i = 0; depth < 6 && i < arrlen(r->objs); i++)
        for (ptrdiff_t k = 0; k < arrlen(r->objs[i].slots); k++)
            if (r->objs[i].slots[k].v.kind == V_OBJ && r->objs[i].slots[k].v.obj == obj) return r->objs[i].heap || r->objs[i].shared || lies_in_common(r, (int)i, depth + 1);
    return false;
}

/* The object is changed. What a task or a loop without an order may not
 * change ends what is followed of the turn. */
static void aged(Run *r, int obj) {
    const Obj *o = &r->objs[obj];
    int age = o->shared ? CHANGED : obj;
    r->own_changed |= r->own_from && age >= r->own_from;
    if (age < r->oldest) r->oldest = age;
    if (!o->shared && !o->heap && obj < r->task_objs && !lies_in_common(r, obj, 0)) (void)stop(r);   /* it may have a copy */
}

/* `plain`: a number is written where one was. (An entry of a map is not: it
 * changes what the map has, which is asked in other ways than by up_to_order.) */
/* What others find under a lock, or in an atomic, is not what it was. */
static void stirred(Run *r, int obj, const char *name, Val v) {
    const Obj *o = &r->objs[obj];
    if (r->watched == 0 || (obj >= r->watched && !o->shared)) return;
    r->stirs = true;
    r->stirred = hash_str(hash_u64(r->stirred, o->shared && o->path ? hash_str(1, o->path) : (uint64_t)obj), name);
    r->stirred = hash_u64(hash_u64(hash_u64(r->stirred, v.kind), (uint64_t)v.n), v.kind == V_UNKNOWN ? v.key : 0);
}

static void changed(Run *r, int obj, bool plain) {
    const Obj *o = &r->objs[obj];
    aged(r, obj);
    if (arrlen(r->held)) stirred(r, obj, "", unknown(0));
    if (!r->apart.on) return;
    bool clash = !o->shared && obj < r->apart.objs;
    if (o->shared && r->joint) clash = !plain;   /* (no round is told a number that may change: up_to_order) */
    else for (int i = 0; o->shared && !clash && i < r->apart.stores; i++) clash = r->stores[i].obj == obj;
    if (!clash) return;
    r->apart.clash = true;
    (void)stop(r);
}

static void touched(Run *r, int obj) {
    r->objs[obj].many = NULL;
    r->objs[obj].entries = NULL;
    changed(r, obj, false);
}

/* An element of a long list of numbers (put_numbers). */
static bool among_many(const Obj *o, const char *name, const Iron_Type *type, Val *v) {
    if (!o->many || !type || *name != '[' || name[1] < '0' || name[1] > '9') return false;
    long long k = strtoll(name + 1, NULL, 10);
    if (k >= o->many_count) return false;
    *v = !o->many[k].known ? unknown(0) : type->kind == IRON_TYPE_BOOL ? truth_of(o->many[k].n != 0) : number(o->many[k].n);
    return true;
}

/* Where the turns run in one state, a global has the value that was written
 * last. In a loop without an order that is one which only the first round
 * would find there, so none is told what a round may change. */
static bool up_to_order(Run *r, int obj, const char *name, const Iron_Type *type) {
    if (!r->apart.on || !r->joint || !r->objs[obj].shared) return false;
    const Obj *o = &r->objs[obj];
    Iron_PlaceKind kind = *name == '\0' ? IRON_PLACE_BINDING : *name == '#' ? IRON_PLACE_SYNC : *name == '[' ? IRON_PLACE_ELEMENT : IRON_PLACE_FIELD;
    return iron_turn_facts_changes(facts_of(r), !r->in_main, kind, kind == IRON_PLACE_BINDING ? o->root : NULL,
                                   kind == IRON_PLACE_BINDING ? o->global_name : name, type);
}

static bool same_value(Val a, Val b) {
    if (a.kind != b.kind || a.may_be_null || b.may_be_null) return false;
    switch ((int)a.kind) {
        case V_INT: case V_BOOL: return a.n == b.n;
        case V_NULL: return true;
        case V_REF: return a.obj == b.obj;
        case V_UNKNOWN: return a.key && a.key == b.key && a.negated == b.negated && a.literal == b.literal;
        default: return false;
    }
}

/* The value is put where other turns may find it, with what it leads to:
 * they may change that from now on, under a lock. */
static void give(Run *r, Val v) {
    if (v.kind == V_POINTER) (void)stop(r);   /* (what it leads to is found by others then) */
    if (v.kind == V_FUNC && v.func && v.func->kind == IRON_NODE_LAMBDA) (void)stop(r);   /* with what it captured */
    if (v.kind != V_REF && v.kind != V_OBJ && v.kind != V_LOCK) return;
    if (r->objs[v.obj].shared || r->objs[v.obj].given) return;
    r->objs[v.obj].given = r->gave = true;
    for (ptrdiff_t i = 0; i < arrlen(r->objs[v.obj].slots); i++) give(r, r->objs[v.obj].slots[i].v);
}

/* A call that was given the object itself sees that it changes, and one that
 * was given a copy does not. `name`: one slot of it, else all. */
static void seen_by_calls(Run *r, int obj, const char *name) {
    for (ptrdiff_t i = 0; r->objs[obj].copies && i < arrlen(r->objs); i++) {
        if (r->objs[i].base != obj || !r->objs[i].either) continue;
        if (!name) {
            arrsetlen(r->objs[i].slots, 0);
            r->objs[i].lost = true;
            r->objs[i].whole = false;
            r->objs[i].entries = NULL;
        } else {
            Slot *s = slot_in(r, (int)i, name);
            r->objs[i].whole = false;
            r->objs[i].entries = NULL;
            if (s) s->v = unknown(0);
            else arrput(r->objs[i].slots, ((Slot){ name, unknown(0) }));
        }
        seen_by_calls(r, (int)i, name);
    }
}

/* In Run.stores: all that a list holds was changed (put_numbers). */
#define ANY_ELEMENT "[*]"

/* May the two be one place, for an index in the way to one of them that is not
 * known? `rows[#..?].at` and `rows[3].at`. */
static bool may_be_one(const char *a, const char *b) {
    bool vague = false;
    for (;;) {
        a += strspn(a, "#");   /* (the mark of shared_at) */
        b += strspn(b, "#");
        if (!*a || !*b) return vague && !*a && !*b;
        if (*a == '[' && *b == '[') {
            const char *x = strchr(a, ']'), *y = strchr(b, ']');
            if (!x || !y) return false;
            const bool any = x[-1] == '?' || y[-1] == '?';
            if (!any && (x - a != y - b || memcmp(a, b, (size_t)(x - a)) != 0)) return false;
            vague |= any;
            a = x + 1;
            b = y + 1;
        } else if (*a++ != *b++) {
            return false;
        }
    }
}

/* The slot may have been written by another name. */
static void blur(Run *r, int obj, const char *name) {
    Obj *o = &r->objs[obj];
    if (o->looped > 0) (void)stop(r);
    o->whole = false;
    if (*name == '[') {
        for (ptrdiff_t i = 0; i < arrlen(o->slots); i++)
            if (*o->slots[i].name == '[') o->slots[i].v = unknown(0);
        o->many = NULL;
        o->entries = NULL;
        o->lost = true;
        if (!o->fixed) o->len = -1;
    } else {
        Slot *s = slot_in(r, obj, name);
        if (s) s->v = unknown(0);
        else arrput(o->slots, ((Slot){ name, unknown(0) }));
    }
    seen_by_calls(r, obj, *name == '[' ? NULL : name);
}

/* The slot of something shared is written, here or where it may be too. */
static void stored(Run *r, int obj, const char *name) {
    arrput(r->stores, ((SlotName){ obj, name }));
    const char *path = r->objs[obj].path;
    for (int i = 0; r->vague_paths && path && i < (int)arrlen(r->objs); i++)
        if (i != obj && r->objs[i].shared && r->objs[i].path && may_be_one(path, r->objs[i].path)) blur(r, i, name);
}

/* The element is written. When it is not known which one that is, it may be
 * any of those that were known, and one that is may be any that was not. */
static void others_unknown(Run *r, int obj, const char *name) {
    Obj *o = &r->objs[obj];
    const bool vague = is_vague(name);
    for (ptrdiff_t i = 0; i < arrlen(o->slots); i++)
        if (*o->slots[i].name == '[' && strcmp(o->slots[i].name, name) != 0 && (vague || is_vague(o->slots[i].name))) o->slots[i].v = unknown(0);
    if (!vague) return;
    const int len = o->list && !o->lost && !o->jumbled && o->len <= LIST_MAX ? o->len : -1;
    o->many = NULL;
    o->entries = NULL;
    o->whole = false;
    o->lost |= len < 0;
    for (int k = 0; k < len; k++)
        if (!slot_in(r, obj, element_name(r, k))) slot_add(r, obj, element_name(r, k), unknown(0));
}

/* Is there a copy of the object that has nothing for the slot? */
static bool lacks(Run *r, int obj, const char *name) {
    for (ptrdiff_t i = 0; r->objs[obj].copies && i < arrlen(r->objs); i++)
        if (r->objs[i].base == obj && !r->objs[i].whole && !slot_in(r, (int)i, name)) return true;
    return false;
}

/* The type of the field that has the slot; NULL. */
static const Iron_Type *field_type(const Iron_ObjectDecl *od, const char *name) {
    for (int i = 0; od && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->name && strcmp(f->name, name) == 0) return f->resolved_type ? f->resolved_type : f->field_type_cached;
    }
    return NULL;
}

static void slot_put(Run *r, int obj, const char *name, Val v) {
    if (r->declaring && r->objs[obj].maker != r->maker) (void)stop(r);
    if (r->in_main && !r->ahead && (arrlen(r->objs) > START_MAX || arrlen(r->objs[obj].slots) > START_MAX)) (void)stop(r);   /* (keep_start) */
    if (r->left) return;
    r->objs[obj].entries = NULL;
    const Slot *was = slot_in(r, obj, name);
    if ((!was || !same_value(was->v, v)) && (arrlen(r->held) || strcmp(name, "#in") == 0)) stirred(r, obj, name, v);   /* (an atomic) */
    if (!was || !same_value(was->v, v)) changed(r, obj, v.kind <= V_BOOL && (!was || was->v.kind <= V_BOOL) && (*name != '[' || r->objs[obj].list));
    seen_by_calls(r, obj, is_vague(name) ? NULL : name);
    if (*name == '[') others_unknown(r, obj, name);
    if (r->objs[obj].shared) stored(r, obj, name);
    if (r->objs[obj].shared || r->objs[obj].given) give(r, v);
    if (r->objs[obj].jumbled) {   /* which one is lost is not known */
        arrsetlen(r->objs[obj].slots, 0);
        r->objs[obj].jumbled = false;
        r->objs[obj].lost = true;
    }
    Slot *s = slot_in(r, obj, name);
    if (r->objs[obj].looped > 0) {
        /* A round reads the element that a list has then (manual 6.9). One of a
         * fixed length is gone over as it was: where that is no copy, the loop
         * does not know the element any more. */
        const Iron_Type any = { .kind = IRON_TYPE_INT };
        Val old;
        bool plain = v.kind <= V_BOOL && (s ? s->v.kind <= V_BOOL : among_many(&r->objs[obj], name, &any, &old));
        if (!r->objs[obj].list || !plain) (void)stop(r);
        else if (r->objs[obj].fixed) arrput(r->redone, ((SlotName){ obj, name }));
    }
    if (s) {
        /* One of another type lies elsewhere, and leaves a hole. */
        if (r->objs[obj].list && (s->v.kind != V_OBJ || v.kind != V_OBJ || r->objs[s->v.obj].type != r->objs[v.obj].type)) r->objs[obj].stirred = true;
        s->v = v;
        return;
    }
    /* A copy has what was there. When nothing read that until now, it is read
     * here; what is not told by that is not followed. */
    if (lacks(r, obj, name)) {
        const Iron_Type *type = *name == '[' ? (is_vague(name) ? NULL : r->objs[obj].elem) : field_type(r->objs[obj].type, name);
        if (type) (void)slot_get(r, obj, name, type);
        if (r->left) return;
        for (ptrdiff_t i = 0; i < arrlen(r->objs); i++)
            if (r->objs[i].base == obj && !r->objs[i].whole && !slot_in(r, (int)i, name)) r->objs[i].lost = true;
        if ((s = slot_in(r, obj, name)) != NULL) {
            s->v = v;
            return;
        }
    }
    r->crowded += arrlen(r->objs[obj].slots) >= START_MAX / 2;
    r->full += arrlen(r->objs[obj].slots) >= START_MAX - 64;
    arrput(r->objs[obj].slots, ((Slot){ name, v }));
}

typedef struct { Renewed *to; } RenewScan;

static bool is_self(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && sym->name && strcmp(sym->name, "self") == 0;
}

/* `self.a.b = v`: the field `a`. Anything else but a calculation may change
 * all of it. */
static bool renew_visit(Iron_Visitor *v, Iron_Node *n) {
    Renewed *to = ((RenewScan *)v->ctx)->to;
    switch ((int)n->kind) {
        case IRON_NODE_ASSIGN: {
            const Iron_Node *e = ((const Iron_AssignStmt *)n)->target;
            while (e && e->kind == IRON_NODE_FIELD_ACCESS && !is_self(((const Iron_FieldAccess *)e)->object)) {
                e = ((const Iron_FieldAccess *)e)->object;
                const Iron_Type *t = bare(type_of(e));
                if (!t || t->kind != IRON_TYPE_OBJECT) to->all = true;
            }
            if (e && e->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)e)->field) arrput(to->fields, ((const Iron_FieldAccess *)e)->field);
            else to->all = true;
            return true;
        }
        case IRON_NODE_BLOCK: case IRON_NODE_IF: case IRON_NODE_IDENT: case IRON_NODE_FIELD_ACCESS: case IRON_NODE_BINARY:
        case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_BOOL_LIT: case IRON_NODE_STRING_LIT: case IRON_NODE_INTERP_STRING:
        case IRON_NODE_NULL_LIT:
            return true;
        case IRON_NODE_UNARY:
            to->all |= ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS;
            return true;
        default:
            to->all = true;
            return false;
    }
}

/* What the `copy` block of the object changes: an index of Run.renewed; -1
 * when that is not told. (An object in it has a block of its own.) */
static int renewed_of(Run *r, const Iron_ObjectDecl *od) {
    if (!od || !od->name || od->extends_name || !r->program) return -1;
    for (ptrdiff_t i = 0; i < arrlen(r->renewed); i++)
        if (r->renewed[i].decl == od) return r->renewed[i].all ? -1 : (int)i;
    Renewed to = { .decl = od, .all = !iron_borrow_whole_program(r->program) };
    RenewScan scan = { .to = &to };
    Iron_Visitor v = { &scan, renew_visit, NULL };
    for (int i = 0; i < r->program->decl_count; i++) {
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)r->program->decls[i];
        if (!m || m->kind != IRON_NODE_METHOD_DECL || !m->is_copy || !m->type_name || strcmp(m->type_name, od->name) != 0) continue;
        if (m->body) iron_ast_walk(m->body, &v);
        else to.all = true;
        to.outside |= reaches_out(r, (const Iron_Node *)m);
        to.all |= to.outside;
    }
    /* The objects in it are copied with it. */
    for (int i = 0; i < od->field_count && !to.outside; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *t = f && f->resolved_type ? f->resolved_type : f ? f->field_type_cached : NULL;
        const Iron_Node **run = t ? iron_borrow_copy_blocks_of(t) : NULL;
        for (ptrdiff_t k = 0; k < arrlen(run); k++)
            to.outside |= run[k]->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)run[k])->is_copy && reaches_out(r, run[k]);
    }
    to.all |= to.outside;
    arrput(r->renewed, to);
    return to.all ? -1 : (int)arrlen(r->renewed) - 1;
}

/* Does its `copy` block change what others hold? */
static bool copies_reach_out(const Run *r, const Iron_ObjectDecl *od) {
    for (ptrdiff_t i = 0; od && i < arrlen(r->renewed); i++)
        if (r->renewed[i].decl == od) return r->renewed[i].outside;
    return true;
}

/* Is there a list, a map or a set in the object, which only `copy()` copies? */
static bool has_list(const Run *r, int obj, int depth) {
    const Obj *o = &r->objs[obj];
    if ((o->list && !o->fixed) || o->whole || o->entries || depth > 16) return true;
    for (ptrdiff_t i = 0; i < arrlen(o->slots); i++)
        if (o->slots[i].v.kind == V_OBJ && has_list(r, o->slots[i].v.obj, depth + 1)) return true;
    return false;
}

/* A value that is copied where it is kept: an object is, with the objects in
 * it, but for what its handles share. A list never is, unless the program
 * says so (`deep`). */
static void copied_whole(Run *r, int obj);
static void value_read(Run *r, int obj);

/* The copy of a list has only the first `count` elements. */
static void cut_to(Run *r, int obj, int count) {
    Obj *o = &r->objs[obj];
    for (ptrdiff_t i = arrlen(o->slots) - 1; i >= 0; i--) {
        const char *name = o->slots[i].name;
        if (*name == '[' && name[1] >= '0' && name[1] <= '9' && strtoll(name + 1, NULL, 10) >= count) arrdel(o->slots, i);
    }
    o->len = count;
    if (o->many_count > count) o->many_count = count;
}

static Val copied(Run *r, Val v, bool deep) {
    if (deep && v.kind == V_VIEW && v.as_given) {   /* (what is there now, without what it grew by) */
        const int count = v.count;
        v = copied(r, (Val){ .kind = V_OBJ, .obj = v.obj }, true);
        if (v.kind == V_OBJ) cut_to(r, v.obj, count);
        return v;
    }
    if (v.kind != V_OBJ || (r->objs[v.obj].list && !r->objs[v.obj].fixed && !deep)) {
        if (v.kind == V_OBJ && r->handing) r->objs[v.obj].with_call = true;
        return v;
    }
    if (r->objs[v.obj].ended) return stop(r);
    if (!r->lending && r->made_of == v.obj && (deep || !has_list(r, r->made_by, 0))) {
        v.obj = r->made_by;
        r->made_of = -1;
        return v;
    }
    if (!r->lending) value_read(r, v.obj);
    int of = v.obj, at = new_obj(r, r->objs[of].list);
    const Obj from = r->objs[of];
    copied_whole(r, of);
    Obj *o = &r->objs[at];
    o->base = of;
    o->deep = deep;
    o->either = r->either;
    o->read = r->lending;
    o->handed = r->handing;
    if (r->lending && !r->either && !r->exact) o->lent_of = from.lent_of ? from.lent_of : from.shared ? of + 1 : 0;
    o->maker = from.maker;
    o->fixed = from.fixed;
    o->renews = from.renews;
    o->lent = from.lent;
    o->built = from.built;
    o->len = from.len;
    o->many = from.many;
    o->many_count = from.many_count;
    o->entries = from.entries;
    o->entry_count = from.entry_count;
    o->variant = from.variant;
    o->type = from.type;
    o->elem = from.elem;
    o->jumbled = from.jumbled;
    o->stirred = from.stirred;
    o->order = from.order;
    if (from.keys) {
        const Val keys = copied(r, (Val){ .kind = V_OBJ, .obj = from.keys - 1 }, true);
        r->objs[at].keys = keys.kind == V_OBJ ? keys.obj + 1 : 0;
    }
    const bool renews = from.renews && !r->exact && !r->lending;   /* (what is lent runs no block) */
    int renewed = renews ? renewed_of(r, from.type) : -1;
    o = &r->objs[at];
    o->exact = r->exact;
    o->lost = from.lost || (renews && renewed < 0);
    o->whole = !o->lost && is_whole(r, of);
    bool lost = renews && renewed < 0;
    if (lost && copies_reach_out(r, from.type)) {
        /* What that does is said where the copy is made, and so is what is
         * there now (copy_made). */
        if (!r->lending) (void)stop(r);
        lost = false;
        r->objs[at].lost = from.lost;
        r->objs[at].whole = is_whole(r, of);
    }
    r->objs[of].copies = true;
    if (r->apart.on && r->joint && from.shared) {
        /* What a round may change is not told (up_to_order), so each part is
         * read where it is, when it is asked for. */
        r->objs[at].lost |= from.whole;
        r->objs[at].whole = false;
        r->objs[at].many = NULL;
        r->objs[at].entries = NULL;
        lost = true;
    }
    r->steps += (int)arrlen(from.slots);
    /* How often it was copied is not told, so what the block changes is not
     * known. The rest is as it was. */
    for (ptrdiff_t i = 0; renewed >= 0 && i < arrlen(r->renewed[renewed].fields); i++)
        arrput(r->objs[at].slots, ((Slot){ r->renewed[renewed].fields[i], unknown(0) }));
    for (ptrdiff_t i = 0; !lost && i < arrlen(r->objs[of].slots); i++) {
        const Slot was = r->objs[of].slots[i];
        if (renewed >= 0 && slot_in(r, at, was.name)) continue;
        Val in = copied(r, was.v, deep);
        arrput(r->objs[at].slots, ((Slot){ was.name, in }));
    }
    v.obj = at;
    return v;
}

/* What a call or a loop is lent, or what is moved: no `copy` block runs for
 * it, so it has what `v` has. */
static Val lent_copy(Run *r, Val v, bool deep) {
    bool lending = r->lending;
    r->lending = true;
    v = copied(r, v, deep);
    r->lending = lending;
    return v;
}

/* `v` is read out of what `obj` is a copy of, and a part of the copy. */
static Val part_copied(Run *r, int obj, Val v) {
    const bool exact = r->exact, handing = r->handing;
    r->exact = r->objs[obj].exact;
    r->handing = r->objs[obj].handed;
    v = r->objs[obj].read ? lent_copy(r, v, r->objs[obj].deep) : copied(r, v, r->objs[obj].deep);
    r->exact = exact;
    r->handing = handing;
    return v;
}

static const char *element_name(Run *r, long long k) {
    static const char *const names[] = { "[0]", "[1]", "[2]", "[3]", "[4]", "[5]", "[6]", "[7]" };
    if (k >= 0 && k < 8) return names[k];
    char s[32];
    snprintf(s, sizeof(s), "[%lld]", k);
    return iron_arena_strdup(r->arena, s, strlen(s));
}

/* The element an index or a key says; NULL when nothing does. */
static const char *element_of(Run *r, Val at) {
    if (at.kind == V_INT) return element_name(r, at.n);
    if (at.kind == V_BOOL) return at.n ? "[true]" : "[false]";
    if (at.kind != V_UNKNOWN || !at.key || at.negated || at.drawn) return NULL;
    r->vague |= !at.literal;
    char s[32];
    snprintf(s, sizeof(s), at.literal ? "[#%llx]" : "[#%llx?]", (unsigned long long)at.key);   /* (is_vague) */
    return iron_arena_strdup(r->arena, s, strlen(s));
}

/* Is it one key, whatever else is one? */
static bool is_exact(Val at) { return at.kind == V_INT || at.kind == V_BOOL || at.literal; }

static bool named_type(const Iron_Node *e) {
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_TYPE;
}

/* Does `e` make its value, which is then kept as it is and not copied? */
static bool is_new(const Iron_Node *e) {
    return e && (e->kind == IRON_NODE_CONSTRUCT ||
                 (e->kind == IRON_NODE_CALL && named_type(((const Iron_CallExpr *)e)->callee)));
}

/* Does the declaration make its value? (`val b = a` of two global locks is
 * one lock with two names.) */
static bool made_there(const Iron_Node *d) {
    const Iron_Node *made = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init
                          : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
    return is_new(made) || (made && (made->kind == IRON_NODE_ARRAY_LIT || made->kind == IRON_NODE_RC));
}

static const Iron_Node *without_address(const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_UNARY && ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        e = ((const Iron_UnaryExpr *)e)->operand;
    return e;
}

static Val eval(Run *r, const Iron_Node *e);

/* What a task returned lies in a slot of its handle. */
#define TASK_RESULT "#task"

static Val kept(Run *r, const Iron_Node *e);
static void end_value(Run *r, const End *e);
static void ends_now(Run *r, const Iron_Node *call, Val v, const Iron_Type *t);
static void consumed(Run *r, const Iron_Node *e, ptrdiff_t from, ptrdiff_t to);

/* How the value of an expression is used, which says where the value ends
 * that it is a part of (part_of_temporary). */
typedef enum {
    USE_VALUE,
    USE_LENT,      /* an argument, or what a method is called on */
    USE_PART,      /* a part of it is read */
    USE_PLACE,     /* a call is lent a part of it, which stays where it is */
    USE_UNSURE
} Use;

static Val eval_as(Run *r, const Iron_Node *e, Use use) {
    r->how = use;
    return eval(r, e);
}
static Val given(Run *r, const Iron_Node *e);
static void copy_made(Run *r, const Iron_Node *call, Val v, const Iron_Type *t);
static void copy_kept(Run *r, const Iron_Node *e, Val v);
static bool lent_in_list(const Iron_Node *e);
static bool by_number(const Iron_Node *e);
static void way_to(const Iron_Node *e, bool *handle, bool *element, int *deep);

/* ── Locks ───────────────────────────────────────────────────────────────── */

/* A turn holds a lock from where it takes a guard to the end of the guard,
 * and two turns race on a place when they can both be at their writes of it
 * at once. What the turns do is not up to the order they run in: a value
 * that another turn may change under a lock is not known (stays), and a turn
 * is left where it asks one. So the locks alone say whether two turns can
 * get there together (can_meet).
 *
 * What a lock holds is one value for all turns when none of them does more
 * than read it: `M.lock().get()`, or `val g = M.lock()` and `g.get()`. */

static bool same_name(const Lock *a, const Lock *b) {
    return a->path && b->path ? strcmp(a->path, b->path) == 0 : a->obj == b->obj;
}

/* Does the turn hold what it held at `w`, since the same places? */
static bool same_locks(const Run *r, const Write *w) {
    if (arrlen(r->held) != w->held_count) return false;
    for (int i = 0; i < w->held_count; i++)
        if (!same_name(&r->held[i], &w->held[i]) || r->held[i].read != w->held[i].read ||
            r->held[i].since != w->held[i].since)
            return false;
    /* (one more lock taken since then can only keep more turns away) */
    return true;
}

static bool keep_locks(Run *r, Write *w) {
    w->held_count = (int)arrlen(r->held);
    w->taken_count = w->held_count ? (int)arrlen(r->taken) : 0;
    if (!w->held_count) return true;
    w->held = iron_arena_alloc(r->arena, (size_t)w->held_count * sizeof(Lock), _Alignof(Lock));
    w->taken = iron_arena_alloc(r->arena, (size_t)w->taken_count * sizeof(Lock), _Alignof(Lock));
    if (!w->held || !w->taken) return false;
    memcpy(w->held, r->held, (size_t)w->held_count * sizeof(Lock));
    memcpy(w->taken, r->taken, (size_t)w->taken_count * sizeof(Lock));
    return true;
}

/* May the locks be one, for two turns (or for one of them: `own`), so that
 * one of the turns waits for the other? */
static bool one_lock(const Lock *a, const Lock *b, bool own) {
    if (a->read && b->read) return false;
    if (!a->path && !b->path) return own && a->obj == b->obj;
    if (!a->path || !b->path)   /* others may have been given it */
        return (a->path ? a : b)->reach >= REACH_HANDLE && !(a->path ? b : a)->kept;
    if (strcmp(a->path, b->path) == 0) return true;
    if (a->reach == REACH_UNKNOWN || b->reach == REACH_UNKNOWN) return true;
    return a->reach != REACH_SURE && b->reach != REACH_SURE && (a->reach == REACH_HANDLE || b->reach == REACH_HANDLE);
}

static bool took_after(const Write *w, int since, const Lock *l) {
    for (int i = since; i < w->taken_count; i++)
        if (one_lock(&w->taken[i], l, false)) return true;
    return false;
}

/* Can two turns be at these writes at once? Not when they hold one lock; nor
 * when each took, under what it holds, a lock that the other one holds:
 * whichever comes first keeps the other out until it is done. */
static bool can_meet(const Write *a, const Write *b) {
    for (int i = 0; i < a->held_count; i++)
        for (int k = 0; k < b->held_count; k++)
            if (one_lock(&a->held[i], &b->held[k], false) ||
                (took_after(a, a->held[i].since, &b->held[k]) && took_after(b, b->held[k].since, &a->held[i])))
                return false;
    return true;
}

typedef struct {
    const Run        *r;
    const Iron_Node  *decl;
    const char       *name;
    bool              lock;
    bool              changes;
    const Iron_Node **asked;    /* stb_ds: the names in `M.lock().get()`, `val g = M.lock()`, `g.get()` */
    const Iron_Node **guards;   /* stb_ds: the `val`s of guards of it */
    const Iron_Node **met;      /* stb_ds: bodies, read or to be read */
} UseScan;

static void scan_body(UseScan *u, const Iron_Node *decl) {
    for (ptrdiff_t i = 0; i < arrlen(u->met); i++)
        if (u->met[i] == decl) return;
    arrput(u->met, decl);
}

static bool in_globals(const UseScan *u, const Iron_BorrowGlobal *set, int count, bool own_storage) {
    for (int i = 0; i < count; i++)
        if (!(own_storage && set[i].renamed) && (!set[i].decl || (set[i].decl == u->decl && strcmp(set[i].name, u->name) == 0)))
            return true;
    return false;
}

/* What the function `decl` does, that the turns run. */
static void scan_callee(UseScan *u, const Iron_Node *decl) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(u->r->table, decl);
    if (!s || s->incomplete) {
        u->changes = true;
        return;
    }
    if (iron_borrow_decl_is_foreign(decl)) {
        u->changes |= s->writes_globals || s->reads_globals || s->runs_unknown;
        return;
    }
    if (!u->lock) {
        u->changes |= s->writes_globals || s->runs_unknown || s->unfollowed_call || s->calls_foreign ||
                      in_globals(u, s->written_globals, s->written_global_count, false) ||
                      in_globals(u, s->changed_globals, s->changed_global_count, true);
    } else if (s->touches_guarded || s->shared_lock || s->by_hand) {
        scan_body(u, decl);
    }
}

/* The name of the lock in `M.lock()`. */
static const Iron_Node *lock_taken(const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_METHOD_CALL || !is_guard(type_of(e))) return NULL;
    const Iron_Node *of = without_address(((const Iron_MethodCallExpr *)e)->object);
    return of && of->kind == IRON_NODE_IDENT ? of : NULL;
}

static bool names(const UseScan *u, const Iron_Node *e) {
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    return sym && sym->decl_node == u->decl && sym->name && strcmp(sym->name, u->name) == 0;
}

static bool among(const Iron_Node *const *set, const Iron_Node *n) {
    for (ptrdiff_t i = 0; i < arrlen(set); i++)
        if (set[i] == n) return true;
    return false;
}

static bool use_visit(Iron_Visitor *v, Iron_Node *n) {
    UseScan *u = v->ctx;
    if (u->changes) return false;
    if (u->r->blocks) {
        const Iron_Type *t = type_of(n);
        const Iron_Node **run = t ? iron_borrow_end_blocks_of(t) : NULL;
        for (ptrdiff_t i = 0; i < arrlen(run); i++) scan_callee(u, run[i]);
    }
    if (n->kind == IRON_NODE_METHOD_CALL && u->lock) {
        const Iron_MethodCallExpr *get = (const Iron_MethodCallExpr *)n;
        const Iron_Node *guard = get->method && strcmp(get->method, "get") == 0 ? without_address(get->object) : NULL;
        const Iron_Node *of = guard && guard->kind == IRON_NODE_IDENT ? guard : lock_taken(guard);
        if (of) arrput(u->asked, of);
    }
    if (n->kind == IRON_NODE_VAL_DECL && u->lock) {
        const Iron_Node *of = lock_taken(((const Iron_ValDecl *)n)->init);
        if (of && names(u, of)) {
            arrput(u->asked, of);
            arrput(u->guards, n);
        }
    }
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node *callee = iron_borrow_call_target(u->r->table, n);
        if (callee) scan_callee(u, callee);
        else if (iron_borrow_call_runs_unknown(u->r->table, n, NULL)) u->changes = true;
    }
    if (n->kind != IRON_NODE_IDENT) return true;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    if (!sym || !sym->decl_node || sym->sym_kind == IRON_SYM_TYPE) return true;
    if (sym->sym_kind == IRON_SYM_FUNCTION) {
        scan_callee(u, sym->decl_node);
        return true;
    }
    const Iron_Node *fn = iron_borrow_function_value(n);
    if (fn && fn->kind == IRON_NODE_FUNC_DECL) scan_callee(u, fn);
    if (fn && fn->kind == IRON_NODE_LAMBDA) scan_body(u, fn);
    if (u->lock && is_lock(type_of(n)) && sym->decl_node->kind != IRON_NODE_PARAM && !made_there(sym->decl_node))
        u->changes = true;   /* it may be the same lock */
    if (u->lock && (names(u, n) || among(u->guards, sym->decl_node))) u->changes |= !among(u->asked, n);
    return true;
}

static void scan_write(void *ctx, const Iron_Node *global, const char *name) {
    UseScan *u = ctx;
    u->changes |= global == u->decl && strcmp(name, u->name) == 0;
}

static bool write_visit(Iron_Visitor *v, Iron_Node *n) {
    UseScan *u = v->ctx;
    iron_borrow_global_writes_at(u->r->table, n, scan_write, u);
    return use_visit(v, n);
}

/* May a turn change the global, or (`lock`) what the lock of that name holds,
 * itself or in what it calls? */
static bool may_change(Run *r, const Iron_Node *decl, const char *name, bool lock) {
    for (ptrdiff_t i = 0; i < arrlen(r->used); i++)
        if (r->used[i].decl == decl && r->used[i].lock == lock && strcmp(r->used[i].name, name) == 0) return r->used[i].changes;
    UseScan u = { .r = r, .decl = decl, .name = name, .lock = lock };
    Iron_Visitor v = { &u, lock ? use_visit : write_visit, NULL };
    iron_ast_walk(r->loop->body, &v);
    for (ptrdiff_t i = 0; !u.changes && i < arrlen(u.met); i++) {
        const Iron_Node *d = u.met[i];
        Iron_Node *body = d->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)d)->body
                        : d->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)d)->body
                        : d->kind == IRON_NODE_LAMBDA ? ((const Iron_LambdaExpr *)d)->body : NULL;
        if (body) iron_ast_walk(body, &v);
        else u.changes = true;
    }
    arrfree(u.asked);
    arrfree(u.guards);
    arrfree(u.met);
    arrput(r->used, ((Used){ decl, name, lock, u.changes }));
    return u.changes;
}

/* Is what the shared object holds the same after another turn had a lock? A
 * `val` keeps its handle, and the lock that it is. */
static bool stays(Run *r, int obj) {
    const Obj *o = &r->objs[obj];
    if (o->part) return true;
    if (o->root) {
        if (o->root->kind == IRON_NODE_VAL_DECL) return true;
        /* (a summary does not list a global that is a lock) */
        const Slot *s = slot_in(r, obj, "");
        if (s && s->v.kind == V_LOCK) return !slot_changes(r, obj, "", NULL);
        return o->global && !may_change(r, o->global, o->global_name, false);
    }
    return o->reach == REACH_SURE && o->global && !may_change(r, o->global, o->global_name, false);
}

static void used_sync_now(Run *r, int obj);
static int pauses_done(const Run *r);
static const Iron_Node *home_of(const Run *r, const Iron_Node *n);
static ptrdiff_t sync_count(const Run *r);
static void relies_on(Run *r, ptrdiff_t from);
static void comes_between(Run *r, const Lock *want);
static void free_waiting(Waiting *w);
static int object_of(Val v);
static void takes_step(Run *r, ptrdiff_t at);
static void tasks_go_on(Run *r, const Lock *want, int until);
static void used_by_task(Run *r, const Lock *want);
static bool starts_later(Run *r, const Iron_SpawnStmt *t, int crew, Val *handle);
static bool is_dynamic_list(const Iron_Type *t);
static bool leaves(Run *r, const Iron_Node *of);
static void parts_move(Run *r, Val v);
static bool is_crew(const Iron_Type *t);
static Val new_crew(Run *r, const Iron_Type *t, Iron_Node *const *args, int argc);
static void no_such_order(Run *r);
static ptrdiff_t first_job(const Run *r, int crew, int before, int *count);
static int leads(Val v);
static void leads_to(Run *r, Val v, unsigned char *seen);
static int keeps_handle(Run *r, const Iron_Node *e);
static bool takes_one(const Iron_MethodCallExpr *mc);
static bool takes_handle(const Run *r, const Iron_MethodCallExpr *mc, Val of);
static void handle_out(Run *r, const Iron_Node *e, Val v);
static const Iron_Node *own_part_of(const Iron_Node *e);
static void starts_now(Run *r, ptrdiff_t at);
static void starts_for(Run *r, ptrdiff_t at, int handle);
static ptrdiff_t waiting_of(const Run *r, Val v);
static void handle_moves(Run *r, const Iron_Node *e, Val v);
static void waiting_end(Run *r, Val v);
static ptrdiff_t waiting_in(Run *r, Val v, ptrdiff_t which);
static bool starts_last(Run *r, int depth);
static void starts_rest(Run *r);

/* A lock, an atomic or a channel is used in a round of a loop without an
 * order, where the turns run in one state: which one is first is told to the
 * others then. */
static bool clash_of_events(Run *r) {
    if (!r->apart.on || !r->joint) return false;
    r->apart.clash = true;
    return true;
}

/* Takes the lock. Others had it before, and changed what they do under it. */
static Val take_lock(Run *r, Val of, bool read) {
    if (r->declaring || clash_of_events(r)) return stop(r);
    r->events++;
    if (of.kind != V_LOCK || of.may_be_null || arrlen(r->taken) >= LOCKS_MAX) return stop(r);
    Lock l = { .path = r->objs[of.obj].shared ? r->objs[of.obj].path : NULL, .obj = of.obj, .reach = r->objs[of.obj].reach, .read = read };
    r->reads_now = of.obj;
    used_sync_now(r, of.obj);
    comes_between(r, &l);
    if (r->left) return stop(r);
    const Obj *o = &r->objs[of.obj];
    for (ptrdiff_t i = 0; i < arrlen(r->held); i++)
        if (one_lock(&r->held[i], &l, true)) return stop(r);   /* it stops the program, or waits for itself */
    for (ptrdiff_t i = 0; i < arrlen(r->others); i++)
        if (one_lock(&r->others[i], &l, true)) return stop(r);   /* it waits for the turn that holds it */
    for (ptrdiff_t i = 0; !r->joint && (l.path || o->given) && i < arrlen(r->objs); i++) {
        if (r->objs[i].shared ? r->objs[i].lost || stays(r, (int)i) : !r->objs[i].given) continue;
        arrsetlen(r->objs[i].slots, 0);
        r->objs[i].lost = true;
    }
    arrput(r->taken, l);
    l.since = (int)arrlen(r->taken);
    arrput(r->held, l);
    return (Val){ .kind = V_GUARD, .obj = of.obj };
}

/* The guards that were taken after there were `held` of them end. `kept`: but
 * for this one, which a binding has now. */
static void let_go(Run *r, ptrdiff_t held, Val kept) {
    Lock own;
    bool keeps = false;
    for (ptrdiff_t i = held; kept.kind == V_GUARD && i < arrlen(r->held); i++)
        if (r->held[i].obj == kept.obj) own = r->held[i], keeps = true;
    if (arrlen(r->held) > held) arrsetlen(r->held, held);
    if (keeps) arrput(r->held, own);
}

/* The one slot of a lock: what it holds. */
#define IN_LOCK "#in"

static bool holds(Run *r, Val v);

/* `Mutex(v)`, `RWLock(v)`. */
static Val new_lock(Run *r, Iron_Node *const *args, int argc) {
    if (argc < 1) return stop(r);
    Val in = given(r, args[0]);
    (void)taken_up(r, in);
    for (int i = 1; i < argc; i++) (void)eval(r, args[i]);
    int at = new_obj(r, false);
    r->objs[at].heap = true;   /* (a task that captured it has the same one) */
    arrput(r->objs[at].slots, ((Slot){ IN_LOCK, in }));
    return (Val){ .kind = V_LOCK, .obj = at };
}

/* A method of a lock or of a guard. */
static Val lock_method(Run *r, const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = type_of(mc->object);
    Val of = eval(r, without_address(mc->object));
    if (r->left) return unknown(0);
    if (is_lock(t)) {
        bool read = strcmp(mc->method, "read") == 0;
        if (mc->arg_count || (!read && strcmp(mc->method, "lock") != 0 && strcmp(mc->method, "write") != 0)) return stop(r);
        return take_lock(r, of, read);
    }
    if (of.kind != V_GUARD) return stop(r);
    Slot *s = slot_in(r, of.obj, IN_LOCK);
    if (strcmp(mc->method, "set") == 0 && mc->arg_count == 1) {
        r->how = USE_UNSURE;
        Val in = given(r, mc->args[0]);
        bool ends = ends_out(r, type_of(mc->args[0]));
        if (r->left || (ends && (r->objs[of.obj].shared || r->objs[of.obj].given))) return stop(r);
        if (r->objs[of.obj].shared || r->objs[of.obj].given) give(r, in);
        s = slot_in(r, of.obj, IN_LOCK);
        Val old = s ? s->v : unknown(0);
        const bool same = r->joint && same_value(old, in);   /* (`m.lock().set(0)` in each round) */
        if (r->joint) slot_put(r, of.obj, IN_LOCK, in);
        else if (s) s->v = in;
        (void)taken_up(r, in);
        if (ends) ends_now(r, (const Iron_Node *)mc, old, type_of(mc->args[0]));
        if (!same || ends) r->oldest = CHANGED;
        return unknown(0);
    }
    if (strcmp(mc->method, "get") != 0 || mc->arg_count) return stop(r);
    const Iron_Type *in = type_of((const Iron_Node *)mc);
    if (r->joint) {
        Val v = slot_get(r, of.obj, IN_LOCK, in);
        copy_made(r, (const Iron_Node *)mc, v, in);
        return copied(r, v, true);
    }
    Val was;
    if (!s && r->objs[of.obj].shared && from_declared(r, of.obj, IN_LOCK, in, &was)) {
        copy_made(r, (const Iron_Node *)mc, was, in);
        return copied(r, was, true);
    }
    if (s) {
        was = s->v;
        copy_made(r, (const Iron_Node *)mc, was, in);
        return copied(r, was, true);
    }
    const Obj *o = &r->objs[of.obj];
    if (!o->root || o->reach != REACH_SURE || !is_scalar(in) ||
        may_change(r, o->root, o->global_name, true))
        return unknown(0);
    return datum(hash_str(35, o->path) | 1);
}

/* ── Atomics and channels ────────────────────────────────────────────────── */

/* Any of them may be a lock made by hand, so a turn that is followed on its
 * own is left there. Where two turns are run against each other they do what
 * they do. */

/* `AtomicInt.new(v)`, `Channel[T](room)`. */
static Val new_sync(Run *r, const Iron_Type *t, Iron_Node *const *args, int argc) {
    bool channel = named_sync(t, "Channel");
    if ((!r->joint && !r->declaring) || argc != 1 || !(channel || named_sync(t, "AtomicInt") || named_sync(t, "AtomicBool"))) return stop(r);
    Val v = eval(r, args[0]);
    if (r->left || (channel && (v.kind != V_INT || v.n < 1))) return stop(r);
    int at = new_obj(r, false);
    r->objs[at].heap = true;   /* a copy of it is the same one */
    r->objs[at].room = channel ? (v.n > INT_MAX ? INT_MAX : (int)v.n) : 0;
    r->objs[at].len = channel ? 0 : -1;
    if (!channel) arrput(r->objs[at].slots, ((Slot){ IN_LOCK, v }));
    return (Val){ .kind = V_SYNC, .obj = at };
}

static Val compute(Run *r, int op, Val a, Val b, const Iron_Type *type);

static Val by_hand(Run *r, const Iron_MethodCallExpr *mc) {
    if (!r->joint || r->declaring || mc->arg_count > 2 || clash_of_events(r)) return stop(r);
    const Iron_Type *t = type_of(mc->object);
    const char *m = mc->method;
    int argc = mc->arg_count;
    Val of = eval(r, without_address(mc->object)), args[2];
    for (int i = 0; i < argc; i++) {
        args[i] = given(r, mc->args[i]);
        if (iron_channel_sends(m)) (void)taken_up(r, args[i]);
    }
    r->events++;
    r->reads_now = of.kind == V_SYNC && strcmp(m, "set") != 0 ? of.obj : -1;
    if (of.kind == V_SYNC) used_sync_now(r, of.obj);
    comes_between(r, NULL);
    if (r->left || of.kind != V_SYNC || of.may_be_null) return stop(r);
    int at = of.obj;
    if (named_sync(t, "Channel")) {
        if (r->objs[at].room < 1) return stop(r);
        r->stirs = true;
        if (strcmp(m, "send") == 0 && argc == 1) {
            if (r->objs[at].len >= r->objs[at].room) return stop(r);   /* it waits */
            slot_put(r, at, element_name(r, (long long)r->objs[at].head + r->objs[at].len), args[0]);
            r->objs[at].len++;
            return unknown(0);
        }
        /* (`next`, `recv_or_stop` and `recv_timeout` take what is there; when
         * nothing is, they wait or give `null`, which is up to the others) */
        if (!iron_channel_receives(m) || argc != (strcmp(m, "recv_timeout") == 0) || r->objs[at].len < 1) return stop(r);
        const Slot *s = slot_in(r, at, element_name(r, r->objs[at].head));
        Val v = s ? s->v : unknown(0);
        touched(r, at);
        if (s) arrdel(r->objs[at].slots, s - r->objs[at].slots);
        r->objs[at].head++;
        r->objs[at].len--;
        return v;
    }
    if (!named_sync(t, "AtomicInt") && !named_sync(t, "AtomicBool")) return stop(r);
    static const Iron_Type number_in = { .kind = IRON_TYPE_INT }, flag_in = { .kind = IRON_TYPE_BOOL };   /* (what its value was made of keeps the type: Run.terms) */
    const Iron_Type *cell = named_sync(t, "AtomicInt") ? &number_in : &flag_in;
    Val was = slot_get(r, at, IN_LOCK, cell);
    if (strcmp(m, "get") == 0 && argc == 0) return was;
    if (strcmp(m, "compare_and_set") == 0 && argc == 2) {
        bool same = holds(r, compute(r, IRON_TOK_EQUALS, was, args[0], cell));
        if (same) slot_put(r, at, IN_LOCK, args[1]);
        return truth_of(same);
    }
    bool sum = strcmp(m, "add") == 0;
    if (argc != 1 || (!sum && strcmp(m, "set") != 0 && strcmp(m, "swap") != 0)) return stop(r);
    Val now = sum ? compute(r, IRON_TOK_PLUS, was, args[0], cell) : args[0];
    slot_put(r, at, IN_LOCK, now);
    return sum ? now : was;
}

/* ── What the turn does ──────────────────────────────────────────────────── */

static void pair_wrote(Run *r, const Obj *o, const char *path, bool read);

/* Whose name every turn comes to the object by; NULL: a turn made it. */
static const Iron_Node *holder_of(const Obj *o) { return o->global ? o->global : o->outer; }

/* What this way of the turn assumed until now. */
static Assumed *keep_assumed(Run *r) {
    const size_t count = arrlenu(r->assumed), bytes = (count + 1) * sizeof(Assumed);
    Assumed *all = iron_arena_alloc(r->arena, bytes, _Alignof(Assumed));
    if (!all) return NULL;
    memset(all, 0, bytes);
    for (size_t i = 0; i < count; i++) all[i] = r->assumed[i];
    return all;
}

static uint64_t answers_of(const Write *w) {
    uint64_t h = hash_u64(hash_u64(hash_u64(0x616e7377, w->turns.of), w->turns.from), w->turns.mask);
    for (int i = 0; i < w->assumed_count; i++) h = hash_u64(hash_u64(h, w->assumed[i].key), (uint64_t)w->assumed[i].value << 1 | w->assumed[i].content);
    return h;
}

static bool write_made(Run *r, const Obj *o, const char *path, Write *w) {
    *w = (Write){ .path = path, .global = holder_of(o), .call = r->call ? r->call : r->doing, .callee = r->callee, .global_name = o->global_name,
                  .times = 1, .turn = r->turn, .way = (int)arrlen(r->followed),
                  .turns = r->turns, .assumed_count = (int)arrlen(r->assumed) };
    w->assumed = keep_assumed(r);
    if (w->assumed) w->answers = answers_of(w);
    return w->assumed && keep_locks(r, w);
}

static bool counts_reads(const Run *r);
static void not_followed(Run *r);

/* A write of the slot, or of all of the object (NULL). */
static void wrote(Run *r, int obj, const char *name) {
    const Obj *o = &r->objs[obj];
    if (r->left || !o->shared || !holder_of(o) || r->in_main || (!r->call && !(o->global && counts_reads(r)))) {
        if (!r->left && o->shared) not_followed(r);
        return;
    }
    r->wrote++;
    if (arrlen(r->writes) - r->written >= WRITES_MAX) {
        (void)stop(r);
        return;
    }
    const char *path = path_of(r, o, name ? name : "");
    if (r->pair) {
        pair_wrote(r, o, path, false);
        return;
    }
    for (ptrdiff_t i = r->written; i < arrlen(r->writes); i++)
        if (!r->writes[i].read && strcmp(r->writes[i].path, path) == 0 && same_locks(r, &r->writes[i])) {
            r->writes[i].times++;
            return;
        }
    Write w;
    if (write_made(r, o, path, &w)) arrput(r->writes, w);
}

static bool is_one_word(const Iron_Type *t) { return t && (is_scalar(t) || bare(t)->kind == IRON_TYPE_RC || bare(t)->kind == IRON_TYPE_WEAK_RC || bare(t)->kind == IRON_TYPE_ENUM); }

/* The place `path` is read, a part of `o`, which every turn finds. */
static void read_path(Run *r, const Obj *o, const char *path) {
    if (strstr(path, ANY_ELEMENT)) return;
    if (r->pair) {
        pair_wrote(r, o, path, true);
        return;
    }
    for (ptrdiff_t i = r->written; i < arrlen(r->writes); i++)
        if (r->writes[i].read && strcmp(r->writes[i].path, path) == 0 && same_locks(r, &r->writes[i])) return;
    Write w;
    /* (what is left out is held against nothing) */
    if (arrlen(r->writes) - r->written >= WRITES_MAX || !write_made(r, o, path, &w)) {
        r->leaves = true;
        return;
    }
    w.read = true;
    arrput(r->writes, w);
}

/* The object that a read of `obj` looks at: one that a call or a loop was lent has what
 * lies in the place it was lent from. NULL: none that others find. */
static const Obj *read_from(const Run *r, int obj) {
    for (int k = 0; k < 16 && !r->objs[obj].shared && r->objs[obj].read && r->objs[obj].base >= 0; k++) obj = r->objs[obj].base;
    return r->objs[obj].shared && holder_of(&r->objs[obj]) ? &r->objs[obj] : NULL;
}

/* The slot is read: a number, a string, a handle, or what says how much there is in a
 * list or a table ("#", which whoever adds something writes). */
static void slot_read(Run *r, int obj, const char *name) {
    if (!counts_reads(r) || r->left || r->in_main || r->declaring) return;
    const Obj *o = read_from(r, obj);
    if (o) read_path(r, o, path_of(r, o, name));
}

static void place_read(Run *r, Place p, const Iron_Type *type) {
    if (!counts_reads(r) || p.local) return;
    if (*p.name == '[' && r->objs[p.at].list && !r->objs[p.at].fixed) slot_read(r, p.at, "#");
    /* (Also of a list, an object or an enum: who uses a part of it finds it where it lies, and
     * another turn may put another one there.) */
    if (type) slot_read(r, p.at, p.name);
}

static void fields_read(Run *r, const Obj *o, const char *path, const Iron_ObjectDecl *od, int depth) {
    for (int i = 0; od && od->generic_param_count == 0 && depth < 8 && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *t = f && f->resolved_type ? f->resolved_type : f ? f->field_type_cached : NULL;
        if (!t || !f->name) continue;
        const char *at = joined(r, joined(r, path, "."), f->name);
        read_path(r, o, at);
        if (t->kind == IRON_TYPE_OBJECT && !t->object.elem && !orders(t)) fields_read(r, o, at, t->object.decl, depth + 1);
    }
}

/* So many elements are read, and each is said. How many there are may only be told from what
 * `main` left (from_main). */
static int elements_read(Run *r, int len) {
    if (len < 0 || len > LIST_MAX) {
        r->two_names = true;
        r->some_read |= r->pair != NULL;
    }
    return len < LIST_MAX ? len : LIST_MAX;
}

/* All of the value is read, to copy it. */
static void value_read(Run *r, int obj) {
    if (!counts_reads(r) || r->left || r->in_main || r->declaring) return;
    const Obj *o = read_from(r, obj);
    if (!o) return;
    if (o->list && !o->fixed) read_path(r, o, path_of(r, o, "#"));
    if (o->list)
        for (int k = 0, n = elements_read(r, r->objs[obj].lost ? -1 : o->len); k < n && !r->left; k++) read_path(r, o, path_of(r, o, element_name(r, k)));
    else if (o->whole) read_path(r, o, path_of(r, o, "#"));
    else if (o->type) fields_read(r, o, o->path, o->type, 0);
}

/* Is the question settled by what is assumed? 1: yes, 0: no, -1: it is not. */
static int settled_by(const Assumed *all, ptrdiff_t count, uint64_t of, AskKind ask, long long n, long long low) {
    long long high = LLONG_MAX;
    int is = -1;
    for (ptrdiff_t i = 0; i < count; i++) {
        const Assumed *a = &all[i];
        if (a->ask == ASK_YES || a->of != of) continue;
        if (a->ask == ASK_EQUAL) {
            if (a->value) low = high = a->n;
            else if (ask == ASK_EQUAL && a->n == n) is = 0;
        } else if (a->ask == ASK_LESS) {
            if (a->value) high = a->n - 1 < high ? a->n - 1 : high;
            else low = a->n > low ? a->n : low;
        } else {
            if (a->value) low = a->n + 1 > low ? a->n + 1 : low;
            else high = a->n < high ? a->n : high;
        }
    }
    for (ptrdiff_t i = 0, k = 0; k < 2 && i < count; i++) {
        const Assumed *a = &all[i];
        if (a->ask != ASK_EQUAL || a->of != of || a->value || low >= high || (a->n != low && a->n != high)) continue;
        if (a->n == low) low++;
        else high--;
        i = -1, k++;   /* (the next one may be the end now) */
    }
    if (ask == ASK_EQUAL) return n < low || n > high ? 0 : low == high ? 1 : is;
    if (ask == ASK_LESS) return high < n ? 1 : low >= n ? 0 : -1;
    return low > n ? 1 : high <= n ? 0 : -1;
}

static bool is_length(const Run *r, uint64_t key);

/* The least that there is of what has the name `of`, `least` or what the turn says. */
static long long more_than(const Turns *t, uint64_t of, long long least) {
    if (of && t->of == of && t->over >= least) least = t->over + 1;
    if (of && t->from == of && t->from_over >= least) least = t->from_over + 1;
    return least;
}

static int settled(const Run *r, uint64_t of, AskKind ask, long long n) {
    const Assumed *all = r->worlds ? r->world : r->assumed;
    const long long least = r->deep && is_length(r, of) ? 0 : LLONG_MIN;
    return settled_by(all, arrlen(all), of, ask, n, more_than(&r->turns, of, least));
}

/* Is it how many there are of something, which is never less than none? */
static bool is_length(const Run *r, uint64_t key) {
    for (ptrdiff_t i = 0; i < arrlen(r->lengths); i++)
        if (r->lengths[i] == key) return true;
    return false;
}

/* The place that a question is about, when it is about nothing else. */
typedef struct { uint64_t datum, mask; bool raw; } About;

static About about(Val v) { return (About){ v.key, mask_of(v), v.raw }; }
static About about_place(uint64_t key) { return (About){ key, bit_of(key), true }; }

/* Can the question be answered both ways, whatever was answered before? Two
 * about what one place held before the loop are weighed against each other
 * (settled); of two that something was computed for, `n == 0` and
 * `n + 1 == 0`, that is not known. */
static bool is_free(const Run *r, About of) {
    for (ptrdiff_t i = 0; i < arrlen(r->world); i++) {
        const Assumed *a = &r->world[i];
        if ((a->mask & of.mask) && !(a->raw && of.raw && a->datum == of.datum)) return false;
    }
    return true;
}

static bool has_assumed(const Run *r, uint64_t key) {
    for (ptrdiff_t i = 0; i < arrlen(r->assumed); i++)
        if (r->assumed[i].key == key) return true;
    return false;
}

/* The turn goes by what was answered about `of`, also where another turn was
 * the one that asked. */
static void knows_of(Run *r, uint64_t of) {
    for (ptrdiff_t i = 0; i < arrlen(r->world); i++)
        if (r->world[i].ask != ASK_YES && r->world[i].of == of && !has_assumed(r, r->world[i].key)) arrput(r->assumed, r->world[i]);
}

static bool are_so(Run *r, const Assumed *all, ptrdiff_t count);

/* A question on the way to the loop: each answer is a way of its own. One that no
 * number leads to is not followed further. */
static bool assume_ahead(Run *r, uint64_t key, AskKind ask, uint64_t of, long long n, About place) {
    if (!key) {
        r->guessed = true;
        key = name_of(70, (uint64_t)++r->readings, 1);
        ask = ASK_YES;
        place = about_place(key);
    }
    for (ptrdiff_t i = 0; i < arrlen(r->assumed); i++)
        if (r->assumed[i].key == key) return r->assumed[i].value;
    if (n == LLONG_MIN || n == LLONG_MAX) ask = ASK_YES;
    const int known = ask == ASK_YES ? -1 : settled_by(r->assumed, arrlen(r->assumed), of, ask, n, is_length(r, of) ? 0 : LLONG_MIN);
    if (known >= 0) return known;
    const ptrdiff_t k = arrlen(r->assumed);
    if (k >= PATH_ASKS) {
        (void)stop(r);
        return false;
    }
    Assumed a;
    memset(&a, 0, sizeof(a));
    a.key = key;
    a.ask = ask;
    a.of = of;
    a.n = n;
    a.raw = place.raw;
    a.datum = place.datum;
    a.mask = place.mask;
    a.content = r->content;
    a.there = r->there;
    a.value = k >= arrlen(r->answers) || r->answers[k];
    arrput(r->assumed, a);
    if (arrlen(r->assumed) % 8 == 0 && !are_so(r, r->assumed, arrlen(r->assumed))) {
        r->never = true;
        (void)stop(r);
    }
    return a.value;
}

/* The place gets a value, another one for each `drawn` and `again`. */
static void draw_value(Run *r, uint64_t place, int again) {
    const Iron_TurnTerm t = hmget(r->terms, place);
    const uint64_t h = hash_u64(hash_u64(hash_u64(0x64726177, place), (uint64_t)r->drawn), (uint64_t)again) >> 13;
    long long n = t.kind == IRON_TERM_FLAG ? (long long)(h & 1) : (long long)(h % 23) - (t.kind == IRON_TERM_NUMBER && t.part != IRON_PART_ANY ? 4 : 0);
    long long least = 0, most = LLONG_MAX;   /* (what the same clock said before and after it: in_their_order) */
    for (ptrdiff_t i = 0; t.part == IRON_PART_ANY && t.path && i < arrlen(r->values); i++) {
        const Iron_TurnTerm o = hmget(r->terms, r->values[i].key);
        if (r->values[i].key == place || !o.path || strcmp(o.path, t.path) != 0) continue;
        if (o.n < t.n && r->values[i].n > least) least = r->values[i].n;
        if (o.n > t.n && r->values[i].n < most) most = r->values[i].n;
    }
    for (int end = 0; end < 2 && t.part == IRON_PART_OUTSIDE && t.kind == IRON_TERM_NUMBER; end++) {
        const ptrdiff_t is = hmgeti(r->terms, end ? t.b : t.a);
        if (is >= 0) *(end ? &most : &least) = r->terms[is].value.n;
        else if (!end) least = LLONG_MIN;
    }
    if (t.kind == IRON_TERM_REAL) {
        const ptrdiff_t from = hmgeti(r->terms, t.a), to = hmgeti(r->terms, t.b);
        const double low = from >= 0 ? iron_turn_real_at(r->terms[from].value.n) : -4, high = to >= 0 ? iron_turn_real_at(r->terms[to].value.n) : 19;
        n = iron_turn_number_of(low + (high - low) * (double)(h % 23) / 23);
        least = LLONG_MIN;
    }
    if (n < least) n = least + (long long)(h % 11);
    if (n > most) n = most - (long long)(h % 11) > least ? most - (long long)(h % 11) : least;
    for (ptrdiff_t i = 0; i < arrlen(r->values); i++)
        if (r->values[i].key == place) {
            r->values[i].n = n;
            return;
        }
    arrput(r->values, ((Iron_TurnPinned){ .key = place, .n = n }));
}

/* What the answer is with these values: 1, 0; -1: that is not told. */
static int answer_drawn(Run *r, uint64_t key, AskKind ask, uint64_t of, long long n) {
    uint64_t *in = NULL;   /* stb_ds */
    const uint64_t about = ask == ASK_YES ? key : of;
    Iron_ClaimsMeet is = IRON_CLAIMS_NOT_TOLD;
    if (iron_turn_term_places(r->terms, about, &in)) {
        for (ptrdiff_t i = 0; i < arrlen(in); i++) {
            bool has = false;
            for (ptrdiff_t k = 0; k < arrlen(r->values) && !has; k++) has = r->values[k].key == in[i];
            if (!has) draw_value(r, in[i], 0);
        }
        const Iron_TurnClaim c = { .of = about, .op = ask == ASK_EQUAL ? IRON_TOK_EQUALS : ask == ASK_LESS ? IRON_TOK_LESS : ask == ASK_MORE ? IRON_TOK_GREATER : IRON_TOK_EOF, .n = n, .value = true };
        long long tries = 256;
        is = iron_turn_claims_meet(r->terms, &c, 1, r->values, (int)arrlen(r->values), &tries);
    }
    arrfree(in);
    return is == IRON_CLAIMS_MEET ? 1 : is == IRON_CLAIMS_NEVER ? 0 : -1;
}

/* Values with which the program comes this way, one place after the other; false:
 * none were found. */
static bool draw_values(Run *r, const Path *w) {
    arrsetlen(r->values, 0);
    for (ptrdiff_t i = 0; i < arrlen(w->assumed); i++) {
        if (!w->about[i]) continue;
        const ptrdiff_t had = arrlen(r->values);
        for (int again = 1;; again++) {
            bool so = true;
            for (ptrdiff_t k = 0; k <= i && so; k++)
                if (w->about[k]) so = answer_drawn(r, w->assumed[k].key, w->assumed[k].ask, w->assumed[k].of, w->assumed[k].n) == (int)w->assumed[k].value;
            if (so) break;
            if (again > 40) return false;
            /* (the places of this question that no earlier one asked about, or all of them) */
            bool fresh = false;
            for (ptrdiff_t k = had; k < arrlen(r->values); k++) draw_value(r, r->values[k].key, again), fresh = true;
            for (ptrdiff_t k = 0; k < arrlen(w->about[i]) && !fresh; k++) draw_value(r, w->about[i][k], again);
        }
    }
    return true;
}

/* May this be the answer too, beside all that was answered until now? 0: no numbers
 * make it so; -1: it is not told what it is about. (from_each_way) */
static int may_be_so(Run *r, const Assumed *x, bool value);

/* Where the turns are run from what one way left, both answers are only taken
 * when it is told what the value is calculated from. `"abcdef".substring(0, 3).len()
 * == 3` has one answer, and no place that could have another value is in it. */
static bool may_be_any(const Run *r, uint64_t about, About place) {
    if (!r->way || place.raw) return true;
    uint64_t *in = NULL;   /* stb_ds */
    const bool told = iron_turn_term_places(r->terms, about, &in);
    arrfree(in);
    return told;
}

/* What was answered to this on the way; NULL: it was not asked. `while Time.now_ms() < end { }` asks
 * something else in each of thousands of rounds, and most of it is found to be new by its bit. */
static const Assumed *answer_to(Run *r, uint64_t key) {
    const ptrdiff_t count = arrlen(r->assumed), bits = (ptrdiff_t)sizeof(r->sieve) * 8;
    if (count > 256) {
        if (!r->sifted) memset(r->sieve, 0, sizeof(r->sieve));
        for (; r->sifted < count; r->sifted++) {
            const uint64_t at = hash_u64(0x73696576, r->assumed[r->sifted].key) % (uint64_t)bits;
            r->sieve[at / 64] |= 1ull << (at % 64);
        }
        const uint64_t at = hash_u64(0x73696576, key) % (uint64_t)bits;
        if (!(r->sieve[at / 64] >> (at % 64) & 1)) return NULL;
    }
    for (ptrdiff_t i = 0; i < count; i++)
        if (r->assumed[i].key == key) return &r->assumed[i];
    return NULL;
}

/* A question about a value that is not known: the answer that this way of
 * the turn assumes. `of` and `n`: the value and the constant it is held
 * against, for one that is no ASK_YES. */
static bool assume_of(Run *r, uint64_t key, AskKind ask, uint64_t of, long long n, About place) {
    const bool own = !key && r->deep && !r->worlds && !r->left && !r->declaring && !r->in_main;
    if (own) {
        /* What others left there, under a lock: the turn finds the one or the
         * other, and no other turn knows which. What it writes after that is
         * held against nothing, but the ways are followed to their end. */
        key = name_of(62, (uint64_t)r->turn + 1, (uint64_t)arrlen(r->assumed) + 1);
        ask = ASK_YES;
        of = 0, n = 0;
        place = about_place(key);
        place.raw = false;
    }
    if (r->ahead && !r->left && !r->declaring) return assume_ahead(r, key, ask, of, n, place);
    if (!key || r->left || r->declaring || r->in_main) {
        r->asks_more |= !key && !r->worlds && !r->in_main && !r->declaring;
        (void)stop(r);
        return false;
    }
    const Assumed *was = answer_to(r, key);
    if (was) return was->value;
    for (ptrdiff_t i = 0; r->worlds && i < arrlen(r->world); i++)
        if (r->world[i].key == key) {
            arrput(r->assumed, r->world[i]);
            return r->world[i].value;
        }
    bool ends = n == LLONG_MIN || n == LLONG_MAX;
    if (r->way && r->worlds) {   /* (what was answered on the way to the loop is so) */
        const Assumed *on = r->way->assumed;
        for (ptrdiff_t i = 0; i < arrlen(on); i++)
            if (on[i].key == key) return on[i].value;
        const int is = ask == ASK_YES || ends ? -1 : settled_by(on, arrlen(on), of, ask, n, is_length(r, of) ? 0 : LLONG_MIN);
        if (is >= 0) return is;
    }
    const int drawn = r->way && r->worlds && r->drawn ? answer_drawn(r, key, ends ? ASK_YES : ask, of, n) : -1;
    int known = ask == ASK_YES || ends ? -1 : settled(r, of, ask, n);
    if (known >= 0) {
        if (r->deep && r->worlds) knows_of(r, of);
        return known;
    }
    r->asks = true;
    r->unsaid |= !r->content;
    ptrdiff_t k = r->worlds ? arrlen(r->world) : arrlen(r->assumed);
    int bits = r->worlds && r->way && r->drawn ? ASSUMED_MAX : r->worlds ? WORLD_BITS : r->bits;
    Assumed a;
    memset(&a, 0, sizeof(a));
    a.key = key;
    a.ask = ends ? ASK_YES : ask;
    a.of = of;
    a.n = n;
    a.raw = place.raw;
    a.datum = place.datum;
    a.mask = place.mask;
    a.content = r->content;
    a.there = r->there;
    a.own = own;
    bool free = !r->worlds || drawn >= 0 || (is_free(r, place) && may_be_any(r, a.ask == ASK_YES ? key : of, place));
    if (r->way && r->worlds && drawn < 0) {
        /* (`v > 2` and then `v + 1 > 2`: the numbers that there may be tell which
         * answers go together) */
        const int yes = may_be_so(r, &a, true), no = may_be_so(r, &a, false);
        if (yes == 0 && no == 0) {
            (void)stop(r);
            return false;
        }
        if (yes == 0 || no == 0) return yes != 0;
        free |= yes > 0 && no > 0;
    }
    if (r->worlds && (k >= bits || !free)) {
        r->asked_twice |= !free && !r->in_main;
        (void)stop(r);
        return false;
    }
    a.value = drawn >= 0 ? drawn : r->way && r->drawn ? !((hash_u64(key, (uint64_t)r->drawn) >> 9) & 1) : k >= bits || !((r->ways >> k) & 1);
    r->asks_more |= k >= bits;
    arrput(r->assumed, a);
    if (r->worlds) arrput(r->world, a);
    return a.value;
}

static Val compute(Run *r, int op, Val a, Val b, const Iron_Type *type);
static bool assume(Run *r, uint64_t key, About place) { return assume_of(r, key, ASK_YES, 0, 0, place); }

static bool holds(Run *r, Val v) {
    if (v.kind == V_BOOL) return v.n != 0;
    if (v.kind != V_UNKNOWN) {
        (void)stop(r);
        return false;
    }
    return assume(r, v.key, about(v)) != v.negated;
}

static bool is_there(Run *r, Val v) {
    if (v.kind == V_NULL) return false;
    if (v.kind == V_UNKNOWN) return assume(r, name_of(3, v.key, 1), about(v));
    if (!v.may_be_null) return true;
    r->there = true;
    const bool is = assume(r, v.key, about_place(v.key));
    r->there = false;
    return is;
}

/* ── What a value holds that is not known ────────────────────────────────── */

/* `m`, a parameter or what a function made by the clock: is there an element
 * in it, an entry, anything at all? It is one answer for every turn, and a
 * value with a block that nobody ever puts there is no program. So where two
 * turns run the block of the first element of `m`, they race whatever a turn
 * would do with an empty one: that way is explored as any other, and says
 * nothing against a write of the way where there is one (only_whether). This
 * is for the questions that a copy or an end asks (#4135). One that the program
 * writes, `if m.len() > 3`, is a condition like any other. */
static bool holds_some(Run *r, Val v) {
    r->content = true;
    const bool is = is_there(r, v);
    r->content = false;
    return is;
}

/* What is shared and says how much is in the list or the map: itself, or what
 * it is still a copy of. -1: that is not known. */
static int counted_by(const Run *r, int obj) {
    while (!r->objs[obj].shared && !r->objs[obj].lost && !r->objs[obj].ended && r->objs[obj].base >= 0) obj = r->objs[obj].base;
    return r->objs[obj].shared && !r->objs[obj].lost && !r->objs[obj].ended && r->objs[obj].path ? obj : -1;
}

static Val length_of(Run *r, int obj) {
    const Val v = datum(key_of_length(r->objs[obj].path));
    term_place(r, v.key, IRON_TERM_LENGTH, IRON_PART_LENGTH, &r->objs[obj], r->objs[obj].path, NULL);
    if (!is_length(r, v.key)) arrput(r->lengths, v.key);
    return any_number(r, obj, v);
}

/* Has the list, whose length is not known, an element with this number? */
static bool has_element(Run *r, int obj, long long k) {
    if ((k == 0 || r->objs[obj].picked) && slot_in(r, obj, element_name(r, k))) return true;
    const uint64_t as_many = r->objs[obj].picked ? r->objs[obj].as_many : 0;
    if (as_many) {
        /* A map has the entries that are named here, and it may be others. What
         * is in those is not known: that way is left for its length alone. */
        if (holds(r, compute(r, IRON_TOK_LESS, number(k), datum(as_many), NULL)) && !r->left) {
            r->tired = true;
            (void)stop(r);
        }
        return false;
    }
    const int of = counted_by(r, obj);
    if (of < 0) {
        (void)stop(r);
        return false;
    }
    r->content = k == 0 || r->walks;
    const bool is = holds(r, compute(r, IRON_TOK_LESS, number(k), length_of(r, of), NULL));
    r->content = false;
    return is && !r->left;
}

/* `m.get(3)` in one turn and `m.values()` in another (#4155): what a turn does
 * with all of `m` it does with the entry 3 too. Which entries there are is not
 * known, so the ones that any turn asks for by name are kept, NAMED_MAX of them.
 * Whoever goes over `m` comes to each of these too, when it is there. */
enum { NAMED_MAX = 8 };

static bool is_asked_for(const Run *r, const char *path, const char *name) {
    for (ptrdiff_t i = 0; path && i < arrlen(r->asked_for); i++)
        if (strcmp(r->asked_for[i].path, path) == 0 && strcmp(r->asked_for[i].name, name) == 0) return true;
    return false;
}

static void asks_for(Run *r, int obj, const char *name) {
    const char *path = r->objs[obj].shared && !r->in_main ? r->objs[obj].path : NULL;
    int count = 0;
    for (ptrdiff_t i = 0; path && i < arrlen(r->asked_for); i++) count += strcmp(r->asked_for[i].path, path) == 0;
    if (path && count < NAMED_MAX && !is_vague(name) && !is_asked_for(r, path, name)) arrput(r->asked_for, ((PathName){ path, name }));
}

/* The question whether the entry that is the object `obj` is there. */
static uint64_t entry_key(const Run *r, int obj) { return name_of(12, hash_str(13, r->objs[obj].path) | 1, 1); }

/* `m.has(2)` of a table that nothing is known of: the same question as whether
 * a copy of all comes to that entry, for as long as no turn changed the table. */
static Val has_key(Run *r, int obj, const char *name, const Iron_Type *type) {
    const int of = r->in_main || r->declaring || r->apart.on || !name ? -1 : counted_by(r, obj);
    if (of < 0) return unknown(0);
    for (ptrdiff_t i = 0; i < arrlen(r->stores); i++)
        if (r->stores[i].obj == of) return unknown(0);
    const Val v = type->object.elem2 ? slot_get(r, of, name, type->object.elem2) : unknown(0);
    if (r->left) return unknown(0);
    if (v.kind == V_OBJ && r->objs[v.obj].path) return datum(entry_key(r, v.obj));
    return datum(name_of(63, name_of(64, hash_str(65, r->objs[of].path) | 1, hash_str(66, name) | 1), 1));
}

/* The entry of the map (or the element of the list) `of`, which is not known,
 * that has this name: is it there? The type `t` is that of its values. */
static bool has_named(Run *r, int of, const PathName *is, bool map, const Iron_Type *t) {
    if (r->left || strcmp(r->objs[of].path, is->path) != 0) return false;
    if (!map) {
        if (strcmp(is->name, "[0]") == 0) return false;
        r->walks = true;
        const bool in = has_element(r, of, strtoll(is->name + 1, NULL, 10));
        r->walks = false;
        return in;
    }
    const Val v = slot_get(r, of, is->name, t);
    if (r->left || v.kind != V_OBJ || !r->objs[v.obj].path) return false;
    const uint64_t key = entry_key(r, v.obj);
    r->content = true;
    const bool there = assume(r, key, about_place(key));
    r->content = false;
    return there && !r->left;
}

/* The entry of a map that a loop comes to first: each turn has the same one.
 * Which key it has is not known, so it may be any. */
#define FIRST_ENTRY "[#first?]"

/* May what is in the map be asked with has_entry()? All of it is not known. */
static bool is_open(const Run *r, int obj) {
    const int of = r->objs[obj].lost ? -1 : counted_by(r, obj);
    return of >= 0 && !is_whole(r, of);
}

static bool has_entry(Run *r, int obj) {
    return is_open(r, obj) ? has_element(r, obj, 0) : stop(r).n != 0;
}

/* ── Bindings ────────────────────────────────────────────────────────────── */

static Binding *binding_at(Run *r, int at) {
    return at < IN_ENV ? &r->bindings[at] : &r->envs[at / IN_ENV - 1].bindings[at % IN_ENV];
}

/* Does a lambda have the binding of this name in the last frame? */
static bool is_captured(const Run *r, const Iron_Node *decl, const char *name) {
    for (ptrdiff_t i = 0; i < arrlen(r->captured); i++) {
        const Captured *c = &r->captured[i];
        if (c->frame == arrlast(r->frames).id && (!c->decl || (c->decl == decl && strcmp(c->name, name) == 0))) return true;
    }
    return false;
}

static void bind(Run *r, const Iron_Node *decl, const char *name, Val v) {
    /* A `val` in a loop is another one in each round. */
    for (ptrdiff_t i = arrlen(r->bindings) - 1; i >= arrlast(r->frames).first; i--)
        if (r->bindings[i].decl == decl && strcmp(r->bindings[i].name, name) == 0) {
            if (is_captured(r, decl, name)) (void)stop(r);
            r->bindings[i].v = r->bound = v;
            r->bindings[i].is_place = r->bindings[i].pointer = false;
            r->bindings[i].part = NULL;
            r->bindings[i].own_copy = r->bindings[i].place_born = 0;
            r->bindings[i].over = r->bindings[i].gone = false;
            r->bindings[i].born = ++r->born;
            r->bound_at = (int)i;
            return;
        }
    arrput(r->bindings, ((Binding){ .decl = decl, .name = name, .v = v, .depth = r->depth, .born = ++r->born }));
    r->bound = v;
    r->bound_at = (int)arrlen(r->bindings) - 1;
}

/* OUTSIDE: a name from outside the loop. NOT_KNOWN: of a function that has
 * returned. */
enum { OUTSIDE = -1, NOT_KNOWN = -2 };

static int binding_of(const Run *r, const Iron_Symbol *sym) {
    int frame = (int)arrlen(r->frames) - 1, end = (int)arrlen(r->bindings), env = -1, below;
    if (!sym->name) return OUTSIDE;
    for (;;) {
        const Binding *all = env < 0 ? r->bindings : r->envs[env].bindings;
        int first = env < 0 ? r->frames[frame].first : 0;
        for (int i = end - 1; i >= first; i--)
            if (all[i].decl == sym->decl_node && strcmp(all[i].name, sym->name) == 0) return env < 0 ? i : (env + 1) * IN_ENV + i;
        below = env < 0 ? r->frames[frame].below : r->envs[env].below;
        if (below < 0) return env < 0 && frame == 0 ? OUTSIDE : NOT_KNOWN;
        int at = -1, kept = -1;
        for (int i = 0; env < 0 && i < frame; i++)
            if (r->frames[i].id == below) at = i;
        for (ptrdiff_t i = 0; at < 0 && kept < 0 && i < arrlen(r->envs); i++)
            if (r->envs[i].id == below) kept = (int)i;
        if (at >= 0) {
            end = r->frames[at + 1].first;
            frame = at;
        } else if (kept >= 0) {
            env = kept;
            end = (int)arrlen(r->envs[env].bindings);
        } else {
            return NOT_KNOWN;
        }
    }
}

/* Keeps the bindings of the frame, for a lambda that is there after it. */
static void keep_frame(Run *r, int frame, bool start) {
    const Frame *f = &r->frames[frame];
    Env e = { .id = f->id, .below = f->below };
    int end = frame + 1 < (int)arrlen(r->frames) ? r->frames[frame + 1].first : (int)arrlen(r->bindings);
    for (int i = f->first; i < end; i++) {
        arrput(e.bindings, r->bindings[i]);
        if (r->ahead && r->bindings[i].is_place) {   /* (look_at: what is there now) */
            const Place p = r->bindings[i].place;
            const Slot *in = p.local || p.at < 0 ? NULL : slot_in(r, p.at, p.name);
            arrlast(e.bindings).v = p.at < 0 ? unknown(0) : p.local ? binding_at(r, p.at)->v : in ? in->v : unknown(0);
        }
        /* (the place of a `var` parameter may be a binding that is gone. Of a pointer that is
         * seen, but not by turns that start from here: still_lies) */
        if (arrlast(e.bindings).is_place && arrlast(e.bindings).place.local && (start || !arrlast(e.bindings).pointer)) arrlast(e.bindings).place.at = -1;
    }
    arrput(r->envs, e);
}

static bool is_global(const Iron_Node *d) {
    if (d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->is_global;
    return d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global;
}

/* A number that is the same in every run: literals, and other such `val`s. */
static bool constant(const Iron_Node *e, long long *n, int depth) {
    if (!e || depth > 16) return false;
    if (e->kind == IRON_NODE_INT_LIT) return iron_turn_literal(((const Iron_IntLit *)e)->value, n) && iron_turn_fits(type_of(e), *n);
    if (e->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        const Iron_ValDecl *v = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
        return v && v->binding_count == 0 && constant(v->init, n, depth + 1);
    }
    if (e->kind != IRON_NODE_BINARY) return false;
    const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
    long long x, y;
    if (!constant(b->left, &x, depth + 1) || !constant(b->right, &y, depth + 1)) return false;
    return iron_turn_calculated(b->op, x, y, type_of(e), n);
}

/* The object whose one slot "" is what a global, or a name from outside the
 * loop, holds. */
static int root_of(Run *r, const Iron_Symbol *sym, const Iron_Type *type) {
    const Iron_Node *d = sym->decl_node;
    for (ptrdiff_t i = 0; i < arrlen(r->objs); i++)
        if (r->objs[i].root == d && strcmp(r->objs[i].global_name, sym->name) == 0)
            return (int)i;
    int at = new_obj(r, false);
    Obj *o = &r->objs[at];
    o->shared = true;
    o->path = is_global(d) ? sym->name : joined(r, "outer ", sym->name);
    r->objs[at].root = d;
    o->global = is_global(d) ? d : NULL;
    o->outer = is_global(d) ? NULL : d;
    o->part = !is_global(d);
    o->global_name = sym->name;
    o->reach = made_there(d) || (is_global(d) && !orders(behind(type))) ? REACH_SURE : REACH_UNKNOWN;
    o->lost = !r->joint && arrlen(r->held) > 0 && !stays(r, at);
    o = &r->objs[at];
    if (r->others_ran && o->global && (d->kind != IRON_NODE_VAL_DECL || !is_scalar(type))) {
        o->lost = true;
        return at;
    }
    Val was;
    if (from_declared(r, at, "", type, &was)) {
        slot_add(r, at, "", was);
        return at;
    }
    /* A `val` keeps its length: a list that is one cannot grow. */
    const Iron_ValDecl *v = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    const Iron_Node *init = v && v->binding_count == 0 ? v->init : NULL;
    long long n;
    if (constant(init, &n, 0) && iron_turn_fits(type, n)) {
        arrput(o->slots, ((Slot){ "", number(n) }));
    } else if (init && init->kind == IRON_NODE_ARRAY_LIT && type && type->kind == IRON_TYPE_ARRAY) {
        Val list = shared_at(r, at, "", type);
        if (list.kind == V_OBJ) r->objs[list.obj].len = ((const Iron_ArrayLit *)init)->element_count;
        arrput(r->objs[at].slots, ((Slot){ "", list }));
    }
    return at;
}

/* ── What a global was declared with ─────────────────────────────────────── */

/* A global that nothing changes holds what its declaration put there, down
 * to the fields of the objects that were made for it. borrow_turn_facts.c
 * says what changes: for a turn on its own, nothing may; where the turns run
 * in one state, they may, since that is seen. */

typedef struct {
    Binding *bindings;
    Frame *frames;
    Assumed *assumed;
    Lock *held, *taken, *others;
    Deferred *defers;
    int turn, steps, depth, how, bound_at, held_before;
    Turns turns;
    int task_objs, oldest, own_from, readings;
    const Iron_Type *gives;
    bool gave, closures, left, tried;
    Apart apart;
    End *ends;
    Temp *temps;
    SlotName *redone;
    const Iron_Node *call, *callee;
    Val result, bound;
    Waiting *waiting;
    bool numbered;
    Binding *pending;
} TurnState;

/* The frame that has the loop, when `main` was run to it; else -1. */
static int loop_env(const Run *r) { return r->start.known ? r->start.env : -1; }

/* Puts the turn aside, for another one or for an initializer. */
static TurnState turn_aside(Run *r, int below) {
    TurnState t = { r->bindings, r->frames, r->assumed, r->held, r->taken, r->others, r->defers,
                    r->turn, r->steps, r->depth, r->how, r->bound_at, r->held_before, r->turns,
                    r->task_objs, r->oldest, r->own_from, r->readings, r->gives, r->gave, r->closures, r->left, r->tried,
                    r->apart, r->ends, r->temps, r->redone, r->call, r->callee, r->result, r->bound, r->waiting, r->numbered, r->pending };
    r->waiting = NULL;
    r->pending = NULL;
    r->ends = NULL;
    r->temps = NULL;
    r->redone = NULL;
    memset(&r->apart, 0, sizeof(r->apart));
    r->task_objs = r->own_from = r->readings = 0;
    r->bindings = NULL;
    r->frames = NULL;
    r->assumed = NULL, r->sifted = 0;
    r->held = r->taken = r->others = NULL;
    r->defers = NULL;
    r->steps = r->depth = r->how = r->held_before = 0;
    r->gives = NULL;
    r->gave = r->closures = r->left = r->tried = false;
    r->call = r->callee = NULL;
    r->turns = (Turns){ 0 };
    arrput(r->frames, ((Frame){ .first = 0, .depth = r->depth, .id = ++r->frame_ids, .below = below, .temps = (int)arrlen(r->temps) }));
    return t;
}

static void turn_back(Run *r, const TurnState *t) {
    arrfree(r->bindings);
    arrfree(r->frames);
    arrfree(r->assumed);
    r->sifted = 0;
    arrfree(r->held);
    arrfree(r->taken);
    arrfree(r->others);
    arrfree(r->defers);
    arrfree(r->ends);
    arrfree(r->temps);
    arrfree(r->redone);
    for (ptrdiff_t i = 0; i < arrlen(r->waiting); i++) free_waiting(&r->waiting[i]);
    arrfree(r->waiting);
    r->waiting = t->waiting;
    r->temps = t->temps;
    arrfree(r->pending);
    r->pending = t->pending;
    r->ends = t->ends, r->redone = t->redone, r->apart = t->apart;
    r->gives = t->gives, r->task_objs = t->task_objs, r->oldest = t->oldest, r->numbered = t->numbered, r->own_from = t->own_from, r->readings = t->readings;
    r->bindings = t->bindings, r->frames = t->frames, r->assumed = t->assumed, r->sifted = 0;
    r->held = t->held, r->taken = t->taken, r->others = t->others, r->defers = t->defers;
    r->turn = t->turn, r->steps = t->steps, r->depth = t->depth;
    r->how = t->how, r->bound_at = t->bound_at, r->held_before = t->held_before;
    r->turns = t->turns;
    r->gave = t->gave, r->closures = t->closures, r->left = t->left, r->tried = t->tried;
    r->call = t->call, r->callee = t->callee, r->result = t->result, r->bound = t->bound;
}

static void swap_objects(Run *r) {
    Obj *o = r->objs;
    r->objs = r->made;
    r->made = o;
    r->made_of = -1;
}

/* Names what the declaration made by the way that leads there from it, which
 * is one name for every turn, whichever way it comes. */
static void name_made(Run *r, Val v, const char *path, const Iron_Node *decl, const char *name) {
    if ((v.kind != V_REF && v.kind != V_OBJ && v.kind != V_LOCK && v.kind != V_SYNC) || r->made[v.obj].path) return;
    r->made[v.obj].path = path;
    if (is_global(decl)) r->made[v.obj].global = decl;
    else r->made[v.obj].outer = decl;
    r->made[v.obj].global_name = name;
    for (ptrdiff_t i = 0; i < arrlen(r->made[v.obj].slots); i++)
        name_made(r, r->made[v.obj].slots[i].v, path_of(r, &r->made[v.obj], r->made[v.obj].slots[i].name), decl, name);
}

/* The value that the declaration gave the name. */
static bool declared_of(Run *r, const Iron_Symbol *sym, Val *v) {
    const Iron_Node *d = sym->decl_node;
    for (ptrdiff_t i = 0; i < arrlen(r->declared); i++)
        if (r->declared[i].decl == d && strcmp(r->declared[i].name, sym->name) == 0) {
            *v = r->declared[i].v;
            return r->declared[i].known && !r->declared[i].busy;
        }
    if (!r->program || !iron_borrow_whole_program(r->program)) return false;
    const Iron_ValDecl *val = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    const Iron_Node *init = val ? (val->binding_count ? NULL : val->init)
                          : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init : NULL;
    ptrdiff_t at = arrlen(r->declared);
    arrput(r->declared, ((Declared){ .decl = d, .name = sym->name, .busy = true }));
    if (init && init->kind != IRON_NODE_LAMBDA) {
        TurnState turn = turn_aside(r, -1);
        bool outside = r->declaring == 0;
        int maker = r->maker;
        r->maker = (int)at;
        if (outside) swap_objects(r);
        r->declaring++;
        Val made = kept(r, init);
        (void)taken_up(r, made);
        consumed(r, init, 0, arrlen(r->temps));
        if (arrlen(r->temps)) (void)stop(r);
        bool known = !r->left && !r->closures && (made.kind != V_UNKNOWN || made.literal);
        r->declaring--;
        r->maker = maker;
        if (outside) swap_objects(r);
        if (!outside) swap_objects(r);
        if (known && (made.kind == V_LOCK || made.kind == V_SYNC) && !r->made[made.obj].path) r->made[made.obj].root = d;
        if (known) name_made(r, made, is_global(d) ? sym->name : joined(r, "outer ", sym->name), d, sym->name);
        if (!outside) swap_objects(r);
        r->total += r->steps / 8;
        turn_back(r, &turn);
        r->declared[at].known = known;
        r->declared[at].v = made;
    }
    r->declared[at].busy = false;
    *v = r->declared[at].v;
    return r->declared[at].known;
}

/* Did a declaration make an object that lay in the slot at first? */
static bool declared_there(Run *r, int obj, const char *name) {
    const Obj *o = &r->objs[obj];
    if (*name == '\0') {
        for (ptrdiff_t i = 0; o->root && i < arrlen(r->declared); i++)
            if (r->declared[i].decl == o->root && strcmp(r->declared[i].name, o->global_name) == 0)
                return r->declared[i].known && r->declared[i].v.kind >= V_REF && r->declared[i].v.kind != V_FUNC;
        return false;
    }
    if (o->from < 0 || r->declaring) return false;
    const Slot *s = r->made[o->from].slots;
    for (ptrdiff_t i = 0; i < arrlen(s); i++)
        if (strcmp(s[i].name, name) == 0) return s[i].v.kind >= V_REF && s[i].v.kind != V_FUNC;
    return false;
}

static const Iron_TurnFacts *facts_of(Run *r) {
    if (!r->facts_read) r->facts = iron_turn_facts(r->table, r->program, r->loop);
    r->facts_read = true;
    return r->facts;
}

static bool same_at_any_time(Run *r, int obj, const char *name, const Iron_Type *type) {
    if (!r->declaring || r->objs[obj].maker == r->maker) return true;
    if (*name == '\0' || *name == '#' || (*name != '[' && name[strlen(name) - 1] == ']')) return false;
    Iron_PlaceKind kind = *name == '[' ? IRON_PLACE_ELEMENT : IRON_PLACE_FIELD;
    const Iron_TurnFacts *f = facts_of(r);
    return !iron_turn_facts_changes(f, false, kind, NULL, name, type) && !iron_turn_facts_changes(f, true, kind, NULL, name, type);
}

static bool changes(Run *r, Iron_PlaceKind kind, const Iron_Node *decl, const char *name, const Iron_Type *type) {
    (void)facts_of(r);
    bool outside = iron_turn_facts_changes(r->facts, false, kind, decl, name, type);
    r->unsure |= outside;
    return (outside && !(r->trusts && r->facts)) ||
           (!r->joint && iron_turn_facts_changes(r->facts, true, kind, decl, name, type));
}

/* May what the lock, the atomic or the channel holds change? */
static bool lock_changes(Run *r, int obj) {
    const Obj *o = &r->objs[obj];
    const Iron_Node *root = o->from >= 0 ? o->root : NULL;
    r->set_by_hand |= o->by_hand && iron_turn_facts_changes(facts_of(r), false, IRON_PLACE_SYNC, root, o->global_name, NULL);
    return changes(r, IRON_PLACE_SYNC, root, o->global_name, NULL);
}

/* May the slot get another value? */
static bool slot_changes(Run *r, int obj, const char *name, const Iron_Type *type) {
    const Obj *o = &r->objs[obj];
    if (*name == '\0')
        return !o->root || (o->root->kind != IRON_NODE_VAL_DECL && changes(r, IRON_PLACE_BINDING, o->root, o->global_name, NULL));
    if (*name == '#') return lock_changes(r, obj);
    if (*name == '[') return changes(r, IRON_PLACE_ELEMENT, NULL, NULL, type);
    return name[strlen(name) - 1] == ']' || changes(r, IRON_PLACE_FIELD, NULL, name, NULL);
}

/* May what is there before the loop be something else than it was declared as? */
static bool changed_before(Run *r, int obj, const char *name, const Iron_Type *type) {
    const Obj *o = &r->objs[obj];
    if (*name == '\0') return o->root && o->root->kind != IRON_NODE_VAL_DECL && iron_turn_facts_changes(facts_of(r), false, IRON_PLACE_BINDING, o->root, o->global_name, NULL);
    if (*name == '[') return iron_turn_facts_changes(facts_of(r), false, IRON_PLACE_ELEMENT, NULL, NULL, type);
    return *name != '#' && name[strlen(name) - 1] != ']' && iron_turn_facts_changes(facts_of(r), false, IRON_PLACE_FIELD, NULL, name, NULL);
}

/* What a slot of a shared object was declared with, when it still holds that.
 * An object is the shared one that stands for it, whatever way leads there. */
static bool from_declared(Run *r, int obj, const char *name, const Iron_Type *type, Val *v) {
    const Obj of = r->objs[obj];
    if (!type || r->declaring) return false;
    if (*name == '\0') {
        if (!of.root) return false;
        Iron_Symbol sym;
        memset(&sym, 0, sizeof(sym));
        sym.decl_node = (Iron_Node *)of.root;
        sym.name = of.global_name;
        if (!declared_of(r, &sym, v)) return false;
    } else {
        if (of.from < 0) return false;
        swap_objects(r);
        const Slot *s = slot_in(r, of.from, name);
        bool known = s && !r->objs[of.from].lost;
        if (known) *v = s->v;
        swap_objects(r);
        if (!known) return false;
    }
    if (slot_changes(r, obj, name, type)) return false;
    if (v->kind == V_INT || v->kind == V_BOOL || v->kind == V_NULL) return true;
    if (v->kind == V_UNKNOWN) return v->literal;
    if (v->kind == V_FUNC) return v->func && v->func->kind == IRON_NODE_FUNC_DECL;
    if (v->kind == V_GUARD) return false;
    if (v->kind == V_SYNC && !r->joint) return false;
    int made = v->obj;
    while (arrlen(r->twins) <= made) arrput(r->twins, -1);
    if (r->twins[made] < 0) {
        ValKind kind = v->kind;
        Val now = shared_at(r, obj, name, type);
        if (now.kind != kind) return false;
        const Obj was = r->made[made];
        Obj *o = &r->objs[now.obj];
        bool handle = kind == V_REF || bare(type)->kind == IRON_TYPE_RC;
        o->from = made;
        o->path = was.path;
        o->global = was.global;
        o->outer = was.outer;
        o->global_name = was.global_name;
        if (kind == V_LOCK || kind == V_SYNC) o->root = was.root;
        o->reach = handle || kind == V_SYNC || (kind == V_LOCK && of.reach == REACH_UNKNOWN) ? REACH_OWN : of.reach;
        o->type = was.type;
        o->variant = was.variant;
        o->room = was.room;
        if (kind == V_SYNC && was.room) {
            if (lock_changes(r, now.obj)) o->room = 0;
            else o->len = was.len;
        }
        r->objs[now.obj].whole = was.whole && !was.lost && arrlen(was.slots) == 0;
        if (was.list && !was.lost && was.len >= 0) {
            const Iron_Type *t = behind(type);
            bool grows = t && t->kind == IRON_TYPE_ARRAY && !(of.root && of.root->kind == IRON_NODE_VAL_DECL) && changes(r, IRON_PLACE_LENGTH, NULL, NULL, t->array.elem);
            r->objs[now.obj].len = !grows || r->objs[now.obj].fixed ? was.len : -1;
        }
        written_before(r, now.obj);
        r->twins[made] = now.obj;
    }
    v->obj = r->twins[made];
    v->may_be_null = false;
    v->key = name_of(2, hash_str(0x70617468, r->objs[v->obj].path) | 1, 1);
    return true;
}

/* Was the slot changed through another handle, which may lead to the object? */
static bool stale(const Run *r, int obj, const char *name) {
    const Obj *o = &r->objs[obj];
    for (ptrdiff_t i = 0; i < arrlen(r->stores); i++) {
        if (r->stores[i].obj == obj || (strcmp(r->stores[i].name, name) != 0 && !(*name == '[' && strcmp(r->stores[i].name, ANY_ELEMENT) == 0))) continue;
        const Obj *w = &r->objs[r->stores[i].obj];
        if (strcmp(w->path, o->path) != 0 && w->reach != REACH_SURE && o->reach != REACH_SURE &&
            (w->reach != REACH_OWN || o->reach != REACH_OWN))
            return true;
    }
    return false;
}

/* ── Places ──────────────────────────────────────────────────────────────── */

/* A value given to something that keeps it. */
static Val given(Run *r, const Iron_Node *e) {
    ptrdiff_t temps = arrlen(r->temps);
    Val v = eval(r, e);
    if (is_new(e) || (arrlen(r->temps) > temps && temp_of(r, v) >= temps)) return v;
    copy_kept(r, e, v);
    return copied(r, v, false);
}

static const char *field_name(Run *r, const char *field) {
    if (*field < '0' || *field > '9') return field;
    return element_name(r, atoi(field));   /* a part of a tuple */
}

static bool looked_up(const Iron_Node *e);
static Val read_pointer(Run *r, const Iron_Node *e);

/* The place `e` names; false when it is not followed (the turn is left). */
static bool place_in(Run *r, const Iron_Node *e, Place *p, Use part) {
    e = without_address(e);
    if (!e || r->left) return false;
    if (e->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        if (sym && sym->decl_node && sym->name && sym->sym_kind != IRON_SYM_TYPE && sym->sym_kind != IRON_SYM_FUNCTION) {
            int b = is_global(sym->decl_node) ? OUTSIDE : binding_of(r, sym);
            if (b < 0 && r->declaring) {
                (void)stop(r);
                return false;
            }
            if (b >= 0) {
                *p = binding_at(r, b)->is_place ? binding_at(r, b)->place : (Place){ .local = true, .at = b };
                if (p->at < 0 || binding_at(r, b)->pointer) (void)stop(r);   /* (a pointer is no name for what it leads to: pointer_to) */
                return !r->left;
            }
            if (b == NOT_KNOWN && !is_global(sym->decl_node)) {
                (void)stop(r);
                return false;
            }
            *p = (Place){ .at = root_of(r, sym, type_of(e)), .name = "" };
            return true;
        }
    } else if (e->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)e)->field) {
        const Iron_FieldAccess *f = (const Iron_FieldAccess *)e;
        Val in = is_pointer(type_of(f->object)) ? read_pointer(r, f->object) : eval_as(r, f->object, part);
        if (!r->left && (in.kind == V_REF || in.kind == V_OBJ)) {
            *p = (Place){ .at = in.obj, .name = field_name(r, f->field) };
            return true;
        }
    } else if (e->kind == IRON_NODE_INDEX) {
        const Iron_IndexExpr *x = (const Iron_IndexExpr *)e;
        Val in = eval_as(r, x->object, part), at = eval(r, x->index);
        if (in.kind == V_VIEW && !(in.as_given && at.kind != V_INT)) {
            if (r->left || at.kind != V_INT || at.n < 0 || at.n >= in.count) {
                (void)stop(r);
                return false;
            }
            *p = (Place){ .at = in.obj, .name = element_name(r, in.n + at.n) };
            return true;
        }
        const char *name = r->left || (in.kind != V_REF && in.kind != V_OBJ && in.kind != V_VIEW) ? NULL : element_of(r, at);
        if (name) {
            const Obj *o = &r->objs[in.obj];
            bool out = at.kind == V_INT && (at.n < 0 || (o->len >= 0 && at.n >= o->len));
            if (!out && o->list && (at.kind == V_INT || o->shared)) {
                if (at.kind == V_INT && o->len < 0) asks_for(r, in.obj, name);
                *p = (Place){ .at = in.obj, .name = name };
                return true;
            }
        }
    }
    (void)stop(r);
    return false;
}
static bool place_of(Run *r, const Iron_Node *e, Place *p) {
    return place_in(r, e, p, USE_PART);
}

static Val read_place(Run *r, Place p, const Iron_Type *type) {
    return p.local ? binding_at(r, p.at)->v : slot_get(r, p.at, p.name, type);
}

/* `b` was given the object `old`, or a place in it. It has `v` now; where that is no
 * object that is known, what it has is not known. */
static void now_there(Run *r, Binding *b, int old, Val v) {
    if (b->is_place ? b->place.local || b->place.at != old : b->v.kind != V_OBJ || b->v.obj != old) return;
    if (v.kind != V_OBJ) {
        arrsetlen(r->objs[old].slots, 0);
        r->objs[old].entries = NULL;
        r->objs[old].many = NULL;
        r->objs[old].lost = true;
    } else if (b->is_place) {
        b->place.at = v.obj;
    } else {
        b->v.obj = v.obj;
        r->objs[v.obj].in_call = true;
    }
}

/* The same for a pointer that lies somewhere. */
static void pointer_now_there(Run *r, int pointer, int old, Val v) {
    Obj *o = &r->objs[pointer];
    if (!o->points || o->place.local || o->place.at != old) return;
    if (v.kind == V_OBJ) o->place.at = v.obj;
    else o->place.at = -1;
}

/* A call that was given the object where it lies (a `nocopy` one, or what a
 * method that may change it is called on), or a place in it (a `var` parameter),
 * has what is put there now, and not what was there. Every other call has a copy,
 * which is an object of its own. (A list that can grow is not replaced while a
 * call has a place in it: that stops the program.) */
static void lies_there(Run *r, int old, Val v, int depth) {
    if ((r->objs[old].list && !r->objs[old].fixed) || (v.kind == V_OBJ && v.obj == old) || depth > 16) return;
    Val *in = NULL;
    const char **names = NULL;
    for (ptrdiff_t i = 0; i < arrlen(r->objs[old].slots); i++)
        if (r->objs[old].slots[i].v.kind == V_OBJ) {
            arrput(in, r->objs[old].slots[i].v);
            arrput(names, r->objs[old].slots[i].name);
        }
    for (ptrdiff_t i = 0; i < arrlen(r->pending); i++) now_there(r, &r->pending[i], old, v);
    for (ptrdiff_t i = 0; i < arrlen(r->bindings); i++) {
        Binding *b = &r->bindings[i];
        if (b->decl && (b->pointer || b->decl->kind == IRON_NODE_PARAM || b->decl->kind == IRON_NODE_METHOD_DECL)) now_there(r, b, old, v);
    }
    for (int i = 0; r->points && i < (int)arrlen(r->objs); i++) pointer_now_there(r, i, old, v);
    for (ptrdiff_t i = 0; i < arrlen(in); i++) {
        const Slot *now = v.kind == V_OBJ ? slot_in(r, v.obj, names[i]) : NULL;
        lies_there(r, in[i].obj, now ? now->v : unknown(0), depth + 1);
    }
    arrfree(in);
    arrfree(names);
}

/* ── Checked pointers ────────────────────────────────────────────────────── */

/* A pointer leads to a place, and who reads through it finds what lies there
 * then. So one that has a name is a name of that place, as a `var` parameter
 * is (#4354): a parameter, and a `val` that is given the address of a
 * variable or of a field. Where it goes otherwise (returned, in a field, a
 * list, a `var`) it is a value, V_POINTER, whose object says the same (#4364).
 * It may be there longer than what it leads to: the program stops when it
 * reads through such a one, and the turn is left. */

/* One that leads to a part of a value says where the value is, and which
 * part: another value that is put there has its own. */
static bool part_of(Run *r, Binding *to, const Iron_Type *of, const char *name) {
    Part *part = iron_arena_alloc(r->arena, sizeof(*part), _Alignof(Part));
    if (!part) (void)stop(r);
    else *part = (Part){ to->part, of, name }, to->part = part;
    return !r->left;
}

/* Where the value is now that `part` leads to. */
static bool part_now(Run *r, const Binding *b, const Part *part, Place *p) {
    if (!part) {
        *p = b->place;
        return p->at >= 0;
    }
    if (!part_now(r, b, part->from, p)) return false;
    const Val in = read_place(r, *p, part->of);
    *p = (Place){ .at = in.obj, .name = part->name };
    return !r->left && in.kind == V_OBJ;
}

/* `to` leads where `of` does. */
static void leads_as(Binding *to, const Binding *of) {
    to->pointer = true;
    to->v = of->v;
    to->is_place = of->is_place;
    to->place = of->place;
    to->part = of->part;
    to->own_copy = of->own_copy;
    to->place_born = of->place_born;
}

/* Is the name that the pointer leads to still there, and the same one? */
static bool still_lies(Run *r, const Binding *b) {
    bool runs = !b->own_copy;
    for (ptrdiff_t i = arrlen(r->frames) - 1; !runs && i >= 0; i--) runs = r->frames[i].id == b->own_copy;
    const int at = b->place.at, env = at / IN_ENV - 1;
    if (!runs || at < 0) return false;
    if (!b->place.local) return true;
    if (at < IN_ENV ? at >= arrlen(r->bindings) : env >= arrlen(r->envs) || at % IN_ENV >= arrlen(r->envs[env].bindings)) return false;
    const Binding *in = binding_at(r, at);
    return in->born == b->place_born && !in->gone;
}

/* The pointer as a value, to be kept somewhere. */
static Val pointer_value(Run *r, const Binding *b) {
    if (!b->is_place) return b->v;
    if (r->declaring) return stop(r);
    const int at = new_obj(r, false);
    Obj *o = &r->objs[at];
    o->points = r->points = true;
    o->place = b->place;
    o->to_part = b->part;
    o->own_copy = b->own_copy;
    o->place_born = b->place_born;
    return (Val){ .kind = V_POINTER, .obj = at };
}

/* `to` is the pointer `v`; false when that is not known (the turn is left). */
static bool pointer_from(Run *r, Val v, Binding *to) {
    to->pointer = true;
    to->v = v;
    if (r->left || (v.kind != V_POINTER && v.kind != V_NULL)) {
        (void)stop(r);
        return false;
    }
    if (v.kind == V_NULL) return true;
    const Obj *o = &r->objs[v.obj];
    leads_as(to, &(Binding){ .v = unknown(0), .is_place = true, .place = o->place, .part = o->to_part, .own_copy = o->own_copy, .place_born = o->place_born });
    return true;
}

/* `self` of an object that a handle leads to: what it has stays there, whichever
 * object the handle has later. */
static bool is_behind_handle(Run *r, const Iron_Node *e) {
    e = without_address(e);
    const int at = is_self(e) ? binding_of(r, ((const Iron_Ident *)e)->resolved_sym) : NOT_KNOWN;
    return at >= 0 && !binding_at(r, at)->is_place && binding_at(r, at)->v.kind == V_REF;   /* (a method that may not change it has a copy) */
}

/* `self` of a method that may change it, and a parameter of a `nocopy` type, have
 * the object that lies in a place of the caller. A pointer to it, or to a part,
 * leads there, and may be there when the method is done (`return self.c`). An
 * object that is a value lies in one place only; a copy, and a value with no name,
 * lies in none, and the pointer ends with the method. */
static void leads_to_owner(Run *r, Binding *to) {
    const Binding *own = to->place.local && !to->own_copy && to->place.at < IN_ENV ? &r->bindings[to->place.at] : NULL;
    if (!own || !own->decl || own->is_place || own->pointer || (own->decl->kind != IRON_NODE_METHOD_DECL && own->decl->kind != IRON_NODE_PARAM) || own->v.kind != V_OBJ) return;
    const int obj = own->v.obj;
    int found = 0;
    Place p = { .at = -1 };
    for (int i = 0; i < to->place.at; i++) {
        const Binding *b = &r->bindings[i];
        if (b->is_place || b->gone || !b->decl || (b->decl->kind != IRON_NODE_VAL_DECL && b->decl->kind != IRON_NODE_VAR_DECL) || b->v.kind != V_OBJ || b->v.obj != obj) continue;
        found++;
        p = (Place){ .local = true, .at = i };
    }
    for (int i = 0; i < (int)arrlen(r->objs); i++)
        for (ptrdiff_t k = 0; k < arrlen(r->objs[i].slots); k++) {
            const Slot *in = &r->objs[i].slots[k];
            if (in->v.kind != V_OBJ || in->v.obj != obj) continue;
            found++;
            p = (Place){ .at = i, .name = in->name };
        }
    r->steps += (int)arrlen(r->objs) / 16;
    if (found == 1) to->place = p;
}

/* The pointer that `e` gives: what it says of a name for it. False: where it
 * leads is not followed (the turn is left). */
static bool pointer_to(Run *r, const Iron_Node *e, Binding *to) {
    e = without_address(e);
    to->pointer = true;
    to->v = unknown(0);
    if (r->left || !e) {
        (void)stop(r);
        return false;
    }
    if (e->kind == IRON_NODE_NULL_LIT) {
        to->v = (Val){ .kind = V_NULL };
        return true;
    }
    if (is_pointer(type_of(e))) {
        const Iron_Symbol *sym = e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
        const int at = sym && sym->decl_node && sym->name && !is_global(sym->decl_node) ? binding_of(r, sym) : NOT_KNOWN;
        const Binding *of = at >= 0 ? binding_at(r, at) : NULL;
        if (!of || !of->pointer) return pointer_from(r, sym && (!of || of->is_place) ? unknown(0) : of ? of->v : eval(r, e), to);
        if (of->is_place && of->place.at < 0) {
            (void)stop(r);
            return false;
        }
        leads_as(to, of);
        return true;
    }
    const Iron_FieldAccess *f = e->kind == IRON_NODE_FIELD_ACCESS ? (const Iron_FieldAccess *)e : NULL;
    const Iron_Type *in = f && f->field && f->object && !named_type(f->object) ? bare(pointed(type_of(f->object))) : NULL;
    if (in && (in->kind == IRON_TYPE_OBJECT || in->kind == IRON_TYPE_TUPLE) && !is_behind_handle(r, f->object))
        return pointer_to(r, f->object, to) && to->is_place && part_of(r, to, in, field_name(r, f->field));
    to->is_place = place_of(r, e, &to->place);
    const Iron_Node *list = e->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)e)->object : NULL;
    if (to->is_place && list && looked_up(list) && bare(type_of(list)) && bare(type_of(list))->kind == IRON_TYPE_ARRAY) {
        /* (another list may be put where this one is) */
        const char *name = to->place.name;
        return pointer_to(r, list, to) && to->is_place && part_of(r, to, type_of(list), name);
    }
    /* (and it is not seen that one is put where another way leads to it) */
    if (to->is_place && !to->place.local) r->objs[to->place.at].in_call = true;
    /* A lambda and a task have a `val` and a parameter of the function around them as their own,
     * but for a `nocopy` one, which they borrow. */
    const Iron_Symbol *name = e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    if (to->is_place && name && name->decl_node && !is_global(name->decl_node) && name->decl_node->kind != IRON_NODE_VAR_DECL && !iron_type_nocopy_part(type_of(e))) {
        const int at = binding_of(r, name);
        to->own_copy = at >= IN_ENV || at < arrlast(r->frames).first ? arrlast(r->frames).id : 0;
    }
    if (to->is_place) leads_to_owner(r, to);
    if (to->is_place && to->place.local) to->place_born = binding_at(r, to->place.at)->born;
    return to->is_place;
}

/* The place that the pointer leads to now. */
static bool place_behind(Run *r, const Binding *b, Place *p) {
    if (b->is_place && still_lies(r, b) && part_now(r, b, b->part, p)) return true;
    (void)stop(r);
    return false;
}

/* What lies where the pointer leads. */
static Val read_pointer(Run *r, const Iron_Node *e) {
    Binding b = { .decl = NULL };
    const Iron_Type *t = pointed(type_of(e));
    Place p;
    if (!pointer_to(r, e, &b) || !place_behind(r, &b, &p)) return stop(r);
    place_read(r, p, t);
    Val v = read_place(r, p, t);
    if (v.kind == V_NULL) return stop(r);   /* (the value of an optional is gone, and the program stops) */
    v.may_be_null = false;
    return v;
}

static bool same_part(const Part *a, const Part *b) {
    for (; a && b; a = a->from, b = b->from)
        if (strcmp(a->name, b->name) != 0) return false;
    return a == b;
}

/* Does the name have a place of its own? That of `self` and that of a
 * parameter may be the one the caller has. */
static bool has_own_place(Run *r, Place p) {
    const Iron_Node *d = p.local ? binding_at(r, p.at)->decl : NULL;
    return d && (d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_VAR_DECL);
}

/* Do two pointers lead to one place, where one of the names may be that of a
 * place of the caller? A value that lies in a place is one object, which `self`
 * of a method that may change it and a parameter of a `nocopy` type have as well;
 * a parameter of another type and `self` of a `readonly` method have a copy,
 * which is an object of its own. 1, 0; -1: that is not told. */
static int one_place(Run *r, const Binding *x, const Binding *y) {
    const Binding *const both[2] = { x, y };
    Place p[2];
    Val v[2];
    for (int i = 0; i < 2; i++) {
        const Iron_Node *d = both[i]->place.local ? binding_at(r, both[i]->place.at)->decl : NULL;
        if (both[i]->place.local && (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL && d->kind != IRON_NODE_PARAM && d->kind != IRON_NODE_METHOD_DECL))) return -1;
        if (!place_behind(r, both[i], &p[i])) return -1;
        if (!p[i].local && (r->objs[p[i].at].shared || r->objs[p[i].at].either || r->objs[p[i].at].lost)) return -1;
        v[i] = p[i].local ? binding_at(r, p[i].at)->v : slot_get(r, p[i].at, p[i].name, NULL);
        if (r->left || (v[i].kind == V_OBJ && (r->objs[v[i].obj].shared || r->objs[v[i].obj].either))) return -1;
    }
    if (v[0].kind == V_OBJ && v[1].kind == V_OBJ) return v[0].obj == v[1].obj;
    return p[0].local || p[1].local ? -1 : p[0].at == p[1].at && strcmp(p[0].name, p[1].name) == 0;
}

/* Has who captured the value that the part is of (NULL: one of the type `t`) a copy of it? */
static bool is_copied(const Part *part, const Iron_Type *t) {
    while (part) t = part->of, part = part->from;
    t = bare(t);
    return t && (t->kind != IRON_TYPE_ARRAY || t->array.size >= 0) && !iron_type_holds_interface(t) && !iron_type_nocopy_part(t);
}

/* `p == null`, `p == q`: where they lead is compared, and not what is there. */
static Val compare_pointers(Run *r, const Iron_BinaryExpr *b) {
    Binding x = { .decl = NULL }, y = { .decl = NULL };
    if (!pointer_to(r, b->left, &x) || !pointer_to(r, b->right, &y)) return stop(r);
    bool same = x.is_place == y.is_place;
    if (x.is_place && y.is_place) {
        if (!still_lies(r, &x) || !still_lies(r, &y)) return stop(r);
        if (x.own_copy != y.own_copy) {   /* the value, and the copy that a lambda or a task has of one */
            const Binding *own = x.own_copy ? &x : &y;
            if ((x.own_copy && y.own_copy) || !is_copied(own->part, pointed(type_of(x.own_copy ? b->left : b->right)))) return stop(r);
            return truth_of(b->op != (Iron_OpKind)IRON_TOK_EQUALS);
        }
        const Place a = x.place, c = y.place;
        const bool one = a.local == c.local && a.at == c.at && (a.local || strcmp(a.name, c.name) == 0);
        same = one && same_part(x.part, y.part);
        if (!one && !(has_own_place(r, a) && has_own_place(r, c))) {
            const int is = one_place(r, &x, &y);
            if (is < 0) return stop(r);
            same = is;
        }
    }
    return truth_of(same == (b->op == (Iron_OpKind)IRON_TOK_EQUALS));
}

/* Another value is put where the object lies, and in it what it held by
 * value. Who was lent it, or has a view of it, may read either. */
static void replaced(Run *r, int obj, int depth) {
    for (ptrdiff_t i = 0; depth < 8 && i < arrlen(r->objs[obj].slots); i++)
        if (r->objs[obj].slots[i].v.kind == V_OBJ) replaced(r, r->objs[obj].slots[i].v.obj, depth + 1);
    if (r->objs[obj].in_call) {
        arrsetlen(r->objs[obj].slots, 0);
        r->objs[obj].entries = NULL;
        r->objs[obj].lost = true;
    }
    seen_by_calls(r, obj, NULL);
}

typedef struct { const Iron_Node *of; bool read; } ReadName;

static bool read_name_visit(Iron_Visitor *v, Iron_Node *n) {
    ReadName *s = v->ctx;
    const Iron_AssignStmt *a = n->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)n : NULL;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    const Iron_Node *to = a ? a->target : NULL;
    const Iron_Symbol *set = to && to->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)to)->resolved_sym : NULL;
    s->read |= n->kind == IRON_NODE_IDENT && (sym ? sym->decl_node == s->of : strcmp(((const Iron_Ident *)n)->name, ((const Iron_VarDecl *)s->of)->name) == 0);
    if (s->read || !set || set->decl_node != s->of) return !s->read;
    Iron_Visitor in = { s, read_name_visit, NULL };
    iron_ast_walk(a->value, &in);
    return false;
}

/* `tries += 1`, and nothing else names `tries`: what it is makes no difference. */
static bool is_unread(Run *r, const Iron_Node *d) {
    if (!d || d->kind != IRON_NODE_VAR_DECL || is_global(d)) return false;
    for (ptrdiff_t i = 0; i < arrlen(r->unread); i++)
        if (r->unread[i].decl == d) return !r->unread[i].changes;
    const Iron_Node *home = home_of(r, d);
    ReadName s = { d, home == NULL };
    Iron_Visitor in = { &s, read_name_visit, NULL };
    if (home) iron_ast_walk((Iron_Node *)home, &in);
    arrput(r->unread, ((Used){ .decl = d, .changes = s.read }));
    return !s.read;
}

/* A name of the turn has another value. */
static void number_set(Run *r, int at, const Iron_Type *type) {
    const bool own = at < IN_ENV && is_scalar(type) && pauses_done(r) >= 0;
    if (!own) r->oldest = CHANGED;
    else if (!r->numbered) r->numbered = !is_unread(r, r->bindings[at].decl);
}

static void write_place(Run *r, Place p, Val v, const Iron_Type *type) {
    if (p.local && arrlen(r->waiting) && !r->left) name_changes(r, p.at);
    if (r->left) return;
    const Slot *slot = p.local ? NULL : slot_in(r, p.at, p.name);
    bool first = !slot;
    Val old = p.local ? binding_at(r, p.at)->v : slot ? slot->v : unknown(0);
    if (old.kind == V_OBJ && !(v.kind == V_OBJ && v.obj == old.obj)) {
        lies_there(r, old.obj, v, 0);
        replaced(r, old.obj, 0);
    }
    if (p.local) {
        if (r->apart.on && (p.at >= IN_ENV || p.at < r->apart.bindings)) {
            if (old.kind == V_UNKNOWN && !old.key && !old.literal && v.kind <= V_BOOL) return;   /* (carry_visit) */
            r->apart.clash = true;
            (void)stop(r);
            return;
        }
        /* (a name that the round of a loop declared is gone when it is done: #4251) */
        if (!same_value(old, v) && !(r->round_names && p.at < IN_ENV && (p.at + 1 >= r->round_names || r->bindings[p.at].born > r->round_born)))
            number_set(r, p.at, type);
        /* (one that the task, or what it calls, declared is its own) */
        const bool own = p.at < IN_ENV && p.at >= arrlast(r->frames).first;
        if (r->task_objs && !own && (v.kind > V_BOOL || old.kind > V_BOOL)) {
            (void)stop(r);
            return;
        }
        binding_at(r, p.at)->v = v;
    } else {
        wrote(r, p.at, p.name);
        slot_put(r, p.at, p.name, v);
        if (r->left) return;
    }
    if (!runs_blocks(r, type)) return;
    (void)taken_up(r, v);
    if (old.kind == V_FUNC && !old.count) old = (Val){ .kind = V_NULL };
    if (p.local) {
        bool ends = false;
        for (ptrdiff_t i = 0; i < arrlen(r->ends); i++) ends |= r->ends[i].at == p.at;
        if (!ends && (old.kind != V_NULL || (v.kind != V_NULL && (v.kind != V_FUNC || v.count)))) (void)stop(r);
    } else {
        const Obj *o = &r->objs[p.at];
        /* The first value of a field, in an `init`: it ends with the object. */
        if (first && !o->shared && !o->lost && !o->list && o->base < 0) return;
        if (o->shared && (old.kind != V_NULL || first)) (void)stop(r);
    }
    /* What was there ends here, with the new value in its place. */
    ends_now(r, r->doing, old, type);
}

/* Is it calculated from names and numbers alone? */
static bool is_plain(const Iron_Node *e, int depth) {
    if (!e || depth > 8) return false;
    if (e->kind == IRON_NODE_INT_LIT || e->kind == IRON_NODE_BOOL_LIT || e->kind == IRON_NODE_IDENT) return true;
    if (e->kind == IRON_NODE_UNARY) return is_plain(((const Iron_UnaryExpr *)e)->operand, depth + 1);
    const Iron_BinaryExpr *b = e->kind == IRON_NODE_BINARY ? (const Iron_BinaryExpr *)e : NULL;
    return b && is_plain(b->left, depth + 1) && is_plain(b->right, depth + 1);
}

/* ── Expressions ─────────────────────────────────────────────────────────── */

/* The name of the value, as a part of that of another. */
static uint64_t key_of(const Run *r, Val v) {
    switch (v.kind) {
        case V_INT:  return key_of_number(v.n);
        case V_BOOL: return name_of(5, 1, (uint64_t)v.n + 1);
        case V_NULL: return 6;
        case V_UNKNOWN: return v.drawn ? 0 : v.negated ? name_of(7, v.key, 1) : v.key;
        case V_REF: case V_OBJ:
            return r->objs[v.obj].shared ? name_of(8, hash_str(9, r->objs[v.obj].path) | 1, 1) : 0;
        case V_FUNC: case V_LOCK: case V_GUARD: case V_SYNC: case V_POINTER: case V_VIEW: return 0;
    }
    return 0;
}

/* The same for what is only calculated further, or asked. What a clock said is
 * another number in each turn, so it names no element and no key: that two turns
 * use the same one is not known. But that both find it even may be. */
static uint64_t asked_key(const Run *r, Val v) {
    v.drawn = false;
    return key_of(r, v);
}

static Val negated(Val v) {
    if (v.kind == V_BOOL) v.n = !v.n;
    else v.negated = !v.negated;
    return v;
}

/* The name of `a op b`. */
static uint64_t key_of_sum(Run *r, int op, Val a, Val b, const Iron_Type *type) {
    const uint64_t x = asked_key(r, a), y = asked_key(r, b), key = name_of(100 + (uint64_t)op, x, y);
    const Val both[2] = { a, b };
    for (int i = 0; key && i < 2; i++) term_known(r, both[i]);
    if (key && is_string(type) && op == IRON_TOK_PLUS) term_call(r, key, IRON_CALL_TEXT, x, y, 0, &TEXT_TYPE);
    else if (key) term_sum(r, key, op, x, y, type);
    return key;
}

/* `Time.now_ms() < 0` and `t % 3 == 4` are never so, whatever the clock says (#4284). 1: it is
 * so, 0: it is not, -1: that is not told. */
static int within_bounds(int op, Val a, Val b) {
    const bool swap = a.kind == V_INT;
    const Val of = swap ? b : a, c = swap ? a : b;
    if (c.kind != V_INT || of.kind != V_UNKNOWN || !of.natural) return -1;
    const bool under = c.n < 0, over = of.below && c.n >= of.below;
    if (op == IRON_TOK_EQUALS) return under || over ? 0 : -1;
    if (op != IRON_TOK_LESS) return -1;
    if (swap) return under ? 1 : of.below && c.n >= of.below - 1 ? 0 : -1;
    return c.n <= 0 ? 0 : over ? 1 : -1;
}

static Val compute_of(Run *r, int op, Val a, Val b, const Iron_Type *type);

static Val compute(Run *r, int op, Val a, Val b, const Iron_Type *type) {
    const int is = within_bounds(op, a, b);
    if (is >= 0) return truth_of(is);
    Val v = compute_of(r, op, a, b, type);
    if (v.kind != V_UNKNOWN || a.kind != V_UNKNOWN || !a.natural || b.kind != V_INT || !type || type->kind != IRON_TYPE_INT) return v;
    const long long by = b.n < 0 && b.n != LLONG_MIN ? -b.n : b.n;   /* (the rest has the sign of `a`) */
    if (op == IRON_TOK_PERCENT && by > 0) v.natural = true, v.below = a.below && a.below < by ? a.below : by;
    if (op == IRON_TOK_SLASH && b.n > 0) v.natural = true, v.below = a.below ? (a.below - 1) / b.n + 1 : 0;
    return v;
}

static Val compute_of(Run *r, int op, Val a, Val b, const Iron_Type *type) {
    if (op == IRON_TOK_NOT_EQUALS) return negated(compute(r, IRON_TOK_EQUALS, a, b, type));
    if (op == IRON_TOK_GREATER) return compute(r, IRON_TOK_LESS, b, a, type);
    if (op == IRON_TOK_GREATER_EQ) return negated(compute(r, IRON_TOK_LESS, a, b, type));
    if (op == IRON_TOK_LESS_EQ) return negated(compute(r, IRON_TOK_LESS, b, a, type));
    if (op == IRON_TOK_EQUALS && (a.kind == V_NULL || b.kind == V_NULL))
        return truth_of(!is_there(r, a.kind == V_NULL ? b : a));
    if (op == IRON_TOK_EQUALS && a.kind == V_BOOL && b.kind == V_BOOL) return truth_of(a.n == b.n);
    if (op == IRON_TOK_EQUALS && a.kind == V_BOOL && b.kind == V_UNKNOWN) return a.n ? b : negated(b);
    if (op == IRON_TOK_EQUALS && b.kind == V_BOOL && a.kind == V_UNKNOWN) return b.n ? a : negated(a);
    if (a.kind == V_INT && b.kind == V_INT) {
        switch (op) {
            case IRON_TOK_EQUALS: return truth_of(a.n == b.n);
            case IRON_TOK_LESS:   return truth_of(a.n < b.n);
            default: break;
        }
        long long n;
        if (iron_turn_calculated(op, a.n, b.n, type, &n)) return number(n);
        if ((op == IRON_TOK_SLASH || op == IRON_TOK_PERCENT) && b.n == 0) return stop(r);
    }
    if (a.kind == V_REF || b.kind == V_REF || a.kind == V_OBJ || b.kind == V_OBJ || a.kind == V_VIEW || b.kind == V_VIEW)
        return unknown(0);
    if (op == IRON_TOK_PLUS && a.literal && b.literal) {
        const char *x = text_of(r, a, NULL, NULL, 0), *y = text_of(r, b, NULL, NULL, 0);
        if (x && y) return written(r, joined(r, x, y), strlen(x) + strlen(y));
    }
    /* (`literal`: it is the same number as a Float32, so nothing was rounded until here) */
    double is;
    if (a.real && b.real && iron_turn_calculated_real(op, real_of(a), real_of(b), type, &is)) {
        /* (what two that are nearly the same leave is no better known than their last digits) */
        const bool rough = a.rough || b.rough, lost = rough && (op == IRON_TOK_PLUS || op == IRON_TOK_MINUS) && fabs(is) < fmax(fabs(real_of(a)), fabs(real_of(b))) / 16;
        if (!lost) return rough_real(is, rough);
    }
    Val sum;
    if (type && type->kind == IRON_TYPE_INT && ((op == IRON_TOK_PLUS && b.kind == V_INT && added(a, b.n, &sum)) || (op == IRON_TOK_PLUS && a.kind == V_INT && added(b, a.n, &sum)) ||
                                                (op == IRON_TOK_MINUS && b.kind == V_INT && b.n > LLONG_MIN && added(a, -b.n, &sum)))) {
        const uint64_t key = key_of_sum(r, op, a, b, type);
        if (sum.from) term_sum(r, sum.key, IRON_TOK_PLUS, sum.from, term_number(r, sum.n), type);
        return r->deep ? sum : as_computed(sum, key);
    }
    /* Two that are so much more than the same number. */
    if (r->deep && (op == IRON_TOK_EQUALS || op == IRON_TOK_LESS) && (a.from || b.from) && is_named_number(a) && is_named_number(b) &&
        (a.from ? a.from : a.key) == (b.from ? b.from : b.key)) {
        const long long x = a.from ? a.n : 0, y = b.from ? b.n : 0;
        return truth_of(op == IRON_TOK_EQUALS ? x == y : x < y);
    }
    /* Two strings or two numbers as they are written. */
    int told = op == IRON_TOK_EQUALS || op == IRON_TOK_LESS ? compared(a, b, op == IRON_TOK_LESS) : -1;
    if (told >= 0) return truth_of(told);
    if (op == IRON_TOK_EQUALS || op == IRON_TOK_LESS) {
        bool swap = a.kind == V_INT || a.literal;
        Val of = swap ? b : a, c = swap ? a : b;
        About place = about(of);
        long long less;
        r->asks_more |= of.from && !r->deep && !r->in_main && !r->declaring;
        if (r->deep && of.from && c.kind == V_INT && !__builtin_sub_overflow(c.n, of.n, &less) && less > LLONG_MIN && less < LLONG_MAX) {
            /* `x + 1 < 3` is `x < 2` */
            place = (About){ of.from, mask_of(of), of.from_raw };
            of = unknown(of.from);
            c = number(less);
            a = swap ? c : of;
            b = swap ? of : c;
        }
        uint64_t key = key_of_sum(r, op, a, b, type);
        if (of.kind == V_UNKNOWN && !of.literal && !of.negated && key &&
            (c.kind == V_INT || (c.literal && !c.real && op == IRON_TOK_EQUALS)))
            return truth_of(assume_of(r, key, op == IRON_TOK_EQUALS ? ASK_EQUAL : swap ? ASK_MORE : ASK_LESS, of.key,
                                      c.kind == V_INT ? c.n : (long long)(c.key >> 2), place));
    }
    return computed(key_of_sum(r, op, a, b, type), a, b);
}

static Val run_task(Run *r, const Iron_SpawnStmt *t);
static void forget(Run *r);
static void bind_own(Run *r, const Iron_CaptureEntry *in, int count, int own);
static Go run_block(Run *r, const Iron_Node *body);
static Go run_statement(Run *r, const Iron_Node *s);

/* ── What a call was given ───────────────────────────────────────────────── */

/* A call has its arguments, and what a method that only reads is called on, as
 * they were when they were read, whatever a later argument, the callee that is an
 * expression or the function itself writes there (manual 6.9, docs/dev/BORROW-CHECK.md
 * "The callee reads the value as it was at the call"). A copy has that.
 *
 * A list that can grow is not copied. The call has its length and its buffer from
 * then: an element that is written is seen, and one that is added is not. What
 * would move the buffer or take an element away stops the program. So the value
 * is the list itself until that grows, and then a view of what it had. (While there is
 * a view of it, no build lets it grow: E0370, E0377.) */

static void keeps_length(Val *v, int obj, int len) {
    if (v->kind != V_OBJ || v->obj != obj) return;
    v->kind = V_VIEW;
    v->as_given = true;
    v->n = 0;
    v->count = len;
}

static void param_keeps_length(Binding *b, int obj, int len) {
    if (b->decl && !b->is_place && b->decl->kind == IRON_NODE_PARAM) keeps_length(&b->v, obj, len);
}

/* The list is about to have more elements, or fewer. */
static void grows(Run *r, int obj) {
    const Obj o = r->objs[obj];
    if (!o.with_call || !o.list || o.fixed || o.lost || o.len < 0) return;
    for (ptrdiff_t i = 0; i < arrlen(r->pending); i++)
        if (!r->pending[i].is_place) keeps_length(&r->pending[i].v, obj, o.len);
    for (ptrdiff_t i = 0; i < arrlen(r->bindings); i++) param_keeps_length(&r->bindings[i], obj, o.len);
    for (ptrdiff_t k = 0; k < arrlen(r->envs); k++)
        for (ptrdiff_t i = 0; i < arrlen(r->envs[k].bindings); i++) param_keeps_length(&r->envs[k].bindings[i], obj, o.len);
    for (ptrdiff_t k = 0; k < arrlen(r->objs); k++)
        for (ptrdiff_t i = 0; r->objs[k].handed && i < arrlen(r->objs[k].slots); i++) keeps_length(&r->objs[k].slots[i].v, obj, o.len);
    r->objs[obj].with_call = false;
}

/* Is it a `nocopy` object, which a call has where it lies? */
static bool is_lent_in_place(const Run *r, Val v) {
    return v.kind == V_OBJ && r->objs[v.obj].type && r->objs[v.obj].type->is_nocopy && !r->objs[v.obj].built;
}

/* What a parameter that is not `var` has. `either`: a stage gives it the element
 * itself or a copy. */
static Val passed(Run *r, Val v, bool either) {
    if (v.kind != V_OBJ) return v;
    if (is_lent_in_place(r, v)) {   /* there is only the one */
        r->objs[v.obj].in_call = true;
        return v;
    }
    bool built = r->objs[v.obj].built;
    r->either = either;
    r->handing = true;
    v = lent_copy(r, v, false);
    r->either = r->handing = false;
    if (built) {
        arrsetlen(r->objs[v.obj].slots, 0);
        r->objs[v.obj].lost = true;
    }
    return v;
}

/* A view of all of the list. */
static Val viewed(Run *r, int obj) {
    r->objs[obj].in_call = true;
    return (Val){ .kind = V_REF, .obj = obj };
}

/* The value of an argument for a parameter of type `t` that is not `var`. */
static Val argument(Run *r, const Iron_Node *e, const Iron_Type *t) {
    Val v = eval_as(r, e, USE_LENT);
    t = bare(t);
    if (t && t->kind == IRON_TYPE_VIEW) {   /* a list that is given to it is lent as it is */
        if (arrlen(r->temps) && temp_of(r, v) >= 0) (void)stop(r);
        return v.kind == V_OBJ ? viewed(r, v.obj) : v;
    }
    return (!t || t->kind != IRON_TYPE_PTR) && !is_new(e) ? passed(r, v, false) : v;
}

/* Is a value lent to a parameter of either type in the same way? (argument) */
static bool lent_alike(const Iron_Type *a, const Iron_Type *b) {
    a = bare(a), b = bare(b);
    const Iron_TypeKind is = a ? a->kind : IRON_TYPE_ERROR, as = b ? b->kind : IRON_TYPE_ERROR;
    return is == as || (is != IRON_TYPE_VIEW && is != IRON_TYPE_PTR && is != IRON_TYPE_INTERFACE && as != IRON_TYPE_VIEW && as != IRON_TYPE_PTR && as != IRON_TYPE_INTERFACE);
}

/* What a call gives: the arguments in the tree, or values that are `made`,
 * which a caller lent (an element, for `xs.map(f)`), or those of the arguments,
 * evaluated for parameters of `types` before it was known what is called. `pointers`: where those
 * of them lead that are pointers. */
typedef struct { Iron_Node *const *args; const Val *made; const Binding *pointers; Iron_Type *const *types; int count; } Given;

/* The body of `fn` with what it is given: a function, a method (`recv` is
 * the receiver) or a lambda. */
static Val run_given(Run *r, const Iron_Node *call, Val f, const Val *recv, Given in) {
    const Iron_Node *fn = f.func;
    const int argc = in.count;
    Iron_Node **params;
    Iron_Node *body;
    int count, first = 0;
    if (fn->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *d = (const Iron_FuncDecl *)fn;
        params = d->params, count = d->param_count, body = d->body;
    } else if (fn->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *d = (const Iron_MethodDecl *)fn;
        params = d->params, count = d->param_count, body = d->body;
        first = recv ? iron_method_recv_count(d) : 0;
    } else {
        const Iron_LambdaExpr *d = (const Iron_LambdaExpr *)fn;
        params = d->params, count = d->param_count, body = d->body;
    }
    if (!body || count - first != argc || arrlen(r->frames) >= CALLS_MAX) return stop(r);
    Binding *bound = NULL;
    const bool over = r->over_pointers;
    const ptrdiff_t pending = arrlen(r->pending);
    const ptrdiff_t before = recv != NULL;
    if (recv) {
        const char *name = first ? ((const Iron_Param *)params[0])->name : "self";
        arrput(bound, ((Binding){ .decl = first ? params[0] : fn, .name = name, .v = *recv }));
        arrput(r->pending, bound[0]);
    }
    for (int i = 0; i < argc && !r->left; i++) {
        const Iron_Param *p = (const Iron_Param *)params[first + i];
        Binding b = { .decl = params[first + i], .name = p->name };
        if (!p->name || p->kind != IRON_NODE_PARAM || (!r->joint && (orders_by_hand(p->resolved_type) || (in.args && orders_by_hand(type_of(in.args[i]))))) ||
            (p->is_var && (in.made || orders(p->resolved_type))) || (in.types && !lent_alike(p->resolved_type, in.types[i]))) {
            (void)stop(r);
        } else if (is_pointer(p->resolved_type) && !p->is_var && (in.pointers || !in.made)) {
            if (in.pointers) leads_as(&b, &in.pointers[i]);
            else (void)pointer_to(r, in.args[i], &b);
        } else if (in.made) {
            b.v = in.types ? in.made[i] : passed(r, in.made[i], true);
        } else if (p->is_var) {
            b.is_place = place_of(r, in.args[i], &b.place);
        } else {
            b.v = argument(r, in.args[i], p->resolved_type);
        }
        if (!r->left && !b.is_place) waiting_end(r, b.v);
        arrput(bound, b);
        arrsetlen(r->pending, pending + before + i);   /* (what a call left that was not followed) */
        arrput(r->pending, b);
    }
    for (ptrdiff_t i = 0; i < arrlen(bound); i++) bound[i] = r->pending[pending + i];   /* (as the later ones left them) */
    arrsetlen(r->pending, pending);
    Val result = unknown(0);
    r->over_pointers = false;
    if (!r->left) {
        bool top = r->call == NULL;
        if (top) r->call = call, r->callee = fn;
        arrput(r->frames, ((Frame){ .first = (int)arrlen(r->bindings), .temps = (int)arrlen(r->temps), .depth = r->depth, .id = ++r->frame_ids,
                                    .below = fn->kind == IRON_NODE_LAMBDA ? f.frame : -1 }));
        for (ptrdiff_t i = 0; i < arrlen(bound); i++) {
            bound[i].born = ++r->born;
            arrput(r->bindings, bound[i]);
        }
        if (fn->kind == IRON_NODE_LAMBDA) bind_own(r, ((const Iron_LambdaExpr *)fn)->captures, ((const Iron_LambdaExpr *)fn)->capture_count, f.own);
        r->result = (Val){ .kind = V_NULL };
        Go go = run_block(r, body);
        result = go == GO_RETURN ? r->result : unknown(0);
        if (arrlast(r->frames).kept) keep_frame(r, (int)arrlen(r->frames) - 1, false);
        arrsetlen(r->bindings, arrlast(r->frames).first);
        (void)arrpop(r->frames);
        r->result = (Val){ .kind = V_NULL };
        if (top) r->call = r->callee = NULL;
    }
    r->over_pointers = over;
    arrfree(bound);
    return result;
}

/* Each of `made` is lent to it. */
static Val run_with(Run *r, const Iron_Node *call, Val f, const Val *recv, const Val *made, int argc) {
    return run_given(r, call, f, recv, (Given){ .made = made, .count = argc });
}

static Val run_function(Run *r, const Iron_Node *call, Val f, const Val *recv, Iron_Node *const *args, int argc) {
    return run_given(r, call, f, recv, (Given){ .args = args, .count = argc });
}

static bool numbers_of(void *run, int obj, const Iron_Type *list, Iron_ListNumber **in);
static void put_numbers(Run *r, int obj, const Iron_ListNumber *in, bool known, const Iron_Type *type);
static bool takes_numbers(const Run *r, int obj);

static bool is_number(const Iron_Type *t) { return t && (t->kind == IRON_TYPE_BOOL || (iron_type_is_numeric(t) && iron_turn_fits(t, 0))); }

/* Is it a list of more numbers than are followed one by one? */
static bool is_long(const Run *r, int obj, const Iron_Type *elem) { return r->objs[obj].list && r->objs[obj].len > LIST_MAX && is_number(elem); }

static Iron_ListNumber as_number(Val v) { return (Iron_ListNumber){ v.n, v.kind == V_INT || v.kind == V_BOOL, v.kind == V_UNKNOWN && v.real && !v.rough }; }
static Val from_number(Iron_ListNumber v, const Iron_Type *type) { return !v.known ? unknown(0) : type->kind == IRON_TYPE_BOOL ? truth_of(v.n != 0) : number(v.n); }

/* A method of a long list of numbers (#3996); false when it is not one that
 * is followed. */
static bool on_numbers(Run *r, const Iron_MethodCallExpr *mc, int obj, const Val *args, bool changes, Val *v) {
    const Iron_Type *type = behind(type_of(mc->object));
    Iron_ListMethod is = iron_turn_list_method(mc->method, mc->arg_count);
    if (is == IRON_LIST_OTHER || is == IRON_LIST_PUSH || is == IRON_LIST_CLEAR || !is_long(r, obj, type->array.elem) || (changes && !takes_numbers(r, obj))) return false;
    Iron_ListNumber *in = NULL, given[2] = { { 0, false, false }, { 0, false, false } }, gives;
    for (int i = 0; i < mc->arg_count && i < 2; i++) given[i] = as_number(args[i]);
    bool there = numbers_of(r, obj, type, &in);
    if (there && !iron_turn_list_run(is, &in, type->array.elem, given, &gives, &r->numbers)) {
        *v = stop(r);
    } else if (there) {
        const Iron_Type *result = type_of((const Iron_Node *)mc);
        if (changes) put_numbers(r, obj, in, true, type);
        *v = result && is_number(result) && !r->left ? from_number(gives, result) : unknown(0);
    }
    arrfree(in);
    return there;
}

/* Puts the elements of the list, which are all known, in another order;
 * false when that is not followed. */
static bool moves_elements(Run *r, const Iron_MethodCallExpr *mc, int obj, const Val *args, Val *v) {
    const char *m = mc->method;
    const Iron_Type *elem = behind(type_of(mc->object))->array.elem;
    int len = r->objs[obj].len, at = 0;
    *v = unknown(0);
    if ((r->objs[obj].shared && !r->joint) || r->objs[obj].lost || len < 0 || len > ELEMENTS_MAX || r->objs[obj].looped > 0) return false;
    bool insert = strcmp(m, "insert") == 0 && mc->arg_count == 2, pop = strcmp(m, "pop") == 0 && mc->arg_count == 0;
    bool taken = strcmp(m, "remove") == 0 && mc->arg_count == 1, sort = strcmp(m, "sort") == 0 && mc->arg_count == 0;
    bool turned = strcmp(m, "reverse") == 0 && mc->arg_count == 0;
    if (!insert && !pop && !taken && !sort && !turned) return false;
    if (insert || taken) {
        if (args[0].kind != V_INT) return false;
        if (args[0].n < 0 || args[0].n > (insert ? len : len - 1)) {
            (void)stop(r);
            return true;
        }
        at = (int)args[0].n;
    }
    if (pop) {
        if (len == 0) {
            (void)stop(r);
            return true;
        }
        at = len - 1;
    }
    r->steps += len > LIST_MAX ? len : 0;
    Val *was = iron_arena_alloc(r->arena, (size_t)(len + 1) * sizeof(*was), _Alignof(Val));
    if (!was) return false;
    bool jumbled = r->objs[obj].jumbled, numbers = true;
    r->objs[obj].jumbled = jumbled && !sort;
    for (int i = 0; i < len; i++) {
        was[i] = slot_get(r, obj, element_name(r, i), elem);
        numbers &= was[i].kind == V_INT;
    }
    if (sort && !numbers) {
        r->objs[obj].jumbled = jumbled;
        return false;
    }
    if (insert || pop || taken) grows(r, obj);
    touched(r, obj);
    r->objs[obj].order = 0;
    r->objs[obj].stirred |= sort || (turned && len > 1) || (insert ? at < len : at + 1 < len);
    if (insert) {
        for (int i = len; i > at; i--) was[i] = was[i - 1];
        was[at] = args[1];
        r->objs[obj].len = ++len;
    } else if (pop || taken) {
        *v = was[at];
        for (int i = at; i + 1 < len; i++) was[i] = was[i + 1];
        r->objs[obj].len = --len;
    } else if (turned) {
        for (int i = 0; i < len / 2; i++) {
            Val x = was[i];
            was[i] = was[len - 1 - i];
            was[len - 1 - i] = x;
        }
    } else {
        for (int i = 1; i < len; i++)
            for (int k = i; k > 0 && was[k].n < was[k - 1].n; k--) {
                Val x = was[k];
                was[k] = was[k - 1];
                was[k - 1] = x;
            }
    }
    for (int i = 0; i < len && !r->left; i++) slot_put(r, obj, element_name(r, i), was[i]);
    const Slot *last = pop || taken ? slot_in(r, obj, element_name(r, len)) : NULL;
    if (last) arrdel(r->objs[obj].slots, last - r->objs[obj].slots);
    return true;
}

/* What a loop goes over. `lent`: its elements are read where they are. */
typedef struct { Val from, to, list, values; const Iron_Type *elem, *value; int table; bool range, lent; } Rounds;

static bool round_at(Run *r, const Rounds *q, long long k, bool sure, Val *v);
static Val element_at(Run *r, int obj, long long k, const Iron_Type *elem);
static void loop_done(Run *r, int obj);
static void apart_begin(Run *r, bool jumbled, const Iron_Node *body, Apart *was);
static void apart_round(Run *r, bool jumbled, bool leaves);
static void apart_end(Run *r, bool jumbled, const Apart *was);
static bool same_length(Run *r, int obj, const Iron_Type *elem);

/* The elements of a list that a view or a slice is of. */
typedef struct { int obj; long long from, count; const Iron_Type *elem; } Span;

static bool span_of(Run *r, Val v, const Iron_Type *type, Span *s) {
    const Iron_Type *t = behind(type);
    if (r->left || !t || (t->kind != IRON_TYPE_ARRAY && t->kind != IRON_TYPE_VIEW)) return false;
    *s = (Span){ .obj = v.obj, .elem = t->kind == IRON_TYPE_ARRAY ? t->array.elem : t->view.elem };
    if (v.kind == V_VIEW) {
        s->from = v.n;
        s->count = v.count;
        return true;
    }
    if ((v.kind != V_REF && v.kind != V_OBJ) || !r->objs[v.obj].list || r->objs[v.obj].lost) return false;
    if (!same_length(r, v.obj, s->elem)) {
        (void)stop(r);
        return false;
    }
    s->count = r->objs[v.obj].len;   /* (-1: not known) */
    return true;
}

/* The part from `a` to `b` of it; false when it is not known which that is.
 * One that is not in the list stops the program. */
static bool part_of_span(Run *r, Span *s, Val a, Val b) {
    if (r->left || a.kind != V_INT || b.kind != V_INT) return false;
    if (a.n < 0 || b.n < a.n || (s->count >= 0 && b.n > s->count) || b.n > INT_MAX) {
        (void)stop(r);
        return false;
    }
    s->from += a.n;
    s->count = b.n - a.n;
    return true;
}

static void copy_span(Run *r, const Iron_Node *call, int obj, const Iron_Type *elem);
static Val exact_copy(Run *r, Val v);
static Val in_span(Run *r, const Span *s, long long k) {
    if (is_one_word(s->elem)) slot_read(r, s->obj, element_name(r, s->from + k));
    return slot_get(r, s->obj, element_name(r, s->from + k), s->elem);
}

/* A new list of them, each with all that is its own. */
static Val listed(Run *r, const Span *s) {
    int obj = new_obj(r, true);
    r->objs[obj].len = (int)s->count;
    if (s->count > LIST_MAX && is_number(s->elem) && r->objs[s->obj].len >= s->from + s->count) {
        Iron_ListNumber *in = NULL;
        Iron_ListNumber *many = numbers_of(r, s->obj, NULL, &in) ? iron_arena_alloc(r->arena, (size_t)s->count * sizeof(*in), _Alignof(Iron_ListNumber)) : NULL;
        if (many) memcpy(many, in + s->from, (size_t)s->count * sizeof(*in));
        arrfree(in);
        r->objs[obj].many = many;
        r->objs[obj].many_count = many ? (int)s->count : 0;
        if (many || r->left) return (Val){ .kind = V_OBJ, .obj = obj };
    }
    for (long long k = 0; k < s->count && k < LIST_MAX && !r->left; k++)   /* (the rest is not known) */
        slot_put(r, obj, element_name(r, k), copies_out(r, s->elem) ? exact_copy(r, in_span(r, s, k)) : copied(r, in_span(r, s, k), true));
    return (Val){ .kind = V_OBJ, .obj = obj };
}

static bool is_view(const Iron_Type *t) {
    t = bare(t);
    return t && t->kind == IRON_TYPE_VIEW;
}

/* `xs[a..b]` */
static Val slice(Run *r, const Iron_Node *e) {
    const Iron_SliceExpr *x = (const Iron_SliceExpr *)e;
    ptrdiff_t temps = arrlen(r->temps);
    Val of = eval_as(r, x->object, USE_UNSURE), a = x->start ? eval(r, x->start) : number(0), b = x->end ? eval(r, x->end) : unknown(0);
    if (r->left || temps_end(r, temps)) return stop(r);
    const char *text = is_scalar(type_of(x->object)) ? ascii_of(r, of) : NULL;
    if (text && !x->end) b = number((long long)strlen(text));
    if (text && a.kind == V_INT && b.kind == V_INT && a.n >= 0 && a.n <= b.n && (unsigned long long)b.n <= strlen(text))
        return written(r, text + a.n, (size_t)(b.n - a.n));
    if (is_scalar(type_of(x->object)))   /* of a string */
        return computed(name_of(38, key_of(r, of), name_of(39, key_of(r, a), x->end ? key_of(r, b) : 1)), of, of);
    Span s;
    if (is_view(type_of(e)) || !span_of(r, of, type_of(x->object), &s)) return stop(r);
    if (!x->end && s.count >= 0) b = number(s.count);
    if (!part_of_span(r, &s, a, b)) return unknown(0);
    const Val part = listed(r, &s);
    if (part.kind == V_OBJ) copy_span(r, e, part.obj, s.elem);
    return part;
}

/* A method of a view. */
static Val view_method(Run *r, const Iron_MethodCallExpr *mc, Val recv) {
    const Iron_Type *type = type_of(mc->object);
    Val args[2] = { unknown(0), unknown(0) };
    if (mc->arg_count > 2) return stop(r);
    for (int i = 0; i < mc->arg_count; i++) args[i] = eval_as(r, mc->args[i], USE_UNSURE);
    if (r->left) return unknown(0);
    Span s, from;
    bool known = span_of(r, recv, type, &s);
    if (r->left) return unknown(0);
    switch ((int)mc->intrinsic) {
        case IRON_INTR_VIEW_LEN:     return known && s.count >= 0 ? number(s.count) : unknown(0);
        case IRON_INTR_VIEW_AS_READ: return recv;
        case IRON_INTR_VIEW_SLICE:
            if (!known || !part_of_span(r, &s, args[0], args[1])) return unknown(0);
            return (Val){ .kind = V_VIEW, .obj = s.obj, .n = s.from, .count = (int)s.count };
        case IRON_INTR_VIEW_TO_LIST: return known && s.count >= 0 ? listed(r, &s) : unknown(0);   /* (of numbers) */
        case IRON_INTR_VIEW_INDEX_OF: {
            if (!known || s.count < 0) return unknown(0);
            for (long long k = 0; k < s.count && !r->left; k++) {
                int is = compared(in_span(r, &s, k), args[0], false);
                if (is < 0 || ++r->steps > r->steps_max) return unknown(0);
                if (is) return number(k);
            }
            return (Val){ .kind = V_NULL };
        }
        case IRON_INTR_VIEW_STARTS_WITH: case IRON_INTR_VIEW_ENDS_WITH: case IRON_INTR_VIEW_EQUALS: {
            if (mc->arg_count != 1 || !known || s.count < 0 || !span_of(r, args[0], type_of(mc->args[0]), &from) || from.count < 0) return unknown(0);
            bool whole = mc->intrinsic == IRON_INTR_VIEW_EQUALS;
            if (whole ? from.count != s.count : from.count > s.count) return truth_of(false);
            long long skip = mc->intrinsic == IRON_INTR_VIEW_ENDS_WITH ? s.count - from.count : 0;
            bool all = true, sure = true;
            for (long long k = 0; k < from.count && !r->left; k++) {
                int is = compared(in_span(r, &s, skip + k), in_span(r, &from, k), false);
                if (++r->steps > r->steps_max) return unknown(0);
                sure &= is >= 0;
                all &= is != 0;
            }
            return !all ? truth_of(false) : sure ? truth_of(true) : unknown(0);
        }
        case IRON_INTR_VIEW_TO_STRING: case IRON_INTR_VIEW_LOAD_U64_LE_OR:
            return unknown(0);
        case IRON_INTR_VIEW_FILL: case IRON_INTR_VIEW_COPY_FROM: {
            bool fill = mc->intrinsic == IRON_INTR_VIEW_FILL;
            if (!fill && (!span_of(r, args[0], type_of(mc->args[0]), &from) || from.count < 0 || from.count > s.count)) return stop(r);
            if (!known || s.count < 0 || runs_blocks(r, s.elem) || !is_scalar(s.elem)) return stop(r);
            if (s.count > LIST_MAX) {
                if (!is_long(r, s.obj, s.elem) || !takes_numbers(r, s.obj)) return stop(r);
                Iron_ListNumber *in = NULL, *by = NULL;
                Iron_Type list = { .kind = IRON_TYPE_ARRAY };
                list.array.elem = (Iron_Type *)s.elem;
                list.array.size = -1;
                bool there = numbers_of(r, s.obj, &list, &in) && (fill || numbers_of(r, from.obj, &list, &by)) && s.from + s.count <= (long long)arrlen(in) &&
                             (fill || from.from + from.count <= (long long)arrlen(by));
                for (long long k = 0; k < (fill ? s.count : from.count) && there; k++) in[s.from + k] = fill ? as_number(args[0]) : by[from.from + k];
                if (there) put_numbers(r, s.obj, in, true, &list);
                arrfree(in);
                arrfree(by);
                return there ? unknown(0) : stop(r);
            }
            Val was[LIST_MAX];
            long long n = fill ? s.count : from.count;
            for (long long k = 0; k < n; k++) was[k] = fill ? args[0] : in_span(r, &from, k);
            for (long long k = 0; k < n && !r->left; k++)
                write_place(r, (Place){ .at = s.obj, .name = element_name(r, s.from + k) }, was[k], s.elem);
            return unknown(0);
        }
        default: return stop(r);
    }
}

static bool is_method(const Iron_MethodCallExpr *mc, const char *name, int argc) {
    return strcmp(mc->method, name) == 0 && mc->arg_count == argc;
}

static Iron_NumberSource numbers_source(Run *r);
static bool put_back(Run *r, const Iron_TurnNumbers *t, bool all);

/* The same for a long list of numbers, when the function only calculates. */
static bool stage_of_numbers(Run *r, const Iron_MethodCallExpr *mc, int obj, const Iron_Node *fn, Val so_far, Val *v) {
    const Iron_Type *type = behind(type_of(mc->object)), *result = type_of((const Iron_Node *)mc);
    bool reduce = is_method(mc, "reduce", 2), filter = is_method(mc, "filter", 1), map = is_method(mc, "map", 1);
    if (!is_long(r, obj, type->array.elem) || r->declaring || (reduce && !is_scalar(result))) return false;
    Iron_TurnNumbers *t = iron_turn_numbers_stage(r->table, fn, reduce ? 2 : 1);
    if (!t) return false;
    not_followed(r);   /* (as in reads_told) */
    Iron_ListNumber *in = NULL, *gives = NULL, *out = NULL, sum = as_number(so_far);
    const Iron_NumberSource source = numbers_source(r);
    Iron_NumbersEnd end = iron_turn_numbers_each(t, &source, obj, type, reduce ? &sum : NULL, &in, &gives, &r->numbers);
    const int count = r->objs[obj].len;   /* (put_back may lose it) */
    bool done = !r->left && end != IRON_NUMBERS_NO && put_back(r, t, false), sure = end == IRON_NUMBERS_DONE;
    iron_turn_numbers_free(t);
    *v = reduce && sure && is_number(result) ? from_number(sum, result) : unknown(0);
    if (done && (map || filter) && !r->left) {
        for (ptrdiff_t k = 0; k < arrlen(in) && filter && sure; k++) {
            sure = gives[k].known;   /* (else it is not known how many there are) */
            if (gives[k].known && gives[k].n) arrput(out, in[k]);
        }
        const Iron_Type *made = behind(result);
        for (int k = 0; k < count && map; k++) arrput(out, sure ? gives[k] : ((Iron_ListNumber){ 0, false, false }));
        int at = new_obj(r, true);
        put_numbers(r, at, out, map || sure, made);
        *v = (Val){ .kind = V_OBJ, .obj = at };
    }
    arrfree(in);
    arrfree(gives);
    arrfree(out);
    return done || r->left;
}

/* What a round of a loop may leave behind. */
typedef struct { ptrdiff_t assumed, taken, ends, waiting; int objs, wrote, events, oldest, names, born; bool numbered; } Trace;

static Trace trace_round(Run *r) {
    Trace t = { arrlen(r->assumed), arrlen(r->taken), arrlen(r->ends), arrlen(r->waiting), (int)arrlen(r->objs), r->wrote, r->events, r->oldest, r->round_names, r->round_born, r->numbered };
    r->oldest = INT_MAX;
    r->numbered = false;
    r->round_names = (int)arrlen(r->bindings) + 1;
    r->round_born = r->born;
    return t;
}

/* Did the round leave all as it was? Then every other one does, if none asks
 * which it is. */
static bool left_but(Run *r, const Trace *t, bool numbers) {
    bool same = !r->left && r->oldest >= t->objs && (!r->numbered || numbers) && r->wrote == t->wrote && r->events == t->events &&
                arrlen(r->assumed) == t->assumed && arrlen(r->taken) == t->taken && arrlen(r->ends) == t->ends && arrlen(r->waiting) == t->waiting;
    if (t->oldest < r->oldest) r->oldest = t->oldest;
    r->numbered |= t->numbered;
    r->round_names = t->names, r->round_born = t->born;
    return same;
}

static bool left_nothing(Run *r, const Trace *t) { return left_but(r, t, false); }

/* `func(w: W) -> W { return w }`: it copies what it is given, and does nothing else. */
static bool only_copies(const Iron_Node *fn) {
    const Iron_LambdaExpr *l = fn->kind == IRON_NODE_LAMBDA ? (const Iron_LambdaExpr *)fn : NULL;
    const Iron_Block *b = l && l->body && l->body->kind == IRON_NODE_BLOCK ? (const Iron_Block *)l->body : NULL;
    if (!b || b->stmt_count != 1 || b->stmts[0]->kind != IRON_NODE_RETURN || l->param_count != 1) return false;
    const Iron_Node *v = ((const Iron_ReturnStmt *)b->stmts[0])->value;
    return v && v->kind == IRON_NODE_IDENT && strcmp(((const Iron_Ident *)v)->name, ((const Iron_Param *)l->params[0])->name) == 0;
}

static void others_run(Run *r, int obj, const Iron_Type *t, bool copy);
static bool round_over(Run *r, Trace *t, int before, bool again);
static void goes_on(Run *r);

/* What the turn did before a block ran, and whether it did anything since but
 * to the objects from `own` on. */
typedef struct { ptrdiff_t taken, writes; int wrote, events, oldest; bool numbered; } Done;

static Done done_before(Run *r) {
    const Done d = { arrlen(r->taken), arrlen(r->writes), r->wrote, r->events, r->oldest, r->numbered };
    r->oldest = INT_MAX;
    r->numbered = false;
    return d;
}

static bool did_nothing(Run *r, const Done *d, int own) {
    const bool nothing = !r->left && r->oldest >= own && !r->numbered && r->wrote == d->wrote && r->events == d->events &&
                         arrlen(r->taken) == d->taken && arrlen(r->writes) == d->writes;
    if (d->oldest < r->oldest) r->oldest = d->oldest;
    r->numbered |= d->numbered;
    return nothing;
}

/* How many questions there were but those whether there is anything at all. */
static int asked_by_blocks(const Run *r) {
    int count = 0;
    for (ptrdiff_t i = 0; i < arrlen(r->assumed); i++) count += !r->assumed[i].content;
    return count;
}

/* `forEach`, `map`, `filter` and `reduce` of a list: the function runs for
 * one element after the other, and may not change the list meanwhile. */
static Val run_stage(Run *r, const Iron_MethodCallExpr *mc, int obj, const Iron_Type *elem) {
    bool each = is_method(mc, "forEach", 1), map = is_method(mc, "map", 1), filter = is_method(mc, "filter", 1);
    bool reduce = is_method(mc, "reduce", 2);
    const Iron_Type *made = type_of((const Iron_Node *)mc), *of = behind(type_of(mc->object));
    if (of->array.is_unordered || (!each && !map && !filter && !reduce) || r->objs[obj].lost ||
        ((reduce || r->objs[obj].jumbled) && (ends_out(r, type_of(mc->object)) || ends_out(r, made))))
        return stop(r);
    Val so_far = reduce ? given(r, mc->args[0]) : unknown(0);
    const Iron_Node *fn = mc->args[reduce];
    bool closures = r->closures, named = arrlast(r->frames).kept;
    ptrdiff_t captured = arrlen(r->captured);
    Val f = eval(r, fn);
    /* One that is written here is gone when the stage is done. */
    if (fn->kind == IRON_NODE_LAMBDA) {
        r->closures = closures;
        arrlast(r->frames).kept = named;
        arrsetlen(r->captured, captured);
    }
    if (r->left || f.kind != V_FUNC || iron_borrow_decl_is_foreign(f.func)) return stop(r);
    Val all;
    if ((fn->kind == IRON_NODE_LAMBDA || f.func->kind == IRON_NODE_FUNC_DECL) && stage_of_numbers(r, mc, obj, f.func, so_far, &all)) return all;
    Rounds q = { .list = { .kind = V_REF, .obj = obj }, .elem = elem, .table = -1, .lent = true };
    bool jumbled = r->objs[obj].jumbled;
    if (jumbled && reduce) return stop(r);
    int out = map || filter ? new_obj(r, true) : -1, count = 0;
    Apart around;
    apart_begin(r, jumbled, f.func->kind == IRON_NODE_LAMBDA ? ((const Iron_LambdaExpr *)f.func)->body : NULL, &around);
    r->objs[obj].looped++;
    /* What a value ends with, when nothing says how many there are, is known of
     * the first one, once the function did nothing there. */
    const bool open = out >= 0 && r->objs[obj].len < 0 && (runs_blocks(r, elem) || runs_blocks(r, made)), copies = map && only_copies(fn);
    for (long long k = 0; !r->left; k++) {
        Val v;
        size_t assumed = arrlenu(r->assumed);
        if (!round_at(r, &q, k, false, &v) || r->left) break;
        const Trace before = trace_round(r);
        const int asked = asked_by_blocks(r);
        const Done was = done_before(r);
        if (k >= ROUNDS_MAX && arrlenu(r->assumed) > assumed) {
            r->tired = !r->left;
            (void)stop(r);
        }
        Val args[2] = { reduce ? so_far : v, v };
        ptrdiff_t held = arrlen(r->held);
        Val got = run_with(r, (const Iron_Node *)mc, f, NULL, args, reduce ? 2 : 1);
        if (r->left) break;
        let_go(r, held, unknown(0));
        bool did = !did_nothing(r, &was, before.objs);
        const bool same = left_nothing(r, &before);
        if (reduce) so_far = got;
        bool in = !filter || holds(r, got);
        if (filter && in) {
            const Done passed = done_before(r);
            got = element_at(r, obj, k, elem);
            copy_made(r, (const Iron_Node *)mc, got, elem);
            got = copied(r, got, true);
            did |= !did_nothing(r, &passed, before.objs);
        }
        if (out >= 0 && in && !r->left) arrput(r->objs[out].slots, ((Slot){ element_name(r, count++), got }));
        apart_round(r, jumbled, false);
        if (open && k == 0 && in && (same || copies) && !r->left) {
            if (did || asked_by_blocks(r) != asked) others_run(r, obj, elem, true);
            count = -1;
            break;
        }
    }
    loop_done(r, obj);
    apart_end(r, jumbled, &around);
    if (out < 0) return reduce ? so_far : unknown(0);
    r->objs[out].len = count;
    r->objs[out].picked = (filter || copies) && count < 0 && counted_by(r, obj) >= 0;
    r->objs[out].jumbled = jumbled && count > 1;
    return (Val){ .kind = V_OBJ, .obj = out };
}

/* What is known at once of the elements: a sum, or whether one is there. */
static Val of_all(Run *r, const Iron_MethodCallExpr *mc, int obj, const Iron_Type *elem, const Val *in) {
    int len = r->objs[obj].lost ? -1 : r->objs[obj].len;
    if (!in) value_read(r, obj);
    else if (counts_reads(r))   /* (`contains` is done where it finds the value) */
        for (int k = 0, n = elements_read(r, len); k < n && !r->left; k++) {
            slot_read(r, obj, element_name(r, k));
            if (compared(slot_get(r, obj, element_name(r, k), elem), *in, false) != 0) break;
        }
    Val all;
    if (on_numbers(r, mc, obj, in, false, &all)) return all;
    if (len < 0 || len > LIST_MAX) return unknown(0);
    Val sum = number(0);
    if (!in && !r->objs[obj].jumbled && elem && (elem->kind == IRON_TYPE_FLOAT || elem->kind == IRON_TYPE_FLOAT32) && len > 0) {   /* (from the first one on: another order may round otherwise) */
        sum = real(0);
        for (int k = 0; k < len && !r->left; k++) {
            const Val v = slot_get(r, obj, element_name(r, k), elem);
            if (v.kind != V_UNKNOWN || !v.real || sum.kind != V_UNKNOWN || !sum.real) return unknown(0);
            sum = compute(r, IRON_TOK_PLUS, sum, v, elem);
        }
        return r->left ? unknown(0) : sum;
    }
    bool found = false, jumbled = r->objs[obj].jumbled;
    for (int k = 0; k < len && !r->left; k++) {
        r->objs[obj].jumbled = false;   /* (the order is all the same here) */
        Val v = slot_get(r, obj, element_name(r, k), elem);
        r->objs[obj].jumbled = jumbled;
        int is = in ? compared(v, *in, false) : v.kind == V_INT ? 0 : -1;
        if (is < 0) return unknown(0);
        if (in) found |= is;
        else sum = compute(r, IRON_TOK_PLUS, sum, v, elem);
    }
    return in ? truth_of(found) : is_scalar(type_of((const Iron_Node *)mc)) && is_int(elem) ? sum : unknown(0);
}

/* Is all that is in the map or the set known? Of one that a global holds,
 * that is when `main` was run to the loop, and nothing was changed that may
 * be the same one under another name. */
static bool is_whole(const Run *r, int obj) {
    const Obj *o = &r->objs[obj];
    if (!o->whole || o->lost) return false;
    if (!o->shared) return true;
    if (o->reach > REACH_OWN || !(r->in_main || r->start.known)) return false;
    for (ptrdiff_t i = 0; i < arrlen(r->stores); i++)
        if (r->stores[i].obj != obj && r->objs[r->stores[i].obj].reach > REACH_OWN) return false;
    return true;
}

static bool is_table(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_OBJECT && t->object.elem &&
           (iron_builtin_receiver_use(t, "put") != IRON_RECEIVER_UNKNOWN || iron_builtin_receiver_use(t, "add") != IRON_RECEIVER_UNKNOWN);
}

/* The name of what is asked about the order with this number, when so many
 * questions about it can still be answered both ways, or were already; 0:
 * they cannot. */
static uint64_t may_ask(Run *r, uint64_t what, int order, int questions) {
    if (r->declaring || r->in_main) return 0;
    const bool one = r->start.known && order > 0 && order <= r->start.orders;   /* `main` filled it: it is the same table in each turn */
    uint64_t of = name_of(what, name_of(51, (uint64_t)order + 1, 1), r->worlds && !one ? (uint64_t)r->turn + 1 : 1);
    for (ptrdiff_t i = 0; i < arrlen(r->assumed); i++)
        if (r->assumed[i].key == name_of(52, of, 1)) return of;
    if ((int)(r->worlds ? arrlen(r->world) : arrlen(r->assumed)) + questions > (r->worlds ? WORLD_BITS : r->bits)) return 0;
    for (int q = 1; r->worlds && q <= questions; q++)
        if (!is_free(r, about_place(name_of(52, of, (uint64_t)q)))) return 0;
    return of;
}

/* The order of two or three entries, which the language does not say, as a
 * question for each place in it: any order may be there, the same one for as
 * long as the keys stay. Each turn has a table of its own, so where the
 * answers hold for all turns alike, each asks its own question. False: there
 * are too many entries, or questions. */
static bool order_of(Run *r, int obj, int *at) {
    int count = (int)arrlen(r->objs[obj].slots), left[3] = { 0, 1, 2 };
    uint64_t of = count > 3 ? 0 : may_ask(r, 50, r->objs[obj].order, count == 2 ? 1 : 3);
    if (!of) return false;
    for (int i = 0, q = 0; i < count; i++) {
        int k = 0;
        while (k < count - i - 1) {
            uint64_t key = name_of(52, of, (uint64_t)++q);
            if (assume(r, key, about_place(key))) break;
            k++;
        }
        if (r->left) return false;
        at[i] = left[k];
        for (; k < 2; k++) left[k] = left[k + 1];
    }
    return true;
}

/* Which of the `count` entries is the first one? Each may be. -1: that is
 * not asked. */
static int first_of(Run *r, int order, int count) {
    int questions = 1, at = 0;
    while (1 << questions < count) questions++;
    uint64_t of = order && count > 1 && count <= 1 << WAYS_BITS ? may_ask(r, 53, order, questions) : 0;
    if (!of) return -1;
    for (int q = 1; q <= questions && !r->left; q++) {
        uint64_t key = name_of(52, of, (uint64_t)q);
        at = at * 2 + assume(r, key, about_place(key));
    }
    return r->left ? -1 : at % count;
}

/* The key of the entry that has this name, a number, a string or a `Bool`. */
static Val key_named(const char *name) {
    if (name[1] == 't' || name[1] == 'f') return truth_of(name[1] == 't');
    if (name[1] != '#') return number(strtoll(name + 1, NULL, 10));
    Val v = unknown(strtoull(name + 2, NULL, 16));
    v.literal = true;
    return v;
}

/* The keys, or the values, of a table as a list. `exact`: the caller runs the
 * `copy` blocks of each. */
static Val entries_of(Run *r, int obj, bool keys, bool exact) {
    int out = new_obj(r, true), count = (int)arrlen(r->objs[obj].slots), at[3] = { 0, 1, 2 };
    bool ordered = count < 2 || order_of(r, obj, at);
    r->objs[out].len = count;
    r->objs[out].jumbled = !ordered;
    r->objs[out].order = ordered ? 0 : r->objs[obj].order;
    for (int i = 0; i < count && !r->left; i++) {
        const Slot s = r->objs[obj].slots[ordered ? at[i] : i];
        Val v = s.v;
        if (keys && s.name[1] == '@') {
            const Slot *key = r->objs[obj].keys ? slot_in(r, r->objs[obj].keys - 1, s.name) : NULL;
            v = key ? key->v : stop(r);
        } else if (keys) {
            v = key_named(s.name);
        }
        v = exact ? exact_copy(r, v) : lent_copy(r, v, true);   /* (who keeps it says so) */
        arrput(r->objs[out].slots, ((Slot){ element_name(r, i), v }));
    }
    return (Val){ .kind = V_OBJ, .obj = out };
}

/* The same for a map of which nothing is known: one entry, when there is any,
 * and nothing says how many come after it. `type`: of the values, NULL for
 * the keys. `named`: of the values, when the entries that turns ask for by name
 * follow it, for a loop. */
static Val first_entry(Run *r, int obj, const Iron_Type *type, const Iron_Type *named) {
    const bool some = has_entry(r, obj);
    const int out = new_obj(r, true);
    if (!some) return (Val){ .kind = V_OBJ, .obj = out };
    const Val v = type ? lent_copy(r, slot_get(r, obj, FIRST_ENTRY, type), true) : unknown(0);
    r->objs[out].len = -1;
    r->objs[out].picked = true;
    const int counts = counted_by(r, obj);
    if (counts >= 0) r->objs[out].as_many = length_of(r, counts).key;
    arrput(r->objs[out].slots, ((Slot){ "[0]", v }));
    const int of = named ? counts : -1;
    r->whole_used = true;
    for (ptrdiff_t i = 0; of >= 0 && i < arrlen(r->asked_for); i++) {
        const PathName is = r->asked_for[i];
        if (!has_named(r, of, &is, true, named)) continue;
        const Val in = type ? lent_copy(r, slot_get(r, obj, is.name, type), true) : key_named(is.name);
        arrput(r->objs[out].slots, ((Slot){ element_name(r, arrlen(r->objs[out].slots)), in }));
    }
    return (Val){ .kind = V_OBJ, .obj = out };
}

/* What `equals` or `hash` of a key gives: `key.equals(other)`. */
static Val key_method(Run *r, const Iron_Node *call, const Iron_ObjectDecl *od, const char *name, Val key, const Val *other) {
    if (!r->methods) r->methods = iron_method_index_new(r->program->decls, r->program->decl_count);
    int count = 0;
    const Iron_Node *m = (const Iron_Node *)iron_method_index_find(r->methods, od->name, name, &count);
    if (!m || count != 1 || iron_borrow_decl_is_foreign(m) || m->kind != IRON_NODE_METHOD_DECL || ((const Iron_MethodDecl *)m)->is_static) return stop(r);
    return run_with(r, call, (Val){ .kind = V_FUNC, .func = m, .frame = -1 }, &key, other, other ? 1 : 0);
}

/* Is the key all its own? What it has a handle to is also in the hands of the
 * other turns when `main` put it there, and no name leads to it. */
static bool own_key(const Run *r, int obj, int depth) {
    for (ptrdiff_t i = 0; i < arrlen(r->objs[obj].slots); i++) {
        const Val v = r->objs[obj].slots[i].v;
        if (v.kind == V_OBJ ? depth > 16 || !own_key(r, v.obj, depth + 1) : v.kind >= V_REF) return false;
    }
    return true;
}

/* The name of the entry that has the key `at`, an object, in a map or a set of
 * the turn: that of an equal one, as its own `hash` and `equals` say it, or a
 * new one. NULL: that is not known. */
static const char *entry_of(Run *r, const Iron_Node *call, int obj, const Iron_Type *type, Val at) {
    const Iron_Type *key = type->object.elem;
    const Obj o = r->objs[obj];
    const Iron_ObjectDecl *od = at.kind == V_OBJ && !at.may_be_null && key && key->kind == IRON_TYPE_OBJECT ? r->objs[at.obj].type : NULL;
    if (!od || !od->name || od->extends_name || od->generic_param_count > 0 || !r->program || !iron_borrow_whole_program(r->program) ||
        (r->in_main && !own_key(r, at.obj, 0)) || r->declaring || r->apart.on || ends_out(r, key) || !is_whole(r, obj) || arrlen(o.slots) > LIST_MAX)
        return NULL;
    const char *found = NULL;
    for (ptrdiff_t i = 0; o.keys && i < arrlen(r->objs[o.keys - 1].slots) && !r->left; i++) {
        const Slot in = r->objs[o.keys - 1].slots[i];
        const Val same = key_method(r, call, od, "equals", in.v, &at);
        if (r->left || same.kind != V_BOOL) return NULL;
        if (!same.n) continue;
        if (found) return NULL;   /* equal to two that are not equal: the one the table meets first */
        const Val a = key_method(r, call, od, "hash", in.v, NULL), b = r->left ? unknown(0) : key_method(r, call, od, "hash", at, NULL);
        if (r->left || a.kind != V_INT || b.kind != V_INT || a.n != b.n) return NULL;
        found = in.name;
    }
    if (r->left || found) return r->left ? NULL : found;
    char s[32];
    snprintf(s, sizeof(s), "[@%d]", ++r->orders);
    return iron_arena_strdup(r->arena, s, strlen(s));
}

/* The entry `name` of a map or a set has this key now. The one that was there
 * stays. */
static void keep_key(Run *r, int obj, const char *name, Val key) {
    if (r->left || key.kind != V_OBJ || name[1] != '@') return;
    if (!r->objs[obj].keys) {
        const int keys = new_obj(r, true);
        r->objs[obj].keys = keys + 1;
    }
    if (!slot_in(r, r->objs[obj].keys - 1, name)) arrput(r->objs[r->objs[obj].keys - 1].slots, ((Slot){ name, key }));
}

static void drop_key(Run *r, int obj, const char *name) {
    const int keys = r->objs[obj].keys - 1;
    const Slot *s = keys >= 0 ? slot_in(r, keys, name) : NULL;
    if (s) arrdel(r->objs[keys].slots, s - r->objs[keys].slots);
}

static void copy_each(Run *r, const Iron_Node *call, int obj, const Iron_Type *elem, int depth);

/* A method of a map or a set of the turn, whose entries are all known: the
 * one it asks for is `name` (NULL: not known). False when it is not one of
 * these. */
static bool in_table(Run *r, const Iron_MethodCallExpr *mc, int obj, const char *name, const Val *args, const Iron_Type *type, Val *v) {
    Slot *s = name ? slot_in(r, obj, name) : NULL;
    bool map = type->object.elem2 != NULL;
    *v = unknown(0);
    if (is_method(mc, "keys", 0) || is_method(mc, "values", 0)) {
        bool keys = !map || strcmp(mc->method, "keys") == 0;
        const Iron_Type *part = keys ? type->object.elem : type->object.elem2;
        *v = entries_of(r, obj, keys, copies_out(r, part));
        if (!r->left && copies_out(r, part)) copy_each(r, (const Iron_Node *)mc, v->obj, part, 0);
    } else if (is_method(mc, "len", 0)) {
        *v = number(arrlen(r->objs[obj].slots));
    } else if (!name) {
        return false;
    } else if (is_method(mc, "has", 1)) {
        *v = truth_of(s != NULL);
    } else if (map && !s && (is_method(mc, "get", 1) || is_method(mc, "find", 1))) {
        *v = strcmp(mc->method, "find") == 0 ? (Val){ .kind = V_NULL } : stop(r);   /* (it stops the program) */
    } else if (map && is_method(mc, "get_or", 2)) {
        *v = s ? s->v : args[1];
        if (s) copy_made(r, (const Iron_Node *)mc, *v, type->object.elem2);
        *v = r->left || ends_out(r, type) ? stop(r) : s ? copied(r, *v, true) : *v;
    } else if (is_method(mc, "remove", 1) || (!map && is_method(mc, "add", 1))) {
        bool add = strcmp(mc->method, "add") == 0;
        *v = truth_of(add ? !s : s != NULL);
        if (add && s) return true;   /* (the item that was there stays) */
        if (r->objs[obj].looped > 0 || (ends_out(r, type) && (r->objs[obj].shared || r->objs[obj].given))) {
            *v = stop(r);
        } else if (add) {
            wrote(r, obj, "#");
            r->objs[obj].order = ++r->orders;
            slot_put(r, obj, name, args[0].kind == V_OBJ && *name == '[' && name[1] == '@' ? truth_of(true) : args[0]);
            keep_key(r, obj, name, args[0]);
        } else if (s) {
            wrote(r, obj, "#");
            touched(r, obj);
            if (r->objs[obj].shared) stored(r, obj, name);
            seen_by_calls(r, obj, name);
            r->objs[obj].order = ++r->orders;
            s = slot_in(r, obj, name);
            Val was = s->v;
            arrdel(r->objs[obj].slots, s - r->objs[obj].slots);
            drop_key(r, obj, name);
            if (map && runs_blocks(r, type->object.elem2)) ends_now(r, (const Iron_Node *)mc, was, type->object.elem2);
        }
    } else {
        return false;
    }
    return true;
}

static bool ask_table(void *run, int obj, const Iron_Type *type, Iron_TableEntry **in);
static void put_table(Run *r, const Iron_TurnNumbers *t, int obj, const Iron_TableEntry *in, bool known, const Iron_Type *type);

/* A method of a map or a set of more numbers than have a slot each; false when
 * it is not one that is followed. */
static bool in_long_table(Run *r, const Iron_MethodCallExpr *mc, int obj, const Val *args, const Iron_Type *type, Val *v) {
    const Obj o = r->objs[obj];
    const bool map = type->object.elem2 != NULL, len = is_method(mc, "len", 0), has = is_method(mc, "has", 1), get = map && is_method(mc, "get", 1);
    const bool other = map && is_method(mc, "get_or", 2), put = map && is_method(mc, "put", 2), add = !map && is_method(mc, "add", 1), gone = is_method(mc, "remove", 1);
    *v = unknown(0);
    if (!o.entries || r->apart.on || (o.shared && o.reach > REACH_OWN) || !(len || has || get || other || put || add || gone)) return false;
    if (len) {
        *v = number(o.entry_count);
        return true;
    }
    long long key;
    if (args[0].kind == V_INT || args[0].kind == V_BOOL) key = args[0].n;
    else if (args[0].literal) key = (long long)args[0].key;
    else return false;
    int at = 0, end = o.entry_count;
    while (at < end) {
        int half = at + (end - at) / 2;
        if (o.entries[half].key < key) at = half + 1;
        else end = half;
    }
    const bool there = at < o.entry_count && o.entries[at].key == key;
    const Iron_NumberValue is = there ? o.entries[at].v : (Iron_NumberValue){ .kind = IRON_NUMBER_UNKNOWN };
    if (has) *v = truth_of(there);
    if (add || gone) *v = truth_of(there == gone);
    if ((get || other) && there && is.kind == IRON_NUMBER_KNOWN) *v = bare(type->object.elem2)->kind == IRON_TYPE_BOOL ? truth_of(is.n != 0) : number(is.n);
    if (other && !there) *v = args[1];
    if (get && !there) *v = stop(r);   /* (it stops the program) */
    if (!(put || (add && !there) || (gone && there))) return true;
    if (o.looped > 0 || !takes_numbers(r, obj)) {
        *v = stop(r);
        return true;
    }
    Iron_TableEntry *in = NULL;
    if (!ask_table(r, obj, type, &in)) {
        arrfree(in);
        *v = stop(r);
        return true;
    }
    wrote(r, obj, "#");
    Iron_TableEntry e = { .key = key };
    if (put) e.v = (Iron_NumberValue){ .kind = args[1].kind == V_INT || args[1].kind == V_BOOL ? IRON_NUMBER_KNOWN : IRON_NUMBER_UNKNOWN, .n = args[1].n };
    if (gone) arrdel(in, at);
    else if (there) in[at] = e;
    else arrins(in, at, e);
    put_table(r, NULL, obj, in, true, type);   /* (none was made by a loop) */
    arrfree(in);
    return true;
}

/* The list that a call was given, with what is in its elements now: for one
 * question about it. */
static Val list_as_given(Run *r, Val v, const Iron_Type *type) {
    Span s;
    if (!span_of(r, v, type, &s)) return unknown(0);
    if (s.count > LIST_MAX && is_number(s.elem)) return listed(r, &s);
    const int obj = new_obj(r, true);
    r->objs[obj].len = (int)s.count;
    for (long long k = 0; k < s.count && k < LIST_MAX && !r->left; k++) {
        const Val in = slot_get(r, s.obj, element_name(r, k), s.elem);
        arrput(r->objs[obj].slots, ((Slot){ element_name(r, k), in }));
    }
    return (Val){ .kind = V_OBJ, .obj = obj };
}

/* A built-in method of a list, a map, a set or a StringBuilder. */
static Val run_builtin(Run *r, const Iron_MethodCallExpr *mc, Val recv, bool changes) {
    const Iron_Type *type = behind(type_of(mc->object));
    const char *m = mc->method;
    if (recv.kind == V_VIEW && recv.as_given && type->kind == IRON_TYPE_ARRAY && !changes) recv = list_as_given(r, recv, type);
    if (recv.kind != V_REF && recv.kind != V_OBJ) {
        r->two_names |= r->reads && !r->pair;   /* (what was read is not told here, as of a list under a lock) */
        return changes ? stop(r) : unknown(0);
    }
    int obj = recv.obj;
    Val args[3];
    if (mc->arg_count > 3) return stop(r);
    if (type->kind == IRON_TYPE_ARRAY && mc->arg_count) {
        const Iron_Type *last = bare(type_of(mc->args[mc->arg_count - 1]));
        if (last && last->kind == IRON_TYPE_FUNC && !changes)
            return same_length(r, obj, type->array.elem) ? run_stage(r, mc, obj, type->array.elem) : stop(r);
    }
    for (int i = 0; i < mc->arg_count; i++) {
        const Iron_Type *t = bare(type_of(mc->args[i]));
        /* A function is kept, or else it runs where it is given. */
        const Iron_Type *in = type->kind == IRON_TYPE_ARRAY ? type->array.elem : type->kind != IRON_TYPE_OBJECT ? NULL
                            : type->object.elem2 ? type->object.elem2 : type->object.elem;
        in = bare(in);
        if (!t || (t->kind == IRON_TYPE_FUNC && !(changes && in && in->kind == IRON_TYPE_FUNC))) return stop(r);
        const bool asks = is_table(type) && i == 0 && !keeps_argument(mc, type, i);   /* a key, which is only looked at */
        if (copies_out(r, type_of(mc->args[i])) && !keeps_argument(mc, type, i) && !asks) return stop(r);
        args[i] = asks && copies_out(r, type_of(mc->args[i])) ? eval_as(r, mc->args[i], USE_LENT) : given(r, mc->args[i]);
        if (changes && (r->objs[recv.obj].shared || r->objs[recv.obj].given)) give(r, args[i]);
    }
    if (r->left) return unknown(0);
    bool list = type->kind == IRON_TYPE_ARRAY;
    bool map = type->kind == IRON_TYPE_OBJECT && type->object.elem2 != NULL;
    const Iron_Type *part = list ? type->array.elem : type->kind != IRON_TYPE_OBJECT ? NULL : map ? type->object.elem2 : type->object.elem;
    if (!same_at_any_time(r, obj, part ? "[0]" : "", part)) return stop(r);
    Val moved;
    if (!changes || list) slot_read(r, obj, "#");
    /* The entry or the element that is asked for, and is it surely that one? */
    const bool by_object = !list && is_table(type) && mc->arg_count && args[0].kind == V_OBJ && is_whole(r, obj);
    const bool others = !r->in_main && (r->objs[obj].shared || r->objs[obj].given);   /* (may have the table too) */
    const char *name = !mc->arg_count ? NULL : !by_object ? element_of(r, args[0]) : others && changes ? NULL : entry_of(r, (const Iron_Node *)mc, obj, type, args[0]);
    if (by_object && others && name && !slot_in(r, obj, name)) name = is_method(mc, "has", 1) ? name : NULL;   /* no entry of theirs has this name */
    const bool exact = by_object || (mc->arg_count && is_exact(args[0]));
    if (r->left) return unknown(0);
    /* What is copied out of a table that is not known may be when `main` was run. */
    if (is_table(type) && !is_whole(r, obj) && (copies_out(r, type->object.elem) || copies_out(r, type->object.elem2))) r->vague = true;
    if (!list && is_table(type) && is_whole(r, obj) && in_table(r, mc, obj, exact ? name : NULL, args, type, &moved)) return moved;
    if (!list && is_table(type) && r->objs[obj].entries && in_long_table(r, mc, obj, args, type, &moved)) return moved;
    if (map && is_method(mc, "values", 0) && runs_blocks(r, part) && is_open(r, obj)) {
        copy_made(r, (const Iron_Node *)mc, (Val){ .kind = V_OBJ, .obj = obj }, type);
        const int from = r->made_of == obj ? r->made_by : obj;   /* (as the blocks left them) */
        r->made_of = -1;
        return first_entry(r, from, part, NULL);
    }
    if (list && is_method(mc, "sum", 0)) return of_all(r, mc, obj, part, NULL);
    if (list && is_method(mc, "contains", 1)) return of_all(r, mc, obj, part, &args[0]);
    const Obj o = r->objs[obj];
    if (strcmp(m, "len") == 0)
        return o.len >= 0 && !o.lost ? number(o.len)
             : o.shared && !o.lost ? length_of(r, obj) : unknown(0);
    if (strcmp(m, "copy") == 0) {
        copy_made(r, (const Iron_Node *)mc, (Val){ .kind = V_OBJ, .obj = obj }, type);
        return copied(r, (Val){ .kind = V_OBJ, .obj = obj }, true);
    }
    if ((list && (strcmp(m, "get") == 0 || strcmp(m, "get_unchecked") == 0)) || (map && (strcmp(m, "get") == 0 || strcmp(m, "find") == 0))) {
        if (!name || o.lost || (!exact && !o.shared)) return unknown(0);
        if (list && args[0].kind == V_INT && (args[0].n < 0 || (o.len >= 0 && args[0].n >= o.len))) return (Val){ .kind = V_NULL };
        if (map && !o.shared && o.base < 0 && !slot_in(r, obj, name)) return (Val){ .kind = V_NULL };
        const Iron_Type *elem = list ? type->array.elem : type->object.elem2;
        if (o.len < 0 && !is_whole(r, obj)) asks_for(r, obj, name);
        if (list && is_one_word(elem)) slot_read(r, obj, name);
        Val v = slot_get(r, obj, name, elem);
        /* That of a map gives a copy. In a list the element stays where it is,
         * and what keeps it makes the copy (copy_kept). */
        if (map && copies_out(r, elem) && !iron_type_map_value_lends(elem)) {
            if (strcmp(m, "find") == 0 && !is_whole(r, obj)) return stop(r);
            copy_made(r, (const Iron_Node *)mc, v, elem);
            v = copied(r, v, true);
        } else if (map && copies_out(r, elem)) {
            v = lent_copy(r, v, false);
        }
        if (copies_out(r, elem)) {}
        else if (v.kind == V_OBJ && r->objs[v.obj].renews) v = copied(r, v, false);   /* (which a `copy` block changes) */
        else if (v.kind == V_OBJ && runs_blocks(r, elem)) {   /* it ends, and the element does not */
            int lies = v.obj;
            if (behind(elem)->kind == IRON_TYPE_INTERFACE || strcmp(m, "get_unchecked") == 0) return stop(r);
            v = copied(r, v, false);
            if (v.obj == lies) return stop(r);
        }
        if (o.len < 0 && (o.shared || o.base >= 0) && (v.kind == V_REF || v.kind == V_OBJ) && !v.may_be_null &&
            strcmp(m, "get_unchecked") != 0 && r->objs[v.obj].shared) {
            v.may_be_null = true;
            v.key = entry_key(r, v.obj);
        }
        return v;
    }
    if (is_method(mc, "has", 1) && is_table(type) && exact && !by_object) return has_key(r, obj, name, type);
    if (!changes) return unknown(0);
    if (strcmp(m, "view_mut") == 0 || strcmp(m, "spare") == 0) {
        /* (what is written through the view is not followed) */
        touched(r, obj);
        arrsetlen(r->objs[obj].slots, 0);
        r->objs[obj].lost = true;
        seen_by_calls(r, obj, NULL);
        return unknown(0);
    }
    bool ends = ends_out(r, type);
    if ((list && (strcmp(m, "set") == 0 || strcmp(m, "set_unchecked") == 0) && mc->arg_count == 2) ||
        (map && strcmp(m, "put") == 0 && mc->arg_count == 2)) {
        if (list && args[0].kind == V_INT && (args[0].n < 0 || (o.len >= 0 && args[0].n >= o.len))) return stop(r);
        if (map) wrote(r, obj, "#");
        if (!name || (!exact && !o.shared)) return stop(r);
        if (!map) wrote(r, obj, name);
        if (r->left) return unknown(0);
        const Slot *was = slot_in(r, obj, name);
        if (!was) r->objs[obj].order = ++r->orders;
        Val old = was ? was->v : (Val){ .kind = map && is_whole(r, obj) ? V_NULL : V_UNKNOWN };
        if (was && was->v.kind == V_OBJ && !(args[1].kind == V_OBJ && args[1].obj == was->v.obj)) {
            const int lay = was->v.obj;
            lies_there(r, lay, args[1], 0);
            replaced(r, lay, 0);
        }
        slot_put(r, obj, name, args[1]);
        if (by_object) keep_key(r, obj, name, args[0]);
        (void)taken_up(r, args[1]);
        if (ends && old.kind != V_NULL && (o.shared || o.given)) return stop(r);
        if (ends) ends_now(r, (const Iron_Node *)mc, old, part);
        return unknown(0);
    }
    /* The rest changes all of it. */
    wrote(r, obj, "#");
    if (r->left) return unknown(0);
    if (list && (on_numbers(r, mc, obj, args, true, &moved) || moves_elements(r, mc, obj, args, &moved))) {
        if (ends && (o.shared || o.given)) return stop(r);
        if (mc->arg_count == 2) (void)taken_up(r, args[1]);
        return moved;
    }
    if (list && strcmp(m, "push") == 0 && o.len >= 0 && !o.lost) {
        grows(r, obj);
        slot_put(r, obj, element_name(r, o.len), args[0]);
        (void)taken_up(r, args[0]);
        r->objs[obj].len++;
        touched(r, obj);
        r->objs[obj].many = o.many;
        return unknown(0);
    }
    if (r->objs[obj].looped > 0) return stop(r);
    if (list) grows(r, obj);
    touched(r, obj);
    if (r->left) return unknown(0);
    r->objs[obj].order = ++r->orders;
    r->objs[obj].jumbled = false;
    /* `take()` moves what it holds to another one, and leaves it empty. */
    bool cleared = ends && is_method(mc, "clear", 0);   /* (what was in it ends when it is empty) */
    bool take = (is_method(mc, "take", 0) || cleared) && !o.shared && !o.given && (!o.lost || o.entries);
    if (take) {
        r->objs[obj].many = o.many;   /* (which `touched` took away) */
        r->objs[obj].entries = o.entries;
        moved = lent_copy(r, (Val){ .kind = V_OBJ, .obj = obj }, true);
        r->objs[moved.obj].base = o.base;
        r->objs[moved.obj].type = o.type;
    }
    arrsetlen(r->objs[obj].slots, 0);
    r->objs[obj].many = NULL;
    r->objs[obj].entries = NULL;
    r->objs[obj].lost = true;
    r->objs[obj].whole = false;
    if (o.shared) stored(r, obj, ANY_ELEMENT);
    seen_by_calls(r, obj, NULL);
    if (take || (strcmp(m, "clear") == 0 && (!o.shared || r->in_main || r->start.known))) {
        r->objs[obj].from = -1;
        r->objs[obj].whole = is_table(type);
        r->objs[obj].lost = false;
        r->objs[obj].base = -1;
        r->objs[obj].keys = 0;
        if (list) r->objs[obj].len = 0;
        r->objs[obj].stirred = false;
    }
    if (take && cleared) {
        ends_now(r, (const Iron_Node *)mc, moved, type);
        return unknown(0);
    }
    if (take) return moved;
    return ends ? stop(r) : unknown(0);
}

static const Iron_ObjectDecl *type_behind(Run *r, int obj, const Iron_InterfaceDecl *d);
static bool is_variant(Run *r, Val v, const char *name);
static const char *payload_name(Run *r, const char *variant, int k);
static bool reads_element(const Iron_MethodCallExpr *mc);
static bool reads_lent_value(const Run *r, const Iron_MethodCallExpr *mc);

/* ── What a copy does ────────────────────────────────────────────────────── */

/* A `copy` block that others can see runs where the copy is made (#4044). A
 * value that is known to have the part with the block runs it there, whatever
 * its type says, so what the block writes is a write of the turn at that
 * place. The turn goes on with the new value as its blocks left it (#4049).
 *
 * The parts of a value are copied before its own block runs: the fields of an
 * object, the elements of a tuple and of a list from the first one on, those
 * of a list of an interface by their type, and the values of a map in any
 * order. turn_copy_order_matrix.py holds what is said here of each spelling,
 * how often a value is copied and in which order, against the compiled
 * program. */

static void copy_parts(Run *r, const Iron_Node *call, Val v, const Iron_Type *t, int depth);
/* The same as `v`, for its blocks to change. */
static Val exact_copy(Run *r, Val v) {
    const bool exact = r->exact;
    r->exact = true;
    v = lent_copy(r, v, true);
    r->exact = exact;
    return v;
}

/* The first element (or entry) `name` of the new list or map `obj`, of which
 * it is not known how many there are. Where its block did nothing and asked
 * nothing the others do nothing either. Else what they did is not known, and
 * neither is what others hold from here on (others_run). */
static void copy_first(Run *r, const Iron_Node *call, int obj, const char *name, const Iron_Type *elem, int depth) {
    const Iron_Type *is = bare(elem);
    const bool any = is && is->kind == IRON_TYPE_INTERFACE;   /* those lie by their type: it may not be the first that is copied */
    const int asked = asked_by_blocks(r), of = counted_by(r, obj);
    const Done was = done_before(r);
    const bool changed_around = r->own_changed, map = !r->objs[obj].list;
    r->own_changed = false;
    r->whole_used = true;
    /* (the last one is the first of all, which has no name) */
    for (ptrdiff_t i = 0; !r->left && i <= arrlen(r->asked_for); i++) {
        const PathName is = i < arrlen(r->asked_for) ? r->asked_for[i] : (PathName){ NULL, name };
        if (is.path && (of < 0 || !has_named(r, of, &is, map, elem))) continue;
        Apart around;
        apart_begin(r, any, NULL, &around);
        const Val v = slot_get(r, obj, is.name, elem);
        copy_parts(r, call, v, elem, depth + 1);
        apart_round(r, any, false);
        apart_end(r, any, &around);
    }
    const bool changed = r->own_changed;
    r->own_changed |= changed_around;
    if (did_nothing(r, &was, r->own_from ? r->own_from : obj) && asked_by_blocks(r) == asked && !changed) return;
    others_run(r, obj, elem, true);
    if (r->left || (!changed && !changes_copy(r, elem))) return;
    arrsetlen(r->objs[obj].slots, 0);
    r->objs[obj].lost = true;
}

/* The elements of the new list `obj`. In an order that is not known, each is
 * run on a copy of its own, and what that left is not known when a block
 * changed it. */
static void copy_each(Run *r, const Iron_Node *call, int obj, const Iron_Type *elem, int depth) {
    const Iron_Type *is = bare(elem);
    const int count = r->objs[obj].len;
    const bool any = r->objs[obj].jumbled || (is && is->kind == IRON_TYPE_INTERFACE && count != 1);
    if (r->objs[obj].lost) (void)stop(r);
    if (count < 0) {
        if (!r->left && has_element(r, obj, 0)) copy_first(r, call, obj, "[0]", elem, depth);
        return;
    }
    bool changes = false;
    Apart around;
    apart_begin(r, any, NULL, &around);
    r->objs[obj].looped++;
    for (int k = 0; !r->left && k < count; k++) {
        if (++r->steps > r->steps_max) (void)stop(r);
        Val v = element_at(r, obj, k, elem);
        if (!any) {
            copy_parts(r, call, v, elem, depth + 1);
            continue;
        }
        v = exact_copy(r, v);
        const int around = r->own_from;
        const bool changed_around = r->own_changed;
        r->own_from = v.kind == V_OBJ ? v.obj : 0;
        r->own_changed = false;
        copy_parts(r, call, v, elem, depth + 1);
        changes |= r->own_changed;
        r->own_from = around;
        r->own_changed |= changed_around;
        apart_round(r, any, false);
    }
    loop_done(r, obj);
    apart_end(r, any, &around);
    if (!changes) return;
    arrsetlen(r->objs[obj].slots, 0);
    r->objs[obj].lost = true;
}

/* The entries of `obj` are now the ones in the list `in`, which was made of
 * copies of them. When that lost them, it is not known which has what. */
static void put_entries(Run *r, int obj, int in) {
    for (ptrdiff_t i = 0; obj >= 0 && i < arrlen(r->objs[obj].slots); i++) {
        Val *v = &r->objs[obj].slots[i].v, now = unknown(0);
        for (ptrdiff_t k = 0; v->kind == V_OBJ && !r->objs[in].lost && k < arrlen(r->objs[in].slots); k++) {
            const Val is = r->objs[in].slots[k].v;
            if (is.kind == V_OBJ && r->objs[is.obj].base == v->obj) now = is;
        }
        if (v->kind == V_OBJ) *v = now;
    }
}

/* A copied table puts each copied key in: those the blocks made equal are one
 * entry there. */
static void keys_apart(Run *r, const Iron_Node *call, int in) {
    const int count = r->objs[in].len;
    if (count < 2 || r->left) return;
    if (count > 16 || r->objs[in].lost) (void)stop(r);
    for (int i = 0; i < count; i++)
        for (int k = 0; k < count && !r->left; k++) {
            const Val a = r->objs[in].slots[i].v, b = r->objs[in].slots[k].v;
            if (i == k) continue;
            const Iron_ObjectDecl *od = a.kind == V_OBJ && b.kind == V_OBJ ? r->objs[a.obj].type : NULL;
            const Val same = od && od->name ? key_method(r, call, od, "equals", a, &b) : unknown(0);
            if (same.kind != V_BOOL || same.n) (void)stop(r);
        }
}

/* Runs the `copy` blocks in `v`, of the type `t`, which is the new one. */
static void copy_parts(Run *r, const Iron_Node *call, Val v, const Iron_Type *t, int depth) {
    if (r->left || !has_copy_block(r, t)) return;
    t = bare(t);
    if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC)) return;   /* a handle more */
    if (!holds_some(r, v)) return;
    if (r->left || v.kind != V_OBJ || !t || !r->program || depth > 16 || r->objs[v.obj].ended || orders(t)) {
        (void)stop(r);
        return;
    }
    if (t->kind == IRON_TYPE_ARRAY) {
        copy_each(r, call, v.obj, t->array.elem, depth);
        return;
    }
    if (is_table(t)) {
        if (!is_whole(r, v.obj)) {   /* the entry that a loop comes to first is copied as any other */
            if (has_copy_block(r, t->object.elem)) (void)stop(r);
            else if (has_entry(r, v.obj)) copy_first(r, call, v.obj, FIRST_ENTRY, t->object.elem2, depth);
            return;
        }
        for (int keys = 1; keys >= 0 && !r->left; keys--) {
            const Iron_Type *part = keys ? t->object.elem : t->object.elem2;
            if (!has_copy_block(r, part)) continue;
            const Val in = entries_of(r, v.obj, keys, true);
            if (!r->left) copy_each(r, call, in.obj, part, depth);
            if (keys) keys_apart(r, call, in.obj);
            if (!r->left) put_entries(r, keys ? r->objs[v.obj].keys - 1 : v.obj, in.obj);
        }
        return;
    }
    if (t->kind == IRON_TYPE_TUPLE) {
        for (int k = 0; k < t->tuple.elem_count && !r->left; k++)
            if (has_copy_block(r, t->tuple.elem_types[k]))
                copy_parts(r, call, slot_get(r, v.obj, element_name(r, k), t->tuple.elem_types[k]), t->tuple.elem_types[k], depth + 1);
        return;
    }
    if (t->kind == IRON_TYPE_ENUM) {
        const Iron_EnumDecl *ed = t->enu.decl;
        for (int i = 0; ed && t->enu.variant_payload_types && i < ed->variant_count && !r->left; i++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
            const Iron_Type **types = (const Iron_Type **)t->enu.variant_payload_types[i];
            bool runs = false;
            for (int k = 0; ev && ev->name && types && k < ev->payload_count; k++) runs |= has_copy_block(r, types[k]);
            if (!runs) continue;
            const int of = r->objs[v.obj].variant ? v.obj : counted_by(r, v.obj);   /* (who says which one it is) */
            if (of < 0) {
                (void)stop(r);
                return;
            }
            r->content = true;
            const bool is = is_variant(r, (Val){ .kind = V_OBJ, .obj = of }, ev->name);
            r->content = false;
            if (!is) continue;
            for (int k = 0; k < ev->payload_count && !r->left; k++)
                if (has_copy_block(r, types[k])) copy_parts(r, call, slot_get(r, v.obj, payload_name(r, ev->name, k), types[k]), types[k], depth + 1);
            return;
        }
        return;
    }
    const Iron_ObjectDecl *od = t->kind == IRON_TYPE_INTERFACE ? type_behind(r, v.obj, t->interface.decl) : r->objs[v.obj].type;
    if (r->left || !od || !od->name || od->extends_name || od->generic_param_count > 0) {
        (void)stop(r);
        return;
    }
    for (int i = 0; i < od->field_count && !r->left; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *ft = f && f->resolved_type ? f->resolved_type : f ? f->field_type_cached : NULL;
        if (!ft || !f->name) (void)stop(r);
        else if (has_copy_block(r, ft)) copy_parts(r, call, slot_get(r, v.obj, f->name, ft), ft, depth + 1);
    }
    for (int i = 0; i < r->program->decl_count && !r->left; i++) {
        const Iron_MethodDecl *m = (const Iron_MethodDecl *)r->program->decls[i];
        if (!m || m->kind != IRON_NODE_METHOD_DECL || !m->is_copy || !m->type_name || strcmp(m->type_name, od->name) != 0) continue;
        (void)run_function(r, call, (Val){ .kind = V_FUNC, .func = (const Iron_Node *)m, .frame = -1 }, &v, NULL, 0);
        return;
    }
}

/* Was nothing asked but whether values hold something, and do they? */
static bool only_there(const Run *r) {
    for (ptrdiff_t i = 0; i < arrlen(r->assumed); i++)
        if (!r->assumed[i].content || !r->assumed[i].value) return false;
    return true;
}

/* `v`, of the type `t`, is copied here. Who keeps the copy asks for it next
 * (copied). */
static int times_come(Run *r);

static void copy_made(Run *r, const Iron_Node *call, Val v, const Iron_Type *t) {
    r->made_of = -1;
    if (r->left || !copies_out(r, t) || !holds_some(r, v) || r->left) return;
    const Iron_Type *is = bare(t);
    if (is && (is->kind == IRON_TYPE_RC || is->kind == IRON_TYPE_WEAK_RC)) return;
    if (v.kind != V_OBJ) {
        (void)stop(r);
        return;
    }
    value_read(r, v.obj);
    const Val own = exact_copy(r, v);
    if (r->left) return;
    const int around = r->own_from;
    const bool changed_around = r->own_changed;
    r->own_from = own.obj;
    r->own_changed = false;
    const Done was = done_before(r);
    copy_parts(r, call, own, t, 0);
    if (did_nothing(r, &was, own.obj) && r->quiet && !r->in_main && !arrlen(r->world) && only_there(r) &&
        (!r->start.known || times_come(r) == 1))   /* (another call may have something else there) */
        arrput(*r->quiet, call);
    r->own_from = around;
    r->own_changed |= around && changed_around;
    r->made_of = v.obj;   /* (a block may have copied something itself) */
    r->made_by = own.obj;
}

/* What `e` gave is kept in another place. */
static void copy_kept(Run *r, const Iron_Node *e, Val v) {
    e = without_address(e);
    r->made_of = -1;
    const Iron_Type *t = type_of(e);
    if (r->left || (!is_place(e) && !(e->kind == IRON_NODE_METHOD_CALL && reads_element((const Iron_MethodCallExpr *)e)))) return;
    if (copies_out(r, t) && !iron_type_holds_interface(t) && !iron_type_nocopy_part(t)) copy_made(r, e, v, t);
}

/* The new list `obj` was made of a part of another one. */
static void copy_span(Run *r, const Iron_Node *call, int obj, const Iron_Type *elem) {
    if (!r->left && copies_out(r, elem)) copy_each(r, call, obj, elem, 0);
}

/* What a clock says, or a random number: it is not known, and another one each
 * time. The turns ask alike, so the k-th that each asks for is one question:
 * `if Time.now_ms() % 2 == 0` may be so in every turn. */
static Val read_out_of(Run *r) {
    /* (Where the answers of two turns are weighed, each has its own.) */
    const bool own = r->weighs && !r->in_main;
    Val v = unknown(name_of(61, (uint64_t)++r->readings, r->in_main ? 2 : own ? 3 + (uint64_t)r->turn : r->recalls ? UINT64_MAX : 1));
    v.mask = bit_of(v.key);
    v.drawn = !own;
    return v;
}

/* `Time.now_ms()`: a whole number of the clock, and which clock; NULL: it is none. */
static const char *clock_of(const Iron_Node *call) {
    static const char *const names[] = { "now_ms", "now_ns", "unix_ms" };
    const Iron_MethodCallExpr *mc = call->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)call : NULL;
    const Iron_Node *of = mc ? without_address(mc->object) : NULL;
    for (size_t i = 0; mc && mc->method && of && of->kind == IRON_NODE_IDENT && strcmp(((const Iron_Ident *)of)->name, "Time") == 0 && i < sizeof(names) / sizeof(*names); i++)
        if (strcmp(mc->method, names[i]) == 0) return names[i];
    return NULL;
}

static bool from_library(const Iron_Node *decl) { return decl && iron_stdlib_origin_classify(decl->span.filename) == 1; }

static Iron_LibraryValue for_library(Run *r, Val v) {
    Iron_LibraryValue is = { .is = IRON_LIBRARY_NOTHING };
    if (v.kind == V_INT || v.kind == V_BOOL) is.is = IRON_LIBRARY_NUMBER, is.n = v.n;
    else if (v.kind == V_UNKNOWN && v.real) is.is = IRON_LIBRARY_REAL, is.real = real_of(v), is.rough = v.rough;
    else if ((is.text = ascii_of(r, v)) != NULL) is.is = IRON_LIBRARY_TEXT;
    return is;
}

/* What a function of the library gave, which is of the type `t`; false: that is not known. */
static bool from_calculated(Run *r, const Iron_LibraryValue *is, const Iron_Type *t, Val *v) {
    if (is->is == IRON_LIBRARY_NUMBER) *v = bare(t) && bare(t)->kind == IRON_TYPE_BOOL ? truth_of(is->n != 0) : number(is->n);
    else if (is->is == IRON_LIBRARY_REAL) *v = rough_real(is->real, is->rough);
    else if (is->is == IRON_LIBRARY_TEXT) *v = written(r, is->text, strlen(is->text));
    else if (is->is == IRON_LIBRARY_LIST) {
        const int obj = new_obj(r, true);
        for (int i = 0; i < is->count; i++) slot_put(r, obj, element_name(r, i), written(r, is->parts[i], strlen(is->parts[i])));
        r->objs[obj].len = is->count;
        *v = (Val){ .kind = V_OBJ, .obj = obj };
    }
    return is->is != IRON_LIBRARY_NOTHING;
}

/* `Math.sqrt(x)`. */
static bool is_math(const Iron_Node *call, const Iron_Node *decl) {
    const Iron_MethodCallExpr *mc = call->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)call : NULL;
    const Iron_Node *of = mc ? without_address(mc->object) : NULL;
    return of && of->kind == IRON_NODE_IDENT && strcmp(((const Iron_Ident *)of)->name, "Math") == 0 && from_library(decl);
}

/* What something is a reading of: two of one thing are not each what they like (as_related).
 * `of`: the function that was asked. `which`: the turn that read the clock, or the name of the file or of the
 * variable. `more`: the number of the reading, or the name of what `env_or` gives else. */
typedef struct { const char *of; long long which; uint64_t more; } Reading;

/* What came from outside the program: it may be any value of its type from `low` to `high`
 * (names; 0: no bound), whatever others are that are no reading of the same. */
static void term_outside(Run *r, uint64_t key, const Iron_Type *type, uint64_t low, uint64_t high, Reading is) {
    const Iron_Type *t = bare(type);
    const Iron_TermKind kind = !t ? IRON_TERM_NONE : t->kind == IRON_TYPE_BOOL ? IRON_TERM_FLAG : t->kind == IRON_TYPE_STRING ? IRON_TERM_WORD
                             : iron_type_is_float(t) ? IRON_TERM_REAL : iron_turn_fits(t, -1) ? IRON_TERM_NUMBER : IRON_TERM_NONE;
    if (kind != IRON_TERM_NONE && type->kind != IRON_TYPE_NULLABLE)
        term_put(r, key, (Iron_TurnTerm){ .kind = kind, .part = IRON_PART_OUTSIDE, .a = low, .b = high, .c = is.more, .type = t, .path = is.of, .n = is.which });
}

static uint64_t term_real(Run *r, double is) {
    const Val v = real(is);
    term_known(r, v);
    return v.key;
}

/* What the turn itself reads of a clock, or draws. Where one answer is for all turns, `t > 2` and then
 * `t < 1000` are about one number of each (#4284). */
static void term_drawn(Run *r, uint64_t key, const Iron_Node *call, const Iron_LibraryValue *args, int argc) {
    const char *name = call->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)call)->method : NULL;
    const bool math = name && is_math(call, iron_borrow_call_target(r->table, call));
    if (clock_of(call)) term_outside(r, key, type_of(call), term_number(r, 0), 0, (Reading){ name, r->weighs || r->in_main ? r->turn : EACH_TURNS, (uint64_t)r->readings });
    else if (math && argc == 0 && strcmp(name, "random") == 0) term_outside(r, key, type_of(call), term_real(r, 0), term_real(r, nextafter(1, 0)), (Reading){ 0 });
    else if (math && argc == 2 && strcmp(name, "random_int") == 0 && args[0].is == IRON_LIBRARY_NUMBER && args[1].is == IRON_LIBRARY_NUMBER)
        term_outside(r, key, type_of(call), term_number(r, args[0].n), term_number(r, args[1].n), (Reading){ 0 });
    else if (math && argc == 2 && strcmp(name, "random_float") == 0 && args[0].is == IRON_LIBRARY_REAL && args[1].is == IRON_LIBRARY_REAL)
        term_outside(r, key, type_of(call), term_real(r, args[0].real), term_real(r, args[1].real), (Reading){ 0 });
}

/* `IO.file_exists(path)`: a function of the library that only looks at what is outside the
 * program. `same`: it gives the same when it is given the same. What changes something there is
 * none of these: of turns that make one directory or take one file away, one alone succeeds. */
static bool looks_outside(const Iron_Node *call, const Iron_Node *decl, bool *same) {
    static const struct { const char *of, *name; bool same; } some[] = {
        { "IO", "file_exists", true },   { "IO", "is_dir", true },         { "IO", "_read", true },
        { "IO", "_read_range", true },   { "IO", "_read_line", false },    { "IO", "_input_ended", false },
        { "OS", "has_env", true },       { "OS", "env_or", true },         { "OS", "pid", true },
        { "OS", "cpu_count", true },     { "FileHandle", "_error_code", false }, { "FileHandle", "_error_count", false },
    };
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
    const Iron_Node *of = without_address(mc->object);
    if (!of || of->kind != IRON_NODE_IDENT || !from_library(decl)) return false;
    for (size_t i = 0; i < sizeof(some) / sizeof(*some); i++) {
        if (strcmp(mc->method, some[i].name) != 0 || strcmp(((const Iron_Ident *)of)->name, some[i].of) != 0) continue;
        *same = some[i].same;
        return true;
    }
    return false;
}

static Val from_outside(Run *r, const Iron_Node *call, const Iron_Node *decl, Iron_Node *const *args, int argc, bool same) {
    uint64_t key = name_of(63, (uint64_t)(uintptr_t)decl | 1, 1), first = 0, last = 0;
    for (int i = 0; i < argc; i++) {
        const Val v = eval_as(r, args[i], USE_UNSURE);
        if (i == 0) first = key_of(r, v);
        else if (is_string(type_of(args[i]))) term_known(r, v), last = v.key;
        key = name_of(64, key, key_of(r, v));
    }
    if (r->left) return unknown(0);
    const Val v = same && key ? unknown(key) : read_out_of(r);
    if (same || r->weighs || r->in_main || r->way) {   /* (on a way to the loop it has to be told that it may be anything: may_be_any) */
        const char *name = ((const Iron_MethodCallExpr *)call)->method;
        const bool counts = strcmp(name, "pid") == 0 || strcmp(name, "cpu_count") == 0;   /* (from one on) */
        const bool other = strcmp(name, "file_exists") == 0 || strcmp(name, "is_dir") == 0 || strcmp(name, "has_env") == 0 || strcmp(name, "env_or") == 0;
        term_outside(r, v.key, type_of(call), counts ? term_number(r, 1) : 0, 0, other && same ? (Reading){ name, (long long)(first >> 1), last } : (Reading){ 0 });
    }
    return v;
}

/* What a function that is not followed gives: nothing happens in it when it
 * is `steady` and changes nothing of what it is given. One that `passes` gives
 * something else each time. */
static Val unseen(Run *r, const Iron_Node *call, const Iron_BorrowSummary *s, Iron_Node *const *args, int argc) {
    bool quiet = s && (s->steady || s->passes) && !s->runs_unknown && !s->unfollowed_call;
    for (int i = 0; quiet && i < s->param_count; i++)
        quiet = !s->params[i].writes && !s->params[i].changes && !s->params[i].shared_writes && !s->params[i].moves;
    if (!quiet) return stop(r);
    uint64_t key = name_of(14, (uint64_t)(uintptr_t)s | 1, 1);
    Iron_LibraryValue has[2] = { { .is = IRON_LIBRARY_NOTHING }, { .is = IRON_LIBRARY_NOTHING } };
    uint64_t in[2] = { 0, 0 };
    for (int i = 0; i < argc; i++) {
        if (!is_scalar(type_of(args[i]))) return stop(r);
        const Val v = eval_as(r, args[i], USE_UNSURE);
        if (i < 2) has[i] = for_library(r, v), in[i] = key_of(r, v);
        term_known(r, v);
        key = name_of(15, key, key_of(r, v));
    }
    if (r->left || !is_scalar(type_of(call))) return unknown(0);
    if (s->steady && argc && argc <= 2 && is_math(call, iron_borrow_call_target(r->table, call))) {
        Val v;
        const Iron_LibraryValue is = iron_turn_math(((const Iron_MethodCallExpr *)call)->method, has, argc);
        if (from_calculated(r, &is, type_of(call), &v)) return v;
        term_call(r, key, joined(r, "Math.", ((const Iron_MethodCallExpr *)call)->method), in[0], in[1], 0, type_of(call));
        return unknown(key);
    }
    Val v = s->steady ? unknown(key) : read_out_of(r);
    v.natural = clock_of(call) != NULL;
    if (!s->steady && (r->in_main ? !clock_of(call) && argc + !is_int(type_of(call)) > 0 : r->weighs || (r->recalls && r->worlds))) {
        term_drawn(r, v.key, call, has, argc);
        return v;
    }
    /* (one number for all turns: what a turn reads of a clock is its own) */
    /* A clock is never less than none, and may say any other number. What a function
     * gives that was told a range, `Random.int_range(0, 1)`, may not. */
    const char *clock = clock_of(call);
    if (is_int(type_of(call)) && (s->steady || r->in_main))
        term_put(r, v.key, clock ? (Iron_TurnTerm){ .kind = IRON_TERM_LENGTH, .part = IRON_PART_ANY, .type = type_of(call), .path = r->task_objs || r->beside ? NULL : clock, .n = r->readings }
                                  : (Iron_TurnTerm){ .kind = IRON_TERM_NUMBER, .part = s->passes && argc == 0 ? IRON_PART_ANY : IRON_PART_VALUE, .type = type_of(call) });
    return v;
}

/* `Hold(a, b)`: its `init` on a new object. */
static Val construct(Run *r, const Iron_Node *call, Iron_Node *const *args, int argc) {
    const Iron_Type *t = behind(type_of(call));
    if (is_lock(t)) return new_lock(r, args, argc);
    if (is_crew(t)) return new_crew(r, t, args, argc);
    if (orders_by_hand(t)) return new_sync(r, t, args, argc);
    if (!t || t->kind != IRON_TYPE_OBJECT || orders(t)) return stop(r);
    int obj = new_obj(r, false);
    Val v = { .kind = V_OBJ, .obj = obj };
    if (t->object.decl && t->object.decl->generic_param_count == 0) r->objs[obj].type = t->object.decl;
    r->objs[obj].lent = iron_type_nocopy_part(t) != NULL;
    r->objs[obj].built = iron_type_reaches_builder(t);
    r->objs[obj].renews = r->blocks && iron_borrow_copy_block_in(t);
    r->objs[obj].whole = is_table(t);
    if (iron_builtin_receiver_use(t, "len") != IRON_RECEIVER_UNKNOWN) return argc ? stop(r) : v;
    const Iron_Node *init = iron_borrow_call_target(r->table, call);
    const Iron_ObjectDecl *od = t->object.decl;
    if (!init && od && !od->extends_name && od->field_count == argc && !iron_borrow_decl_is_foreign((const Iron_Node *)od)) {
        /* No `init`: the fields, in their order. */
        for (int i = 0; i < argc && !r->left; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            Val in = given(r, args[i]);
            if (!f || !f->name) return stop(r);
            slot_put(r, obj, f->name, in);
            (void)taken_up(r, in);   /* it ends with this one */
        }
        if (runs_blocks(r, t)) made_one(r, v, t);
        return v;
    }
    if (!init || init->kind != IRON_NODE_METHOD_DECL || iron_borrow_decl_is_foreign(init) || !((const Iron_MethodDecl *)init)->is_init)
        return stop(r);
    ptrdiff_t temps = arrlen(r->temps);
    (void)run_function(r, call, (Val){ .kind = V_FUNC, .func = init, .frame = -1 }, &v, args, argc);
    consumed(r, call, temps, arrlen(r->temps));
    if (runs_blocks(r, t)) made_one(r, v, t);
    return v;
}

/* Which object is behind the interface: the one that was made there, or else
 * each that declares to be one, which is asked for as a value is. */
static const Iron_ObjectDecl *type_behind(Run *r, int obj, const Iron_InterfaceDecl *d) {
    if (!r->program || !iron_borrow_whole_program(r->program)) return NULL;
    if (!r->methods) r->methods = iron_method_index_new(r->program->decls, r->program->decl_count);
    while (!r->objs[obj].type && r->objs[obj].base >= 0) obj = r->objs[obj].base;
    if (r->objs[obj].type) return r->objs[obj].type;
    if (!r->objs[obj].shared || !d || !d->name || iron_stdlib_origin_classify(d->span.filename) == 1 ||
        iron_borrow_is_library_stub(d->span.filename))
        return NULL;
    int count = 0;
    Iron_ObjectDecl **all = iron_method_index_implementors(r->methods, d->name, &count);
    for (int i = 0; i < count; i++)
        if (!all[i] || !all[i]->name || all[i]->is_patch || all[i]->extends_name || all[i]->generic_param_count > 0 ||
            iron_borrow_is_library_stub(all[i]->span.filename))
            return NULL;
    uint64_t of = hash_str(36, r->objs[obj].path) | 1;
    for (int i = 0; i < count; i++) {
        ptrdiff_t asked = arrlen(r->assumed), all_asked = arrlen(r->world);
        bool is = i + 1 == count || assume_of(r, name_of(37, of, (uint64_t)i + 1), ASK_EQUAL, of, i, about_place(of));
        if (r->left) return NULL;
        for (ptrdiff_t k = asked; k < arrlen(r->assumed); k++) r->assumed[k].type = true;
        for (ptrdiff_t k = all_asked; k < arrlen(r->world); k++) r->world[k].type = true;
        if (!is) continue;
        r->objs[obj].type = all[i];
        return all[i];
    }
    return NULL;
}

/* Is the object behind the value of the type `t` of the type `want`? (An
 * interface: does it implement it?) */
static bool is_type(Run *r, Val v, const Iron_Type *t, const Iron_Type *want) {
    t = behind(t);
    want = behind(want);
    if (r->left || !t || !want || (v.kind == V_NULL) || !is_there(r, v)) return false;
    const Iron_ObjectDecl *is = (v.kind != V_OBJ && v.kind != V_REF) || r->left ? NULL
                              : t->kind == IRON_TYPE_INTERFACE ? type_behind(r, v.obj, t->interface.decl)
                              : t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!is || is->extends_name || is->generic_param_count > 0 || r->left) {
        (void)stop(r);
        return false;
    }
    if (want->kind == IRON_TYPE_OBJECT && want->object.decl) return want->object.decl == is;
    int count = 0;
    Iron_ObjectDecl **all = NULL;
    if (want->kind == IRON_TYPE_INTERFACE && want->interface.decl && r->methods)
        all = iron_method_index_implementors(r->methods, want->interface.decl->name, &count);
    else
        (void)stop(r);
    for (int i = 0; i < count; i++)
        if (all[i] == is) return true;
    return false;
}

static bool same_length(Run *r, int obj, const Iron_Type *elem) {
    return same_at_any_time(r, obj, elem ? "[0]" : "", elem);
}

/* `m.put(1, j)`, `m.remove(k)`: does it do something to one entry alone, and is it told which? `entry`: the one that
 * is there; NULL: none is. */
static bool one_entry(Run *r, const Iron_MethodCallExpr *mc, Val of, const Slot **entry) {
    if (!is_table(behind(type_of(mc->object))) || (!is_method(mc, "put", 2) && !is_method(mc, "remove", 1)) || (of.kind != V_OBJ && of.kind != V_REF)) return false;
    const Obj *o = &r->objs[of.obj];
    /* (it is calculated here and once more when the entry is looked up) */
    if ((mc->args[0]->kind != IRON_NODE_STRING_LIT && !is_plain(mc->args[0], 0)) || o->lost || o->jumbled || o->base >= 0) return false;
    for (ptrdiff_t i = 0; i < arrlen(o->slots); i++)
        if (is_vague(o->slots[i].name)) return false;
    const Val key = eval(r, mc->args[0]);
    const char *name = is_exact(key) ? element_of(r, key) : NULL;
    if (name && !r->left) *entry = slot_in(r, of.obj, name);
    return name && !r->left;
}

static Val eval_method(Run *r, const Iron_Node *e) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    const Iron_Node *decl = iron_borrow_call_target(r->table, e);
    const Iron_BorrowSummary *s = decl ? iron_borrow_summary_of(r->table, decl) : NULL;
    bool seen = decl && !iron_borrow_decl_is_foreign(decl);
    Iron_Node **args = mc->args;
    int argc = mc->arg_count;
    const Iron_Node *object = mc->object;
    if (!mc->method) return stop(r);
    if (named_type(object)) {
        const Iron_Type *t = behind(type_of(e));
        if (is_lock(t) && !seen && strcmp(mc->method, "new") == 0) return new_lock(r, args, argc);
        if (orders_by_hand(t) && strcmp(mc->method, "new") == 0) return new_sync(r, t, args, argc);
        if (!seen && t && t->kind == IRON_TYPE_OBJECT && !orders(t) && argc == 0 &&
            iron_builtin_receiver_use(t, "len") != IRON_RECEIVER_UNKNOWN)
        {
            int obj = new_obj(r, false);   /* `StringBuilder.new()`, `Map()` */
            r->objs[obj].whole = is_table(t);
            return (Val){ .kind = V_OBJ, .obj = obj };
        }
        /* `Time.now_ms()`, `Math.sqrt(x)`: nothing of it is in view, and it
         * orders no turns. */
        /* (why what this turn read last is no number) */
        if (!seen && r->parsed.kind == V_INT && argc == 0 && strcmp(mc->method, "_parse_status") == 0 && from_library(decl)) return r->parsed;
        bool same;
        if (!seen && decl && looks_outside(e, decl, &same)) return from_outside(r, e, decl, args, argc, same);
        if (!seen && s && s->passes) return unseen(r, e, s, args, argc);
        if (!seen || decl->kind != IRON_NODE_METHOD_DECL) return stop(r);
        if (((const Iron_MethodDecl *)decl)->is_static)
            return run_function(r, e, (Val){ .kind = V_FUNC, .func = decl, .frame = -1 }, NULL, args, argc);
        if (((const Iron_MethodDecl *)decl)->is_init)   /* `T.of(k)`: an `init` with a name */
            return ends_out(r, type_of(e)) ? stop(r) : construct(r, e, args, argc);
        if (argc == 0) return stop(r);
        object = args[0];
        args++, argc--;
    }
    if (orders_by_hand(type_of(object))) return object == mc->object ? by_hand(r, mc) : stop(r);
    if (is_task(type_of(object))) {
        if (strcmp(mc->method, "take") != 0 || argc) return stop(r);
        const Val v = eval(r, without_address(object));
        if (!r->left && arrlen(r->waiting) && !leaves(r, object)) waiting_end(r, v);
        if (!r->left) handle_moves(r, e, v);
        return v;
    }
    if (orders(type_of(object))) return object == mc->object ? lock_method(r, mc) : stop(r);
    ptrdiff_t temps = arrlen(r->temps);
    const bool pointer = is_pointer(type_of(object));
    /* `copy` reads an element out of its list, as a name does. */
    bool read = mc->method && strcmp(mc->method, "copy") == 0 && lent_in_list(object);
    Val recv = pointer ? read_pointer(r, object) : eval_as(r, without_address(object), read || mc->moves_binding || mc->moves_payload || mc->moves_match_result ? USE_UNSURE : USE_LENT);
    if (r->left) return unknown(0);
    if (pointer && !seen && behind(pointed(type_of(object)))->kind != IRON_TYPE_INTERFACE) return stop(r);   /* (a pointer runs the methods of an object) */
    /* `hs.pop()`, `hs.clear()`: what is taken out ends somewhere else, or here. */
    if (arrlen(r->waiting) && has_tasks(type_of(object)) && strcmp(mc->method, "push") != 0 && strcmp(mc->method, "insert") != 0 && strcmp(mc->method, "len") != 0 &&
        !(is_table(behind(type_of(object))) && iron_builtin_receiver_use(behind(type_of(object)), mc->method) == IRON_RECEIVER_READ)) {
        const Slot *entry = NULL;
        /* (`b = a.take()`: they wait on with the new owner) */
        if (mc->moves_binding && behind(type_of(object))->kind == IRON_TYPE_OBJECT && recv.kind == V_OBJ && leaves(r, object)) parts_move(r, recv);
        else if ((is_dynamic_list(type_of(object)) || is_table(behind(type_of(object)))) && is_method(mc, "take", 0)) parts_move(r, recv);   /* (it is empty then) */
        else if (one_entry(r, mc, recv, &entry)) {
            if (entry) waiting_end(r, entry->v);
        }
        else if (!takes_handle(r, mc, recv)) waiting_end(r, recv);
        if (r->left) return unknown(0);
    }
    /* A view of all of a list is the list, for as long as it is used. */
    if ((mc->intrinsic == IRON_INTR_LIST_VIEW || mc->intrinsic == IRON_INTR_LIST_VIEW_MUT) && argc == 0 &&
        (recv.kind == V_REF || recv.kind == V_OBJ) && r->objs[recv.obj].list && !r->objs[recv.obj].lost)
        return viewed(r, recv.obj);
    if (mc->intrinsic == IRON_INTR_LIST_VIEW && argc == 0 && recv.kind == V_VIEW && recv.as_given) {
        recv.as_given = false;
        return recv;
    }
    if (mc->intrinsic && is_view(type_of(object))) return view_method(r, mc, recv);
    if (mc->intrinsic || mc->is_builtin_to_string) {
        if (!is_scalar(type_of(object))) return stop(r);
        char digits[32];
        const char *text = argc ? NULL : text_of(r, recv, bare(type_of(object)), digits, sizeof(digits));
        if (text && mc->is_builtin_to_string) return written(r, text, strlen(text));
        if (text && mc->intrinsic == IRON_INTR_STRING_BYTES) {
            int obj = new_obj(r, true), n = (int)strlen(text);
            for (int i = 0; i < n; i++) slot_put(r, obj, element_name(r, i), number((unsigned char)text[i]));
            r->objs[obj].len = n;
            return viewed(r, obj);
        }
        uint64_t key = name_of(16, hash_str(17, mc->method) | 1, key_of(r, recv));
        for (int i = 0; i < argc; i++) {
            if (!is_scalar(type_of(args[i]))) return stop(r);
            key = name_of(18, key, key_of(r, eval_as(r, args[i], USE_UNSURE)));
        }
        return unknown(is_scalar(type_of(e)) ? key : 0);
    }
    if (mc->is_builtin_copy && !seen && arrlen(r->temps) > temps) {
        /* One with no name is not copied, but moved. */
        if (recv.kind == V_OBJ && temp_of(r, recv) >= temps) return arrlen(r->temps) == temps + 1 ? recv : stop(r);
    }
    if (mc->moves_binding || mc->moves_payload || mc->moves_match_result) {
        /* The one it is moved to ends now, and the name it had does not. */
        if (runs_blocks(r, type_of(object)) && !(mc->moves_binding && moved_on(r, recv))) return stop(r);
        return recv;
    }
    bool handle = recv.kind == V_REF;
    if (handle && !seen && (strcmp(mc->method, "copy") == 0 || strcmp(mc->method, "weak") == 0)) {
        const Iron_Type *t = bare(type_of(object));
        if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC)) {
            recv.weak |= strcmp(mc->method, "weak") == 0;
            return recv;
        }
    }
    if (handle && !seen && strcmp(mc->method, "shared") == 0) {
        /* A weak handle may outlive the object. */
        if (r->objs[recv.obj].ended) return stop(r);
        recv.weak = false;
        if (!recv.may_be_null) {
            recv.may_be_null = true;
            recv.key = name_of(19, key_of(r, recv), 1);
        }
        /* Another turn may have ended it under a lock that this one took. */
        if (arrlen(r->taken)) recv.key = 0;
        return recv;
    }
    Iron_ReceiverUse use = iron_builtin_receiver_use(type_of(object), mc->method);
    if (!seen && use != IRON_RECEIVER_UNKNOWN) return run_builtin(r, mc, recv, use == IRON_RECEIVER_CHANGED);
    if (mc->is_builtin_copy && !seen) {
        if (recv.kind != V_OBJ) return stop(r);
        const Iron_Node *of = without_address(object);
        bool handle, element;
        int deep;
        way_to(of, &handle, &element, &deep);
        /* (an element of a list with no name was copied out of it already) */
        const bool copies = (is_place(of) && !(element && !handle && of->kind == IRON_NODE_FIELD_ACCESS)) || handle || (of->kind == IRON_NODE_METHOD_CALL && (reads_element((const Iron_MethodCallExpr *)of) || reads_lent_value(r, (const Iron_MethodCallExpr *)of))) ||
                            (of->kind == IRON_NODE_FIELD_ACCESS && iron_type_holds_interface(type_of(object)));
        if (copies) copy_made(r, e, recv, type_of(object));
        const bool moved = !copies && of->kind == IRON_NODE_FIELD_ACCESS && copies_out(r, type_of(object));   /* out of what has no name */
        Val own = moved ? lent_copy(r, recv, true) : copied(r, recv, true);
        if (moved && own.kind == V_OBJ && changes_copy(r, type_of(object))) {   /* (it is copied when the whole owns something: #4126) */
            arrsetlen(r->objs[own.obj].slots, 0);
            r->objs[own.obj].lost = true;
        }
        /* What a part was copied out of ends there. It was made last, and what
         * was lent to make it lasts as long as the whole expression. */
        if (arrlen(r->temps) > temps + 1 && by_number(object)) return stop(r);
        if (arrlen(r->temps) > temps) {
            Temp t = arrpop(r->temps);
            if (!t.late || t.odd || t.guard || iron_type_nocopy_part(t.type)) return stop(r);
            arrput(r->temps, ((Temp){ .v = own, .guard = true }));
            ends_now(r, (const Iron_Node *)mc, t.v, t.type);
            if (!r->left) (void)arrpop(r->temps);
        }
        return own;
    }
    /* `s.to_float()` and `s.to_float_or(1.0)`, which are written in Iron. */
    const bool or_else = is_method(mc, "to_float_or", 1);
    if ((or_else || is_method(mc, "to_float", 0)) && is_string(type_of(object)) && decl && from_library(decl)) {
        const char *text = ascii_of(r, recv);
        const Iron_LibraryValue no = or_else ? for_library(r, eval(r, args[0])) : (Iron_LibraryValue){ .is = IRON_LIBRARY_NOTHING };
        const Iron_LibraryValue is = text ? iron_turn_to_real(text, &no) : (Iron_LibraryValue){ .is = IRON_LIBRARY_NOTHING };
        Val v;
        if (r->left) return unknown(0);
        if (!from_calculated(r, &is, type_of(e), &v)) return or_else ? unknown(0) : stop(r);
        if (or_else) return v;
        const int obj = new_obj(r, false);
        r->objs[obj].variant = "Ok";
        slot_put(r, obj, payload_name(r, "Ok", 0), v);
        return (Val){ .kind = V_OBJ, .obj = obj };
    }
    if (is_scalar(type_of(object)) && decl && !seen) {
        /* A method of a number or a string, whose body is native. */
        if (!s || !s->steady) return stop(r);
        char digits[32];
        const char *text = argc ? NULL : text_of(r, recv, bare(type_of(object)), digits, sizeof(digits));
        if (text && strcmp(mc->method, "to_string") == 0) return written(r, text, strlen(text));
        text = is_string(type_of(object)) && from_library(decl) ? ascii_of(r, recv) : NULL;
        Iron_LibraryValue has[2] = { { .is = IRON_LIBRARY_NOTHING }, { .is = IRON_LIBRARY_NOTHING } };
        uint64_t key = name_of(40, (uint64_t)(uintptr_t)s | 1, key_of(r, recv)), in[3] = { key_of(r, recv), 0, 0 };
        for (int i = 0; i < argc; i++) {
            Val v = eval_as(r, args[i], USE_UNSURE);
            if (i < 2) has[i] = for_library(r, v);
            const uint64_t is = is_scalar(type_of(args[i])) ? key_of(r, v) : 0;
            key = name_of(41, key, is);
            if (i < 2) in[i + 1] = is;
            term_known(r, v);
        }
        if (is_string(type_of(object)) && from_library(decl) && argc <= 2 && is_scalar(type_of(e))) {
            term_known(r, recv);
            term_call(r, key, mc->method, in[0], in[1], in[2], bare(type_of(e))->kind == IRON_TYPE_BOOL ? NULL : bare(type_of(e)));
        }
        if (strcmp(mc->method, "_parse_int") == 0) r->parsed = text ? number(iron_turn_parse_status(text)) : unknown(0);
        if (text && argc <= 2 && !r->left) {
            Val v;
            const Iron_LibraryValue is = iron_turn_text(mc->method, text, has, argc, TEXT_MAX, r->arena);
            if (from_calculated(r, &is, type_of(e), &v)) return v;
        }
        return is_scalar(type_of(e)) ? unknown(key) : unknown(0);
    }
    const Iron_Type *in = behind(pointed(type_of(object)));
    if (in && in->kind == IRON_TYPE_INTERFACE && (recv.kind == V_OBJ || recv.kind == V_REF) && !recv.may_be_null) {
        const Iron_ObjectDecl *is = type_behind(r, recv.obj, in->interface.decl);
        int count = 0;
        decl = is && !r->left ? (const Iron_Node *)iron_method_index_find(r->methods, is->name, mc->method, &count) : NULL;
        seen = decl && count == 1 && !iron_borrow_decl_is_foreign(decl) && !((const Iron_MethodDecl *)decl)->is_static;
        if (!seen) return stop(r);
    } else if (in && in->kind == IRON_TYPE_INTERFACE) {
        return stop(r);
    }
    if (!seen || decl->kind != IRON_NODE_METHOD_DECL || !in) return stop(r);
    if (recv.kind == V_NULL) return stop(r);
    if ((((const Iron_MethodDecl *)decl)->is_readonly || ((const Iron_MethodDecl *)decl)->is_pure) && (recv.kind == V_OBJ || recv.kind == V_REF) && !r->objs[recv.obj].built &&
        !is_lent_in_place(r, (Val){ .kind = V_OBJ, .obj = recv.obj }) && !(handle && iron_type_nocopy_part(in))) {
        /* It has the object as it was at the call, which runs no block. */
        bool renews = r->objs[recv.obj].renews;
        int of = recv.obj;
        r->objs[of].renews = false;
        r->handing = true;
        recv = lent_copy(r, (Val){ .kind = V_OBJ, .obj = of }, false);
        r->handing = false;
        r->objs[of].renews = r->objs[recv.obj].renews = renews;
    }
    /* `o.go(set(o, 1))`: `self` is the place, and here the object that lay there.
     * When another one is put there, what it holds is not known. */
    const int lent = recv.kind == V_OBJ && !r->objs[recv.obj].shared && !r->objs[recv.obj].in_call ? recv.obj : -1;
    if (lent >= 0) r->objs[lent].in_call = true;
    const Val gives = run_function(r, e, (Val){ .kind = V_FUNC, .func = decl, .frame = -1 }, &recv, args, argc);
    if (lent >= 0) r->objs[lent].in_call = false;
    return gives;
}

/* `for x in xs parallel` is `for i in range(len(xs)) parallel { val x = xs[i]`
 * by now (typecheck.c): the names that puts there have no symbol. */
static bool is_built_in(const Iron_Ident *id) {
    return id->resolved_sym ? !id->resolved_sym->decl_node : strcmp(id->name, "range") == 0 || strcmp(id->name, "len") == 0;
}

/* `noise()` on the way to the loop, of a function that changes nothing and asks a
 * clock: when the ways are too many it is passed over, and gives any number. (One
 * that is told by what it is given, `less(n)`, is followed.) */
static bool pass_value(Run *r, const Iron_Node *e, const Iron_Node *decl, Iron_Node *const *args, int argc, Val *v) {
    const Iron_BorrowSummary *s = r->ahead && !r->declaring && is_scalar(type_of(e)) ? iron_borrow_summary_of(r->table, decl) : NULL;
    if (!s || s->steady || !iron_borrow_only_passes(r->table, decl) || s->runs_unknown || s->unfollowed_call || s->locks || s->by_hand || s->touches_guarded ||
        s->writes_globals || s->incomplete || s->calls_foreign || s->written_global_count > 0 || s->changed_global_count > 0) return false;
    for (int i = 0; i < s->param_count; i++)
        if (s->params[i].writes || s->params[i].changes || s->params[i].shared_writes || s->params[i].moves) return false;
    for (int i = 0; i < argc; i++)
        if (!is_scalar(type_of(args[i]))) return false;
    r->passed = true;
    if (!r->passes) return false;
    for (int i = 0; i < argc; i++) (void)eval_as(r, args[i], USE_UNSURE);
    *v = read_out_of(r);
    if (is_int(type_of(e))) term_put(r, v->key, (Iron_TurnTerm){ .kind = IRON_TERM_NUMBER, .part = IRON_PART_VALUE, .type = type_of(e) });
    return true;
}

/* Is the function read before the arguments? One in a field is, and one that
 * a null check found in a `var` (#4337); every other callee that is a value
 * comes last: what an expression does (iron_flow_callee_last), and a name,
 * which an argument may have given another function. */
static bool callee_first(const Iron_CallExpr *ce) {
    const Iron_Node *of = ce->callee;
    while (of && of->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)of)->is_value_copy)
        of = ((const Iron_MethodCallExpr *)of)->object;   /* (`f.copy()` is `f`) */
    const Iron_Ident *id = of && of->kind == IRON_NODE_IDENT ? (const Iron_Ident *)of : NULL;
    if (!id) return !iron_flow_callee_last(ce);
    return id->resolved_sym && id->resolved_sym->type && id->resolved_sym->type->kind == IRON_TYPE_NULLABLE;
}

/* Does a function of the program only read and calculate, as far as its
 * summary says? */
static bool changes_nothing(Run *r, const Iron_Node *decl) {
    const Iron_BorrowSummary *s = decl ? iron_borrow_summary_of(r->table, decl) : NULL;
    if (!s || s->runs_unknown || s->unfollowed_call || s->locks || s->by_hand || s->touches_guarded || s->writes_globals || s->incomplete || s->calls_foreign ||
        s->written_global_count > 0 || s->changed_global_count > 0) return false;
    for (int i = 0; i < s->param_count; i++)
        if (s->params[i].writes || s->params[i].changes || s->params[i].shared_writes || s->params[i].moves) return false;
    return true;
}

typedef struct { Run *r; bool pointer, changes; } PointerArgument;

static bool pointer_argument_visit(Iron_Visitor *v, Iron_Node *n) {
    PointerArgument *a = v->ctx;
    const Iron_Type *t = bare(type_of(n));
    a->pointer |= t && t->kind == IRON_TYPE_PTR;
    switch ((int)n->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_BOOL_LIT: case IRON_NODE_STRING_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_NULL_LIT:
        case IRON_NODE_IDENT: case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX: case IRON_NODE_BINARY:
            break;
        case IRON_NODE_UNARY: a->changes |= ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_TOK_TRY; break;
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: {
            const Iron_Node *decl = iron_borrow_call_target(a->r->table, n);
            Iron_Node *const *params = !decl ? NULL : decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->params
                                     : decl->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)decl)->params : NULL;
            const int count = !params ? 0 : decl->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)decl)->param_count : ((const Iron_MethodDecl *)decl)->param_count;
            for (int i = 0; i < count; i++) {
                const Iron_Type *to = bare(((const Iron_Param *)params[i])->resolved_type);
                a->pointer |= to && to->kind == IRON_TYPE_PTR;
            }
            const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
            const bool reads = mc ? !decl && mc->method && iron_builtin_receiver_use(type_of(mc->object), mc->method) == IRON_RECEIVER_READ
                                  : ((const Iron_CallExpr *)n)->is_primitive_cast;
            a->changes |= !reads && !changes_nothing(a->r, decl);
            break;
        }
        default: a->changes = true;
    }
    return !a->changes;
}

/* Is a pointer on the way to the value of the argument, which a turn may not
 * be followed through (pointer_to), and nothing else but reading? Then the
 * callee, which runs after it, finds all as it is. */
static bool reads_through_pointer(Run *r, Iron_Node *e, const Iron_Type *to) {
    to = bare(to);
    PointerArgument a = { .r = r, .pointer = to && to->kind == IRON_TYPE_PTR };
    Iron_Visitor v = { &a, pointer_argument_visit, NULL };
    iron_ast_walk(e, &v);
    return a.pointer && !a.changes;
}

/* What a turn has now, for an argument that may not be followed to its end
 * (reads_through_pointer): it changes nothing, so there is no more to put
 * back. */
typedef struct {
    ptrdiff_t bindings, frames, held, taken, defers, ends, temps, waiting;
    int depth;
    bool left, over_pointers;
    Val result;
    const Iron_Type *gives;
    const Iron_Node *call, *callee;
} Reached;

static Reached reached(const Run *r) {
    return (Reached){ arrlen(r->bindings), arrlen(r->frames), arrlen(r->held), arrlen(r->taken), arrlen(r->defers), arrlen(r->ends), arrlen(r->temps),
                      arrlen(r->waiting), r->depth, r->left, r->over_pointers, r->result, r->gives, r->call, r->callee };
}

/* The turn goes on from there; false when it may not. */
static bool goes_on_from(Run *r, const Reached *was) {
    if (was->left || r->steps > r->steps_max || arrlen(r->waiting) != was->waiting || arrlen(r->taken) != was->taken || arrlen(r->frames) < was->frames ||
        arrlen(r->bindings) < was->bindings || arrlen(r->held) < was->held || arrlen(r->defers) < was->defers || arrlen(r->ends) < was->ends ||
        arrlen(r->temps) < was->temps) return false;
    arrsetlen(r->bindings, was->bindings);
    arrsetlen(r->frames, was->frames);
    arrsetlen(r->held, was->held);
    arrsetlen(r->defers, was->defers);
    arrsetlen(r->ends, was->ends);
    arrsetlen(r->temps, was->temps);
    r->depth = was->depth;
    r->result = was->result;
    r->gives = was->gives;
    r->call = was->call;
    r->callee = was->callee;
    r->over_pointers = was->over_pointers;
    r->left = false;
    return true;
}

/* `pick(k)(n)`: the call of a function that is a value. */
static Val call_value(Run *r, const Iron_Node *e) {
    const Iron_CallExpr *ce = (const Iron_CallExpr *)e;
    const int argc = ce->arg_count;
    if (callee_first(ce)) {
        const Val f = eval(r, ce->callee);
        if (r->left || f.kind != V_FUNC || iron_borrow_decl_is_foreign(f.func)) return stop(r);
        return run_function(r, e, f, NULL, ce->args, argc);
    }
    /* What it is given is known by its type: a function with a `var`
     * parameter is no value (E0395). */
    const Iron_Type *type = bare(type_of(ce->callee));
    if (!type || type->kind != IRON_TYPE_FUNC || type->func.param_count != argc) return stop(r);
    Val *given = iron_arena_alloc(r->arena, (size_t)(argc + 1) * sizeof(*given), _Alignof(Val));
    Binding *pointers = iron_arena_alloc(r->arena, (size_t)(argc + 1) * sizeof(*pointers), _Alignof(Binding));
    if (!given || !pointers) return stop(r);
    const bool over = r->over_pointers;
    const ptrdiff_t pending = arrlen(r->pending);
    bool lost = false;
    for (int i = 0; i < argc; i++) arrput(r->pending, ((Binding){ .v = unknown(0) }));
    for (int i = 0; i < argc; i++) {
        if (!r->joint && orders_by_hand(type_of(ce->args[i]))) return stop(r);
        pointers[i] = (Binding){ .decl = NULL };
        given[i] = unknown(0);
        const Iron_Type *to = type->func.param_types[i];
        const Reached was = reached(r);
        r->over_pointers = true;
        if (is_pointer(to)) (void)pointer_to(r, ce->args[i], &pointers[i]);
        else given[i] = argument(r, ce->args[i], to);
        r->over_pointers = over;
        if (r->left) {
            if (!reads_through_pointer(r, ce->args[i], to) || !goes_on_from(r, &was)) return unknown(0);
            lost = true;
            continue;
        }
        if (is_pointer(to)) {
            r->pending[pending + i] = pointers[i];
            continue;
        }
        waiting_end(r, given[i]);
        r->pending[pending + i].v = given[i];
    }
    const Val f = eval(r, ce->callee);
    for (int i = 0; i < argc; i++) {   /* (as the later ones and the callee left them) */
        if (is_pointer(type->func.param_types[i])) pointers[i] = r->pending[pending + i];
        else given[i] = r->pending[pending + i].v;
    }
    arrsetlen(r->pending, pending);
    if (r->left || lost || f.kind != V_FUNC || iron_borrow_decl_is_foreign(f.func)) return stop(r);
    return run_given(r, e, f, NULL, (Given){ .args = ce->args, .made = given, .pointers = pointers, .types = type->func.param_types, .count = argc });
}

static Val eval_call(Run *r, const Iron_Node *e, Use use) {
    const Iron_CallExpr *ce = (const Iron_CallExpr *)e;
    if (ce->desugared) return eval(r, ce->desugared);
    if (ce->is_primitive_cast) {
        if (ce->arg_count != 1 || !is_scalar(type_of(ce->args[0]))) return stop(r);
        Val v = eval_as(r, ce->args[0], use == USE_LENT ? use : USE_VALUE);
        long long n;
        if (v.kind == V_INT && iron_turn_converted(v.n, type_of(e), &n)) return number(n);
        const Iron_Type *t = type_of(e);
        if (t && iron_type_is_float(t)) {   /* (it is rounded as the program does) */
            const bool small = t->kind == IRON_TYPE_FLOAT32;
            if (v.kind == V_INT) return real(small ? (double)(float)v.n : (double)v.n);
            if (v.kind == V_UNKNOWN && v.real) return rough_real(small ? (double)(float)real_of(v) : real_of(v), v.rough);
        }
        if (t && v.kind == V_UNKNOWN && v.real && !iron_type_is_float(t)) {   /* (towards zero) */
            const double d = real_of(v), near = round(d);
            if (fabs(d) < 9e18 && !(v.rough && fabs(d - near) <= 1e-9 * fabs(d) + 1e-12) && iron_turn_fits(t, (long long)d)) return number((long long)d);
        }
        const Val to = computed(name_of(20 + (t ? (uint64_t)t->kind : 0), asked_key(r, v), 1), v, v);
        if (t && t->kind != IRON_TYPE_STRING && t->kind != IRON_TYPE_BOOL) term_call(r, to.key, IRON_CALL_CAST, asked_key(r, v), 0, 0, t);
        return to;
    }
    if (named_type(ce->callee)) return construct(r, e, ce->args, ce->arg_count);
    const Iron_Node *decl = iron_borrow_call_target(r->table, e);
    if (!decl) decl = iron_borrow_bound_callee(e);
    if (decl) {
        if (decl->kind != IRON_NODE_FUNC_DECL) return stop(r);
        if (iron_borrow_decl_is_foreign(decl)) return unseen(r, e, iron_borrow_summary_of(r->table, decl), ce->args, ce->arg_count);
        Val v;
        if (pass_value(r, e, decl, ce->args, ce->arg_count, &v)) return v;
        return run_function(r, e, (Val){ .kind = V_FUNC, .func = decl, .frame = -1 }, NULL, ce->args, ce->arg_count);
    }
    const Iron_Ident *id = ce->callee && ce->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)ce->callee : NULL;
    if (id && id->name && is_built_in(id)) {
        /* A function of the language. */
        bool prints = strcmp(id->name, "print") == 0 || strcmp(id->name, "println") == 0;
        if (strcmp(id->name, "len") == 0 && ce->arg_count == 1) {
            Val v = eval_as(r, ce->args[0], USE_UNSURE);
            if (!r->left && v.kind == V_VIEW && v.as_given) return number(v.count);
            if (r->left || (v.kind != V_REF && v.kind != V_OBJ) || !r->objs[v.obj].list || r->objs[v.obj].lost) return unknown(0);
            const Iron_Type *of = behind(type_of(ce->args[0]));
            if (!same_length(r, v.obj, !of ? NULL : of->kind == IRON_TYPE_ARRAY ? of->array.elem : of->kind == IRON_TYPE_VIEW ? of->view.elem : NULL))
                return stop(r);
            const Obj *o = &r->objs[v.obj];
            return o->len >= 0 ? number(o->len) : o->shared ? length_of(r, (int)(o - r->objs)) : unknown(0);
        }
        bool least = strcmp(id->name, "min") == 0, most = strcmp(id->name, "max") == 0;
        uint64_t key = name_of(21, hash_str(22, id->name) | 1, 1);
        Val v[2] = { unknown(0), unknown(0) };
        for (int i = 0; i < ce->arg_count; i++) {
            if (!is_scalar(type_of(ce->args[i]))) return stop(r);
            Val a = eval_as(r, ce->args[i], USE_LENT);
            if (i < 2) v[i] = a;
            key = name_of(23, key, key_of(r, a));
        }
        if ((least || most) && ce->arg_count == 2 && v[0].kind == V_INT && v[1].kind == V_INT)
            return (v[0].n < v[1].n) == least ? v[0] : v[1];
        if (least && ce->arg_count == 2 && key && (v[0].kind == V_INT) != (v[1].kind == V_INT)) {
            Val a = unknown(key);
            a.capped = true;
            a.n = v[0].kind == V_INT ? v[0].n : v[1].n;
            return a;
        }
        return prints ? unknown(0) : least || most ? unknown(key) : stop(r);
    }
    return call_value(r, e);
}

/* The payload `k` of a variant. */
static const char *payload_name(Run *r, const char *variant, int k) {
    char s[24];
    snprintf(s, sizeof(s), "[%d]", k);
    return joined(r, variant, s);
}

/* Does the enum hold this variant? One that is not known is asked for. */
static bool is_variant(Run *r, Val v, const char *name) {
    if (r->objs[v.obj].variant) return strcmp(r->objs[v.obj].variant, name) == 0;
    uint64_t of = r->objs[v.obj].shared ? hash_str(33, r->objs[v.obj].path) | 1 : 0, which = hash_str(34, name) | 1;
    if (of) term_place(r, of, IRON_TERM_WORD, IRON_PART_VARIANT, &r->objs[v.obj], r->objs[v.obj].path, NULL);
    r->there = true;
    const bool is = assume_of(r, name_of(32, of, which), ASK_EQUAL, of, (long long)(which >> 2), about_place(of));
    r->there = false;
    return is;
}

/* `try e`: the value of the `Ok`, or else the function returns the `Err`,
 * which leaves the statement as an end of the turn does (run_statement). */
static Val tried(Run *r, const Iron_UnaryExpr *u, Val v) {
    const Iron_Type *t = bare(type_of(u->operand));
    if (r->left || v.kind != V_OBJ || !t || t->kind != IRON_TYPE_ENUM || !t->enu.decl || ends_out(r, t)) return stop(r);
    /* The payload of a result with no name is moved out of it, that of
     * another one is copied. */
    const bool moves = !runs_blocks(r, t) || taken_up(r, v);
    /* What the expression only read from until here ends before it goes on. */
    for (ptrdiff_t i = arrlast(r->frames).temps; i < arrlen(r->temps); i++)
        if (r->temps[i].late) return stop(r);
    bool ok = is_variant(r, v, "Ok");
    if (r->left) return unknown(0);
    const char *variant = ok ? "Ok" : "Err";
    const Iron_Type *type = NULL;
    for (int i = 0; i < t->enu.decl->variant_count; i++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[i];
        if (ev && ev->name && strcmp(ev->name, variant) == 0 && t->enu.variant_payload_types && t->enu.variant_payload_types[i])
            type = t->enu.variant_payload_types[i][0];
    }
    Val in = type && type->kind != IRON_TYPE_VOID ? slot_get(r, v.obj, payload_name(r, variant, 0), type) : unknown(0);
    if (r->left) return unknown(0);
    if (!moves && copies_out(r, type)) {
        if (!ok) return stop(r);
        copy_made(r, (const Iron_Node *)u, in, type);
        in = copied(r, in, true);
    }
    if (ok && runs_blocks(r, type)) made_one(r, in, type);
    if (ok || r->left) return in;
    int obj = new_obj(r, false);
    r->objs[obj].variant = "Err";
    slot_put(r, obj, payload_name(r, "Err", 0), in);
    if (r->left) return unknown(0);
    r->result = (Val){ .kind = V_OBJ, .obj = obj };
    r->left = r->tried = true;
    return unknown(0);
}

/* A task runs from where it is started to its end, which is an order it may
 * have: nothing keeps it from that. The guards that are held then may end
 * before it does, and count as held. Its handle has what it returned. */

static bool is_dynamic_list(const Iron_Type *t) {
    t = bare(t);
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0;
}

static bool captured_own(Run *r, const Iron_CaptureEntry *c, int i, Val v, bool copied_now, int *own);

/* May what the task captured end with the task, in a way that others see? It
 * has no list of its own, and a function that captured nothing that ends
 * runs no block either, whatever others of its type do. */
static bool ends_with_task(Run *r, const Iron_CaptureEntry *c) {
    if (!ends_out(r, c->type) || is_dynamic_list(c->type)) return false;
    const int at = c->sym && c->sym->decl_node ? binding_of(r, c->sym) : NOT_KNOWN;
    const Iron_Node *d = at < 0 ? NULL : c->sym->decl_node;
    const bool stays_so = d && (d->kind == IRON_NODE_VAL_DECL || (d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var));
    if (!stays_so || binding_at(r, at)->is_place) return true;
    const Val v = binding_at(r, at)->v;
    return v.kind != V_FUNC || v.count;
}

/* `given`: one more than the object that has what it captured, when it was not started at once. */
static Val task_done(Run *r, const Iron_SpawnStmt *t, int around, int given) {
    if (!t->body || r->declaring || r->frames == NULL || arrlen(r->frames) >= CALLS_MAX) return stop(r);
    if (t->pool_expr && t->pool_expr->kind != IRON_NODE_IDENT) return stop(r);
    /* It has a copy of a `val` that it names, which ends with it, and handles.
     * A `var` and a value of an interface it reads where they are. */
    Val copy = { .kind = V_NULL };
    const Iron_Type *copy_type = NULL;
    int own = given;
    for (int i = 0; !given && i < t->capture_count; i++) {
        if (iron_borrow_copy_block_in(t->captures[i].type)) {
            const Iron_Symbol *of = t->captures[i].sym;
            int at = of && of->decl_node ? binding_of(r, of) : NOT_KNOWN;
            if (at == OUTSIDE && is_dynamic_list(t->captures[i].type)) continue;   /* (it reads that one, which no task ends) */
            const bool outer = at == OUTSIDE && copies_capture(&t->captures[i]), name = at >= 0 && !binding_at(r, at)->is_place;
            const Val v = name ? binding_at(r, at)->v : outer ? slot_get(r, root_of(r, of, t->captures[i].type), "", t->captures[i].type) : unknown(0);
            if ((name || outer) && copies_capture(&t->captures[i])) copy_made(r, (const Iron_Node *)t, v, t->captures[i].type);
            if (!captured_own(r, &t->captures[i], i, v, name || outer, &own)) return stop(r);
        }
        if (!ends_with_task(r, &t->captures[i])) continue;
        const Iron_Symbol *of = t->captures[i].sym;
        const Iron_Type *is = bare(t->captures[i].type);
        if (is && (is->kind == IRON_TYPE_INTERFACE || (of && of->decl_node && of->decl_node->kind == IRON_NODE_VAR_DECL))) continue;
        int at = of && of->decl_node ? binding_of(r, of) : NOT_KNOWN;
        Val v = at >= 0 && !binding_at(r, at)->is_place ? binding_at(r, at)->v : unknown(0);
        if (at == OUTSIDE && !is_global(of->decl_node)) v = slot_get(r, root_of(r, of, t->captures[i].type), "", t->captures[i].type);
        if (v.kind == V_REF) continue;
        if (v.kind != V_OBJ || copy_type || r->objs[v.obj].list) return stop(r);
        copy = copied(r, v, false);
        copy_type = t->captures[i].type;
    }
    Val before = r->result;
    const Iron_Type *gave = r->gives;
    int task_objs = r->task_objs;
    arrput(r->frames, ((Frame){ .first = (int)arrlen(r->bindings), .temps = (int)arrlen(r->temps), .depth = r->depth, .id = ++r->frame_ids, .below = around }));
    bind_own(r, t->captures, t->capture_count, own);
    r->task_objs = (int)arrlen(r->objs);
    r->result = (Val){ .kind = V_NULL };
    r->gives = NULL;
    if (before.kind >= V_REF) arrput(r->temps, ((Temp){ .v = before, .guard = true }));
    Go go = run_block(r, t->body);
    if (before.kind >= V_REF && !r->left) (void)arrpop(r->temps);
    Val v = go == GO_RETURN ? r->result : unknown(0);
    const Iron_Type *gives = go == GO_RETURN ? r->gives : NULL;
    if (arrlast(r->frames).kept) keep_frame(r, (int)arrlen(r->frames) - 1, false);
    arrsetlen(r->bindings, arrlast(r->frames).first);
    (void)arrpop(r->frames);
    r->task_objs = task_objs;
    r->gives = gave;
    int obj = new_obj(r, false);
    arrput(r->objs[obj].slots, ((Slot){ TASK_RESULT, v }));
    r->objs[obj].task = true;
    Val handle = { .kind = V_OBJ, .obj = obj };
    if (gives && !r->left) arrput(r->temps, ((Temp){ .v = handle, .type = gives }));   /* it ends with the handle, or where it is awaited */
    r->result = (Val){ .kind = V_NULL };
    ends_now(r, (const Iron_Node *)t, copy, copy_type);
    r->result = before;
    return r->left ? unknown(0) : handle;
}

/* A number, or a handle to a lock or an atomic: the task has its own (starts_later). */
static bool goes_along(Val v) { return v.kind <= V_BOOL || ((v.kind == V_SYNC || v.kind == V_LOCK) && !v.may_be_null); }

/* Has the task its own copy of it, which was made where it started (takes_along)? */
static bool is_taken_along(const Run *r, const Iron_CaptureEntry *c) { return r->outlives && !r->ahead && copies_capture(c); }

/* A turn starts a task that runs later. It has its own copies of what it names, and a `copy`
 * block that makes one runs now, under the locks that the turn has here. */
static bool takes_along(Run *r, const Iron_SpawnStmt *t, int obj) {
    for (int i = 0; i < t->capture_count && !r->left; i++) {
        const Iron_CaptureEntry *c = &t->captures[i];
        if (!is_taken_along(r, c)) continue;
        const Iron_Symbol *of = c->sym;
        const int at = of && of->decl_node ? binding_of(r, of) : NOT_KNOWN;
        if (at >= 0 && at < IN_ENV && binding_at(r, at)->pointer) continue;   /* (the pointer is never changed, and the task reads what is there then) */
        if (at != OUTSIDE && (at < 0 || binding_at(r, at)->is_place)) return false;
        const bool block = iron_borrow_copy_block_in(c->type);
        if (at == OUTSIDE && !block) continue;   /* (it is there for as long as the turn) */
        Val v = at == OUTSIDE ? slot_get(r, root_of(r, of, c->type), "", c->type) : binding_at(r, at)->v;
        if (block) copy_made(r, (const Iron_Node *)t, v, c->type);
        if (v.kind == V_OBJ) v = copied(r, v, true);
        arrput(r->objs[obj].slots, ((Slot){ element_name(r, i), v }));
    }
    return !r->left;
}

/* What the task captured ends before a handle that ends with the block `depth` does, or is
 * another one in the next round by then. So it does not wait that long. (It has the number
 * of a `val` as it was: starts_later.) */
static bool handle_outlives(const Run *r, const Iron_SpawnStmt *t, int depth) {
    if (depth < 0) depth = arrlast(r->frames).depth + 1;   /* (one with no handle may run until after the function) */
    for (int i = 0; i < t->capture_count; i++) {
        const Iron_Symbol *of = t->captures[i].sym;
        const int at = of && of->decl_node ? binding_of(r, of) : NOT_KNOWN;
        if (at >= 0 && binding_at((Run *)r, at)->pointer && binding_at((Run *)r, at)->depth > depth) return true;   /* (what it leads to may end, too) */
        if (at < 0 || binding_at((Run *)r, at)->is_place || binding_at((Run *)r, at)->depth <= depth || is_taken_along(r, &t->captures[i])) continue;
        if (of->decl_node->kind == IRON_NODE_VAR_DECL || !goes_along(binding_at((Run *)r, at)->v)) return true;
    }
    return false;
}

/* Each `var` that the task reads or writes where it is, and that is no slot of an object.
 * False: where one of them is, is not told. */
static bool captured_names(Run *r, const Iron_SpawnStmt *t, OwnName **names) {
    for (int i = 0; i < t->capture_count; i++) {
        const Iron_Symbol *of = t->captures[i].sym;
        if (!of || !of->decl_node) return false;
        int at = binding_of(r, of);
        const bool written = of->decl_node->kind == IRON_NODE_VAR_DECL || (of->decl_node->kind == IRON_NODE_PARAM && ((const Iron_Param *)of->decl_node)->is_var) || (at >= 0 && binding_at(r, at)->pointer);
        if (at == OUTSIDE || (at >= 0 && at < IN_ENV && !written)) continue;   /* (it has what goes along: starts_later) */
        for (int k = 0; at >= 0 && at < IN_ENV && r->bindings[at].is_place && k < 8; k++) {
            if (!r->bindings[at].place.local) break;
            at = r->bindings[at].place.at;
        }
        if (at < 0 || at >= IN_ENV) return false;
        if (r->bindings[at].is_place && !r->bindings[at].place.local) continue;
        if (r->bindings[at].is_place) return false;
        arrput(*names, ((OwnName){ at, r->bindings[at].decl }));
    }
    return true;
}

/* Is there a pointer in it? Where that leads is not in what a task takes along. */
static bool has_pointer(const Run *r, Val v, int depth) {
    if (v.kind == V_POINTER || depth > 8) return true;
    for (ptrdiff_t i = 0; object_of(v) >= 0 && i < arrlen(r->objs[object_of(v)].slots); i++)
        if (has_pointer(r, r->objs[object_of(v)].slots[i].v, depth + 1)) return true;
    return false;
}

static bool captures_pointer(Run *r, const Iron_SpawnStmt *t) {
    for (int i = 0; r->points && i < t->capture_count; i++) {
        const Iron_Symbol *of = t->captures[i].sym;
        const int at = of && of->decl_node ? binding_of(r, of) : NOT_KNOWN;
        if (at >= 0 && !binding_at(r, at)->is_place && has_pointer(r, binding_at(r, at)->v, 0)) return true;
    }
    return false;
}

/* `if f.get() { return }` and then `val now = f.get()`, where a task sets `f`: it may do
 * so between the two (#4215). On some ways (Run.turned) a task waits until a lock or an
 * atomic was used once, twice, or for as long as nobody asks for it. */
static bool starts_later(Run *r, const Iron_SpawnStmt *t, int crew, Val *handle) {
    const bool outlives = r->outlives && !r->ahead && !r->in_main;
    if (!outlives && (!r->ahead || (!r->turned && !r->scheduled) || (r->task_objs && r->scheduled))) return false;
    if (r->declaring || r->apart.on || r->left || !t->body || !arrlen(r->frames)) return false;
    if ((t->pool_expr && crew < 0) || captures_pointer(r, t)) return false;
    for (int i = 0; i < t->capture_count; i++)
        if ((iron_borrow_copy_block_in(t->captures[i].type) && !is_taken_along(r, &t->captures[i])) || ends_with_task(r, &t->captures[i])) return false;
    /* (A handle that ends waits for its task, also one that `h = spawn(..)` lets go of.) */
    const Iron_Node *by = r->doing;
    const bool alone = by == (const Iron_Node *)t && !t->handle_name;
    const int depth = alone ? -1 : keeps_handle(r, (const Iron_Node *)t);   /* (0: who has it is looked for after the statement) */
    if (depth != 0 && handle_outlives(r, t, depth)) return false;
    r->may_wait = true;
    OwnName *names = NULL;
    if (r->scheduled && !captured_names(r, t, &names)) {
        arrfree(names);
        return false;
    }
    const int obj = new_obj(r, false);
    r->objs[obj].task = true;
    const int own = outlives ? new_obj(r, false) : obj;   /* (a handle is copied with what is in it) */
    if (outlives && !takes_along(r, t, own)) (void)stop(r);
    for (int i = 0; i < t->capture_count && !outlives; i++) {
        const Iron_Symbol *of = t->captures[i].sym;
        const int at = of && of->decl_node && of->decl_node->kind != IRON_NODE_VAR_DECL ? binding_of(r, of) : NOT_KNOWN;
        if (at < 0 || binding_at(r, at)->is_place || !goes_along(binding_at(r, at)->v)) continue;
        const Slot has = { element_name(r, i), binding_at(r, at)->v };
        arrput(r->objs[obj].slots, has);
    }
    *handle = (Val){ .kind = V_OBJ, .obj = obj };
    arrput(r->waiting, ((Waiting){ .task = t, .around = depth ? arrlast(r->frames).id : AT_STATEMENT, .depth = depth, .obj = obj, .uses = outlives ? (r->outlives_uses ? r->outlives_uses - 1 : INT_MAX) : r->turned < TURNED_MAX ? r->turned : INT_MAX, .names = names, .crew = crew, .own = own, .home = arrlast(r->frames).id }));
    r->one_order = true;
    return true;
}

/* `j` of `j.h` and of `j.of.h`, where the objects have these as they are and not behind a handle:
 * they end together. */
static const Iron_Node *own_part_of(const Iron_Node *e) {
    for (int k = 0; e && e->kind == IRON_NODE_FIELD_ACCESS && k < 8; k++) {
        const Iron_Node *of = without_address(((const Iron_FieldAccess *)e)->object);
        const Iron_Type *t = of ? type_of(of) : NULL;
        if (!t || t->kind != IRON_TYPE_OBJECT) return NULL;
        e = of;
    }
    return e;
}

/* The block at whose end the handle `e` ends, when the statement gives it a name, also one
 * that had another handle (`k = h.take()`), or puts it into a list that has one; 0: that is
 * not told. */
static int keeps_handle(Run *r, const Iron_Node *e) {
    const Iron_Node *by = r->doing;
    if (by == e || (by && by->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)by)->init == e)) return r->depth;
    if (by && by->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)by)->init == e) return r->depth;
    const Iron_MethodCallExpr *mc = by && by->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)by : NULL;
    const Iron_AssignStmt *as = by && by->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)by : NULL;
    const bool gets = as && as->op == (Iron_OpKind)IRON_TOK_ASSIGN && as->value == e;
    const Iron_Node *of = gets ? without_address(as->target) : mc && is_method(mc, "push", 1) && mc->args[0] == e ? without_address(mc->object) : NULL;
    const bool list = of && is_dynamic_list(type_of(of));
    of = own_part_of(of);
    const Iron_Symbol *sym = of && of->kind == IRON_NODE_IDENT && (gets || list) ? ((const Iron_Ident *)of)->resolved_sym : NULL;
    for (ptrdiff_t i = arrlen(r->bindings) - 1; sym && i >= arrlast(r->frames).first; i--)
        if (r->bindings[i].decl == sym->decl_node && strcmp(r->bindings[i].name, sym->name) == 0) return r->bindings[i].is_place ? 0 : r->bindings[i].depth;
    return 0;
}

/* The task that waits and has this handle, or the one that it was moved from; -1. */
static ptrdiff_t waiting_of(const Run *r, Val v) {
    for (int obj = v.kind == V_OBJ ? v.obj : -1, k = 0; obj >= 0 && k < 8; obj = r->objs[obj].base, k++)
        for (ptrdiff_t i = 0; i < arrlen(r->waiting); i++)
            if (r->waiting[i].obj == obj) return i;
    return -1;
}

static void starts_for(Run *r, ptrdiff_t at, int handle) {
    const int obj = r->waiting[at].obj;
    starts_now(r, at);
    const Slot *s = r->left || handle == obj ? NULL : slot_in(r, obj, TASK_RESULT);
    if (!s) return;
    const Val gave = s->v;
    Slot *own = slot_in(r, handle, TASK_RESULT);
    if (own) own->v = gave;
    else arrput(r->objs[handle].slots, ((Slot){ TASK_RESULT, gave }));
}

/* `val k = h.take()`, `jobs.push(h.take())`: the task is waited for where the new owner
 * ends. Where that is not told it starts now, as it may. */
static void handle_moves(Run *r, const Iron_Node *e, Val v) {
    const ptrdiff_t at = waiting_of(r, v);
    if (at < 0) return;
    const int depth = r->doing == e ? 0 : keeps_handle(r, e);   /* (`h.take()` alone: it ends there) */
    if (r->doing == e || (depth && handle_outlives(r, r->waiting[at].task, depth))) starts_for(r, at, v.obj);
    else r->waiting[at].depth = depth, r->waiting[at].around = depth ? arrlast(r->frames).id : AT_STATEMENT;
}

/* `hs.pop()` and `hs.remove(0)` of a list of handles take one of them out (#4251). */
static bool takes_one(const Iron_MethodCallExpr *mc) {
    return is_dynamic_list(type_of(mc->object)) && is_task(bare(type_of(mc->object))->array.elem) && (is_method(mc, "pop", 0) || is_method(mc, "remove", 1));
}

/* Is it told which one that is? The others wait on. */
static bool takes_handle(const Run *r, const Iron_MethodCallExpr *mc, Val of) {
    return takes_one(mc) && of.kind == V_OBJ && !r->objs[of.obj].lost && !r->objs[of.obj].jumbled && r->objs[of.obj].len > 0;
}

/* The handle that was taken out has a new owner, or ends. */
static void handle_out(Run *r, const Iron_Node *e, Val v) {
    if (v.kind == V_OBJ && (r->objs[v.obj].task || waiting_of(r, v) >= 0)) handle_moves(r, e, v);
    else while (arrlen(r->waiting) && !r->left) starts_now(r, 0);
}

/* Marks what `v` leads to, also what a copy has of the object it is one of (Obj.base). */
static void parts_of(Run *r, Val v, unsigned char *seen) {
    int *next = NULL, at = leads(v);
    if (at >= 0) seen[at] = 1, arrput(next, at);
    while (arrlen(next)) {
        const int obj = arrpop(next);
        r->steps++;
        for (int of = obj, k = 0; of >= 0 && k < 8; of = r->objs[of].base, k++) {
            for (ptrdiff_t i = 0; i < arrlen(r->objs[of].slots); i++) {
                const Slot s = r->objs[of].slots[i];
                at = leads(s.v);
                for (int by = obj; at >= 0 && by != of; by = r->objs[by].base)   /* (it has another one there) */
                    for (ptrdiff_t n = 0; n < arrlen(r->objs[by].slots); n++)
                        if (strcmp(r->objs[by].slots[n].name, s.name) == 0) at = -1;
                if (at < 0 || seen[at]) continue;
                seen[at] = 1;
                arrput(next, at);
            }
        }
        at = r->objs[obj].keys - 1;
        if (at < 0 || seen[at]) continue;
        seen[at] = 1;
        arrput(next, at);
    }
    arrfree(next);
}

/* One that waits and whose handle is in the value: the first one, or is it `which`? -1: none. */
static ptrdiff_t waiting_in(Run *r, Val v, ptrdiff_t which) {
    if (!arrlen(r->waiting) || leads(v) < 0) return -1;
    const size_t n = arrlenu(r->objs);
    unsigned char *seen = calloc(n ? n : 1, 1);
    if (!seen) {
        (void)stop(r);
        return -1;
    }
    parts_of(r, v, seen);
    ptrdiff_t found = -1;
    for (size_t k = 0; k < n && found < 0; k++) {
        const ptrdiff_t i = seen[k] ? waiting_of(r, (Val){ .kind = V_OBJ, .obj = (int)k }) : -1;
        if (i >= 0 && (which < 0 || i == which)) found = i;
    }
    free(seen);
    return found;
}

/* A call or a statement that is given the value may wait for the tasks whose handles are
 * in it. So these start before that. */
static void waiting_end(Run *r, Val v) {
    for (ptrdiff_t i; !r->left && (i = waiting_in(r, v, -1)) >= 0;) starts_now(r, i);
}

/* Is it written with names, fields and plain indexes alone, so that it may be looked up twice? */
static bool looked_up(const Iron_Node *e) {
    for (int k = 0; e && k < 8; k++) {
        e = without_address(e);
        if (e && e->kind == IRON_NODE_IDENT) return true;
        if (e && e->kind == IRON_NODE_INDEX) {
            const Iron_Node *at = ((const Iron_IndexExpr *)e)->index;
            if (!at || (at->kind != IRON_NODE_INT_LIT && at->kind != IRON_NODE_IDENT)) return false;
            e = ((const Iron_IndexExpr *)e)->object;
        } else if (e && e->kind == IRON_NODE_FIELD_ACCESS) {
            e = ((const Iron_FieldAccess *)e)->object;
        } else {
            return false;
        }
    }
    return false;
}

/* `x.take()`: nothing is in `x` any more. False when it is not told where that is. */
static bool leaves(Run *r, const Iron_Node *of) {
    Place p;
    of = without_address(of);
    if (!looked_up(of) || !place_of(r, of, &p) || r->left) return false;
    if (p.local) {
        binding_at(r, p.at)->v = (Val){ .kind = V_NULL };
        return true;
    }
    Slot *s = slot_in(r, p.at, p.name);
    if (s) s->v = (Val){ .kind = V_NULL };
    return s != NULL;
}

/* The statement moves what has the handles. */
static void parts_move(Run *r, Val v) {
    for (ptrdiff_t i = 0; i < arrlen(r->waiting); i++)
        if (waiting_in(r, v, i) >= 0) r->waiting[i].around = AT_STATEMENT;
}

/* The name that leads to the handle and ends last, and the function it is in: that is when
 * the task is waited for. A parameter has only what its caller has. `depth`: the block
 * whose names end now. False: none does, or the task needs something that ends before. */
static bool has_owner(Run *r, ptrdiff_t at, int depth) {
    for (ptrdiff_t f = 0; f < arrlen(r->frames) && !r->left; f++) {
        const ptrdiff_t end = f + 1 < arrlen(r->frames) ? r->frames[f + 1].first : arrlen(r->bindings);
        int first = INT_MAX;
        for (ptrdiff_t i = r->frames[f].first; i < end; i++) {
            const Binding *b = &r->bindings[i];
            if (b->is_place || b->over || b->depth <= 0 || b->depth >= first || !b->decl || (f + 1 == arrlen(r->frames) && b->depth >= depth)) continue;
            if (b->decl->kind != IRON_NODE_VAL_DECL && b->decl->kind != IRON_NODE_VAR_DECL && b->decl->kind != IRON_NODE_SPAWN) continue;
            if (waiting_in(r, b->v, at) >= 0) first = b->depth;
        }
        if (first == INT_MAX) continue;
        if (handle_outlives(r, r->waiting[at].task, first)) return false;
        r->waiting[at].depth = first;
        r->waiting[at].around = r->frames[f].id;
        return true;
    }
    return false;
}

/* The names of the block are gone. (One that a loop declares has the same place in each round.) */
static void names_end(Run *r, int depth) {
    for (ptrdiff_t i = arrlen(r->bindings) - 1; i >= arrlast(r->frames).first; i--)
        if (r->bindings[i].depth >= depth) r->bindings[i].over = true;
}

/* ── Pools and groups of tasks ───────────────────────────────────────────── */

/* `Pool("p", 1)`, `TaskGroup()`. */
static bool is_crew(const Iron_Type *t) {
    t = behind(t);
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl && t->object.decl->name && from_library((const Iron_Node *)t->object.decl) &&
           (strcmp(t->object.decl->name, "Pool") == 0 || strcmp(t->object.decl->name, "TaskGroup") == 0);
}

/* A pool starts its tasks in the order it was given them. How many run at a time is what it
 * was made with; where that is not told it is one, which leaves the fewest orders. */
static Val new_crew(Run *r, const Iron_Type *t, Iron_Node *const *args, int argc) {
    const bool pool = strcmp(behind(t)->object.decl->name, "Pool") == 0;
    Val count = number(INT_MAX);
    for (int i = 0; i < argc; i++) count = eval(r, args[i]);
    if (r->left || argc != (pool ? 2 : 0)) return stop(r);
    const int obj = new_obj(r, false);
    r->objs[obj].crew = count.kind == V_INT && count.n > 1 ? (int)(count.n < INT_MAX ? count.n : INT_MAX) : 1;
    return (Val){ .kind = V_OBJ, .obj = obj };
}

/* The one that the task is started in; -1: none, or that is not told. */
static int crew_of(Run *r, const Iron_SpawnStmt *t) {
    const Iron_Symbol *of = t->pool_expr && t->pool_expr->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)t->pool_expr)->resolved_sym : NULL;
    const int at = of && of->decl_node && !is_global(of->decl_node) ? binding_of(r, of) : NOT_KNOWN;
    if (at < 0 || binding_at(r, at)->is_place || binding_at(r, at)->v.kind != V_OBJ) return -1;
    int obj = binding_at(r, at)->v.obj;
    for (int k = 0; k < 8 && !r->objs[obj].crew && r->objs[obj].base >= 0; k++) obj = r->objs[obj].base;
    return r->objs[obj].crew ? obj : -1;
}

/* The task of the crew that was started first and waits; -1: none. `before`: this handle. */
static ptrdiff_t first_job(const Run *r, int crew, int before, int *count) {
    ptrdiff_t first = -1;
    *count = 0;
    for (ptrdiff_t i = 0; crew >= 0 && i < arrlen(r->waiting); i++) {
        if (r->waiting[i].crew != crew || r->waiting[i].obj >= before) continue;
        ++*count;
        if (first < 0 || r->waiting[i].obj < r->waiting[first].obj) first = i;
    }
    return first;
}

/* Is there a worker for the task? */
static bool has_worker(const Run *r, int crew, int obj) {
    int before;
    (void)first_job(r, crew, obj, &before);
    return crew < 0 || r->objs[crew].busy + before < r->objs[crew].crew;
}

/* Those before it run, until there is one. */
static void gets_worker(Run *r, int crew, int obj) {
    while (!r->left && !has_worker(r, crew, obj)) {
        int before;
        const ptrdiff_t first = first_job(r, crew, obj, &before);
        if (first < 0) no_such_order(r);   /* (one that runs waits for it: that never ends) */
        else starts_now(r, first);
    }
}

/* A pool and a group that the block made wait for their tasks when it ends (also in a program
 * with no other `drop` block: end_object). One that is moved out of it may do so later. */
static void crews_end(Run *r, int depth) {
    for (ptrdiff_t i = arrlen(r->bindings) - 1; arrlen(r->waiting) && i >= arrlast(r->frames).first && !r->left; i--) {
        const Binding b = r->bindings[i];
        int count;
        if (b.is_place || b.over || b.depth < depth || b.v.kind != V_OBJ || !r->objs[b.v.obj].crew) continue;
        for (ptrdiff_t k; !r->left && (k = first_job(r, b.v.obj, INT_MAX, &count)) >= 0;) starts_now(r, k);
    }
}

/* ── Tasks that are interrupted ──────────────────────────────────────────── */

/* Two tasks may wait for another moment each, and one may be interrupted between two of
 * its steps (#4233). So on some ways (Run.scheduled) each task goes on step by step: before
 * `main` uses a lock, an atomic or a channel, and where it waits for a task, each one that
 * waits may take a step, or stay. Both are answers, like those of a condition.
 *
 * No task can be left in the middle and gone on with later. So it runs again from its start,
 * alone: before each use that it made already, what was there then is put back (Waiting.log),
 * and at the next one what is there now. After that use it goes on to the one that follows,
 * and is left there.
 *
 * Most orders come to where another one was with the same there. They end at that place
 * (was_here). */

typedef struct Piece {
    Waiting       w;
    bool          lived;      /* the use that is new was made */
    bool          paused;
    bool          wrong;      /* something cannot be put back */
    int           at;         /* in `log`: what was put back last */
    int           base;       /* the objects from here on are its own */
    int           readings;
    Obj          *now;        /* stb_ds: what was there before it ran again */
    Obj          *then;       /* stb_ds: what there is where it is left */
    Lock         *above;      /* stb_ds: the locks that `main` holds */
} Piece;

static void free_snap(Obj *all) {
    for (ptrdiff_t i = 0; i < arrlen(all); i++) arrfree(all[i].slots);
    arrfree(all);
}

static void free_waiting(Waiting *w) {
    for (ptrdiff_t i = 0; i < arrlen(w->log); i++) free_snap(w->log[i]);
    arrfree(w->log);
    arrfree(w->has);
    arrfree(w->names);
}

/* The first `count` objects as they are, and what the `names` have, which lie in one more.
 * `wrong`: one of them leads to another one. */
static Obj *snap(Run *r, int count, const OwnName *names, bool *wrong) {
    Obj *all = NULL;
    for (int i = 0; i < count; i++) {
        Obj o = r->objs[i];
        Slot *own = NULL;
        *wrong |= o.base >= count || o.keys > count || (o.points && !o.place.local && o.place.at >= count);
        for (ptrdiff_t k = 0; k < arrlen(o.slots); k++) {
            *wrong |= object_of(o.slots[k].v) >= count;
            arrput(own, o.slots[k]);
        }
        o.slots = own;
        arrput(all, o);
    }
    Obj in;
    memset(&in, 0, sizeof(in));
    in.base = -1;
    for (ptrdiff_t k = 0; k < arrlen(names); k++) {
        if (names[k].at >= arrlen(r->bindings) || r->bindings[names[k].at].decl != names[k].decl) {
            *wrong = true;
            continue;
        }
        const Val v = r->bindings[names[k].at].v;
        *wrong |= object_of(v) >= count;
        arrput(in.slots, ((Slot){ element_name(r, k), v }));
    }
    arrput(all, in);
    r->steps += count / 8 + 1;
    return all;
}

static void put_back_snap(Run *r, const Obj *all, const OwnName *names) {
    for (ptrdiff_t k = 0; k < arrlen(names) && k < arrlen(arrlast(all).slots); k++)
        if (names[k].at < arrlen(r->bindings) && r->bindings[names[k].at].decl == names[k].decl) r->bindings[names[k].at].v = arrlast(all).slots[k].v;
    for (ptrdiff_t i = 0; i + 1 < arrlen(all); i++) {
        arrfree(r->objs[i].slots);
        r->objs[i] = all[i];
        r->objs[i].slots = NULL;
        for (ptrdiff_t k = 0; k < arrlen(all[i].slots); k++) arrput(r->objs[i].slots, all[i].slots[k]);
    }
    r->made_of = -1;
    r->oldest = CHANGED;
    r->came_between++;
}

/* Does the one that waits stay where it is? Each answer is a way of its own. */
static bool stays_back(Run *r) {
    const ptrdiff_t k = arrlen(r->assumed);
    if (k >= PATH_ASKS) {
        (void)stop(r);
        return true;
    }
    Assumed a;
    memset(&a, 0, sizeof(a));
    a.key = name_of(71, (uint64_t)k + 1, 1);
    a.ask = ASK_YES;
    a.order = true;
    a.value = k >= arrlen(r->answers) || r->answers[k];
    arrput(r->assumed, a);
    return a.value;
}

static int by_object(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

static bool is_in(const Lock *all, const Lock *l) {
    for (ptrdiff_t i = 0; l && i < arrlen(all); i++)
        if (one_lock(&all[i], l, true)) return true;
    return false;
}

static ptrdiff_t waits_at(const Run *r, int obj) {
    for (ptrdiff_t i = 0; i < arrlen(r->waiting); i++)
        if (r->waiting[i].obj == obj) return i;
    return -1;
}

/* No program comes this way. */
static void no_such_order(Run *r) {
    r->never = true;
    (void)stop(r);
}

static uint64_t way_value(Val v);

/* `all`: what is there; but for what is in locks and atomics, of which one (`in`) is read.
 * `in` < -1: all of it. */
static uint64_t snap_hash(uint64_t h, const Obj *all, int in) {
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        const Obj *o = &all[i];
        h = hash_u64(hash_u64(hash_u64(h, (uint64_t)arrlen(o->slots)), (uint64_t)o->len), (uint64_t)o->head << 3 | o->jumbled << 2 | o->lost << 1 | o->ended);
        h = hash_u64(hash_u64(hash_u64(h, (uint64_t)(uintptr_t)o->many), (uint64_t)(uintptr_t)o->type), (uint64_t)(uintptr_t)o->variant);
        h = hash_u64(hash_u64(h, (uint64_t)o->again), (uint64_t)o->base);
        if (o->points) {
            h = hash_u64(hash_u64(hash_u64(h, (uint64_t)(int64_t)o->place.at << 1 | o->place.local), (uint64_t)o->place_born), (uint64_t)(uintptr_t)o->to_part);
            h = hash_str(hash_u64(h, (uint64_t)o->own_copy), o->place.name);
        }
        for (ptrdiff_t k = 0; k < arrlen(o->slots); k++)
            if (in < -1 || i == in || strcmp(o->slots[k].name, IN_LOCK) != 0) h = hash_u64(hash_u64(hash_u64(hash_str(h, o->slots[k].name), o->slots[k].v.kind), (uint64_t)o->slots[k].v.n), way_value(o->slots[k].v));
    }
    return h;
}

/* Was `main` here before with all of it the same: what is there, the answers, its names,
 * and how far each task is, with what it found? Then every order that goes on from here was
 * followed, since the last question is always the next one that is answered anew. */
static bool was_here(Run *r, int until) {
    if (arrlen(r->assumed) < arrlen(r->answers)) return false;   /* (this part is the same as that of the way before) */
    uint64_t h = hash_u64(hash_u64(hash_u64(0x68657265, (uint64_t)r->uses_main), (uint64_t)(uintptr_t)r->doing), (uint64_t)(int64_t)until);
    h = hash_u64(hash_u64(h, (uint64_t)r->readings), (uint64_t)arrlen(r->frames) << 32 | (uint64_t)r->came);
    for (ptrdiff_t i = 0; i < arrlen(r->assumed); i++)
        if (!r->assumed[i].order) h = hash_u64(hash_u64(h, r->assumed[i].key), r->assumed[i].value);
    for (ptrdiff_t i = 0; i < arrlen(r->bindings); i++) h = hash_u64(hash_u64(hash_u64(h, r->bindings[i].v.kind), (uint64_t)r->bindings[i].v.n), way_value(r->bindings[i].v));
    h = snap_hash(h, r->objs, -2);
    uint64_t tasks = 0;   /* (in which order they are listed is no matter) */
    for (ptrdiff_t i = 0; i < arrlen(r->waiting); i++) {
        uint64_t t = hash_u64(hash_u64(0x7461736b, (uint64_t)r->waiting[i].obj), (uint64_t)arrlen(r->waiting[i].log));
        tasks += hash_u64(t, r->waiting[i].found);
    }
    h = hash_u64(h, tasks);
    if (hmgeti(r->orders_seen, h) >= 0) return true;
    hmput(r->orders_seen, h, true);
    return false;
}

/* One of those that wait takes a step, or none does: that is up to the scheduler. They go on
 * until none does, and (`until` >= 0) until the one with this handle came to its end. `want`:
 * the lock that is waited for. */
static void tasks_go_on(Run *r, const Lock *want, int until) {
    r->uses_main++;
    while (!r->left) {
        if (until >= 0 && waits_at(r, until) < 0) return;
        bool must = until >= 0;
        int *all = NULL;
        for (ptrdiff_t i = 0; i < arrlen(r->waiting); i++) {
            arrput(all, r->waiting[i].obj);
            must |= is_in(r->waiting[i].has, want);
        }
        if (arrlen(all) > 1) qsort(all, (size_t)arrlen(all), sizeof(int), by_object);
        const ptrdiff_t count = arrlen(all);
        int next = -1;
        ptrdiff_t last = count - 1;
        while (last > 0 && !has_worker(r, r->waiting[waits_at(r, all[last])].crew, all[last])) last--;
        if (!r->any_answers && count && was_here(r, until)) no_such_order(r);
        for (ptrdiff_t i = 0; i < count && next < 0 && !r->left; i++)
            if (!has_worker(r, r->waiting[waits_at(r, all[i])].crew, all[i])) continue;
            else if ((must && i == last) || !stays_back(r)) next = all[i];
        arrfree(all);
        if (r->left || next < 0) return;
        takes_step(r, waits_at(r, next));
    }
}

/* A lock, an atomic or a channel is about to be used. */
static void used_by_task(Run *r, const Lock *want) {
    Piece *p = r->piece;
    if (r->left || r->declaring) return;
    if (p->at + 1 < (int)arrlen(p->w.log)) {
        put_back_snap(r, p->w.log[++p->at], p->w.names);
        return;
    }
    if (p->lived) {
        p->paused = true;
        p->wrong |= r->readings != p->readings;
        p->then = snap(r, p->base, p->w.names, &p->wrong);
        for (ptrdiff_t i = 0; i < arrlen(r->held); i++) arrput(p->w.has, r->held[i]);
        (void)stop(r);
        return;
    }
    if (p->now) {
        put_back_snap(r, p->now, p->w.names);
        free_snap(p->now);
        p->now = NULL;
    }
    bool waits = is_in(p->above, want);
    for (ptrdiff_t i = 0; i < arrlen(r->waiting); i++) waits |= is_in(r->waiting[i].has, want);
    if (waits) {
        no_such_order(r);   /* (who holds the lock goes on before) */
        return;
    }
    p->lived = true;
    arrput(p->w.log, snap(r, p->base, p->w.names, &p->wrong));
    p->w.found = snap_hash(p->w.found, arrlast(p->w.log), r->reads_now);
    p->at++;
}

/* The task goes on, with its next use of a lock or an atomic and up to the one after that. */
static void takes_step(Run *r, ptrdiff_t at) {
    if (r->piece || r->apart.on) {
        (void)stop(r);
        return;
    }
    Piece p = { .w = r->waiting[at], .base = (int)arrlen(r->objs), .readings = r->readings, .above = r->held };
    arrdel(r->waiting, at);
    arrfree(p.w.has);
    if (arrlen(p.w.log)) {
        bool wrong = false;
        p.now = snap(r, p.base, p.w.names, &wrong);
        put_back_snap(r, p.w.log[0], p.w.names);
    } else {
        arrput(p.w.log, snap(r, p.base, p.w.names, &p.wrong));
        p.w.found = snap_hash(0, p.w.log[0], -1);
    }
    Binding *bindings = NULL;
    Frame *frames = NULL;
    End *ends = NULL;
    Temp *temps = NULL;
    Deferred *defers = NULL;
    Binding *pending = NULL;
    for (ptrdiff_t i = 0; i < arrlen(r->pending); i++) arrput(pending, r->pending[i]);
    for (ptrdiff_t i = 0; i < arrlen(r->bindings); i++) arrput(bindings, r->bindings[i]);
    for (ptrdiff_t i = 0; i < arrlen(r->frames); i++) arrput(frames, r->frames[i]);
    for (ptrdiff_t i = 0; i < arrlen(r->ends); i++) arrput(ends, r->ends[i]);
    for (ptrdiff_t i = 0; i < arrlen(r->temps); i++) arrput(temps, r->temps[i]);
    for (ptrdiff_t i = 0; i < arrlen(r->defers); i++) arrput(defers, r->defers[i]);
    const ptrdiff_t temps_before = arrlen(r->temps), taken = arrlen(r->taken), envs = arrlen(r->envs), captured = arrlen(r->captured), redone = arrlen(r->redone), stores = arrlen(r->stores);
    const Run was = *r;
    r->held = NULL;
    r->piece = &p;
    const Val done = task_done(r, p.w.task, p.w.home, p.w.own + 1);
    r->piece = NULL;
    arrfree(r->held);
    r->held = p.above;
    const bool whole = !p.now && p.at + 1 >= (int)arrlen(p.w.log);   /* (it came to what it did last time) */
    free_snap(p.now);
    if (p.paused && !p.wrong && !r->never) {
        arrfree(r->bindings);
        arrfree(r->frames);
        arrfree(r->ends);
        arrfree(r->temps);
        arrfree(r->defers);
        arrfree(r->pending);
        r->pending = pending;
        r->bindings = bindings, r->frames = frames, r->ends = ends, r->temps = temps, r->defers = defers;
        for (ptrdiff_t i = envs; i < arrlen(r->envs); i++) arrfree(r->envs[i].bindings);
        arrsetlen(r->envs, envs);
        arrsetlen(r->taken, taken);
        arrsetlen(r->captured, captured);
        arrsetlen(r->redone, redone);
        ptrdiff_t kept = stores;
        for (ptrdiff_t i = stores; i < arrlen(r->stores); i++)
            if (r->stores[i].obj < p.base) r->stores[kept++] = r->stores[i];
        arrsetlen(r->stores, kept);
        for (ptrdiff_t i = p.base; i < arrlen(r->objs); i++) arrfree(r->objs[i].slots);
        arrsetlen(r->objs, p.base);
        put_back_snap(r, p.then, p.w.names);
        r->left = r->tried = false;
        r->depth = was.depth, r->how = was.how, r->bound_at = was.bound_at, r->held_before = was.held_before, r->task_objs = was.task_objs;
        r->own_from = was.own_from, r->own_changed = was.own_changed, r->oldest = arrlen(p.w.names) ? CHANGED : was.oldest, r->numbered = was.numbered, r->gives = was.gives, r->gave = was.gave, r->closures = was.closures;
        r->either = was.either, r->lending = was.lending, r->exact = was.exact, r->read_out = was.read_out, r->beside = was.beside;
        r->call = was.call, r->callee = was.callee, r->doing = was.doing, r->round_of = was.round_of, r->turn = was.turn;
        r->result = was.result, r->bound = was.bound, r->apart = was.apart, r->turns = was.turns;
        arrput(r->waiting, p.w);
    } else {
        arrfree(bindings);
        arrfree(frames);
        arrfree(ends);
        arrfree(temps);
        arrfree(defers);
        arrfree(pending);
        const Slot *s = r->left || !whole || done.kind != V_OBJ ? NULL : slot_in(r, done.obj, TASK_RESULT);
        if (s) {
            const Val gave = s->v;
            arrput(r->objs[p.w.obj].slots, ((Slot){ TASK_RESULT, gave }));
            /* What only the task had is gone, so that what is there does not depend on when it ran. */
            bool kept = r->closures || arrlen(r->temps) > temps_before;
            free_snap(snap(r, p.base, p.w.names, &kept));
            for (ptrdiff_t i = stores; i < arrlen(r->stores); i++) kept |= r->stores[i].obj >= p.base;
            for (ptrdiff_t i = p.base; !kept && i < arrlen(r->objs); i++) arrfree(r->objs[i].slots);
            if (!kept) arrsetlen(r->objs, p.base), arrsetlen(r->taken, taken), r->made_of = -1;
        } else {
            (void)stop(r);
        }
        free_waiting(&p.w);
    }
    free_snap(p.then);
}

static void starts_now(Run *r, ptrdiff_t at) {
    if (r->scheduled) {
        tasks_go_on(r, NULL, r->waiting[at].obj);
        return;
    }
    const int obj = r->waiting[at].obj, crew = r->waiting[at].crew;
    gets_worker(r, crew, obj);
    if (r->left || (at = waits_at(r, obj)) < 0) return;
    const Waiting w = r->waiting[at];
    arrdel(r->waiting, at);
    if (crew >= 0) r->objs[crew].busy++;
    const Val done = task_done(r, w.task, w.home, w.own + 1);
    if (crew >= 0) r->objs[crew].busy--;
    const Slot *s = r->left || done.kind != V_OBJ ? NULL : slot_in(r, done.obj, TASK_RESULT);
    if (!s) {
        (void)stop(r);
        return;
    }
    const Val gave = s->v;
    arrput(r->objs[w.obj].slots, ((Slot){ TASK_RESULT, gave }));
}

/* The name of the block `depth` that has the handle and ends last; PTRDIFF_MAX: none has. */
static ptrdiff_t ends_with(Run *r, ptrdiff_t at, int depth) {
    for (ptrdiff_t i = arrlast(r->frames).first; i < arrlen(r->bindings); i++) {
        const Binding *b = &r->bindings[i];
        if (!b->is_place && !b->over && b->depth >= depth && waiting_in(r, b->v, at) >= 0) return i;
    }
    return PTRDIFF_MAX;
}

/* `var h: Task[Void]? = null`, `val g = m.lock()` and then `h = t.take()`: the names of a block end
 * from the last one on, so the guard is gone before `h` is waited for, or a group that was made before
 * it. What was deferred is done. */
static void names_end_in_order(Run *r, int depth) {
    while (!r->left) {
        ptrdiff_t at = -1, name = -1;
        for (ptrdiff_t i = arrlen(r->waiting) - 1; i >= 0 && !r->left; i--) {
            if (r->waiting[i].depth < depth || r->waiting[i].around != arrlast(r->frames).id || has_owner(r, i, depth)) continue;
            const ptrdiff_t with = ends_with(r, i, depth);
            if (with > name) at = i, name = with;
        }
        for (ptrdiff_t i = arrlen(r->bindings) - 1; arrlen(r->waiting) && i > name && i >= arrlast(r->frames).first && !r->left; i--) {
            const Binding *b = &r->bindings[i];
            int count;
            if (b->is_place || b->over || b->depth < depth || b->v.kind != V_OBJ || !r->objs[b->v.obj].crew) continue;
            const ptrdiff_t job = first_job(r, b->v.obj, INT_MAX, &count);
            if (job >= 0) at = job, name = i;
        }
        const bool ends = arrlen(r->ends) && arrlast(r->ends).depth >= depth;
        if (r->left || (at < 0 && !ends)) return;
        if (ends && (at < 0 || arrlast(r->ends).at < 0 || arrlast(r->ends).at > name)) {
            End e = arrpop(r->ends);
            end_value(r, &e);
            continue;
        }
        for (ptrdiff_t k = name < PTRDIFF_MAX ? name + 1 : arrlen(r->bindings); k < arrlen(r->bindings); k++)
            for (ptrdiff_t n = arrlen(r->held) - 1; r->bindings[k].depth >= depth && !r->bindings[k].over && r->bindings[k].v.kind == V_GUARD && n >= 0; n--)
                if (r->held[n].obj == r->bindings[k].v.obj) arrdel(r->held, n);
        starts_now(r, at);
    }
}

/* The turn is over. A task with no handle may run later than that. */
static void starts_rest(Run *r) {
    while (r->outlives && !r->left && arrlen(r->waiting)) starts_now(r, 0);
}

/* The last one that waits and whose handle ends with the block. What it uses may start
 * others that wait (tasks_start), so they are looked for again after each. */
static bool starts_last(Run *r, int depth) {
    for (ptrdiff_t i = arrlen(r->waiting) - 1; i >= 0; i--)
        if (r->waiting[i].depth >= depth && r->waiting[i].around == arrlast(r->frames).id) {
            /* (another name, outside the block, may have it as well) */
            if (!has_owner(r, i, depth)) starts_now(r, i);
            return true;
        }
    return false;
}

/* `k = 1` and then `k = 0`, where a task that waits has `k` (#4306): it may find either. */
static void name_changes(Run *r, int at) {
    bool has = false;
    for (ptrdiff_t i = 0; r->outlives && i < arrlen(r->waiting) && !has; i++)
        for (int k = 0; k < r->waiting[i].task->capture_count && !has; k++) {
            const Iron_Symbol *of = r->waiting[i].task->captures[k].sym;
            has = of && of->decl_node && binding_at(r, at)->decl == of->decl_node && !is_taken_along(r, &r->waiting[i].task->captures[k]);
        }
    if (has) tasks_start(r, NULL);
}

/* A lock or an atomic is about to be used. */
static void tasks_start(Run *r, const Lock *want) {
    if (r->scheduled) {
        if (r->piece) used_by_task(r, want);
        else if (!r->declaring && !r->apart.on) tasks_go_on(r, want, -1);
        return;
    }
    r->waited |= arrlen(r->waiting) > 0;
    for (ptrdiff_t i = 0; i < arrlen(r->waiting) && !r->left;)
        if (r->waiting[i].uses > 0) r->waiting[i].uses--, i++;
        else if (!has_worker(r, r->waiting[i].crew, r->waiting[i].obj)) i++;
        else starts_now(r, i);
}

/* What tasks do in another order is only seen by who uses a lock, an atomic or a
 * channel: nothing else is written by one and read by another (E0208). */
static Val run_task(Run *r, const Iron_SpawnStmt *t) {
    const int events = r->events;
    not_followed(r);
    r->tasks = true;
    if (arrlen(r->frames)) arrlast(r->frames).kept = true;
    Val v;
    r->in_turn |= !r->in_main && !r->ahead;
    const int crew = crew_of(r, t);
    if (starts_later(r, t, crew, &v)) return v;
    gets_worker(r, crew, INT_MAX);
    if (r->left) return unknown(0);
    if (crew >= 0) r->objs[crew].busy++;
    v = task_done(r, t, arrlen(r->frames) ? arrlast(r->frames).id : -1, 0);
    if (crew >= 0) r->objs[crew].busy--;
    /* (Also when it changed nothing: what comes after it may, before the task reads it.
     * That is no order of the turns of a loop, which is waited for: turns_in_order.) */
    r->one_order |= r->events != events;
    return v;
}

/* `val n = m.len()`, `val none = m == null`, before the loop: asked in a turn
 * it says the same, when `m` is a `val` or a parameter, which keeps what it
 * holds, and is not another question than `m.len()` (#4135). Is it calculated
 * from such, and numbers, alone? `asks`: from one at all. */
static bool says_how_many(Run *r, const Iron_Node *e, int depth, bool *asks) {
    if (!e || depth > 8) return false;
    if (e->kind == IRON_NODE_INT_LIT || e->kind == IRON_NODE_BOOL_LIT || e->kind == IRON_NODE_NULL_LIT) return true;
    if (e->kind == IRON_NODE_UNARY) {
        const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
        return (u->op == (Iron_OpKind)IRON_TOK_MINUS || u->op == (Iron_OpKind)IRON_TOK_NOT) && says_how_many(r, u->operand, depth + 1, asks);
    }
    if (e->kind == IRON_NODE_BINARY) {
        const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
        return says_how_many(r, b->left, depth + 1, asks) && says_how_many(r, b->right, depth + 1, asks);
    }
    const bool len = e->kind == IRON_NODE_METHOD_CALL && is_method((const Iron_MethodCallExpr *)e, "len", 0);
    const Iron_Node *of = len ? ((const Iron_MethodCallExpr *)e)->object : e;
    const Iron_Symbol *sym = of && of->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)of)->resolved_sym : NULL;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    const Iron_Type *t = type_of(of);
    if (!d || !t || !(is_global(d) || binding_of(r, sym) == OUTSIDE)) return false;
    const Iron_ValDecl *v = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    if (!v && (d->kind != IRON_NODE_PARAM || ((const Iron_Param *)d)->is_var)) return false;
    if (len || t->kind == IRON_TYPE_NULLABLE) {
        const Iron_Type *in = bare(t);
        *asks = true;
        return in && in->kind != IRON_TYPE_RC && (!len || in->kind == IRON_TYPE_ARRAY || is_table(in));
    }
    return is_scalar(t) && (!v || v->binding_count || !v->init || says_how_many(r, v->init, depth + 1, asks));
}

static bool names_index(const char *name) { return name && strncmp(name, "__pfor_i", 8) == 0; }

/* That `val x`: who names `x` means the loop. */
static bool is_list_element(const Iron_ValDecl *d) {
    const Iron_Node *at = d->init && d->init->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)d->init)->index : NULL;
    return at && at->kind == IRON_NODE_IDENT && !((const Iron_Ident *)at)->resolved_sym && names_index(((const Iron_Ident *)at)->name);
}

static Val list_index(Run *r, const char *name) {
    for (ptrdiff_t i = arrlen(r->bindings) - 1; names_index(name) && i >= 0; i--)
        if (r->bindings[i].name && strcmp(r->bindings[i].name, name) == 0) return r->bindings[i].v;
    return stop(r);
}

static Val eval_name(Run *r, const Iron_Node *e) {
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    if (!sym) return list_index(r, ((const Iron_Ident *)e)->name);
    if (!sym || !sym->decl_node || !sym->name || sym->sym_kind == IRON_SYM_TYPE) return stop(r);
    if (sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node->kind == IRON_NODE_FUNC_DECL)
        return (Val){ .kind = V_FUNC, .func = sym->decl_node, .frame = -1 };
    if (orders_by_hand(type_of(e)) && !r->joint && !r->declaring) return unknown(0);
    if (r->declaring && (is_global(sym->decl_node) || binding_of(r, sym) < 0)) {
        /* Another `val`, whose own value does not change. */
        Val v;
        const Iron_Type *t = bare(type_of(e));
        bool same = is_scalar(t) || (t && t->kind == IRON_TYPE_RC) || (orders(t) && !is_guard(t));
        return same && sym->decl_node->kind == IRON_NODE_VAL_DECL && declared_of(r, sym, &v) ? v : stop(r);
    }
    if (!is_global(sym->decl_node) && binding_of(r, sym) == OUTSIDE) {
        /* From outside the loop: one value for every turn. */
        const Iron_Node *d = sym->decl_node;
        const Iron_ValDecl *v = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
        const Iron_Node *init = v && v->binding_count == 0 ? v->init : NULL;
        if (init && init->kind == IRON_NODE_LAMBDA) return (Val){ .kind = V_FUNC, .func = init, .frame = r->frames[0].id };
        long long n;
        if (constant(init, &n, 0) && iron_turn_fits(type_of(e), n)) return number(n);
    }
    if (!r->declaring && !r->in_main && sym->decl_node->kind == IRON_NODE_VAL_DECL && (is_global(sym->decl_node) || binding_of(r, sym) == OUTSIDE)) {
        const Iron_ValDecl *v = (const Iron_ValDecl *)sym->decl_node;
        bool asks = false;
        if (v->binding_count == 0 && says_how_many(r, v->init, 0, &asks) && asks) return eval(r, v->init);
    }
    Place p;
    if (!place_of(r, e, &p)) return unknown(0);
    place_read(r, p, type_of(e));
    return read_place(r, p, type_of(e));
}

/* Does the place lie behind a handle, and is it a part of an element that was
 * copied out of a list with no name? */
static void way_to(const Iron_Node *e, bool *handle, bool *element, int *deep) {
    *handle = *element = false;
    *deep = 0;
    for (e = without_address(e); e; e = without_address(e)) {
        const Iron_Node *in = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                            : e->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)e)->object : NULL;
        if (!in) return;
        const Iron_Type *t = bare(type_of(in));
        *handle |= t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
        in = without_address(in);
        *element = in && e->kind == IRON_NODE_INDEX && in->kind != IRON_NODE_FIELD_ACCESS && in->kind != IRON_NODE_INDEX;
        *deep += !*element;
        e = in;
    }
}

/* Is there an element on the way to the place? Its number is worked out after
 * what it lies in was made. */
static bool by_number(const Iron_Node *e) {
    for (e = without_address(e); e && e->kind == IRON_NODE_FIELD_ACCESS;) e = without_address(((const Iron_FieldAccess *)e)->object);
    return e && e->kind == IRON_NODE_INDEX;
}

/* Is it a part of a list with no name that a call is lent where it lies? A
 * handle on the way is copied out of the list. */
static bool lent_in_list(const Iron_Node *e) {
    int deep;
    bool handle, element;
    way_to(e, &handle, &element, &deep);
    return element && !handle && !is_string(type_of(e));
}

/* `v` was read out of a value with no name: the temporaries from `from` on
 * (see "Where values end"). */
static Val part_of_temporary(Run *r, const Iron_Node *e, Val v, ptrdiff_t from, Use use) {
    const Iron_Node *in = e->kind == IRON_NODE_INDEX ? without_address(((const Iron_IndexExpr *)e)->object) : NULL;
    int deep;
    bool handle, element, direct = in && in->kind != IRON_NODE_FIELD_ACCESS && in->kind != IRON_NODE_INDEX;
    way_to(e, &handle, &element, &deep);
    if (element && deep > 1) return stop(r);   /* the part it lies in is copied out too */
    if (in && in->kind == IRON_NODE_INDEX) return stop(r);
    if (!direct && !temps_end(r, from) && copies_out(r, type_of(e)) && (use == USE_LENT || use == USE_UNSURE)) {
        /* It is lent where it lies, and nobody sees when that ends. */
        for (ptrdiff_t i = from; i < arrlen(r->temps); i++) r->temps[i].late = true;
        return v;
    }
    if (!direct) {
        if (use == USE_PART) return v;   /* the read around it says */
        bool late = true;
        for (ptrdiff_t i = from; i < arrlen(r->temps); i++) late &= r->temps[i].late;
        if (late) return v;
        if (use == USE_UNSURE) return stop(r);
        if (use == USE_LENT && element && is_string(type_of(e))) return stop(r);
        if (use == USE_LENT && ((!handle && !element) || is_string(type_of(e)))) {
            for (ptrdiff_t i = from; i < arrlen(r->temps); i++) r->temps[i].late = true;
            return v;
        }
        if (use == USE_LENT && !is_scalar(type_of(e))) return stop(r);
    } else if (iron_type_nocopy_part(type_of(e))) {
        return stop(r);
    }
    /* It is copied out, and what it was a part of ends. */
    r->read_out++;
    ptrdiff_t to = arrlen(r->temps);
    Val own = v;
    if (v.kind == V_OBJ) {
        /* A field is moved out of what has no name when that owns nothing, but
         * not from behind a handle. An element is copied out of its list. */
        const bool kept = has_copy_block(r, type_of(e)) && iron_borrow_part_copied(e);
        const bool out = copies_out(r, type_of(e)), copies = in || handle || kept;
        if (out && !copies && !element && by_number(e)) return stop(r);
        if (out && copies) copy_made(r, e, v, type_of(e));
        own = out && !copies ? lent_copy(r, v, false) : copied(r, v, false);
        if (own.obj == v.obj) return stop(r);
    }
    if (runs_blocks(r, type_of(e))) made_one(r, own, type_of(e));
    consumed(r, e, from, to);
    return own;
}

/* `x == null`: `get` of a list makes no copy for that. That of a map does. */
static bool only_asked(const Iron_Node *e, const Iron_Node *other) {
    const Iron_MethodCallExpr *mc = e && e->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)e : NULL;
    const Iron_Type *t = mc ? behind(type_of(mc->object)) : NULL;
    return t && t->kind == IRON_TYPE_ARRAY && other && other->kind == IRON_NODE_NULL_LIT && mc->method && (strcmp(mc->method, "get") == 0 || strcmp(mc->method, "find") == 0) &&
           iron_builtin_receiver_use(type_of(mc->object), mc->method) != IRON_RECEIVER_UNKNOWN;
}

/* `get` of a list, which gives an element. */
static bool reads_element(const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = behind(type_of(mc->object));
    return t && t->kind == IRON_TYPE_ARRAY && mc->method && strcmp(mc->method, "get") == 0 &&
           iron_builtin_receiver_use(type_of(mc->object), mc->method) != IRON_RECEIVER_UNKNOWN;
}

/* A lambda or a task that names a value reads it where it is (Binding). That
 * is right for the value itself, and for a copy that no block changed. One
 * that was changed (copy_made) is put into the object `own`, by its number.
 * False: what it has is not known. */
static bool captured_own(Run *r, const Iron_CaptureEntry *c, int i, Val v, bool copied_now, int *own) {
    if (c->is_mutable || c->is_borrowed) return true;
    const Iron_Type *t = bare(c->type);
    if (t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0) return true;
    if (r->left || !copies_capture(c) || !copied_now || !copies_out(r, c->type)) return false;
    if (v.kind == V_NULL || r->made_of < 0 || !r->own_changed) return true;
    if (r->in_main || ends_out(r, c->type)) return false;
    v = copied(r, v, true);
    if (!*own) *own = new_obj(r, false) + 1;
    arrput(r->objs[*own - 1].slots, ((Slot){ element_name(r, i), v }));
    return !r->left;
}

/* The frame that was just made has these copies under their names. */
static void bind_own(Run *r, const Iron_CaptureEntry *in, int count, int own) {
    for (int i = 0; own && i < count; i++) {
        const Slot *s = slot_in(r, own - 1, element_name(r, i));
        if (s && in[i].sym) arrput(r->bindings, ((Binding){ .decl = in[i].sym->decl_node, .name = in[i].sym->name, .v = s->v, .born = ++r->born }));
    }
}

/* `get` or `find` of a map that lends its value: what keeps that must copy
 * it. */
static bool reads_lent_value(const Run *r, const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = behind(type_of(mc->object));
    return is_table(t) && t->object.elem2 && mc->method && (strcmp(mc->method, "get") == 0 || strcmp(mc->method, "find") == 0) &&
           iron_type_map_value_lends(t->object.elem2) && copies_out(r, t->object.elem2) && !ends_out(r, t->object.elem2);
}

/* The value of the lambda, with a copy of what it captured that has a `drop`
 * block. The copy ends with the last one that has the function. */
static Val captured(Run *r, const Iron_LambdaExpr *e) {
    Val f = { .kind = V_FUNC, .func = (const Iron_Node *)e, .frame = arrlast(r->frames).id };
    int own = 0;
    for (int i = 0; r->blocks && i < e->capture_count; i++) {
        const Iron_Symbol *of = e->captures[i].sym;
        const Iron_Type *t = e->captures[i].type;
        int at = of && of->decl_node ? binding_of(r, of) : OUTSIDE;
        bool name = at >= 0 && !binding_at(r, at)->is_place;
        Val v = name ? binding_at(r, at)->v : unknown(0);
        if (v.kind == V_FUNC && !v.count) continue;
        /* A copy that a block changes is not what the name has. */
        if (name && copies_capture(&e->captures[i])) copy_made(r, (const Iron_Node *)e, v, t);
        if (iron_borrow_copy_block_in(t) && !captured_own(r, &e->captures[i], i, v, name, &f.own)) return stop(r);
        if (!ends_out(r, t)) continue;
        const Iron_Type *is = bare(t);
        if (own++ || !is || is->kind == IRON_TYPE_INTERFACE || (v.kind != V_OBJ && v.kind != V_REF) || of->decl_node->kind != IRON_NODE_VAL_DECL || (v.kind == V_OBJ && r->objs[v.obj].list)) {
            made_one(r, unknown(0), t);   /* (how it ends is not followed) */
            continue;
        }
        Val copy = copied(r, v, false);
        f.count = new_obj(r, false) + 1;
        r->objs[f.count - 1].heap = true;
        if (at < IN_ENV && r->ends && copy.kind == V_OBJ) r->objs[f.count - 1].of_name = at, r->objs[f.count - 1].of_frame = f.frame;
        slot_put(r, f.count - 1, element_name(r, i), copy);
        made_one(r, f, t);
    }
    return f;
}

static Val eval_node(Run *r, const Iron_Node *e);

static Val eval(Run *r, const Iron_Node *e) {
    const Val v = eval_node(r, e);
    if (v.kind != V_UNKNOWN || !v.real || v.literal) return v;
    /* (`0.1` may have been put where a `Float32` is, which has fewer digits) */
    const Iron_Type *t = type_of(e);
    return t && t->kind == IRON_TYPE_FLOAT32 ? rough_real((double)(float)real_of(v), v.rough) : v;
}

static Val eval_node(Run *r, const Iron_Node *e) {
    Use use = (Use)r->how;
    r->how = USE_VALUE;
    if (!e || r->left) return stop(r);
    if (++r->steps > r->steps_max) return stop(r);
    /* A pointer leads to a place, and what lies there may be replaced. Who
     * reads through one asks for the place (pointer_to). */
    const Iron_Type *is = bare(type_of(e));
    if (is && is->kind == IRON_TYPE_PTR && e->kind != IRON_NODE_NULL_LIT) {
        if (!is_pointer(is)) return stop(r);
        const Iron_Node *of = without_address(e);
        if (of && (of->kind == IRON_NODE_IDENT || !is_pointer(type_of(of)))) {
            Binding b = { .decl = NULL };
            return pointer_to(r, of, &b) ? pointer_value(r, &b) : stop(r);
        }
    }
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: {
            const char *s = ((const Iron_IntLit *)e)->value;
            long long n;
            if (iron_turn_literal(s, &n) && iron_turn_fits(type_of(e), n)) return number(n);
            return unknown(hash_str(24, s) | 1);
        }
        case IRON_NODE_BOOL_LIT:   return truth_of(((const Iron_BoolLit *)e)->value);
        case IRON_NODE_NULL_LIT:   return (Val){ .kind = V_NULL };
        case IRON_NODE_FLOAT_LIT: {
            const char *s = ((const Iron_FloatLit *)e)->value;
            double d;
            return iron_turn_real_literal(s, &d) ? real(d) : unknown(hash_str(25, s) | 1);
        }
        case IRON_NODE_STRING_LIT: {
            const Iron_StringLit *s = (const Iron_StringLit *)e;
            return s->value ? written(r, s->value, s->len ? s->len : strlen(s->value)) : unknown(0);
        }
        case IRON_NODE_INTERP_STRING: {
            const Iron_InterpString *s = (const Iron_InterpString *)e;
            uint64_t key = 27;
            char text[TEXT_MAX + 1], digits[32];
            size_t n = 0;
            for (int i = 0; i < s->part_count; i++) {
                const Iron_Type *of = pointed(type_of(s->parts[i]));
                if (!is_scalar(of)) return stop(r);
                Val v = is_pointer(type_of(s->parts[i])) ? read_pointer(r, s->parts[i]) : eval(r, s->parts[i]);
                const char *part = r->left ? NULL : text_of(r, v, bare(of), digits, sizeof(digits));
                const uint64_t before = key, in = key_of(r, v);
                key = name_of(28, key, in);
                term_known(r, v);
                term_put(r, 27, (Iron_TurnTerm){ .kind = IRON_TERM_CONSTANT, .n = (long long)(iron_turn_text_key("", 0) >> 2), .type = &TEXT_TYPE, .path = "" });
                if (of->kind != IRON_TYPE_BOOL) term_call(r, key, IRON_CALL_TEXT, before, in, 0, &TEXT_TYPE);
                if (!part || n + strlen(part) > TEXT_MAX) n = SIZE_MAX / 2;
                else memcpy(text + n, part, strlen(part)), n += strlen(part);
            }
            return n <= TEXT_MAX ? written(r, text, n) : unknown(key);
        }
        case IRON_NODE_IDENT: return eval_name(r, e);
        case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX: {
            const Iron_FieldAccess *f = e->kind == IRON_NODE_FIELD_ACCESS ? (const Iron_FieldAccess *)e : NULL;
            if (f && (named_type(f->object) || f->target_text || f->simd_query)) return stop(r);
            if (f && f->object && f->object->kind != IRON_NODE_IDENT && !behind(type_of(f->object))) return stop(r);
            Place p;
            ptrdiff_t temps = arrlen(r->temps);
            bool lent = use == USE_LENT && lent_in_list(e);
            bool found = place_in(r, e, &p, lent || use == USE_PLACE ? USE_PLACE : USE_PART);
            if (found) place_read(r, p, type_of(e));
            Val v = found ? read_place(r, p, type_of(e)) : unknown(0);
            if (lent) for (ptrdiff_t i = temps; i < arrlen(r->temps); i++) r->temps[i].late = true;
            return r->left || arrlen(r->temps) == temps || lent || use == USE_PLACE ? v : part_of_temporary(r, e, v, temps, use);
        }
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            ptrdiff_t temps = arrlen(r->temps);
            Val v = eval_as(r, u->operand, u->op == (Iron_OpKind)IRON_TOK_TRY ? USE_UNSURE : u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS ? use : USE_VALUE);
            if (u->op == (Iron_OpKind)IRON_TOK_TRY) return tried(r, u, v);
            if (u->op != (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) consumed(r, e, temps, arrlen(r->temps));
            if (u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) return v.kind == V_REF || v.kind == V_OBJ || v.kind == V_VIEW ? v : unknown(0);
            if (u->op == (Iron_OpKind)IRON_TOK_NOT) return v.kind == V_BOOL || v.kind == V_UNKNOWN ? negated(v) : stop(r);
            long long n;
            if (u->op == (Iron_OpKind)IRON_TOK_MINUS && v.kind == V_INT && iron_turn_changed_sign(v.n, type_of(e), &n)) return number(n);
            if (u->op == (Iron_OpKind)IRON_TOK_MINUS && v.kind == V_UNKNOWN && v.real && real_of(v) != 0) return rough_real(-real_of(v), v.rough);
            if (u->op == (Iron_OpKind)IRON_TOK_TILDE && v.kind == V_INT && iron_turn_complement(v.n, type_of(e), &n)) return number(n);
            if (!is_scalar(type_of(e))) return stop(r);
            const Val of = computed(name_of(200 + (uint64_t)u->op, asked_key(r, v), 1), v, v);
            if (u->op == (Iron_OpKind)IRON_TOK_MINUS) term_call(r, of.key, IRON_CALL_MINUS, asked_key(r, v), 0, 0, type_of(e));
            return of;
        }
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            if (is_pointer(type_of(b->left)) || is_pointer(type_of(b->right)))
                return b->op == (Iron_OpKind)IRON_TOK_EQUALS || b->op == (Iron_OpKind)IRON_TOK_NOT_EQUALS ? compare_pointers(r, b) : stop(r);
            ptrdiff_t temps = arrlen(r->temps);
            /* `+` of strings is a call. */
            Use has = !is_scalar(type_of(b->left)) ? USE_UNSURE : b->op == (Iron_OpKind)IRON_TOK_PLUS && is_string(type_of(e)) ? USE_LENT : USE_VALUE;
            Val left = eval_as(r, b->left, has);
            if (r->blocks && only_asked(b->left, b->right)) (void)taken_up(r, left);
            if (b->op == (Iron_OpKind)IRON_TOK_AND || b->op == (Iron_OpKind)IRON_TOK_OR) {
                bool yes = holds(r, left);
                if (r->left || yes == (b->op == (Iron_OpKind)IRON_TOK_OR)) return truth_of(yes);
                return eval(r, b->right);
            }
            Val right = eval_as(r, b->right, has);
            if (r->blocks && only_asked(b->right, b->left)) (void)taken_up(r, right);
            if (r->left) return unknown(0);
            Val v = compute(r, b->op, left, right, type_of(e));
            consumed(r, e, temps, arrlen(r->temps));
            return v;
        }
        case IRON_NODE_IS: {
            const Iron_IsExpr *is = (const Iron_IsExpr *)e;
            if (!is->target_type && (!is->type_name || strcmp(is->type_name, "Null") != 0)) return stop(r);
            ptrdiff_t temps = arrlen(r->temps);
            Val v = eval_as(r, is->expr, USE_UNSURE);
            v = truth_of(is->target_type ? is_type(r, v, type_of(is->expr), is->target_type) : !is_there(r, v));
            consumed(r, e, temps, arrlen(r->temps));
            return v;
        }
        case IRON_NODE_ARRAY_LIT: {
            const Iron_ArrayLit *a = (const Iron_ArrayLit *)e;
            const Iron_Type *t = bare(type_of(e));
            if (a->size || !t || (t->kind != IRON_TYPE_ARRAY && t->kind != IRON_TYPE_TUPLE)) return stop(r);
            int obj = new_obj(r, t->kind == IRON_TYPE_ARRAY);
            r->objs[obj].fixed = t->kind == IRON_TYPE_ARRAY && t->array.size >= 0;
            for (int i = 0; i < a->element_count; i++) {
                Val in = given(r, a->elements[i]);
                slot_put(r, obj, element_name(r, i), in);
                (void)taken_up(r, in);
                if (t->kind == IRON_TYPE_ARRAY) r->objs[obj].len = i + 1;
            }
            if (runs_blocks(r, t)) made_one(r, (Val){ .kind = V_OBJ, .obj = obj }, t);
            return (Val){ .kind = V_OBJ, .obj = obj };
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            const Iron_EnumConstruct *c = (const Iron_EnumConstruct *)e;
            int obj = new_obj(r, false);
            r->objs[obj].variant = c->variant_name;
            for (int i = 0; i < c->arg_count; i++) {
                Val in = given(r, c->args[i]);
                slot_put(r, obj, payload_name(r, c->variant_name, i), in);
                (void)taken_up(r, in);
            }
            if (runs_blocks(r, type_of(e))) made_one(r, (Val){ .kind = V_OBJ, .obj = obj }, type_of(e));
            return (Val){ .kind = V_OBJ, .obj = obj };
        }
        case IRON_NODE_SLICE: {
            Val v = slice(r, e);
            if (runs_blocks(r, type_of(e))) made_one(r, v, type_of(e));
            return v;
        }
        case IRON_NODE_CALL: {
            ptrdiff_t from = arrlen(r->temps);
            const Reached was = reached(r);
            Val v = eval_call(r, e, use);
            if (r->left && r->over_pointers && is_scalar(type_of(e)) && reads_through_pointer(r, (Iron_Node *)e, NULL) && goes_on_from(r, &was)) return unknown(0);
            ptrdiff_t to = arrlen(r->temps);
            if (named_type(((const Iron_CallExpr *)e)->callee) || ((const Iron_CallExpr *)e)->desugared) return v;
            if (to > from && v.kind == V_OBJ && temp_of(r, v) >= from) return stop(r);
            if (runs_blocks(r, type_of(e))) made_one(r, v, type_of(e));
            consumed(r, e, from, to);
            return v;
        }
        case IRON_NODE_METHOD_CALL: {
            /* `copy()` of a number, a string, a handle or a function is what
             * it is called on, as if only that were written. */
            if (((const Iron_MethodCallExpr *)e)->is_value_copy) return eval_as(r, ((const Iron_MethodCallExpr *)e)->object, use);
            ptrdiff_t from = arrlen(r->temps);
            Val v = eval_method(r, e);
            if (arrlen(r->waiting) && !r->left && takes_one((const Iron_MethodCallExpr *)e)) handle_out(r, e, v);
            ptrdiff_t to = arrlen(r->temps);
            if (to > from && is_view(type_of(e))) return stop(r);
            if (runs_blocks(r, type_of(e)) && !r->left) {
                const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
                if (mc->is_builtin_copy && v.kind == V_OBJ && to == from + 1 && temp_of(r, v) == from) return v;   /* (moved) */
                /* `list.get(i)` reads the element where it is, as `list[i]`
                 * does: what keeps it makes the copy. That of a list with no
                 * name outlives the list and never ends. */
                if (v.kind == V_OBJ && to == from && reads_lent_value(r, mc)) return v;
                if (v.kind == V_OBJ && reads_element(mc)) {
                    for (ptrdiff_t i = from; i < to; i++) {
                        if (!r->temps[i].late && ends_out(r, r->temps[i].type)) return stop(r);
                        r->temps[i].late = true;
                    }
                    return v;
                }
                /* `get_or` gave the other value, which had no name either. */
                if (mc->method && strcmp(mc->method, "get_or") == 0 && v.kind == V_OBJ && to == from + 1 && temp_of(r, v) == from && !ends_out(r, type_of(e))) return v;
                /* A method that gives its receiver (`copy` of a handle) makes a handle more. */
                if (v.kind == V_OBJ && temp_of(r, v) >= from) return stop(r);
                made_one(r, v, type_of(e));
            }
            consumed(r, e, from, to);
            return v;
        }
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *c = (const Iron_ConstructExpr *)e;
            return c->desugared ? eval_as(r, c->desugared, use) : construct(r, e, c->args, c->arg_count);
        }
        case IRON_NODE_RC: {
            const Iron_RcExpr *c = (const Iron_RcExpr *)e;
            if (c->list_literal) {   /* `shared [1, 2]`: an object that has the list */
                const Iron_Type *t = behind(type_of(e));
                const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
                const Iron_Field *items = od && od->field_count == 1 ? (const Iron_Field *)od->fields[0] : NULL;
                const Iron_Node *list = c->list_literal;
                if (!items || !items->name || list->kind != IRON_NODE_ARRAY_LIT || runs_blocks(r, type_of(e))) return stop(r);
                Val in = given(r, list);
                if (r->left || in.kind != V_OBJ || !r->objs[in.obj].list) return stop(r);
                int obj = new_obj(r, false);
                r->objs[obj].heap = true;
                slot_put(r, obj, items->name, in);
                return (Val){ .kind = V_REF, .obj = obj };
            }
            Val v = given(r, c->inner);
            bool ends = runs_blocks(r, type_of(e)), own = taken_up(r, v);
            if (v.kind != V_OBJ && v.kind != V_LOCK && v.kind != V_SYNC) return stop(r);
            if (ends && !own && v.kind == V_OBJ && r->objs[v.obj].list) return stop(r);
            if (v.kind == V_OBJ) {
                v.kind = V_REF;
                r->objs[v.obj].heap = true;
            }
            if (ends) made_one(r, v, type_of(e));
            return v;
        }
        case IRON_NODE_HEAP: {
            /* The object is made, and what its name holds later is not known. */
            const Iron_HeapExpr *h = (const Iron_HeapExpr *)e;
            Val v = h->arena_expr ? stop(r) : eval(r, h->inner);
            (void)taken_up(r, v);
            if (runs_blocks(r, type_of(h->inner))) made_one(r, unknown(0), type_of(h->inner));
            if (v.kind == V_LOCK || v.kind == V_SYNC || v.kind == V_GUARD) return stop(r);
            return unknown(0);
        }
        case IRON_NODE_LAMBDA:
            r->closures = arrlast(r->frames).kept = true;
            for (int i = 0; i < ((const Iron_LambdaExpr *)e)->capture_count; i++) {
                const Iron_Symbol *of = ((const Iron_LambdaExpr *)e)->captures[i].sym;
                bool told = of && of->decl_node && of->name;
                arrput(r->captured, ((Captured){ arrlast(r->frames).id, told ? of->decl_node : NULL, told ? of->name : NULL }));
            }
            return captured(r, (const Iron_LambdaExpr *)e);
        case IRON_NODE_SPAWN: return run_task(r, (const Iron_SpawnStmt *)e);
        case IRON_NODE_AWAIT: {
            Val v = eval(r, ((const Iron_AwaitExpr *)e)->handle);
            const ptrdiff_t later = r->left ? -1 : waiting_of(r, v);
            if (later >= 0) starts_for(r, later, v.obj);
            Slot *s = r->left || v.kind != V_OBJ ? NULL : slot_in(r, v.obj, TASK_RESULT);
            /* (It may have come to its end since its handle moved.) */
            for (int k = 0, of = v.obj; !s && !r->left && v.kind == V_OBJ && k < 8 && (of = r->objs[of].base) >= 0; k++) s = slot_in(r, of, TASK_RESULT);
            if (!s) return stop(r);
            Val got = s->v;
            if (!runs_blocks(r, type_of(e))) return got;
            /* It is moved out, and does not end with the handle. */
            arrdel(r->objs[v.obj].slots, s - r->objs[v.obj].slots);
            (void)taken_up(r, v);
            made_one(r, got, type_of(e));
            return got;
        }
        case IRON_NODE_COMPTIME: return eval(r, ((const Iron_ComptimeExpr *)e)->inner);
        default: return stop(r);
    }
}

/* ── Statements ──────────────────────────────────────────────────────────── */

/* ── Where values end ────────────────────────────────────────────────────── */

/* A value with a `drop` block that others can see is kept by one name, slot
 * or element, and ends with that. One that nothing keeps (Run.temps) ends:
 *
 *   - with the call, the method or the calculation that used it: before
 *     `log.n` is read in `see(D(k)) + log.n`, and as soon as `k` is read in
 *     `D(k).k + log.n`;
 *   - with the whole expression when a part of it is lent: `two(D(k).k, 1)`,
 *     `D(k).name.len()`, `see(pair().first)`. So does a `nocopy` object. The
 *     last one ends first, before the body when it is in a header.
 *
 * What is read by its number out of a list with no name, or behind a handle
 * with none, is copied out, and the list or the handle ends there. A call
 * that is lent it has the element in the list, which ends with the whole
 * expression (#2201).
 *
 * The object behind a handle ends with the last handle to it. Who has one is
 * looked up when one ends (kept_by). */

/* What is kept in a binding, a slot or the result. */
static Val kept(Run *r, const Iron_Node *e) {
    ptrdiff_t temps = arrlen(r->temps);
    Val v = eval(r, e);
    if (r->left) return unknown(0);
    const Iron_Type *t = type_of(e);
    if (is_new(e) || (arrlen(r->temps) > temps && temp_of(r, v) >= temps)) return v;
    copy_kept(r, e, v);
    Val own = copied(r, v, false);
    if (!runs_blocks(r, t)) return own;
    /* What a call returned is moved here. Anything else is copied. */
    if (v.kind == V_OBJ && own.obj == v.obj) return stop(r);
    made_one(r, own, t);
    return own;
}

/* The last binding has the value now, and it ends with the block. */
static void owns(Run *r, const Iron_Node *s, Val v, const Iron_Type *t) {
    if (!r->blocks || r->left) return;
    End e = { .depth = r->depth, .frame = arrlast(r->frames).id, .at = r->bound_at, .held = r->held_before, .type = t, .call = s };
    ptrdiff_t i = arrlen(r->temps) ? temp_of(r, v) : -1;
    if (i >= 0) {
        e.type = r->temps[i].type;
        arrdel(r->temps, i);
    } else if (!runs_blocks(r, t)) {
        return;
    }
    arrput(r->ends, e);
}

/* `return d` of a local, of what an arm of a `match` or a loop over a map
 * named: the caller has the value now, and it does not end
 * here. False when it is none. */
static bool handed_on(Run *r, const Iron_Node *e, Val *v) {
    e = without_address(e);
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    if (!sym || !sym->decl_node || sym->decl_node->kind == IRON_NODE_PARAM || is_global(sym->decl_node) || !arrlen(r->ends) || !runs_blocks(r, type_of(e)))
        return false;
    *v = eval(r, e);
    return r->left || moved_on(r, *v);
}

/* The object that the value leads to, but for one that a weak handle names;
 * -1: none. */
static int leads(Val v) {
    if (v.weak || v.kind < V_REF) return -1;
    return v.kind == V_FUNC ? v.count - 1 : v.obj;
}

/* Marks the objects that `v` leads to. */
static void leads_to(Run *r, Val v, unsigned char *seen) {
    int *next = NULL, at = leads(v);
    if (at < 0 || seen[at]) return;
    seen[at] = 1;
    arrput(next, at);
    while (arrlen(next)) {
        int obj = arrpop(next);
        r->steps++;
        for (ptrdiff_t i = 0; i < arrlen(r->objs[obj].slots); i++) {
            at = leads(r->objs[obj].slots[i].v);
            if (at < 0 || seen[at]) continue;
            seen[at] = 1;
            arrput(next, at);
        }
        at = r->objs[obj].keys - 1;
        if (at < 0 || seen[at]) continue;
        seen[at] = 1;
        arrput(next, at);
    }
    arrfree(next);
}

/* Who still has a handle to the object, now that one ended? */
typedef enum { KEPT_BY_NONE, KEPT, KEPT_UNSURE } Keeper;

static Keeper kept_by(Run *r, int obj) {
    size_t n = arrlenu(r->objs);
    unsigned char *seen = calloc(n, 1);
    if (!seen) return KEPT_UNSURE;
    leads_to(r, r->result, seen);
    for (ptrdiff_t i = 0; i < arrlen(r->temps); i++) leads_to(r, r->temps[i].v, seen);
    for (ptrdiff_t i = 0; i < arrlen(r->ends); i++) leads_to(r, r->ends[i].at >= 0 ? r->bindings[r->ends[i].at].v : r->ends[i].v, seen);
    for (size_t i = 0; r->in_main && i < n; i++)
        if (r->objs[i].shared) leads_to(r, (Val){ .kind = V_OBJ, .obj = (int)i }, seen);
    Keeper k = seen[obj] ? KEPT : KEPT_BY_NONE;
    /* A name that it is only lent to, or one that nothing says the end of. */
    if (k == KEPT_BY_NONE) {
        for (ptrdiff_t i = 0; i < arrlen(r->bindings); i++) leads_to(r, r->bindings[i].v, seen);
        for (ptrdiff_t j = 0; j < arrlen(r->envs); j++)
            for (ptrdiff_t i = 0; i < arrlen(r->envs[j].bindings); i++) leads_to(r, r->envs[j].bindings[i].v, seen);
        if (seen[obj]) k = KEPT_UNSURE;
    }
    /* Handles that go round in a circle keep each other. */
    if (k == KEPT_BY_NONE) {
        memset(seen, 0, n);
        for (ptrdiff_t i = 0; i < arrlen(r->objs[obj].slots); i++) leads_to(r, r->objs[obj].slots[i].v, seen);
        if (seen[obj]) k = KEPT_UNSURE;
    }
    free(seen);
    return k;
}

static void end_val(Run *r, const Iron_Node *call, Val v, const Iron_Type *t, int depth);

/* Is a clock, a random number or the log all that keeps the body from doing the
 * same each time (Iron_BorrowSummary.passes)? */
static bool passing_visit(Iron_Visitor *v, Iron_Node *n) {
    BlockScan *b = v->ctx;
    if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_AWAIT || n->kind == IRON_NODE_LAMBDA ||
        (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel))
        b->ends = true;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_Node *to = iron_borrow_call_target(b->table, n);
        const Iron_BorrowSummary *s = to ? iron_borrow_summary_of(b->table, to) : NULL;
        b->ends |= !s || !(s->steady || s->passes);
    }
    return !b->ends;
}

bool iron_borrow_only_passes(const Iron_BorrowSummaries *table, const Iron_Node *block) {
    Iron_Node *body = block->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)block)->body
                    : block->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)block)->body : NULL;
    if (!body) return false;
    BlockScan scan = { table, false };
    Iron_Visitor v = { &scan, passing_visit, NULL };
    iron_ast_walk(body, &v);
    return !scan.ends;
}

/* The first element of `obj`, of the type `t`, has ended, or was copied
 * (`copy`), and how many come after it is not known. Each runs the block that
 * this one ran, on what others have: so what is shared may hold anything by
 * then, as after a lock (take_lock). Where the block may do more than write
 * there, the turn is left. */
static void others_run(Run *r, int obj, const Iron_Type *t, bool copy) {
    const Iron_Node **run = r->left ? NULL : copy ? iron_borrow_copy_blocks_of(t) : iron_borrow_end_blocks_of(t);
    if (!r->left && (r->joint || r->in_main || r->apart.on || (counted_by(r, obj) < 0 && !r->objs[obj].picked))) (void)stop(r);
    for (ptrdiff_t i = 0; !r->left && i < arrlen(run); i++) {
        if (copy && run[i]->kind == IRON_NODE_METHOD_DECL && !((const Iron_MethodDecl *)run[i])->is_copy) continue;
        const Iron_BorrowSummary *s = iron_borrow_summary_of(r->table, run[i]);
        if (!s || (!s->steady && !iron_borrow_only_passes(r->table, run[i])) || s->locks || s->by_hand || s->touches_guarded || s->writes_globals || s->incomplete || s->runs_unknown ||
            s->unfollowed_call || s->calls_foreign || s->written_global_count > 0 || s->changed_global_count > 0)
            (void)stop(r);
    }
    /* A turn that took no lock and used no atomic until here finds what the
     * others do: were it told apart from them there, one of them wrote that place,
     * and they race on it. So a question about it is one for every turn. */
    const bool quiet = in_no_order(r);
    r->agains++;
    for (ptrdiff_t i = 0; !r->left && i < arrlen(r->objs); i++) {
        if (r->objs[i].shared ? (r->objs[i].lost && !r->objs[i].again) || stays(r, (int)i) : !r->objs[i].given) continue;
        arrsetlen(r->objs[i].slots, 0);
        r->objs[i].lost = true;
        r->objs[i].again = quiet ? r->agains : 0;
    }
}

/* A slot of an object that ends: what it had is taken out, and ends. */
static void end_slot(Run *r, const Iron_Node *call, int obj, const char *name, const Iron_Type *t, int depth) {
    if (r->left || !ends_out(r, t)) return;
    Val in = slot_get(r, obj, name, t);
    Slot *s = slot_in(r, obj, name);
    if (s) s->v = (Val){ .kind = V_NULL };
    end_val(r, call, in, t, depth + 1);
}

/* The elements or entries that turns ask for by name end with the others. */
static void end_named(Run *r, const Iron_Node *call, int obj, bool map, const Iron_Type *t, int depth) {
    const int of = counted_by(r, obj);
    r->whole_used = true;
    for (ptrdiff_t i = 0; of >= 0 && !r->left && i < arrlen(r->asked_for); i++) {
        const PathName is = r->asked_for[i];
        if (has_named(r, of, &is, map, t)) end_slot(r, call, obj, is.name, t, depth);
    }
}

/* The slots `names` of an object end in an order that is not said. What
 * holds is what they do in any (see Apart). */
static void end_in_any_order(Run *r, const Iron_Node *call, int obj, const char *const *names, const Iron_Type *t, int depth) {
    Apart around;
    apart_begin(r, true, NULL, &around);
    r->apart.ends = true;
    for (ptrdiff_t i = 0; i < arrlen(names) && !r->left; i++) {
        end_slot(r, call, obj, names[i], t, depth);
        apart_round(r, true, false);
    }
    apart_end(r, true, &around);
}

/* A list of an interface ends. Its elements lie by their type, in the order
 * of the names of the types (iface_collect.h), and end as they lie. Where they
 * were moved about that is not told. */
static void end_by_type(Run *r, const Iron_Node *call, int obj, const Iron_Type *t, int depth) {
    const Iron_ObjectDecl **is = NULL, **types = NULL;   /* of each element; each one once, by its name */
    const char **names = NULL;
    int len = r->objs[obj].len;
    bool told = !r->objs[obj].stirred;
    for (int k = 0; k < len && !r->left; k++) {
        Val v = slot_get(r, obj, element_name(r, k), t);
        const Iron_ObjectDecl *of = v.kind == V_OBJ ? r->objs[v.obj].type : NULL;
        ptrdiff_t at = 0;
        while (of && of->name && at < arrlen(types) && strcmp(types[at]->name, of->name) < 0) at++;
        if (!of || !of->name) told = false;
        else if (at == arrlen(types) || types[at] != of) arrins(types, at, of);
        arrput(is, of);
        arrput(names, element_name(r, k));
    }
    if (!r->left && !told) end_in_any_order(r, call, obj, names, t, depth);
    for (ptrdiff_t i = 0; told && i < arrlen(types); i++)
        for (int k = 0; k < len && !r->left; k++)
            if (is[k] == types[i]) end_slot(r, call, obj, names[k], t, depth);
    arrfree(is);
    arrfree(types);
    arrfree(names);
}

/* The object ends: its `drop` block runs, and then its fields end, the last
 * one first (manual 6.2). What is in a list, a tuple or an enum ends from the
 * first one on, but for a list of an interface (end_by_type), and what is in
 * a map in any order. */
static void end_object(Run *r, const Iron_Node *call, int obj, const Iron_Type *t, int depth) {
    const Iron_ObjectDecl *od = r->objs[obj].type;
    t = behind(t);
    if (r->objs[obj].ended || !t || !r->program || depth > 16) {
        (void)stop(r);
        return;
    }
    if (r->objs[obj].crew) {   /* each of its tasks is waited for */
        int count;
        for (ptrdiff_t i; !r->left && (i = first_job(r, obj, INT_MAX, &count)) >= 0;) starts_now(r, i);
        if (!r->left) r->objs[obj].ended = true;
        return;
    }
    if (r->apart.ends) aged(r, obj);
    else touched(r, obj);
    arrput(r->temps, ((Temp){ .v = { .kind = V_OBJ, .obj = obj }, .guard = true }));   /* what is in it is still there */
    if (r->objs[obj].lost || r->objs[obj].jumbled) (void)stop(r);
    if (t->kind == IRON_TYPE_ARRAY) {
        int len = r->objs[obj].len;
        if (len < 0 && !r->left && !t->array.is_unordered && t->array.elem && t->array.elem->kind != IRON_TYPE_INTERFACE) {
            if (has_element(r, obj, 0)) {
                end_named(r, call, obj, false, t->array.elem, depth);
                end_slot(r, call, obj, "[0]", t->array.elem, depth);
                others_run(r, obj, t->array.elem, false);
            }
        } else if (len < 0 || t->array.is_unordered) {
            (void)stop(r);
        }
        /* (one that may be null, or lies in an array of a fixed length, has a place of its own) */
        bool lies = len > 1 && t->array.size < 0 && t->array.elem && t->array.elem->kind == IRON_TYPE_INTERFACE;
        if (lies && !r->left) end_by_type(r, call, obj, t->array.elem, depth);
        for (int k = 0; !lies && k < len && !r->left; k++) end_slot(r, call, obj, element_name(r, k), t->array.elem, depth);
    } else if (t->kind == IRON_TYPE_TUPLE) {
        for (int k = 0; k < t->tuple.elem_count; k++) end_slot(r, call, obj, element_name(r, k), t->tuple.elem_types[k], depth);
    } else if (t->kind == IRON_TYPE_ENUM) {
        const Iron_EnumDecl *ed = t->enu.decl;
        const char *variant = r->objs[obj].variant;
        const int of = variant || r->left ? -1 : counted_by(r, obj);
        int at = -1;
        bool none = false;   /* none of those whose payload runs a block */
        for (int i = 0; variant && ed && i < ed->variant_count; i++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
            if (ev && ev->name && strcmp(ev->name, variant) == 0) at = i;
        }
        for (int i = 0; of >= 0 && at < 0 && !r->left && ed && t->enu.variant_payload_types && i < ed->variant_count; i++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
            bool runs = false;
            for (int k = 0; ev && ev->name && t->enu.variant_payload_types[i] && k < ev->payload_count; k++) runs |= runs_blocks(r, t->enu.variant_payload_types[i][k]);
            if (!runs) continue;
            r->content = true;
            if (is_variant(r, (Val){ .kind = V_OBJ, .obj = of }, ev->name)) at = i, variant = ev->name;
            r->content = false;
        }
        none = of >= 0 && at < 0 && !r->left && ed && t->enu.variant_payload_types;
        if (!none && (at < 0 || !t->enu.variant_payload_types)) (void)stop(r);
        const Iron_EnumVariant *ev = r->left || none ? NULL : (const Iron_EnumVariant *)ed->variants[at];
        for (int k = 0; ev && k < ev->payload_count && !r->left; k++)
            end_slot(r, call, obj, payload_name(r, variant, k), t->enu.variant_payload_types[at] ? t->enu.variant_payload_types[at][k] : NULL, depth);
    } else if (is_table(t) && !r->left && t->object.elem2 && is_open(r, obj)) {
        if (has_entry(r, obj)) {
            end_named(r, call, obj, true, t->object.elem2, depth);
            end_slot(r, call, obj, FIRST_ENTRY, t->object.elem2, depth);
            others_run(r, obj, t->object.elem2, false);
        }
    } else if (is_table(t)) {
        int at[3] = { 0, 1, 2 }, count = (int)arrlen(r->objs[obj].slots);
        if (!t->object.elem2 || !is_whole(r, obj)) (void)stop(r);
        bool ordered = !r->left && (count < 2 || order_of(r, obj, at));
        const char **names = NULL;
        for (int i = 0; i < count; i++) arrput(names, r->objs[obj].slots[ordered ? at[i] : i].name);
        if (!ordered && !r->left) end_in_any_order(r, call, obj, names, t->object.elem2, depth);
        for (int i = 0; ordered && i < count && !r->left; i++) end_slot(r, call, obj, names[i], t->object.elem2, depth);
        arrfree(names);
    } else if (is_lock(t) || named_sync(t, "Channel")) {
        if (!t->object.elem) (void)stop(r);
        if (is_lock(t)) end_slot(r, call, obj, IN_LOCK, t->object.elem, depth);
        for (int k = 0; !is_lock(t) && k < r->objs[obj].len && !r->left; k++)
            end_slot(r, call, obj, element_name(r, (long long)r->objs[obj].head + k), t->object.elem, depth);
    } else if (!od || !od->name || od->extends_name || od->generic_param_count > 0) {
        (void)stop(r);
    } else {
        for (int i = 0; i < r->program->decl_count && !r->left; i++) {
            const Iron_MethodDecl *m = (const Iron_MethodDecl *)r->program->decls[i];
            if (!m || m->kind != IRON_NODE_METHOD_DECL || !m->is_drop || !m->type_name || strcmp(m->type_name, od->name) != 0) continue;
            Val self = { .kind = V_OBJ, .obj = obj };
            (void)run_function(r, call, (Val){ .kind = V_FUNC, .func = (const Iron_Node *)m, .frame = -1 }, &self, NULL, 0);
            break;
        }
        for (int i = od->field_count - 1; i >= 0 && !r->left; i--) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            const Iron_Type *ft = f && f->resolved_type ? f->resolved_type : f ? f->field_type_cached : NULL;
            if (!ft || !f->name) (void)stop(r);
            else end_slot(r, call, obj, f->name, ft, depth);
        }
    }
    if (r->left) return;
    (void)arrpop(r->temps);
    r->objs[obj].ended = true;
}

/* A value of the type `t` ends. */
static void end_val(Run *r, const Iron_Node *call, Val v, const Iron_Type *t, int depth) {
    if (r->left || v.kind == V_NULL || (v.kind == V_FUNC && !v.count) || v.kind == V_GUARD || v.weak) return;
    if (v.kind == V_FUNC) {   /* the last one that has it */
        const Iron_LambdaExpr *of = (const Iron_LambdaExpr *)v.func;
        Keeper k = kept_by(r, v.count - 1);
        if (k == KEPT_UNSURE) (void)stop(r);
        for (int i = 0; k == KEPT_BY_NONE && i < of->capture_count; i++) end_slot(r, call, v.count - 1, element_name(r, i), of->captures[i].type, depth);
        return;
    }
    if (v.kind < V_REF || v.kind == V_VIEW) {
        (void)stop(r);
        return;
    }
    if (v.may_be_null) {
        if (!holds_some(r, v) || r->left) return;
        v.may_be_null = false;
    }
    if (r->objs[v.obj].task) {   /* nothing waited for what it returned */
        if (slot_in(r, v.obj, TASK_RESULT)) end_slot(r, call, v.obj, TASK_RESULT, t, depth);
        return;
    }
    const Obj *o = &r->objs[v.obj];
    if (v.kind != V_OBJ) {
        if (v.kind == V_REF && o->shared) return;   /* what a global holds is still there */
        Keeper k = o->shared || (o->given && !r->in_main) || (r->start.known && v.obj < arrlen(r->start.objs)) ? KEPT_UNSURE : kept_by(r, v.obj);
        if (k == KEPT) return;
        if (k == KEPT_UNSURE) (void)stop(r);
    } else if (o->shared || o->given) {
        (void)stop(r);
    }
    if (!r->left) end_object(r, call, v.obj, t, depth);
}

/* It ends here, in the midst of what the statement does. */
static void ends_now(Run *r, const Iron_Node *call, Val v, const Iron_Type *t) {
    if (r->left || v.kind == V_NULL || !ends_out(r, t)) return;
    Val result = r->result;
    const Iron_Type *gives = r->gives;
    int bound_at = r->bound_at;
    if (result.kind >= V_REF) arrput(r->temps, ((Temp){ .v = result, .guard = true }));
    r->result = (Val){ .kind = V_NULL };
    end_val(r, call, v, t, 0);
    if (r->left) return;
    if (result.kind >= V_REF) (void)arrpop(r->temps);
    r->result = result;
    r->gives = gives;
    r->bound_at = bound_at;
}

/* The end of a block: guards that came later are gone by then. */
static void end_value(Run *r, const End *e) {
    let_go(r, e->held, unknown(0));
    Val v = e->at >= 0 ? r->bindings[e->at].v : e->v;
    if (e->at >= 0) r->bindings[e->at].v = unknown(0);
    ends_now(r, e->call, v, e->type);
    /* A lambda that goes on has a copy of its own. */
    for (ptrdiff_t i = arrlen(r->objs) - 1; e->at >= 0 && r->closures && !r->left && i >= 0; i--)
        if (r->objs[i].of_frame == e->frame && r->objs[i].of_name == e->at && arrlen(r->objs[i].slots)) r->bindings[e->at].v = r->objs[i].slots[0].v;
}

/* What used the temporaries `from`..`to` is done. */
static void consumed(Run *r, const Iron_Node *e, ptrdiff_t from, ptrdiff_t to) {
    while (from < to && !r->left) {
        Temp t = r->temps[from];
        if (t.guard || t.late) {
            from++;
            continue;
        }
        arrdel(r->temps, from);
        to--;
        ends_now(r, e, t.v, t.type);
    }
}

/* The whole expression is done, and what it made ends, but for what was taken
 * up. */
static void all_end(Run *r, const Iron_Node *e, ptrdiff_t from) {
    if (r->left || arrlen(r->temps) <= from) return;
    for (ptrdiff_t i = from; i < arrlen(r->temps); i++)
        if (r->temps[i].odd) (void)stop(r);
    consumed(r, e, from, arrlen(r->temps));   /* (the value of the statement itself) */
    while (!r->left && arrlen(r->temps) > from) {
        Temp t = arrpop(r->temps);
        ends_now(r, e, t.v, t.type);
    }
}

/* What the header of a statement took and made ends before the body (manual
 * 7.3), but for a value that the body still has. */
static void header_ends(Run *r, ptrdiff_t held, const Iron_Node *e, ptrdiff_t temps) {
    if (r->left) return;
    if (arrlen(r->held) > held && arrlen(r->temps) > temps) (void)stop(r);
    if (r->left) return;
    let_go(r, held, unknown(0));
    all_end(r, e, temps);
}

/* The body has the value `v` that the header made. It ends with the block
 * that comes next. */
static void body_has(Run *r, const Iron_Node *e, Val v) {
    ptrdiff_t i = arrlen(r->temps) ? temp_of(r, v) : -1;
    if (i < 0) return;
    arrput(r->ends, ((End){ .depth = r->depth + 1, .frame = arrlast(r->frames).id, .at = -1, .held = r->held_before, .v = v,
                            .type = r->temps[i].type, .call = e }));
    arrdel(r->temps, i);
}

static const Iron_Node *builtin_range(const Iron_Node *e) {
    const Iron_CallExpr *c = e && e->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)e : NULL;
    const Iron_Ident *id = c && c->callee && c->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)c->callee : NULL;
    return id && id->name && strcmp(id->name, "range") == 0 && is_built_in(id) &&
                   (c->arg_count == 1 || c->arg_count == 2) ? e : NULL;
}

/* Is an element changed in its place, by `xs[i].n = v`? Then the list is not
 * told that it changed (Run.redone). */
static bool has_parts(const Iron_Type *elem) {
    return !is_scalar(bare(elem)) && !(elem && elem->kind == IRON_TYPE_RC);
}

static bool rounds_of(Run *r, const Iron_ForStmt *f, Rounds *q) {
    memset(q, 0, sizeof(*q));
    q->table = -1;
    if (f->is_comptime || !f->var_name) return false;
    if (is_table(bare(type_of(f->iterable)))) {
        const Iron_Type *t = bare(type_of(f->iterable));
        Val of = eval(r, f->iterable);
        if (r->left || of.kind != V_OBJ || (!is_whole(r, of.obj) && !(f->var_name2 && runs_blocks(r, t->object.elem2) && is_open(r, of.obj))) || (arrlen(r->temps) && temp_of(r, of) >= 0) || !t->object.elem2 != !f->var_name2) return false;
        q->table = of.obj;
        if (!is_whole(r, of.obj)) {
            if (has_copy_block(r, t->object.elem)) return false;
            q->list = first_entry(r, of.obj, NULL, t->object.elem2);
            q->elem = t->object.elem;
            if (f->var_name2) q->values = first_entry(r, of.obj, t->object.elem2, t->object.elem2);
            q->value = t->object.elem2;
            return true;
        }
        /* The value of a turn is what the table has for the copied key. */
        const bool runs = f->var_name2 ? has_copy_block(r, t->object.elem) : copies_out(r, t->object.elem);
        q->list = entries_of(r, of.obj, true, runs);
        q->elem = t->object.elem;
        if (!r->left && runs) copy_each(r, f->iterable, q->list.obj, q->elem, 0);
        for (ptrdiff_t i = 0; !r->left && runs && f->var_name2 && i < arrlen(r->objs[of.obj].slots); i++) {
            const Val k = i < arrlen(r->objs[q->list.obj].slots) ? r->objs[q->list.obj].slots[i].v : unknown(0);
            const char *name = k.kind == V_OBJ ? entry_of(r, f->iterable, of.obj, t, k) : NULL;
            const Slot *was = name && r->objs[of.obj].keys ? slot_in(r, r->objs[of.obj].keys - 1, name) : NULL;
            if (!was || was->v.kind != V_OBJ || was->v.obj != r->objs[k.obj].base) (void)stop(r);
        }
        if (f->var_name2) q->values = entries_of(r, of.obj, false, false);
        q->value = t->object.elem2;
        return true;
    }
    if (f->var_name2) return false;
    if (builtin_range(f->iterable)) {
        const Iron_CallExpr *c = (const Iron_CallExpr *)f->iterable;
        q->range = true;
        q->from = c->arg_count == 2 ? eval(r, c->args[0]) : number(0);
        q->to = eval(r, c->args[c->arg_count - 1]);
        return !r->left;
    }
    const Iron_Type *t = bare(type_of(f->iterable));
    if (!t || (t->kind != IRON_TYPE_ARRAY && t->kind != IRON_TYPE_VIEW)) return false;
    if (t->kind == IRON_TYPE_ARRAY && t->array.is_unordered) return false;   /* (nor is it said which is first) */
    q->list = eval_as(r, f->iterable, USE_UNSURE);
    q->elem = t->kind == IRON_TYPE_VIEW ? t->view.elem : t->array.elem;
    q->lent = t->kind == IRON_TYPE_VIEW;
    if (!r->left && (q->list.kind == V_OBJ || q->list.kind == V_REF) && r->objs[q->list.obj].list && !r->objs[q->list.obj].fixed) slot_read(r, q->list.obj, "#");
    if (q->list.kind >= V_REF && !same_at_any_time(r, q->list.obj, "[0]", q->elem)) (void)stop(r);
    /* It goes over one of a fixed length as it was. */
    if (!r->left && !q->lent && q->list.kind == V_OBJ && r->objs[q->list.obj].fixed && (!r->objs[q->list.obj].shared || has_parts(q->elem)))
        q->list = lent_copy(r, q->list, false);
    return !r->left && (q->list.kind == V_OBJ || q->list.kind == V_REF || q->list.kind == V_VIEW);
}

/* The element that a round of a loop has. Of a list whose order is not known
 * each round has another one, which is all that is said of it. */
static Val element_at(Run *r, int obj, long long k, const Iron_Type *elem) {
    const char *name = element_name(r, k);
    for (ptrdiff_t i = 0; i < arrlen(r->redone); i++)
        if (r->redone[i].obj == obj && strcmp(r->redone[i].name, name) == 0) return unknown(0);
    bool jumbled = r->objs[obj].jumbled;
    if (r->apart.on) r->objs[obj].jumbled = false;
    if (is_one_word(elem)) slot_read(r, obj, name);
    Val v = slot_get(r, obj, name, elem);
    r->objs[obj].jumbled = jumbled;
    return v;
}

/* The entry with this number of a list that is in no order. */
static Val entry_at(Run *r, int obj, long long k) {
    const Slot *s = r->objs[obj].lost ? NULL : slot_in(r, obj, element_name(r, k));
    return s ? s->v : stop(r);
}

/* A loop over the list or the table is done. */
static void loop_done(Run *r, int obj) {
    if (--r->objs[obj].looped > 0) return;
    for (ptrdiff_t i = arrlen(r->redone) - 1; i >= 0; i--)
        if (r->redone[i].obj == obj) arrdel(r->redone, i);
}

/* `n += k`, of a number from outside: what it holds in a round, and after
 * the loop, is up to the order. */
static bool carry_visit(Iron_Visitor *v, Iron_Node *n) {
    Run *r = v->ctx;
    const Iron_Node *to = n->kind == IRON_NODE_ASSIGN ? ((const Iron_AssignStmt *)n)->target : NULL;
    const Iron_Symbol *sym = to && to->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)to)->resolved_sym : NULL;
    if (!sym || !sym->decl_node || is_global(sym->decl_node)) return true;
    int at = binding_of(r, sym);
    if (at >= 0 && !binding_at(r, at)->is_place && binding_at(r, at)->v.kind <= V_BOOL) {
        binding_at(r, at)->v = unknown(0);
        r->oldest = CHANGED;
    }
    return true;
}

/* A loop starts whose rounds are in no order that is known: what holds is
 * what they do in any (see Apart). `was`: the loop around it. */
static void rounds_begin(Run *r);
static void rounds_end(Run *r, bool sure);

static void apart_begin(Run *r, bool jumbled, const Iron_Node *body, Apart *was) {
    *was = r->apart;
    if (!jumbled) return;
    Iron_Visitor v = { r, carry_visit, NULL };
    if (body) iron_ast_walk((Iron_Node *)body, &v);
    if (r->declaring) (void)stop(r);
    if (!was->on) rounds_begin(r);
    r->apart = (Apart){ .objs = (int)arrlen(r->objs), .bindings = (int)arrlen(r->bindings), .stores = (int)arrlen(r->stores),
                        .taken = (int)arrlen(r->taken), .writes = (int)arrlen(r->writes), .on = true };
}

/* A round is done. No other one is told what it left in what globals hold. */
static void apart_round(Run *r, bool jumbled, bool leaves) {
    if (!jumbled) return;
    if (leaves || arrlen(r->taken) > r->apart.taken) {
        r->apart.clash = true;
        (void)stop(r);
    }
    for (ptrdiff_t i = r->apart.stores; !r->left && i < arrlen(r->stores); i++) {
        int obj = r->stores[i].obj;
        arrsetlen(r->objs[obj].slots, 0);
        r->objs[obj].entries = NULL;
        r->objs[obj].lost = true;
        seen_by_calls(r, obj, NULL);
    }
}

/* A round that was not followed to its end may be the first one. */
static void apart_end(Run *r, bool jumbled, const Apart *was) {
    if (jumbled && (r->left || r->apart.clash) && arrlen(r->writes) > r->apart.writes) arrsetlen(r->writes, r->apart.writes);
    if (jumbled && !was->on) rounds_end(r, !r->left && !r->apart.clash);
    if (jumbled) r->apart = *was;
}

static bool calculates(Run *r, const Iron_Node *loop, long long from, long long to, bool lasts, bool all);

/* A loop that does nothing but `xs.push(k)` or `ch.send(k)`, from the round
 * `from` on: how much is there then is known, and what it is only when these
 * are numbers of a list. */
static bool fills(Run *r, const Iron_ForStmt *f, long long from, long long to) {
    long long rest = to - from;
    const Iron_Block *b = f->body && f->body->kind == IRON_NODE_BLOCK ? (const Iron_Block *)f->body : NULL;
    const Iron_MethodCallExpr *mc = b && b->stmt_count == 1 && b->stmts[0]->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)b->stmts[0] : NULL;
    const Iron_Node *of = mc ? without_address(mc->object) : NULL;
    if (!of || of->kind != IRON_NODE_IDENT || mc->arg_count != 1 || !is_scalar(type_of(mc->args[0])) || !is_plain(mc->args[0], 0)) return false;
    const Iron_Type *t = behind(type_of(of));
    bool send = named_sync(t, "Channel") && strcmp(mc->method, "send") == 0;
    if (!send && !(t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && strcmp(mc->method, "push") == 0)) return false;
    Val v = eval(r, of);
    if (r->left || (send ? v.kind != V_SYNC : v.kind != V_OBJ && v.kind != V_REF)) return false;
    Obj *o = &r->objs[v.obj];
    if (o->len < 0 || o->lost || o->looped || rest > (send ? o->room - o->len : INT_MAX - o->len)) return false;
    if (!send && calculates(r, (const Iron_Node *)f, from, to, false, false)) return true;
    if (!send) grows(r, v.obj);
    r->objs[v.obj].len += (int)rest;
    touched(r, v.obj);
    return true;
}

/* What the loop names lies in the slot of an object. One that is not the
 * turn's own is read and written by `main` alone, before the turns. */
static bool number_in(Run *r, Place p, const Iron_Type *type, Val *v) {
    const Obj *o = &r->objs[p.at];
    read_there(r, p.at, p.name);
    if (o->ended || o->either || (!r->in_main && (o->shared || o->given) && !r->outlasts)) return false;
    if (o->shared && r->outlasts && is_scalar(type)) {
        *v = unknown(0);
        return true;
    }
    *v = slot_get(r, p.at, p.name, type);
    return !r->left;
}

/* What such a loop left. */
static Val number_left(bool known, bool with_point, bool truth, long long n) {
    return !known ? unknown(0) : with_point ? real(real_of((Val){ .n = n })) : truth ? truth_of(n != 0) : number(n);
}

/* What is there, as such a loop has it. */
static Iron_NumberValue for_numbers(Val v, const Iron_Type *type) {
    if ((v.kind == V_REF || v.kind == V_OBJ) && !v.may_be_null && !v.weak) return (Iron_NumberValue){ .kind = IRON_NUMBER_OBJECT, .obj = v.obj, .count = -1 };
    if (v.kind == V_VIEW) return (Iron_NumberValue){ .kind = IRON_NUMBER_OBJECT, .obj = v.obj, .first = v.n, .count = v.count };
    if (type && iron_type_is_float(type)) return (Iron_NumberValue){ .kind = v.kind == V_UNKNOWN && v.real && !v.rough ? IRON_NUMBER_REAL : IRON_NUMBER_UNKNOWN, .n = v.n };
    bool known = v.kind == (type && type->kind == IRON_TYPE_BOOL ? V_BOOL : V_INT);
    return (Iron_NumberValue){ .kind = known ? IRON_NUMBER_KNOWN : IRON_NUMBER_UNKNOWN, .n = v.n };
}

/* The variable that such a loop names, and what it holds; false when it may
 * not be written there. */
static bool variable_for_numbers(void *run, const Iron_Symbol *sym, const Iron_Type *type, Iron_NumberPlace *to, Iron_NumberValue *is) {
    Run *r = run;
    const Iron_Node *d = sym->decl_node;
    int at = is_global(d) ? OUTSIDE : binding_of(r, sym);
    Place p;
    Val v = unknown(0);
    if (r->left) return false;
    if (at >= 0 && binding_at(r, at)->pointer) return false;
    if (at >= 0) {
        p = binding_at(r, at)->is_place ? binding_at(r, at)->place : (Place){ .local = true, .at = at };
        if (p.at < 0) return false;
        if (p.local) v = binding_at(r, p.at)->v;
        else if (!number_in(r, p, type, &v)) return false;
    } else {
        long long n;
        if (is_scalar(type) && d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0 && constant(((const Iron_ValDecl *)d)->init, &n, 0)) {
            *is = for_numbers(number(n), type);
            return false;
        }
        if (!r->in_main || !is_global(d) || (d->kind != IRON_NODE_VAR_DECL && is_scalar(type))) return false;
        p = (Place){ .at = root_of(r, sym, type), .name = "" };
        v = read_place(r, p, type);
        if (r->left) return false;
    }
    *to = (Iron_NumberPlace){ .local = p.local, .at = p.at, .name = p.name };
    *is = for_numbers(v, type);
    return true;
}

static bool field_for_numbers(void *run, int obj, const char *name, const Iron_Type *type, Iron_NumberValue *is) {
    Run *r = run;
    Val v;
    if (r->left || !number_in(r, (Place){ .at = obj, .name = field_name(r, name) }, type, &v)) return false;
    *is = for_numbers(v, type);
    return true;
}

/* May the loop have what is in the list? */
static bool lists_for_numbers(const Run *r, int obj) {
    const Obj *o = &r->objs[obj];
    return !r->left && o->list && !o->lost && !o->jumbled && !o->ended && !o->either && o->len >= 0 && (r->in_main || (!o->shared && !o->given)) && !r->apart.on;
}

static bool element_for_numbers(void *run, int obj, int k, const Iron_Type *type, Iron_NumberValue *is) {
    Run *r = run;
    if (!lists_for_numbers(r, obj)) return false;
    Val v = slot_get(r, obj, element_name(r, k), type);
    if (r->left) return false;
    *is = for_numbers(v, type);
    return true;
}

static int length_for_numbers(void *run, int obj) { return lists_for_numbers(run, obj) ? ((const Run *)run)->objs[obj].len : -1; }

/* What is in the list of numbers: a copy of its own. */
static bool numbers_of(void *run, int obj, const Iron_Type *list, Iron_ListNumber **in) {
    Run *r = run;
    if (!lists_for_numbers(r, obj)) return false;
    const Obj o = r->objs[obj];
    const Iron_Type *elem = list ? behind(list)->array.elem : NULL;   /* (not asked of a long one) */
    if (o.len > r->numbers) return false;
    r->numbers -= o.len;
    arrsetlen(*in, 0);
    for (int k = 0; k < o.len; k++) {
        Val v = unknown(0);
        if (o.len <= LIST_MAX) v = slot_get(r, obj, element_name(r, k), elem);
        else if (o.many && k < o.many_count) v = (Val){ .kind = o.many[k].known ? V_INT : V_UNKNOWN, .n = o.many[k].n };
        arrput(*in, as_number(v));
    }
    for (ptrdiff_t i = 0; o.len > LIST_MAX && i < arrlen(r->objs[obj].slots); i++) {
        const Slot s = r->objs[obj].slots[i];
        long long k = *s.name == '[' && s.name[1] >= '0' && s.name[1] <= '9' ? strtoll(s.name + 1, NULL, 10) : -1;
        if (k >= 0 && k < o.len) (*in)[k] = as_number(s.v);
    }
    return !r->left;
}

/* What is in the map or the set. The key of a slot is as element_of has it. */
static bool ask_table(void *run, int obj, const Iron_Type *type, Iron_TableEntry **in) {
    Run *r = run;
    const Obj o = r->objs[obj];
    const Iron_Type *value = behind(type)->object.elem2;
    if (r->left || o.ended || o.either || o.keys || r->apart.on || (!r->in_main && (o.shared || o.given)) || !(o.entries ? o.reach <= REACH_OWN || !o.shared : is_whole(r, obj)))
        return false;
    const int count = o.entries ? o.entry_count : (int)arrlen(o.slots);
    if (count > r->numbers) return false;
    r->numbers -= count;
    for (int i = 0; i < count; i++) {
        if (o.entries) {
            arrput(*in, o.entries[i]);
            continue;
        }
        const Slot s = r->objs[obj].slots[i];
        const char *key = s.name + 1;
        Iron_TableEntry e = { .v = value ? for_numbers(s.v, value) : (Iron_NumberValue){ .kind = IRON_NUMBER_UNKNOWN } };
        e.key = *key == '#' ? (long long)strtoull(key + 1, NULL, 16) : *key == 't' ? 1 : *key == 'f' ? 0 : strtoll(key, NULL, 10);
        arrput(*in, e);
    }
    return true;
}

static int by_key(const void *a, const void *b) {
    long long x = ((const Iron_TableEntry *)a)->key, y = ((const Iron_TableEntry *)b)->key;
    return (x > y) - (x < y);
}

/* A value that such a loop left in a map. */
static Val from_loop(Run *r, const Iron_TurnNumbers *t, Iron_NumberValue v, const Iron_Type *type, int depth) {
    const Iron_Type *is = bare(type);
    if (v.kind == IRON_NUMBER_KNOWN) return is && is->kind == IRON_TYPE_BOOL ? truth_of(v.n != 0) : number(v.n);
    if (v.kind == IRON_NUMBER_OBJECT) return (Val){ .kind = is && is->kind == IRON_TYPE_RC ? V_REF : V_OBJ, .obj = v.obj };
    if (v.kind != IRON_NUMBER_MADE || !t || !is || is->kind != IRON_TYPE_OBJECT || depth > 8) return unknown(0);
    const int at = new_obj(r, false);
    r->objs[at].type = is->object.decl;
    const char *name;
    const Iron_Type *of;
    Iron_NumberValue in;
    for (int i = 0; !r->left && iron_turn_numbers_made(t, v.n, i, &name, &of, &in); i++) {
        const Val part = from_loop(r, t, in, of, depth + 1);
        arrput(r->objs[at].slots, ((Slot){ field_name(r, name), part }));
    }
    return (Val){ .kind = V_OBJ, .obj = at };
}

/* The map or the set has these entries now, in an order that is not known. */
static void put_table(Run *r, const Iron_TurnNumbers *t, int obj, const Iron_TableEntry *in, bool known, const Iron_Type *type) {
    const Iron_Type *key = bare(behind(type)->object.elem), *value = bare(behind(type)->object.elem2);
    const int count = (int)arrlen(in);
    touched(r, obj);
    if (r->left) return;
    if (r->objs[obj].shared) stored(r, obj, ANY_ELEMENT);
    seen_by_calls(r, obj, NULL);
    for (ptrdiff_t i = 0; r->objs[obj].copies && i < arrlen(r->objs); i++)   /* (as slot_put has it) */
        if (r->objs[i].base == obj && !r->objs[i].whole && !r->objs[i].entries) r->objs[i].lost = true;
    Iron_TableEntry *all = known && count > LIST_MAX ? iron_arena_alloc(r->arena, (size_t)count * sizeof(*in), _Alignof(Iron_TableEntry)) : NULL;
    arrsetlen(r->objs[obj].slots, 0);
    r->objs[obj].base = r->objs[obj].from = -1;
    r->objs[obj].order = ++r->orders;
    r->objs[obj].whole = known && count <= LIST_MAX;
    r->objs[obj].lost = !r->objs[obj].whole;
    if (all) {
        memcpy(all, in, (size_t)count * sizeof(*in));
        for (int i = 0; i < count; i++)   /* (an object may go, or get another number: pack) */
            if (all[i].v.kind != IRON_NUMBER_KNOWN) all[i].v = (Iron_NumberValue){ .kind = IRON_NUMBER_UNKNOWN };
        qsort(all, (size_t)count, sizeof(*all), by_key);
        r->objs[obj].entries = all;
        r->objs[obj].entry_count = count;
    }
    for (int i = 0; r->objs[obj].whole && i < count; i++) {
        Val at = key->kind == IRON_TYPE_STRING ? unknown((uint64_t)in[i].key) : key->kind == IRON_TYPE_BOOL ? truth_of(in[i].key != 0) : number(in[i].key), v = at;
        at.literal = key->kind == IRON_TYPE_STRING;
        if (!value) v = at;
        else v = from_loop(r, t, in[i].v, behind(type)->object.elem2, 0);
        if (r->left) return;
        arrput(r->objs[obj].slots, ((Slot){ element_of(r, at), v }));
    }
}

static bool changed_for_numbers(void *run, int obj, long long k) {
    const Run *r = run;
    const char *name = arrlen(r->redone) ? element_name(run, k) : NULL;
    for (ptrdiff_t i = 0; i < arrlen(r->redone); i++)
        if (r->redone[i].obj == obj && strcmp(r->redone[i].name, name) == 0) return true;
    return false;
}

static bool asked_alone(void *run, const Iron_Node *call, Iron_NumberValue *v);

static Iron_NumberSource numbers_source(Run *r) {
    return (Iron_NumberSource){ .run = r, .variable = variable_for_numbers, .field = field_for_numbers, .element = element_for_numbers,
                                .length = length_for_numbers, .numbers = numbers_of, .entries = ask_table, .changed = changed_for_numbers, .waits = asked_alone };
}

/* May the loop write the list? What it did is told of a list that no other
 * name leads to, or none but a handle that nothing is told of (stale). */
static bool takes_numbers(const Run *r, int obj) {
    const Obj *o = &r->objs[obj];
    return o->looped == 0 && (!o->shared || o->reach <= REACH_OWN);
}

/* The list has these numbers now (`known`: else it is not known which). */
static void put_numbers(Run *r, int obj, const Iron_ListNumber *in, bool known, const Iron_Type *type) {
    const Iron_Type *elem = behind(type)->array.elem;
    int len = (int)arrlen(in);
    if (!known || len != r->objs[obj].len) grows(r, obj);
    touched(r, obj);
    if (r->left) return;
    if (r->objs[obj].shared) stored(r, obj, ANY_ELEMENT);
    seen_by_calls(r, obj, NULL);
    for (ptrdiff_t i = 0; r->objs[obj].copies && i < arrlen(r->objs); i++)   /* (as slot_put has it) */
        if (r->objs[i].base == obj && !r->objs[i].whole) r->objs[i].lost = true;
    Iron_ListNumber *many = known && len > LIST_MAX ? iron_arena_alloc(r->arena, (size_t)len * sizeof(*in), _Alignof(Iron_ListNumber)) : NULL;
    arrsetlen(r->objs[obj].slots, 0);
    r->objs[obj].base = r->objs[obj].from = -1;
    r->objs[obj].stirred = true;
    if (!known || (len > LIST_MAX && !many)) {
        r->objs[obj].lost = true;
        r->objs[obj].len = -1;
        return;
    }
    r->objs[obj].len = len;
    if (many) memcpy(many, in, (size_t)len * sizeof(*in));
    r->objs[obj].many = many;
    r->objs[obj].many_count = many ? len : 0;
    for (int k = 0; !many && k < len; k++)
        slot_put(r, obj, element_name(r, k), in[k].real ? number_left(true, true, false, in[k].n) : !in[k].known ? unknown(0) : elem->kind == IRON_TYPE_BOOL ? truth_of(in[k].n != 0) : number(in[k].n));
}

/* Do the two lie in one place, or may they? */
typedef enum { APART, ONE_PLACE, NOT_TOLD } Alike;

static Alike alike(const Run *r, Place a, Place b) {
    if (a.local || b.local) return a.local && b.local && a.at == b.at ? ONE_PLACE : APART;
    if (strcmp(a.name, b.name) != 0) return APART;
    if (a.at == b.at) return ONE_PLACE;
    const Obj *x = &r->objs[a.at], *y = &r->objs[b.at];   /* (as `stale` has it) */
    return x->shared && y->shared && x->reach != REACH_SURE && y->reach != REACH_SURE && (x->reach != REACH_OWN || y->reach != REACH_OWN) ? NOT_TOLD : APART;
}

/* Is each number of the list or the table known? */
static bool all_known(const Iron_ListLeft *l) {
    const bool values = l->table && behind(l->type)->object.elem2;
    for (ptrdiff_t k = 0; l->known && !l->table && k < arrlen(l->in); k++)
        if (!l->in[k].known && !l->in[k].real) return false;
    for (ptrdiff_t k = 0; l->known && values && k < arrlen(l->entries); k++)
        if (l->entries[k].v.kind != IRON_NUMBER_KNOWN) return false;
    return l->known;
}

/* Puts what such a loop left where it lies; false when it is not known where
 * that is, and then nothing is. `all`: nor when some of it is not known. */
static bool put_back(Run *r, const Iron_TurnNumbers *t, bool all) {
    Iron_NumberLeft *numbers = NULL;
    Iron_ListLeft *lists = NULL;
    iron_turn_numbers_left(t, &numbers, &lists);
    bool told = !r->left;
    for (ptrdiff_t i = 0; all && i < arrlen(numbers) && told; i++) told = !numbers[i].written || numbers[i].known;
    for (ptrdiff_t i = 0; all && i < arrlen(lists) && told; i++) told = !lists[i].written || all_known(&lists[i]);
    for (ptrdiff_t i = 0; i < arrlen(lists) && told; i++) {
        told = !lists[i].written || (takes_numbers(r, lists[i].obj) && !(lists[i].replaced && r->objs[lists[i].obj].in_call));
        const bool own = lists[i].written && told && r->objs[lists[i].obj].shared && r->objs[lists[i].obj].reach == REACH_OWN;
        for (ptrdiff_t k = 0; own && k < arrlen(lists) && told; k++)   /* (may the loop have read it by another way?) */
            told = !r->objs[lists[k].obj].shared || r->objs[lists[k].obj].reach <= REACH_OWN;
    }
    for (ptrdiff_t i = 0; i < arrlen(numbers) && told; i++) {
        const Iron_NumberPlace a = numbers[i].at;
        if (!numbers[i].written || a.local || r->objs[a.at].reach == REACH_SURE) continue;
        for (ptrdiff_t k = 0; k < arrlen(numbers) && told; k++) {
            const Iron_NumberPlace b = numbers[k].at;
            told = k == i || alike(r, (Place){ .local = a.local, .at = a.at, .name = a.name }, (Place){ .local = b.local, .at = b.at, .name = b.name }) != NOT_TOLD;
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(numbers) && told && !r->left; i++) {
        const Iron_NumberLeft n = numbers[i];
        if (!n.written) continue;
        write_place(r, (Place){ .local = n.at.local, .at = n.at.at, .name = n.at.name }, number_left(n.known, n.real, n.truth, n.n), NULL);
    }
    for (ptrdiff_t i = 0; i < arrlen(lists) && told && !r->left; i++)
        if (lists[i].table && lists[i].written) put_table(r, t, lists[i].obj, lists[i].entries, lists[i].known, lists[i].type);
        else if (lists[i].written) put_numbers(r, lists[i].obj, lists[i].in, lists[i].known, lists[i].type);
    for (ptrdiff_t i = 0; i < arrlen(lists); i++) arrfree(lists[i].entries);
    arrfree(numbers);
    arrfree(lists);
    return told;
}

typedef struct { bool outer, skips, lost; } LoopReads;   /* `outer`: it reads places of others; `skips`: it has a `continue` */

/* `maybe`: a round may not come to it. */
static void loop_reads(LoopReads *in, const Iron_Node *n, bool maybe) {
    if (!n || in->lost) return;
    switch ((int)n->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_BOOL_LIT: case IRON_NODE_BREAK: return;
        case IRON_NODE_CONTINUE: in->skips = true; return;
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
            in->lost |= !sym || (is_global(sym->decl_node) && maybe);
            in->outer |= sym && is_global(sym->decl_node);
            return;
        }
        case IRON_NODE_FIELD_ACCESS:
            in->lost |= maybe;
            in->outer = true;
            loop_reads(in, ((const Iron_FieldAccess *)n)->object, maybe);
            return;
        case IRON_NODE_UNARY: loop_reads(in, ((const Iron_UnaryExpr *)n)->operand, maybe); return;
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)n;
            loop_reads(in, b->left, maybe);
            loop_reads(in, b->right, maybe || b->op == (Iron_OpKind)IRON_TOK_AND || b->op == (Iron_OpKind)IRON_TOK_OR);
            return;
        }
        case IRON_NODE_CALL: {   /* (`range(n)`) */
            const Iron_CallExpr *c = (const Iron_CallExpr *)n;
            in->lost |= !builtin_range(n);
            for (int i = 0; i < c->arg_count; i++) loop_reads(in, c->args[i], maybe);
            return;
        }
        case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: {
            const Iron_Node *init = n->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)n)->init : ((const Iron_VarDecl *)n)->init;
            in->lost |= !init || !is_scalar(type_of(init));
            loop_reads(in, init, maybe);
            return;
        }
        case IRON_NODE_ASSIGN:   /* (a handle that is given another object leads to other places in each round) */
            in->lost |= !is_scalar(type_of(((const Iron_AssignStmt *)n)->target));
            loop_reads(in, ((const Iron_AssignStmt *)n)->value, maybe);
            loop_reads(in, ((const Iron_AssignStmt *)n)->target, maybe);
            return;
        case IRON_NODE_BLOCK:
            for (int i = 0; i < ((const Iron_Block *)n)->stmt_count; i++) loop_reads(in, ((const Iron_Block *)n)->stmts[i], maybe);
            return;
        case IRON_NODE_IF: {
            const Iron_IfStmt *f = (const Iron_IfStmt *)n;
            loop_reads(in, f->condition, maybe);
            loop_reads(in, f->body, true);
            for (int i = 0; i < f->elif_count; i++) {
                loop_reads(in, f->elif_conds[i], true);
                loop_reads(in, f->elif_bodies[i], true);
            }
            loop_reads(in, f->else_body, true);
            return;
        }
        case IRON_NODE_FOR:
            in->lost |= ((const Iron_ForStmt *)n)->is_parallel || !builtin_range(((const Iron_ForStmt *)n)->iterable);
            loop_reads(in, ((const Iron_ForStmt *)n)->iterable, maybe);
            loop_reads(in, ((const Iron_ForStmt *)n)->body, true);
            return;
        case IRON_NODE_WHILE:
            loop_reads(in, ((const Iron_WhileStmt *)n)->condition, maybe);
            loop_reads(in, ((const Iron_WhileStmt *)n)->body, true);
            return;
        default: in->lost = true;
    }
}

/* Is it told all that the loop reads, when it is calculated from here on? A place whose
 * value is not known is not always asked for there, so the loop has nothing but names of
 * the turn and numbers, or rounds were followed (`followed`) and each one reads the same
 * places (`if k == 999 { t = self.p.n }` does not). */
static bool reads_told(const Run *r, const Iron_Node *loop, bool followed) {
    LoopReads in = { false, false, false };
    if (!r->pair) return true;
    if (loop->kind == IRON_NODE_FOR) {
        in.lost = !builtin_range(((const Iron_ForStmt *)loop)->iterable);
        loop_reads(&in, ((const Iron_ForStmt *)loop)->body, false);
    } else {
        loop_reads(&in, ((const Iron_WhileStmt *)loop)->condition, false);
        loop_reads(&in, ((const Iron_WhileStmt *)loop)->body, false);
    }
    return !in.lost && (!in.outer || (followed && !in.skips));
}

/* The rest of a loop that only calculates with numbers: a `for` from the round
 * `from` on, or a `while`. `lasts`: it is too long to be followed node by node,
 * and so what it writes is better not known than the turn left. */
static bool calculates(Run *r, const Iron_Node *loop, long long from, long long to, bool lasts, bool all) {
    if (r->left || r->declaring) return false;
    Iron_TurnNumbers *t = iron_turn_numbers(r->table, loop);
    if (!t) return false;
    const Iron_NumberSource source = numbers_source(r);
    Iron_NumbersEnd end = iron_turn_numbers_run(t, &source, from, to, &r->numbers);
    if (!reads_told(r, loop, true)) not_followed(r);
    bool done = !r->left && (end == IRON_NUMBERS_DONE || (end == IRON_NUMBERS_LOST && lasts)) && put_back(r, t, all);
    iron_turn_numbers_free(t);
    return done;
}

/* `copy { for k in range(200000) { self.p.n += k } }`: a turn is not followed
 * through all of it. What the rounds until here wrote is known to be written, and
 * what the others leave there is not known, so the turn goes on after the loop
 * (#4173). Nothing of the loop is run for that: when it surely ends, each number
 * that it may write is lost. A place of others that no round wrote yet may be
 * written in one that was not followed, and then the turn is left. */
static bool wrote_there(const Run *r, const char *path);

static bool passed_over(Run *r, const Iron_Node *loop, long long from, long long to) {
    if (r->left || r->declaring || r->in_main || (r->joint && !r->way) || r->apart.on || r->closures) return false;
    Iron_TurnNumbers *t = iron_turn_numbers(r->table, loop);
    if (!t) return false;
    long long none = 0;
    r->outlasts = true;
    const Iron_NumberSource source = numbers_source(r);
    bool done = iron_turn_numbers_run(t, &source, from, to, &none) == IRON_NUMBERS_LOST && !r->left;
    r->outlasts = false;
    if (!reads_told(r, loop, true)) not_followed(r);
    Iron_NumberLeft *numbers = NULL;
    Iron_ListLeft *lists = NULL;
    iron_turn_numbers_left(t, &numbers, &lists);
    for (ptrdiff_t i = 0; i < arrlen(lists); i++) {
        done &= !lists[i].written || !r->objs[lists[i].obj].shared;
        arrfree(lists[i].entries);
    }
    for (ptrdiff_t i = 0; done && i < arrlen(numbers); i++) {
        const Iron_NumberPlace at = numbers[i].at;
        if (!numbers[i].written || at.local || !r->objs[at.at].shared) continue;
        const char *path = path_of(r, &r->objs[at.at], at.name);
        bool before = false;
        for (ptrdiff_t k = r->written; k < arrlen(r->writes) && !before; k++) before = strcmp(r->writes[k].path, path) == 0;
        before |= r->way && wrote_there(r, path);
        done = before;
    }
    arrfree(numbers);
    arrfree(lists);
    done = done && put_back(r, t, false);
    iron_turn_numbers_free(t);
    return done;
}

typedef struct { const Iron_Node *decl; const char *name; bool found; } NameScan;

static bool name_visit(Iron_Visitor *v, Iron_Node *n) {
    NameScan *s = v->ctx;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    s->found |= sym && sym->decl_node == s->decl && sym->name && strcmp(sym->name, s->name) == 0;
    return !s->found;
}

static bool decl_visit(Iron_Visitor *v, Iron_Node *n) {
    NameScan *s = v->ctx;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    s->found |= sym && sym->decl_node == s->decl;
    return !s->found;
}

/* ── Late rounds of a long loop ──────────────────────────────────────────── */

/* `for k in range(200000) { if k == 199999 { self.p.n += 1 } }` is not followed round
 * by round. But what tells such a round from the others is in the program: conditions
 * that its number alone decides (#4223). Rounds for which all of these come out alike
 * are of one kind. Those of a kind that
 *
 *   - did nothing when one of them was followed, from what there is now, do nothing
 *     now, when the number is named in nothing but these conditions (`idle`);
 *   - only sets numbers of its own function, and reads (`only_counts`), leaves nothing
 *     but these not known,
 *
 * are passed over, up to the next round of another kind. That one is followed. */
typedef struct {
    Run               *r;
    const Iron_Node   *loop, *body;
    const Iron_Node   *var;       /* the loop, or the declaration of what a `while` counts */
    const char        *name;
    const Iron_Node   *all[APART_MAX];   /* conditions, and the subjects of a `match` */
    int                count;
    const Iron_Node  **vals;      /* stb_ds: each `val` of the body */
    const Iron_Node  **set;       /* stb_ds: names of which the body assigns something, but for what a `while` counts */
    const Iron_Node  **numbers;   /* stb_ds: those that it assigns themselves */
    const Iron_Node  **made;      /* stb_ds: names that it declares, but for a `val` */
    const Iron_Node   *step;      /* `k += 1`, at the end of a `while` */
    bool               elsewhere; /* the number is named outside of these */
    bool               known;     /* they were looked for */
    bool               off;       /* too many of them, or something in the body that is not told of */
    uint64_t           idle[8], counts[8];
    int                idles, counted;
    int                shown;     /* rounds that pass_syncs followed for what they leave */
} Kinds;

typedef enum { TOLD_NO, TOLD_YES, TOLD_NOT } Told;

static bool among_nodes(const Iron_Node *const *set, const Iron_Node *n) {
    for (ptrdiff_t i = 0; i < arrlen(set); i++)
        if (set[i] == n) return true;
    return false;
}

/* What the name has now, with nothing asked or read for it; false: that is not known. */
static bool has_now(Run *r, const Iron_Node *e, Val *v, int depth) {
    e = without_address(e);
    if (!e || depth > 6) return false;
    if (e->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        if (!sym || !sym->decl_node || is_global(sym->decl_node)) return false;
        for (int f = (int)arrlen(r->frames) - 1, end = (int)arrlen(r->bindings); f >= 0; f = -1)
            for (int i = end - 1; i >= r->frames[f].first; i--)
                if (r->bindings[i].decl == sym->decl_node && strcmp(r->bindings[i].name, sym->name) == 0) {
                    if (r->bindings[i].is_place) return false;
                    *v = r->bindings[i].v;
                    return true;
                }
        return false;
    }
    if (e->kind != IRON_NODE_FIELD_ACCESS) return false;
    const Iron_FieldAccess *f = (const Iron_FieldAccess *)e;
    Val in;
    if (!has_now(r, f->object, &in, depth + 1) || (in.kind != V_OBJ && in.kind != V_REF) || in.may_be_null || in.weak) return false;
    for (int obj = in.obj, k = 0; obj >= 0 && k < 8; obj = r->objs[obj].base, k++) {
        const Obj *o = &r->objs[obj];
        if (o->lost || o->ended || o->jumbled) return false;
        for (ptrdiff_t i = 0; i < arrlen(o->slots); i++)
            if (strcmp(o->slots[i].name, f->field) == 0) {
                *v = o->slots[i].v;
                return !(o->shared && !r->joint);
            }
    }
    return false;
}

/* Is the object that it reads one that each round makes? Then there is another one now. */
static bool made_in_round(const Kinds *a, const Iron_Node *e) {
    e = without_address(e);
    while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX))
        e = without_address(e->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)e)->object : ((const Iron_FieldAccess *)e)->object);
    const Iron_Symbol *sym = e && e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    return sym && (among_nodes(a->vals, sym->decl_node) || among_nodes(a->made, sym->decl_node));
}

/* What the expression is in the round `k`, where the number of the round and what stays
 * as it is say so. */
static bool told_in_round(const Kinds *a, const Iron_Node *e, long long k, long long *n, int depth) {
    if (!e || depth > 12) return false;
    Run *r = a->r;
    if (constant(e, n, 0)) return true;
    switch ((int)e->kind) {
        case IRON_NODE_BOOL_LIT: *n = ((const Iron_BoolLit *)e)->value; return true;
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (!d || !sym->name) return false;
            if (d == a->var && strcmp(sym->name, a->name) == 0) {
                *n = k;
                return true;
            }
            if (among_nodes(a->set, d) || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL && d->kind != IRON_NODE_PARAM && d->kind != IRON_NODE_FOR)) return false;
            if (among_nodes(a->vals, d)) return told_in_round(a, ((const Iron_ValDecl *)d)->init, k, n, depth + 1);
            break;
        }
        case IRON_NODE_FIELD_ACCESS:
            if (made_in_round(a, e)) return false;
            break;
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            if (u->op == (Iron_OpKind)IRON_TOK_MINUS && is_int(type_of(e))) return told_in_round(a, u->operand, k, n, depth + 1) && iron_turn_changed_sign(*n, type_of(e), n);
            if (u->op != (Iron_OpKind)IRON_TOK_NOT || !told_in_round(a, u->operand, k, n, depth + 1)) return false;
            *n = !*n;
            return true;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            const Iron_Type *t = bare(type_of(mc->object));
            Val v;
            if (!t || t->kind != IRON_TYPE_ARRAY || !is_method(mc, "len", 0) || made_in_round(a, mc->object) || !has_now(r, mc->object, &v, 0) || v.kind != V_OBJ || r->objs[v.obj].lost || r->objs[v.obj].len < 0) return false;
            *n = r->objs[v.obj].len;
            return true;
        }
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            long long x, y;
            const int op = (int)b->op;
            if (op == IRON_TOK_AND || op == IRON_TOK_OR) {
                /* (one side may say it alone: `z > 0 and k == 99`, #4251) */
                const bool all = op == IRON_TOK_AND, one = told_in_round(a, b->left, k, &x, depth + 1), two = told_in_round(a, b->right, k, &y, depth + 1);
                if (!(one && two) && !(one && !x == all) && !(two && !y == all)) return false;
                *n = one && two ? (all ? x && y : x || y) : !all;
                return true;
            }
            if (!told_in_round(a, b->left, k, &x, depth + 1) || !told_in_round(a, b->right, k, &y, depth + 1)) return false;
            if (op == IRON_TOK_EQUALS || op == IRON_TOK_NOT_EQUALS) {
                const Iron_Type *t = type_of(b->left);
                if (!is_int(t) && !(t && t->kind == IRON_TYPE_BOOL)) return false;
                *n = (x == y) == (op == IRON_TOK_EQUALS);
                return true;
            }
            if (!is_int(type_of(b->left))) return false;
            switch (op) {
                case IRON_TOK_LESS:       *n = x < y; return true;
                case IRON_TOK_LESS_EQ:    *n = x <= y; return true;
                case IRON_TOK_GREATER:    *n = x > y; return true;
                case IRON_TOK_GREATER_EQ: *n = x >= y; return true;
                default: return iron_turn_calculated(op, x, y, type_of(e), n);
            }
        }
        default: return false;
    }
    Val v;
    if (!has_now(r, e, &v, 0) || (v.kind != V_INT && v.kind != V_BOOL)) return false;
    *n = v.n;
    return true;
}

/* Of a `var`. */
static const Iron_Type *number_type(const Iron_Node *d) {
    const Iron_VarDecl *v = d->kind == IRON_NODE_VAR_DECL ? (const Iron_VarDecl *)d : NULL;
    return !v ? NULL : v->declared_type ? v->declared_type : v->init ? type_of(v->init) : NULL;
}

static bool is_bool(const Iron_Type *t) { return t && t->kind == IRON_TYPE_BOOL; }

/* The `val`s of the body, and what it assigns. */
static bool set_visit(Iron_Visitor *v, Iron_Node *n) {
    Kinds *a = v->ctx;
    if (n->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)n)->binding_count == 0 && ((const Iron_ValDecl *)n)->init) arrput(a->vals, n);
    if (n->kind == IRON_NODE_ASSIGN && n != a->step) {
        const Iron_Node *to = without_address(((const Iron_AssignStmt *)n)->target);
        const bool itself = to && to->kind == IRON_NODE_IDENT;
        while (to && (to->kind == IRON_NODE_FIELD_ACCESS || to->kind == IRON_NODE_INDEX))
            to = without_address(to->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)to)->object : ((const Iron_FieldAccess *)to)->object);
        const Iron_Symbol *sym = to && to->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)to)->resolved_sym : NULL;
        if (sym && sym->decl_node) arrput(a->set, sym->decl_node);
        if (itself && sym && sym->decl_node) arrput(a->numbers, sym->decl_node);
        a->off |= sym && sym->decl_node == a->var;
    }
    if (n->kind == IRON_NODE_VAR_DECL || n->kind == IRON_NODE_FOR || (n->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)n)->binding_count)) {
        arrput(a->set, n);
        arrput(a->made, n);
    }
    /* (a lambda may be given another number, and a `var` argument may be assigned to) */
    a->off |= n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_DEFER;
    return true;
}

static bool is_number_pattern(const Iron_Node *p) {
    long long n;
    return p && p->kind == IRON_NODE_INT_LIT && iron_turn_literal(((const Iron_IntLit *)p)->value, &n);
}

/* The conditions that the number of the round tells, and whether it is named elsewhere. */
static bool apart_visit(Iron_Visitor *v, Iron_Node *n) {
    Kinds *a = v->ctx;
    long long is;
    if (n == a->step || (const Iron_Node *)n == NULL) return false;
    if (n->kind == IRON_NODE_MATCH) {
        const Iron_MatchStmt *m = (const Iron_MatchStmt *)n;
        bool numbers = is_int(type_of(m->subject)) && told_in_round(a, m->subject, 1, &is, 0);
        for (int i = 0; i < m->case_count && numbers; i++) numbers = m->cases[i]->kind == IRON_NODE_MATCH_CASE && is_number_pattern(((const Iron_MatchCase *)m->cases[i])->pattern);
        if (!numbers) return true;
        if (a->count < APART_MAX) a->all[a->count++] = n;
        else a->off = true;
        for (int i = 0; i < m->case_count; i++) iron_ast_walk(((const Iron_MatchCase *)m->cases[i])->body, v);
        if (m->else_body) iron_ast_walk(m->else_body, v);
        return false;
    }
    if (n->kind == IRON_NODE_BINARY && is_bool(type_of(n)) && told_in_round(a, n, 1, &is, 0)) {
        if (a->count < APART_MAX) a->all[a->count++] = n;
        else a->off = true;
        return false;
    }
    /* (`val x = k * 2` says no more than where `x` is named) */
    if (n->kind == IRON_NODE_VAL_DECL && among_nodes(a->vals, n) && is_int(type_of(((const Iron_ValDecl *)n)->init)) && told_in_round(a, ((const Iron_ValDecl *)n)->init, 1, &is, 0)) return false;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (sym && sym->decl_node == a->var) a->elsewhere = true;
    if (sym && among_nodes(a->vals, sym->decl_node) && is_int(type_of(n)) && told_in_round(a, n, 1, &is, 0)) a->elsewhere = true;
    return true;
}

/* Is the number of the round in it? */
static bool names_it(const Kinds *a, const Iron_Node *e) {
    NameScan s = { .decl = a->var, .name = a->name };
    Iron_Visitor v = { &s, name_visit, NULL };
    iron_ast_walk((Iron_Node *)e, &v);
    return s.found;
}

static void look_for_apart(Kinds *a) {
    if (a->known) return;
    a->known = true;
    Iron_Visitor set = { a, set_visit, NULL }, in = { a, apart_visit, NULL };
    iron_ast_walk((Iron_Node *)a->body, &set);
    if (!a->off) iron_ast_walk((Iron_Node *)a->body, &in);
}

/* Which case of the `match`, or what the condition says. */
static bool answer_in_round(const Kinds *a, const Iron_Node *e, long long k, long long *n) {
    if (e->kind != IRON_NODE_MATCH) return told_in_round(a, e, k, n, 0);
    const Iron_MatchStmt *m = (const Iron_MatchStmt *)e;
    long long is, of;
    if (!told_in_round(a, m->subject, k, &is, 0)) return false;
    *n = -1;
    for (int i = 0; i < m->case_count && *n < 0; i++)
        if (iron_turn_literal(((const Iron_IntLit *)((const Iron_MatchCase *)m->cases[i])->pattern)->value, &of) && of == is) *n = i;
    return true;
}

/* What the conditions say in the round, as one number; 0: one of them is not told. */
static uint64_t kind_of_round(const Kinds *a, long long k) {
    uint64_t h = 0x6b696e64;
    for (int i = 0; i < a->count; i++) {
        long long is;
        if (!answer_in_round(a, a->all[i], k, &is)) return 0;
        h = hash_u64(h, (uint64_t)is);
    }
    return h | 1;
}

static bool is_kind(const uint64_t *of, int count, uint64_t kind) {
    for (int i = 0; i < count; i++)
        if (of[i] == kind) return true;
    return false;
}

/* The numbers from around the loop that the expression names, as one. */
static uint64_t outer_numbers(const Kinds *a, const Iron_Node *e, int depth) {
    long long n = 0;
    if (!e || depth > 12) return 1;
    switch ((int)e->kind) {
        case IRON_NODE_BINARY: return hash_u64(outer_numbers(a, ((const Iron_BinaryExpr *)e)->left, depth + 1), outer_numbers(a, ((const Iron_BinaryExpr *)e)->right, depth + 1));
        case IRON_NODE_UNARY: return hash_u64(7, outer_numbers(a, ((const Iron_UnaryExpr *)e)->operand, depth + 1));
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            if (sym && sym->decl_node == a->var) return 3;
            if (sym && among_nodes(a->vals, sym->decl_node)) return hash_u64(5, outer_numbers(a, ((const Iron_ValDecl *)sym->decl_node)->init, depth + 1));
            break;
        }
        default: break;
    }
    return told_in_round(a, e, 0, &n, 0) ? hash_u64(11, (uint64_t)n) : 13;
}

/* What the body names or reads that stays as it is while rounds are passed over: what
 * they come to is up to all of it. */
typedef struct { const Kinds *a; uint64_t key; } Leaves;

static bool leaves_visit(Iron_Visitor *v, Iron_Node *n) {
    Leaves *s = v->ctx;
    if (n->kind == IRON_NODE_IDENT || n->kind == IRON_NODE_FIELD_ACCESS || n->kind == IRON_NODE_METHOD_CALL)
        s->key = hash_u64(hash_u64(s->key, (uint64_t)(uintptr_t)n), outer_numbers(s->a, n, 0));
    return true;
}

/* The first round from `from` on that is of none of these kinds; `end`: there is none,
 * -1: that is not told. */
static long long next_apart(Kinds *a, const uint64_t *kinds, int count, long long from, long long end) {
    Run *r = a->r;
    uint64_t key = hash_u64(hash_u64((uint64_t)(uintptr_t)a->body, (uint64_t)from), (uint64_t)end);
    for (int i = 0; i < count; i++) key = hash_u64(key, kinds[i]);
    /* (the numbers from around the loop are not the same in each turn) */
    for (int i = 0; i < a->count; i++) key = hash_u64(key, outer_numbers(a, a->all[i]->kind == IRON_NODE_MATCH ? ((const Iron_MatchStmt *)a->all[i])->subject : a->all[i], 0));
    const ptrdiff_t at = hmgeti(r->apart_rounds, key);
    if (at >= 0) return r->apart_rounds[at].value;
    long long k = from;
    for (; k < end; k++) {
        r->apart_asked += a->count + 1;
        if (r->apart_asked > APART_ALL) return -1;
        const uint64_t kind = kind_of_round(a, k);
        if (!kind || !is_kind(kinds, count, kind)) break;
    }
    hmput(r->apart_rounds, key, k);
    return k;
}

/* Nothing happens where it is read, and it stops no program. `reads`: something that is
 * not a name of the function. */
static bool is_calm(Kinds *a, const Iron_Node *e, bool *reads, int depth) {
    e = without_address(e);
    if (!e || depth > 12) return false;
    long long n;
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_BOOL_LIT: case IRON_NODE_FLOAT_LIT: return true;
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            if (!sym || !sym->decl_node) return false;
            *reads |= is_global(sym->decl_node);
            return true;
        }
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_Type *t = type_of(((const Iron_FieldAccess *)e)->object);
            *reads = true;
            return t && t->kind != IRON_TYPE_NULLABLE && is_calm(a, ((const Iron_FieldAccess *)e)->object, reads, depth + 1);
        }
        case IRON_NODE_UNARY: {
            const Iron_OpKind op = ((const Iron_UnaryExpr *)e)->op;
            return (op == (Iron_OpKind)IRON_TOK_NOT || op == (Iron_OpKind)IRON_TOK_MINUS) && is_calm(a, ((const Iron_UnaryExpr *)e)->operand, reads, depth + 1);
        }
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            if (!is_scalar(type_of(b->left)) || is_string(type_of(b->left))) return false;
            if ((b->op == (Iron_OpKind)IRON_TOK_SLASH || b->op == (Iron_OpKind)IRON_TOK_PERCENT) && is_int(type_of(e)) && (!constant(b->right, &n, 0) || n == 0)) return false;
            if ((b->op == (Iron_OpKind)IRON_TOK_SHL || b->op == (Iron_OpKind)IRON_TOK_SHR) && (!constant(b->right, &n, 0) || n < 0)) return false;
            return is_calm(a, b->left, reads, depth + 1) && is_calm(a, b->right, reads, depth + 1);
        }
        case IRON_NODE_METHOD_CALL: {   /* (`on.get()`: nobody else has to come between) */
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            const Iron_Type *t = type_of(mc->object);
            *reads = true;
            if (t && bare(t)->kind == IRON_TYPE_ARRAY && is_method(mc, "len", 0)) return is_calm(a, mc->object, reads, depth + 1);
            return a->r->joint && is_method(mc, "get", 0) && (named_sync(t, "AtomicInt") || named_sync(t, "AtomicBool")) && is_calm(a, mc->object, reads, depth + 1);
        }
        default: return false;
    }
}

/* What the condition is in the round, also where a part of it is not told: `g.get() > i
 * and k == 999`. */
static Told condition_in_round(const Kinds *a, const Iron_Node *e, long long k, int depth) {
    long long is;
    if (told_in_round(a, e, k, &is, 0)) return is ? TOLD_YES : TOLD_NO;
    const Iron_BinaryExpr *b = e->kind == IRON_NODE_BINARY ? (const Iron_BinaryExpr *)e : NULL;
    if (!b || depth > 12 || (b->op != (Iron_OpKind)IRON_TOK_AND && b->op != (Iron_OpKind)IRON_TOK_OR)) return TOLD_NOT;
    const Told x = condition_in_round(a, b->left, k, depth + 1), y = condition_in_round(a, b->right, k, depth + 1);
    const Told ends = b->op == (Iron_OpKind)IRON_TOK_AND ? TOLD_NO : TOLD_YES;
    return x == ends || y == ends ? ends : x == y ? x : TOLD_NOT;
}

/* Does the round `k` do nothing but to read, and to set numbers that are names of the function? */
static bool only_counts(Kinds *a, const Iron_Node *s, long long k, bool *reads, int depth) {
    if (!s) return true;
    if (depth > 24) return false;
    switch ((int)s->kind) {
        case IRON_NODE_BLOCK:
            for (int i = 0; i < ((const Iron_Block *)s)->stmt_count; i++)
                if (!only_counts(a, ((const Iron_Block *)s)->stmts[i], k, reads, depth + 1)) return false;
            return true;
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *d = (const Iron_ValDecl *)s;
            return d->binding_count == 0 && d->init && is_scalar(type_of(d->init)) && !is_string(type_of(d->init)) && is_calm(a, d->init, reads, 0);
        }
        case IRON_NODE_VAR_DECL: {
            const Iron_VarDecl *d = (const Iron_VarDecl *)s;
            return d->init && is_scalar(type_of(d->init)) && !is_string(type_of(d->init)) && is_calm(a, d->init, reads, 0);
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *to = (const Iron_AssignStmt *)s;
            const Iron_Node *target = without_address(to->target);
            const Iron_Symbol *sym = target && target->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)target)->resolved_sym : NULL;
            if (s == a->step) return true;
            long long n;
            const int op = to->op == (Iron_OpKind)IRON_TOK_ASSIGN ? IRON_TOK_ASSIGN : iron_turn_plain_operator(to->op);
            if ((op == IRON_TOK_SLASH || op == IRON_TOK_PERCENT || op == IRON_TOK_SHL || op == IRON_TOK_SHR) && is_int(type_of(target)) && (!constant(to->value, &n, 0) || n <= 0)) return false;
            return op != IRON_TOK_EOF && sym && sym->decl_node && !is_global(sym->decl_node) && is_scalar(type_of(target)) && !is_string(type_of(target)) && is_calm(a, to->value, reads, 0);
        }
        case IRON_NODE_IF: {
            const Iron_IfStmt *f = (const Iron_IfStmt *)s;
            if (f->is_comptime) return false;
            for (int i = -1; i < f->elif_count; i++) {
                const Iron_Node *c = i < 0 ? f->condition : f->elif_conds[i], *body = i < 0 ? f->body : f->elif_bodies[i];
                if (!is_calm(a, c, reads, 0)) return false;
                const Told is = condition_in_round(a, c, k, 0);
                if (is != TOLD_NO && !only_counts(a, body, k, reads, depth + 1)) return false;
                if (is == TOLD_YES) return true;
            }
            return only_counts(a, f->else_body, k, reads, depth + 1);
        }
        case IRON_NODE_CONTINUE: return a->step == NULL;
        case IRON_NODE_FOR: {   /* (`continue` there is its own, and it ends) */
            const Iron_ForStmt *f = (const Iron_ForStmt *)s;
            const Iron_Node *q = f->is_parallel ? NULL : builtin_range(f->iterable);
            const Iron_CallExpr *c = (const Iron_CallExpr *)q;
            for (int i = 0; c && i < c->arg_count; i++)
                if (!is_calm(a, c->args[i], reads, 0)) return false;
            return c && only_counts(a, f->body, k, reads, depth + 1);
        }
        default: return false;
    }
}

/* The numbers that the rounds set, while they are calculated. */
typedef struct { const Iron_Node *decl; Binding *to; long long n; bool known; } Counted;
enum { COUNTED_MAX = 8 };
typedef struct { Counted all[COUNTED_MAX]; int count; long long left; bool over; } Counting;

static bool number_of(const Kinds *a, Counting *c, const Iron_Node *e, long long k, long long *n, int depth) {
    e = without_address(e);
    if (!e || depth > 12 || c->left-- <= 0) return false;
    const Iron_Symbol *sym = e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    for (int i = 0; sym && i < c->count; i++)
        if (c->all[i].decl == sym->decl_node) {
            *n = c->all[i].n;
            return c->all[i].known;
        }
    if (sym && among_nodes(a->vals, sym->decl_node)) return number_of(a, c, ((const Iron_ValDecl *)sym->decl_node)->init, k, n, depth + 1);   /* (what it is made of may have changed: counts_all) */
    const Iron_BinaryExpr *b = e->kind == IRON_NODE_BINARY ? (const Iron_BinaryExpr *)e : NULL;
    const Iron_UnaryExpr *u = e->kind == IRON_NODE_UNARY ? (const Iron_UnaryExpr *)e : NULL;
    if (u && u->op == (Iron_OpKind)IRON_TOK_NOT) {
        if (!number_of(a, c, u->operand, k, n, depth + 1)) return false;
        *n = !*n;
        return true;
    }
    if (!b) return told_in_round(a, e, k, n, 0);
    const int op = (int)b->op;
    long long x, y;
    const bool first = number_of(a, c, b->left, k, &x, depth + 1);
    if (op == IRON_TOK_AND || op == IRON_TOK_OR) {
        const bool ends = op == IRON_TOK_OR;
        if (first && (x != 0) == ends) {
            *n = ends;
            return true;
        }
        const bool second = number_of(a, c, b->right, k, &y, depth + 1);
        *n = second ? y != 0 : 0;
        return second && (first || (y != 0) == ends);
    }
    if (!first || !number_of(a, c, b->right, k, &y, depth + 1)) return false;
    const Iron_Type *t = type_of(b->left);
    if (!is_int(t) && !(is_bool(t) && (op == IRON_TOK_EQUALS || op == IRON_TOK_NOT_EQUALS))) return false;
    switch (op) {
        case IRON_TOK_EQUALS:     *n = x == y; return true;
        case IRON_TOK_NOT_EQUALS: *n = x != y; return true;
        case IRON_TOK_LESS:       *n = x < y; return true;
        case IRON_TOK_LESS_EQ:    *n = x <= y; return true;
        case IRON_TOK_GREATER:    *n = x > y; return true;
        case IRON_TOK_GREATER_EQ: *n = x >= y; return true;
        default: return iron_turn_calculated(op, x, y, type_of(e), n);
    }
}

/* Calculates the round `k`, of which only_counts said that it does nothing else. */
static Go count_round(const Kinds *a, Counting *c, const Iron_Node *s, long long k) {
    if (!s || c->over) return GO_ON;
    long long n = 0;
    if (c->left-- <= 0) c->over = true;
    switch ((int)s->kind) {
        case IRON_NODE_BLOCK:
            for (int i = 0; i < ((const Iron_Block *)s)->stmt_count; i++)
                if (count_round(a, c, ((const Iron_Block *)s)->stmts[i], k) != GO_ON) return GO_CONTINUE;
            return GO_ON;
        case IRON_NODE_VAL_DECL: return GO_ON;
        case IRON_NODE_CONTINUE: return GO_CONTINUE;
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *to = (const Iron_AssignStmt *)s;
            if (s == a->step) return GO_ON;
            const Iron_Symbol *sym = ((const Iron_Ident *)without_address(to->target))->resolved_sym;
            Counted *is = NULL;
            for (int i = 0; i < c->count; i++)
                if (c->all[i].decl == sym->decl_node) is = &c->all[i];
            if (!is) {
                c->over = true;
                return GO_ON;
            }
            bool known = number_of(a, c, to->value, k, &n, 0);
            if (known && to->op != (Iron_OpKind)IRON_TOK_ASSIGN) known = is->known && iron_turn_calculated(iron_turn_plain_operator(to->op), is->n, n, type_of(to->target), &n);
            is->known = known;
            is->n = n;
            return GO_ON;
        }
        case IRON_NODE_IF: {
            const Iron_IfStmt *f = (const Iron_IfStmt *)s;
            for (int i = -1; i < f->elif_count; i++) {
                if (!number_of(a, c, i < 0 ? f->condition : f->elif_conds[i], k, &n, 0)) {
                    c->over = true;
                    return GO_ON;
                }
                if (n) return count_round(a, c, i < 0 ? f->body : f->elif_bodies[i], k);
            }
            return count_round(a, c, f->else_body, k);
        }
        default: c->over = true; return GO_ON;
    }
}

/* What the rounds from `k` to `next` set, when that can be calculated. */
static bool counts_all(Kinds *a, long long k, long long next) {
    Run *r = a->r;
    Counting c = { .left = COUNT_ALL - r->count_used };
    const long long had_left = c.left;
    uint64_t key = hash_u64(hash_u64(hash_u64(0x636f756e74, (uint64_t)(uintptr_t)a->body), (uint64_t)k), (uint64_t)next);
    for (ptrdiff_t i = 0; i < arrlen(a->vals); i++)   /* (one of something that changes later in the round) */
        for (ptrdiff_t q = 0; q < arrlen(a->numbers); q++) {
            NameScan s = { .decl = a->numbers[q], .name = "" };
            Iron_Visitor v = { &s, decl_visit, NULL };
            iron_ast_walk(((const Iron_ValDecl *)a->vals[i])->init, &v);
            if (s.found) return false;
        }
    for (ptrdiff_t i = 0; i < arrlen(a->numbers); i++) {
        const Iron_Node *d = a->numbers[i];
        bool had = false;
        for (int q = 0; q < c.count; q++) had |= c.all[q].decl == d;
        if (had) continue;
        Binding *to = NULL;
        for (int q = (int)arrlen(r->bindings) - 1; q >= arrlast(r->frames).first && !to; q--)
            if (r->bindings[q].decl == d) to = &r->bindings[q];
        if (!to || to->is_place || to->v.kind > V_BOOL || c.count == COUNTED_MAX || (!is_int(number_type(d)) && !is_bool(number_type(d)))) return false;
        const bool known = to->v.kind == V_INT || to->v.kind == V_BOOL;
        c.all[c.count++] = (Counted){ d, to, known ? to->v.n : 0, known };
        key = hash_u64(hash_u64(key, known), (uint64_t)(known ? to->v.n : 0));
    }
    for (int i = 0; i < a->count; i++) key = hash_u64(key, outer_numbers(a, a->all[i]->kind == IRON_NODE_MATCH ? ((const Iron_MatchStmt *)a->all[i])->subject : a->all[i], 0));
    for (int i = (int)arrlen(r->bindings) - 1; i >= arrlast(r->frames).first; i--)   /* (any of them may be added) */
        if (r->bindings[i].v.kind == V_INT || r->bindings[i].v.kind == V_BOOL) key = hash_u64(hash_u64(key, (uint64_t)(uintptr_t)r->bindings[i].decl), (uint64_t)r->bindings[i].v.n);
    Leaves leaves = { a, key };
    Iron_Visitor each = { &leaves, leaves_visit, NULL };
    iron_ast_walk((Iron_Node *)a->body, &each);
    key = leaves.key;
    bool stored = c.count > 0;
    for (int i = 0; i < c.count && stored; i++) {
        const ptrdiff_t at = hmgeti(r->apart_rounds, hash_u64(key, (uint64_t)i * 2 + 1)), is = hmgeti(r->apart_rounds, hash_u64(key, (uint64_t)i * 2 + 2));
        stored = at >= 0 && is >= 0;
        if (stored) c.all[i].n = r->apart_rounds[at].value, c.all[i].known = r->apart_rounds[is].value;
    }
    for (long long q = k; q < next && !stored && !c.over; q++) (void)count_round(a, &c, a->body, q);
    r->count_used += had_left - c.left;
    if (c.over || c.left <= 0) return false;
    for (int i = 0; i < c.count; i++) {
        hmput(r->apart_rounds, hash_u64(key, (uint64_t)i * 2 + 1), c.all[i].n);
        hmput(r->apart_rounds, hash_u64(key, (uint64_t)i * 2 + 2), c.all[i].known);
        c.all[i].to->v = !c.all[i].known ? unknown(0) : is_bool(number_type(c.all[i].decl)) ? truth_of(c.all[i].n != 0) : number(c.all[i].n);
        r->oldest = CHANGED;
    }
    return true;
}

/* What the rounds that are passed over set is not known any more. */
static bool lose_counts(Kinds *a) {
    Run *r = a->r;
    for (ptrdiff_t i = 0; i < arrlen(a->numbers); i++) {
        const Iron_Node *d = a->numbers[i];
        bool inside = false;
        for (int k = (int)arrlen(r->bindings) - 1; k >= arrlast(r->frames).first; k--) {
            Binding *b = &r->bindings[k];
            if (b->decl != d) continue;
            if (b->is_place && !b->place.local) return false;
            Binding *to = b->is_place ? binding_at(r, b->place.at) : b;
            if (to->v.kind > V_BOOL) return false;
            to->v = unknown(0);
            r->oldest = CHANGED;
            inside = true;
            break;
        }
        /* (else it is a name of the body, or one of the function around a lambda) */
        if (!inside && !(d->span.line >= a->body->span.line && d->span.line <= a->body->span.end_line)) return false;
    }
    return true;
}

/* Where the name or the field is now, with nothing asked or read for it. */
static bool place_now(Run *r, const Iron_Node *e, Place *p, Val *v, int depth) {
    e = without_address(e);
    if (!e || depth > 6) return false;
    if (e->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        if (!sym || !sym->decl_node || !sym->name || is_global(sym->decl_node)) return false;
        *p = (Place){ .local = true, .at = -1 };
        for (int i = (int)arrlen(r->bindings) - 1; i >= arrlast(r->frames).first && p->at < 0; i--)
            if (r->bindings[i].decl == sym->decl_node && strcmp(r->bindings[i].name, sym->name) == 0) p->at = i;
        if (p->at < 0) return false;
        if (r->bindings[p->at].pointer) return false;
        if (r->bindings[p->at].is_place) *p = r->bindings[p->at].place;
    } else {
        const Iron_FieldAccess *f = e->kind == IRON_NODE_FIELD_ACCESS ? (const Iron_FieldAccess *)e : NULL;
        Place in;
        Val of;
        if (!f || !place_now(r, f->object, &in, &of, depth + 1) || (of.kind != V_OBJ && of.kind != V_REF) || of.may_be_null || of.weak) return false;
        *p = (Place){ .at = of.obj, .name = f->field };
    }
    if (p->local) {
        *v = binding_at(r, p->at)->v;
        return true;
    }
    for (int obj = p->at, k = 0; obj >= 0 && k < 8; obj = r->objs[obj].base, k++) {
        const Obj *o = &r->objs[obj];
        if (o->lost || o->ended || o->jumbled || o->shared) return false;   /* (and nobody else finds it) */
        for (ptrdiff_t i = 0; i < arrlen(o->slots); i++)
            if (strcmp(o->slots[i].name, p->name) == 0) {
                *v = o->slots[i].v;
                return true;
            }
    }
    return false;
}

/* What the turn asked in the round before this one, and would be told once more, since nobody did
 * anything in between (iron_turn_asks_sync). It is run without a pause. A lock was free then. */
static bool asked_alone(void *run, const Iron_Node *call, Iron_NumberValue *v) {
    Run *r = run;
    if (!r->by_itself || r->left) return false;
    const ptrdiff_t held = arrlen(r->held), temps = arrlen(r->temps), taken = arrlen(r->taken), frames = arrlen(r->frames), bindings = arrlen(r->bindings);
    const int events = r->events, depth = r->depth;
    const Iron_Node *lock = call->kind == IRON_NODE_METHOD_CALL ? iron_turn_guard_of(((const Iron_MethodCallExpr *)call)->object) : NULL;
    Trace t = trace_round(r);
    r->by_itself = false;
    r->silent = true;
    Val is = eval(r, lock ? lock : call);
    if (lock && !r->left && is.kind == V_GUARD) is = slot_get(r, is.obj, IN_LOCK, type_of(call));
    r->silent = false;
    r->by_itself = true;
    bool same = true;
    for (ptrdiff_t i = taken; i < arrlen(r->taken); i++) {
        bool before = false;
        for (ptrdiff_t k = r->taken_before; k < taken && !before; k++) before = r->taken[k].obj == r->taken[i].obj;
        same &= before;
    }
    arrsetlen(r->taken, taken);
    arrsetlen(r->held, held);
    arrsetlen(r->temps, temps);
    r->events = events;
    same &= left_nothing(r, &t) && (is.kind == V_INT || is.kind == V_BOOL);
    if (r->left) {
        arrsetlen(r->frames, frames);
        arrsetlen(r->bindings, bindings);
        r->depth = depth;
        r->left = false;
    }
    if (arrlen(r->assumed) > t.assumed) arrsetlen(r->assumed, t.assumed), r->sifted = 0;
    if (same) *v = (Iron_NumberValue){ .kind = IRON_NUMBER_KNOWN, .n = is.n, .count = -1 };
    return same;
}

/* All that the body names and that is from around it. `told`: what it does is up to these
 * and to nothing else. `own`: nobody else finds any of it. */
typedef struct { const Kinds *a; uint64_t key; bool told, own; const Iron_Node **in; } PartNames;

static bool part_visit(Iron_Visitor *v, Iron_Node *n) {
    PartNames *s = v->ctx;
    Run *r = s->a->r;
    if (r->by_itself && iron_turn_asks_sync(s->a->loop, n)) {
        Iron_NumberValue is = { .kind = IRON_NUMBER_UNKNOWN };
        const bool known = asked_alone(r, n, &is);
        s->key = hash_u64(hash_u64(s->key, (uint64_t)is.n), known);
        return false;
    }
    if (r->by_itself && iron_turn_takes_lock(s->a->loop, n)) return false;
    if (r->by_itself && iron_turn_sleeps(n, iron_borrow_call_target(r->table, n))) {
        iron_ast_walk(((Iron_MethodCallExpr *)n)->args[0], v);
        return false;
    }
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_INDEX) s->told = s->own = false;
    if (n->kind != IRON_NODE_IDENT && n->kind != IRON_NODE_FIELD_ACCESS) return true;
    if (made_in_round(s->a, n)) return n->kind != IRON_NODE_FIELD_ACCESS;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (sym && sym->decl_node == s->a->var && s->a->loop->kind == IRON_NODE_FOR) return true;
    if (sym && (sym->sym_kind == IRON_SYM_TYPE || sym->sym_kind == IRON_SYM_FUNCTION)) return true;
    Place p;
    Val is;
    if (!place_now(r, n, &p, &is, 0)) {
        /* (the name of an object from around the turn says nothing: what is copied from it ends the rounds) */
        const bool object = sym && !is_scalar(type_of(n)) && binding_of(r, sym) == OUTSIDE;
        s->told &= object;
        s->own &= object;
        return n->kind != IRON_NODE_FIELD_ACCESS;
    }
    s->key = hash_u64(hash_u64(hash_u64(s->key, (uint64_t)(uintptr_t)n), is.kind), is.kind <= V_BOOL ? hash_u64((uint64_t)is.n, is.key) : 0);
    if (is_scalar(type_of(n))) arrput(s->in, n);
    return true;
}

static void free_parts(Run *r) {
    for (ptrdiff_t i = 0; i < hmlen(r->parts); i++) arrfree(r->parts[i].value);
    hmfree(r->parts);
}

/* `o.n = k` and then `if o.n == 150000 { val c = b }`: what the number of the round does not
 * tell is calculated, as in a loop that does nothing else (calculates), up to the first round
 * that does (#4233). Nothing was done to what is there when it is found out which one that
 * is, and then the rounds before it are run. */
static long long calculated_part(Kinds *a, long long k, long long end) {
    Run *r = a->r;
    long long left = PART_ALL - r->part_used;
    if (left <= 0 || !a->loop || (r->in_main && !r->ahead)) return k;
    PartNames names = { a, hash_u64(hash_u64(hash_u64(0x70617274, (uint64_t)(uintptr_t)a->loop), (uint64_t)k), (uint64_t)end), true, true, NULL };
    Iron_Visitor each = { &names, part_visit, NULL };
    iron_ast_walk((Iron_Node *)a->body, &each);
    if (a->loop->kind == IRON_NODE_WHILE) iron_ast_walk(((const Iron_WhileStmt *)a->loop)->condition, &each);
    const ptrdiff_t at = names.told ? hmgeti(r->parts, names.key) : -1;
    if (at >= 0) {
        const PartLeft *in = r->parts[at].value;
        const long long next = in[0].n;
        arrfree(names.in);
        for (ptrdiff_t i = 1; i < arrlen(in) && !r->left; i++) {
            Place p;
            Val was;
            if (!place_now(r, in[i].at, &p, &was, 0)) {
                (void)stop(r);
                break;
            }
            write_place(r, p, number_left(in[i].known, in[i].real, in[i].truth, in[i].n), NULL);
        }
        return next;
    }
    const long long had = left, from = a->loop->kind == IRON_NODE_FOR ? k : 0, to = a->loop->kind == IRON_NODE_FOR ? end : end - k;
    const Iron_NumberSource source = numbers_source(r);
    long long next = from;
    PartLeft *gives = NULL;
    Iron_TurnNumbers *t = iron_turn_numbers_part(r->table, a->loop, r->by_itself);
    if (t) next = iron_turn_numbers_until(t, &source, from, to, &left);
    iron_turn_numbers_free(t);
    if (r->by_itself && left < 0) next = from;   /* (nothing says that it ever gives up) */
    if (r->left) next = from, r->left = false;   /* (it asked for something that the turn may never ask for) */
    t = next > from && !r->left ? iron_turn_numbers_part(r->table, a->loop, r->by_itself) : NULL;
    bool told = names.told;
    if (t) {
        long long again = had;
        told &= left >= 0;   /* (else it ended for its length) */
        if (iron_turn_numbers_until(t, &source, from, next, &again) != next || !iron_turn_numbers_sure(t) || r->left || !put_back(r, t, false)) next = from;
        left -= had - again;
        Iron_NumberLeft *numbers = NULL;
        Iron_ListLeft *lists = NULL;
        iron_turn_numbers_left(t, &numbers, &lists);
        for (ptrdiff_t i = 0; i < arrlen(lists); i++) {
            told &= !lists[i].written;
            arrfree(lists[i].entries);
        }
        arrput(gives, ((PartLeft){ .n = next - from + k }));
        for (ptrdiff_t i = 0; i < arrlen(numbers); i++) {
            const Iron_Node *of = NULL;
            for (ptrdiff_t q = 0; numbers[i].written && q < arrlen(names.in) && !of; q++) {
                Place p;
                Val v;
                if (place_now(r, names.in[q], &p, &v, 0) && p.local == numbers[i].at.local && p.at == numbers[i].at.at &&
                    (p.local || strcmp(p.name, numbers[i].at.name) == 0)) of = names.in[q];
            }
            told &= !numbers[i].written || of;
            if (of) arrput(gives, ((PartLeft){ .at = of, .known = numbers[i].known, .real = numbers[i].real, .truth = numbers[i].truth, .n = numbers[i].n }));
        }
        arrfree(numbers);
        arrfree(lists);
        iron_turn_numbers_free(t);
    } else {
        next = from;
        arrput(gives, ((PartLeft){ .n = k }));
    }
    r->part_used += had - left;
    if (told && !r->left) hmput(r->parts, names.key, gives);
    else arrfree(gives);
    if (next > from && !names.own) {   /* (what is read there is not held against the others) */
        not_followed(r);
        r->cut_short = true;
    }
    arrfree(names.in);
    return next - from + k;
}

/* The round to go on with from `k` on, when those before it are passed over; `k`: this
 * one is followed. `may_lose`: it takes too long to follow them all. */
static long long rounds_apart(Kinds *a, long long k, long long end, bool may_lose) {
    Run *r = a->r;
    look_for_apart(a);
    if (r->left || r->apart.on || r->declaring) return k;
    if (a->off || r->closures) return may_lose ? calculated_part(a, k, end) : k;   /* (a closure may count, too, and is run there: #4263) */
    if (!a->elsewhere && a->idles) {
        const long long next = next_apart(a, a->idle, a->idles, k, end);
        if (next > k) return next;
    }
    if (!may_lose) return k;
    const long long part = calculated_part(a, k, end);
    if (part > k) {
        a->idles = 0;
        return part;
    }
    bool reads = false;
    a->counted = 0;
    long long next = k;
    while (a->counted < (int)(sizeof(a->counts) / sizeof(*a->counts))) {
        const uint64_t kind = kind_of_round(a, next);
        if (!kind || is_kind(a->counts, a->counted, kind) || !only_counts(a, a->body, next, &reads, 0)) break;
        a->counts[a->counted++] = kind;
        next = next_apart(a, a->counts, a->counted, k, end);
        if (next < 0) return k;
        if (next >= end) break;
    }
    if (next <= k + 1 || (!counts_all(a, k, next) && !lose_counts(a))) return k;
    a->idles = 0;   /* (that they did nothing was so with the numbers of before) */
    if (reads) {
        not_followed(r);
        r->cut_short = true;   /* (others may come between, and were not tried there) */
    }
    return next;
}

/* The round `k` left everything as it was. `asked`: it used a lock or an atomic for that. */
static void round_was_idle(Kinds *a, long long k, bool asked, ptrdiff_t used) {
    look_for_apart(a);
    const uint64_t kind = a->off || a->elsewhere ? 0 : kind_of_round(a, k);
    if (!kind || is_kind(a->idle, a->idles, kind)) return;
    if (asked && in_proof(a->r)) {
        relies_on(a->r, used);
    } else if (asked) {
        not_followed(a->r);
        a->r->cut_short = true;
    }
    if (a->idles < (int)(sizeof(a->idle) / sizeof(*a->idle))) a->idle[a->idles++] = kind;
}

/* `while f.get() < 3 { tries += 1; if tries > 100000 { break } }` (#4306): nobody may do anything
 * until the turn gives up. The round before this one only counted, and so do those that come
 * after it up to the one that does something else. That one is followed next. */
static void passes_wait(Kinds *a, ptrdiff_t taken) {
    Run *r = a->r;
    if (r->left || pauses_done(r) < 0 || in_proof(r)) return;
    r->by_itself = true;
    r->taken_before = taken;
    if (calculated_part(a, 0, LLONG_MAX) > 0) goes_on(r);
    r->by_itself = false;
}

/* `while k < 1000 { ...; k += 1 }`, where nothing else sets `k`. */
static bool counts_up(const Iron_WhileStmt *w, Kinds *a) {
    const Iron_Block *b = w->body && w->body->kind == IRON_NODE_BLOCK ? (const Iron_Block *)w->body : NULL;
    const Iron_BinaryExpr *c = w->condition && w->condition->kind == IRON_NODE_BINARY ? (const Iron_BinaryExpr *)w->condition : NULL;
    if (!b || !b->stmt_count || !c || (c->op != (Iron_OpKind)IRON_TOK_LESS && c->op != (Iron_OpKind)IRON_TOK_LESS_EQ) || c->left->kind != IRON_NODE_IDENT || !is_int(type_of(c->left))) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)c->left)->resolved_sym;
    const Iron_Node *last = b->stmts[b->stmt_count - 1];
    const Iron_AssignStmt *to = last->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)last : NULL;
    const Iron_Symbol *of = to && to->target->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)to->target)->resolved_sym : NULL;
    long long by;
    if (!sym || !sym->decl_node || sym->decl_node->kind != IRON_NODE_VAR_DECL || is_global(sym->decl_node) || !of || of->decl_node != sym->decl_node ||
        iron_turn_plain_operator(to->op) != IRON_TOK_PLUS || to->op == (Iron_OpKind)IRON_TOK_ASSIGN || !constant(to->value, &by, 0) || by != 1) return false;
    a->var = sym->decl_node, a->name = sym->name, a->step = last;
    return true;
}

/* Its rounds are passed over up to one that does more than to count. False: it is not
 * known how often it runs. */
static bool pass_rounds(Run *r, const Iron_WhileStmt *w, Kinds *a) {
    const Iron_BinaryExpr *c = (const Iron_BinaryExpr *)w->condition;
    Val now;
    long long end;
    look_for_apart(a);
    if (a->off || !has_now(r, c->left, &now, 0) || now.kind != V_INT || !told_in_round(a, c->right, now.n, &end, 0) || names_it(a, c->right)) return false;
    if (c->op == (Iron_OpKind)IRON_TOK_LESS_EQ && __builtin_add_overflow(end, 1, &end)) return false;
    if (now.n >= end) return true;
    const long long next = rounds_apart(a, now.n, end, true);
    Binding *b = NULL;
    for (int i = (int)arrlen(r->bindings) - 1; i >= arrlast(r->frames).first && !b; i--)
        if (r->bindings[i].decl == a->var && !r->bindings[i].is_place) b = &r->bindings[i];
    if (b && next != now.n) b->v = number(next), r->oldest = CHANGED;
    return true;
}

static void free_apart(Kinds *a) {
    arrfree(a->vals);
    arrfree(a->set);
    arrfree(a->numbers);
    arrfree(a->made);
}

/* May a round end the loop? `inner`: in a loop inside it, whose `break` is
 * its own. */
static bool may_leave(const Iron_Node *s, bool inner) {
    if (!s) return false;
    bool leaves = false;
    switch ((int)s->kind) {
        case IRON_NODE_BREAK:  return !inner;
        case IRON_NODE_RETURN: return true;
        case IRON_NODE_BLOCK:
            for (int i = 0; i < ((const Iron_Block *)s)->stmt_count; i++) leaves |= may_leave(((const Iron_Block *)s)->stmts[i], inner);
            return leaves;
        case IRON_NODE_IF: {
            const Iron_IfStmt *f = (const Iron_IfStmt *)s;
            for (int i = 0; i < f->elif_count; i++) leaves |= may_leave(f->elif_bodies[i], inner);
            return leaves || may_leave(f->body, inner) || may_leave(f->else_body, inner);
        }
        case IRON_NODE_MATCH: {
            const Iron_MatchStmt *m = (const Iron_MatchStmt *)s;
            for (int i = 0; i < m->case_count; i++)
                if (m->cases[i] && m->cases[i]->kind == IRON_NODE_MATCH_CASE) leaves |= may_leave(((const Iron_MatchCase *)m->cases[i])->body, inner);
            return leaves || may_leave(m->else_body, inner);
        }
        case IRON_NODE_FOR:   return may_leave(((const Iron_ForStmt *)s)->body, true);
        case IRON_NODE_WHILE: return may_leave(((const Iron_WhileStmt *)s)->body, true);
        default: return false;
    }
}

/* Does the body of the loop name its variable? */
static bool names_variable(const Iron_ForStmt *f) {
    NameScan s = { .decl = (const Iron_Node *)f, .name = f->var_name };
    Iron_Visitor v = { &s, name_visit, NULL };
    iron_ast_walk(f->body, &v);
    return s.found;
}

/* The variable of the loop in its round `k`; false after the last one.
 * `sure`: when nothing says how many there are, there is this one. */
static bool round_at(Run *r, const Rounds *q, long long k, bool sure, Val *v) {
    if (q->range) {
        *v = q->from.kind == V_INT ? number(q->from.n + k)
                                   : k == 0 ? q->from : computed(name_of(29, key_of(r, q->from), key_of(r, number(k))), q->from, q->from);
        if (v->kind == V_INT && q->to.kind == V_INT) return v->n < q->to.n;
        if (v->kind == V_INT && q->to.capped && v->n >= q->to.n) return false;
        return sure || holds(r, compute(r, IRON_TOK_LESS, *v, q->to, NULL));
    }
    const Obj *o = &r->objs[q->list.obj];
    if (o->lost) {
        (void)stop(r);
        return false;
    }
    bool part = q->list.kind == V_VIEW;
    if (part ? k >= q->list.count : o->len >= 0 && k >= o->len) return false;
    if (!part && o->len < 0 && !sure && !has_element(r, q->list.obj, k)) return false;
    Val in = element_at(r, q->list.obj, part ? q->list.n + k : k, q->elem);
    r->either = q->lent;
    *v = lent_copy(r, in, false);
    r->either = false;
    return true;
}

static void set_object(Val *v, const int *to, int first) {
    int at = object_of(*v);
    if (at < first) return;
    if (v->kind == V_FUNC) v->count = to[at - first] + 1;
    else v->obj = to[at - first];
}

typedef struct { int first; int *to, *next; } Packing;   /* `to`: stb_ds, 0 or where it goes; `next`: stb_ds, those to look at */

static void still_there(Packing *p, int obj) {
    if (obj < p->first || p->to[obj - p->first]) return;
    p->to[obj - p->first] = 1;
    arrput(p->next, obj);
}

/* Every place that has the number of an object, but for the objects. `p`:
 * they are still there, else they have the number `to`. */
static void each_holder(Run *r, Packing *p, const int *to, int first) {
#define HOLDER(v) do { if (p) still_there(p, object_of(v)); else set_object(&(v), to, first); } while (0)
#define NUMBER(n) do { if (p) still_there(p, n); else if ((n) >= first) (n) = to[(n) - first]; } while (0)
    for (ptrdiff_t i = 0; i < arrlen(r->bindings); i++) {
        HOLDER(r->bindings[i].v);
        if (r->bindings[i].is_place && !r->bindings[i].place.local) NUMBER(r->bindings[i].place.at);
    }
    for (ptrdiff_t i = 0; i < arrlen(r->pending); i++) {
        HOLDER(r->pending[i].v);
        if (r->pending[i].is_place && !r->pending[i].place.local) NUMBER(r->pending[i].place.at);
    }
    for (ptrdiff_t k = 0; k < arrlen(r->envs); k++)
        for (ptrdiff_t i = 0; i < arrlen(r->envs[k].bindings); i++) {
            Binding *b = &r->envs[k].bindings[i];
            HOLDER(b->v);
            if (b->is_place && !b->place.local) NUMBER(b->place.at);
        }
    for (ptrdiff_t i = 0; i < arrlen(r->ends); i++) HOLDER(r->ends[i].v);
    for (ptrdiff_t i = 0; i < arrlen(r->temps); i++) HOLDER(r->temps[i].v);
    for (ptrdiff_t i = 0; i < arrlen(r->stores); i++) NUMBER(r->stores[i].obj);
    for (ptrdiff_t i = 0; i < arrlen(r->redone); i++) NUMBER(r->redone[i].obj);
    for (ptrdiff_t i = 0; i < arrlen(r->twins); i++) NUMBER(r->twins[i]);
    for (ptrdiff_t i = 0; i < arrlen(r->held); i++) NUMBER(r->held[i].obj);
    for (ptrdiff_t i = 0; i < arrlen(r->taken); i++) NUMBER(r->taken[i].obj);
    HOLDER(r->result);
    HOLDER(r->bound);
#undef HOLDER
#undef NUMBER
}

/* A round of a loop of `main` is done. The objects from `first` on were made
 * since the loop began, and what is being run around it has none of them. Those
 * that nothing leads to are left out, so that a long loop does not leave a copy
 * for each call (START_MAX). `names`: the bindings that there were when the
 * round began: those after them are gone. */
static void pack(Run *r, int first, ptrdiff_t names) {
    const int count = (int)arrlen(r->objs);
    if (!r->in_main || r->left || r->declaring || r->apart.on || r->within || r->task_objs || r->pair || arrlen(r->defers) || arrlen(r->waiting) ||
        count - (r->packed > first ? r->packed : first) < PACK_AFTER)
        return;
    if (!r->closures && !arrlast(r->frames).kept)
        for (ptrdiff_t i = names; i < arrlen(r->bindings); i++) r->bindings[i].v = unknown(0);
    Packing p = { .first = first };
    r->made_of = -1;
    arrsetlen(p.to, count - first);
    memset(p.to, 0, (size_t)(count - first) * sizeof(*p.to));
    each_holder(r, &p, NULL, first);
    for (int i = 0; i < count; i++) {
        if (i >= first && !r->objs[i].shared && !r->objs[i].root) continue;   /* (one of a global is found by its name) */
        still_there(&p, i);
        still_there(&p, r->objs[i].base);
        if (r->objs[i].points && !r->objs[i].place.local) still_there(&p, r->objs[i].place.at);
        if (i < first) still_there(&p, r->objs[i].keys - 1);
        for (ptrdiff_t k = 0; i < first && k < arrlen(r->objs[i].slots); k++) still_there(&p, object_of(r->objs[i].slots[k].v));
        r->steps += i < first ? (int)arrlen(r->objs[i].slots) / 16 : 0;
    }
    while (arrlen(p.next)) {
        const int obj = arrpop(p.next);
        still_there(&p, r->objs[obj].base);
        if (r->objs[obj].points && !r->objs[obj].place.local) still_there(&p, r->objs[obj].place.at);
        still_there(&p, r->objs[obj].keys - 1);
        for (ptrdiff_t k = 0; k < arrlen(r->objs[obj].slots); k++) still_there(&p, object_of(r->objs[obj].slots[k].v));
    }
    int at = first;
    for (int i = first; i < count; i++) p.to[i - first] = p.to[i - first] ? at++ : -1;
    if (at < count) {
        each_holder(r, NULL, p.to, first);
        for (int i = 0; i < count; i++) {
            if (i >= first && p.to[i - first] < 0) {
                arrfree(r->objs[i].slots);
                continue;
            }
            Obj o = r->objs[i];
            if (o.base >= first) o.base = p.to[o.base - first];
            if (o.keys > first) o.keys = p.to[o.keys - 1 - first] + 1;
            if (o.points && !o.place.local && o.place.at >= first) o.place.at = p.to[o.place.at - first];
            for (ptrdiff_t k = 0; k < arrlen(o.slots); k++) set_object(&o.slots[k].v, p.to, first);
            r->objs[i < first ? i : p.to[i - first]] = o;
        }
        arrsetlen(r->objs, at);
        if (r->oldest >= first && r->oldest != INT_MAX) r->oldest = first;
    }
    r->packed = at;
    arrfree(p.to);
    arrfree(p.next);
}

static Go run_block(Run *r, const Iron_Node *body) {
    if (!body) return GO_ON;
    if (body->kind != IRON_NODE_BLOCK) return run_statement(r, body);
    const Iron_Block *b = (const Iron_Block *)body;
    Go go = GO_ON;
    int depth = ++r->depth;
    ptrdiff_t held = arrlen(r->held);
    for (int i = 0; i < b->stmt_count && go == GO_ON && !r->left; i++) go = run_statement(r, b->stmts[i]);
    while (!r->left && !r->outlives && starts_last(r, depth)) {}
    /* What was deferred runs first, the last one first, with the locals and
     * the guards of the block still there (manual 4.9, 6.2). */
    while (!r->left && arrlen(r->defers) && arrlast(r->defers).depth >= depth) {
        const Iron_Node *later = arrpop(r->defers).expr;
        Val result = r->result;
        const Iron_Type *gives = r->gives;
        if (result.kind >= V_REF) arrput(r->temps, ((Temp){ .v = result, .guard = true }));
        (void)run_statement(r, later);
        if (result.kind >= V_REF && !r->left) (void)arrpop(r->temps);
        r->result = result;
        r->gives = gives;
    }
    if (r->outlives) names_end_in_order(r, depth);
    while (!r->left && arrlen(r->ends) && arrlast(r->ends).depth >= depth) {
        End e = arrpop(r->ends);
        end_value(r, &e);
    }
    if (r->turned || r->scheduled || r->outlives) {
        crews_end(r, depth);
        names_end(r, depth);
    }
    for (ptrdiff_t i = arrlen(r->bindings) - 1; r->points && i >= arrlast(r->frames).first; i--)
        if (r->bindings[i].depth >= depth) r->bindings[i].gone = true;
    r->depth--;
    if (!r->left) let_go(r, held, unknown(0));
    return r->left ? GO_RETURN : go;
}

/* Does the pattern take the subject? Binds what it names. */
static bool matches(Run *r, const Iron_Node *pattern, const Iron_Node *subject, Val v) {
    if (!pattern) return true;
    const Iron_Type *over = bare(type_of(subject));
    if (over && over->kind == IRON_TYPE_INTERFACE) {
        /* An arm for each object that may be there. */
        const Iron_Pattern *a = pattern->kind == IRON_NODE_PATTERN ? (const Iron_Pattern *)pattern : NULL;
        const char *name = a ? (a->enum_name ? NULL : a->variant_name) : pattern->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)pattern)->name : NULL;
        if (v.kind == V_NULL || !is_there(r, v)) return false;
        const Iron_ObjectDecl *is = name && v.kind == V_OBJ && !r->left ? type_behind(r, v.obj, over->interface.decl) : NULL;
        if (!is || !is->name || r->left) {
            (void)stop(r);
            return false;
        }
        /* One that lies in a list or an object is copied for the `match`. */
        const Iron_Node *from = without_address(subject);
        if ((from->kind == IRON_NODE_FIELD_ACCESS || from->kind == IRON_NODE_INDEX) && runs_blocks(r, over)) (void)stop(r);
        if (r->left || strcmp(is->name, name) != 0) return false;
        if (a && a->binding_count == 1 && a->binding_names && a->binding_names[0] && r->blocks && iron_borrow_copy_block_in(over) && from->kind != IRON_NODE_IDENT) (void)stop(r);
        if (a && a->binding_count == 1 && a->binding_names && a->binding_names[0]) bind(r, pattern, a->binding_names[0], passed(r, v, true));
        return !r->left;
    }
    if (pattern->kind != IRON_NODE_PATTERN) {
        if (pattern->kind < IRON_NODE_INT_LIT || pattern->kind > IRON_NODE_AWAIT) {
            (void)stop(r);
            return false;
        }
        return holds(r, compute(r, IRON_TOK_EQUALS, v, eval(r, pattern), NULL));
    }
    const Iron_Pattern *p = (const Iron_Pattern *)pattern;
    const Iron_Type *t = behind(type_of(subject));
    if (v.kind != V_OBJ || !p->variant_name || !t || t->kind != IRON_TYPE_ENUM || !t->enu.decl) {
        (void)stop(r);
        return false;
    }
    if (!is_variant(r, v, p->variant_name)) return false;
    int at = -1;
    for (int i = 0; i < t->enu.decl->variant_count; i++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[i];
        if (ev && ev->name && strcmp(ev->name, p->variant_name) == 0) at = i;
    }
    for (int i = 0; i < p->binding_count && !r->left; i++) {
        if (p->nested_patterns && i < (int)arrlen(p->nested_patterns) && p->nested_patterns[i]) (void)stop(r);
        if (!p->binding_names[i]) continue;
        const Iron_Type *type = at >= 0 && t->enu.variant_payload_types && t->enu.variant_payload_types[at]
                                    ? t->enu.variant_payload_types[at][i] : NULL;
        Val in = slot_get(r, v.obj, payload_name(r, p->variant_name, i), type);
        if (runs_blocks(r, type) && !iron_type_nocopy_part(type)) {
            /* A copy, which ends with the arm. */
            const bool viewed = iron_type_pattern_views_payload(type) || (type->kind == IRON_TYPE_ENUM && iron_type_enum_has_boxed_payload(type));
            const bool drops = ends_out(r, type);
            if (!viewed) copy_made(r, pattern, in, type);
            if (drops) in = in.kind == V_OBJ && r->objs[in.obj].list ? stop(r) : copied(r, in, false);
            else in = viewed ? lent_copy(r, in, false) : copied(r, in, true);
            if (viewed && !drops) {
                bind(r, pattern, p->binding_names[i], in);
                continue;
            }
            made_one(r, in, type);
            r->depth++;
            bind(r, pattern, p->binding_names[i], in);
            owns(r, pattern, in, type);
            r->depth--;
            continue;
        }
        bind(r, pattern, p->binding_names[i], in);
    }
    return !r->left;
}

/* ── What `main` did before the loop ─────────────────────────────────────── */

/* `main` puts numbers into an atomic, a lock or a channel, and objects into a
 * list, and then starts the loop. So it is run up to there, and two turns
 * start from what it left (#3868). That is one way to come to the loop. When
 * something in `main` is not known, nothing is said of it. */

static Slot *copy_slots(const Slot *from) {
    Slot *to = NULL;
    for (ptrdiff_t i = 0; i < arrlen(from); i++) arrput(to, from[i]);
    return to;
}

static Env copy_env(const Env *from) {
    Env to = { .id = from->id, .below = from->below };
    for (ptrdiff_t i = 0; i < arrlen(from->bindings); i++) arrput(to.bindings, from->bindings[i]);
    return to;
}

static void free_start(Run *r) {
    for (ptrdiff_t i = 0; i < arrlen(r->start.objs); i++) arrfree(r->start.objs[i].slots);
    for (ptrdiff_t i = 0; i < arrlen(r->start.envs); i++) arrfree(r->start.envs[i].bindings);
    arrfree(r->start.objs);
    arrfree(r->start.envs);
    arrfree(r->start.twins);
    arrfree(r->start.stores);
    memset(&r->start, 0, sizeof(r->start));
}

/* An object that `main` made is found by a turn where a global holds it, and
 * is named by the way there. No two have one name. */
static void name_kept(Run *r, Val v, const char *path, const Iron_Node *decl, const char *name, int depth) {
    if ((v.kind != V_REF && v.kind != V_OBJ && v.kind != V_LOCK && v.kind != V_SYNC) || depth > 64) return;
    Obj *o = &r->objs[v.obj];
    if (o->shared) return;
    for (ptrdiff_t i = 0; i < arrlen(r->objs); i++)
        if (r->objs[i].path && strcmp(r->objs[i].path, path) == 0) path = joined(r, path, "#"), i = -1;
    o->shared = true;
    o->path = path;
    if (is_global(decl)) o->global = decl;
    else o->outer = decl;
    o->global_name = name;
    o->reach = REACH_OWN;
    o->from = -1;
    o->by_hand = v.kind == V_SYNC;
    for (ptrdiff_t i = 0; i < arrlen(r->objs[v.obj].slots); i++) {
        const Slot s = r->objs[v.obj].slots[i];
        name_kept(r, s.v, path_of(r, &r->objs[v.obj], s.name), decl, name, depth + 1);
    }
}

/* An object that a handle in a value of `main` leads to: every turn that has
 * the value, or a copy of it, comes to that one. The value itself is a turn's
 * to read only (E0208), and is not named. */
static void name_behind(Run *r, Val v, const char *path, const Iron_Node *decl, const char *name, int depth) {
    if (v.kind == V_REF && r->objs[v.obj].heap) {
        name_kept(r, v, path, decl, name, depth);
        return;
    }
    if (v.kind != V_OBJ || r->objs[v.obj].shared || depth > 16) return;
    Obj at = r->objs[v.obj];
    at.path = path;
    for (ptrdiff_t i = 0; i < arrlen(r->objs[v.obj].slots); i++) {
        const Slot s = r->objs[v.obj].slots[i];
        name_behind(r, s.v, path_of(r, &at, s.name), decl, name, depth + 1);
    }
}

static void keep_start(Run *r) {
    if ((arrlen(r->held) && !r->ahead) || r->declaring || r->apart.on) return;   /* (`work(m.lock().get())` has it until it is done) */
    ptrdiff_t made = arrlen(r->objs);
    for (ptrdiff_t i = 0; i < arrlen(r->objs); i++) made += arrlen(r->objs[i].slots);
    if (made > (r->ahead ? PATH_OBJS : START_MAX)) return;
    /* The names that the function of the loop has, those around it, and those
     * of its callers: a lambda it was given reads them. */
    for (int frame = (int)arrlen(r->frames) - 1; frame >= 0; frame--) keep_frame(r, frame, true);
    ptrdiff_t count = arrlen(r->objs);
    for (ptrdiff_t i = 0; i < count; i++) {
        const Obj *o = &r->objs[i];
        if (!o->shared || !o->global) continue;
        for (ptrdiff_t k = 0; k < arrlen(r->objs[i].slots); k++) {
            const Slot s = r->objs[i].slots[k];
            name_kept(r, s.v, path_of(r, &r->objs[i], s.name), r->objs[i].global, r->objs[i].global_name, 0);
        }
    }
    /* What only the names around the loop lead to. */
    for (ptrdiff_t i = 0; i < arrlen(r->envs); i++)
        for (ptrdiff_t k = 0; k < arrlen(r->envs[i].bindings); k++) {
            const Binding *b = &r->envs[i].bindings[k];
            if (b->decl && b->name) name_behind(r, b->v, b->name, b->decl, b->name, 0);
        }
    r->start.env = arrlast(r->frames).id;
    for (ptrdiff_t i = 0; i < arrlen(r->objs); i++) {
        Obj o = r->objs[i];
        o.slots = copy_slots(o.slots);
        o.looped = 0;
        if (o.points && (o.place.local || o.own_copy)) o.place.at = -1;   /* (the names have other numbers then) */
        arrput(r->start.objs, o);
    }
    for (ptrdiff_t i = 0; i < arrlen(r->envs); i++) arrput(r->start.envs, copy_env(&r->envs[i]));
    for (ptrdiff_t i = 0; i < arrlen(r->twins); i++) arrput(r->start.twins, r->twins[i]);
    for (ptrdiff_t i = 0; i < arrlen(r->stores); i++) arrput(r->start.stores, r->stores[i]);
    r->start.orders = r->orders;
    r->start.known = true;
}

/* The state that `main` left, for turns that start from it. */
static void from_start(Run *r) {
    if (!r->start.known) return;
    for (ptrdiff_t i = 0; i < arrlen(r->start.objs); i++) {
        Obj o = r->start.objs[i];
        o.slots = copy_slots(o.slots);
        arrput(r->objs, o);
    }
    if (r->start.orders > r->orders) r->orders = r->start.orders;   /* (an entry has its name from it too) */
    for (ptrdiff_t i = 0; i < arrlen(r->start.envs); i++) arrput(r->envs, copy_env(&r->start.envs[i]));
    for (ptrdiff_t i = 0; i < arrlen(r->start.twins); i++) arrput(r->twins, r->start.twins[i]);
    for (ptrdiff_t i = 0; i < arrlen(r->start.stores); i++) arrput(r->stores, r->start.stores[i]);
    arrlast(r->frames).below = r->start.env;
}

/* Calls of the program itself. */
static bool call_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *calls = v->ctx;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node *callee = iron_borrow_bound_callee(n);
        const Iron_Node *of = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : NULL;
        const Iron_Symbol *sym = of && of->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)of)->resolved_sym : NULL;
        if (!callee && sym) callee = sym->decl_node;
        const Iron_Type *t = type_of(n);
        bool sync = orders(t) || (t && t->kind == IRON_TYPE_OBJECT && t->object.elem);
        if (!sync && !(callee && iron_borrow_decl_is_foreign(callee))) *calls = true;
    }
    return !*calls;
}

/* May an initializer change what another one made? One that was followed to
 * its value does not. */
static bool starts_plain(Run *r) {
    for (int i = 0; i < r->program->decl_count; i++) {
        const Iron_Node *d = r->program->decls[i];
        const Iron_ValDecl *val = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
        const Iron_VarDecl *var = d && d->kind == IRON_NODE_VAR_DECL ? (const Iron_VarDecl *)d : NULL;
        Iron_Node *init = val ? val->init : var ? var->init : NULL;
        if (!init || iron_borrow_decl_is_foreign(d) || iron_stdlib_origin_classify(d->span.filename) == 1) continue;
        bool calls = false;
        Iron_Visitor v = { &calls, call_visit, NULL };
        iron_ast_walk(init, &v);
        if (!calls && !copies_out(r, type_of(init))) continue;   /* (`val Z = Y` runs the `copy` block) */
        Iron_Symbol sym;
        memset(&sym, 0, sizeof(sym));
        sym.decl_node = (Iron_Node *)d;
        sym.name = val ? val->name : var->name;
        Val made;
        if ((val && val->binding_count) || !sym.name || !declared_of(r, &sym, &made)) return false;
    }
    return true;
}

/* `main()`, `main(args: [String])`. */
static const Iron_FuncDecl *main_of(const Run *r) {
    for (int i = 0; r->program && i < r->program->decl_count; i++) {
        const Iron_FuncDecl *f = (const Iron_FuncDecl *)r->program->decls[i];
        if (f && f->kind == IRON_NODE_FUNC_DECL && f->name && strcmp(f->name, "main") == 0 && f->param_count <= 1) return f;
    }
    return NULL;
}

/* (What it is given is a name from outside, which may be anything.) */
static void run_from_main(Run *r, const Iron_FuncDecl *fn) {
    if (fn->param_count) (void)run_block(r, fn->body);
    else (void)run_function(r, (const Iron_Node *)fn, (Val){ .kind = V_FUNC, .func = (const Iron_Node *)fn, .frame = -1 }, NULL, NULL, 0);
}

/* Runs `main` to the loop; is it known what it left? */
static bool run_main(Run *r) {
    if (!r->program || !iron_borrow_whole_program(r->program)) return false;
    const Iron_FuncDecl *fn = main_of(r);
    if (!fn || !fn->body) return false;
    int steps = r->steps_max;
    long long turns = r->numbers;
    r->steps_max = STEPS_MAIN;
    r->numbers = NUMBERS_MAIN;
    r->joint = r->trusts = r->in_main = true;
    r->reached = r->one_order = false;
    forget(r);
    if (starts_plain(r)) {
        forget(r);
        run_from_main(r, fn);
    }
    r->joint = r->trusts = r->in_main = false;
    r->steps_max = steps;
    r->numbers = turns;
    forget(r);
    return r->start.known;
}

/* A `for`. One that is parallel runs its turns one after the other, which is
 * an order they may have. */
/* Does it go over a map or a set? */
static bool over_table(const Iron_ForStmt *f) {
    const Iron_Node *it = without_address(f->iterable);
    const Iron_MethodCallExpr *mc = it && it->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)it : NULL;
    if (mc && mc->method && mc->arg_count == 0 && (strcmp(mc->method, "keys") == 0 || strcmp(mc->method, "values") == 0)) it = without_address(mc->object);
    return is_table(behind(type_of(it)));
}

/* Its rounds have to be run at once, or not at all: one that writes a function
 * with what it captured is not followed in the second round, and a sum over the
 * entries of a map is lost in the first one, which has no order. */
static bool at_once(const Iron_Node *s, int depth) {
    if (!s || depth > 16) return false;
    if (s->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)s)->init && ((const Iron_ValDecl *)s)->init->kind == IRON_NODE_LAMBDA;
    if (s->kind == IRON_NODE_FOR) return over_table((const Iron_ForStmt *)s) || at_once(((const Iron_ForStmt *)s)->body, depth + 1);
    if (s->kind == IRON_NODE_IF) return at_once(((const Iron_IfStmt *)s)->body, depth + 1) || at_once(((const Iron_IfStmt *)s)->else_body, depth + 1);
    const Iron_Block *b = s->kind == IRON_NODE_BLOCK ? (const Iron_Block *)s : NULL;
    for (int i = 0; b && i < b->stmt_count; i++)
        if (at_once(b->stmts[i], depth + 1)) return true;
    return false;
}

typedef struct { Run *r; bool more; } MoreThanValues;

/* Is something called, or made, that does more than to give a value? */
static bool values_visit(Iron_Visitor *v, Iron_Node *n) {
    MoreThanValues *m = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_BOOL_LIT: case IRON_NODE_STRING_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_NULL_LIT:
        case IRON_NODE_IDENT: case IRON_NODE_BINARY: case IRON_NODE_UNARY: case IRON_NODE_FIELD_ACCESS: break;
        case IRON_NODE_CALL: case IRON_NODE_CONSTRUCT: case IRON_NODE_METHOD_CALL: {
            const Iron_Node *to = iron_borrow_call_target(m->r->table, n);
            const Iron_BorrowSummary *s = to ? iron_borrow_summary_of(m->r->table, to) : NULL;
            m->more |= !s || !(s->steady || s->passes) || s->runs_unknown || s->unfollowed_call;
            for (int i = 0; s && i < s->param_count; i++)
                m->more |= (s->params[i].writes || s->params[i].changes || s->params[i].shared_writes || s->params[i].moves) && !(i == 0 && to->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)to)->is_init);
            break;
        }
        default: m->more = true;
    }
    return !m->more;
}

/* A loop over a number that is not known was followed for as many rounds as there
 * are turns, and may have more. When all that a round does is to put values at the
 * end of lists, `m.push(Item(i))`, these have more elements than that, and the
 * first ones are known (Obj.as_many). */
static bool many_more(Run *r, const Iron_ForStmt *f) {
    const Iron_Block *b = f->body->kind == IRON_NODE_BLOCK ? (const Iron_Block *)f->body : NULL;
    int lists[4], count = 0;
    MoreThanValues m = { r, false };
    Iron_Visitor v = { &m, values_visit, NULL };
    for (int i = 0; b && i < b->stmt_count && !m.more; i++) {
        const Iron_Node *s = b->stmts[i];
        if (s->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)s)->init) {
            iron_ast_walk(((const Iron_ValDecl *)s)->init, &v);
            continue;
        }
        const Iron_MethodCallExpr *mc = s->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)s : NULL;
        const Iron_Node *of = mc ? without_address(mc->object) : NULL;
        const Iron_Type *t = of ? type_of(of) : NULL;
        if (!of || of->kind != IRON_NODE_IDENT || !t || t->kind != IRON_TYPE_ARRAY || t->array.size >= 0 || mc->arg_count != 1 || strcmp(mc->method, "push") != 0 || count == 4) return false;
        iron_ast_walk(mc->args[0], &v);
        const Val list = eval(r, of);
        if (r->left || list.kind != V_OBJ || r->objs[list.obj].shared || r->objs[list.obj].len < PATH_ROUNDS || r->objs[list.obj].lost || r->objs[list.obj].copies || r->objs[list.obj].many) return false;
        lists[count++] = list.obj;
    }
    if (!b || m.more || count == 0) return false;
    for (int i = 0; i < count; i++) {
        Obj *o = &r->objs[lists[i]];
        if (o->len < 0) return false;   /* (two of them put it there) */
        const uint64_t key = name_of(71, (uint64_t)++r->readings, 1);
        term_put(r, key, (Iron_TurnTerm){ .kind = IRON_TERM_LENGTH, .part = IRON_PART_ANY });
        if (!is_length(r, key)) arrput(r->lengths, key);
        const bool is = arrlen(r->assumed) >= arrlen(r->answers) || r->answers[arrlen(r->assumed)];   /* (said, and not asked: no other way comes of it) */
        arrput(r->assumed, ((Assumed){ .key = name_of(100 + IRON_TOK_LESS, key_of_number(o->len), key), .of = key, .n = o->len, .ask = ASK_MORE, .value = is, .mask = bit_of(key), .datum = key, .raw = true }));
        if (!is) {
            r->never = true;
            (void)stop(r);
            return true;
        }
        o->as_many = key;
        o->len = -1;
    }
    return true;
}

/* Which one of `count` turns runs as the one `at`. On the way to the loop the turns of
 * another one, or of an earlier call, run one after the other. What they leave under
 * a lock is up to which one is last (#4215). */
static long long turned_round(int how, long long at, long long count) {
    if (how == 1) return count - 1 - at;
    if (how == 2) return (at + count / 2) % count;
    return at == 0 ? count - 1 : at - 1;
}

/* The turns of a parallel loop on the way to this one, which run one after the other. */
typedef struct Rest {
    const Iron_ForStmt *loop;
    const Rounds       *q;
    long long           at, count;      /* the turn that runs, as the one `at` of `count` */
    int                 frame;
    ptrdiff_t           names, held;    /* what there was before the turn */
} Rest;

/* Is it a name that the loop declares, its variable or one in its body? */
static bool declared_in(const Iron_Node *decl, const Iron_ForStmt *loop) {
    if (decl == (const Iron_Node *)loop) return true;
    const Iron_Span in = loop->span, at = decl->span;
    if (!in.filename || !at.filename || strcmp(in.filename, at.filename) != 0) return false;
    return (at.line > in.line || (at.line == in.line && at.col >= in.col)) && (at.line < in.end_line || (at.line == in.end_line && at.col <= in.end_col));
}

/* `while f.get() == 0 { h.set(1) }` in a turn of a loop that runs before this one (#4306): the round
 * left all as it was, so it goes on for ever unless another turn does something. The others run
 * now, each from its start to its end, and then it goes on. That is one of the orders that they
 * have, and the way is lost without it. Not while a task of this turn waits, which would find the
 * names of another one. */
static void others_while_waiting(Run *r) {
    Rest *rest = r->rest;
    if (!rest || r->left || r->closures || arrlen(r->waiting) || arrlast(r->frames).id != rest->frame || arrlen(r->held) != rest->held || rest->at + 1 >= rest->count) return;
    struct { ptrdiff_t at; Binding was; } *own = NULL;   /* stb_ds: the names of this turn, which the others have as well */
    for (ptrdiff_t i = arrlast(r->frames).first; i < arrlen(r->bindings); i++) {
        if (i < rest->names && !declared_in(r->bindings[i].decl, rest->loop)) continue;
        arraddnptr(own, 1);
        arrlast(own).at = i;
        arrlast(own).was = r->bindings[i];
        r->bindings[i].decl = rest->loop->body;   /* (no name is declared there) */
    }
    const ptrdiff_t count = arrlen(r->bindings);
    r->within++;
    while (!r->left && rest->at + 1 < rest->count) {
        Val v;
        if (!round_at(r, rest->q, r->turned ? turned_round(r->turned, ++rest->at, rest->count) : ++rest->at, false, &v)) break;
        bind(r, (const Iron_Node *)rest->loop, rest->loop->var_name, v);
        (void)run_block(r, rest->loop->body);
        arrsetlen(r->bindings, count);
    }
    r->within--;
    r->one_order = true;
    for (ptrdiff_t i = 0; i < arrlen(own); i++) r->bindings[own[i].at] = own[i].was;
    arrfree(own);
    r->oldest = CHANGED;
}

/* `m.lock().set(k)`, `f.set(1)` and `val z = f.add(2)`: a round that only uses locks and atomics
 * with a number that the round tells. The name of a `val` is used nowhere. NULL: another one. */
static const Iron_MethodCallExpr *sync_step(const Kinds *a, const Iron_Node *s, const Iron_Node **of) {
    const Iron_ValDecl *v = s && s->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)s)->binding_count ? (const Iron_ValDecl *)s : NULL;
    const Iron_Node *e = without_address(v ? v->init : s);
    if (!e || e->kind != IRON_NODE_METHOD_CALL) return NULL;
    if (v) {
        NameScan named = { .decl = s, .name = v->name };
        Iron_Visitor in = { &named, name_visit, NULL };
        iron_ast_walk((Iron_Node *)a->body, &in);
        if (named.found) return NULL;
    }
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    const Iron_Node *on = without_address(mc->object);
    if (!on || !mc->method || mc->arg_count != 1) return NULL;
    if (strcmp(mc->method, "set") == 0 && on->kind == IRON_NODE_METHOD_CALL && is_lock(type_of(((const Iron_MethodCallExpr *)on)->object))) {
        if (((const Iron_MethodCallExpr *)on)->arg_count) return NULL;
        on = without_address(((const Iron_MethodCallExpr *)on)->object);
    } else if (!(strcmp(mc->method, "set") == 0 || strcmp(mc->method, "add") == 0) || !(named_sync(type_of(on), "AtomicInt") || named_sync(type_of(on), "AtomicBool"))) {
        return NULL;
    }
    *of = on;
    return on && on->kind == IRON_NODE_IDENT ? mc : NULL;
}

/* `f.set(f.get() + 1)`: by how much. */
static const Iron_Node *set_by(const Iron_MethodCallExpr *mc, bool *less) {
    const Iron_BinaryExpr *b = strcmp(mc->method, "set") == 0 && mc->args[0]->kind == IRON_NODE_BINARY ? (const Iron_BinaryExpr *)mc->args[0] : NULL;
    const Iron_MethodCallExpr *got = b && b->left->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)b->left : NULL;
    if (!got || !is_method(got, "get", 0) || (b->op != (Iron_OpKind)IRON_TOK_PLUS && b->op != (Iron_OpKind)IRON_TOK_MINUS)) return NULL;
    const Iron_Node *on = without_address(mc->object), *of = without_address(got->object);
    const Iron_Symbol *a = on->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)on)->resolved_sym : NULL, *c = of && of->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)of)->resolved_sym : NULL;
    *less = b->op == (Iron_OpKind)IRON_TOK_MINUS;
    return a && c && a->decl_node == c->decl_node && a->name && c->name && strcmp(a->name, c->name) == 0 ? b->right : NULL;
}

typedef struct { Run *r; int depth; } NumberScan;
enum { WRITTEN_MAX = 24 };

static bool number_visit(Iron_Visitor *v, Iron_Node *n) {
    NumberScan *s = v->ctx;
    long long is;
    if (n->kind == IRON_NODE_INT_LIT && iron_turn_literal(((const Iron_IntLit *)n)->value, &is)) {
        bool known = false;
        for (ptrdiff_t i = 0; i < arrlen(s->r->written_numbers) && !known; i++) known = s->r->written_numbers[i] == is;
        if (!known && arrlen(s->r->written_numbers) < WRITTEN_MAX) arrput(s->r->written_numbers, is);
    }
    const Iron_Node *to = (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) && s->depth < 3 ? iron_borrow_call_target(s->r->table, n) : NULL;
    if (!to || iron_borrow_decl_is_foreign(to) || (to->kind != IRON_NODE_FUNC_DECL && to->kind != IRON_NODE_METHOD_DECL)) return true;
    s->depth++;
    iron_ast_walk(to->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)to)->body : ((const Iron_MethodDecl *)to)->body, v);
    s->depth--;
    return true;
}

/* What another turn may compare with. */
static const long long *numbers_written(Run *r) {
    if (r->written_numbers || !r->loop) return r->written_numbers;
    NumberScan s = { .r = r };
    Iron_Visitor each = { &s, number_visit, NULL };
    iron_ast_walk(r->loop->body, &each);
    if (!r->written_numbers) arrput(r->written_numbers, 0);
    return r->written_numbers;
}

/* The first round from `k` on, and before `next`, in which a number that is `at` in the round
 * `k` and `by` more in each one after it is one of those that are written; else `next`. */
static long long round_with(Run *r, long long at, long long by, long long k, long long next) {
    const long long *all = numbers_written(r);
    for (ptrdiff_t i = 0; by && i < arrlen(all); i++)
        for (int near = -3; near < 3; near++) {   /* (of `n` and of `-n`) */
            long long far, want;
            if (__builtin_add_overflow(near < 0 ? -all[i] : all[i], near < 0 ? near + 2 : near - 1, &want) || __builtin_sub_overflow(want, at, &far) || (by == -1 && far == LLONG_MIN) || far % by) continue;
            far /= by;
            if (far >= 0 && far < next - k) next = k + far;
        }
    return next;
}

/* Rounds from `k` on that only do such things, up to the last one, which is followed (#4251):
 * nobody came between them, which is an order that they may have. What each of them adds to an
 * atomic is added at once. One that leaves a number there that is written in the loop is
 * followed as well: another turn may ask for that one, `f.get() == 777` (#4263). 0: it is
 * another loop. */
static long long pass_syncs(Kinds *a, long long k, long long end) {
    Run *r = a->r;
    const Iron_Block *b = a->body && a->body->kind == IRON_NODE_BLOCK ? (const Iron_Block *)a->body : NULL;
    if (!r->joint || r->in_main || r->left || r->apart.on || r->closures || !b || !b->stmt_count || b->stmt_count > 4 || end - k < 2) return 0;
    look_for_apart(a);
    if (a->off) return 0;
    struct { int obj; bool adds; long long by, at; } step[4];
    for (int i = 0; i < b->stmt_count; i++) {
        const Iron_Node *of = NULL;
        const Iron_MethodCallExpr *mc = sync_step(a, b->stmts[i], &of);
        bool less = false;
        const Iron_Node *more = mc ? strcmp(mc->method, "add") == 0 ? mc->args[0] : set_by(mc, &less) : NULL;
        long long by, then;
        if (!mc || !told_in_round(a, more ? more : mc->args[0], k, &by, 0)) return 0;
        const Val at = eval(r, of);   /* (a name) */
        if (r->left || (at.kind != V_SYNC && at.kind != V_LOCK) || at.may_be_null) return 0;
        step[i].obj = at.obj;
        step[i].adds = more != NULL;
        step[i].at = by;
        for (int q = 0; q < i; q++)   /* (`f.set(0)` and `f.add(1)` in one round: nothing adds up) */
            if (step[q].obj == at.obj && step[q].adds != step[i].adds) return 0;
        if (!more) {
            step[i].by = told_in_round(a, mc->args[0], k + 1, &then, 0) && !__builtin_sub_overflow(then, by, &then) ? then : 0;
            continue;
        }
        const Slot *is = slot_in(r, at.obj, IN_LOCK);
        if (names_it(a, more) || !is || is->v.kind != V_INT || (less && __builtin_sub_overflow(0, by, &by))) return 0;
        step[i].by = by;
    }
    long long sum[4], all[4], next = end - 1;
    for (int i = 0; i < b->stmt_count; i++) {
        long long most;
        sum[i] = all[i] = 0;
        if (!step[i].adds) continue;
        /* (two of them may add to one: `g` is another name of `f`) */
        for (int q = 0; q < b->stmt_count; q++)
            if (step[q].obj == step[i].obj && (__builtin_add_overflow(all[i], step[q].by, &all[i]) || (q <= i && __builtin_add_overflow(sum[i], step[q].by, &sum[i])))) return 0;
        const long long is = slot_in(r, step[i].obj, IN_LOCK)->v.n;
        if (__builtin_mul_overflow(all[i], end - k, &most) || __builtin_add_overflow(is, most, &most) || __builtin_add_overflow(is, sum[i], &step[i].at)) return 0;
    }
    for (int i = 0; i < b->stmt_count && a->shown < WRITTEN_MAX; i++) {
        const long long with = round_with(r, step[i].at, step[i].adds ? all[i] : step[i].by, k, next);
        const Iron_Node *of = NULL;
        long long is;   /* (`f.set(k * k)` does not go up by as much each time) */
        if (step[i].adds || with == next || (told_in_round(a, sync_step(a, b->stmts[i], &of)->args[0], with, &is, 0) && is == step[i].at + step[i].by * (with - k))) next = with;
        if (step[i].adds) next = round_with(r, step[i].at - step[i].by, all[i], k, next);   /* (another turn sees it until this one goes on) */
    }
    for (int i = 0; i < b->stmt_count; i++) {
        bool done = !step[i].adds;
        for (int q = 0; q < i; q++) done |= step[q].obj == step[i].obj;
        if (!done) slot_put(r, step[i].obj, IN_LOCK, number(slot_in(r, step[i].obj, IN_LOCK)->v.n + all[i] * (next - k)));
    }
    a->shown += next < end - 1;
    not_followed(r);
    r->cut_short = true;
    return next;
}

/* Are the first rounds followed, also where they could be calculated? What they read is said
 * nowhere else. */
static bool first_rounds(const Run *r) { return r->reads && !r->pair; }

static Go run_loop(Run *r, const Iron_ForStmt *f) {
    const Iron_Node *s = (const Iron_Node *)f;
    Rounds q;
    ptrdiff_t held = arrlen(r->held), temps = arrlen(r->temps);
    const Iron_Type *table = over_table(f) ? bare(type_of(f->iterable)) : NULL;
    /* (A pair it reads is a copy, whose blocks the numbers do not run.) */
    if (table && !runs_blocks(r, table) && !r->apart.on && !first_rounds(r) && (!in_proof(r) || reads_told(r, s, false)) && calculates(r, s, 0, 0, false, false)) return GO_ON;
    if (!rounds_of(r, f, &q)) {
        (void)stop(r);
        return GO_ON;
    }
    /* A list that only the loop has ends when it is done. */
    Temp own = { .guard = false };
    ptrdiff_t made = q.range || arrlen(r->temps) == temps ? -1 : temp_of(r, q.list);
    if (made >= 0) {
        own = r->temps[made];
        if (own.late) (void)stop(r);
        r->temps[made].guard = true;
        if (arrlen(r->temps) != temps + 1) (void)stop(r);
        let_go(r, held, unknown(0));
    } else {
        header_ends(r, held, f->iterable, temps);
    }
    int over = q.range ? -1 : q.table >= 0 ? q.table : q.list.obj;
    bool jumbled = !q.range && r->objs[q.list.obj].jumbled, counts = q.range && q.from.kind == V_INT && q.to.kind == V_INT;
    long long turned = 0;   /* how many turns there are, which run in another order; 0: as they are */
    if (r->turned && f->is_parallel && counts && !__builtin_sub_overflow(q.to.n, q.from.n, &turned) && turned > 1 && turned <= TURNS_MAX) counts = false;
    else turned = 0;
    Rest *const around_it = r->rest;
    Rest rest = { .loop = f, .q = &q, .count = turned, .frame = arrlast(r->frames).id, .names = arrlen(r->bindings), .held = arrlen(r->held) };
    if (!turned && r->ahead && f->is_parallel && counts && (__builtin_sub_overflow(q.to.n, q.from.n, &rest.count) || rest.count > TURNS_MAX)) rest.count = 0;
    if (turned || (r->ahead && f->is_parallel && counts)) r->rest = &rest;
    /* (a list of numbers, which another loop may have made long) */
    bool each = !q.range && q.table < 0 && q.list.kind != V_VIEW && r->objs[q.list.obj].len > ALIKE_AFTER && !jumbled && made < 0 && !f->var_name2;
    int named = -1, named_at = -1, steps = r->steps, tries = 0;
    const int before = (int)arrlen(r->objs), crowded = r->crowded, full = r->full;
    int gave = 0;
    Kinds kinds = { .r = r, .loop = s, .body = f->body, .var = s, .name = f->var_name };
    Apart around;
    Go go = GO_ON;
    /* When a round may end the loop, it matters which one comes first. Each
     * may, and the loop goes on from there for as long as the rounds do
     * nothing: then no other order does anything else. */
    int first = jumbled && !r->apart.on && may_leave(f->body, false) ? first_of(r, r->objs[q.list.obj].order, r->objs[q.list.obj].len) : -1;
    if (first >= 0) jumbled = false;
    apart_begin(r, jumbled, f->body, &around);
    if (counts && !r->closures && at_once(f->body, 0) && !first_rounds(r) && (!in_proof(r) || reads_told(r, s, false)) && calculates(r, s, q.from.n, q.to.n, false, false)) {
        apart_end(r, jumbled, &around);
        return GO_ON;
    }
    for (long long round = 0; !r->left; round++) {
        Val v;
        size_t assumed = arrlenu(r->assumed);
        long long k = first < 0 ? round : round == 0 ? first : round <= first ? round - 1 : round;
        if (r->rest == &rest && round && round <= rest.at) k = round = rest.at + 1;   /* (they ran while one waited) */
        if (turned) {
            if (round == turned) break;
            k = turned_round(r->turned, round, turned);
        }
        if (first >= 0) {
            if (round >= r->objs[q.list.obj].len) break;
            v = lent_copy(r, entry_at(r, q.list.obj, k), false);
        } else if (!round_at(r, &q, k, false, &v)) {
            break;
        }
        if (r->left) break;
        if (r->ahead && k >= PATH_ROUNDS && arrlenu(r->assumed) > assumed) {
            /* (the way may be one that no number leads to) */
            if (!are_so(r, r->assumed, arrlen(r->assumed))) r->never = true;
            else if (many_more(r, f)) break;
            (void)stop(r);
            break;
        }
        if (!r->ahead && k >= ROUNDS_MAX && arrlenu(r->assumed) > assumed) {
            r->tired = !r->left;
            (void)stop(r);
        }
        if (counts && k > 1 && !r->apart.on) {
            const long long there = q.from.n + k, next = rounds_apart(&kinds, there, q.to.n, tries >= 2 && q.to.n - there > (r->steps_max - r->steps) / ((r->steps - steps) / k + 1));
            if (next >= q.to.n) break;
            if (next != there) {
                k = round = next - q.from.n;
                v = number(next);
            }
        }
        if ((counts || each) && k > 1 && (tries < 2 || r->crowded != crowded)) {
            long long first_of_all = counts ? q.from.n : 0, end = counts ? q.to.n : r->objs[q.list.obj].len;
            long long rest = end - first_of_all - k, used = r->steps - steps;
            if (k == ALIKE_AFTER && counts && fills(r, f, first_of_all + k, end)) break;
            /* Too long: it is run at once when that says what it comes to,
             * and else when the rounds until here did not end it either. */
            bool last = k >= (r->way ? WAY_ROUNDS : ALIKE_AFTER) || used > r->steps_max / 2;
            if (counts && (r->hurries || (k > 2 && rest > (r->steps_max - r->steps) / (used / k + 1)))) {
                const long long next = pass_syncs(&kinds, q.from.n + k, q.to.n);
                if (next) {
                    k = round = next - q.from.n;
                    v = number(next);
                    rest = 1;
                }
            }
            if (tries < 2 && (last || tries == 0) && rest > (r->steps_max - r->steps) / (used / k + 1)) {
                tries += last ? 2 : 1;
                if (calculates(r, s, first_of_all + k, end, last, false)) break;
                if (last && passed_over(r, s, first_of_all + k, end)) break;
            }
            /* A map gets more places than are followed: the first time only
             * for an answer that has all, since it may end before that. */
            const int filled = r->full != full ? 2 : r->crowded != crowded ? 1 : 0;
            if (filled > gave) {
                gave = filled;
                if (calculates(r, s, first_of_all + k, end, false, filled == 1)) break;
            }
        }
        rest.at = round;
        Trace t = trace_round(r);
        bind(r, s, f->var_name, v);
        named_at = r->bound_at;
        if (f->var_name2) {
            Val in = first >= 0 ? entry_at(r, q.values.obj, k) : element_at(r, q.values.obj, k, q.value);
            bind(r, s, f->var_name2, in);
            if (runs_blocks(r, q.value)) {   /* a copy, which ends with the round */
                const bool lends = iron_type_map_value_lends(q.value), drops = ends_out(r, q.value);
                if (!lends) copy_made(r, s, in, q.value);
                if (drops && (iron_type_nocopy_part(q.value) || (in.kind == V_OBJ && r->objs[in.obj].list))) (void)stop(r);
                if (in.kind == V_OBJ) {   /* (one of its own, which the round may end) */
                    in = lends && !drops ? lent_copy(r, in, false) : copied(r, in, !drops);
                    r->bindings[r->bound_at].v = r->bound = in;
                }
                made_one(r, in, q.value);
                r->depth++;
                owns(r, s, in, q.value);
                r->depth--;
            }
        }
        int inner = !q.range && v.kind == V_OBJ && r->objs[v.obj].list ? v.obj : -1;
        if (over >= 0) r->objs[over].looped++;
        if (inner >= 0) r->objs[inner].looped++;
        const ptrdiff_t names = arrlen(r->bindings);
        r->round_of = f;
        const int between = r->came_between;
        const ptrdiff_t used_sync = sync_count(r);
        go = run_block(r, f->body);
        if (over >= 0) r->objs[over].looped--;
        if (inner >= 0) loop_done(r, inner);
        apart_round(r, jumbled, go == GO_BREAK || go == GO_RETURN);
        const bool asked = r->joint && (r->events != t.events || arrlen(r->taken) != t.taken);
        if (asked) t.events = r->events, t.taken = arrlen(r->taken);   /* (to ask alone changes nothing) */
        bool idle = left_nothing(r, &t), same = idle && !asked;
        if (go == GO_BREAK || go == GO_RETURN) break;
        if (!idle || between != r->came_between) kinds.idles = 0;
        else if (counts && !r->left && !r->apart.on && q.to.n - q.from.n > 2) round_was_idle(&kinds, q.from.n + k, asked, used_sync);
        if (first >= 0 && !same) (void)stop(r);
        if (q.table >= 0 && r->objs[q.list.obj].picked && k + 1 >= arrlen(r->objs[q.list.obj].slots) && same) break;   /* (nothing is known of the other entries that it does not know of this one) */
        if (same && counts && named < 0) named = names_variable(f);
        if (same && counts && !named) break;
        pack(r, before, names);
    }
    r->rest = around_it;
    free_apart(&kinds);
    if (over >= 0) {
        r->objs[over].looped++;
        loop_done(r, over);
    }
    apart_end(r, jumbled, &around);
    if (named_at >= 0 && !r->left && r->bindings[named_at].v.kind == V_REF) r->bindings[named_at].v = unknown(0);   /* it had it for the loop */
    if (made >= 0 && !r->left) {
        (void)arrpop(r->temps);
        ends_now(r, f->iterable, own.v, own.type);
    }
    return go == GO_RETURN ? go : GO_ON;
}

typedef struct { Run *r; Val *in; bool more; } PutInto;   /* `in`: stb_ds */

/* `out[i] = 1`, `out[i].step()`, `step(out[i])`: a turn may write an element of what
 * a name around the loop has. */
static void put_into(PutInto *p, const Iron_Node *e) {
    bool element = false;
    e = without_address(e);
    while (e && (e->kind == IRON_NODE_INDEX || e->kind == IRON_NODE_FIELD_ACCESS)) {
        element |= e->kind == IRON_NODE_INDEX;
        e = without_address(e->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)e)->object : ((const Iron_FieldAccess *)e)->object);
    }
    const Iron_Type *t = bare(type_of(e));
    const bool view = t && t->kind == IRON_TYPE_VIEW;   /* (also given to who writes in it) */
    if ((!element && !view) || !e) return;
    const Iron_Symbol *sym = e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    if (!sym || !sym->decl_node || !sym->name) {
        p->more = true;
        return;
    }
    const int at = is_global(sym->decl_node) ? OUTSIDE : binding_of(p->r, sym);
    if (at >= 0) {
        const Binding *b = binding_at(p->r, at);
        const Place in = b->is_place ? b->place : (Place){ .local = true, .at = at };
        const Val v = in.at < 0 || b->pointer ? unknown(0) : in.local ? binding_at(p->r, in.at)->v : ((Val){ .kind = V_OBJ, .obj = in.at });
        if (leads(v) < 0) p->more = true;   /* (`v.slice(n, 3)`: it is not known of what) */
        else arrput(p->in, v);
    } else if (view) {
        p->more = true;
    } else {   /* (a global, a name that the function was given, or one of the turn) */
        arrput(p->in, ((Val){ .kind = V_OBJ, .obj = root_of(p->r, sym, type_of(e)) }));
    }
}

static bool put_into_visit(Iron_Visitor *v, Iron_Node *n) {
    PutInto *p = v->ctx;
    if (n->kind == IRON_NODE_ASSIGN) put_into(p, ((const Iron_AssignStmt *)n)->target);
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *c = (const Iron_MethodCallExpr *)n;
        put_into(p, c->object);
        for (int i = 0; i < c->arg_count; i++) put_into(p, c->args[i]);
    }
    if (n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *c = (const Iron_CallExpr *)n;
        for (int i = 0; i < c->arg_count; i++) put_into(p, c->args[i]);
    }
    return true;
}

/* What the turns may change is not known after the loop: all that a handle, a
 * global or a lock leads to, and a list that they write elements of. The value
 * of another name around the loop is the same (E0208). */
static void turns_were_there(Run *r, const Iron_ForStmt *f) {
    PutInto put = { .r = r };
    Iron_Visitor v = { &put, put_into_visit, NULL };
    if (f) iron_ast_walk(f->body, &v);
    const size_t n = arrlenu(r->objs);
    unsigned char *seen = put.more ? NULL : calloc(n ? n : 1, 1);
    if (!seen) {
        arrfree(put.in);
        (void)stop(r);
        return;
    }
    for (ptrdiff_t i = 0; i < arrlen(put.in); i++) leads_to(r, put.in[i], seen);
    arrfree(put.in);
    for (size_t i = 0; i < n; i++)
        if (r->objs[i].heap || r->objs[i].shared || r->objs[i].by_hand) leads_to(r, (Val){ .kind = V_OBJ, .obj = (int)i }, seen);
    for (size_t i = 0; i < n; i++) {
        for (ptrdiff_t k = 0; k < arrlen(r->objs[i].slots); k++) {
            const Val v = r->objs[i].slots[k].v;
            if (v.kind == V_LOCK || v.kind == V_SYNC) leads_to(r, v, seen);
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(r->bindings); i++)
        if (r->bindings[i].v.kind == V_LOCK || r->bindings[i].v.kind == V_SYNC || r->bindings[i].v.kind == V_REF || r->bindings[i].v.kind == V_VIEW) leads_to(r, r->bindings[i].v, seen);
    /* (the first time that changes what there is, so a round of a loop of `main` that comes
     * here did something, and the next one starts with what it left: left_nothing) */
    bool changes = !r->others_ran;
    r->others_ran = true;
    for (size_t i = 0; i < n; i++) {
        if (!seen[i]) continue;
        changes |= !r->objs[i].lost || arrlen(r->objs[i].slots);
        arrsetlen(r->objs[i].slots, 0);
        r->objs[i].lost = true;
        r->objs[i].whole = false;
        r->objs[i].many = NULL;
        r->objs[i].entries = NULL;
        r->objs[i].as_many = 0;
    }
    if (changes) r->oldest = CHANGED;
    free(seen);
}

static void keep_path(Run *r) {
    Obj *objs = NULL;   /* (keep_start names them for the turns, and `main` goes on) */
    for (ptrdiff_t i = 0; i < arrlen(r->objs); i++) {
        Obj o = r->objs[i];
        o.slots = copy_slots(o.slots);
        arrput(objs, o);
    }
    const ptrdiff_t envs = arrlen(r->envs);
    const Start was = r->start;
    memset(&r->start, 0, sizeof(r->start));
    keep_start(r);
    Path p = { .start = r->start, .guessed = r->guessed, .others_ran = r->others_ran, .came = r->came, .tasks = r->tasks, .held = arrlen(r->held) > 0 };
    r->start = was;
    if (!p.start.known) (void)stop(r);
    for (ptrdiff_t i = 0; i < arrlen(r->assumed); i++) {
        uint64_t *in = NULL;
        const Assumed *x = &r->assumed[i];
        if (x->order) continue;
        if (!iron_turn_term_places(r->terms, x->ask == ASK_YES ? x->key : x->of, &in)) arrfree(in);
        arrput(p.assumed, *x);
        arrput(p.about, in);
    }
    arrput(*r->paths, p);
    for (ptrdiff_t i = envs; i < arrlen(r->envs); i++) arrfree(r->envs[i].bindings);
    arrsetlen(r->envs, envs);
    for (ptrdiff_t i = 0; i < arrlen(r->objs); i++) arrfree(r->objs[i].slots);
    arrfree(r->objs);
    r->objs = objs;
}

static int times_come(Run *r);

/* The turns of a loop one after the other, as they may run. When they use a lock or
 * an atomic they may leave something else in another order, but not where nothing
 * that was there before them ever changed under one (changed). */
static Go turns_in_order(Run *r, const Iron_ForStmt *f) {
    const int events = r->events, watched = r->watched;
    const bool stirs = r->stirs;
    r->watched = (int)arrlen(r->objs);
    r->stirs = false;
    r->beside++;
    not_followed(r);   /* (in one order of many) */
    const Go go = run_loop(r, f);
    r->beside--;
    r->one_order |= r->events != events && (r->stirs || r->left);
    r->watched = watched;
    r->stirs |= stirs;
    return go;
}

/* A lock or an atomic of a global that `main` did not name is there as well when the turns
 * start. Where it is not among what they find, what they do to it is no change of that, and
 * their steps are not followed (in_every_order). */
static void finds_globals(Run *r) {
    for (int i = 0; r->program && i < r->program->decl_count && !r->left; i++) {
        const Iron_ValDecl *d = (const Iron_ValDecl *)r->program->decls[i];
        const Iron_Type *t = d && d->kind == IRON_NODE_VAL_DECL && !d->binding_count && d->name && d->init ? type_of(d->init) : NULL;
        if (!t || (!is_lock(t) && !orders_by_hand(t)) || iron_borrow_decl_is_foreign((const Iron_Node *)d) || iron_stdlib_origin_classify(d->span.filename) == 1) continue;
        Iron_Symbol sym;
        memset(&sym, 0, sizeof(sym));
        sym.decl_node = (Iron_Node *)d;
        sym.name = d->name;
        const Val v = slot_get(r, root_of(r, &sym, t), "", t);
        const Iron_Type *in = behind(t)->object.elem;
        if (!r->left && (v.kind == V_LOCK || v.kind == V_SYNC) && !slot_in(r, v.obj, IN_LOCK) && is_scalar(in)) (void)slot_get(r, v.obj, IN_LOCK, in);
        r->left = false;   /* (one that is not told stays so) */
    }
}

static void came_to_loop(Run *r) {
    r->reached = true;
    while (r->loop->pool_expr && arrlen(r->waiting) && !r->left) starts_now(r, 0);   /* (its turns wait for the tasks of the pool) */
    if (r->scheduled && arrlen(r->waiting)) tasks_go_on(r, NULL, -1);
    if (r->ahead) finds_globals(r);
    if (r->left) return;
    if (!r->ahead) {
        keep_start(r);
        (void)stop(r);
        return;
    }
    if (are_so(r, r->assumed, arrlen(r->assumed))) keep_path(r);
    else r->never = true;
    if (r->left || r->never) {
        (void)stop(r);
        return;
    }
    if ((r->at_home && !r->around) || (++r->came >= times_come(r) && times_come(r) > 0)) {
        r->never = true;   /* (nothing more of this way matters) */
        (void)stop(r);
    } else {
        /* (Turns that take no lock leave the same in each order, or they race here.) */
        r->passed = true;
        if (r->passes) turns_were_there(r, r->loop);
        else {
            const bool order = r->one_order;
            (void)turns_in_order(r, r->loop);
            r->own_order |= r->one_order && !order;
            r->one_order = order;
        }
    }
}

/* Is it a name, a number, or a part or a sum of such? Nothing else happens then
 * where it is read. */
static bool only_reads(const Iron_Node *e, int depth) {
    e = without_address(e);
    if (!e || depth > 8) return false;
    switch ((int)e->kind) {
        case IRON_NODE_IDENT:
        case IRON_NODE_INT_LIT: return true;
        case IRON_NODE_FIELD_ACCESS: return only_reads(((const Iron_FieldAccess *)e)->object, depth + 1);
        case IRON_NODE_BINARY: return only_reads(((const Iron_BinaryExpr *)e)->left, depth + 1) && only_reads(((const Iron_BinaryExpr *)e)->right, depth + 1);
        case IRON_NODE_CALL: {   /* (`for x in m parallel` counts to `len(m)`) */
            const Iron_CallExpr *c = (const Iron_CallExpr *)e;
            const Iron_Type *t = c->arg_count == 1 ? bare(type_of(c->args[0])) : NULL;
            const Iron_Ident *to = c->callee && c->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)c->callee : NULL;
            return t && t->kind == IRON_TYPE_ARRAY && to && strcmp(to->name, "len") == 0 && is_built_in(to) && only_reads(c->args[0], depth + 1);
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *c = (const Iron_MethodCallExpr *)e;
            const Iron_Type *t = bare(type_of(c->object));
            return t && t->kind == IRON_TYPE_ARRAY && c->arg_count == 0 && strcmp(c->method, "len") == 0 && only_reads(c->object, depth + 1);
        }
        default: return false;
    }
}

typedef struct { const Run *r; bool leads; } LeadsHere;

static bool leads_here_visit(Iron_Visitor *v, Iron_Node *n) {
    LeadsHere *l = v->ctx;
    l->leads |= n == (const Iron_Node *)l->r->loop;
    const Iron_Node *to = n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ? iron_borrow_call_target(l->r->table, n) : NULL;
    for (ptrdiff_t i = 0; to && i < arrlen(l->r->leading); i++) l->leads |= l->r->leading[i] == to;
    return !l->leads;
}

/* The turns of another loop on the way are not run: they may ask much, and all
 * that is said of it after is what they cannot change. */
static bool pass_turns(Run *r, const Iron_ForStmt *f) {
    LeadsHere l = { .r = r };
    Iron_Visitor v = { &l, leads_here_visit, NULL };
    if (r->by_value || r->by_global || r->apart.on || arrlen(r->held)) return false;
    if (builtin_range(f->iterable)) {
        const Iron_CallExpr *c = (const Iron_CallExpr *)f->iterable;
        for (int i = 0; i < c->arg_count; i++)
            if (!only_reads(c->args[i], 0)) return false;
    } else if (!only_reads(f->iterable, 0)) {
        return false;
    }
    iron_ast_walk(f->body, &v);
    if (l.leads) return false;
    r->passed = true;
    if (!r->passes) return false;
    turns_were_there(r, f);
    return true;
}

/* Another list or a name is written through these. (No field or element is a view.) */
static bool leads_elsewhere(const Iron_Type *t) {
    t = bare(t);
    return !t || iron_type_may_borrow(t) || t->kind == IRON_TYPE_FUNC;
}

/* `show(m, n)` on the way, of a function that gives nothing back and has no `var`
 * parameter: like the turns of a loop, it changes what a handle, a global or a lock
 * leads to and nothing else that is there after it. */
static bool pass_call(Run *r, const Iron_Node *s) {
    /* (a lambda that it is given, or finds, may write what it captured) */
    if (s->kind != IRON_NODE_CALL || r->by_value || r->by_global || r->apart.on || arrlen(r->held) || arrlen(r->captured)) return false;
    const Iron_CallExpr *c = (const Iron_CallExpr *)s;
    const Iron_Node *to = iron_borrow_call_target(r->table, s);
    const Iron_Type *gives = bare(type_of(s));
    if (!to || to->kind != IRON_NODE_FUNC_DECL || !((const Iron_FuncDecl *)to)->body || (gives && gives->kind != IRON_TYPE_VOID)) return false;
    const Iron_FuncDecl *of = (const Iron_FuncDecl *)to;
    if (of->param_count != c->arg_count) return false;
    for (int i = 0; i < c->arg_count; i++)
        if ((!only_reads(c->args[i], 0) && !is_scalar(type_of(c->args[i]))) || ((const Iron_Param *)of->params[i])->is_var || leads_elsewhere(type_of(c->args[i]))) return false;
    for (ptrdiff_t i = 0; i < arrlen(r->leading); i++)
        if (r->leading[i] == to) return false;
    r->passed = true;
    if (!r->passes) return false;
    const ptrdiff_t temps = arrlen(r->temps);
    for (int i = 0; i < c->arg_count; i++)
        if (is_scalar(type_of(c->args[i]))) (void)eval(r, c->args[i]);
    if (arrlen(r->temps) > temps) (void)stop(r);
    if (!r->left) turns_were_there(r, NULL);
    return true;
}

static Go run_one(Run *r, const Iron_Node *s) {
    r->made_of = -1;
    if (r->ahead && pass_call(r, s)) return GO_ON;
    switch ((int)s->kind) {
        case IRON_NODE_BLOCK: return run_block(r, s);
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *d = (const Iron_ValDecl *)s;
            if (d->binding_count == 0) {
                if (is_pointer(d->declared_type ? d->declared_type : type_of(d->init))) {
                    Binding b = { .decl = s };
                    if (!pointer_to(r, d->init, &b)) return GO_ON;
                    bind(r, s, d->name, b.v);
                    Binding *to = &r->bindings[r->bound_at];
                    leads_as(to, &b);
                    return GO_ON;
                }
                const Iron_Node *loop = (const Iron_Node *)r->round_of;   /* (a `copy` block that runs here may have loops too) */
                Val v = kept(r, d->init);
                if (r->left) return GO_ON;
                bind(r, is_list_element(d) ? loop : s, d->name, v);
                owns(r, s, v, d->declared_type ? d->declared_type : type_of(d->init));
                return GO_ON;
            }
            ptrdiff_t temps = arrlen(r->temps);
            Val v = eval_as(r, d->init, USE_UNSURE);
            const Iron_Type *t = bare(type_of(d->init));
            if (r->left || v.kind != V_OBJ || !t || t->kind != IRON_TYPE_TUPLE) {
                (void)stop(r);
                return GO_ON;
            }
            /* The parts of one with no name are moved out of it. */
            bool moves = arrlen(r->temps) > temps && taken_up(r, v);
            for (int i = 0; i < d->binding_count && !r->left; i++) {
                const Iron_Type *part = i < t->tuple.elem_count ? t->tuple.elem_types[i] : NULL;
                Val in = slot_get(r, v.obj, element_name(r, i), part);
                bool ends = runs_blocks(r, part);
                if (!d->binding_names[i]) {
                    if (!moves) copy_made(r, s, in, part);
                    if (ends_out(r, part)) (void)stop(r);   /* (it is copied all the same, or stays) */
                    continue;
                }
                if (!moves) copy_made(r, s, in, part);
                if (!ends || !moves) in = copied(r, in, false);
                Slot *from = ends && moves ? slot_in(r, v.obj, element_name(r, i)) : NULL;
                if (from) from->v = (Val){ .kind = V_NULL };
                if (ends && in.kind == V_OBJ && r->objs[in.obj].list && !moves) (void)stop(r);
                bind(r, s, d->binding_names[i], in);
                if (ends) made_one(r, in, part);
                owns(r, s, in, part);
            }
            return GO_ON;
        }
        case IRON_NODE_VAR_DECL: {
            const Iron_VarDecl *d = (const Iron_VarDecl *)s;
            Val v = d->init ? kept(r, d->init) : unknown(0);
            if (r->left) return GO_ON;
            bind(r, s, d->name, v);
            owns(r, s, v, d->declared_type ? d->declared_type : d->init ? type_of(d->init) : NULL);
            return GO_ON;
        }
        case IRON_NODE_ASSIGN: {
            const Iron_AssignStmt *a = (const Iron_AssignStmt *)s;
            const Iron_Type *type = type_of(a->target);
            if (is_guard(type)) {
                (void)stop(r);
                return GO_ON;
            }
            if (a->op == (Iron_OpKind)IRON_TOK_ASSIGN) {
                Place p;
                Val old = { .kind = V_NULL };
                const bool ends = has_tasks(type);
                const Iron_Node *to = without_address(a->target);
                bool named = ends && (r->turned || r->scheduled || r->outlives) && looked_up(to) && place_of(r, to, &p);
                /* (nothing is there when an `init` gives a field its first value) */
                const Obj *in = named && !p.local ? &r->objs[p.at] : NULL;
                if (named && !(in && !in->shared && !in->lost && !in->list && in->base < 0 && !slot_in(r, p.at, p.name))) old = read_place(r, p, type);
                named &= old.kind == V_NULL || ((old.kind == V_OBJ || old.kind == V_REF) && !old.may_be_null);   /* (else it is not told which one was there) */
                Val v = kept(r, a->value);
                /* (the handle that was there ends then, which waits for its task) */
                if (named) parts_move(r, old);   /* (or another name has it: settles) */
                else while (ends && arrlen(r->waiting) && !r->left) starts_now(r, 0);
                if (place_of(r, a->target, &p)) write_place(r, p, v, type);
                return GO_ON;
            }
            int op = iron_turn_plain_operator(a->op);
            Place p;
            ptrdiff_t temps = arrlen(r->temps);
            int read_out = r->read_out;
            /* What the place was found with ends at the end of the block
             * here, and not of the statement. */
            if (op == IRON_TOK_EOF || !place_of(r, a->target, &p) || arrlen(r->temps) > temps || r->read_out > read_out) {
                (void)stop(r);
                return GO_ON;
            }
            Val old = read_place(r, p, type), by = eval(r, a->value);
            if (!r->left) write_place(r, p, compute(r, op, old, by, type), type);
            return GO_ON;
        }
        case IRON_NODE_RETURN: {
            const Iron_Node *value = ((const Iron_ReturnStmt *)s)->value;
            Val v = (Val){ .kind = V_NULL };
            r->gives = NULL;
            if (!value || !handed_on(r, value, &v)) {
                v = value ? kept(r, value) : v;
                ptrdiff_t made = arrlen(r->temps) ? temp_of(r, v) : -1;
                if (made >= 0) {   /* the caller has it */
                    r->gives = r->temps[made].type;
                    arrdel(r->temps, made);
                }
            } else {
                r->gives = type_of(value);
            }
            for (ptrdiff_t i = 0; i < arrlen(r->waiting); i++)   /* (also in a list) */
                if (waiting_in(r, v, i) >= 0) r->waiting[i].around = WITH_CALLER;
            r->result = v;
            return GO_RETURN;
        }
        case IRON_NODE_SPAWN: {
            const Iron_SpawnStmt *t = (const Iron_SpawnStmt *)s;
            Val v = run_task(r, t);
            if (t->handle_name && !r->left) {
                bind(r, s, t->handle_name, v);
                owns(r, s, v, NULL);
            } else if (!r->left && arrlen(r->temps) && temp_of(r, v) >= 0) {
                (void)stop(r);   /* what it returned ends with it, whenever that is */
            }
            return GO_ON;
        }
        case IRON_NODE_BREAK:    return GO_BREAK;
        case IRON_NODE_CONTINUE: return GO_CONTINUE;
        case IRON_NODE_IF: {
            const Iron_IfStmt *f = (const Iron_IfStmt *)s;
            if (f->is_comptime) break;
            ptrdiff_t held = arrlen(r->held), temps = arrlen(r->temps);
            bool yes = holds(r, eval(r, f->condition));
            if (r->left) return GO_ON;
            header_ends(r, held, f->condition, temps);
            if (r->left) return GO_ON;
            if (yes) return run_block(r, f->body);
            for (int i = 0; i < f->elif_count; i++) {
                yes = holds(r, eval(r, f->elif_conds[i]));
                if (r->left) return GO_ON;
                header_ends(r, held, f->elif_conds[i], temps);
                if (r->left) return GO_ON;
                if (yes) return run_block(r, f->elif_bodies[i]);
            }
            return run_block(r, f->else_body);
        }
        case IRON_NODE_WHILE: {
            const Iron_WhileStmt *w = (const Iron_WhileStmt *)s;
            int steps = r->steps;
            long long numbers = r->numbers;   /* (a method of a long list goes over all of it) */
            bool tried = false;
            const bool paused = pauses_done(r) >= 0;   /* (the turn runs from pause to pause) */
            int wait = 1, ask = 2;   /* (the round to ask in next, and how many pass when nothing came of it) */
            const int before = (int)arrlen(r->objs);
            Kinds kinds = { .r = r, .loop = s, .body = w->body };
            const bool rises = counts_up(w, &kinds);
            for (int k = 0; !r->left; k++) {
                if (!tried && (k == ALIKE_AFTER || r->steps - steps > r->steps_max / 4 || numbers - r->numbers > NUMBERS_SOON)) {
                    tried = true;
                    if (calculates(r, s, 0, 0, false, false)) break;
                }
                if (tried && k > 1 && !(rises && pass_rounds(r, w, &kinds)) && !r->left && k >= ask) {
                    wait = calculated_part(&kinds, 0, LLONG_MAX) > 0 ? 1 : wait < ALIKE_AFTER ? wait * 2 : wait;
                    ask = k + wait;
                }
                if (r->left) break;
                const int pauses_before = pauses_done(r), between = r->came_between;
                Trace round;
                const bool on_way = r->rest && !paused && k >= 1 && k <= WAITS_AFTER;
                if (paused || on_way) round = trace_round(r);
                ptrdiff_t held = arrlen(r->held), temps = arrlen(r->temps);
                bool yes = holds(r, eval(r, w->condition));
                if (!r->left) header_ends(r, held, w->condition, temps);
                if (!yes || r->left) {
                    if (paused || on_way) (void)left_nothing(r, &round);
                    break;
                }
                const ptrdiff_t names = arrlen(r->bindings);
                Go go = run_block(r, w->body);
                const ptrdiff_t taken = paused ? round.taken : 0;
                const bool waits = paused && round_over(r, &round, go == GO_ON || go == GO_CONTINUE ? pauses_before : -1, k > 0);
                if (waits && r->gives_up && between == r->came_between && (go == GO_ON || go == GO_CONTINUE)) passes_wait(&kinds, taken);
                if (on_way) {
                    round.events = r->events, round.taken = arrlen(r->taken);   /* (to ask alone changes nothing) */
                    if (left_nothing(r, &round) && (go == GO_ON || go == GO_CONTINUE)) others_while_waiting(r);
                }
                if (go == GO_BREAK) break;
                if (go == GO_RETURN) {
                    free_apart(&kinds);
                    return go;
                }
                pack(r, before, names);
            }
            free_apart(&kinds);
            return GO_ON;
        }
        case IRON_NODE_FOR: {
            if (r->in_main && s == (const Iron_Node *)r->loop) {
                came_to_loop(r);
                return GO_ON;
            }
            if (r->ahead && ((const Iron_ForStmt *)s)->is_parallel && pass_turns(r, (const Iron_ForStmt *)s)) return GO_ON;
            return ((const Iron_ForStmt *)s)->is_parallel ? turns_in_order(r, (const Iron_ForStmt *)s) : run_loop(r, (const Iron_ForStmt *)s);
        }
        case IRON_NODE_MATCH: {
            const Iron_MatchStmt *m = (const Iron_MatchStmt *)s;
            if (m->is_comptime) break;
            ptrdiff_t held = arrlen(r->held), temps = arrlen(r->temps), ends = arrlen(r->ends);
            Val v = eval_as(r, m->subject, is_scalar(type_of(m->subject)) ? USE_VALUE : USE_UNSURE);
            body_has(r, m->subject, v);
            header_ends(r, held, m->subject, temps);
            for (int i = 0; i < m->case_count && !r->left; i++) {
                const Iron_MatchCase *c = (const Iron_MatchCase *)m->cases[i];
                if (!c || c->kind != IRON_NODE_MATCH_CASE) break;
                bool yes = matches(r, c->pattern, m->subject, v);
                if (yes && !r->left) {
                    if (arrlen(r->ends) > ends && (!c->body || c->body->kind != IRON_NODE_BLOCK)) (void)stop(r);
                    return run_block(r, c->body);
                }
            }
            if (arrlen(r->ends) > ends && (!m->else_body || m->else_body->kind != IRON_NODE_BLOCK)) (void)stop(r);
            return r->left ? GO_ON : run_block(r, m->else_body);
        }
        case IRON_NODE_FREE:
        case IRON_NODE_LEAK: {
            const Iron_Node *e = s->kind == IRON_NODE_FREE ? ((const Iron_FreeStmt *)s)->expr : ((const Iron_LeakStmt *)s)->expr;
            if (!e || e->kind != IRON_NODE_IDENT || runs_blocks(r, type_of(e))) (void)stop(r);
            return GO_ON;
        }
        case IRON_NODE_DEFER:
            arrput(r->defers, ((Deferred){ ((const Iron_DeferStmt *)s)->expr, r->depth }));
            return GO_ON;
        default:
            if (s->kind < IRON_NODE_INT_LIT || s->kind > IRON_NODE_AWAIT) break;
            (void)eval(r, s);
            return GO_ON;
    }
    (void)stop(r);
    return GO_ON;
}

static Go run_statement(Run *r, const Iron_Node *s) {
    if (!s) return GO_ON;
    if (++r->steps > r->steps_max) (void)stop(r);
    if (r->left) return GO_RETURN;
    int around = r->held_before;
    const Iron_Node *doing = r->doing;
    ptrdiff_t held = arrlen(r->held), temps = arrlen(r->temps);
    r->held_before = (int)held;
    r->doing = s;
    r->how = USE_VALUE;
    Go go = run_one(r, s);
    if (r->tried) {
        r->left = r->tried = false;
        r->bound = unknown(0);
        go = GO_RETURN;
        if (temps_end(r, temps)) (void)stop(r);
    }
    bool binds = s->kind == IRON_NODE_VAL_DECL || s->kind == IRON_NODE_VAR_DECL;
    /* What a closure captured, or an object in the heap, ends with the name,
     * and how is not followed. */
    for (ptrdiff_t i = arrlen(r->temps) - 1; binds && !r->left && i >= temps; i--) {
        if (r->temps[i].v.kind != V_UNKNOWN) continue;
        arrput(r->ends, ((End){ .depth = r->depth, .frame = arrlast(r->frames).id, .at = -1, .held = (int)held, .v = unknown(0), .type = r->temps[i].type, .call = s }));
        arrdel(r->temps, i);
    }
    if (!r->left && temps_end(r, temps) && arrlen(r->held) > held) (void)stop(r);
    /* A guard with no name ends with its expression. */
    if (!r->left && arrlen(r->held) > held) let_go(r, held, binds ? r->bound : unknown(0));
    all_end(r, s, temps);
    /* (the task whose handle a call gave back is waited for where the handle is) */
    for (ptrdiff_t i = 0; s->kind != IRON_NODE_RETURN && i < arrlen(r->waiting) && !r->left;) {
        if (r->waiting[i].around == AT_STATEMENT) {
            if (has_owner(r, i, INT_MAX)) i++;
            else starts_now(r, i), i = 0;
            continue;
        }
        if (r->waiting[i].around != WITH_CALLER) {
            i++;
            continue;
        }
        const bool named = (s->kind == IRON_NODE_VAL_DECL || s->kind == IRON_NODE_VAR_DECL) && arrlen(r->bindings) > r->bound_at && r->bound_at >= 0 && waiting_in(r, r->bindings[r->bound_at].v, i) >= 0;
        const Iron_MethodCallExpr *mc = s->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)s : NULL;
        const Iron_AssignStmt *as = s->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)s : NULL;
        const Iron_Node *e = mc && is_method(mc, "push", 1) ? mc->args[0] : as ? as->value : NULL;
        const int depth = named ? r->depth : e && e->kind == IRON_NODE_CALL ? keeps_handle(r, e) : 0;
        if (depth) r->waiting[i].depth = depth, r->waiting[i].around = arrlast(r->frames).id;
        else if (!has_owner(r, i, INT_MAX)) starts_now(r, i), i = 0;
    }
    r->held_before = around;
    r->doing = doing;
    return r->left ? GO_RETURN : go;
}

/* ── Turns ───────────────────────────────────────────────────────────────── */

static void forget(Run *r) {
    for (ptrdiff_t i = 0; i < arrlen(r->objs); i++) arrfree(r->objs[i].slots);
    arrsetlen(r->objs, 0);
    arrsetlen(r->bindings, 0);
    arrsetlen(r->frames, 0);
    arrsetlen(r->assumed, 0);
    r->sifted = 0;
    arrput(r->frames, ((Frame){ .first = 0, .depth = r->depth, .id = ++r->frame_ids, .below = -1 }));
    arrsetlen(r->held, 0);
    arrsetlen(r->taken, 0);
    arrsetlen(r->others, 0);
    arrsetlen(r->defers, 0);
    arrsetlen(r->stores, 0);
    arrsetlen(r->twins, 0);
    arrsetlen(r->ends, 0);
    arrsetlen(r->redone, 0);
    for (ptrdiff_t i = 0; i < arrlen(r->waiting); i++) free_waiting(&r->waiting[i]);
    arrsetlen(r->waiting, 0);
    for (ptrdiff_t i = 0; i < arrlen(r->envs); i++) arrfree(r->envs[i].bindings);
    arrsetlen(r->envs, 0);
    arrsetlen(r->captured, 0);
    memset(&r->apart, 0, sizeof(r->apart));
    arrsetlen(r->temps, 0);
    arrsetlen(r->pending, 0);
    r->steps = r->depth = r->crowded = r->full = r->packed = r->how = r->held_before = r->task_objs = r->orders = r->agains = r->readings = 0;
    r->bound_at = -1;
    r->events_before = r->events;
    r->gives = NULL;
    r->doing = NULL;
    r->result = r->parsed = (Val){ .kind = V_NULL };
    r->left = r->tried = r->closures = r->gave = r->tired = false;
    r->call = r->callee = NULL;
    r->turns = (Turns){ 0 };
}

static long long turn_number(const Run *r);

static void enter_turn(Run *r, const Rounds *q, Val v) {
    bind(r, (const Iron_Node *)r->loop, r->loop->var_name, v);
    r->turns = (Turns){ 0 };
    if (q->range && v.kind == V_INT && q->to.kind == V_UNKNOWN && !q->to.negated && v.n < LLONG_MAX) {
        r->turns.of = q->to.key;
        r->turns.over = v.n;
        /* `range(n - 1)`: that many more of `n` */
        if (q->to.from && !__builtin_sub_overflow(v.n, q->to.n, &r->turns.from_over) && r->turns.from_over < LLONG_MAX) r->turns.from = q->to.from;
    }
    r->turns.mask = q->range ? mask_of(q->from) | mask_of(q->to) : 0;
    if (q->range || q->list.kind == V_VIEW || r->objs[q->list.obj].len >= 0) return;
    const int of = counted_by(r, q->list.obj);
    if (of < 0) {
        r->turns.mask = ~(uint64_t)0;
        return;
    }
    r->turns.of = length_of(r, of).key;
    r->turns.over = turn_number(r);
    r->turns.mask = bit_of(r->turns.of);
}

/* Was each question taken both ways? (What a value holds need not be.) */
static bool all_asked(const Run *r, const Assumed *a, int count) {
    for (int i = r->bits; i < count; i++)
        if (!a[i].content) return false;
    return true;
}

/* `if (m.len() + 7) / 8 == 0 { val z = m.copy() }`: a question that something
 * was calculated for, from how many there are too, may say that there is none.
 * Was one answered beside the one whether there is one? */
static bool may_deny(const Assumed *a, ptrdiff_t count) {
    for (ptrdiff_t i = 0; i < count; i++)
        for (ptrdiff_t k = 0; a[i].content && a[i].value && k < count; k++)
            if (!a[k].content && !a[k].raw && (a[k].mask & a[i].mask)) return true;
    return false;
}

static bool holds_one(const Assumed *a, ptrdiff_t count) {
    for (ptrdiff_t i = 0; i < count; i++)
        if (a[i].content && a[i].value) return true;
    return false;
}

/* Do the two have other answers to a question of the program? */
static bool answered_apart(const Write *a, const Write *b) {
    for (int i = 0; i < a->assumed_count; i++)
        for (int k = 0; !a->assumed[i].content && k < b->assumed_count; k++)
            if (a->assumed[i].key == b->assumed[k].key && a->assumed[i].value != b->assumed[k].value) return true;
    return false;
}

/* `if none { val z = m.copy() } else { val g = GATE.lock(); val z = m.copy() }`:
 * the turn copies `m` on both ways, and takes a lock on one. What the condition
 * says of `m` is not known then: it may be that nothing is in it. */
static bool in_doubt(const Run *r, const Write *w) {
    if (!holds_one(w->assumed, w->assumed_count)) return false;
    if (may_deny(w->assumed, w->assumed_count)) return true;
    for (ptrdiff_t i = 0; i < arrlen(r->writes); i++) {
        const Write *o = &r->writes[i];
        if (o->turn == w->turn && strcmp(o->path, w->path) == 0 && answered_apart(o, w) && !can_meet(o, o)) return true;
    }
    return false;
}

/* Was a value taken to be empty? */
static bool held_nothing(const Assumed *a, ptrdiff_t count) {
    for (ptrdiff_t i = 0; i < count; i++)
        if (a[i].content && !a[i].value) return true;
    return false;
}

static bool was_absent(const Assumed *a, ptrdiff_t count) {
    for (ptrdiff_t i = 0; i < count; i++)
        if (a[i].there && !a[i].value) return true;
    return false;
}

/* Follows the turn one way; false when there is no such turn. */
static bool run_turn(Run *r, long long *value) {
    forget(r);
    Rounds q;
    Val v;
    const bool any = rounds_of(r, r->loop, &q);
    r->first = any && q.range && q.from.kind == V_INT ? q.from.n : 0;
    if (any) r->counted = q.range && q.from.kind == V_INT && q.to.kind == V_INT;   /* (there may be none) */
    if (!any || !round_at(r, &q, r->turn, true, &v) || r->left) return false;
    arrsetlen(r->held, 0);
    arrsetlen(r->taken, 0);
    *value = v.kind == V_INT ? v.n : r->turn;
    r->counted = q.range ? q.from.kind == V_INT && q.to.kind == V_INT : q.list.kind == V_VIEW || r->objs[q.list.obj].len >= 0;
    r->turn_count = !r->counted ? -1 : q.range ? (q.to.n > q.from.n ? (q.from.n < 0 && q.to.n > LLONG_MAX + q.from.n ? LLONG_MAX : q.to.n - q.from.n) : 0)
                                   : q.list.kind == V_VIEW ? q.list.count : r->objs[q.list.obj].len;
    enter_turn(r, &q, v);
    r->written = (int)arrlen(r->writes);
    r->round_of = r->loop;
    (void)run_block(r, r->loop->body);
    starts_rest(r);
    r->total += r->steps;
    r->leaves |= r->left;
    r->too_long |= r->left && r->steps > r->steps_max;
    for (ptrdiff_t i = r->written; !r->gave && i < arrlen(r->writes); i++) {
        for (int k = 0; k < r->writes[i].held_count; k++) r->writes[i].held[k].kept = !r->writes[i].held[k].path;
        for (int k = 0; k < r->writes[i].taken_count; k++) r->writes[i].taken[k].kept = !r->writes[i].taken[k].path;
    }
    arrput(r->followed, ((Way){ r->turn, r->written, (int)arrlen(r->writes), !r->left && all_asked(r, r->assumed, (int)arrlen(r->assumed)), held_nothing(r->assumed, arrlen(r->assumed)), was_absent(r->assumed, arrlen(r->assumed)), r->left && (r->tired || r->steps > r->steps_max), r->deep ? keep_assumed(r) : NULL, (int)arrlen(r->assumed) }));
    return true;
}

/* Did `a` assume nothing that `b` did not? */
static bool within(const Write *a, const Write *b) {
    for (int i = 0; i < a->assumed_count; i++) {
        const Assumed *x = &a->assumed[i];
        bool same = false, other = false;
        for (int k = 0; k < b->assumed_count && !same; k++) {
            same = x->key == b->assumed[k].key && x->value == b->assumed[k].value;
            other |= (x->mask & b->assumed[k].mask) != 0;
        }
        /* That `m` has an entry is no matter to who did not ask what is in it,
         * and may be what the other one knows already. */
        if (!same && x->content && x->value)
            same = !other || (x->ask != ASK_YES && settled_by(b->assumed, b->assumed_count, x->of, x->ask, x->n, LLONG_MIN) == 1);
        if (!same) return false;
    }
    return true;
}

/* Is there a number for which all that the two assumed about it is so? Each
 * turn that there is says that the loop has more than that many. */
static bool some_number(const Run *r, const Write *a, const Write *b, uint64_t of) {
    const Write *both[2] = { a, b };
    long long low = is_length(r, of) ? 0 : LLONG_MIN, high = LLONG_MAX;
    for (int w = 0; w < 2; w++) {
        low = more_than(&both[w]->turns, of, low);
        for (int i = 0; i < both[w]->assumed_count; i++) {
            const Assumed *x = &both[w]->assumed[i];
            if (x->ask == ASK_YES || x->of != of || (x->ask == ASK_EQUAL && !x->value)) continue;
            /* (n is neither end of the numbers: assume_of) */
            const long long from = x->ask == ASK_EQUAL ? x->n : x->ask == ASK_LESS ? (x->value ? LLONG_MIN : x->n) : (x->value ? x->n + 1 : LLONG_MIN);
            const long long to = x->ask == ASK_EQUAL ? x->n : x->ask == ASK_LESS ? (x->value ? x->n - 1 : LLONG_MAX) : (x->value ? LLONG_MAX : x->n);
            low = from > low ? from : low;
            high = to < high ? to : high;
        }
    }
    for (bool out = true; out && low <= high;) {
        out = false;
        for (int w = 0; w < 2 && !out; w++)
            for (int i = 0; i < both[w]->assumed_count && !out; i++) {
                const Assumed *x = &both[w]->assumed[i];
                out = x->ask == ASK_EQUAL && x->of == of && !x->value && x->n == low;
            }
        if (out && low++ == high) return false;
    }
    return low <= high;
}

/* Is the question about the number that says how many turns there are? */
static bool says(const Turns *t, const Assumed *x) { return x->ask != ASK_YES && x->of && (t->of == x->of || t->from == x->of); }

/* Is the answer `x` of `a` one that the turn of `b` did not give? `if m.len() >
 * i { val c = m[i] }`: each turn asks something else, about one number, and both
 * can be so (#4164). That holds for the number itself, and what is so much more
 * than it (Val.from): of `n * 2` and `n / 2` it is not told which numbers they can
 * be, nor what they say of `n`. Nor of one that the function made or asked about
 * before the loop (is_given). `apart`: the two can never both be right.
 * `alone`: the other turn asked nothing of the kind. */
static bool is_extra(const Run *r, const Assumed *x, const Write *a, const Write *b, bool *apart, bool *alone) {
    bool number = x->ask != ASK_YES && (says(&a->turns, x) || says(&b->turns, x)), other = false;
    for (int k = 0; k < b->assumed_count; k++) {
        const Assumed *y = &b->assumed[k];
        if (x->key == y->key) {
            *apart |= x->value != y->value;
            return false;
        }
        if (x->ask != ASK_YES && y->ask != ASK_YES && x->of == y->of) number = true;
        else other |= (x->mask & y->mask) != 0;
    }
    const bool open = x->raw && is_open_number(r, x->datum);
    other |= (number && !open) || (!says(&a->turns, x) && (a->turns.mask & x->mask)) || (!says(&b->turns, x) && (b->turns.mask & x->mask));
    if (other || number || (x->content && x->value)) return other;
    *alone |= open;
    return !open;
}

/* Did the turn of `a` ask something about a number that the other one did not?
 * The second reading weighs that. */
static bool asked_else(const Write *a, const Write *b) {
    for (int i = 0; i < a->assumed_count; i++) {
        bool same = !a->assumed[i].raw;
        for (int k = 0; k < b->assumed_count && !same; k++) same = a->assumed[i].key == b->assumed[k].key;
        if (!same) return true;
    }
    return false;
}

/* Is each lock that is held at `a` held at `b` too? */
static bool holds_no_more(const Write *a, const Write *b) {
    for (int i = 0; i < a->held_count; i++) {
        bool held = false;
        for (int k = 0; k < b->held_count && !held; k++) held = same_name(&a->held[i], &b->held[k]) && a->held[i].read == b->held[k].read;
        if (!held) return false;
    }
    return true;
}

/* Does the turn make the write whatever is so of the answers in `extra`? Each
 * way of it on which the other ones are the same must come to the place, with no
 * lock that it does not hold at this write: the last turn that lets go of a lock
 * may go on without it. (`while M.lock().get() != i {}`
 * waits for the other turns to be done, and comes there on every way that is
 * followed. It asks once more in each round, so one of these ways has more answers
 * than are taken both ways.) */
static bool comes_anyway(const Run *r, const Write *w, const Write *other, const bool *extra) {
    if (!r->deep || !all_asked(r, w->assumed, w->assumed_count)) return false;
    ptrdiff_t first = w->way;   /* (the ways of a turn are followed one after the other) */
    while (first > 0 && r->followed[first - 1].turn == w->turn) first--;
    for (ptrdiff_t i = first; i < arrlen(r->followed) && r->followed[i].turn == w->turn; i++) {
        const Way *o = &r->followed[i];
        bool elsewhere = false, comes = false;
        for (int k = 0; k < w->assumed_count && !elsewhere; k++)
            for (int q = 0; !extra[k] && q < o->assumed_count; q++)
                elsewhere |= o->assumed[q].key == w->assumed[k].key && o->assumed[q].value != w->assumed[k].value;
        for (int k = o->first; k < o->end && !elsewhere && !comes; k++)
            comes = strcmp(r->writes[k].path, w->path) == 0 && (w->read || !r->writes[k].read) && all_asked(r, r->writes[k].assumed, r->writes[k].assumed_count) &&
                    holds_no_more(&r->writes[k], w) && can_meet(&r->writes[k], other);
        if (!elsewhere && (!comes || !o->assumed)) return false;
    }
    return true;
}

/* The locks of the write, as can_meet asks about them. */
static uint64_t locks_hash(const Write *w) {
    uint64_t h = hash_u64((uint64_t)w->held_count, (uint64_t)w->taken_count);
    for (int i = 0; i < w->held_count + w->taken_count; i++) {
        const Lock *l = i < w->held_count ? &w->held[i] : &w->taken[i - w->held_count];
        h = hash_u64(l->path ? hash_str(h, l->path) : hash_u64(hash_u64(h, (uint64_t)w->turn), (uint64_t)l->obj), (uint64_t)l->since);
        h = hash_u64(h, (uint64_t)l->reach << 2 | (uint64_t)l->read << 1 | (uint64_t)l->kept);
    }
    return h;
}

/* One write is held against those of all other turns, which mostly have the same
 * locks. */
static bool writes_anyway(Run *r, const Write *w, const Write *other, const bool *extra) {
    const uintptr_t at = (uintptr_t)w, from = (uintptr_t)r->writes;
    if (at < from || at >= from + (size_t)arrlen(r->writes) * sizeof(*w)) return comes_anyway(r, w, other, extra);
    uint64_t bits = 0;
    for (int i = 0; i < w->assumed_count && i < ASSUMED_MAX; i++) bits |= (uint64_t)extra[i] << i;
    const uint64_t key = hash_u64(hash_u64(hash_u64(locks_hash(other), bits), (uint64_t)((at - from) / sizeof(*w))), 1);
    const ptrdiff_t known = hmgeti(r->comes, key);
    if (known >= 0) return r->comes[known].value;
    const bool comes = comes_anyway(r, w, other, extra);
    hmput(r->comes, key, comes);
    return comes;
}

/* Is all that `a` assumed and `b` did not so beside it, or no matter to `a`? */
static bool agrees(Run *r, const Write *a, const Write *b, bool *alone) {
    bool extra[ASSUMED_MAX] = { false }, any = false, apart = false;
    if (a->assumed_count > ASSUMED_MAX) return false;
    for (int i = 0; i < a->assumed_count; i++) any |= extra[i] = is_extra(r, &a->assumed[i], a, b, &apart, alone);
    return !apart && (!any || writes_anyway(r, a, b, extra));
}

/* Does `a` make the write whatever it found under a lock? `M.lock().set(1)` and
 * then `if M.lock().get() == 0 { n += 1 }`: no turn leaves a 0 there, which is not
 * told here, so the write is held against nothing. */
static bool whatever_was_left(Run *r, const Write *a, const Write *b) {
    bool left[ASSUMED_MAX] = { false }, any = false;
    for (int i = 0; i < a->assumed_count; i++) {
        if (!a->assumed[i].own) continue;
        if (i >= ASSUMED_MAX) return false;
        any = left[i] = true;
    }
    return !any || (a->assumed_count <= ASSUMED_MAX && writes_anyway(r, a, b, left));
}

/* Is there a number for each that either of them asked about? `for i in range(n)
 * { if n - 1 <= i { ... } }`: that n is 1 is no answer beside turn 1. */
static bool possible(const Run *r, const Write *a, const Write *b) {
    for (int w = 0; w < 2; w++) {
        const Write *of = w ? b : a;
        for (int i = 0; i < of->assumed_count; i++)
            if (of->assumed[i].ask != ASK_YES && !some_number(r, a, b, of->assumed[i].of)) return false;
        /* (`for i in range(n / 2) { if n < 0 { ... } }`: what the one says of the other is not told) */
        for (int i = 0; r->deep && i < of->assumed_count; i++)
            if ((of->turns.mask & of->assumed[i].mask) && !says(&of->turns, &of->assumed[i])) return false;
    }
    return true;
}

/* ── Numbers for which all of it is so ───────────────────────────────────── */

/* What the program does with a function: whether it calls it once, and what two of
 * its parameters are given. */
typedef struct {
    Run             *r;
    const Iron_Node *of;         /* the function or the method */
    const char      *name;
    int              named, calls, inside;   /* `named`: also where it is no call; `inside`: loops, lambdas and tasks around what is visited */
    int              lambdas;    /* ... of these the lambdas */
    bool             kept;       /* a call is in a lambda */
    bool             repeated;
    const Iron_Node *call;       /* the last one */
    int              first, second;    /* two parameters, ... */
    bool             together;   /* ... that a call gives values with something in common */
    int              depth;
} Callers;

typedef struct { const Iron_Node **decls; int depth; } Sources;   /* stb_ds */

/* The variables that an argument is calculated from. */
static bool sources_visit(Iron_Visitor *v, Iron_Node *n) {
    Sources *s = v->ctx;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    long long k;
    if (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL && d->kind != IRON_NODE_PARAM && d->kind != IRON_NODE_FOR) || constant(n, &k, 0)) return true;
    for (ptrdiff_t i = 0; i < arrlen(s->decls); i++)
        if (s->decls[i] == d) return true;
    arrput(s->decls, d);
    Iron_Node *init = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->init : d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->init
                    : d->kind == IRON_NODE_FOR ? ((const Iron_ForStmt *)d)->iterable : NULL;
    if (init && s->depth++ < 16) iron_ast_walk(init, v);
    return true;
}

static bool has_source(const Sources *s, const Iron_Node *d) {
    for (ptrdiff_t i = 0; i < arrlen(s->decls); i++)
        if (s->decls[i] == d) return true;
    return false;
}

/* `k = n` and `m.push(n)`: what a variable was given later. */
static bool given_visit(Iron_Visitor *v, Iron_Node *n) {
    Sources *s = v->ctx;
    const Iron_AssignStmt *to = n->kind == IRON_NODE_ASSIGN ? (const Iron_AssignStmt *)n : NULL;
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    const Iron_Node *of = without_address(to ? to->target : mc ? mc->object : NULL);
    while (of && (of->kind == IRON_NODE_FIELD_ACCESS || of->kind == IRON_NODE_INDEX))
        of = without_address(of->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)of)->object : ((const Iron_FieldAccess *)of)->object);
    const Iron_Symbol *sym = of && of->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)of)->resolved_sym : NULL;
    if (!sym || !sym->decl_node || sym->decl_node->kind != IRON_NODE_VAR_DECL || !has_source(s, sym->decl_node)) return true;
    Iron_Visitor names = { s, sources_visit, NULL };
    if (to) iron_ast_walk(to->value, &names);
    for (int i = 0; mc && i < mc->arg_count; i++) iron_ast_walk(mc->args[i], &names);
    return true;
}

static void sources_of(const Iron_Node *home, Iron_Node *e, Sources *s) {
    Iron_Visitor names = { s, sources_visit, NULL }, later = { s, given_visit, NULL };
    iron_ast_walk(e, &names);
    for (ptrdiff_t had = -1; home && had != arrlen(s->decls);) {
        had = arrlen(s->decls);
        iron_ast_walk((Iron_Node *)home, &later);
    }
}

typedef struct { const Sources *a, *b; bool a_named, b_named; } BothNamed;

static bool both_visit(Iron_Visitor *v, Iron_Node *n) {
    BothNamed *t = v->ctx;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    if (sym && sym->decl_node) t->a_named |= has_source(t->a, sym->decl_node), t->b_named |= has_source(t->b, sym->decl_node);
    return true;
}

typedef struct { const Sources *a, *b; bool held; } HeldTogether;

/* `if k >= n { work(n, k) }` */
static bool held_visit(Iron_Visitor *v, Iron_Node *n) {
    HeldTogether *h = v->ctx;
    if (n->kind == IRON_NODE_BINARY && !h->held) {
        BothNamed t = { h->a, h->b, false, false };
        Iron_Visitor names = { &t, both_visit, NULL };
        iron_ast_walk(n, &names);
        h->held = t.a_named && t.b_named;
    }
    return !h->held;
}

static bool are_apart(Run *r, const Iron_Node *home, const Iron_Node *a, const Iron_Node *b, int depth);

/* May the two arguments, of a call in `home`, have to do with each other? They may
 * when both were calculated from one variable, or from two that change: these
 * may have changed together. So they may where the function compares the two. */
static bool have_in_common(Run *r, const Iron_Node *home, Iron_Node *a, Iron_Node *b, int depth) {
    Sources x = { NULL, 0 }, y = { NULL, 0 };
    sources_of(home, a, &x);
    sources_of(home, b, &y);
    bool common = false;
    for (ptrdiff_t i = 0; i < arrlen(x.decls) && !common; i++)
        for (ptrdiff_t k = 0; k < arrlen(y.decls) && !common; k++) {
            const Iron_Node *p = x.decls[i], *q = y.decls[k];
            common = p == q || (p->kind == IRON_NODE_VAR_DECL && q->kind == IRON_NODE_VAR_DECL) ||
                     (p->kind == IRON_NODE_PARAM && q->kind == IRON_NODE_PARAM && !are_apart(r, home, p, q, depth + 1));
        }
    if (!common && arrlen(x.decls) && arrlen(y.decls) && home) {
        HeldTogether h = { &x, &y, false };
        Iron_Visitor v = { &h, held_visit, NULL };
        iron_ast_walk((Iron_Node *)home, &v);
        common = h.held;
    }
    arrfree(x.decls);
    arrfree(y.decls);
    return common;
}

static bool runs_again(const Iron_Node *n) { return is_loop(n) || n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN; }

/* The declaration that has the node. */
static const Iron_Node *home_of(const Run *r, const Iron_Node *n) {
    const Iron_Span at = n->span;
    for (int i = 0; r->program && i < r->program->decl_count; i++) {
        const Iron_Node *d = r->program->decls[i];
        if (d && d->span.filename == at.filename && d->span.line <= at.line && d->span.end_line >= at.line &&
            (d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL)) return d;
    }
    return NULL;
}

static bool callers_visit(Iron_Visitor *v, Iron_Node *n) {
    Callers *c = v->ctx;
    c->inside += runs_again(n);
    c->lambdas += n->kind == IRON_NODE_LAMBDA;
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Ident *id = (const Iron_Ident *)n;
        c->named += id->resolved_sym ? id->resolved_sym->decl_node == c->of : strcmp(id->name, c->name) == 0;
    }
    const Iron_MethodCallExpr *mc = n->kind == IRON_NODE_METHOD_CALL ? (const Iron_MethodCallExpr *)n : NULL;
    const bool method = c->of->kind == IRON_NODE_METHOD_DECL;
    const Iron_Node *to = mc || n->kind == IRON_NODE_CALL ? iron_borrow_call_target(c->r->table, n) : NULL;
    /* (one through an interface may be of this method) */
    if (method && mc && mc->method && strcmp(mc->method, c->name) == 0 && (!to || to == c->of || to->kind != IRON_NODE_METHOD_DECL)) c->named++;
    if (to != c->of) return true;
    c->calls++;
    c->call = n;
    c->repeated |= c->inside > 0;
    c->kept |= c->lambdas > 0;
    if (c->first < 0 || c->second < 0) return true;
    const Iron_CallExpr *call = mc ? NULL : (const Iron_CallExpr *)n;
    const int count = mc ? mc->arg_count : call->arg_count;
    Iron_Node **args = mc ? mc->args : call->args;
    c->together |= (mc && mc->receiver_is_arg) || c->first >= count || c->second >= count || c->depth > 8 ||
                   have_in_common(c->r, home_of(c->r, n), args[c->first], args[c->second], c->depth);
    return true;
}

static void callers_after(Iron_Visitor *v, Iron_Node *n) {
    ((Callers *)v->ctx)->inside -= runs_again(n);
    ((Callers *)v->ctx)->lambdas -= n->kind == IRON_NODE_LAMBDA;
}

static void look_for_calls(const Run *r, Callers *c) {
    Iron_Visitor v = { c, callers_visit, callers_after };
    for (int i = 0; i < r->program->decl_count; i++)
        if (r->program->decls[i]) iron_ast_walk(r->program->decls[i], &v);
}

enum { MANY_TIMES = 1000 };

/* Does the program run the method where it does not say so? `==` calls `eq`, and a
 * value that ends its `drop` block. */
static bool called_by_itself(const Iron_Node *of, const char *name) {
    static const char *const names[] = { "init", "drop", "copy", "eq", "equals", "hash", "compare", "less", "to_string", "next", "iter", "get", "set" };
    const Iron_MethodDecl *m = of->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)of : NULL;
    if (m && (m->is_init || m->is_drop || m->is_copy)) return true;
    for (size_t i = 0; m && i < sizeof(names) / sizeof(*names); i++)
        if (strcmp(name, names[i]) == 0) return true;
    return false;
}

typedef struct { const Iron_ForStmt *loop; int in; bool inside; } InClosure;

static bool closure_visit(Iron_Visitor *v, Iron_Node *n) {
    InClosure *c = v->ctx;
    c->inside |= n == (const Iron_Node *)c->loop && c->in > 0;
    c->in += n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN;
    return true;
}

static void closure_after(Iron_Visitor *v, Iron_Node *n) { ((InClosure *)v->ctx)->in -= n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN; }

/* Is the loop in a lambda or a task of the function? How often that runs, and with
 * what, is not said by who calls the function. */
static bool in_closure(const Run *r, const Iron_Node *home) {
    InClosure c = { .loop = r->loop };
    Iron_Visitor v = { &c, closure_visit, closure_after };
    iron_ast_walk((Iron_Node *)home, &v);
    return c.inside;
}
typedef struct { const Iron_Node *of; int times; } Times;   /* stb_ds */

/* How often the program runs the function at the most. One that nothing calls is
 * never run. */
static int times_run(Run *r, const Iron_Node *of, Times **known, int depth) {
    const char *name = of->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)of)->method_name : ((const Iron_FuncDecl *)of)->name;
    if (!name || depth > 16 || called_by_itself(of, name)) {
        r->by_global = true;   /* (it is not looked up who does) */
        return MANY_TIMES;
    }
    for (ptrdiff_t i = 0; i < arrlen(*known); i++)
        if ((*known)[i].of == of) return (*known)[i].times;
    const ptrdiff_t at = arrlen(*known);
    arrput(*known, ((Times){ of, MANY_TIMES }));   /* (one that calls itself) */
    int times = of->kind == IRON_NODE_FUNC_DECL && strcmp(name, "main") == 0;
    for (int i = 0; i < r->program->decl_count; i++) {
        Iron_Node *d = r->program->decls[i];
        if (!d) continue;
        Callers c = { .r = r, .of = of, .name = name, .first = -1, .second = -1 };
        Iron_Visitor v = { &c, callers_visit, callers_after };
        iron_ast_walk(d, &v);
        if (!c.named && !c.calls) continue;
        const bool plain = d->kind == IRON_NODE_FUNC_DECL || d->kind == IRON_NODE_METHOD_DECL;
        r->by_global |= !plain;
        r->by_value |= c.named != c.calls || c.kept;
        const int around = plain && d != of ? times_run(r, d, known, depth + 1) : MANY_TIMES;
        if (around == 0) continue;
        times = c.named != c.calls || c.repeated || around >= MANY_TIMES || c.calls >= MANY_TIMES || times >= MANY_TIMES ? MANY_TIMES : times + c.calls * around;
    }
    if (times > MANY_TIMES) times = MANY_TIMES;
    (*known)[at].times = times;
    return times;
}

/* How often it comes to the loop at the most. When that is once, what `main` left
 * there is all that the turns ever find. */
static int times_come(Run *r) {
    if (r->reached_once >= 0) return r->reached_once;
    r->reached_once = MANY_TIMES;
    const Iron_Node *home = home_of(r, (const Iron_Node *)r->loop);
    BeforeLoop b = { .loop = r->loop };
    Iron_Visitor v = { &b, find_loop_visit, find_loop_after };
    if (home) iron_ast_walk((Iron_Node *)home, &v);
    r->around = b.around != NULL;
    if (!b.found) return MANY_TIMES;
    Times *known = NULL;
    const int times = times_run(r, home, &known, 0);
    for (ptrdiff_t i = 0; i < arrlen(known); i++) arrput(r->leading, known[i].of);
    arrfree(known);
    if (in_closure(r, home)) r->by_value = true;
    else if (!b.around) r->reached_once = times;
    return r->reached_once;
}

static bool comes_once(Run *r) { return times_come(r) == 1; }

static int parameter_of(const Iron_Node *home, const Iron_Node *decl) {
    const bool method = home->kind == IRON_NODE_METHOD_DECL;
    Iron_Node **params = method ? ((const Iron_MethodDecl *)home)->params : ((const Iron_FuncDecl *)home)->params;
    const int count = method ? ((const Iron_MethodDecl *)home)->param_count : ((const Iron_FuncDecl *)home)->param_count;
    const int first = method ? iron_method_recv_count((const Iron_MethodDecl *)home) : 0;
    for (int i = first; i < count; i++)
        if (params[i] == decl) return i - first;
    return -1;
}

/* May the callers of `home` give any two values for the two parameters? `work(m,
 * m.len())` and `work(f, not f)` do not. */
static bool are_apart(Run *r, const Iron_Node *home, const Iron_Node *a, const Iron_Node *b, int depth) {
    const uint64_t key = hash_u64((uint64_t)(uintptr_t)a, (uint64_t)(uintptr_t)b);
    const ptrdiff_t known = hmgeti(r->apart_of, key);
    if (known >= 0) return r->apart_of[known].value;
    hmput(r->apart_of, key, false);
    if (!home || depth > 8) return false;
    Callers c = { .r = r, .of = home, .first = parameter_of(home, a), .second = parameter_of(home, b), .depth = depth };
    c.name = home->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)home)->method_name : ((const Iron_FuncDecl *)home)->name;
    if (c.first < 0 || c.second < 0 || !c.name) return false;
    look_for_calls(r, &c);
    const bool apart = !c.together && c.named == c.calls;   /* (else the function is a value, and who calls it is not looked up) */
    hmput(r->apart_of, key, apart);
    return apart;
}

/* May what lies at the two places of one parameter be any two values? It may for
 * two elements of a list. Two fields of one object may have been made of one
 * number. */
static bool lie_apart(const Iron_TurnTerm *a, const Iron_TurnTerm *b) {
    const char *p = a->path, *q = b->path;
    size_t n = 0, at = 0;
    for (; p[n] && p[n] == q[n]; n++)
        if (p[n] == '[') at = n + 1;
        else if (p[n] == ']') at = 0;
    if ((!p[n] && q[n] == '[' && a->part == IRON_PART_LENGTH) || (!q[n] && p[n] == '[' && b->part == IRON_PART_LENGTH)) return true;
    return at > 0 && p[n] && q[n];
}

typedef struct {
    Run        *r;
    const char *name;
    const Iron_Node **vals;   /* stb_ds: those that are calculated from it */
    bool        named;
    bool        before;       /* only what is before the loop */
} MoreThanSums;

static bool names_visit(Iron_Visitor *v, Iron_Node *n) {
    MoreThanSums *m = v->ctx;
    if (n->kind == IRON_NODE_IDENT && strcmp(((const Iron_Ident *)n)->name, m->name) == 0) m->named = true;
    return !m->named;
}

static bool shows(const Iron_Node *e) {
    if (e->kind == IRON_NODE_IDENT || e->kind == IRON_NODE_STRING_LIT || e->kind == IRON_NODE_INT_LIT) return true;
    const Iron_InterpString *s = e->kind == IRON_NODE_INTERP_STRING ? (const Iron_InterpString *)e : NULL;
    for (int i = 0; s && i < s->part_count; i++)
        if (!s->parts[i] || !shows(s->parts[i])) return false;
    return s != NULL;
}

static bool more_visit(Iron_Visitor *v, Iron_Node *n) {
    MoreThanSums *m = v->ctx;
    const Iron_Span at = m->r->loop->span;
    if (n == (const Iron_Node *)m->r->loop || m->named) return false;
    if (m->before && !is_loop(n) && n->kind != IRON_NODE_BLOCK && (n->span.line > at.line || (n->span.line == at.line && n->span.col >= at.col))) return true;
    if (n->kind == IRON_NODE_VAL_DECL && calculated_from(m->r, ((const Iron_ValDecl *)n)->init, false, 0)) {
        MoreThanSums in = { .r = m->r, .name = m->name };
        Iron_Visitor names = { &in, names_visit, NULL };
        iron_ast_walk(((const Iron_ValDecl *)n)->init, &names);
        if (in.named) arrput(m->vals, n);
        return false;
    }
    /* `println("{most}")` */
    const Iron_CallExpr *c = n->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)n : NULL;
    const Iron_Ident *to = c && c->callee && c->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)c->callee : NULL;
    if (to && (strcmp(to->name, "println") == 0 || strcmp(to->name, "print") == 0) && !iron_borrow_call_target(m->r->table, n) && c->arg_count == 1 && shows(c->args[0])) return false;
    if (n->kind == IRON_NODE_IDENT && strcmp(((const Iron_Ident *)n)->name, m->name) == 0) m->named = true;
    return !m->named;
}

/* Is the name, before the loop and in the loops around it, only calculated with? */
static bool only_calculated(Run *r, const Iron_Node *home, const Iron_Node *around, const char *name, int depth) {
    if (depth > 8) return false;
    MoreThanSums m = { .r = r, .name = name, .before = true };
    Iron_Visitor v = { &m, more_visit, NULL };
    iron_ast_walk((Iron_Node *)home, &v);
    m.before = false;
    if (around && !m.named) iron_ast_walk((Iron_Node *)around, &v);
    bool only = !m.named;
    for (ptrdiff_t i = 0; only && i < arrlen(m.vals); i++) only = only_calculated(r, home, around, ((const Iron_ValDecl *)m.vals[i])->name, depth + 1);
    arrfree(m.vals);
    return only;
}

/* `val m = load()`: a list or a map that another function filled. (Of a number,
 * `val n = limit()`, it may well be one that is always the same.) */
static bool is_filled(const Run *r, const Iron_Node *d) {
    const Iron_ValDecl *v = d->kind == IRON_NODE_VAL_DECL && !is_global(d) ? (const Iron_ValDecl *)d : NULL;
    if (!v || v->binding_count || !v->init || v->init->kind != IRON_NODE_CALL) return false;
    const Iron_Node *to = iron_borrow_call_target(r->table, v->init);
    const Iron_Type *t = type_of(v->init);
    return to && to->kind == IRON_NODE_FUNC_DECL && t && ((t->kind == IRON_TYPE_ARRAY && t->array.size < 0) || is_table(t));
}

/* May any value be there? It may for a parameter that the function names before
 * the loop for nothing but to calculate other numbers from it, whose names it does
 * no more with, and for what is in a list that another function filled. (is_given
 * is for what is not calculated at all.) */
static bool any_may_be_given(Run *r, const Iron_Node *d) {
    const bool filled = d && is_filled(r, d);
    if (!d || (!filled && (d->kind != IRON_NODE_PARAM || ((const Iron_Param *)d)->is_var))) return false;
    const char *name = filled ? ((const Iron_ValDecl *)d)->name : ((const Iron_Param *)d)->name;
    if (!name) return false;
    for (ptrdiff_t i = 0; i < arrlen(r->calculated); i++)
        if (r->calculated[i].decl == d) return !r->calculated[i].changes;
    const Iron_Node *home = home_of(r, (const Iron_Node *)r->loop);
    BeforeLoop b = { .loop = r->loop };
    Iron_Visitor v = { &b, find_loop_visit, find_loop_after };
    if (home) iron_ast_walk((Iron_Node *)home, &v);
    const bool any = b.found && only_calculated(r, home, b.around, name, 0);
    arrput(r->calculated, ((Used){ .decl = d, .name = name, .changes = !any }));
    return any;
}

typedef struct { const Run *r; const Iron_Node *home; int which, depth; bool called, free; } GivenFree;

static bool given_outside(const Run *r, const Iron_Node *home, const Iron_Node *d, int depth);

static bool is_constant(const Iron_Node *e) { return e && (e->kind == IRON_NODE_FLOAT_LIT || e->kind == IRON_NODE_INT_LIT); }

/* `args[0]`, what the library finds outside the program, or a number that is written in that. */
static bool comes_from_outside(const Run *r, const Iron_Node *e, int depth) {
    e = without_address(e);
    if (!e || depth > 4) return false;
    if (e->kind == IRON_NODE_INDEX) return comes_from_outside(r, ((const Iron_IndexExpr *)e)->object, depth + 1);
    const Iron_Node *to = e->kind == IRON_NODE_METHOD_CALL ? iron_borrow_call_target(r->table, e) : NULL;
    bool same;
    if (to && looks_outside(e, to, &same)) return true;
    if (e->kind == IRON_NODE_METHOD_CALL && (strncmp(((const Iron_MethodCallExpr *)e)->method, "to_", 3) == 0 || strcmp(((const Iron_MethodCallExpr *)e)->method, "split") == 0) && is_string(type_of(((const Iron_MethodCallExpr *)e)->object)))
        return comes_from_outside(r, ((const Iron_MethodCallExpr *)e)->object, depth + 1);   /* (`.to_float_or(1.0)`, `.to_int()`) */
    if (to) return false;
    if (e->kind == IRON_NODE_BINARY && iron_type_is_float(bare(type_of(e)))) {
        const Iron_BinaryExpr *sum = (const Iron_BinaryExpr *)e;
        return (is_constant(sum->right) && comes_from_outside(r, sum->left, depth + 1)) || (is_constant(sum->left) && comes_from_outside(r, sum->right, depth + 1));
    }
    if (e->kind == IRON_NODE_ARRAY_LIT) {
        const Iron_ArrayLit *list = (const Iron_ArrayLit *)e;
        bool all = list->element_count > 0;
        for (int i = 0; i < list->element_count && all; i++) all = comes_from_outside(r, list->elements[i], depth + 1);
        return all;
    }
    const Iron_Symbol *sym = e->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)e)->resolved_sym : NULL;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d) return false;
    if (d->kind == IRON_NODE_PARAM) return given_outside(r, home_of(r, d), d, depth + 1);
    if (d->kind == IRON_NODE_FOR) return comes_from_outside(r, ((const Iron_ForStmt *)d)->iterable, depth + 1);   /* (`for a in args`) */
    return d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->binding_count && comes_from_outside(r, ((const Iron_ValDecl *)d)->init, depth + 1);
}

static bool given_outside_visit(Iron_Visitor *v, Iron_Node *n) {
    GivenFree *g = v->ctx;
    if ((n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL) || iron_borrow_call_target(g->r->table, n) != g->home) return !g->free;
    const int count = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->arg_count : ((const Iron_MethodCallExpr *)n)->arg_count;
    Iron_Node *const *args = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->args : ((const Iron_MethodCallExpr *)n)->args;
    g->called = true;
    g->free |= g->which < count && comes_from_outside(g->r, args[g->which], g->depth);
    return !g->free;
}

/* Does a call give the parameter `d` of `home` something from outside? It may be given anything
 * where nothing in the program calls it, as `main`. */
static bool given_outside(const Run *r, const Iron_Node *home, const Iron_Node *d, int depth) {
    GivenFree g = { .r = r, .home = home, .which = -1, .depth = depth };
    if (!home || depth > 4) return false;
    Iron_Node *const *params = home->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)home)->params : home->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)home)->params : NULL;
    const int count = home->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)home)->param_count : home->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)home)->param_count : 0;
    for (int i = 0; i < count; i++)
        if (params[i] == d) g.which = i;
    Iron_Visitor v = { &g, given_outside_visit, NULL };
    for (int i = 0; g.which >= 0 && !g.free && i < r->program->decl_count; i++)
        if (r->program->decls[i] && !iron_borrow_decl_is_foreign(r->program->decls[i])) iron_ast_walk(r->program->decls[i], &v);
    return g.free || !g.called;
}

/* May a String or a Float of which more is asked than whether it is another one be any? It may
 * where a caller gives something that it does not calculate. */
static bool given_free(Run *r, const Iron_Node *d) {
    const Iron_Node *home = home_of(r, (const Iron_Node *)r->loop);
    if (!d || d->kind != IRON_NODE_PARAM || !home || !r->program || !iron_borrow_whole_program(r->program)) return true;
    for (ptrdiff_t i = 0; i < arrlen(r->free_params); i++)
        if (r->free_params[i].decl == d) return !r->free_params[i].changes;
    const bool is = given_outside(r, home, d, 0);
    arrput(r->free_params, ((Used){ .decl = d, .changes = !is }));
    return is;
}

/* The value at the way `path` from `v`, among the objects that `main` left. */
static bool value_at(const Start *s, Val v, const char *path, int depth, Val *out) {
    while (*path == '#' && (!path[1] || strchr(".[#", path[1]))) path++;   /* (a mark: shared_at) */
    if (!*path) {
        *out = v;
        return true;
    }
    if ((v.kind != V_REF && v.kind != V_OBJ) || v.weak || depth > 16) return false;
    for (int obj = v.obj, k = 0; obj >= 0 && obj < arrlen(s->objs) && k < 8; obj = s->objs[obj].base, k++) {
        const Obj *o = &s->objs[obj];
        if (o->lost || o->jumbled || o->ended) return false;
        for (ptrdiff_t i = 0; i < arrlen(o->slots); i++) {
            const char *name = o->slots[i].name, *p = path;
            if (*name != '[' && *name != '#' && *p++ != '.') continue;
            const size_t n = strlen(name);
            if (n && strncmp(p, name, n) == 0 && (!p[n] || p[n] == '.' || p[n] == '[' || p[n] == '#')) return value_at(s, o->slots[i].v, p + n, depth + 1, out);
        }
        const char *end = *path == '[' ? strchr(path, ']') : NULL;
        if (o->many && end && !end[1] && path[1] >= '0' && path[1] <= '9') {
            const long long at = strtoll(path + 1, NULL, 10);
            if (at >= o->many_count || !o->many[at].known) return false;
            *out = number(o->many[at].n);
            return true;
        }
    }
    return false;
}

/* What `main` left at the place: is it known? */
static bool left_by_main(Run *r, const Iron_TurnTerm *t, Iron_TurnPinned *is) {
    long long *n = &is->n;
    const Start *s = &r->was;
    if (!s->known || !t->decl || !t->path || strncmp(t->path, "outer ", 6) != 0) return false;
    for (int env = s->env, k = 0; env >= 0 && k < 16; k++) {
        const Env *e = NULL;
        for (ptrdiff_t i = 0; i < arrlen(s->envs) && !e; i++)
            if (s->envs[i].id == env) e = &s->envs[i];
        if (!e) return false;
        env = e->below;
        for (ptrdiff_t i = arrlen(e->bindings) - 1; i >= 0; i--) {
            const Binding *b = &e->bindings[i];
            const size_t length = b->name ? strlen(b->name) : 0;
            if (b->decl != t->decl || !length || strncmp(t->path + 6, b->name, length) != 0) continue;
            Val v;
            if (b->is_place || !value_at(s, b->v, t->path + 6 + length, 0, &v)) return false;
            if (t->part == IRON_PART_THERE) *n = v.kind != V_NULL;
            else if (t->part == IRON_PART_LENGTH || t->part == IRON_PART_VARIANT) {
                if ((v.kind != V_OBJ && v.kind != V_REF) || s->objs[v.obj].lost) return false;
                const Obj *o = &s->objs[v.obj];
                if (t->part == IRON_PART_LENGTH ? !o->list || o->len < 0 : !o->variant) return false;
                *n = t->part == IRON_PART_LENGTH ? o->len : (long long)((hash_str(34, o->variant) | 1) >> 2);
            } else if (v.kind == V_INT || v.kind == V_BOOL) *n = v.n;
            else if (v.kind == V_UNKNOWN && v.literal && !v.real) *n = (long long)(v.key >> 2), is->text = ascii_of(r, v);
            else if (v.kind == V_UNKNOWN && v.real && !v.rough) *n = iron_turn_number_of(real_of(v));
            else return false;
            return !(t->part == IRON_PART_THERE && (v.kind == V_UNKNOWN || v.may_be_null));
        }
    }
    return false;
}

typedef struct {
    Iron_TurnClaim   claims[2 * ASSUMED_MAX + 8];
    int              count;
    uint64_t        *places;    /* stb_ds */
    uint64_t         mask;      /* of what the claims are about */
    bool             all;       /* nothing is left out that has to do with that */
} Claims;

static void claim(Claims *c, uint64_t of, int op, long long n, bool value, bool turns) {
    if (c->count == (int)(sizeof(c->claims) / sizeof(*c->claims))) {
        c->all = false;
        return;
    }
    for (int i = 0; i < c->count; i++) {
        Iron_TurnClaim *was = &c->claims[i];
        if (was->of != of || was->op != op || was->value != value || was->turns != turns) continue;
        if (was->n == n) return;
        if (op != IRON_TOK_GREATER && op != IRON_TOK_LESS) continue;
        /* (each turn says that there are more than its own number, and so does each round before the loop) */
        if ((op == IRON_TOK_GREATER) == value) was->n = n > was->n ? n : was->n;
        else was->n = n < was->n ? n : was->n;
        return;
    }
    c->claims[c->count++] = (Iron_TurnClaim){ .of = of, .op = op, .n = n, .value = value, .turns = turns };
}

/* Is it told what the answer is about? */
static bool claim_answer(Run *r, Claims *c, const Assumed *x) {
    if (x->order) return true;
    const uint64_t of = x->ask == ASK_YES ? x->key : x->of;
    if (!iron_turn_term_places(r->terms, of, &c->places)) return false;
    claim(c, of, x->ask == ASK_EQUAL ? IRON_TOK_EQUALS : x->ask == ASK_LESS ? IRON_TOK_LESS : x->ask == ASK_MORE ? IRON_TOK_GREATER : IRON_TOK_EOF, x->n, x->value, false);
    c->mask |= x->mask;
    return true;
}

/* All that is so when the two turns are there and make their writes. `extra`:
 * the answers of each that are not told of, and that the other one did not give. */
static void claims_of(Run *r, const Write *a, const Write *b, Claims *c, bool extra[2][ASSUMED_MAX]) {
    const Write *both[2] = { a, b };
    bool out[2][ASSUMED_MAX] = { { false } };
    c->all = true;
    for (int w = 0; w < 2; w++) {
        for (int i = 0; i < both[w]->assumed_count; i++) out[w][i] = !claim_answer(r, c, &both[w]->assumed[i]);
        const Turns *t = &both[w]->turns;
        if (t->of && iron_turn_term_places(r->terms, t->of, &c->places)) claim(c, t->of, IRON_TOK_GREATER, t->over, true, true);
        else if (t->from && iron_turn_term_places(r->terms, t->from, &c->places)) claim(c, t->from, IRON_TOK_GREATER, t->from_over, true, true);
        else if (t->mask) c->all = false;
    }
    /* (what `most` was calculated from is another place, of which a question that is not told may be) */
    for (ptrdiff_t i = 0; i < arrlen(c->places); i++) {
        const Iron_TurnTerm t = hmget(r->terms, c->places[i]);
        c->mask |= t.part == IRON_PART_THERE ? bit_of(key_of_place(t.path)) : bit_of(c->places[i]);
    }
    for (int w = 0; w < 2; w++)
        for (int i = 0; i < both[w]->assumed_count; i++) {
            const Assumed *x = &both[w]->assumed[i];
            if (!out[w][i]) continue;
            c->all &= !(x->mask & c->mask);
            bool same = false;
            for (int k = 0; k < both[!w]->assumed_count; k++) {
                const Assumed *y = &both[!w]->assumed[k];
                same |= x->key == y->key && x->value == y->value;
                c->all &= x->key != y->key || x->value == y->value;
                c->all &= x->key == y->key || !(x->mask & y->mask) || (x->content && x->value) || (y->content && y->value);
            }
            extra[w][i] = !same && !(x->content && x->value);
        }
}

/* Is the value calculated by a function of the library? */
static bool has_call(const Run *r, uint64_t of, int depth) {
    const ptrdiff_t at = hmgeti(((Run *)r)->terms, of);
    if (at < 0 || depth > 16) return at >= 0;
    const Iron_TurnTerm t = r->terms[at].value;
    return t.kind == IRON_TERM_CALL || (t.kind == IRON_TERM_SUM && (has_call(r, t.a, depth + 1) || has_call(r, t.b, depth + 1)));
}

/* Is it a Float, or a String that a function of the library is given? */
static bool asks_more_of(const Run *r, const Claims *c, uint64_t place, const Iron_TurnTerm *t) {
    bool more = t->kind == IRON_TERM_REAL;
    for (int i = 0; i < c->count && !more && t->kind == IRON_TERM_WORD; i++) {
        uint64_t *in = NULL;
        if (has_call(r, c->claims[i].of, 0) && iron_turn_term_places(r->terms, c->claims[i].of, &in))
            for (ptrdiff_t k = 0; k < arrlen(in); k++) more |= in[k] == place;
        arrfree(in);
    }
    return more;
}

static bool is_clock(const char *name) { return name && (strcmp(name, "now_ms") == 0 || strcmp(name, "now_ns") == 0 || strcmp(name, "unix_ms") == 0); }

static const Iron_TurnPinned *pinned_at(const Iron_TurnPinned *pinned, uint64_t place) {
    for (ptrdiff_t i = 0; i < arrlen(pinned); i++)
        if (pinned[i].key == place) return &pinned[i];
    return NULL;
}

/* Puts the places that `of` is about and that are readings of something into `all`; of a clock only when
 * more than `t % 9` is asked of it, which is some number whatever others are. False: what a turn
 * reads of a clock is held against something of which it is not told whether it is such a reading. */
static bool readings_in(Run *r, uint64_t of, const Iron_TurnPinned *pinned, uint64_t **all, int depth) {
    uint64_t *in = NULL;
    bool clock = false, other = false, told = true;
    if (!iron_turn_term_places(r->terms, of, &in)) arrsetlen(in, 0);
    for (ptrdiff_t k = 0; k < arrlen(in); k++) {
        const Iron_TurnTerm t = hmget(r->terms, in[k]);
        const Iron_TurnPinned *p = pinned_at(pinned, in[k]);
        if (p && p->as && depth < 4) told &= readings_in(r, p->as, pinned, all, depth + 1);
        if (p) continue;
        const bool reading = t.path && (t.part == IRON_PART_OUTSIDE || t.part == IRON_PART_ANY);
        if (!reading) {   /* (without a `main`, who calls the function may give it any number) */
            other |= t.part != IRON_PART_OUTSIDE && t.part != IRON_PART_ANY && main_of(r);
            continue;
        }
        if (is_clock(t.path) && iron_turn_term_only_rest(r->terms, of, in[k])) continue;
        clock |= t.part == IRON_PART_OUTSIDE && is_clock(t.path);
        bool had = false;
        for (ptrdiff_t q = 0; q < arrlen(*all); q++) had |= (*all)[q] == in[k];
        if (!had) arrput(*all, in[k]);
    }
    arrfree(in);
    return told && !(clock && other);
}

typedef struct { uint64_t key; bool is; } OneOf;

/* It is all so for values that do as they like. Is it, for readings of one thing? A turn finds a clock
 * no lower than it did before, and than `main` did. Where there is a directory there is a file of
 * that name, and `env_or` gives something else only for a variable that is there. */
static Iron_ClaimsMeet as_related(Run *r, const Claims *claims, const Iron_TurnPinned *pinned, long long *tries) {
    Claims c = *claims;   /* (with its places, which stay those of `claims`) */
    uint64_t *all = NULL;    /* stb_ds */
    bool told = true, more = false;
    for (int i = 0; i < claims->count; i++) told &= readings_in(r, claims->claims[i].of, pinned, &all, 0);
    OneOf *either = NULL;   /* stb_ds: of each two one is so */
    for (ptrdiff_t i = 0; i < arrlen(all); i++)
        for (ptrdiff_t k = 0; k < i; k++) {
            uint64_t x = all[k], y = all[i];
            Iron_TurnTerm a = hmget(r->terms, x), b = hmget(r->terms, y);
            const bool early = a.part == IRON_PART_ANY, late = b.part == IRON_PART_ANY;   /* (`main` read it) */
            if (is_clock(a.path) && is_clock(b.path)) {
                /* (two that `main` read of one are put in their order on its way: in_their_order) */
                const bool one = strcmp(a.path, b.path) == 0;
                if ((early && late && one) || strcmp(a.path, "unix_ms") == 0 || strcmp(b.path, "unix_ms") == 0) continue;
                if (!early && !late && a.n != b.n && a.n != ANY_READING && b.n != ANY_READING) continue;
                told &= early || late || (a.n == b.n && a.n != ANY_READING);
                const bool turned = early && late ? a.n > b.n : late || (!early && a.c > b.c);
                uint64_t first = turned ? y : x;
                const uint64_t second = turned ? x : y;
                if (!one) {   /* (`now_ms` and `now_ns` read the same one: a million of these are one of those) */
                    const int op = strcmp(turned ? b.path : a.path, "now_ms") == 0 ? IRON_TOK_STAR : IRON_TOK_SLASH;
                    const uint64_t many = term_number(r, 1000000), as = name_of(100 + (uint64_t)op, first, many);
                    term_sum(r, as, op, first, many, a.type);
                    first = as;
                }
                const uint64_t key = name_of(100 + IRON_TOK_LESS, second, first);
                term_sum(r, key, IRON_TOK_LESS, second, first, NULL);
                claim(&c, key, IRON_TOK_EOF, 0, false, false);
                more = true;
                continue;
            }
            if (early || late || a.n != b.n) continue;
            if (strcmp(a.path, "file_exists") == 0 || strcmp(a.path, "env_or") == 0) {
                const Iron_TurnTerm t = a;
                const uint64_t z = x;
                a = b, b = t, x = y, y = z;
            }
            if (strcmp(a.path, "is_dir") == 0 && strcmp(b.path, "file_exists") == 0) {
                arrput(either, ((OneOf){ x, false }));
                arrput(either, ((OneOf){ y, true }));
            } else if (strcmp(a.path, "has_env") == 0 && strcmp(b.path, "env_or") == 0) {
                const uint64_t key = name_of(100 + IRON_TOK_EQUALS, y, b.c);
                told &= b.c != 0;
                term_sum(r, key, IRON_TOK_EQUALS, y, b.c, NULL);
                arrput(either, ((OneOf){ x, true }));
                arrput(either, ((OneOf){ key, true }));
            }
        }
    arrfree(all);
    Iron_ClaimsMeet is = more ? iron_turn_claims_meet(r->terms, c.claims, c.count, pinned, (int)arrlen(pinned), tries) : IRON_CLAIMS_MEET;
    for (ptrdiff_t i = 0; i + 1 < arrlen(either) && is == IRON_CLAIMS_MEET && told; i += 2) {
        const Claims before = c;
        claim(&c, either[i].key, IRON_TOK_EOF, 0, either[i].is, false);
        is = iron_turn_claims_meet(r->terms, c.claims, c.count, pinned, (int)arrlen(pinned), tries);
        if (is == IRON_CLAIMS_MEET) continue;
        const bool never = is == IRON_CLAIMS_NEVER && i == 0;   /* (after others the one that was taken there may have been the wrong one) */
        c = before;
        claim(&c, either[i + 1].key, IRON_TOK_EOF, 0, either[i + 1].is, false);
        is = iron_turn_claims_meet(r->terms, c.claims, c.count, pinned, (int)arrlen(pinned), tries);
        if (is == IRON_CLAIMS_NEVER && !never) is = IRON_CLAIMS_NOT_TOLD;
    }
    arrfree(either);
    return is == IRON_CLAIMS_MEET && (!told || (claims->all && !c.all)) ? IRON_CLAIMS_NOT_TOLD : is;
}

/* The same answers are weighed again for each two turns and each order of them. */
static Iron_ClaimsMeet meeting(Run *r, const Claims *c, const Iron_TurnPinned *pinned, long long *tries) {
    uint64_t h = hash_u64(0x6d656574, (uint64_t)arrlen(pinned));
    for (int i = 0; i < c->count; i++)
        h = hash_u64(hash_u64(hash_u64(h, c->claims[i].of), (uint64_t)c->claims[i].n), (uint64_t)c->claims[i].op * 4 + c->claims[i].turns * 2u + c->claims[i].value);
    for (ptrdiff_t i = 0; i < arrlen(pinned); i++) h = hash_u64(hash_u64(hash_u64(h, pinned[i].key), (uint64_t)pinned[i].n), pinned[i].as);
    const ptrdiff_t at = hmgeti(r->tried_before, h);
    if (at >= 0) return (Iron_ClaimsMeet)r->tried_before[at].value;
    Iron_ClaimsMeet is = iron_turn_claims_meet(r->terms, c->claims, c->count, pinned, (int)arrlen(pinned), tries);
    if (is == IRON_CLAIMS_MEET) is = as_related(r, c, pinned, tries);
    if (*tries > 0) hmput(r->tried_before, h, (int)is);
    return is;
}

/* The number of claims has to be small enough for them. */
static bool few_enough(const Write *a, const Write *b) { return a->assumed_count <= ASSUMED_MAX && b->assumed_count <= ASSUMED_MAX; }

/* Is it proved that no number, length or flag makes all of it so? `val last = n -
 * 1`, `for i in range(last) { if n == 2 { ... } }`: there is no second turn then. */
static bool never_so(Run *r, const Write *a, const Write *b) {
    Claims c = { .count = 0 };
    bool extra[2][ASSUMED_MAX] = { { false } };
    if (!few_enough(a, b)) return false;
    claims_of(r, a, b, &c, extra);
    const bool never = c.count && meeting(r, &c, NULL, &r->tries) == IRON_CLAIMS_NEVER;
    arrfree(c.places);
    return never;
}

/* Which of the two asked about the place: a bit for each. */
static unsigned asked_by(const Run *r, const Write *a, const Write *b, uint64_t place) {
    unsigned by = 0;
    for (int w = 0; w < 2; w++) {
        const Write *of = w ? b : a;
        uint64_t *places = NULL;
        for (int i = 0; i < of->assumed_count; i++)
            if (!iron_turn_term_places(r->terms, of->assumed[i].ask == ASK_YES ? of->assumed[i].key : of->assumed[i].of, &places)) continue;
        for (ptrdiff_t i = 0; i < arrlen(places); i++) by |= places[i] == place ? 1u << w : 0;
        arrfree(places);
    }
    return by;
}

/* ── The ways to the loop ────────────────────────────────────────────────── */

/* `var most = n * 2` and `most += 1`, `val n = limit()`, a list that the function
 * filled: what is there when the turns start is not said by one declaration
 * (#4187). So the function is run from its start up to the loop, with parameters
 * that may be anything, and `main` too, with clocks that may say anything. A
 * condition on the way is taken both ways. Each way ends with what is there then,
 * as a value or as what it was calculated from, and with the answers that it was
 * taken for. */

static void free_paths(Path **all) {
    for (ptrdiff_t i = 0; i < arrlen(*all); i++) {
        Start *s = &(*all)[i].start;
        for (ptrdiff_t k = 0; k < arrlen(s->objs); k++) arrfree(s->objs[k].slots);
        for (ptrdiff_t k = 0; k < arrlen(s->envs); k++) arrfree(s->envs[k].bindings);
        arrfree(s->objs);
        arrfree(s->envs);
        arrfree(s->twins);
        arrfree(s->stores);
        arrfree((*all)[i].assumed);
        for (ptrdiff_t k = 0; k < arrlen((*all)[i].about); k++) arrfree((*all)[i].about[k]);
        arrfree((*all)[i].about);
        for (ptrdiff_t k = 0; k < hmlen((*all)[i].at); k++) arrfree((*all)[i].at[k].value.in);
        hmfree((*all)[i].at);
    }
    arrfree(*all);
}

/* May all of it be so at once? What is not told of is taken to be. */
static bool are_so(Run *r, const Assumed *all, ptrdiff_t count) {
    Claims c = { .count = 0 };
    for (ptrdiff_t i = 0; i < count; i++) (void)claim_answer(r, &c, &all[i]);
    long long tries = TRIED_ALL / 100;
    const bool never = c.count && iron_turn_claims_meet(r->terms, c.claims, c.count, NULL, 0, &tries) == IRON_CLAIMS_NEVER;
    arrfree(c.places);
    return !never;
}

/* Goes from `answers` to the next way: the last question that was answered with yes
 * is answered with no. */
static bool next_path(Run *r) {
    ptrdiff_t asked = arrlen(r->assumed);
    while (asked > 0 && !r->assumed[asked - 1].value) asked--;
    if (asked == 0) return false;
    arrsetlen(r->answers, 0);
    for (ptrdiff_t i = 0; i < asked; i++) arrput(r->answers, i + 1 < asked && r->assumed[i].value);
    return true;
}

/* The answer to the question `i` on the way `k` of those that are looked at when not
 * all are: no to all, then no to all but one, yes to all but one, and any. */
static bool other_answer(int k, int i, bool order) {
    /* (Of very many orders some at random show more than the first ones of them. The one that
     * waits stays in half of the cases, in three of four or in seven of eight.) */
    if (order) return ((hash_u64(hash_u64(0x6f72646572, (uint64_t)k), (uint64_t)i) >> 17) & 7) >= (uint64_t)(4 >> k % 3);
    if (k == 0) return false;
    if (k <= 16) return i == k - 1;
    if (k <= 32) return i != k - 17;
    return (hash_u64(hash_u64(0x77617973, (uint64_t)k), (uint64_t)i) >> 17) & 1;
}

/* Does the initializer read, or call something that may read, what another one may
 * have changed? */
static bool reads_state_visit(Iron_Visitor *v, Iron_Node *n) {
    MoreThanValues *m = v->ctx;
    const Iron_Node *to = n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ? iron_borrow_call_target(m->r->table, n) : NULL;
    const Iron_Symbol *sym = n->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)n)->resolved_sym : NULL;
    m->more |= (to && !iron_borrow_decl_is_foreign(to)) || (sym && sym->decl_node && is_global(sym->decl_node));
    return !m->more;
}

/* What the globals are declared with, one after the other (manual 5.2), where that
 * changes another one: `val Z = bump()` (#4203). Those before it are what they were
 * declared with (starts_plain). */
static void run_initializers(Run *r) {
    bool stirred = false;
    for (int i = 0; i < r->program->decl_count && !r->left; i++) {
        const Iron_Node *d = r->program->decls[i];
        const Iron_ValDecl *val = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
        const Iron_VarDecl *var = d && d->kind == IRON_NODE_VAR_DECL ? (const Iron_VarDecl *)d : NULL;
        Iron_Node *init = val ? val->init : var ? var->init : NULL;
        if (!init || iron_borrow_decl_is_foreign(d) || iron_stdlib_origin_classify(d->span.filename) == 1) continue;
        MoreThanValues m = { r, false };
        Iron_Visitor v = { &m, reads_state_visit, NULL };
        iron_ast_walk(init, &v);
        if (!m.more) continue;
        Iron_Symbol sym;
        memset(&sym, 0, sizeof(sym));
        sym.decl_node = (Iron_Node *)d;
        sym.name = val ? val->name : var->name;
        Val made;
        if ((val && val->binding_count) || !sym.name) {
            (void)stop(r);
            return;
        }
        if (!stirred && declared_of(r, &sym, &made)) continue;
        stirred = true;
        const Iron_Type *t = type_of(init);
        const Val is = kept(r, init);
        (void)taken_up(r, is);
        consumed(r, init, 0, arrlen(r->temps));
        if (r->left || arrlen(r->temps)) {
            (void)stop(r);
            return;
        }
        const int at = root_of(r, &sym, t);
        if (!is_scalar(t)) {   /* (which objects it has is not told) */
            arrsetlen(r->objs[at].slots, 0);
            r->objs[at].lost = true;
        } else {
            slot_put(r, at, "", is);
        }
    }
}

static bool all_paths(Run *r, const Iron_Node *fn, Path **out) {
    Iron_Node *body = fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->body : ((const Iron_FuncDecl *)fn)->body;
    if (!body) return false;
    bool told = true;
    r->told_but = true;
    long long steps = 0;
    r->paths = out;
    arrsetlen(r->answers, 0);
    r->numbers = NUMBERS_WAYS;   /* (for all of them) */
    long long most = STEPS_PATHS;
    int other = -1;
    for (int k = 0;; k++) {
        if (other < 0 && (k == (r->scheduled ? ORDERS_MAIN : PATHS_MAX) || steps > most)) {
            /* The last questions were answered both ways, and the first ones only with
             * yes. Some other ways show a race that these have not. */
            told = r->told_but = false;
            other = 0;
            most = steps + (r->scheduled ? STEPS_PATHS : STEPS_PATHS / 2);
        }
        if (other >= 0) {
            if (other == (r->scheduled ? ORDERS_OTHER : PATHS_OTHER) || steps > most) break;
            arrsetlen(r->answers, 0);
            for (int i = 0; i < PATH_ASKS; i++) arrput(r->answers, other_answer(other, i, r->scheduled));
            other++;
        }
        forget(r);
        const int events = r->events;
        r->guessed = r->never = r->one_order = r->own_order = r->others_ran = r->tasks = false;
        r->came = r->uses_main = 0;
        r->any_answers = other >= 0;
        if (r->stirred_first && !r->at_home) run_initializers(r);
        if (r->left) (void)0;
        else if (r->at_home) (void)run_block(r, body);
        else run_from_main(r, (const Iron_FuncDecl *)fn);
        steps += r->steps + 16;
        /* (Who called the function may have started a task, which changes what a lock or an
         * atomic has after it was asked for the first time. The ways of `main` have that.) */
        r->asked_again |= r->at_home && r->events - events > 1;
        const bool followed = (!r->left || r->never) && !r->one_order;
        r->told_but &= followed;
        told &= followed && !r->own_order;
        r->any_order |= r->one_order || r->own_order;
        if (other < 0 && !next_path(r)) break;
    }
    r->paths = NULL;
    hmfree(r->orders_seen);
    forget(r);
    return told;
}

/* Are these all the ways from the start of `fn`? When the turns of the loops
 * before this one ask too much, or do what another order may do otherwise, they
 * are passed over. */
static bool follow_paths(Run *r, const Iron_Node *fn, Path **out) {
    r->passes = r->passed = r->any_order = false;
    if (all_paths(r, fn, out)) return true;
    const bool passed = r->passed;
    const int first = r->told_but ? (int)arrlen(*out) : 0;
    if (!r->at_home && r->any_order) {
        for (r->turned = 1; r->turned <= TURNED_MAX; r->turned++) (void)all_paths(r, fn, &r->in_order);
        r->turned = 0;
        if (r->may_wait) {
            r->scheduled = true;
            (void)all_paths(r, fn, &r->in_order);
            r->scheduled = false;
        }
    }
    if (!passed) return false;
    if (r->at_home) free_paths(out);
    else {
        /* (the ways of the program as it stands first) */
        for (ptrdiff_t i = 0; i < arrlen(r->in_order); i++) arrput(*out, r->in_order[i]);
        arrfree(r->in_order);
        r->in_order = *out, *out = NULL;
        r->first_ways = first;
    }
    r->passes = true;
    const bool told = all_paths(r, fn, out);
    r->passes = false;
    return told;
}

static void ways_to_loop(Run *r) {
    if (r->paths_known) return;
    r->paths_known = true;
    r->path_tries = TRIED_PATHS;
    const Iron_Node *home = home_of(r, (const Iron_Node *)r->loop), *fn = (const Iron_Node *)main_of(r);
    if (!home || !fn) return;
    const Run was = *r;
    const bool meets = *r->meets;
    r->quiet = NULL;
    r->worlds = false, r->deep = true, r->pair = NULL;
    memset(&r->start, 0, sizeof(r->start));
    r->joint = r->trusts = r->in_main = r->ahead = true;
    r->steps_max = STEPS_MAIN;
    forget(r);
    r->ahead = false;
    r->stirred_first = !starts_plain(r);
    free_start(r);
    r->ahead = true;
    (void)times_come(r);
    r->main_told = follow_paths(r, fn, &r->from_main) && !r->by_global;
    if (home != fn && !in_closure(r, home)) {
        r->at_home = true;
        r->trusts = false;   /* (what globals hold when it is called is not known) */
        r->home_told = follow_paths(r, home, &r->from_home);
    }
    r->joint = was.joint, r->trusts = was.trusts, r->in_main = was.in_main, r->ahead = r->at_home = false;
    r->steps_max = was.steps_max, r->numbers = was.numbers, r->quiet = was.quiet;
    r->unsure = was.unsure, r->set_by_hand = was.set_by_hand, r->asks = was.asks, r->content = was.content, r->there = was.there;
    r->leaves = was.leaves, r->ended = was.ended, r->unsaid = was.unsaid, r->told = was.told, r->cut_short = was.cut_short;
    r->vague = was.vague, r->vague_paths = was.vague_paths, r->wrote = was.wrote, r->events = was.events, r->reached = was.reached;
    r->asks_more = was.asks_more, r->asks_apart = was.asks_apart, r->whole_used = was.whole_used, r->tired = was.tired;
    r->total = was.total, r->turn = was.turn, r->counted = was.counted, r->turn_count = was.turn_count;
    r->worlds = was.worlds, r->deep = was.deep, r->ways = was.ways, r->pair = was.pair;
    r->start = was.start;
    const Turns turns = was.turns;
    *r->meets = meets;
    forget(r);
    r->turns = turns;
}

typedef enum { LEFT_KNOWN, LEFT_AS_IT_WAS, LEFT_UNKNOWN } LeftThere;

/* What the value says of the part `t` of it. */
static LeftThere value_left(Run *r, const Start *s, Val v, const Iron_TurnTerm *t, Iron_TurnPinned *is) {
    uint64_t *in = NULL;
    uint64_t as = v.kind == V_UNKNOWN && !v.literal ? v.key : 0;
    if (t->part == IRON_PART_THERE) {
        is->n = v.kind != V_NULL;
        as = v.kind == V_UNKNOWN ? name_of(3, v.key, 1) : v.may_be_null ? v.key : 0;
        if ((v.kind == V_UNKNOWN || v.may_be_null) && !as) return LEFT_UNKNOWN;
    } else if (t->part == IRON_PART_LENGTH || t->part == IRON_PART_VARIANT) {
        if ((v.kind != V_OBJ && v.kind != V_REF) || s->objs[v.obj].lost) return LEFT_UNKNOWN;
        const Obj *o = &s->objs[v.obj];
        as = t->part == IRON_PART_LENGTH && o->list && o->len < 0 ? o->as_many : 0;
        if (!as && (t->part == IRON_PART_LENGTH ? !o->list || o->len < 0 : !o->variant)) return LEFT_UNKNOWN;
        is->n = as ? 0 : t->part == IRON_PART_LENGTH ? o->len : (long long)((hash_str(34, o->variant) | 1) >> 2);
    } else if (v.kind == V_INT || v.kind == V_BOOL) is->n = v.n;
    else if (v.kind == V_UNKNOWN && v.literal && !v.real) is->n = (long long)(v.key >> 2), is->text = ascii_of(r, v);
    else if (v.kind == V_UNKNOWN && v.real && !v.rough) is->n = iron_turn_number_of(real_of(v)), as = 0;
    else if (!as) return LEFT_UNKNOWN;
    if (as && v.kind == V_UNKNOWN && v.negated) {
        const uint64_t key = name_of(100 + IRON_TOK_EQUALS, as, key_of_number(0));
        term_sum(r, key, IRON_TOK_EQUALS, as, term_number(r, 0), NULL);
        as = key;
    }
    const bool told = !as || iron_turn_term_places(r->terms, as, &in);
    arrfree(in);
    is->as = as;
    return told ? LEFT_KNOWN : LEFT_UNKNOWN;
}

/* What a global has there. */
static LeftThere look_at_global(Run *r, const Start *s, const Iron_TurnTerm *t, Iron_TurnPinned *is) {
    const Obj *of = NULL;
    size_t length = 0;
    for (ptrdiff_t i = 0; i < arrlen(s->objs); i++) {
        const Obj *o = &s->objs[i];
        const size_t n = o->root && o->global && o->global_name ? strlen(o->global_name) : 0;
        if (!n || strncmp(t->path, o->global_name, n) != 0 || (t->path[n] && !strchr(".[#", t->path[n]))) continue;
        if (of) return LEFT_UNKNOWN;   /* (two modules have the name) */
        of = o;
        length = n;
    }
    Val v;
    if (!of || of->lost) return LEFT_UNKNOWN;
    for (ptrdiff_t i = 0; i < arrlen(of->slots); i++)
        if (!*of->slots[i].name) return value_at(s, of->slots[i].v, t->path + length, 0, &v) ? value_left(r, s, v, t, is) : LEFT_UNKNOWN;
    return LEFT_UNKNOWN;
}

/* What is at the place when the way comes to the loop? A parameter, and what it
 * leads to, has what the caller gave when nothing was written there. */
static LeftThere look_at(Run *r, const Path *p, const Iron_TurnTerm *t, Iron_TurnPinned *is) {
    const Start *s = &p->start;
    if (t->part == IRON_PART_OUTSIDE) return LEFT_AS_IT_WAS;
    if (!t->decl && t->path && t->part != IRON_PART_ANY && strncmp(t->path, "outer ", 6) != 0) return look_at_global(r, s, t, is);
    if (!t->decl || !t->path || strncmp(t->path, "outer ", 6) != 0) return t->part == IRON_PART_ANY ? LEFT_AS_IT_WAS : LEFT_UNKNOWN;
    for (int env = s->env, k = 0; env >= 0 && k < 16; k++) {
        const Env *e = NULL;
        for (ptrdiff_t i = 0; i < arrlen(s->envs) && !e; i++)
            if (s->envs[i].id == env) e = &s->envs[i];
        if (!e) break;
        env = e->below;
        for (ptrdiff_t i = arrlen(e->bindings) - 1; i >= 0; i--) {
            const Binding *b = &e->bindings[i];
            const size_t length = b->name ? strlen(b->name) : 0;
            Val v;
            if (b->decl != t->decl || !length || strncmp(t->path + 6, b->name, length) != 0) continue;
            if (!value_at(s, b->v, t->path + 6 + length, 0, &v)) return LEFT_UNKNOWN;
            return value_left(r, s, v, t, is);
        }
    }
    if (t->decl->kind != IRON_NODE_PARAM || ((const Iron_Param *)t->decl)->is_var || p->start.env < 0) return LEFT_UNKNOWN;
    /* (written by another name, too) */
    const char *end = strrchr(t->path, '.');
    for (ptrdiff_t i = 0; i < arrlen(s->stores); i++)
        if (*s->stores[i].name == '[' || (end && strcmp(end + 1, s->stores[i].name) == 0)) return LEFT_UNKNOWN;
    for (ptrdiff_t i = 0; i < arrlen(s->objs); i++)
        if (s->objs[i].shared && s->objs[i].outer == t->decl && s->objs[i].lost) return LEFT_UNKNOWN;
    return LEFT_AS_IT_WAS;
}

typedef struct { uint64_t key; unsigned by; } Base;   /* a place, and which of the turns asked about it (a bit for each) */

/* In a function that calls itself, what the inner call has is made of what the
 * outer one has, and both have one name: `n` is `n - 1`. */
static bool names_itself(const Iron_TurnPinned *pinned, const Base *base) {
    for (ptrdiff_t i = 0; i < arrlen(base); i++)
        for (ptrdiff_t k = 0; k < arrlen(pinned); k++)
            if (base[i].key == pinned[k].key) return true;
    return false;
}

static const AtPlace *left_on(Run *r, Path *p, uint64_t place) {
    ptrdiff_t at = hmgeti(p->at, place);
    if (at < 0) {
        const Iron_TurnTerm t = hmget(r->terms, place);
        AtPlace is = { .is = { .key = place } };
        is.left = look_at(r, p, &t, &is.is);
        if (is.left != LEFT_UNKNOWN) (void)iron_turn_term_places(r->terms, is.left == LEFT_AS_IT_WAS ? place : is.is.as, &is.in);
        hmput(p->at, place, is);
        at = hmgeti(p->at, place);
    }
    return &p->at[at].value;
}

/* Do both turns make their write when the program comes to the loop this way?
 * `home`: the parameters of the function may be any two values that no call makes
 * of one. NEVER is said only when all is told of this way. */
/* A clock never says less than it did before: `u > t` may be so, for `val u =
 * Time.now_ms()` after `val t = Time.now_ms()`, and `t > u` never is. That of the day,
 * `unix_ms`, may be set to any time at any moment, so it may say anything beside any
 * other (#4223). False: how the two go together is not told. */
static bool in_their_order(Run *r, Claims *c, uint64_t x, uint64_t y) {
    const Iron_TurnTerm a = hmget(r->terms, x), b = hmget(r->terms, y);
    if (!a.path || !b.path || a.n == b.n) return false;
    if (strcmp(a.path, "unix_ms") == 0 || strcmp(b.path, "unix_ms") == 0) return true;
    if (strcmp(a.path, b.path) != 0) return false;
    const uint64_t first = a.n < b.n ? x : y, second = first == x ? y : x, key = name_of(100 + IRON_TOK_LESS, second, first);
    term_sum(r, key, IRON_TOK_LESS, second, first, NULL);
    claim(c, key, IRON_TOK_EOF, 0, false, false);
    return true;
}

/* `args` of `main`: whoever starts the program chooses. */
static bool is_args(const Run *r, const Iron_Node *decl) {
    const Iron_FuncDecl *first = main_of(r);
    return decl && first && first->param_count && decl == first->params[0];
}

static Iron_ClaimsMeet on_path(Run *r, const Claims *claims, const unsigned *by, Path *p, bool home) {
    Claims c = *claims;
    Base *base = NULL;     /* stb_ds: what the places were calculated from */
    Iron_TurnPinned *pinned = NULL;
    bool told = true, open = !p->guessed;
    c.places = NULL;
    uint64_t *lost = NULL;   /* stb_ds: places of which it is not known what is there */
    for (ptrdiff_t i = 0; i < arrlen(claims->places); i++) {
        const Iron_TurnTerm t = hmget(r->terms, claims->places[i]);
        const AtPlace *at = left_on(r, p, claims->places[i]);
        const LeftThere left = (LeftThere)at->left;
        if (left == LEFT_UNKNOWN || (left == LEFT_AS_IT_WAS && !home && t.part != IRON_PART_ANY && t.part != IRON_PART_OUTSIDE && !is_args(r, t.decl))) {
            told = false;
            arrput(lost, claims->places[i]);
            continue;
        }
        if (left == LEFT_KNOWN) arrput(pinned, at->is);
        for (ptrdiff_t k = 0; k < arrlen(at->in); k++) arrput(base, ((Base){ at->in[k], by[i] }));
    }
    /* (what is said of the others may never be so all the same: `m[9]`, of a list of eight) */
    const int count = c.count;
    c.count = arrlen(lost) ? 0 : count;
    for (int i = 0; arrlen(lost) && i < count; i++) {
        uint64_t *in = NULL;
        bool known = iron_turn_term_places(r->terms, c.claims[i].of, &in);
        for (ptrdiff_t k = 0; k < arrlen(in); k++)
            for (ptrdiff_t q = 0; q < arrlen(lost); q++) known &= in[k] != lost[q];
        arrfree(in);
        if (known) c.claims[c.count++] = c.claims[i];
    }
    arrfree(lost);
    for (ptrdiff_t i = 0; i < arrlen(base); i++) c.mask |= bit_of(base[i].key);
    /* (mostly the turns alone say enough) */
    bool circle = names_itself(pinned, base);
    if (circle || (c.count && meeting(r, &c, pinned, &r->path_tries) == IRON_CLAIMS_NEVER)) {
        arrfree(base);
        arrfree(pinned);
        arrfree(c.places);
        return circle ? IRON_CLAIMS_NOT_TOLD : IRON_CLAIMS_NEVER;
    }
    /* What was answered on the way about these. */
    bool taken[PATH_ASKS + 8] = { false };
    for (bool more = true; more;) {
        more = false;
        for (ptrdiff_t i = 0; i < arrlen(p->assumed) && i < PATH_ASKS + 8; i++) {
            const Assumed *x = &p->assumed[i];
            const uint64_t *in = p->about[i];
            if (taken[i] || !in) continue;
            bool about = false;
            for (ptrdiff_t k = 0; k < arrlen(in) && !about; k++)
                for (ptrdiff_t q = 0; q < arrlen(base) && !about; q++) about = in[k] == base[q].key;
            if (about) {
                taken[i] = more = true;
                (void)claim_answer(r, &c, x);
                for (ptrdiff_t k = 0; k < arrlen(in); k++) arrput(base, ((Base){ in[k], 3 }));
            }
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(p->assumed) && i < PATH_ASKS + 8 && told; i++) {
        if (!taken[i] && (p->assumed[i].mask & c.mask) && !p->about[i]) open = false;   /* (it may say otherwise) */
    }
    circle |= names_itself(pinned, base);
    c.all &= told;
    /* Each number may be there, whatever the others are. */
    uint64_t *clocks = NULL;   /* stb_ds */
    bool rests = true, ordered = true;
    for (ptrdiff_t i = 0; i < arrlen(base) && open && c.all; i++) {
        bool before = false;
        for (ptrdiff_t k = 0; k < i && !before; k++)
            if (base[k].key == base[i].key) before = true;
        if (before) continue;
        const Iron_TurnTerm t = hmget(r->terms, base[i].key);
        if (t.part == IRON_PART_ANY) {
            for (ptrdiff_t k = 0; k < arrlen(clocks); k++) ordered &= in_their_order(r, &c, clocks[k], base[i].key);
            arrput(clocks, base[i].key);
            for (ptrdiff_t k = 0; k < arrlen(pinned); k++) rests &= !pinned[k].as || iron_turn_term_only_rest(r->terms, pinned[k].as, base[i].key);
            for (int k = 0; k < c.count; k++) rests &= iron_turn_term_only_rest(r->terms, c.claims[k].of, base[i].key);
            continue;
        }
        if (t.part == IRON_PART_OUTSIDE) continue;
        const bool given = is_args(r, t.decl);
        open = (home || given) && t.decl && t.decl->kind == IRON_NODE_PARAM && !((const Iron_Param *)t.decl)->is_var && (given || !asks_more_of(r, &c, base[i].key, &t) || given_free(r, t.decl));
        for (ptrdiff_t k = 0; k < i && open; k++) {
            const Iron_TurnTerm o = hmget(r->terms, base[k].key);
            if (base[k].key == base[i].key || o.part == IRON_PART_ANY || o.part == IRON_PART_OUTSIDE) continue;
            open = o.decl != t.decl ? are_apart(r, home_of(r, (const Iron_Node *)r->loop), o.decl, t.decl, 0) : (base[k].by & base[i].by) != 0 || lie_apart(&o, &t);
        }
    }
    open &= ordered || rests;
    arrfree(clocks);
    Iron_ClaimsMeet is = !c.count || circle ? IRON_CLAIMS_NOT_TOLD : meeting(r, &c, pinned, &r->path_tries);
    if (is == IRON_CLAIMS_MEET && (!open || !c.all)) is = IRON_CLAIMS_NOT_TOLD;
    arrfree(base);
    arrfree(pinned);
    arrfree(c.places);
    return is;
}

/* Many writes of two turns have the same answers. (That there is the later turn says
 * that there is the other one.) */
static uint64_t answers_of_both(const Write *a, const Write *b) {
    const uint64_t x = a->answers ? a->answers : answers_of(a), y = b->answers ? b->answers : answers_of(b);
    const Turns *t = a->turns.over > b->turns.over ? &a->turns : &b->turns;
    return hash_u64(hash_u64(hash_u64(hash_u64(0x70617468, x), y), (uint64_t)t->over), (uint64_t)t->from_over);
}

/* What on_some_path said of two such writes; NOT_TOLD: nothing, or it was not asked. */
static Iron_ClaimsMeet said_before(Run *r, const Write *a, const Write *b) {
    const ptrdiff_t at = r->on_paths ? hmgeti(r->on_paths, answers_of_both(a, b)) : -1;
    return at < 0 ? IRON_CLAIMS_NOT_TOLD : (Iron_ClaimsMeet)r->on_paths[at].value;
}

/* On which ways does the turn alone never make its write (2)? 1: it may, 0: that was
 * not looked up. Of many turns few pairs are left then. */
static unsigned char *alone_on(Run *r, const Write *w, bool home) {
    const uint64_t key = hash_u64(hash_u64(answers_of_both(w, w), 0x616c6f6e), home);
    const ptrdiff_t at = hmgeti(r->alone, key);
    if (at >= 0) return r->alone[at].value;
    unsigned char *is = iron_arena_alloc(r->arena, (size_t)arrlen(home ? r->from_home : r->from_main) + 1, 1);
    if (is) memset(is, 0, (size_t)arrlen(home ? r->from_home : r->from_main) + 1);
    hmput(r->alone, key, is);
    return is;
}

static bool never_alone(Run *r, const Write *w, Path *p, bool home, unsigned char *known) {
    if (!known) return false;
    if (!*known) {
        Claims c = { .count = 0 };
        bool extra[2][ASSUMED_MAX] = { { false } };
        unsigned *by = NULL;   /* stb_ds */
        claims_of(r, w, w, &c, extra);
        for (ptrdiff_t i = 0; i < arrlen(c.places); i++) arrput(by, 3u);
        r->path_tries -= 4 + 2 * (long long)c.count;
        const bool never = on_path(r, &c, by, p, home) == IRON_CLAIMS_NEVER;
        *known = never && r->path_tries > 0 ? 2 : 1;
        arrfree(by);
        arrfree(c.places);
    }
    return *known == 2;
}

/* Is there a way to the loop on which both turns make their write? `never`: it is
 * proved for each that there is that they do not. */
static bool on_some_path(Run *r, const Claims *c, const Write *a, const Write *b, bool *never) {
    const uint64_t key = answers_of_both(a, b);
    const ptrdiff_t known = hmgeti(r->on_paths, key);
    if (known >= 0) {
        const int is = r->on_paths[known].value;
        if (is == IRON_CLAIMS_NEVER) *never = r->not_ever = true;
        return is == IRON_CLAIMS_MEET;
    }
    unsigned *by = NULL;   /* stb_ds, beside the places */
    for (ptrdiff_t i = 0; i < arrlen(c->places); i++) arrput(by, asked_by(r, a, b, c->places[i]));
    Iron_ClaimsMeet meets = IRON_CLAIMS_NOT_TOLD;
    for (int home = 0; home < 2 && meets == IRON_CLAIMS_NOT_TOLD; home++) {
        Path *all = home ? r->from_home : r->from_main;
        bool none = arrlen(all) > 0 && (home ? r->home_told : r->main_told);   /* (else the program never comes to the loop) */
        unsigned char *one = alone_on(r, a, home), *other = alone_on(r, b, home);
        for (ptrdiff_t i = 0; i < arrlen(all) && r->path_tries > 0 && meets == IRON_CLAIMS_NOT_TOLD; i++) {
            r->path_tries--;
            if (never_alone(r, a, &all[i], home, one ? one + i : NULL) || never_alone(r, b, &all[i], home, other ? other + i : NULL)) continue;
            r->path_tries -= 4 + 2 * (long long)c->count;
            const Iron_ClaimsMeet is = on_path(r, c, by, &all[i], home);
            if (is == IRON_CLAIMS_MEET) meets = is;
            none &= is == IRON_CLAIMS_NEVER;
        }
        if (none && r->path_tries > 0) meets = IRON_CLAIMS_NEVER;
    }
    arrfree(by);
    if (r->path_tries > 0) hmput(r->on_paths, key, (int)meets);
    if (meets == IRON_CLAIMS_NEVER) *never = r->not_ever = true;
    return meets == IRON_CLAIMS_MEET;
}

/* Does the loop have no more turns than `most`, on any way to it? `t`: what one of
 * the turns says of how many there are. */
static bool turns_there(Run *r, const Turns *t, int most) {
    if (r->turn_count >= 0) return r->turn_count <= most;
    Write last = { .turns = *t };
    if (__builtin_add_overflow(t->from_over, most - t->over, &last.turns.from_over)) return false;
    last.turns.over = most;
    Claims c = { .count = 0 };
    bool extra[2][ASSUMED_MAX] = { { false } }, never = false;
    if (t->of) claims_of(r, &last, &last, &c, extra);
    if (c.count) (void)on_some_path(r, &c, &last, &last, &never);
    arrfree(c.places);
    return never;
}

/* Is each turn followed that the loop may have? Of a later one nothing is said. */
static bool all_followed(Run *r, const Turns *t) {
    if (r->beyond < 0) {
        const bool all = turns_there(r, t, TURNS_MAX), deep = !all && turns_there(r, t, TURNS_DEEP);
        r->turns_max = deep ? TURNS_DEEP : TURNS_MAX;
        for (int most = deep ? TURNS_MAX + 32 : 8; (all || deep) && most < r->turns_max; most += most < 32 ? most : 32) {   /* (each turn more costs steps) */
            if (!turns_there(r, t, most)) continue;
            r->turns_max = most;
            break;
        }
        r->beyond = !all && !deep;
    }
    return !r->beyond;
}

/* The two would race if a caller gave other values, and no way to the loop has any
 * with which they do. Of other writes of these turns that may not be told, and then
 * the first two that were found stand for them: the finding is only taken back when
 * all that the turns write was held against each other (Run.proved). */
static void set_aside(Run *r, const Write *a, const Write *b) {
    if (!r->withheld) r->aside[0] = *a, r->aside[1] = *b;
    r->withheld = r->asks_apart = true;
}

/* Are there values for which both turns make their write, whatever each of them
 * asked about (#4173)? `if x.id == 1`, in turn 0 of the first element and in turn 1
 * of the second. Each place is one that a caller may give any value (any_may_be_given),
 * or that `main` left with a value that is known. Where the loop is come to once,
 * a known value is the only one; else another call may give another one. */
static bool sum_of_answers(Run *r, const Write *a, const Write *b) {
    Claims c = { .count = 0 };
    bool extra[2][ASSUMED_MAX] = { { false } }, meet = false;
    if (!few_enough(a, b) || (r->tries <= 0 && r->on_paths && hmgeti(r->on_paths, answers_of_both(a, b)) >= 0 && said_before(r, a, b) == IRON_CLAIMS_NOT_TOLD)) return false;
    if (r->tries <= 0 && r->path_tries <= 0) return false;
    claims_of(r, a, b, &c, extra);
    bool never = false;
    if (c.count) meet = on_some_path(r, &c, a, b, &never);
    if (never && !all_followed(r, &a->turns)) never = r->not_ever = false;   /* (a later turn may meet one of these) */
    if (!meet && (r->tries <= 0 || (never && r->withheld))) {
        arrfree(c.places);
        return false;
    }
    r->tries -= 8 + (long long)a->assumed_count * b->assumed_count;
    for (int known = 1; known >= 0 && c.all && c.count && !meet; known--) {
        Iron_TurnPinned *pinned = NULL;
        bool open = true;
        Iron_TurnTerm *given = NULL;   /* stb_ds */
        for (ptrdiff_t i = 0; i < arrlen(c.places) && open; i++) {
            const Iron_TurnTerm t = hmget(r->terms, c.places[i]);
            Iron_TurnPinned p = { .key = c.places[i] };
            if (t.part == IRON_PART_OUTSIDE) continue;
            if (known && left_by_main(r, &t, &p)) {
                arrput(pinned, p);
                continue;
            }
            /* (what a function filled it with is the same the next time) */
            open = (!asks_more_of(r, &c, c.places[i], &t) || given_free(r, t.decl)) && any_may_be_given(r, t.decl) && (known || !is_filled(r, t.decl) || !left_by_main(r, &t, &p));
            const unsigned by = asked_by(r, a, b, c.places[i]);
            for (ptrdiff_t k = 0; k < arrlen(given) && open; k++)
                open = given[k].decl != t.decl ? are_apart(r, home_of(r, (const Iron_Node *)r->loop), given[k].decl, t.decl, 0)
                                               : ((unsigned)given[k].n & by) != 0 || lie_apart(&given[k], &t);
            Iron_TurnTerm one = t;
            one.n = by;
            arrput(given, one);
        }
        arrfree(given);
        meet = open && meeting(r, &c, pinned, &r->tries) == IRON_CLAIMS_MEET;
        const bool only = arrlen(pinned) > 0 && comes_once(r) && !r->was_ordered;
        arrfree(pinned);
        if (only) break;
    }
    for (int w = 0; w < 2 && meet; w++) {
        const Write *of = w ? b : a;
        bool any = false;
        for (int i = 0; i < of->assumed_count; i++) any |= extra[w][i];
        if (!any) continue;
        r->tries -= 1 << r->bits;
        meet = writes_anyway(r, of, w ? a : b, extra[w]);
    }
    arrfree(c.places);
    return meet;
}

/* Is it proved of each way to the loop that the two do not write together there?
 * `val few = less(n)`, which gives 0 or 1, `for i in range(few) { if n != i { ... } }`. */
static bool never_on_paths(Run *r, const Write *a, const Write *b) {
    if ((!a->assumed_count && !b->assumed_count && !a->turns.of) || !few_enough(a, b)) return false;
    ways_to_loop(r);
    Claims c = { .count = 0 };
    bool extra[2][ASSUMED_MAX] = { { false } }, never = false;
    claims_of(r, a, b, &c, extra);
    if (c.count) (void)on_some_path(r, &c, a, b, &never);
    arrfree(c.places);
    /* (The first ones stand for all those that are not followed. A late turn stands for itself.) */
    return never && (a->turn >= r->turns_max || b->turn >= r->turns_max || all_followed(r, &a->turns));
}

/* May what the two assumed be so at once? Where both assumed the same it may,
 * where they asked of one number, and where only one of them asked: `if i == 0 {
 * if n > 3 { val c = b } } else { val c = b }`. (Of a flag that one asked and
 * another flag that the other one asked it is not told.) */
static bool share_answers(Run *r, const Write *a, const Write *b) {
    bool first = false, second = false;
    if (possible(r, a, b) &&
        ((within(a, b) && within(b, a)) || (r->deep && agrees(r, a, b, &first) && agrees(r, b, a, &second) && !(first && second))))
        return !never_so(r, a, b);
    return r->weighs && sum_of_answers(r, a, b);
}

/* How often the way writes the place, or reads it. */
static int writes_in(const Run *r, const Way *w, const char *path, bool read) {
    int times = 0;
    for (int i = w->first; i < w->end; i++)
        if (r->writes[i].read == read && strcmp(r->writes[i].path, path) == 0) times += r->writes[i].times;
    return times;
}

/* What the turn assumed for this write says at most whether it makes it: on
 * every other way it makes it as well, or writes nothing in its stead. */
static bool only_whether(const Run *r, const Write *w) {
    if (w->assumed_count == 0) return true;
    if (!all_asked(r, w->assumed, w->assumed_count)) return false;
    const bool empty = held_nothing(w->assumed, w->assumed_count);
    const Way *own = &r->followed[w->way];
    for (ptrdiff_t i = 0; i < arrlen(r->followed); i++) {
        const Way *o = &r->followed[i];
        if (o->turn != w->turn || o == own || (o->empty && !empty) || writes_in(r, o, w->path, w->read)) continue;
        /* (Where the value is null and the turn does nothing for as long as it
         * is followed, as in a long loop that takes a lock, it is taken to do
         * nothing. So it is where only its length kept it from its end.) */
        if (!o->whole && !o->tired && !(o->absent && !was_absent(w->assumed, w->assumed_count))) return false;
        for (int k = o->first; k < o->end; k++)
            if (r->writes[k].read == w->read && writes_in(r, own, r->writes[k].path, w->read) < writes_in(r, o, r->writes[k].path, w->read)) return false;
    }
    return true;
}

/* Is it said to be an object of some type? The other ones that implement the
 * interface may never be there, so one answer is no race. */
static bool asks_type(const Write *w) {
    for (int i = 0; i < w->assumed_count; i++)
        if (w->assumed[i].type) return true;
    return false;
}

/* Are there answers with which both turns make their write? Where both
 * assumed the same, or when a global is written by its name, which is one
 * place on every way to it: where one assumed no more than the other. (Two
 * that each assumed something else may never both be right.) */
static bool both_happen(Run *r, const Write *a, const Write *b) {
    if (asks_type(a) || asks_type(b) || in_doubt(r, a) || in_doubt(r, b)) return false;
    if (strcmp(a->path, a->global_name) == 0)
        return (within(a, b) || within(b, a)) && whatever_was_left(r, a, b) && whatever_was_left(r, b, a);
    /* (what is taken back is looked for once: set_aside) */
    if (r->withheld && said_before(r, a, b) == IRON_CLAIMS_NEVER && all_followed(r, &a->turns)) {
        r->not_ever = true;
        return false;
    }
    if (!share_answers(r, a, b) || !only_whether(r, a) || !only_whether(r, b)) return false;
    const bool never = never_on_paths(r, a, b);
    if (never && a->turn < r->turns_max && b->turn < r->turns_max) set_aside(r, a, b);
    return !never;
}

/* The place as the message has it. */
static const char *shown(Run *r, const char *path) {
    if (strncmp(path, "outer ", 6) == 0) path += 6;
    char *s = iron_arena_strdup(r->arena, path, strlen(path));
    char *to = s;
    for (const char *p = s; p && *p; p++) {
        if (*p != '#') {
            *to++ = *p;
            continue;
        }
        if (p == s || p[-1] != '[') continue;   /* all of a list */
        *to++ = '.';
        *to++ = '.';
        while (p[1] && p[1] != ']') p++;
    }
    if (to) *to = '\0';
    return s ? s : "";
}

/* A lock that is held at the write and that others have too; NULL: none. */
static const char *lock_shown(Run *r, const Write *w) {
    for (int i = 0; i < w->held_count; i++) {
        const char *path = w->held[i].path;
        if (path) return shown(r, path);
    }
    return NULL;
}

typedef struct { char *key; int value; } PathMap;

static void report(Run *r, const Write *a, const Write *b, long long first, long long second, Iron_TurnClash **out) {
    for (ptrdiff_t c = 0; c < arrlen(*out); c++)
        if ((*out)[c].global == b->global && strcmp((*out)[c].name, b->global_name) == 0) return;
    arrput(*out, ((Iron_TurnClash){ .global = b->global, .name = b->global_name, .call = b->call,
                                    .callee = b->callee, .place = shown(r, b->path),
                                    .first = first, .second = second, .first_reads = a->read, .second_reads = b->read,
                                    .counted = r->counted || b->turn < 2,
                                    .first_lock = lock_shown(r, a), .second_lock = lock_shown(r, b) }));
}

/* ── Every answer ────────────────────────────────────────────────────────── */

/* Which of two places a turn writes may be up to something that is not
 * known: `if page.n == i % 2 { put(pages[i / 2]) } else { put(pages[i % 2]) }`.
 * One answer says nothing then. But every turn gets the same one, so there
 * is a race when each way to answer the questions of all turns has two of
 * them at one place. `Run.world` holds the answers of one such way. */

/* The next way to answer: the last question that got its first answer gets
 * the other one, and what is asked after it, which may be something else, is
 * answered anew. False when all were taken. */
static bool other_way(Run *r, ptrdiff_t questions, int most) {
    int asked = questions < most ? (int)questions : most;
    while (asked > 0 && ((r->ways >> (asked - 1)) & 1)) asked--;
    if (asked == 0) return false;
    r->ways = (r->ways & ((1 << (asked - 1)) - 1)) | (1 << (asked - 1));
    return true;
}

static bool next_world(Run *r) {
    if (!other_way(r, arrlen(r->world), WORLD_BITS)) return false;
    arrsetlen(r->world, 0);
    return true;
}

/* Two turns that write one place, whatever else is so; false: there are none. */
static bool world_clash(Run *r, long long *values, Write *a, Write *b) {
    PathMap *last = NULL;
    bool found = false;
    arrsetlen(r->writes, 0);
    arrsetlen(r->followed, 0);
    for (r->turn = 0; !found && r->turn < WORLD_TURNS && r->total < STEPS_LOOP; r->turn++) {
        ptrdiff_t first = arrlen(r->writes);
        if (!run_turn(r, &values[r->turn])) break;
        for (ptrdiff_t i = first; !found && i < arrlen(r->writes); i++) {
            ptrdiff_t at = shgeti(last, r->writes[i].path);
            for (int k = at >= 0 ? last[at].value : -1; !found && k >= 0; k--) {
                const Write *o = &r->writes[k], *w = &r->writes[i];
                if (o->turn == w->turn || (o->read && w->read) || o->global != w->global || strcmp(o->path, w->path) != 0 || !can_meet(o, w)) continue;
                *a = *o;
                *b = *w;
                found = true;
            }
            shput(last, r->writes[i].path, (int)i);
        }
    }
    shfree(last);
    return found;
}

static void in_every_world(Run *r, long long *values, Iron_TurnClash **out) {
    Write a, b, one, other, out_of[2];
    bool any = false, never = false;   /* `never`: in a world that no way to the loop leads to, `out_of` */
    long long first = 0, second = 0;
    r->worlds = true;
    r->total = r->ways = 0;
    arrsetlen(r->world, 0);
    do {
        if (!world_clash(r, values, &one, &other)) {
            if (held_nothing(r->world, arrlen(r->world))) continue;
            any = never = false;
            break;
        }
        if (never_so(r, &one, &other)) continue;   /* (what is answered here is never so where there are two) */
        if (never_on_paths(r, &one, &other)) {
            if (!never) out_of[0] = one, out_of[1] = other;
            never = true;
            continue;
        }
        if (!any) a = one, b = other, first = values[a.turn], second = values[b.turn];
        any = true;
    } while (next_world(r));
    if (any) report(r, &a, &b, first, second, out);
    else if (never) set_aside(r, &out_of[0], &out_of[1]);
    r->worlds = false;
}

/* ── Two turns against each other ────────────────────────────────────────── */

/* What a lock holds, or an atomic, or a global that a lock guards, is up to
 * the order the turns run in. So here they run in one state, in an order
 * that is tried: some turns to their end, then one turn until it takes a
 * lock (or does nothing yet), another one until it is about to write, and
 * the first one on until it is about to write the same place. Both are there
 * at once then, and nothing is assumed about any other order. A turn that
 * would wait for a lock the other one holds is stuck, and that order is
 * none.
 *
 * When no two of them write one place that way, the same is done once more
 * with what they read (`reads`, #4029): one is about to write a place and the
 * other one to read it. That is how a turn meets the object of a global that
 * another one took out of a channel. It is only said when it is so whatever is
 * not known. */

typedef struct { const char *path; int times; bool read; } Count;

/* Where the turn that comes in between may have waited. */
typedef struct { const char *path; int events, held; bool read; } Stop;

typedef struct Pair {
    int      turns;          /* that there are, PAIR_TURNS at the most */
    bool     chosen;         /* these are not the first ones, but `pick` */
    long long pick[PAIR_TURNS];
    int      picked;
    long long *after;        /* stb_ds, with `chosen`: turns that ran to their end before all of these */
    long long now;           /* ... the one that does, -1 */
    int      broke;          /* ... and the first of them that did not get there, -1 */
    Rounds   rounds;
    Val      of[PAIR_TURNS];
    int      inner;          /* the turn that comes in between; -1: none */
    int      cut, events;    /* where: before the first turn starts (0), or at its use of a lock number `cut` */
    int      before;         /* turns that ran to their end before these */
    int      between;        /* turns that run to their end while the inner one waits, for `cut` 0 */
    int      wait_at, writes;
    bool     reads;          /* a read of what another turn writes counts */
    int      open;           /* with `reads`: turns that were not followed to their end, a bit for each; they may do more than `shared` has */
    Stop    *stops;          /* stb_ds, with `reads`: where the inner one could have waited so far */
    bool     in_inner, waits, met;
    Write    waiting, second;
    long long last;          /* the last of the turns that were there in this run, ... */
    Turns    most;           /* ... and what it says of how many there are */
    PathMap *shared;         /* stb_ds: the places the turns may write, a bit for each turn, and those they read, READ_BY on */
    Count   *log;            /* stb_ds: what the turn wrote */
    Count   *log_before;     /* stb_ds: the same, before a loop without an order */
    bool     waited, had_met;
    struct Orders *orders;   /* one turn runs from pause to pause (in_every_order); NULL */
} Pair;

/* What came out of one way to answer. */
typedef struct {
    Count *alone[PAIR_TURNS];
    bool   whole[PAIR_TURNS];
    Write *clashes;          /* stb_ds, two by two */
    bool   empty;            /* a value held nothing (holds_some) */
} World;

enum { READ_BY = 8 };

/* Which turn of the loop it is. */
static long long turn_number(const Run *r) {
    const Pair *p = r->pair;
    return !p || !p->chosen ? r->turn : p->now >= 0 ? p->now : p->pick[r->turn];
}

static bool counts_reads(const Run *r) { return r->pair ? r->pair->reads : r->reads; }

/* Does another turn than this one do something to the place that its write, or
 * its read, meets? */
static bool others_meet(const Pair *p, int by, int turn, bool read) {
    if (p->open & ~(1 << turn)) return true;
    int writes = by & ((1 << READ_BY) - 1), reads = by >> READ_BY;
    return ((read ? writes : writes | reads) & ~(1 << turn)) != 0;
}

/* The place was not one to wait at yet, since the turn last used a lock, an
 * atomic or a channel, or let go of a lock. */
static bool stops_anew(Run *r, const char *path, bool read) {
    Pair *p = r->pair;
    if (!p->reads) return true;
    for (ptrdiff_t i = 0; i < arrlen(p->stops); i++)
        if (p->stops[i].events == r->events && p->stops[i].held == (int)arrlen(r->held) && p->stops[i].read == read && strcmp(p->stops[i].path, path) == 0) return false;
    arrput(p->stops, ((Stop){ path, r->events, (int)arrlen(r->held), read }));
    return true;
}

static int times_in(const Count *log, const char *path) {
    for (ptrdiff_t i = 0; i < arrlen(log); i++)
        if (!log[i].read && strcmp(log[i].path, path) == 0) return log[i].times;
    return 0;
}

/* Did the turn write the place until now? */
static bool wrote_there(const Run *r, const char *path) { return times_in(r->pair->log, path) > 0; }

/* Where a turn that is followed from pause to pause stands (in_every_order). */
typedef enum { PAUSE_START, PAUSE_EVENT, PAUSE_WRITE, PAUSE_END, PAUSE_LOST } PauseKind;

static void pauses(Run *r, PauseKind kind, const Lock *want, const Obj *o, const char *path);
static void wrote_in_order(Run *r, const Obj *o, const char *path);
static void read_in_order(Run *r, const Obj *o, const char *path);

static void pair_wrote(Run *r, const Obj *o, const char *path, bool read) {
    Pair *p = r->pair;
    ptrdiff_t at = 0;
    while (at < arrlen(p->log) && (p->log[at].read != read || strcmp(p->log[at].path, path) != 0)) at++;
    if (at < arrlen(p->log)) p->log[at].times++;
    else if (at < WRITES_MAX) arrput(p->log, ((Count){ path, 1, read }));
    if (p->orders) {
        if (!read) wrote_in_order(r, o, path);
        if (!read && !r->apart.on) pauses(r, PAUSE_WRITE, NULL, o, path);
        if (read) read_in_order(r, o, path);
        return;
    }
    if (p->in_inner) {
        ptrdiff_t s = shgeti(p->shared, path);
        if (!others_meet(p, s < 0 ? 0 : p->shared[s].value, r->turn, read) || !stops_anew(r, path, read) || p->writes++ != p->wait_at)
            return;
        p->waits = write_made(r, o, path, &p->waiting);
        p->waiting.read = read;
        if (!r->apart.on) (void)stop(r);
    } else if (p->waits && !p->met && !(read && p->waiting.read) && p->waiting.global == holder_of(o) &&
               strcmp(p->waiting.path, path) == 0) {
        p->met = write_made(r, o, path, &p->second);
        p->second.read = read;
        if (!r->apart.on) (void)stop(r);
    }
}

/* A loop whose rounds are in no order that is known (Apart). That a round
 * comes to a write is only sure when all of them were followed, so the turn
 * waits there at the end of the loop. What the other rounds did by then is not
 * known, and nothing of it is told to the other turn: what they wrote is lost,
 * and none of them used a lock, an atomic or a channel. */
static void rounds_begin(Run *r) {
    Pair *p = r->pair;
    if (!p) return;
    arrsetlen(p->log_before, 0);
    for (ptrdiff_t i = 0; i < arrlen(p->log); i++) arrput(p->log_before, p->log[i]);
    p->waited = p->waits;
    p->had_met = p->met;
}

static void rounds_end(Run *r, bool sure) {
    Pair *p = r->pair;
    if (!p) return;
    if (sure) {
        if ((p->in_inner && p->waits) || p->met) (void)stop(r);
        return;
    }
    arrsetlen(p->log, 0);
    for (ptrdiff_t i = 0; i < arrlen(p->log_before); i++) arrput(p->log, p->log_before[i]);
    p->waits = p->waited;
    p->met = p->had_met;
}

static void turn_body(Run *r, int turn) {
    Pair *p = r->pair;
    r->turn = turn;
    enter_turn(r, &p->rounds, p->of[turn]);
    if (turn_number(r) > p->last) {
        p->last = turn_number(r);
        p->most = r->turns;
    }
    r->round_of = r->loop;
    (void)run_block(r, r->loop->body);
    starts_rest(r);
    r->total += r->steps + 1;
}

/* The other turn runs, until it is about to write. */
static void run_inner(Run *r) {
    Pair *p = r->pair;
    Lock *held = NULL, *mine = NULL;
    r->came_between++;
    for (ptrdiff_t i = 0; i < arrlen(r->held); i++) arrput(held, r->held[i]);
    TurnState outer = turn_aside(r, loop_env(r));
    r->others = held;
    p->in_inner = true;
    turn_body(r, p->inner);
    p->in_inner = false;
    if (p->waits) {
        mine = r->held;
        r->held = NULL;
    }
    turn_back(r, &outer);
    for (ptrdiff_t i = 0; i < arrlen(mine); i++) arrput(r->others, mine[i]);
    arrfree(mine);
    if (!p->waits) (void)stop(r);
}

static void comes_between(Run *r, const Lock *want) {
    Pair *p = r->pair;
    if (r->silent) return;
    if (arrlen(r->waiting) || r->piece) tasks_start(r, want);
    if (p && p->orders) {
        pauses(r, PAUSE_EVENT, want, NULL, NULL);
        return;
    }
    if (!p || p->in_inner || p->inner < 0 || p->waits || r->left || r->declaring) return;
    if (++p->events == p->cut) run_inner(r);
}

/* A turn runs to its end before those that are held against each other. */
static bool run_first(Run *r, long long number) {
    Pair *p = r->pair;
    const Val was = p->of[0];
    if (!round_at(r, &p->rounds, number, !r->drawn, &p->of[0]) || r->left) return false;
    TurnState none = turn_aside(r, loop_env(r));
    p->now = number;
    turn_body(r, 0);
    p->now = -1;
    const bool whole = !r->left;
    turn_back(r, &none);
    p->of[0] = was;
    return whole;
}

/* A new state, before any turn. */
static bool begin_run(Run *r) {
    Pair *p = r->pair;
    forget(r);
    from_start(r);
    p->events = p->writes = 0;
    p->last = -1;
    arrsetlen(p->stops, 0);
    p->in_inner = p->waits = p->met = false;
    if (!rounds_of(r, r->loop, &p->rounds)) return false;
    r->counted = p->rounds.range ? p->rounds.from.kind == V_INT && p->rounds.to.kind == V_INT : p->rounds.list.kind == V_VIEW || r->objs[p->rounds.list.obj].len >= 0;
    p->now = -1;
    if (p->chosen) p->inner = -1;
    for (ptrdiff_t i = 0; p->chosen && i < arrlen(p->after); i++)
        if (!run_first(r, p->after[i])) {
            p->broke = (int)i;
            return false;
        }
    if (p->chosen) arrsetlen(p->log, 0);
    for (p->turns = 0; p->turns < (p->chosen ? p->picked : PAIR_TURNS); p->turns++)
        if (!round_at(r, &p->rounds, p->chosen ? p->pick[p->turns] : p->turns, !r->drawn, &p->of[p->turns])) break;
    return !r->left;
}

/* A third turn runs to its end while another one waits at its write. */
static void run_between(Run *r, int turn) {
    Lock *held = NULL;
    for (ptrdiff_t i = 0; i < arrlen(r->others); i++) arrput(held, r->others[i]);
    TurnState outer = turn_aside(r, loop_env(r));
    r->others = held;
    turn_body(r, turn);
    bool whole = !r->left;
    turn_back(r, &outer);
    if (!whole) (void)stop(r);
}

/* Runs the turn from here to its end, or to where it is left; is it the end? */
static bool run_whole(Run *r, int turn, int inner, int cut) {
    Pair *p = r->pair;
    p->inner = inner;
    p->cut = cut;
    TurnState none = turn_aside(r, loop_env(r));
    if (inner >= 0 && cut == 0) run_inner(r);
    int skip = p->before;
    for (int t = 0, done = 0; !r->left && t < p->turns && done < p->between; t++) {
        if (t == turn || t == inner || skip-- > 0) continue;
        run_between(r, t);
        done++;
    }
    if (!r->left) turn_body(r, turn);
    bool whole = !r->left;
    turn_back(r, &none);
    p->inner = -1;
    return whole;
}

static void note_paths(Pair *p, int turn) {
    for (ptrdiff_t i = 0; i < arrlen(p->log); i++) {
        ptrdiff_t at = shgeti(p->shared, p->log[i].path);
        shput(p->shared, p->log[i].path, (at >= 0 ? p->shared[at].value : 0) | (1 << (turn + (p->log[i].read ? READ_BY : 0))));
    }
}

/* What each turn writes alone, and after others. */
static bool look_at_turns(Run *r, World *w) {
    Pair *p = r->pair;
    p->inner = -1;
    if (!begin_run(r)) {
        r->cut_short = true;
        return false;
    }
    if (p->turns < 2) return false;
    int turns = p->turns;
    p->open = 0;
    for (int t = 0; t < turns; t++) {
        if (t && !begin_run(r)) return false;
        w->whole[t] = run_whole(r, t, -1, 0);
        r->cut_short |= !w->whole[t];
        if (p->reads && !w->whole[t]) p->open |= 1 << t;
        note_paths(p, t);
        w->alone[t] = p->log;
        p->log = NULL;
    }
    for (int back = 0; back < 2; back++) {
        if (!begin_run(r)) return false;
        for (int i = 0; i < turns; i++) {
            int t = back ? turns - 1 - i : i;
            bool whole = run_whole(r, t, -1, 0);
            note_paths(p, t);
            arrsetlen(p->log, 0);
            if (!whole) break;
        }
    }
    for (ptrdiff_t i = 0; i < shlen(p->shared); i++)
        for (int t = 0; t < turns; t++)
            if ((p->shared[i].value & (1 << t)) && others_meet(p, p->shared[i].value, t, false)) return true;
    return false;
}

/* Two turns collided, after others or beside them. Are there as many turns for
 * what was answered? `if at == n - 1`, where each turn took its number `at` under
 * a lock: of two turns none finds that a third one was there before it. */
static bool all_there(Run *r) {
    const Write is = { .turns = r->pair->most, .assumed = r->world, .assumed_count = (int)arrlen(r->world) };
    return (!r->deep || possible(r, &is, &is)) && !never_so(r, &is, &is);
}

/* The turns `outer` and `inner`, after `before` others, and with `between`
 * of them in the middle. False: no more. */
static bool run_against(Run *r, World *w, int outer, int inner, int before, int between) {
    Pair *p = r->pair;
    for (int cut = 0; cut <= (between ? 0 : PAIR_CUTS); cut++) {
        int events = 0;
        for (int at = 0; at < (p->reads ? PAIR_USES : PAIR_WRITES); at++) {
            r->cut_short |= r->total >= STEPS_PAIRS;
            if (r->total >= STEPS_PAIRS || !begin_run(r)) return false;
            int done = 0;
            for (int t = 0; t < p->turns && done < before; t++) {
                if (t == outer || t == inner) continue;
                if (!run_whole(r, t, -1, 0)) return true;
                done++;
            }
            if (done < before) return true;
            p->wait_at = at;
            p->events = p->writes = 0;
            arrsetlen(p->stops, 0);
            p->before = before;
            p->between = between;
            (void)run_whole(r, outer, inner, cut);
            p->between = 0;
            arrsetlen(p->log, 0);
            events = p->events;
            if (!p->waits) break;
            r->some_read |= at == PAIR_USES - 1;
            r->cut_short |= at == PAIR_WRITES - 1 && !p->reads;   /* (what it writes after that is held against nothing) */
            if (!p->met || !all_there(r)) continue;
            bool known = false;
            for (ptrdiff_t i = 0; i < arrlen(w->clashes); i += 2) known |= strcmp(w->clashes[i].path, p->second.path) == 0;
            if (known) continue;
            if (p->chosen) p->waiting.turns = p->second.turns = p->most;   /* (as many as ran by then: from_way) */
            bool swap = p->waiting.turn > p->second.turn;
            arrput(w->clashes, swap ? p->second : p->waiting);
            arrput(w->clashes, swap ? p->waiting : p->second);
            if (arrlen(r->world) == 0 || arrlen(w->clashes) >= 8) return false;
        }
        if (events < cut) return true;    /* it has no such place */
        r->cut_short |= !between && cut == PAIR_CUTS && events > cut;   /* (nor was it tried at the places after that) */
    }
    return true;
}

static void run_pairs(Run *r, World *w) {
    Pair *p = r->pair;
    shfree(p->shared);
    if (!look_at_turns(r, w)) return;
    int turns = p->turns;
    for (int others = 0; others + 2 <= turns; others++)
        for (int between = 0; between <= others; between++)
            for (int outer = 0; outer < turns; outer++)
                for (int inner = 0; inner < turns; inner++)
                    if (outer != inner && !run_against(r, w, outer, inner, others - between, between)) return;
}

/* Is it only whether the turn writes at all that is up to the answers? With
 * each other one it writes the place too, or nothing in its stead. */
static bool in_no_other_place(const World *all, const World *w, int turn, const char *path) {
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        const World *o = &all[i];
        if (o == w || (o->empty && !w->empty) || times_in(o->alone[turn], path)) continue;
        if (!o->whole[turn]) return false;
        for (ptrdiff_t k = 0; k < arrlen(o->alone[turn]); k++)
            if (times_in(w->alone[turn], o->alone[turn][k].path) < o->alone[turn][k].times) return false;
    }
    return true;
}

/* Is there a world where the turn writes the place, and no other one meets it
 * there? */
static bool meets_no_other(const World *all, const World *w, const Write *a) {
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        bool met = &all[i] == w || !times_in(all[i].alone[a->turn], a->path);
        for (ptrdiff_t k = 0; !met && k < arrlen(all[i].clashes); k++) met = strcmp(all[i].clashes[k].path, a->path) == 0;
        if (!met) return true;
    }
    return false;
}

static void run_worlds(Run *r, bool reads, Iron_TurnClash **out) {
    Pair pair;
    World *all = NULL;
    memset(&pair, 0, sizeof(pair));
    pair.reads = reads;
    r->pair = &pair;
    r->worlds = r->joint = true;
    r->total = r->ways = 0;
    r->steps_max = STEPS_PAIR;
    r->some_read = false;
    arrsetlen(r->world, 0);
    long long values[PAIR_TURNS];
    bool every = true, ended;
    do {
        World w;
        memset(&w, 0, sizeof(w));
        run_pairs(r, &w);
        ended = r->total < STEPS_PAIRS || arrlen(w.clashes);
        w.empty = held_nothing(r->world, arrlen(r->world));
        every &= arrlen(w.clashes) > 0 || (w.empty && !reads);
        arrput(all, w);
    } while (ended && next_world(r));
    for (int t = 0; t < PAIR_TURNS; t++) values[t] = t < pair.turns && pair.of[t].kind == V_INT ? pair.of[t].n : t;
    for (ptrdiff_t i = 0; i < arrlen(all) && !arrlen(*out); i++)
        for (ptrdiff_t k = 0; k < arrlen(all[i].clashes) && !arrlen(*out); k += 2) {
            const Write *a = &all[i].clashes[k], *b = &all[i].clashes[k + 1];
            bool sure = every && ended;
            if (!sure && reads) continue;
            /* A setting that is made before the loop, as `mode.set(1)` is. */
            if (!sure && r->set_by_hand) continue;
            if (!sure && (asks_type(a) || asks_type(b) || may_deny(a->assumed, a->assumed_count) || may_deny(b->assumed, b->assumed_count))) continue;
            if (!sure && holds_one(a->assumed, a->assumed_count) && meets_no_other(all, &all[i], a)) continue;   /* (in_doubt) */
            if (!sure && strcmp(a->path, a->global_name) == 0) sure = within(a, b) || within(b, a);
            else if (!sure) sure = ended && share_answers(r, a, b) && in_no_other_place(all, &all[i], a->turn, a->path) &&
                                   in_no_other_place(all, &all[i], b->turn, b->path);
            if (!sure) continue;
            report(r, a, b, values[a->turn], values[b->turn], out);
            if (arrlen(*out)) r->met[0] = *a, r->met[1] = *b;
        }
    r->none_met = reads && ended && !r->cut_short && !r->some_read ? pair.turns : 0;
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        if (arrlen(all[i].clashes)) r->none_met = 0;
        for (int t = 0; t < pair.turns; t++)
            if (!all[i].whole[t]) r->none_met = 0;
        for (int t = 0; t < PAIR_TURNS; t++) arrfree(all[i].alone[t]);
        arrfree(all[i].clashes);
    }
    arrfree(all);
    shfree(pair.shared);
    arrfree(pair.log);
    arrfree(pair.log_before);
    arrfree(pair.stops);
    r->pair = NULL;
    r->worlds = r->joint = false;
}

/* Takes back what run_worlds reported of `met` when no way to the loop leads there. */
static void take_back(Run *r, const Write *met, Iron_TurnClash **out) {
    if (!arrlen(*out) || !never_on_paths(r, &met[0], &met[1])) return;
    set_aside(r, &met[0], &met[1]);
    arrsetlen(*out, 0);
}

/* When other code changes a lock, an atomic or a global that the turns ask,
 * any value may be there when the loop starts. Many of them never are: a
 * count of free places is not set to what makes the turns collide. So the
 * turns must collide from the declared values as well. Where they do then is what
 * is told: it may be another element of the list (`P[y]`, `y` read under a lock). */
static void against_each_other(Run *r, bool reads, Iron_TurnClash **out) {
    Iron_TurnClash *found = NULL, *again = NULL;
    r->unsure = r->set_by_hand = false;
    run_worlds(r, reads, &found);
    const Write met[2] = { r->met[0], r->met[1] };
    /* (The second reading knows what is so much more than the first value, and
     * so more of what never is there.) */
    const bool declared = r->unsure || r->deep;
    if (arrlen(found) && declared) {
        r->trusts = true;
        run_worlds(r, reads, &again);
        r->trusts = false;
    }
    if (arrlen(found) && (!declared || (arrlen(again) && again[0].global == found[0].global && strcmp(again[0].name, found[0].name) == 0)))
        arrput(*out, declared ? again[0] : found[0]);
    take_back(r, met, out);
    if (declared) take_back(r, r->met, out);
    arrfree(found);
    arrfree(again);
}

/* The same from what `main` did before the loop, where that is known. */
static void against_after_main(Run *r, bool reads, Iron_TurnClash **out) {
    r->unsure = r->set_by_hand = r->cut_short = false;
    r->trusts = true;
    const bool unsaid = r->unsaid;
    r->unsaid = false;
    run_worlds(r, reads, out);
    r->cut_short |= arrlen(*out) > 0;   /* (one that is taken back ended it) */
    take_back(r, r->met, out);
    if (!reads) {
        r->ended |= !r->cut_short;
        r->told = !r->cut_short && !r->unsaid && times_come(r) == 1;   /* (this is what the first call finds) */
    }
    r->unsaid = unsaid || (r->unsaid && !reads);
    r->trusts = false;
}

static bool never_together(Run *r);

static void turn_against_turn(Run *r, Iron_TurnClash **out) {
    bool main_known = run_main(r);
    if (main_known) against_after_main(r, false, out);
    bool leaves = r->leaves;
    if (main_known && !arrlen(*out)) {
        against_after_main(r, true, out);
        r->none_after_main = r->none_met;
    }
    if (main_known && !arrlen(*out) && !r->was.known) {
        r->was = r->start;
        r->was_ordered = r->one_order;
        memset(&r->start, 0, sizeof(r->start));
    }
    if (main_known) free_start(r);
    if (arrlen(*out) || !leaves) return;
    against_each_other(r, false, out);
    if (arrlen(*out) && never_together(r)) arrsetlen(*out, 0);
    if (!arrlen(*out)) against_each_other(r, true, out);
    if (arrlen(*out) && never_together(r)) arrsetlen(*out, 0);
}

/* ── The loop ────────────────────────────────────────────────────────────── */

/* A turn that is never looked at is one after the first TURNS_MAX, or TURNS_DEEP: `if i
 * >= 300`. The numbers that the program names say which of these do something else
 * than the ones before them (#4203). */

typedef struct { long long *numbers; } Named;

static bool named_visit(Iron_Visitor *v, Iron_Node *n) {
    Named *in = v->ctx;
    long long is;
    if (n->kind != IRON_NODE_INT_LIT || !iron_turn_literal(((const Iron_IntLit *)n)->value, &is) || is < 2 || arrlen(in->numbers) >= LATE_MAX) return true;
    for (ptrdiff_t i = 0; i < arrlen(in->numbers); i++)
        if (in->numbers[i] == is) return true;
    arrput(in->numbers, is);
    return true;
}

/* `number`: what the loop variable is. */
static void late_turn(Run *r, long long number) {
    long long turn;
    if (__builtin_sub_overflow(number, r->first, &turn) || turn < TURNS_MAX || (r->turn_count >= 0 && turn >= r->turn_count) || turn >= INT_MAX || arrlen(r->late) >= LATE_MAX) return;
    for (ptrdiff_t i = 0; i < arrlen(r->late); i++)
        if (r->late[i] == turn) return;
    arrput(r->late, turn);
}

/* What the number `i` of a turn alone says that the expression is; false: it is up to more. */
static bool told_by_turn(const Iron_ForStmt *loop, const Iron_Node *e, long long i, long long *n, int depth) {
    if (!e || depth > 8) return false;
    if (e->kind == IRON_NODE_INT_LIT) return constant(e, n, 0);
    if (e->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (d == (const Iron_Node *)loop && sym->name && strcmp(sym->name, loop->var_name) == 0) {
            *n = i;
            return true;
        }
        const Iron_ValDecl *v = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
        return v && v->binding_count == 0 && told_by_turn(loop, v->init, i, n, depth + 1);
    }
    const Iron_BinaryExpr *b = e->kind == IRON_NODE_BINARY ? (const Iron_BinaryExpr *)e : NULL;
    long long x, y;
    if (!b || !is_int(type_of(b->left)) || !told_by_turn(loop, b->left, i, &x, depth + 1) || !told_by_turn(loop, b->right, i, &y, depth + 1)) return false;
    switch ((int)b->op) {
        case IRON_TOK_EQUALS:     *n = x == y; return true;
        case IRON_TOK_NOT_EQUALS: *n = x != y; return true;
        case IRON_TOK_LESS:       *n = x < y; return true;
        case IRON_TOK_LESS_EQ:    *n = x <= y; return true;
        case IRON_TOK_GREATER:    *n = x > y; return true;
        case IRON_TOK_GREATER_EQ: *n = x >= y; return true;
        default: return iron_turn_calculated((int)b->op, x, y, type_of(e), n);
    }
}

typedef struct { const Iron_ForStmt *loop; const Iron_Node *all[ASKED_MAX]; int count; } Asked;

static bool asked_visit(Iron_Visitor *v, Iron_Node *n) {
    Asked *in = v->ctx;
    const Iron_Type *t = n->kind == IRON_NODE_BINARY ? type_of(n) : NULL;
    long long is;
    if (t && t->kind == IRON_TYPE_BOOL && in->count < ASKED_MAX && !constant(n, &is, 0) && told_by_turn(in->loop, n, 1, &is, 0)) in->all[in->count++] = n;
    return true;
}

/* `if i * i > 100000`: no number of the program is near the first such turn. Where the
 * number of the turn alone tells its conditions, the first two turns for which they
 * are told like that, and not as in others, are looked at (#4215). */
static void turns_apart(Run *r) {
    Asked in = { .loop = r->loop };
    Iron_Visitor v = { &in, asked_visit, NULL };
    if (!builtin_range(r->loop->iterable)) return;
    iron_ast_walk(r->loop->body, &v);
    if (!in.count) return;
    struct { uint32_t key; int value; } *seen = NULL;   /* stb_ds: how many turns have these answers */
    const long long most = ASKED_ALL / in.count;
    for (long long t = 0; t < most && (r->turn_count < 0 || t < r->turn_count) && arrlen(r->late) < LATE_MAX / 2; t++) {
        uint32_t answers = 0;
        long long i, is;
        if (__builtin_add_overflow(r->first, t, &i)) break;
        for (int k = 0; k < in.count; k++) answers |= (uint32_t)(!told_by_turn(r->loop, in.all[k], i, &is, 0) ? 2 : is != 0) << (2 * k);
        const int before = hmget(seen, answers);
        if (before >= 2) continue;
        hmput(seen, answers, before + 1);
        late_turn(r, i);
    }
    hmfree(seen);
}

static void late_turns(Run *r) {
    if (r->late_known) return;
    r->late_known = true;
    if (r->turn_count >= 0 && r->turn_count <= TURNS_MAX) return;
    turns_apart(r);
    Named in = { NULL };
    Iron_Visitor v = { &in, named_visit, NULL };
    const Iron_Node *home = home_of(r, (const Iron_Node *)r->loop);
    iron_ast_walk(r->loop->body, &v);
    if (home) iron_ast_walk((Iron_Node *)home, &v);
    for (int i = 0; r->program && i < r->program->decl_count; i++) {
        Iron_Node *d = r->program->decls[i];
        if (d && !iron_borrow_decl_is_foreign(d) && iron_stdlib_origin_classify(d->span.filename) != 1) iron_ast_walk(d, &v);
    }
    const long long *n = in.numbers;
    if (r->turn_count >= 0)
        for (int k = 1; k <= 2; k++) late_turn(r, r->first + r->turn_count - k);
    for (ptrdiff_t i = 0; i < arrlen(n); i++)
        for (int by = -2; by <= 2; by++) late_turn(r, n[i] + by);
    for (ptrdiff_t i = 0; i < arrlen(n); i++) {   /* `i % 300 == 299`, `i * 2 > 600`, `i / 100 == 3` */
        long long is;
        if (n[i] < INT_MAX) late_turn(r, 2 * n[i] - 1), late_turn(r, 2 * n[i]), late_turn(r, 2 * n[i] + 1);
        late_turn(r, n[i] / 2), late_turn(r, n[i] / 2 + 1);
        for (ptrdiff_t k = 0; k < i; k++)
            if (!__builtin_mul_overflow(n[i], n[k], &is)) late_turn(r, is), late_turn(r, is + 1 - (is == LLONG_MAX));
    }
    arrfree(in.numbers);
}

static long long *value_of_turn(Run *r, long long *values, int turn) {
    for (ptrdiff_t i = 0; turn >= r->turns_max && i < arrlen(r->late); i++)
        if (r->late[i] == turn) return &r->late_value[i];
    return &values[turn < TURNS_DEEP ? turn : 0];
}

/* The turn after this one that is looked at, -1: none. */
static int next_turn(Run *r, int turn) {
    if (turn + 1 < r->turns_max) return turn + 1;
    int next = -1;
    if (r->beyond == 0) return -1;   /* (there are no more than those) */
    late_turns(r);
    for (ptrdiff_t i = 0; i < arrlen(r->late); i++)
        if (r->late[i] > turn && (next < 0 || r->late[i] < next)) next = (int)r->late[i];
    return next;
}

/* Each turn on its own, a few ways of it. */
/* `work(W(p), W(p))`: each of two turns that copy `a` and `b` writes `a.p.n` and `b.p.n`, and
 * these are one place. So may two locks be two, that are parameters. Which it is, `main` says
 * (from_main). Only the last part of the two names has to be the same. Two parts of one place,
 * `a.p.xs[1]` and how many there are, are two whatever `main` gives. */
typedef struct { const char *path, *global; size_t part; int turn; bool wrote, turns, paths; } Twin;
typedef struct { char *key; Twin value; } TwinMap;

static void look_for_twins(Run *r, TwinMap **all, const Write *w) {
    const char *last = w->path, *part = w->path;
    for (const char *p = w->path; *p; p++)
        if (*p == '.' || *p == '[' || *p == '#') last = *p == '.' ? p : "[", part = p;
    const size_t before = (size_t)(part - w->path);
    const ptrdiff_t at = shgeti(*all, last);
    if (at < 0) {
        shput(*all, last, ((Twin){ .path = w->path, .part = before, .global = w->global_name, .turn = w->turn, .wrote = !w->read }));
        return;
    }
    Twin *is = &(*all)[at].value;
    is->wrote |= !w->read;
    is->turns |= is->turn != w->turn;
    is->paths |= strcmp(is->path, w->path) != 0 && !(is->part == before && strncmp(is->path, w->path, before) == 0 && strcmp(is->global, w->global_name) == 0);
    r->two_names |= is->wrote && is->turns && is->paths;
}

/* Is it only by locks that may be others that the two do not meet? */
static bool by_other_locks(const Write *a, const Write *b) {
    for (int i = 0; i < a->held_count; i++)
        for (int k = 0; k < b->held_count; k++)
            if (same_name(&a->held[i], &b->held[k]) && one_lock(&a->held[i], &b->held[k], false)) return false;
    return true;
}

static void on_their_own(Run *r, long long *values, Iron_TurnClash **out) {
    int *next = NULL;        /* stb_ds, beside `writes`: an earlier one of the same place, or -1 */
    PathMap *last = NULL;    /* stb_ds */
    TwinMap *alike = NULL;  /* stb_ds */
    hmfree(r->comes);
    const long long most = r->long_turns ? 3LL * STEPS_LONG : r->deep ? STEPS_DEEP : STEPS_LOOP;
    int turns = 0;           /* of the first ones, that were followed */
    for (int t = 0; t >= 0 && r->total < (t < r->turns_max ? most : 2 * most); t = next_turn(r, t)) {
        r->turn = t;
        int first = (int)arrlen(r->writes);
        r->ways = 0;
        if (!run_turn(r, value_of_turn(r, values, r->turn))) {
            r->leaves |= r->turn == 0;   /* (what the loop goes over may be known from what `main` did) */
            break;
        }
        const ptrdiff_t way = arrlen(r->followed) - 1;
        if (r->weighs && r->turn == 0) (void)all_followed(r, &r->turns);
        bool more = other_way(r, arrlen(r->assumed), r->bits);
        while (more && (!r->deep || r->total < (r->turn < r->turns_max ? most : 2 * most)) && run_turn(r, value_of_turn(r, values, r->turn))) more = other_way(r, arrlen(r->assumed), r->bits);
        if (r->deep && more) {   /* what it does on the other ways is not known */
            r->proved = false;
            arrsetlen(r->writes, first);
            break;
        }
        bool whole = true;
        for (ptrdiff_t i = way; i < arrlen(r->followed); i++) whole &= r->followed[i].whole;
        r->ended |= whole;
        r->proved &= whole;
        for (ptrdiff_t i = first; i < arrlen(r->writes); i++) {
            const Write *w = &r->writes[i];
            ptrdiff_t at = shgeti(last, w->path);
            int before = at >= 0 ? last[at].value : -1;
            arrput(next, before);
            shput(last, w->path, (int)i);
            if (r->reads) look_for_twins(r, &alike, w);
            for (int k = before; k >= 0; k = next[k]) {
                const Write *o = &r->writes[k];
                if (o->turn == w->turn || (o->read && w->read) || o->global != w->global || strcmp(o->global_name, w->global_name) != 0) continue;
                if (!can_meet(o, w)) {
                    r->two_names |= r->reads && by_other_locks(o, w);
                    continue;
                }
                r->not_ever = false;
                if (!both_happen(r, o, w)) {
                    r->proved &= r->not_ever;
                    const bool apart = asked_else(o, w) || asked_else(w, o);
                    r->asks_more |= !r->deep && apart;
                    r->asks_apart |= apart || o->assumed_count || w->assumed_count;
                    continue;
                }
                report(r, o, w, *value_of_turn(r, values, o->turn), *value_of_turn(r, values, w->turn), out);
                break;
            }
        }
        turns += t < r->turns_max;
    }
    r->ended |= turns < 2 && r->counted;
    r->proved &= turns > 0 && r->total < STEPS_DEEP && (!r->weighs || all_followed(r, &r->turns));
    hmfree(r->comes);
    shfree(last);
    shfree(alike);
    arrfree(next);
}

static void start_over(Run *r) {
    arrsetlen(r->writes, 0);
    arrsetlen(r->followed, 0);
    r->total = 0;
}

static void each_on_its_own(Run *r, long long *values, Iron_TurnClash **out) {
    on_their_own(r, values, out);
    /* A later turn may have asked for an entry of what an earlier one copied. */
    for (ptrdiff_t named = 0, k = 0; k < 2 && !arrlen(*out) && r->whole_used && arrlen(r->asked_for) > named; k++) {
        named = arrlen(r->asked_for);
        start_over(r);
        on_their_own(r, values, out);
    }
}

static void read_deep(Run *r, bool deep) {
    r->deep = deep;
    r->bits = deep ? WAYS_DEEP : WAYS_BITS;
}

/* One turn writes what another one only reads (#4251): the same, with the reads of each
 * turn. What is said of the loop (Run.told and the others) is about what it writes. */
static void once_more(Run *r, bool reads, long long *values, Iron_TurnClash **out) {
    const bool ended = r->ended, unsaid = r->unsaid, told = r->told, leaves = r->leaves, apart = r->asks_apart, proved = r->proved, withheld = r->withheld, more = r->asks_more;
    const Iron_Node ***quiet = r->quiet;
    r->quiet = NULL;
    r->reads = reads;
    r->asks_more = false;
    for (int deep = 0; deep < 2 && !arrlen(*out) && (!deep || r->asks_more); deep++) {
        read_deep(r, deep);
        start_over(r);
        each_on_its_own(r, values, out);
    }
    read_deep(r, false);
    if (!arrlen(*out) && r->asks && !r->long_turns) in_every_world(r, values, out);
    r->reads = false;
    r->quiet = quiet;
    r->ended = ended, r->unsaid = unsaid, r->told = told, r->leaves = leaves, r->asks_apart = apart, r->proved = proved, r->withheld = withheld, r->asks_more = more;
}

static void reads_on_their_own(Run *r, long long *values, Iron_TurnClash **out) {
    r->too_long = false;
    once_more(r, true, values, out);
    if (arrlen(*out) || !r->too_long) return;
    r->long_turns = true;
    r->steps_max = STEPS_LONG;
    for (int reads = 0; reads < 2 && !arrlen(*out); reads++) once_more(r, reads, values, out);
    r->steps_max = STEPS_TURN;
    r->long_turns = false;
}

static bool never_together(Run *r);
typedef struct { Run *r; bool may; } MayRunBlocks;

/* May a statement of the loop run a block, or a function of the program that does? And does one
 * call a built-in method of a field, `b.p.xs.len()`? Only then is the answer asked for. */
static bool may_run_visit(Iron_Visitor *v, Iron_Node *n) {
    MayRunBlocks *m = v->ctx;
    const Iron_Node *to = n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ? iron_borrow_call_target(m->r->table, n) : NULL;
    m->may |= runs_blocks(m->r, type_of(n)) || (to ? !iron_borrow_decl_is_foreign(to) : n->kind == IRON_NODE_CALL);
    return !m->may;
}

typedef struct { Run *r; const Iron_Node **seen; bool plain; } PlainSteps;   /* `seen` (stb_ds): functions and blocks that were looked at */

/* A number that the turn alone tells: of its own number, of the round of a loop over a range, and literals. */
static bool plain_number(const Run *r, const Iron_Node *e, int depth) {
    e = without_address(e);
    if (!e || depth > 8) return false;
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_BOOL_LIT: return true;
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            return d && d->kind == IRON_NODE_FOR && (d == (const Iron_Node *)r->loop || !((const Iron_ForStmt *)d)->is_parallel) && is_int(type_of(e));
        }
        case IRON_NODE_UNARY: return plain_number(r, ((const Iron_UnaryExpr *)e)->operand, depth + 1);
        case IRON_NODE_BINARY: return plain_number(r, ((const Iron_BinaryExpr *)e)->left, depth + 1) && plain_number(r, ((const Iron_BinaryExpr *)e)->right, depth + 1);
        default: return false;
    }
}

/* `println`, and not the value of a name. */
static bool calls_built_in(const Iron_BorrowSummaries *table, const Iron_Node *n) {
    const Iron_Node *of = n->kind == IRON_NODE_CALL && !iron_borrow_call_target(table, n) ? ((const Iron_CallExpr *)n)->callee : NULL;
    const Iron_Symbol *sym = of && of->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)of)->resolved_sym : NULL;
    return sym && sym->sym_kind == IRON_SYM_FUNCTION && !is_task(type_of(n));
}

/* It comes to no place that another turn has, so whether it is done is the same to them. */
static bool own_visit(Iron_Visitor *v, Iron_Node *n) {
    PlainSteps *s = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_BOOL_LIT: case IRON_NODE_STRING_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_NULL_LIT:
        case IRON_NODE_INTERP_STRING: case IRON_NODE_UNARY: case IRON_NODE_BINARY: case IRON_NODE_BLOCK: case IRON_NODE_IF:
        case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: case IRON_NODE_ASSIGN: case IRON_NODE_TYPE_ANNOTATION:
            break;
        case IRON_NODE_IDENT: {
            const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
            s->plain &= sym && (sym->sym_kind == IRON_SYM_FUNCTION || (sym->decl_node && !is_global(sym->decl_node) && is_scalar(type_of(n))));
            break;
        }
        case IRON_NODE_CALL: s->plain &= calls_built_in(s->r->table, n); break;
        default: s->plain = false;
    }
    return s->plain;
}

static bool is_own(Run *r, const Iron_Node *e) {
    PlainSteps s = { r, NULL, true };
    Iron_Visitor in = { &s, own_visit, NULL };
    if (e) iron_ast_walk((Iron_Node *)e, &in);
    return s.plain;
}

/* Does the turn come to the same places whatever the others do in the meantime? Only then is it
 * enough to run each two of them against each other. Nothing but these kinds of steps, here, in
 * the functions that it calls and in the blocks of its values. */
static bool plain_visit(Iron_Visitor *v, Iron_Node *n) {
    PlainSteps *s = v->ctx;
    if (!s->plain) return false;
    const Iron_Node **run = s->r->blocks ? iron_borrow_end_blocks_of(type_of(n)) : NULL;
    const Iron_Node *to = NULL;
    switch ((int)n->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_BOOL_LIT: case IRON_NODE_STRING_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_NULL_LIT:
        case IRON_NODE_INTERP_STRING: case IRON_NODE_UNARY: case IRON_NODE_FIELD_ACCESS: case IRON_NODE_IDENT:
        case IRON_NODE_BLOCK: case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: case IRON_NODE_ASSIGN: case IRON_NODE_RETURN:
        case IRON_NODE_PARAM: case IRON_NODE_TYPE_ANNOTATION: case IRON_NODE_ARRAY_LIT: case IRON_NODE_RC:
            break;
        case IRON_NODE_CONSTRUCT: to = iron_borrow_call_target(s->r->table, n); break;
        case IRON_NODE_BINARY: {   /* (the right side of `and` may not be come to) */
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)n;
            if (b->op == (Iron_OpKind)IRON_TOK_AND || b->op == (Iron_OpKind)IRON_TOK_OR) s->plain = plain_number(s->r, n, 0);
            break;
        }
        case IRON_NODE_INDEX: s->plain = plain_number(s->r, ((const Iron_IndexExpr *)n)->index, 0); break;
        case IRON_NODE_IF: {
            const Iron_IfStmt *f = (const Iron_IfStmt *)n;
            s->plain = plain_number(s->r, f->condition, 0);
            for (int i = 0; i < f->elif_count; i++) s->plain &= plain_number(s->r, f->elif_conds[i], 0);
            s->plain |= !f->elif_count && is_own(s->r, f->body) && is_own(s->r, f->else_body);
            break;
        }
        case IRON_NODE_FOR: {
            const Iron_ForStmt *f = (const Iron_ForStmt *)n;
            const Iron_CallExpr *c = f->iterable && f->iterable->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)f->iterable : NULL;
            s->plain = !f->is_parallel;
            for (int i = 0; c && i < c->arg_count; i++) s->plain &= plain_number(s->r, c->args[i], 0);
            if (!c) s->plain &= is_own(s->r, f->body);   /* (how many rounds there are is up to the others) */
            break;
        }
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: {
            /* (a lock or an atomic gives a number, which no step here asks for; a channel may wait) */
            if (n->kind == IRON_NODE_METHOD_CALL && orders(type_of(((const Iron_MethodCallExpr *)n)->object))) {
                s->plain = !named_sync(type_of(((const Iron_MethodCallExpr *)n)->object), "Channel");
                break;
            }
            to = iron_borrow_call_target(s->r->table, n);
            const Iron_Node *of = n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : NULL;
            if (!to && of) s->plain = calls_built_in(s->r->table, n);
            for (int i = 0; i < (of ? ((const Iron_CallExpr *)n)->arg_count : ((const Iron_MethodCallExpr *)n)->arg_count); i++) {
                const Iron_Node *arg = of ? ((const Iron_CallExpr *)n)->args[i] : ((const Iron_MethodCallExpr *)n)->args[i];
                /* (which element or entry is asked for) */
                if (!of && !to && is_scalar(type_of(arg))) s->plain &= plain_number(s->r, arg, 0) || arg->kind == IRON_NODE_STRING_LIT;
                s->plain &= !arg || bare(type_of(arg)) == NULL || bare(type_of(arg))->kind != IRON_TYPE_FUNC;
            }
            break;
        }
        default: s->plain = false;
    }
    for (ptrdiff_t i = -1; i < arrlen(run) && s->plain; i++) {
        const Iron_Node *in = i < 0 ? to : run[i];
        const Iron_Node *body = !in ? NULL
                                : in->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)in)->body
                                : in->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)in)->body : NULL;
        if (!in || iron_borrow_decl_is_foreign(in)) continue;
        if (!body) {
            s->plain = false;
            break;
        }
        if (among_nodes(s->seen, in)) continue;
        arrput(s->seen, in);
        Iron_Visitor at = { s, plain_visit, NULL };
        iron_ast_walk((Iron_Node *)body, &at);
    }
    return s->plain;
}

static bool has_plain_steps(Run *r) {
    PlainSteps s = { r, NULL, true };
    Iron_Visitor in = { &s, plain_visit, NULL };
    iron_ast_walk(r->loop->body, &in);
    arrfree(s.seen);
    return s.plain;
}

/* Is it told of each turn what it writes and what it reads, so that a loop in which no two
 * of them were seen to meet has no race? Every turn was followed on its own to its end, and no
 * two that do something to one place were taken apart by what they ask; or every order of
 * their steps was, from each way to the loop, or each two turns were run against each other
 * from what `main` surely leaves there and nothing that they do is up to a third one. */
static bool all_is_told(Run *r, long long *values) {
    if (!r->blocks) return true;
    MayRunBlocks m = { r, false };
    Iron_Visitor in = { &m, may_run_visit, NULL };
    iron_ast_walk(r->loop->body, &in);
    if (!m.may) return true;
    Iron_TurnClash *none = NULL;
    const bool more = r->asks_more, apart = r->asks_apart, leaves = r->leaves, unsaid = r->unsaid, ended = r->ended, proved = r->proved, withheld = r->withheld, told = r->told, cut = r->cut_short;
    const Iron_Node ***quiet = r->quiet;
    r->quiet = NULL;
    r->asks_more = r->asks_apart = r->leaves = r->cut_short = r->two_names = false;
    r->reads = true;
    start_over(r);
    each_on_its_own(r, values, &none);
    r->reads = false;
    const bool all = !arrlen(none) && !r->asks_more && !r->asks_apart && !r->leaves && !r->two_names && !r->cut_short && r->turn_count >= 0 && r->turn_count <= TURNS_MAX;
    arrfree(none);
    r->quiet = quiet;
    r->asks_more = more, r->asks_apart = apart, r->leaves = leaves, r->unsaid = unsaid, r->ended = ended, r->proved = proved, r->withheld = withheld, r->told = told, r->cut_short = cut;
    if (all) return true;
    if (r->none_after_main && r->turn_count >= 0 && r->turn_count <= r->none_after_main && has_plain_steps(r)) return true;
    return never_together(r);
}

/* The turns with one answer for all of them, and in one state. */
static void together(Run *r, long long *values, Iron_TurnClash **out) {
    const bool leaves = r->leaves;
    if (!arrlen(*out) && r->asks) in_every_world(r, values, out);
    r->leaves = leaves;
    if (!arrlen(*out) && (leaves || r->asks || r->vague)) turn_against_turn(r, out);
}

/* ── From each way to the loop ───────────────────────────────────────────── */

/* The readings before this one follow each turn on its own, with nothing told of
 * what others leave in a lock or an atomic, or the first PAIR_TURNS from what a
 * `main` left of which all is known. Here two turns are run against each other from
 * what each way to the loop left (#4203), after turns that change what they find.
 * Which two is looked up: those that write one place. They race when there are
 * values for which the program comes that way and gets the answers. */

/* Are there values for which the program comes this way? */
static bool way_is_possible(Run *r, Path *w) {
    if (w->possible) return w->possible > 0;
    w->possible = -1;
    for (ptrdiff_t i = 0; i < arrlen(w->assumed); i++) {
        if (!w->about[i]) continue;   /* (it is not told of what it was calculated, and taken to be so) */
        Claims c = { .count = 0, .all = true };
        unsigned *by = NULL;
        (void)claim_answer(r, &c, &w->assumed[i]);
        for (ptrdiff_t k = 0; k < arrlen(c.places); k++) arrput(by, 3u);
        const bool is = on_path(r, &c, by, w, false) == IRON_CLAIMS_MEET;
        arrfree(by);
        arrfree(c.places);
        if (!is) return false;
    }
    w->possible = 1;
    return true;
}

/* May what was answered be so when the program comes this way, with as many turns
 * as ran? */
static bool so_on_way(Run *r, Path *w, const Turns *turns) {
    const Write is = { .turns = *turns, .assumed = r->world, .assumed_count = (int)arrlen(r->world) };
    if (!few_enough(&is, &is) || asks_type(&is) || may_deny(is.assumed, is.assumed_count) || !way_is_possible(r, w)) return false;
    for (int i = 0; i < is.assumed_count; i++)   /* (`x > 1.5`: of such two it is not told whether both can be so) */
        for (ptrdiff_t k = 0; is.assumed[i].ask == ASK_YES && k < arrlen(w->assumed); k++)
            if ((is.assumed[i].mask & w->assumed[k].mask) && !w->about[k]) return false;
    Claims c = { .count = 0 };
    bool extra[2][ASSUMED_MAX] = { { false } };
    unsigned *by = NULL;   /* stb_ds */
    claims_of(r, &is, &is, &c, extra);
    for (ptrdiff_t i = 0; i < arrlen(c.places); i++) arrput(by, 3u);
    const bool so = c.all && (c.count == 0 || on_path(r, &c, by, w, false) == IRON_CLAIMS_MEET);
    arrfree(by);
    arrfree(c.places);
    return so;
}

static int may_be_so(Run *r, const Assumed *x, bool value) {
    Claims c = { .count = 0, .all = true };
    Assumed is = *x;
    is.value = value;
    unsigned *by = NULL;   /* stb_ds */
    int may = -1;
    if (arrlen(r->world) < ASSUMED_MAX && claim_answer(r, &c, &is)) {
        for (ptrdiff_t i = 0; i < arrlen(r->world); i++) (void)claim_answer(r, &c, &r->world[i]);
        for (ptrdiff_t i = 0; i < arrlen(c.places); i++) arrput(by, 3u);
        may = !c.all ? -1 : on_path(r, &c, by, (Path *)r->way, false) != IRON_CLAIMS_NEVER;
    }
    arrfree(by);
    arrfree(c.places);
    return may;
}

typedef struct { const char *path; long long turn; bool read; } Writer;

/* What one start is looked at with: `wrote`, all that any turn wrote until now, and
 * whether a turn wrote more after others than it does alone (`stirs`). */
typedef struct { long long *setters; Writer *wrote; bool stirs, any; int most; } Looks;   /* stb_ds; `any`: a turn left something else under a lock, or began to */

/* The turn `k` of those that are looked at, without the ones that ran before; -1: none. */
static long long nth_turn(const Run *r, int k) {
    const Pair *p = r->pair;
    const ptrdiff_t late = arrlen(r->late);
    for (long long t = 0; t < WAY_TURNS + arrlen(p->after) + late; t++) {
        const ptrdiff_t of = t - WAY_TURNS - arrlen(p->after);
        const long long is = of < 0 ? t : r->late[of];
        bool ran = false;
        for (ptrdiff_t i = 0; i < arrlen(p->after) && !ran; i++) ran = p->after[i] == is;
        if (!ran && k-- == 0) return is;
    }
    return -1;
}

/* The turns that were picked, against each other. */
static bool picked_meet(Run *r, Path *w, Iron_TurnClash **out) {
    Pair *p = r->pair;
    World is;
    memset(&is, 0, sizeof(is));
    run_pairs(r, &is);
    for (ptrdiff_t i = 0; i + 1 < arrlen(is.clashes) && !arrlen(*out); i += 2) {
        const Write *a = &is.clashes[i], *b = &is.clashes[i + 1];
        if (!so_on_way(r, w, &a->turns)) continue;
        const Val x = p->of[a->turn], y = p->of[b->turn];
        report(r, a, b, x.kind == V_INT ? x.n : p->pick[a->turn], y.kind == V_INT ? y.n : p->pick[b->turn], out);
    }
    for (int t = 0; t < PAIR_TURNS; t++) arrfree(is.alone[t]);
    arrfree(is.clashes);
    return arrlen(*out) > 0;
}

/* Runs each turn alone after `p->after`, and those that write one place against each
 * other. `looks->setters`: the turns that leave something else under a lock. They are looked
 * for when nothing ran before (`first`), and one may come between the two. */
static bool turns_from_way(Run *r, Path *w, bool first, Looks *looks, Iron_TurnClash **out) {
    Pair *p = r->pair;
    long long **setters = &looks->setters;
    Writer *all = NULL;      /* stb_ds */
    uint64_t *left = NULL;   /* stb_ds, beside `setters` */
    long long two[WAY_PAIRS][2];
    int pairs = 0;
    p->broke = -1;
    long long there = LLONG_MAX;   /* no turn from here on */
    for (int k = 0, looked = 0; (first || pairs < WAY_PAIRS) && r->total < STEPS_PAIRS; k++) {
        const long long t = nth_turn(r, k);
        if (t < 0) break;
        if (t < TURNS_MAX && looked++ >= looks->most) continue;
        if (t >= there) continue;
        p->pick[0] = t;
        p->picked = 1;
        if (!begin_run(r)) break;
        if (p->turns < 1) {
            there = t;
            continue;
        }
        r->watched = (int)arrlen(r->objs) + 1;
        r->stirs = false;
        r->stirred = 0;
        const bool whole = run_whole(r, 0, -1, 0);
        r->watched = 0;
        looks->any |= r->stirs;
        if (first && r->stirs && whole && arrlen(*setters) < WAY_AFTER) {
            bool known = false;
            for (ptrdiff_t i = 0; i < arrlen(left); i++) known |= left[i] == r->stirred;
            if (!known) {
                arrput(left, r->stirred);
                arrput(*setters, t);
            }
        }
        for (ptrdiff_t i = 0; i < arrlen(p->log); i++) {
            bool with = false;
            for (ptrdiff_t q = arrlen(all) - 1; q >= 0 && !with && pairs < WAY_PAIRS; q--) {
                with = all[q].turn != t && !(all[q].read && p->log[i].read) && strcmp(all[q].path, p->log[i].path) == 0;
                for (int m = 0; with && m < pairs; m++) with = two[m][0] != all[q].turn || two[m][1] != t;
                if (with) two[pairs][0] = all[q].turn, two[pairs++][1] = t;
            }
            if (arrlen(all) < WRITES_MAX) arrput(all, ((Writer){ p->log[i].path, t, p->log[i].read }));
            if (p->log[i].read) continue;
            bool known = false;
            for (ptrdiff_t q = 0; q < arrlen(looks->wrote) && !known; q++) known = looks->wrote[q].turn == t && strcmp(looks->wrote[q].path, p->log[i].path) == 0;
            looks->stirs |= !known && !first;
            if (!known && arrlen(looks->wrote) < WRITES_MAX) arrput(looks->wrote, ((Writer){ p->log[i].path, t, false }));
        }
        arrsetlen(p->log, 0);
    }
    arrfree(all);
    arrfree(left);
    bool found = false;
    if (first) {   /* (the first ones: what one of them writes only after another is not in `all`) */
        p->picked = PAIR_TURNS;
        for (int i = 0; i < PAIR_TURNS; i++) p->pick[i] = i;
        found = picked_meet(r, w, out);
    }
    for (int m = 0; m < pairs && !found && r->total < STEPS_PAIRS; m++) {
        p->picked = 2;
        for (int i = 0; i < 2; i++) p->pick[i] = two[m][i];
        found = picked_meet(r, w, out);
        for (ptrdiff_t k = 0; k < arrlen(*setters) && !found && r->total < STEPS_PAIRS; k++) {
            if (!first || (*setters)[k] == two[m][0] || (*setters)[k] == two[m][1]) continue;
            p->picked = 3;
            p->pick[2] = (*setters)[k];
            found = picked_meet(r, w, out);
        }
    }
    return found;
}

/* ── Every order of the steps ────────────────────────────────────────────── */

/* What runs above is one turn in the middle of another one. A race for which a turn
 * is interrupted twice, or for which two of them take turns, is not among these
 * (#4215). So each turn is cut into steps: it pauses before it uses a lock or an
 * atomic, and before it writes what every turn finds. Between two pauses nothing
 * that it does is up to the others, or it races there. The orders of the steps are
 * then looked through, those with few changes from one turn to another first.
 *
 * No turn can be left in the middle and gone on with later. So a step is found by
 * running the turn once more from its start, alone, with what the others had done
 * by then put there at each pause (`Step.in`). It does the same again until the last
 * pause, since nothing else tells it what others do. What there is at a pause
 * (`Cells`) is what differs from what the way to the loop left. What is no change of
 * a slot is not told by these, and a turn that made one is not followed further. */

/* What is in a slot that is not what it was at the start of the loop. */
typedef struct { int obj; const char *name; Val v; } Cell;
typedef struct { Cell *all; uint64_t hash; } Cells;   /* `all`: stb_ds, by `obj` and `name` */

typedef struct {
    int       turn, from;    /* of Orders.turns; the step before it, -1 */
    int       in, out;       /* of Orders.cells: what it found, and what there is at its pause */
    PauseKind kind;          /* the pause it ends with */
    bool      takes;         /* it waits for the lock `want` */
    Lock      want;
    Lock     *held;          /* arena */
    int       held_count;
    Write     write;
    Turns     turns;
    Write    *reads;         /* arena: what it surely read on the way to its pause */
    int       read_count;
    int       again;         /* it is where it was after this step, which a round that did nothing came back to; -1 */
} Step;

typedef struct { const char *path; int held; } Stood;
typedef struct { const char *path; long long turn; int obj; bool read; const Lock *held; int held_count; } Seen;   /* `turn`: of the loop; `held`: arena */
typedef struct { const char *path; int held, obj; const Lock *locks; } SeenNow;   /* `locks`: the `held` ones, arena */

/* How far each turn is, and what there is. */
typedef struct { int at[ORDER_TURNS]; int cells, last; } Order;

typedef struct Orders {
    long long   turns[ORDER_TURNS];
    long long   value[ORDER_TURNS];   /* what the loop variable is */
    int         count;
    bool        proves;      /* it is asked whether no two turns meet at all */
    Cells      *cells;       /* stb_ds */
    Step       *steps;       /* stb_ds */
    struct { uint64_t key; int value; } *cells_of;    /* stb_ds: by their hash */
    struct { uint64_t key; int value; } *step_of;     /* stb_ds: by the step before and what it found */
    /* The turn that runs: */
    int        *given;       /* stb_ds: what is put there at each pause */
    int         pauses;
    int         again;       /* the pause that the next one is the same as, since a round did nothing; 0 */
    Stood      *stood;       /* stb_ds: where it paused since it last used a lock or an atomic */
    ptrdiff_t   stores;
    bool        done;
    Step        made;
    Write      *read_now;    /* stb_ds: read since the last pause */
    /* For never_together: */
    Seen       *seen;        /* stb_ds: what turns read and write of what each of them finds */
    SeenNow    *reads;       /* stb_ds: read since it last used a lock or an atomic */
    Seen       *copies;      /* stb_ds: objects that were copied as a whole; `path` NULL: what was read, and when, is not told */
    int        *asked;       /* stb_ds: the locks and the atomics that the turn used, each time */
    int        *relied;      /* stb_ds: those that rounds ask which were passed over: nobody may change one (round_was_idle) */
    bool        putting;     /* put_cells looks at the slots, and no turn */
    bool        open;        /* something was not followed, so that no two turns met says nothing */
    int         left;        /* of `cells`: what there is when all of them are done; -1: they are never */
    bool        leaves_more; /* ... and another order leaves something else */
} Orders;

/* The same for whoever reads it. */
static bool same_there(Val a, Val b) {
    if (same_value(a, b)) return true;
    if (a.kind != b.kind || a.may_be_null != b.may_be_null || (a.may_be_null && a.key != b.key)) return false;
    switch ((int)a.kind) {
        case V_INT: case V_BOOL: return a.n == b.n;
        case V_NULL: return true;
        case V_UNKNOWN: return a.key == b.key && a.negated == b.negated && a.literal == b.literal && a.real == b.real && a.rough == b.rough && a.n == b.n && a.drawn == b.drawn;
        case V_FUNC: return a.func == b.func && a.frame == b.frame && a.count == b.count && a.own == b.own;
        case V_VIEW: return a.obj == b.obj && a.n == b.n && a.count == b.count;
        default: return a.obj == b.obj && a.weak == b.weak;
    }
}

/* Is all of the object but its slots what it was? */
static bool same_but_slots(const Obj *a, const Obj *b) {
    return a->lost == b->lost && a->ended == b->ended && a->len == b->len && a->room == b->room && a->head == b->head && a->jumbled == b->jumbled &&
           a->many == b->many && a->many_count == b->many_count && a->base == b->base && a->type == b->type && a->keys == b->keys && a->order == b->order &&
           a->entries == b->entries && a->entry_count == b->entry_count && a->variant == b->variant && a->shared == b->shared && a->path == b->path &&
           a->whole == b->whole && a->again == b->again && a->picked == b->picked && a->task == b->task && a->points == b->points &&
           a->place.at == b->place.at && a->place.local == b->place.local && a->place.name == b->place.name && a->to_part == b->to_part && a->place_born == b->place_born && a->own_copy == b->own_copy;
}

static int by_place(const void *x, const void *y) {
    const Cell *a = x, *b = y;
    return a->obj != b->obj ? (a->obj < b->obj ? -1 : 1) : strcmp(a->name, b->name);
}

static const Slot *slot_of(const Obj *o, const char *name) {
    for (ptrdiff_t i = 0; i < arrlen(o->slots); i++)
        if (o->slots[i].name == name || strcmp(o->slots[i].name, name) == 0) return &o->slots[i];
    return NULL;
}

static const Cell *cell_of(const Cells *c, int obj, const char *name) {
    for (ptrdiff_t i = 0; i < arrlen(c->all); i++)
        if (c->all[i].obj == obj && strcmp(c->all[i].name, name) == 0) return &c->all[i];
    return NULL;
}

/* What there is now, as an index of Orders.cells; -1: that is not told. */
static int cells_now(Run *r, Orders *o) {
    const int count = (int)arrlen(r->start.objs);
    for (ptrdiff_t i = o->stores; i < arrlen(r->stores); i++)
        if (r->stores[i].obj >= count || is_vague(r->stores[i].name) || strcmp(r->stores[i].name, ANY_ELEMENT) == 0) return -1;
    Cells c = { NULL, 0x63656c6c };
    bool told = true;
    for (int i = 0; i < count && told; i++) {
        const Obj *was = &r->start.objs[i], *is = &r->objs[i];
        told = same_but_slots(was, is);
        for (ptrdiff_t k = 0; k < arrlen(was->slots) && told; k++) told = slot_of(is, was->slots[k].name) != NULL;
        for (ptrdiff_t k = 0; k < arrlen(is->slots) && told; k++) {
            const Slot *s = &is->slots[k], *before = slot_of(was, s->name);
            if (before && same_there(before->v, s->v)) continue;
            bool stored = !is->shared || before;   /* (else it may only have been read until now) */
            for (ptrdiff_t q = o->stores; q < arrlen(r->stores) && !stored; q++) stored = r->stores[q].obj == i && strcmp(r->stores[q].name, s->name) == 0;
            if (!stored) continue;
            o->open |= !is->shared && strcmp(s->name, IN_LOCK) != 0;
            const ValKind kind = s->v.kind;
            told = kind == V_UNKNOWN || kind == V_INT || kind == V_BOOL || kind == V_NULL || (kind == V_REF && s->v.obj < count);
            arrput(c.all, ((Cell){ i, s->name, s->v }));
        }
    }
    if (told && arrlen(c.all)) qsort(c.all, (size_t)arrlen(c.all), sizeof(Cell), by_place);
    for (ptrdiff_t i = 0; i < arrlen(c.all); i++) {
        const Val v = c.all[i].v;
        c.hash = hash_str(hash_u64(c.hash, (uint64_t)c.all[i].obj), c.all[i].name);
        c.hash = hash_u64(hash_u64(hash_u64(hash_u64(c.hash, v.kind), (uint64_t)v.n), v.kind == V_UNKNOWN || v.may_be_null ? v.key : 0), (uint64_t)(v.kind == V_REF ? v.obj : 0) << 2 | v.negated << 1 | v.may_be_null);
    }
    const ptrdiff_t at = told ? hmgeti(o->cells_of, c.hash) : -1;
    if (!told || at >= 0) {
        arrfree(c.all);
        return told ? o->cells_of[at].value : -1;
    }
    arrput(o->cells, c);
    hmput(o->cells_of, c.hash, (int)arrlen(o->cells) - 1);
    return (int)arrlen(o->cells) - 1;
}

/* What the others did until now is there. */
static void put_cells(Run *r, Orders *o, int cells) {
    o->putting = true;
    TurnState turn = turn_aside(r, -1);
    const Cells to = o->cells[cells];
    for (ptrdiff_t i = 0; i < arrlen(to.all) && !r->left; i++) {
        const Slot *s = slot_in(r, to.all[i].obj, to.all[i].name);
        if (!s || !same_there(s->v, to.all[i].v)) r->came_between++, slot_put(r, to.all[i].obj, to.all[i].name, to.all[i].v);
    }
    for (int i = 0; i < (int)arrlen(r->start.objs) && !r->left; i++)   /* (it is again what it was) */
        for (ptrdiff_t k = 0; k < arrlen(r->start.objs[i].slots) && !r->left; k++) {
            const Slot was = r->start.objs[i].slots[k];
            const Slot *s = slot_in(r, i, was.name);
            if (s && !same_there(s->v, was.v) && !cell_of(&to, i, was.name)) r->came_between++, slot_put(r, i, was.name, was.v);
        }
    const bool there = !r->left && cells_now(r, o) == cells;
    turn_back(r, &turn);
    o->putting = false;
    if (!there) (void)stop(r);
}

/* Is it asked that no order of the steps has a race? (never_together) */
static bool in_proof(const Run *r) { return r->pair && r->pair->orders && r->pair->orders->proves; }

static void used_sync_now(Run *r, int obj) {
    if (in_proof(r)) arrput(r->pair->orders->asked, obj);
}
static ptrdiff_t sync_count(const Run *r) { return in_proof(r) ? arrlen(r->pair->orders->asked) : 0; }

/* Rounds that ask the same as one that did nothing do nothing either, as long as all that
 * it asked stays what it is. */
static void relies_on(Run *r, ptrdiff_t from) {
    Orders *o = r->pair->orders;
    for (ptrdiff_t i = from; i < arrlen(o->asked); i++) {
        bool known = o->asked[i] >= (int)arrlen(r->start.objs);   /* (its own) */
        for (ptrdiff_t k = 0; k < arrlen(o->relied) && !known; k++) known = o->relied[k] == o->asked[i];
        if (!known) arrput(o->relied, o->asked[i]);
    }
}

static void not_followed(Run *r) {
    if (r->pair && r->pair->orders) r->pair->orders->open = true;
}

/* How often the turn paused, when its steps are put in every order; else -1. */
static int pauses_done(const Run *r) { return r->pair && r->pair->orders ? r->pair->orders->pauses : -1; }

/* A round of a `while` that began after `before` pauses is over, and the loop goes on. When it
 * left everything as it was, the next one comes to the same pauses. So does one that only counted
 * (`tries += 1`), where the turn goes on with the number from before it (Run.folds, #4284): the
 * others did what they did while it waited, and not in between. Not each order is looked at then,
 * but those that are may be so. A round that changed anything else is none of these, and the first
 * one is not either: `if tries > 0` asks for it. `again`: it is a later one. True: the round only
 * counted. */
static bool round_over(Run *r, Trace *t, int before, bool again) {
    Orders *o = r->pair->orders;
    t->events = r->events, t->taken = arrlen(r->taken);   /* (to ask alone changes nothing) */
    const bool counted = r->numbered, same = left_but(r, t, r->folds && again && !o->proves);
    r->counted_on |= counted && !r->folds;
    o->again = same && before >= 0 && o->pauses > before ? before + 1 : 0;
    return same && counted;
}

/* The next pause is another one than that of the round before. */
static void goes_on(Run *r) { r->pair->orders->again = 0; }

/* The locks that are held now, in the arena. */
static const Lock *held_now(Run *r) {
    const size_t size = (size_t)arrlen(r->held) * sizeof(Lock);
    Lock *all = size ? iron_arena_alloc(r->arena, size, _Alignof(Lock)) : NULL;
    if (all) memcpy(all, r->held, size);
    return all;
}

static bool are_locks(const Lock *a, const Lock *b, int count) {
    for (int i = 0; i < count; i++)
        if (a[i].obj != b[i].obj || a[i].read != b[i].read) return false;
    return true;
}

static void seen(Orders *o, const char *path, long long turn, int obj, bool read, const Lock *held, int held_count) {
    if (!held) held_count = 0;
    for (ptrdiff_t i = 0; i < arrlen(o->seen); i++)
        if (o->seen[i].turn == turn && o->seen[i].read == read && strcmp(o->seen[i].path, path) == 0 &&
            o->seen[i].held_count == held_count && are_locks(o->seen[i].held, held, held_count)) return;
    if (arrlen(o->seen) >= 4 * WRITES_MAX) o->open = true;
    else arrput(o->seen, ((Seen){ path, turn, obj, read, held, held_count }));
}

/* Does a lock that both hold keep the one out while the other one is there? Only one that
 * was there before the loop, and that is surely the same. */
static bool kept_apart(const Run *r, const Seen *a, const Seen *b) {
    for (int i = 0; i < a->held_count; i++)
        for (int k = 0; k < b->held_count; k++)
            if (a->held[i].obj == b->held[k].obj && a->held[i].obj < (int)arrlen(r->start.objs) && !(a->held[i].read && b->held[k].read)) return true;
    return false;
}

/* What is in a lock or an atomic is only read where the turn has just paused. */
static void read_there(Run *r, int obj, const char *name) {
    Orders *o = r->pair ? r->pair->orders : NULL;
    if (!o || !o->proves || o->putting || r->left) return;
    if (r->objs[obj].lent_of) obj = r->objs[obj].lent_of - 1;
    if (!r->objs[obj].shared || strcmp(name, IN_LOCK) == 0) return;
    if (obj >= (int)arrlen(r->start.objs) || is_vague(name)) o->open = true;
    else {
        /* (a place that is read again and again under the same locks is one) */
        const char *path = path_of(r, &r->objs[obj], name);
        const int held = (int)arrlen(r->held);
        const SeenNow *was = arrlen(o->reads) ? &arrlast(o->reads) : NULL;
        if (was && was->obj == obj && was->held == held && strcmp(was->path, path) == 0 && (!held || (was->locks && are_locks(was->locks, r->held, held)))) return;
        arrput(o->reads, ((SeenNow){ path, held, obj, held_now(r) }));
    }
}

/* Each of its parts is read then: what is only lent may be given by value as well, and what is
 * read of it later is told when it is (Obj.lent_of). Where it is not known what has it, or what
 * a block has of it, each may be read later, too. */
static void copied_whole(Run *r, int obj) {
    Orders *o = r->pair ? r->pair->orders : NULL;
    if (!o || !o->proves) return;
    if (r->objs[obj].lent_of) obj = r->objs[obj].lent_of - 1;
    if (!r->objs[obj].shared) return;
    const bool now = !r->either && !r->exact && !r->declaring && !r->apart.on;
    Seen copy = { now ? "" : NULL, r->pair->now, obj, true, now ? held_now(r) : NULL, now ? (int)arrlen(r->held) : 0 };
    if (!copy.held) copy.held_count = 0;
    for (ptrdiff_t i = 0; i < arrlen(o->copies); i++) {
        const Seen *was = &o->copies[i];
        if (was->obj == obj && (!was->path || (now && was->turn == copy.turn && was->held_count == copy.held_count && are_locks(was->held, copy.held, copy.held_count)))) return;
    }
    if (arrlen(o->copies) >= 4 * WRITES_MAX) o->open = true;
    else arrput(o->copies, copy);
}

/* What the turn wrote is only said to be read by nobody else when handles lead to the object
 * that has it, or to one that it is a part of, and nothing copied those but under a lock that
 * keeps it out. A value in a list is read with that. */
static bool behind_handles(const Run *r, const Orders *o, const Seen *write, int obj, int depth) {
    const Obj *is = obj >= 0 && obj < (int)arrlen(r->start.objs) ? &r->start.objs[obj] : NULL;
    if (!is || is->list || !is->type || is->whole || is->keys || is->entries || is->variant || depth > 4) return false;
    for (ptrdiff_t i = 0; i < arrlen(o->copies); i++)
        if (o->copies[i].obj == obj && (!o->copies[i].path || (o->copies[i].turn != write->turn && !kept_apart(r, &o->copies[i], write)))) return false;
    int in = -1;   /* what it is a part of */
    for (ptrdiff_t i = 0; i < arrlen(r->start.objs); i++) {
        if (r->start.objs[i].base == obj) return false;
        for (ptrdiff_t k = 0; k < arrlen(r->start.objs[i].slots); k++) {
            if (r->start.objs[i].slots[k].v.kind != V_OBJ || r->start.objs[i].slots[k].v.obj != obj) continue;
            if (in >= 0) return false;
            in = (int)i;
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(r->start.envs); i++)
        for (ptrdiff_t k = 0; k < arrlen(r->start.envs[i].bindings); k++)
            if (r->start.envs[i].bindings[k].v.kind == V_OBJ && r->start.envs[i].bindings[k].v.obj == obj) return false;
    return in < 0 || behind_handles(r, o, write, in, depth + 1);
}

static void wrote_in_order(Run *r, const Obj *o, const char *path) {
    Orders *all = r->pair->orders;
    if (r->apart.on || r->declaring || strchr(path, '?')) all->open = true;
    if (all->proves) seen(all, path, r->pair->now, (int)(o - r->objs), false, held_now(r), (int)arrlen(r->held));
}

/* A place that the turn reads on the way from one pause to the next. */
static void read_in_order(Run *r, const Obj *o, const char *path) {
    Orders *all = r->pair->orders;
    if (all->proves || all->putting || all->done || r->left || r->declaring || r->apart.on || arrlen(all->read_now) >= READS_STEP) return;
    for (ptrdiff_t i = 0; i < arrlen(all->read_now); i++)
        if (strcmp(all->read_now[i].path, path) == 0 && same_locks(r, &all->read_now[i])) return;
    Write w;
    if (!write_made(r, o, path, &w)) return;
    w.read = true;
    arrput(all->read_now, w);
}

/* A place that the turn read since it last used a lock or an atomic, and did not
 * write too: another turn may write it at once. (Where it did, the two were seen to
 * meet at the write, or do not.) */
static void reads_done(Run *r, Orders *o) {
    for (ptrdiff_t i = 0; i < arrlen(o->reads); i++) {
        bool wrote = false;
        for (ptrdiff_t k = 0; k < arrlen(o->stood) && !wrote; k++) wrote = o->stood[k].held <= o->reads[i].held && strcmp(o->stood[k].path, o->reads[i].path) == 0;
        if (!wrote) seen(o, o->reads[i].path, r->pair->now, o->reads[i].obj, true, o->reads[i].locks, o->reads[i].held);
    }
    arrsetlen(o->reads, 0);
}

/* `while f.get() < 3 { }`: where a round that did nothing began, the turn is once more, and
 * goes on from there as it did (#4263). The step that came to its pause number `pause`; -1. */
static int came_back(const Orders *o, const Step *s, int pause) {
    int at = s->from;
    for (int k = (int)arrlen(o->given) - 1; at >= 0 && k > pause; k--) at = o->steps[at].from;
    const Step *was = at >= 0 ? &o->steps[at] : NULL;
    if (!was || was->kind != PAUSE_EVENT || s->kind != PAUSE_EVENT || was->takes != s->takes || was->held_count != s->held_count || !are_locks(was->held, s->held, s->held_count)) return -1;
    return !s->takes || (was->want.obj == s->want.obj && was->want.read == s->want.read) ? at : -1;
}

/* The turn comes to a pause. When it was there before, it goes on with what the
 * others did meanwhile. */
static void pauses(Run *r, PauseKind kind, const Lock *want, const Obj *o, const char *path) {
    Orders *all = r->pair->orders;
    if (r->left || r->declaring || all->done || r->silent) return;
    if (kind != PAUSE_WRITE && all->proves) reads_done(r, all);
    if (kind == PAUSE_EVENT) arrsetlen(all->stood, 0);
    else if (kind == PAUSE_WRITE) {
        for (ptrdiff_t i = 0; i < arrlen(all->stood); i++)
            if (all->stood[i].held <= (int)arrlen(r->held) && strcmp(all->stood[i].path, path) == 0) return;   /* (what others find is the same as there) */
        arrput(all->stood, ((Stood){ path, (int)arrlen(r->held) }));
    }
    const int again = all->again;
    all->again = 0;
    if (++all->pauses < (int)arrlen(all->given)) {
        arrsetlen(all->read_now, 0);
        put_cells(r, all, all->given[all->pauses]);
        return;
    }
    Step *s = &all->made;
    all->done = true;
    s->out = cells_now(r, all);
    s->turns = r->turns;
    s->takes = want != NULL;
    if (want) s->want = *want;
    s->held_count = (int)arrlen(r->held);
    s->held = s->held_count ? iron_arena_alloc(r->arena, (size_t)s->held_count * sizeof(Lock), _Alignof(Lock)) : NULL;
    if (s->held) memcpy(s->held, r->held, (size_t)s->held_count * sizeof(Lock));
    const bool made = (kind != PAUSE_WRITE || write_made(r, o, path, &s->write)) && (s->held || !s->held_count);
    s->kind = made && s->out >= 0 ? kind : PAUSE_LOST;
    const size_t reads = (size_t)arrlen(all->read_now);
    s->reads = reads ? iron_arena_alloc(r->arena, reads * sizeof(Write), _Alignof(Write)) : NULL;
    if (s->reads) memcpy(s->reads, all->read_now, reads * sizeof(Write));
    s->read_count = s->reads ? (int)reads : 0;
    if (again) s->again = came_back(all, s, again);
    if (kind != PAUSE_END) (void)stop(r);
}

/* The step of the turn after `from`, when it finds `cells`; an index of Orders.steps. */
static int step_after(Run *r, Orders *o, int from, int cells) {
    Pair *p = r->pair;
    const uint64_t key = hash_u64(hash_u64(0x73746570, (uint64_t)from), (uint64_t)cells);
    const ptrdiff_t known = hmgeti(o->step_of, key);
    if (known >= 0) return o->step_of[known].value;
    const int turn = o->steps[from].turn;
    arrsetlen(o->given, 0);
    arrput(o->given, cells);
    for (int s = from; o->steps[s].from >= 0; s = o->steps[s].from) arrins(o->given, 0, o->steps[s].in);
    arrsetlen(o->stood, 0);
    arrsetlen(o->reads, 0);
    arrsetlen(o->read_now, 0);
    arrsetlen(o->asked, 0);
    o->pauses = o->again = 0;
    o->done = false;
    o->made = (Step){ .turn = turn, .from = from, .in = cells, .out = -1, .kind = PAUSE_LOST, .again = -1 };
    arrsetlen(p->after, 0);
    arrsetlen(p->log, 0);
    p->picked = 0;
    Val v;
    if (begin_run(r) && round_at(r, &p->rounds, o->turns[turn], !r->drawn, &v) && !r->left) {
        o->stores = arrlen(r->stores);
        o->value[turn] = v.kind == V_INT ? v.n : o->turns[turn];
        TurnState none = turn_aside(r, loop_env(r));
        p->now = o->turns[turn];
        put_cells(r, o, o->given[0]);
        if (!r->left) {
            r->turn = turn;
            enter_turn(r, &p->rounds, v);
            r->round_of = r->loop;
            (void)run_block(r, r->loop->body);
            starts_rest(r);
            pauses(r, PAUSE_END, NULL, NULL, NULL);
        }
        p->now = -1;
        const int steps = r->steps;
        turn_back(r, &none);
        r->ordered += steps;
    }
    r->ordered += 16 + arrlen(r->objs) / 4;
    arrsetlen(p->log, 0);
    o->open |= o->made.kind == PAUSE_LOST;
    arrput(o->steps, o->made);
    hmput(o->step_of, key, (int)arrlen(o->steps) - 1);
    return (int)arrlen(o->steps) - 1;
}

/* Does the turn wait for a lock that another one holds? */
static bool waits(const Run *r, Orders *o, const Order *is, int turn) {
    const Step *s = &o->steps[is->at[turn]];
    const int count = (int)arrlen(r->start.objs);
    for (int t = 0; s->takes && t < o->count; t++)
        for (int i = 0; t != turn && i < o->steps[is->at[t]].held_count; i++) {
            const Lock *held = &o->steps[is->at[t]].held[i];
            if ((!held->path && held->obj >= count) || (!s->want.path && s->want.obj >= count)) continue;   /* (one that the turn made) */
            if (!one_lock(held, &s->want, true)) continue;
            o->open |= held->obj != s->want.obj;   /* (it is not told whether they are one) */
            return true;
        }
    return false;
}

/* Two turns are about to write one place: `turn`, and which one? -1: none. */
static int writes_with(const Orders *o, const Order *is, int turn, int after) {
    const Step *s = &o->steps[is->at[turn]];
    for (int t = after; s->kind == PAUSE_WRITE && t < o->count; t++) {
        const Step *with = &o->steps[is->at[t]];
        if (t != turn && with->kind == PAUSE_WRITE && with->write.global == s->write.global && strcmp(with->write.path, s->write.path) == 0) return t;
    }
    return -1;
}

/* Does the turn of `s` still hold the locks that it had at the read, so that nobody who is
 * about to write came after it let one go? */
static bool still_held(const Step *s, const Write *read) {
    for (int i = 0; i < read->held_count; i++) {
        bool held = false;
        for (int k = 0; k < s->held_count && !held; k++) held = s->held[k].obj == read->held[i].obj;
        if (!held) return false;
    }
    return true;
}

static bool said_in_order(Run *r, Path *w, const Orders *o, const Order *is, int x, const Write *at_x, int y, const Write *at_y, Iron_TurnClash **out) {
    int last = -1;   /* the last one of the loop that did something here */
    for (int t = 0; t < o->count; t++)
        if (o->steps[is->at[t]].from >= 0 && (last < 0 || o->turns[t] > o->turns[last])) last = t;
    if (last < 0 || !so_on_way(r, w, &o->steps[is->at[last]].turns)) return false;
    const bool swap = o->turns[x] > o->turns[y];
    report(r, swap ? at_y : at_x, swap ? at_x : at_y, o->value[swap ? y : x], o->value[swap ? x : y], out);
    return arrlen(*out) > 0;
}

/* One turn is about to write what another one reads (#4251): on the way to its pause, while
 * the writer already stood there, or before, with nothing done since then that the writer
 * could have waited for. `turn` made the last step. */
static bool read_in_order_races(Run *r, Path *w, const Orders *o, const Order *is, int turn, Iron_TurnClash **out) {
    const Step *own = &o->steps[is->at[turn]];
    for (int t = 0; t < o->count; t++) {
        const Step *with = &o->steps[is->at[t]];
        if (t == turn) continue;
        for (int i = 0; with->kind == PAUSE_WRITE && i < own->read_count; i++)
            if (own->reads[i].global == with->write.global && strcmp(own->reads[i].path, with->write.path) == 0 &&
                said_in_order(r, w, o, is, turn, &own->reads[i], t, &with->write, out)) return true;
        for (int i = 0; own->kind == PAUSE_WRITE && i < with->read_count; i++)
            if (with->reads[i].global == own->write.global && strcmp(with->reads[i].path, own->write.path) == 0 && still_held(with, &with->reads[i]) &&
                said_in_order(r, w, o, is, turn, &own->write, t, &with->reads[i], out)) return true;
    }
    return false;
}

static bool race_in_order(Run *r, Path *w, const Orders *o, const Order *is, int turn, Iron_TurnClash **out) {
    if (read_in_order_races(r, w, o, is, turn, out)) return true;
    for (int with = writes_with(o, is, turn, 0); with >= 0; with = writes_with(o, is, turn, with + 1)) {
        int last = -1;   /* the last one of the loop that did something here */
        for (int t = 0; t < o->count; t++)
            if (o->steps[is->at[t]].from >= 0 && (last < 0 || o->turns[t] > o->turns[last])) last = t;
        if (!so_on_way(r, w, &o->steps[is->at[last]].turns)) continue;
        const int a = o->turns[turn] < o->turns[with] ? turn : with, b = a == turn ? with : turn;
        report(r, &o->steps[is->at[a]].write, &o->steps[is->at[b]].write, o->value[a], o->value[b], out);
        if (arrlen(*out)) return true;
    }
    return false;
}

static uint64_t order_hash(const Orders *o, const Order *is) {
    uint64_t h = hash_u64(0x6f72646572, (uint64_t)is->cells);
    for (int t = 0; t < o->count; t++) h = hash_u64(h, (uint64_t)is->at[t]);
    return h;
}

/* The turn is one of those whose steps are looked at. */
static void add_turn(Run *r, Orders *o, long long turn) {
    if (o->count >= ORDER_TURNS) return;
    for (int i = 0; i < o->count; i++)
        if (o->turns[i] == turn) return;
    o->turns[o->count] = turn;
    arrput(o->steps, ((Step){ .turn = o->count, .from = -1, .kind = PAUSE_START, .again = -1 }));
    /* (One that does nothing for others, and asks nothing of them, is left out.) */
    const int start = (int)arrlen(o->steps) - 1, first = step_after(r, o, start, 0);
    const Step *s = &o->steps[first];
    if (s->kind == PAUSE_LOST || (s->kind == PAUSE_END && s->out == 0 && !s->read_count)) return;
    o->steps[start].out = 0;
    o->count++;
}

/* Every turn of the loop; when it is not told how many there are, or there are too
 * many, that says so (`open`). */
static void add_all_turns(Run *r, Orders *o) {
    Pair *p = r->pair;
    long long turns = -1;
    arrsetlen(p->after, 0);
    p->picked = 0;
    if (begin_run(r)) {
        const Rounds *q = &p->rounds;
        if (!q->range) turns = q->list.kind == V_VIEW ? q->list.count : r->objs[q->list.obj].jumbled ? -1 : r->objs[q->list.obj].len;
        else if (q->from.kind == V_INT && q->to.kind == V_INT && __builtin_sub_overflow(q->to.n, q->from.n, &turns)) turns = -1;
        else if (q->from.kind == V_INT && q->to.kind == V_INT && turns < 0) turns = 0;
    }
    o->open |= turns < 0 || turns > WAY_TURNS;
    for (long long t = 0; t < turns && !o->open; t++) {
        o->open |= o->count == ORDER_TURNS;
        add_turn(r, o, t);
    }
}

static bool in_every_order(Run *r, Path *w, const Looks *looks, Iron_TurnClash **out) {
    Pair *p = r->pair;
    const bool proves = !looks;
    r->many_orders = false;
    if (r->ordered >= (proves ? STEPS_PROOF : STEPS_ORDERS)) return false;
    Orders o;
    memset(&o, 0, sizeof(o));
    p->orders = &o;
    arrput(o.cells, ((Cells){ NULL, 0x63656c6c }));
    hmput(o.cells_of, (uint64_t)0x63656c6c, 0);
    o.proves = proves;
    o.left = -1;
    const int most = o.proves ? ORDERS_ALL : ORDERS_MAX;
    const long long end = proves ? STEPS_PROOF : r->ordered + STEPS_ORDER;
    r->steps_max = STEPS_ONE;
    if (o.proves) add_all_turns(r, &o);
    for (ptrdiff_t i = 0; looks && i < arrlen(looks->setters); i++) add_turn(r, &o, looks->setters[i]);
    for (ptrdiff_t i = 0; looks && i < arrlen(looks->wrote); i++) add_turn(r, &o, looks->wrote[i].turn);
    for (int k = 0; looks && k < WAY_TURNS + arrlen(r->late); k++) {
        arrsetlen(p->after, 0);
        const long long t = nth_turn(r, k);
        if (t >= 0) add_turn(r, &o, t);
    }
    /* `now`: as many changes from one turn to another as were made until now; `then`: one more. */
    Order *now = NULL, *then = NULL;   /* stb_ds */
    struct { uint64_t key; bool value; } *seen = NULL;   /* stb_ds */
    Order first = { .cells = 0, .last = -1 };
    for (ptrdiff_t s = 0; s < arrlen(o.steps); s++)
        if (o.steps[s].from < 0 && o.steps[s].turn < o.count) first.at[o.steps[s].turn] = (int)s;
    arrput(now, first);
    int states = 0;
    bool found = false;
    while (arrlen(now) && !found && o.count > (o.proves ? 0 : 1) && !(o.proves && o.open)) {   /* (in the proof one that only reads is no turn of these) */
        while (arrlen(now) && !found && states < most && r->ordered < end) {
            const Order is = arrpop(now);
            for (int t = 0; t < o.count && !found; t++) {
                const PauseKind kind = o.steps[is.at[t]].kind;
                if (kind == PAUSE_END || waits(r, &o, &is, t)) continue;
                const int s = step_after(r, &o, is.at[t], is.cells);
                if (o.steps[s].kind == PAUSE_LOST) {
                    r->many_orders = true;
                    continue;
                }
                Order next = is;
                next.at[t] = s;
                next.cells = o.steps[s].out;
                next.last = t;
                if (o.steps[s].again >= 0) {
                    if (!o.proves && race_in_order(r, w, &o, &next, t, out)) {
                        found = true;
                        break;
                    }
                    next.at[t] = o.steps[s].again;
                }
                const uint64_t key = order_hash(&o, &next);
                if (hmgeti(seen, key) >= 0) continue;
                hmput(seen, key, true);
                states++;
                bool done = true;
                for (int i = 0; i < o.count && done; i++) done = o.steps[next.at[i]].kind == PAUSE_END;
                o.leaves_more |= done && o.left >= 0 && o.left != next.cells;
                if (done) o.left = next.cells;
                found = o.proves ? writes_with(&o, &next, t, 0) >= 0 : race_in_order(r, w, &o, &next, t, out);
                if (t == is.last || is.last < 0) arrput(now, next);
                else arrput(then, next);
            }
        }
        if (states >= most || r->ordered >= end) {
            r->many_orders = true;
            break;
        }
        Order *none = now;
        now = then;
        then = none;
        arrsetlen(then, 0);
    }
    /* Not one way is left to look at, and nobody reads what another one writes. */
    bool never = o.proves && !found && !o.open && states < most && r->ordered < end;
    for (ptrdiff_t i = 0; i < arrlen(o.seen) && never; i++)
        for (ptrdiff_t k = 0; k < arrlen(o.seen) && never && o.seen[i].read; k++)
            never = o.seen[k].read || o.seen[k].turn == o.seen[i].turn || strcmp(o.seen[k].path, o.seen[i].path) != 0 || kept_apart(r, &o.seen[i], &o.seen[k]);
    for (ptrdiff_t i = 0; i < arrlen(o.relied) && never; i++)
        for (ptrdiff_t k = 0; k < arrlen(o.cells) && never; k++) never = !cell_of(&o.cells[k], o.relied[i], IN_LOCK);
    for (ptrdiff_t i = 0; i < arrlen(o.seen) && never; i++) never = o.seen[i].read || behind_handles(r, &o, &o.seen[i], o.seen[i].obj, 0);
    r->one_end = never && !o.leaves_more && (o.left >= 0 || !o.count);
    hmfree(seen);
    arrfree(now);
    arrfree(then);
    for (ptrdiff_t i = 0; i < arrlen(o.cells); i++) arrfree(o.cells[i].all);
    arrfree(o.cells);
    arrfree(o.steps);
    arrfree(o.given);
    arrfree(o.stood);
    arrfree(o.seen);
    arrfree(o.reads);
    arrfree(o.read_now);
    arrfree(o.copies);
    arrfree(o.asked);
    arrfree(o.relied);
    hmfree(o.cells_of);
    hmfree(o.step_of);
    arrsetlen(p->after, 0);
    p->orders = NULL;
    r->steps_max = STEPS_PAIR;
    return never;
}

/* The next answers for all that the turns ask: first each of them both ways, for as
 * long as there are few, and then those that values of the clocks on the way give. */
static bool next_values(Run *r, const Path *w) {
    if (!r->drawn && next_world(r)) return true;
    if (!r->drawn && !arrlen(r->world)) return false;   /* (nothing is asked) */
    while (r->drawn < WAY_VALUES) {
        r->drawn++;
        arrsetlen(r->world, 0);
        if (draw_values(r, w)) return true;
    }
    return false;
}

static void from_way(Run *r, Path *w, bool reads, long long *steps, Iron_TurnClash **out) {
    Pair pair;
    memset(&pair, 0, sizeof(pair));
    pair.chosen = true;
    pair.now = -1;
    r->pair = &pair;
    r->way = w;
    r->start = w->start;
    r->others_ran = w->others_ran;
    r->ways = r->drawn = 0;
    arrsetlen(r->world, 0);
    do {
        Looks looks = { .most = WAY_TURNS };
        r->total = 0;
        arrsetlen(pair.after, 0);
        bool found = turns_from_way(r, w, true, &looks, out);
        const int count = (int)arrlen(looks.setters);
        for (int i = 0; i < count && !found; i++) {
            arrsetlen(pair.after, 0);
            arrput(pair.after, looks.setters[i]);
            found = turns_from_way(r, w, false, &looks, out);
        }
        /* (Where no turn does anything else after one of these, two of them tell little.) */
        looks.most = WAY_FEW;
        for (int i = 0; i < count * count && count > 1 && looks.stirs && !found; i++) {
            if (i / count == i % count) continue;
            arrsetlen(pair.after, 0);
            arrput(pair.after, looks.setters[i / count]);
            arrput(pair.after, looks.setters[i % count]);
            found = turns_from_way(r, w, false, &looks, out);
        }
        /* Many of them, as far as they come to their end. */
        for (int many = looks.stirs ? 2 : 4; many <= (arrlen(looks.wrote) ? TURNS_MAX : WAY_TURNS) && count > 0 && !found; many *= looks.stirs ? 2 : 4) {
            arrsetlen(pair.after, 0);
            for (int t = 0; t < many; t++) arrput(pair.after, t);
            found = turns_from_way(r, w, false, &looks, out);
            if (found || pair.broke < 0) continue;
            const int all = pair.broke;
            arrsetlen(pair.after, all);
            found = turns_from_way(r, w, false, &looks, out);
            if (found || all < 3) break;
            arrsetlen(pair.after, all - 2);   /* (these may have been all that there are) */
            found = turns_from_way(r, w, false, &looks, out);
            break;
        }
        if (!found && looks.any) {
            pair.reads = reads;
            in_every_order(r, w, &looks, out);
            /* (the steps of long loops were too many: those that matter most) */
            const long long ordered = r->ordered;
            if (!arrlen(*out) && r->many_orders) {
                r->hurries = true;
                r->ordered = 0;
                in_every_order(r, w, &looks, out);
                r->ordered += ordered;
                r->hurries = false;
            }
            if (!arrlen(*out) && r->counted_on) {
                r->folds = true;
                r->ordered = 0;
                in_every_order(r, w, &looks, out);
                r->ordered += ordered;
            }
            if (!arrlen(*out) && r->counted_on) {
                r->gives_up = true;
                r->ordered = r->part_used = 0;
                in_every_order(r, w, &looks, out);
                r->ordered += ordered;
                r->gives_up = false;
            }
            r->folds = r->counted_on = false;
            pair.reads = false;
        }
        /* What one of them only reads, with no turn before them: the orders above have the rest. */
        if (reads && !arrlen(*out) && arrlen(looks.wrote)) {
            Looks again = { .most = WAY_TURNS };
            arrsetlen(pair.after, 0);
            pair.reads = true;
            (void)turns_from_way(r, w, true, &again, out);
            pair.reads = false;
            arrfree(again.setters);
            arrfree(again.wrote);
        }
        arrfree(looks.setters);
        arrfree(looks.wrote);
        *steps -= r->total + 64;
    } while (!arrlen(*out) && *steps > 0 && next_values(r, w));
    r->drawn = 0;
    shfree(pair.shared);
    arrfree(pair.log);
    arrfree(pair.log_before);
    arrfree(pair.stops);
    arrfree(pair.after);
    r->pair = NULL;
    r->way = NULL;
    forget(r);
    memset(&r->start, 0, sizeof(r->start));   /* (it is the way's) */
    r->others_ran = false;
}

/* What is in a value beside its kind and `n`. */
static uint64_t way_value(Val v) {
    if (v.kind == V_UNKNOWN || v.may_be_null) return hash_u64(hash_u64(v.key, (uint64_t)v.negated), (uint64_t)v.obj);
    return hash_u64(hash_u64(hash_u64((uint64_t)v.obj, (uint64_t)(uintptr_t)v.func), (uint64_t)v.count), (uint64_t)v.frame);
}

/* What the way left, and what was answered on it, as one number. */
static uint64_t way_hash(const Path *w) {
    uint64_t h = hash_u64(hash_u64(0x776179, w->others_ran), (uint64_t)arrlen(w->start.objs));
    for (ptrdiff_t i = 0; i < arrlen(w->assumed); i++) h = hash_u64(hash_u64(h, w->assumed[i].key), w->assumed[i].value);
    for (ptrdiff_t i = 0; i < arrlen(w->start.objs); i++) {
        const Obj *o = &w->start.objs[i];
        h = hash_u64(hash_u64(hash_u64(h, (uint64_t)arrlen(o->slots)), (uint64_t)o->len), (uint64_t)o->head << 3 | o->jumbled << 2 | o->lost << 1 | o->ended);
        h = hash_u64(hash_u64(hash_u64(h, (uint64_t)(uintptr_t)o->many), (uint64_t)(uintptr_t)o->type), (uint64_t)(uintptr_t)o->variant);
        for (ptrdiff_t k = 0; k < arrlen(o->slots); k++) {
            const Val v = o->slots[k].v;
            h = hash_u64(hash_u64(hash_u64(hash_str(h, o->slots[k].name), v.kind), (uint64_t)v.n), way_value(v));
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(w->start.envs); i++)
        for (ptrdiff_t k = 0; k < arrlen(w->start.envs[i].bindings); k++) {
            const Val v = w->start.envs[i].bindings[k].v;
            h = hash_u64(hash_u64(hash_u64(h, v.kind), (uint64_t)v.n), way_value(v));
        }
    return h;
}

static void from_each_way(Run *r, Iron_TurnClash **out) {
    ways_to_loop(r);
    free_start(r);
    const Iron_Node ***quiet = r->quiet;
    r->quiet = NULL;   /* (what a block does not do on one way it may do on another) */
    long long steps;
    r->worlds = r->joint = r->trusts = true;
    r->steps_max = STEPS_PAIR;
    Path **ways = NULL;   /* stb_ds */
    struct { uint64_t key; bool value; } *known = NULL;   /* stb_ds: the turns of another loop may have left the same in each order */
    for (int k = 0; k < 2; k++) {
        Path *all = k ? r->in_order : r->from_main;
        for (ptrdiff_t i = 0; i < arrlen(all); i++) {
            const uint64_t h = way_hash(&all[i]);
            if (all[i].guessed || all[i].held || hmgeti(known, h) >= 0) continue;
            hmput(known, h, true);
            arrput(ways, &all[i]);
        }
    }
    /* What the turns only read is asked in a second pass (#4251): it takes more steps and more values,
     * and two turns that write one place are not to go unseen for that. */
    for (int reads = 0; reads < 2 && !arrlen(*out); reads++) {
        steps = STEPS_WAYS;
        r->ordered = 0;
        for (ptrdiff_t i = 0; i < arrlen(ways) && steps > 0 && !arrlen(*out); i++) {
            /* (one that asks much leaves something for those after it) */
            const long long after = arrlen(ways) - i, share = steps / (after < WAYS_SHARE ? after : WAYS_SHARE);
            long long here = share;
            from_way(r, ways[i], reads, &here, out);
            steps -= share - here;
        }
    }
    arrfree(ways);
    hmfree(known);
    r->worlds = r->joint = r->trusts = false;
    r->steps_max = STEPS_TURN;
    r->quiet = quiet;
    arrsetlen(r->world, 0);
}

/* The turns from what `main` left, where two names may be of one thing (Run.two_names). This only
 * adds findings. */
static void from_main(Run *r, bool each_way, Iron_TurnClash **out) {
    const bool ended = r->ended, unsaid = r->unsaid, told = r->told, leaves = r->leaves, apart = r->asks_apart, withheld = r->withheld, more = r->asks_more;
    const Iron_Node ***quiet = r->quiet;
    r->quiet = NULL;
    r->leaves = false;
    turn_against_turn(r, out);
    if (!arrlen(*out) && each_way) from_each_way(r, out);
    r->quiet = quiet;
    r->ended = ended, r->unsaid = unsaid, r->told = told, r->leaves = leaves, r->asks_apart = apart, r->withheld = withheld, r->asks_more = more;
}

/* What makes the turns collide may be a value that no caller puts there: `on.get() ==
 * 2`, where `on` is 0 and is set to 1 (against_each_other). Where every way of `main` to
 * the loop is told, every order of the steps of all turns is followed from each, with
 * every answer. When no two turns are ever about to write one place, and none reads
 * what another one writes, they do not race. A task that was started before the loop is no
 * turn of it, and may do so all the same. Anything that is not followed to its end
 * leaves the error where it is.
 *
 * `run(b, f)` and once more `run(b, f)` (#4284): what the second loop starts with was calculated
 * with the turns of the first one in one order. It is what every order leaves when those that
 * were followed for the proof of the first one all came to the same. */
static bool is_told_way(const Path *w) { return !w->guessed && !w->held && !w->others_ran && !w->tasks; }

static bool never_together(Run *r) {
    if (r->together_known) return r->together_never;
    r->together_known = true;
    if (!r->program || !iron_borrow_whole_program(r->program)) return false;
    ways_to_loop(r);
    Path *ways = r->from_main;
    ptrdiff_t count = arrlen(ways);
    bool never = r->main_told && count > 0;
    for (ptrdiff_t i = 0; i < count && never; i++) never = is_told_way(&ways[i]);
    int last = 0;   /* the most runs before one */
    if (!never && r->first_ways > 0 && !r->by_global) {
        never = true;
        ways = r->in_order, count = r->first_ways;
        for (ptrdiff_t i = 0; i < count && never; i++) never = is_told_way(&ways[i]), last = ways[i].came > last ? ways[i].came : last;
    }
    if (!never) return false;
    const Start start = r->start;
    const bool worlds = r->worlds, joint = r->joint, trusts = r->trusts, leaves = r->leaves, asks = r->asks, unsaid = r->unsaid, more = r->asks_more;
    const int steps_max = r->steps_max, total = r->total, wrote = r->wrote;
    const long long ordered = r->ordered;
    const Iron_Node ***quiet = r->quiet;
    struct Pair *around = r->pair;
    const bool meets = *r->meets;
    Renewed *renewed = r->renewed;
    r->renewed = NULL;   /* (what was said of blocks that are not run elsewhere) */
    Pair pair;
    memset(&pair, 0, sizeof(pair));
    pair.chosen = true;
    r->quiet = NULL;
    r->pair = &pair;
    r->worlds = r->joint = r->trusts = true;
    r->ordered = 0;
    for (ptrdiff_t i = 0; i < count && never; i++) {
        pair.now = -1;
        r->way = &ways[i];
        r->start = r->way->start;
        r->ways = r->drawn = 0;
        arrsetlen(r->world, 0);
        do {
            never = in_every_order(r, &ways[i], NULL, NULL);
            if (ways[i].came < last) never &= r->one_end && !arrlen(r->world);
        } while (never && next_world(r));
    }
    shfree(pair.shared);
    arrfree(pair.log);
    arrfree(pair.after);
    r->pair = around;
    r->way = NULL;
    forget(r);
    arrsetlen(r->world, 0);
    r->start = start;
    r->quiet = quiet;
    r->worlds = worlds, r->joint = joint, r->trusts = trusts, r->leaves = leaves, r->asks = asks, r->unsaid = unsaid, r->asks_more = more;
    r->steps_max = steps_max, r->total = total, r->wrote = wrote, r->ordered = ordered;
    for (ptrdiff_t i = 0; i < arrlen(r->renewed); i++) arrfree(r->renewed[i].fields);
    arrfree(r->renewed);
    r->renewed = renewed;
    *r->meets = meets;
    r->together_never = never;
    return never;
}

/* `val t = Time.now_ms()`, and then `t > 2 and t < 1000` in a turn that uses an atomic (#4284): where one
 * answer is for all turns, nothing was told of `t`, and the second question ended the turn. Here each
 * turn reads the same number there, which is asked about as others are. This only adds findings. */
static void two_questions(Run *r, long long *values, Iron_TurnClash **out) {
    r->recalls = true;
    for (int reads = 0; reads < 2 && !arrlen(*out); reads++) once_more(r, reads, values, out);
    if (!arrlen(*out)) from_main(r, true, out);
    r->recalls = false;
}

/* `val g = m.lock()`, `val t = spawn("a") { val c = b }`, `return t.take()` (#4284): a task ran
 * where it was started until here, and with the locks of its turn. It may also run when they
 * are gone, and before each lock and each atomic that the turn uses until then (#4306): `{ val g = m.lock();
 * h = t.take() }`, and then `{ val g = m.lock(); h = null }`. This only adds findings. */
static void tasks_outlive(Run *r, long long *values, Iron_TurnClash **out) {
    r->outlives = r->waited = true;
    for (int uses = 0; uses <= OUTLIVES_MAX && r->waited && !arrlen(*out); uses++) {
        r->outlives_uses = uses;
        r->waited = !uses;
        for (int reads = 0; reads < 2 && !arrlen(*out); reads++) once_more(r, reads, values, out);
        if (!arrlen(*out)) from_main(r, true, out);
    }
    r->outlives_uses = 0;
    r->outlives = false;
}

/* `val g = m.lock()` is the first thing that each turn does, so two turns meet nowhere. But a function
 * that it calls may start a task that is still there when the lock is free again (#4306):
 * `func go(q: shared Hold) { spawn("a") { val d = q.b } }`. */
static void only_tasks(Run *r, long long *values, Iron_TurnClash **out) {
    each_on_its_own(r, values, out);
    if (!r->in_turn && r->leaves) from_main(r, true, out);   /* (which function a value is) */
    arrsetlen(*out, 0);
    r->withheld = false;
    if (r->in_turn) tasks_outlive(r, values, out);
}

bool iron_borrow_turn_run(const Iron_BorrowSummaries *table, const Iron_Program *program, const Iron_ForStmt *loop,
                          Iron_Arena *arena, Iron_TurnClash **out, const Iron_Node ***quiet, bool *all) {
    if (!loop || !loop->body || !loop->iterable) return false;
    Run r;
    memset(&r, 0, sizeof(r));
    bool meets = false;
    r.meets = &meets;
    r.made_of = -1;
    r.bits = WAYS_BITS;
    r.tries = TRIED_ALL;
    r.reached_once = r.beyond = -1;
    r.table = table;
    r.program = program;
    r.loop = loop;
    r.quiet = quiet;
    r.arena = arena;
    r.blocks = iron_borrow_operand_any_blocks();
    r.steps_max = STEPS_TURN;
    r.numbers = NUMBERS_TURNS;
    long long values[TURNS_DEEP];
    bool proved = false, looked = false;
    r.turns_max = TURNS_MAX;
    if (iron_parallel_for_one_turn_at_a_time((const Iron_Node *)loop)) {
        only_tasks(&r, values, out);
        goto looked_at;
    }
    each_on_its_own(&r, values, out);
    if (!arrlen(*out) && r.asks_more && (r.wrote || meets)) {
        read_deep(&r, true);
        start_over(&r);
        each_on_its_own(&r, values, out);
        read_deep(&r, false);
    }
    r.asks_more = false;
    bool leaves = r.leaves;
    together(&r, values, out);
    r.leaves = leaves;
    if (!arrlen(*out) && r.asks_more && (r.wrote || meets)) {
        read_deep(&r, true);
        together(&r, values, out);
        read_deep(&r, false);
    }
    if (!arrlen(*out) && r.asks_apart && (r.wrote || meets)) {
        const bool ended = r.ended, unsaid = r.unsaid;
        read_deep(&r, true);
        r.weighs = true;
        r.tries = TRIED_ALL;
        ways_to_loop(&r);
        r.proved = true;
        start_over(&r);
        each_on_its_own(&r, values, out);
        r.weighs = false;
        read_deep(&r, false);
        r.ended = ended, r.unsaid = unsaid;
        r.told |= r.proved && !arrlen(*out);
        proved = r.proved;
    }
    if (!arrlen(*out) && (!proved || r.asked_again) && (r.leaves || r.asks_apart) && (r.wrote || meets)) {
        const bool ended = r.ended, unsaid = r.unsaid, told = r.told;
        looked = true;
        from_each_way(&r, out);
        r.ended = ended, r.unsaid = unsaid, r.told = told;
    }
    if (!arrlen(*out) && (r.wrote || meets)) {
        reads_on_their_own(&r, values, out);
        if (!arrlen(*out) && r.two_names) from_main(&r, !looked, out);
    }
    if (!arrlen(*out) && r.asked_twice && (r.wrote || meets)) two_questions(&r, values, out);
    if (!arrlen(*out) && r.in_turn) tasks_outlive(&r, values, out);   /* (what a task writes may be up to when it runs) */
    if (!arrlen(*out) && r.withheld && !r.proved) report(&r, &r.aside[0], &r.aside[1], *value_of_turn(&r, values, r.aside[0].turn), *value_of_turn(&r, values, r.aside[1].turn), out);
looked_at:
    /* (What a turn asks may be what no order leaves there: `if z > 0 { val q = b }`, where only that
     * copy would make the number that `z` is of `b.p` more than 0, #4251.) */
    if (arrlen(*out) && never_together(&r)) arrsetlen(*out, 0);
    if (all) *all = !arrlen(*out) && all_is_told(&r, values);
    free_start(&r);
    r.start = r.was;
    free_start(&r);
    forget(&r);
    for (ptrdiff_t i = 0; i < arrlen(r.made); i++) arrfree(r.made[i].slots);
    iron_turn_facts_free(r.facts);
    if (r.methods) iron_method_index_free(r.methods);
    arrfree(r.made);
    arrfree(r.declared);
    arrfree(r.twins);
    arrfree(r.world);
    arrfree(r.stores);
    arrfree(r.redone);
    arrfree(r.waiting);
    arrfree(r.envs);
    arrfree(r.ends);
    arrfree(r.temps);
    arrfree(r.pending);
    arrfree(r.captured);
    hmfree(r.texts);
    for (ptrdiff_t i = 0; i < arrlen(r.renewed); i++) arrfree(r.renewed[i].fields);
    arrfree(r.renewed);
    arrfree(r.defers);
    arrfree(r.unread);
    arrfree(r.others);
    arrfree(r.objs);
    arrfree(r.bindings);
    arrfree(r.frames);
    arrfree(r.assumed);
    arrfree(r.writes);
    arrfree(r.followed);
    arrfree(r.held);
    arrfree(r.taken);
    arrfree(r.used);
    arrfree(r.asked_for);
    arrfree(r.lengths);
    arrfree(r.open);
    arrfree(r.given);
    arrfree(r.calculated);
    arrfree(r.free_params);
    hmfree(r.terms);
    hmfree(r.tried_before);
    hmfree(r.apart_of);
    free_paths(&r.from_main);
    free_paths(&r.from_home);
    free_paths(&r.in_order);
    arrfree(r.late);
    arrfree(r.values);
    arrfree(r.answers);
    arrfree(r.leading);
    hmfree(r.apart_rounds);
    free_parts(&r);
    arrfree(r.written_numbers);
    hmfree(r.alone);
    hmfree(r.on_paths);
    /* Where a turn asked more than whether there is anything, it may be for an
     * answer that two turns were not taken to share that nothing was found. */
    return r.told || (r.ended && !r.unsaid);
}

typedef struct { const Iron_BorrowSummaries *table; const Iron_Program *program; uint64_t h; } HashLoops;

static bool hash_visit(Iron_Visitor *v, Iron_Node *n) {
    HashLoops *h = v->ctx;
    if (n->kind != IRON_NODE_FOR || !((const Iron_ForStmt *)n)->is_parallel) return true;
    Iron_Arena scratch = iron_arena_create(8192);
    Iron_TurnClash *found = NULL;
    const Iron_Node **quiet = NULL;
    bool all = false;
    h->h = hash_u64(h->h, iron_borrow_turn_run(h->table, h->program, (const Iron_ForStmt *)n, &scratch, &found, &quiet, &all));
    h->h = hash_u64(h->h, all);
    for (ptrdiff_t i = 0; i < arrlen(quiet); i++) h->h = hash_u64(hash_u64(h->h, quiet[i]->span.line), quiet[i]->span.col);
    arrfree(quiet);
    h->h = hash_u64(h->h, (uint64_t)arrlen(found));
    for (ptrdiff_t i = 0; i < arrlen(found); i++) {
        h->h = hash_str(hash_str(h->h, found[i].name), found[i].place);
        h->h = hash_str(hash_str(h->h, found[i].first_lock), found[i].second_lock);
        h->h = hash_u64(hash_u64(h->h, (uint64_t)found[i].first), (uint64_t)found[i].second);
        h->h = hash_u64(h->h, found[i].counted | (uint64_t)found[i].first_reads << 1 | (uint64_t)found[i].second_reads << 2);
    }
    arrfree(found);
    iron_arena_free(&scratch);
    return true;
}

uint64_t iron_borrow_turn_run_hash(const Iron_BorrowSummaries *table, const Iron_Program *program, const Iron_Node *decl) {
    HashLoops h = { table, program, 0x7475726e };
    Iron_Visitor v = { &h, hash_visit, NULL };
    iron_ast_walk((Iron_Node *)decl, &v);
    return h.h;
}
