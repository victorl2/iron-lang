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
 *     chain. And two turns are compared only when both assumed the same:
 *     `if h.id == i` asks another question in each turn;
 *   - a guard of a `Mutex` or an `RWLock` is held to the end of its block or
 *     of its expression, as the language has it (manual 7.3), and a write
 *     keeps the locks that were held at it (#3829, "Locks" below);
 *   - the turn is left where something cannot be followed: a task, code that
 *     is not in view, a function value nothing shows, a write through a value
 *     that is not known, the end of a value that has a `drop` block. What
 *     stands was done before that, so only the locks it kept can order it.
 *
 * Two more readings of the loop come after that one, when it found nothing.
 * Where it had to assume an answer, all the answers are taken in turn, for
 * all turns alike ("Every answer"). Where it left a turn, as it does at an
 * atomic, a channel and a value that another turn changes under a lock, two
 * turns are run in one state against each other ("Two turns against each
 * other"). All three only add findings (#3835).
 *
 * How many turns there are is read off the range when it says so. When it
 * does not, there are as many as it takes. */
#include "analyzer/borrow_turn_run.h"

#include "analyzer/borrow.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_receiver.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_turn_facts.h"
#include "analyzer/borrow_turn_locks.h"
#include "analyzer/intrinsics.h"
#include "analyzer/method_index.h"
#include "analyzer/scope.h"
#include "analyzer/thread_safety.h"
#include "analyzer/types.h"
#include "hir/stdlib_origin.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    TURNS_MAX = 64,      /* turns that are followed */
    WAYS_BITS = 3,       /* the first conditions that are taken both ways */
    STEPS_TURN = 4000,   /* nodes looked at in one turn, and for the loop */
    STEPS_LOOP = 60000,
    CALLS_MAX = 48,      /* calls inside each other */
    ROUNDS_MAX = 24,     /* of a loop that nothing says the end of */
    LOCKS_MAX = 256,     /* taken by one turn */
    WRITES_MAX = 512,    /* writes kept of one turn */
    WORLD_BITS = 6,      /* questions that are answered both ways for all turns at once */
    WORLD_TURNS = 16,    /* turns that are followed for each such answer */
    PAIR_TURNS = 4,      /* turns that are run against each other */
    PAIR_CUTS = 6,       /* places of a turn where another one comes in between */
    PAIR_WRITES = 6,     /* writes of a turn where it waits for another one */
    STEPS_PAIR = 1000,   /* nodes looked at in one turn of these, and for the loop */
    STEPS_PAIRS = 150000,
    LIST_MAX = 64        /* elements of a list that is shifted or sorted */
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
    V_VIEW    /* a view of a part of the list `obj`: `count` elements from `n` on (one of all is a V_REF) */
} ValKind;

typedef struct {
    ValKind          kind;
    bool             negated;   /* V_UNKNOWN: a `Bool`, the opposite of what `key` names */
    bool             may_be_null;
    int              obj;
    long long        n;
    int              count;     /* V_VIEW */
    uint64_t         key;       /* V_UNKNOWN: its name, 0 for none; `may_be_null`: of that question */
    bool             capped;    /* V_UNKNOWN: a number, `n` at the most */
    bool             literal;   /* V_UNKNOWN: a string as it is written; another one is another string */
    bool             raw;       /* V_UNKNOWN: what a place held before the loop, and not computed */
    uint64_t         mask;      /* V_UNKNOWN: the places it was computed from, a bit for each; 0: any */
    const Iron_Node *func;
    int              frame;     /* V_FUNC, a lambda: the frame it was written in */
} Val;

typedef struct { const char *name; Val v; } Slot;

/* Two places that are written differently are two locks when both are
 * REACH_SURE: a lock is never copied, so nothing but its own name leads to
 * one that lies in a global, or in a local that made it. */
typedef enum {
    REACH_SURE,
    REACH_OWN,       /* in an object that a declaration made: other handles may lead there, no other such place does */
    REACH_HANDLE,    /* through a `shared` handle: any lock that has one */
    REACH_UNKNOWN    /* a parameter, an element nothing says the index of */
} Reach;

typedef struct {
    /* What a global holds, known by its place; else the turn's own. */
    bool             shared;
    const char      *path;
    const Iron_Node *global;
    const char      *global_name;
    const Iron_Node *root;      /* the declaration whose value its slot "" is */
    bool             list;
    bool             fixed;     /* a list of a fixed length, which is copied as an object is */
    bool             copies;    /* something is a copy of it */
    bool             renews;    /* an object whose copy a `copy` block changes */
    bool             lent;      /* holds a `nocopy` value: a call has the object itself */
    bool             built;     /* holds a builder: a parameter has the object or a copy */
    int              looped;    /* loops that go over it now */
    bool             lost;      /* what it holds is not known any more */
    bool             deep;      /* a copy() of `base`: its lists are copied too */
    Reach            reach;     /* of what is shared: how it was come to */
    bool             given;     /* the turn's own, and put where others find it */
    bool             by_hand;   /* an atomic or a channel */
    bool             whole;     /* a map or a set: its slots are all that it holds */
    bool             in_call;   /* a call has it, or a view is of it: not known there any more once another object is put in its place */
    bool             either;    /* a call has `base` itself or a copy: what changes there is not known here */
    int              maker;     /* in Run.made: the declaration whose initializer made it */
    int              base;      /* what it is a copy of, where it has no slot; -1 */
    int              len;       /* of a list; -1: not known */
    const char      *variant;   /* of an enum */
    const Iron_ObjectDecl *type;   /* what it is, behind an interface too; NULL: not known */
    int              from;      /* what is shared: the object it was declared as, in Run.made; -1 */
    int              room, head;   /* of a channel: how many it takes; the first one is "[head]", `len` the count */
    Slot            *slots;     /* stb_ds: fields, elements ("[0]"), entries, payloads */
} Obj;

typedef struct { bool local; int at; const char *name; } Place;   /* a binding, or a slot of an object */

typedef struct {
    const Iron_Node *decl;
    const char      *name;
    Val              v;
    bool             is_place;   /* a `var` parameter: the place it was given */
    Place            place;
} Binding;

typedef struct { int first, id, below; } Frame;   /* its bindings; for a lambda: the frame around it, else -1 */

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
    uint64_t  datum, mask;
} Assumed;

/* A lock that was taken. */
typedef struct {
    const char *path;    /* NULL: one that the turn made */
    int         obj;
    Reach       reach;
    bool        read;    /* the read guard of an `RWLock` */
    int         since;   /* of one that is held: where Run.taken goes on after it */
    bool        kept;    /* the turn made it, and never gave others anything */
} Lock;

typedef struct {
    const char      *path;
    const Iron_Node *global, *call, *callee;
    Lock            *held, *taken;   /* arena: the locks held at it, and all that were taken */
    int              held_count, taken_count;
    const char      *global_name;
    int              turn, way;   /* `way`: of Run.followed */
    int              times;       /* on this way; the rest is of the first */
    Assumed         *assumed;   /* arena */
    int              assumed_count;
} Write;

/* One way of a turn: its writes, and whether it was followed to the end with
 * every condition of it taken the other way too. */
typedef struct { int turn, first, end; bool whole; } Way;

/* What a global was declared with: a value of Run.made. */
typedef struct { const Iron_Node *decl; const char *name; bool known, busy; Val v; } Declared;

typedef struct { const Iron_Node *expr; int depth; } Deferred;

typedef enum { GO_ON, GO_BREAK, GO_CONTINUE, GO_RETURN } Go;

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
    int                         declaring;  /* an initializer is being run */
    int                         maker;      /* the one: an index of `declared` */
    bool                        either;     /* what is copied now is Obj.either */
    Assumed                    *world;      /* stb_ds: answered for all turns alike */
    bool                        worlds;     /* it is asked there */
    bool                        joint;      /* the turns run in one state, one after or in the other */
    bool                        trusts;     /* what is declared is taken to be there at the start of the loop */
    bool                        unsure;     /* something else than the turns changes what was asked for */
    bool                        set_by_hand;   /* and that is an atomic or a channel */
    bool                        asks;       /* something was assumed at all */
    bool                        leaves;     /* a turn was left somewhere */
    struct Pair                *pair;       /* two turns that are run against each other */
    struct { int obj; const char *name; } *stores;   /* stb_ds: changes of what is shared */
    Deferred                   *defers;     /* stb_ds */
    Lock                       *others;     /* stb_ds: held by a turn that waits */
    int                         steps_max;
    Obj                        *objs;       /* stb_ds */
    Binding                    *bindings;   /* stb_ds */
    Frame                      *frames;     /* stb_ds */
    Assumed                    *assumed;    /* stb_ds, of the way being followed */
    Write                      *writes;     /* stb_ds, of the loop */
    int                         written;    /* those of the way being followed start here */
    Way                        *followed;   /* stb_ds */
    Lock                       *held;       /* stb_ds, the last one taken last */
    Lock                       *taken;      /* stb_ds, by the turn until now */
    Used                       *used;       /* stb_ds: what the turns do to a global or a lock */
    int                         turn;
    uint64_t                    turns_of;   /* what says how many turns there are, when it is not known: */
    long long                   turns_over; /* more than this, since this turn is run */
    int                         ways;       /* how the first conditions are taken, a bit each */
    int                         frame_ids;
    int                         steps, total;
    int                         depth;      /* blocks around the statement */
    int                         ends_at;    /* leaving a block this deep ends a value with a `drop` block; 0: none */
    bool                        makes;      /* the statement made one */
    bool                        gave;       /* something the turn made is where others find it */
    bool                        blocks;     /* the program has such blocks */
    bool                        closures;   /* a lambda was made: it names the bindings as they are */
    bool                        counted;    /* it is known how many turns there are */
    bool                        left;       /* the turn is not followed any further */
    bool                        tried;      /* ... than this statement: a `try` met an `Err`, and the function returns */
    const Iron_Node            *call, *callee;   /* in the body of the loop, being run */
    Val                         result, bound;   /* `bound`: what was bound last */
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
    return v;
}
static Val number(long long n) { return (Val){ .kind = V_INT, .n = n }; }
static Val truth_of(bool b) { return (Val){ .kind = V_BOOL, .n = b }; }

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

static bool is_scalar(const Iron_Type *t) {
    t = bare(t);
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_STRING);
}

/* 64 bits, which wrap (manual 3.2). */
static bool is_int(const Iron_Type *t) { return t && (t->kind == IRON_TYPE_INT || t->kind == IRON_TYPE_INT64); }

/* Is `n` a number of the type? One that is not is left unknown. */
static bool fits(const Iron_Type *t, long long n) {
    if (!t) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_INT: case IRON_TYPE_INT64:   return true;
        case IRON_TYPE_INT8:   return n >= INT8_MIN && n <= INT8_MAX;
        case IRON_TYPE_INT16:  return n >= INT16_MIN && n <= INT16_MAX;
        case IRON_TYPE_INT32:  return n >= INT32_MIN && n <= INT32_MAX;
        case IRON_TYPE_UINT8:  return n >= 0 && n <= UINT8_MAX;
        case IRON_TYPE_UINT16: return n >= 0 && n <= UINT16_MAX;
        case IRON_TYPE_UINT32: return n >= 0 && n <= UINT32_MAX;
        case IRON_TYPE_UINT: case IRON_TYPE_UINT64: return n >= 0;
        default: return false;
    }
}

/* A number as it is written, in the base ten. */
static bool literal(const char *s, long long *n) {
    char *end = NULL;
    if (!s || !*s || (s[0] == '0' && s[1])) return false;
    errno = 0;
    *n = strtoll(s, &end, 10);
    return end && !*end && errno == 0;
}

/* `x op y` in the type; false for what is not calculated here. Only 64 bits
 * are known to wrap. */
static bool calculated(int op, long long x, long long y, const Iron_Type *type, long long *n) {
    unsigned long long a = (unsigned long long)x, b = (unsigned long long)y, v;
    long long exact;
    if (!is_int(type) && ((op == IRON_TOK_PLUS && __builtin_add_overflow(x, y, &exact)) ||
                          (op == IRON_TOK_MINUS && __builtin_sub_overflow(x, y, &exact)) ||
                          (op == IRON_TOK_STAR && __builtin_mul_overflow(x, y, &exact))))
        return false;
    switch (op) {
        case IRON_TOK_PLUS:  v = a + b; break;
        case IRON_TOK_MINUS: v = a - b; break;
        case IRON_TOK_STAR:  v = a * b; break;
        case IRON_TOK_AMP:   v = a & b; break;
        case IRON_TOK_PIPE:  v = a | b; break;
        case IRON_TOK_CARET: v = a ^ b; break;
        case IRON_TOK_SLASH: case IRON_TOK_PERCENT:
            if (y == 0 || y == -1) return false;
            v = (unsigned long long)(op == IRON_TOK_SLASH ? x / y : x % y);
            break;
        case IRON_TOK_SHR:
            if (y < 0 || y > 62 || x < 0) return false;
            v = a >> b;
            break;
        case IRON_TOK_SHL:
            if (y < 0 || y > 62 || x < 0 || x > (LLONG_MAX >> y)) return false;
            v = a << b;
            break;
        default: return false;
    }
    *n = (long long)v;
    return fits(type, *n);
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

/* One that is not followed: a channel, an atomic, a task. */
static bool orders_by_hand(const Iron_Type *t) { return orders(t) && !is_lock(t) && !is_guard(t); }

/* May a value of the type run a `drop` or `copy` block, when it ends or is
 * copied, that does something to what others hold? One that is not Iron ends
 * what is its own. */
static bool runs_blocks(const Run *r, const Iron_Type *t) {
    if (!r->blocks || !t) return false;
    const Iron_Node **run = iron_borrow_operand_blocks_of(t);
    for (ptrdiff_t i = 0; i < arrlen(run); i++) {
        if (iron_borrow_decl_is_foreign(run[i])) continue;
        const Iron_BorrowSummary *s = iron_borrow_summary_of(r->table, run[i]);
        if (!s || !s->steady || s->changed_global_count > 0) return true;
        for (int k = 0; k < s->param_count; k++)
            if (s->params[k].shared_writes) return true;
    }
    return false;
}

/* ── Objects ─────────────────────────────────────────────────────────────── */

static int new_obj(Run *r, bool list) {
    arrput(r->objs, ((Obj){ .base = -1, .from = -1, .list = list, .len = list ? 0 : -1, .maker = r->declaring ? r->maker : -1 }));
    return (int)arrlen(r->objs) - 1;
}

static Slot *slot_in(Run *r, int obj, const char *name) {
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

/* What is at a place of a global that the turn did not write yet. */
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
    if (is_scalar(t)) return datum(key ? key : 1);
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
    o->global_name = of.global_name;
    o->reach = reach;
    /* Come to while a lock is held: what others may change under it is not known. */
    o->lost = !r->joint && arrlen(r->held) > 0 && !stays(r, at);
    o = &r->objs[at];
    if (in->kind == IRON_TYPE_OBJECT && in->object.decl && in->object.decl->generic_param_count == 0) o->type = in->object.decl;
    o->renews = r->blocks && in->kind == IRON_TYPE_OBJECT && iron_borrow_copy_block_in(in);
    o->lent = in->kind == IRON_TYPE_INTERFACE || iron_type_nocopy_part(in) != NULL;
    o->built = iron_type_reaches_builder(in);
    o->fixed = in->kind == IRON_TYPE_ARRAY && in->array.size >= 0;
    o->len = o->fixed && !in->array.is_bounded ? in->array.size : -1;
    return (Val){ .kind = handle ? V_REF : V_OBJ, .obj = at, .key = name_of(2, key ? key : 1, 1),
                  .may_be_null = type->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_WEAK_RC };
}

static Val copied(Run *r, Val v, bool deep);

/* A slot of `obj` that was not known until now; what is a copy of the object
 * has its own from here on. */
static void slot_add(Run *r, int obj, const char *name, Val v) {
    arrput(r->objs[obj].slots, ((Slot){ name, v }));
    for (ptrdiff_t i = 0; r->objs[obj].copies && i < arrlen(r->objs); i++)
        if (r->objs[i].base == obj && !r->objs[i].lost && !slot_in(r, (int)i, name))
            slot_add(r, (int)i, name, copied(r, v, r->objs[i].deep));
}

/* An initializer is run when what it gave is asked for, and not in its turn.
 * So what other declarations made must be the same at any time: is it? */
static bool same_at_any_time(Run *r, int obj, const char *name, const Iron_Type *type);

static Val slot_get(Run *r, int obj, const char *name, const Iron_Type *type) {
    if (!same_at_any_time(r, obj, name, type)) return stop(r);
    Slot *s = slot_in(r, obj, name);
    const Obj o = r->objs[obj];
    if (o.shared && (r->worlds || r->joint) && stale(r, obj, name)) return unknown(0);
    if (s) return s->v;
    Val was;
    if (o.shared && !r->declaring && from_declared(r, obj, name, type, &was)) {
        slot_add(r, obj, name, was);
        return was;
    }
    /* (a lock stays the one it is, but whether there is one may change, and
     * which one a handle leads to) */
    if (o.lost && !((o.shared || o.base >= 0) && is_lock(type) && type->kind != IRON_TYPE_NULLABLE &&
                    (type->kind != IRON_TYPE_RC || !slot_changes(r, obj, name, type))))
        return unknown(0);
    if (o.base >= 0) {
        Val v = slot_get(r, o.base, name, type);
        s = slot_in(r, obj, name);
        if (s) return s->v;
        v = copied(r, v, o.deep);
        slot_add(r, obj, name, v);
        return v;
    }
    Val v = o.shared ? shared_at(r, obj, name, type) : unknown(0);
    slot_add(r, obj, name, v);
    return v;
}

/* The value is put where other turns may find it, with what it leads to:
 * they may change that from now on, under a lock. */
static void give(Run *r, Val v) {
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
        } else {
            Slot *s = slot_in(r, (int)i, name);
            r->objs[i].whole = false;
            if (s) s->v = unknown(0);
            else arrput(r->objs[i].slots, ((Slot){ name, unknown(0) }));
        }
        seen_by_calls(r, (int)i, name);
    }
}

static void slot_put(Run *r, int obj, const char *name, Val v) {
    if (r->declaring && r->objs[obj].maker != r->maker) (void)stop(r);
    if (r->left) return;
    seen_by_calls(r, obj, name);
    if (r->objs[obj].shared) {
        arrsetlen(r->stores, arrlen(r->stores) + 1);
        arrlast(r->stores).obj = obj;
        arrlast(r->stores).name = name;
    }
    if (r->objs[obj].shared || r->objs[obj].given) give(r, v);
    /* A loop goes over the list as it is or as it was, which is not told. */
    if (r->objs[obj].looped > 0) (void)stop(r);
    Slot *s = slot_in(r, obj, name);
    if (s) {
        s->v = v;
        return;
    }
    /* A copy has what was there, which nothing read: it is not followed. */
    for (ptrdiff_t i = 0; r->objs[obj].copies && i < arrlen(r->objs); i++)
        if (r->objs[i].base == obj && !r->objs[i].whole && !slot_in(r, (int)i, name)) r->objs[i].lost = true;
    arrput(r->objs[obj].slots, ((Slot){ name, v }));
}

/* A value that is copied where it is kept: an object is, with the objects in
 * it, but for what its handles share. A list never is, unless the program
 * says so (`deep`). */
static Val copied(Run *r, Val v, bool deep) {
    if (v.kind != V_OBJ || (r->objs[v.obj].list && !r->objs[v.obj].fixed && !deep)) return v;
    int of = v.obj, at = new_obj(r, r->objs[of].list);
    const Obj from = r->objs[of];
    Obj *o = &r->objs[at];
    o->base = of;
    o->deep = deep;
    o->either = r->either;
    o->maker = from.maker;
    o->fixed = from.fixed;
    o->renews = from.renews;
    o->lent = from.lent;
    o->built = from.built;
    o->len = from.len;
    o->variant = from.variant;
    o->type = from.type;
    o->lost = from.lost || from.renews;
    o->whole = from.whole && !o->lost;
    r->objs[of].copies = true;
    r->steps += (int)arrlen(from.slots);
    for (ptrdiff_t i = 0; !from.renews && i < arrlen(r->objs[of].slots); i++) {
        const Slot was = r->objs[of].slots[i];
        Val in = copied(r, was.v, deep);
        arrput(r->objs[at].slots, ((Slot){ was.name, in }));
    }
    v.obj = at;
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
    if (at.kind != V_UNKNOWN || !at.key || at.negated) return NULL;
    char s[32];
    snprintf(s, sizeof(s), "[#%llx]", (unsigned long long)at.key);
    return iron_arena_strdup(r->arena, s, strlen(s));
}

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
static Val kept(Run *r, const Iron_Node *e);
static Val given(Run *r, const Iron_Node *e);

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
        const Iron_Node **run = t ? iron_borrow_operand_blocks_of(t) : NULL;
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
    if (o->root) {
        if (o->root->kind == IRON_NODE_VAL_DECL) return true;
        /* (a summary does not list a global that is a lock) */
        const Slot *s = slot_in(r, obj, "");
        if (s && s->v.kind == V_LOCK) return !slot_changes(r, obj, "", NULL);
        return o->global && !may_change(r, o->global, o->global_name, false);
    }
    return o->reach == REACH_SURE && o->global && !may_change(r, o->global, o->global_name, false);
}

static void comes_between(Run *r);

/* Takes the lock. Others had it before, and changed what they do under it. */
static Val take_lock(Run *r, Val of, bool read) {
    if (r->declaring) return stop(r);
    comes_between(r);
    if (r->left || of.kind != V_LOCK || of.may_be_null || arrlen(r->taken) >= LOCKS_MAX) return stop(r);
    const Obj *o = &r->objs[of.obj];
    Lock l = { .path = o->shared ? o->path : NULL, .obj = of.obj, .reach = o->reach, .read = read };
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
    for (int i = 1; i < argc; i++) (void)eval(r, args[i]);
    int at = new_obj(r, false);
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
        Val in = given(r, mc->args[0]);
        if (r->left || runs_blocks(r, type_of(mc->args[0]))) return stop(r);
        if (r->objs[of.obj].shared || r->objs[of.obj].given) give(r, in);
        s = slot_in(r, of.obj, IN_LOCK);
        if (r->joint) slot_put(r, of.obj, IN_LOCK, in);
        else if (s) s->v = in;
        return unknown(0);
    }
    if (strcmp(mc->method, "get") != 0 || mc->arg_count) return stop(r);
    if (r->joint) return copied(r, slot_get(r, of.obj, IN_LOCK, type_of((const Iron_Node *)mc)), true);
    Val was;
    if (!s && r->objs[of.obj].shared && from_declared(r, of.obj, IN_LOCK, type_of((const Iron_Node *)mc), &was)) return copied(r, was, true);
    const Obj *o = &r->objs[of.obj];
    if (s) return copied(r, s->v, true);
    if (!o->root || o->reach != REACH_SURE || !is_scalar(type_of((const Iron_Node *)mc)) ||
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
    r->objs[at].room = channel ? (v.n > INT_MAX ? INT_MAX : (int)v.n) : 0;
    r->objs[at].len = channel ? 0 : -1;
    if (!channel) arrput(r->objs[at].slots, ((Slot){ IN_LOCK, v }));
    return (Val){ .kind = V_SYNC, .obj = at };
}

static Val compute(Run *r, int op, Val a, Val b, const Iron_Type *type);

static Val by_hand(Run *r, const Iron_MethodCallExpr *mc) {
    if (!r->joint || r->declaring || mc->arg_count > 2) return stop(r);
    const Iron_Type *t = type_of(mc->object);
    const char *m = mc->method;
    int argc = mc->arg_count;
    Val of = eval(r, without_address(mc->object)), args[2];
    for (int i = 0; i < argc; i++) args[i] = given(r, mc->args[i]);
    comes_between(r);
    if (r->left || of.kind != V_SYNC || of.may_be_null) return stop(r);
    int at = of.obj;
    if (named_sync(t, "Channel")) {
        if (r->objs[at].room < 1) return stop(r);
        if (strcmp(m, "send") == 0 && argc == 1) {
            if (r->objs[at].len >= r->objs[at].room) return stop(r);   /* it waits */
            slot_put(r, at, element_name(r, (long long)r->objs[at].head + r->objs[at].len), args[0]);
            r->objs[at].len++;
            return unknown(0);
        }
        if (strcmp(m, "recv") != 0 || argc || r->objs[at].len < 1) return stop(r);
        const Slot *s = slot_in(r, at, element_name(r, r->objs[at].head));
        r->objs[at].head++;
        r->objs[at].len--;
        return s ? s->v : unknown(0);
    }
    if (!named_sync(t, "AtomicInt") && !named_sync(t, "AtomicBool")) return stop(r);
    Iron_Type cell = { .kind = named_sync(t, "AtomicInt") ? IRON_TYPE_INT : IRON_TYPE_BOOL };
    Val was = slot_get(r, at, IN_LOCK, &cell);
    if (strcmp(m, "get") == 0 && argc == 0) return was;
    if (strcmp(m, "compare_and_set") == 0 && argc == 2) {
        bool same = holds(r, compute(r, IRON_TOK_EQUALS, was, args[0], &cell));
        if (same) slot_put(r, at, IN_LOCK, args[1]);
        return truth_of(same);
    }
    bool sum = strcmp(m, "add") == 0;
    if (argc != 1 || (!sum && strcmp(m, "set") != 0 && strcmp(m, "swap") != 0)) return stop(r);
    Val now = sum ? compute(r, IRON_TOK_PLUS, was, args[0], &cell) : args[0];
    slot_put(r, at, IN_LOCK, now);
    return sum ? now : was;
}

/* ── What the turn does ──────────────────────────────────────────────────── */

static void pair_wrote(Run *r, const Obj *o, const char *path);

static bool write_made(Run *r, const Obj *o, const char *path, Write *w) {
    *w = (Write){ .path = path, .global = o->global, .call = r->call, .callee = r->callee, .global_name = o->global_name,
                  .times = 1, .turn = r->turn, .way = (int)arrlen(r->followed), .assumed_count = (int)arrlen(r->assumed) };
    size_t bytes = (size_t)(w->assumed_count + 1) * sizeof(Assumed);
    w->assumed = iron_arena_alloc(r->arena, bytes, _Alignof(Assumed));
    if (!w->assumed) return false;
    memset(w->assumed, 0, bytes);
    for (int i = 0; i < w->assumed_count; i++) w->assumed[i] = r->assumed[i];
    return keep_locks(r, w);
}

/* A write of the slot, or of all of the object (NULL). */
static void wrote(Run *r, int obj, const char *name) {
    const Obj *o = &r->objs[obj];
    if (r->left || !o->shared || !o->global || !r->call) return;
    if (arrlen(r->writes) - r->written >= WRITES_MAX) {
        (void)stop(r);
        return;
    }
    const char *path = path_of(r, o, name ? name : "");
    if (r->pair) {
        pair_wrote(r, o, path);
        return;
    }
    for (ptrdiff_t i = r->written; i < arrlen(r->writes); i++)
        if (strcmp(r->writes[i].path, path) == 0 && same_locks(r, &r->writes[i])) {
            r->writes[i].times++;
            return;
        }
    Write w;
    if (write_made(r, o, path, &w)) arrput(r->writes, w);
}

/* Is the question settled by what is assumed? 1: yes, 0: no, -1: it is not. */
static int settled(const Run *r, uint64_t of, AskKind ask, long long n) {
    long long low = LLONG_MIN, high = LLONG_MAX;
    int is = -1;
    if (r->turns_of && r->turns_of == of) low = r->turns_over + 1;
    const Assumed *all = r->worlds ? r->world : r->assumed;
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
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
    if (ask == ASK_EQUAL) return n < low || n > high ? 0 : low == high ? 1 : is;
    if (ask == ASK_LESS) return high < n ? 1 : low >= n ? 0 : -1;
    return low > n ? 1 : high <= n ? 0 : -1;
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

/* A question about a value that is not known: the answer that this way of
 * the turn assumes. `of` and `n`: the value and the constant it is held
 * against, for one that is no ASK_YES. */
static bool assume_of(Run *r, uint64_t key, AskKind ask, uint64_t of, long long n, About place) {
    if (!key || r->left || r->declaring) {
        (void)stop(r);
        return false;
    }
    for (ptrdiff_t i = 0; i < arrlen(r->assumed); i++)
        if (r->assumed[i].key == key) return r->assumed[i].value;
    for (ptrdiff_t i = 0; r->worlds && i < arrlen(r->world); i++)
        if (r->world[i].key == key) {
            arrput(r->assumed, r->world[i]);
            return r->world[i].value;
        }
    bool ends = n == LLONG_MIN || n == LLONG_MAX;
    int known = ask == ASK_YES || ends ? -1 : settled(r, of, ask, n);
    if (known >= 0) return known;
    r->asks = true;
    ptrdiff_t k = r->worlds ? arrlen(r->world) : arrlen(r->assumed);
    int bits = r->worlds ? WORLD_BITS : WAYS_BITS;
    if (r->worlds && (k >= bits || !is_free(r, place))) {
        (void)stop(r);
        return false;
    }
    Assumed a;
    memset(&a, 0, sizeof(a));
    a.key = key;
    a.ask = ends ? ASK_YES : ask;
    a.of = of;
    a.n = n;
    a.raw = place.raw;
    a.datum = place.datum;
    a.mask = place.mask;
    a.value = k >= bits || !((r->ways >> k) & 1);
    arrput(r->assumed, a);
    if (r->worlds) arrput(r->world, a);
    return a.value;
}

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
    return !v.may_be_null || assume(r, v.key, about_place(v.key));
}

/* ── Bindings ────────────────────────────────────────────────────────────── */

static void bind(Run *r, const Iron_Node *decl, const char *name, Val v) {
    /* A `val` in a loop is another one in each round. */
    for (ptrdiff_t i = arrlen(r->bindings) - 1; i >= arrlast(r->frames).first; i--)
        if (r->bindings[i].decl == decl && strcmp(r->bindings[i].name, name) == 0) {
            if (r->closures) (void)stop(r);
            r->bindings[i].v = r->bound = v;
            return;
        }
    arrput(r->bindings, ((Binding){ .decl = decl, .name = name, .v = v }));
    r->bound = v;
}

/* OUTSIDE: a name from outside the loop. NOT_KNOWN: of a function that has
 * returned. */
enum { OUTSIDE = -1, NOT_KNOWN = -2 };

static int binding_of(const Run *r, const Iron_Symbol *sym) {
    int frame = (int)arrlen(r->frames) - 1;
    int end = (int)arrlen(r->bindings);
    while (frame >= 0) {
        for (int i = end - 1; i >= r->frames[frame].first; i--)
            if (r->bindings[i].decl == sym->decl_node && sym->name && strcmp(r->bindings[i].name, sym->name) == 0) return i;
        if (frame == 0) return OUTSIDE;
        int below = r->frames[frame].below, at = -1;
        for (int i = 0; below >= 0 && i < frame; i++)
            if (r->frames[i].id == below) at = i;
        if (at < 0) return NOT_KNOWN;
        end = r->frames[at + 1].first;
        frame = at;
    }
    return NOT_KNOWN;
}

static bool is_global(const Iron_Node *d) {
    if (d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->is_global;
    return d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global;
}

/* A number that is the same in every run: literals, and other such `val`s. */
static bool constant(const Iron_Node *e, long long *n, int depth) {
    if (!e || depth > 16) return false;
    if (e->kind == IRON_NODE_INT_LIT) return literal(((const Iron_IntLit *)e)->value, n) && fits(type_of(e), *n);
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
    return calculated(b->op, x, y, type_of(e), n);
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
    o->global_name = sym->name;
    o->reach = made_there(d) || (is_global(d) && !orders(behind(type))) ? REACH_SURE : REACH_UNKNOWN;
    o->lost = !r->joint && arrlen(r->held) > 0 && !stays(r, at);
    o = &r->objs[at];
    Val was;
    if (from_declared(r, at, "", type, &was)) {
        slot_add(r, at, "", was);
        return at;
    }
    /* A `val` keeps its length: a list that is one cannot grow. */
    const Iron_ValDecl *v = d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
    const Iron_Node *init = v && v->binding_count == 0 ? v->init : NULL;
    long long n;
    if (constant(init, &n, 0) && fits(type, n)) {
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
    int turn, steps, depth, ends_at;
    uint64_t turns_of;
    long long turns_over;
    bool makes, gave, closures, left, tried;
    const Iron_Node *call, *callee;
    Val result, bound;
} TurnState;

/* Puts the turn aside, for another one or for an initializer. */
static TurnState turn_aside(Run *r) {
    TurnState t = { r->bindings, r->frames, r->assumed, r->held, r->taken, r->others, r->defers,
                    r->turn, r->steps, r->depth, r->ends_at, r->turns_of, r->turns_over,
                    r->makes, r->gave, r->closures, r->left, r->tried, r->call, r->callee, r->result, r->bound };
    r->bindings = NULL;
    r->frames = NULL;
    r->assumed = NULL;
    r->held = r->taken = r->others = NULL;
    r->defers = NULL;
    r->steps = r->depth = r->ends_at = 0;
    r->makes = r->gave = r->closures = r->left = r->tried = false;
    r->call = r->callee = NULL;
    r->turns_of = 0;
    arrput(r->frames, ((Frame){ .first = 0, .id = ++r->frame_ids, .below = -1 }));
    return t;
}

static void turn_back(Run *r, const TurnState *t) {
    arrfree(r->bindings);
    arrfree(r->frames);
    arrfree(r->assumed);
    arrfree(r->held);
    arrfree(r->taken);
    arrfree(r->others);
    arrfree(r->defers);
    r->bindings = t->bindings, r->frames = t->frames, r->assumed = t->assumed;
    r->held = t->held, r->taken = t->taken, r->others = t->others, r->defers = t->defers;
    r->turn = t->turn, r->steps = t->steps, r->depth = t->depth, r->ends_at = t->ends_at;
    r->turns_of = t->turns_of, r->turns_over = t->turns_over;
    r->makes = t->makes, r->gave = t->gave, r->closures = t->closures, r->left = t->left, r->tried = t->tried;
    r->call = t->call, r->callee = t->callee, r->result = t->result, r->bound = t->bound;
}

static void swap_objects(Run *r) {
    Obj *o = r->objs;
    r->objs = r->made;
    r->made = o;
}

/* Names what the declaration made by the way that leads there from it, which
 * is one name for every turn, whichever way it comes. */
static void name_made(Run *r, Val v, const char *path, const Iron_Node *global, const char *name) {
    if ((v.kind != V_REF && v.kind != V_OBJ && v.kind != V_LOCK && v.kind != V_SYNC) || r->made[v.obj].path) return;
    r->made[v.obj].path = path;
    r->made[v.obj].global = global;
    r->made[v.obj].global_name = name;
    for (ptrdiff_t i = 0; i < arrlen(r->made[v.obj].slots); i++)
        name_made(r, r->made[v.obj].slots[i].v, path_of(r, &r->made[v.obj], r->made[v.obj].slots[i].name), global, name);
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
        TurnState turn = turn_aside(r);
        bool outside = r->declaring == 0;
        int maker = r->maker;
        r->maker = (int)at;
        if (outside) swap_objects(r);
        r->declaring++;
        Val made = kept(r, init);
        bool known = !r->left && !r->closures && (made.kind != V_UNKNOWN || made.literal);
        r->declaring--;
        r->maker = maker;
        if (outside) swap_objects(r);
        if (!outside) swap_objects(r);
        if (known && (made.kind == V_LOCK || made.kind == V_SYNC) && !r->made[made.obj].path) r->made[made.obj].root = d;
        if (known) name_made(r, made, is_global(d) ? sym->name : joined(r, "outer ", sym->name), is_global(d) ? d : NULL, sym->name);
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
        if (was.list && !was.lost && was.len >= 0) {
            const Iron_Type *t = behind(type);
            bool grows = t && t->kind == IRON_TYPE_ARRAY && !(of.root && of.root->kind == IRON_NODE_VAL_DECL) && changes(r, IRON_PLACE_LENGTH, NULL, NULL, t->array.elem);
            r->objs[now.obj].len = !grows || r->objs[now.obj].fixed ? was.len : -1;
        }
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
        if (r->stores[i].obj == obj || strcmp(r->stores[i].name, name) != 0) continue;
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
    Val v = eval(r, e);
    return is_new(e) ? v : copied(r, v, false);
}

static const char *field_name(Run *r, const char *field) {
    if (*field < '0' || *field > '9') return field;
    return element_name(r, atoi(field));   /* a part of a tuple */
}

/* The place `e` names; false when it is not followed (the turn is left). */
static bool place_of(Run *r, const Iron_Node *e, Place *p) {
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
                *p = r->bindings[b].is_place ? r->bindings[b].place : (Place){ .local = true, .at = b };
                return true;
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
        Val in = eval(r, f->object);
        if (!r->left && (in.kind == V_REF || in.kind == V_OBJ)) {
            *p = (Place){ .at = in.obj, .name = field_name(r, f->field) };
            return true;
        }
    } else if (e->kind == IRON_NODE_INDEX) {
        const Iron_IndexExpr *x = (const Iron_IndexExpr *)e;
        Val in = eval(r, x->object), at = eval(r, x->index);
        if (in.kind == V_VIEW) {
            if (r->left || at.kind != V_INT || at.n < 0 || at.n >= in.count) {
                (void)stop(r);
                return false;
            }
            *p = (Place){ .at = in.obj, .name = element_name(r, in.n + at.n) };
            return true;
        }
        const char *name = r->left || (in.kind != V_REF && in.kind != V_OBJ) ? NULL : element_of(r, at);
        if (name) {
            const Obj *o = &r->objs[in.obj];
            bool out = at.kind == V_INT && (at.n < 0 || (o->len >= 0 && at.n >= o->len));
            if (!out && o->list && (at.kind == V_INT || o->shared)) {
                *p = (Place){ .at = in.obj, .name = name };
                return true;
            }
        }
    }
    (void)stop(r);
    return false;
}

static Val read_place(Run *r, Place p, const Iron_Type *type) {
    return p.local ? r->bindings[p.at].v : slot_get(r, p.at, p.name, type);
}

/* Another value is put where the object lies, and in it what it held by
 * value. Who was lent it, or has a view of it, may read either. */
static void replaced(Run *r, int obj, int depth) {
    for (ptrdiff_t i = 0; depth < 8 && i < arrlen(r->objs[obj].slots); i++)
        if (r->objs[obj].slots[i].v.kind == V_OBJ) replaced(r, r->objs[obj].slots[i].v.obj, depth + 1);
    if (r->objs[obj].in_call) {
        arrsetlen(r->objs[obj].slots, 0);
        r->objs[obj].lost = true;
    }
    seen_by_calls(r, obj, NULL);
}

static void write_place(Run *r, Place p, Val v, const Iron_Type *type) {
    if (r->left) return;
    const Slot *slot = p.local ? NULL : slot_in(r, p.at, p.name);
    Val old = p.local ? r->bindings[p.at].v : slot ? slot->v : unknown(0);
    if (old.kind == V_OBJ && !(v.kind == V_OBJ && v.obj == old.obj)) replaced(r, old.obj, 0);
    if (p.local) {
        r->bindings[p.at].v = v;
    } else {
        wrote(r, p.at, p.name);
        slot_put(r, p.at, p.name, v);
        if (r->left) return;
    }
    /* What was there ends here. */
    if (runs_blocks(r, type)) (void)stop(r);
}

/* ── Expressions ─────────────────────────────────────────────────────────── */

/* The name of the value, as a part of that of another. */
static uint64_t key_of(const Run *r, Val v) {
    switch (v.kind) {
        case V_INT:  return name_of(4, 1, (uint64_t)v.n * 2 + 1);
        case V_BOOL: return name_of(5, 1, (uint64_t)v.n + 1);
        case V_NULL: return 6;
        case V_UNKNOWN: return v.negated ? name_of(7, v.key, 1) : v.key;
        case V_REF: case V_OBJ:
            return r->objs[v.obj].shared ? name_of(8, hash_str(9, r->objs[v.obj].path) | 1, 1) : 0;
        case V_FUNC: case V_LOCK: case V_GUARD: case V_SYNC: case V_VIEW: return 0;
    }
    return 0;
}

static Val negated(Val v) {
    if (v.kind == V_BOOL) v.n = !v.n;
    else v.negated = !v.negated;
    return v;
}

static Val compute(Run *r, int op, Val a, Val b, const Iron_Type *type) {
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
        if (calculated(op, a.n, b.n, type, &n)) return number(n);
        if ((op == IRON_TOK_SLASH || op == IRON_TOK_PERCENT) && b.n == 0) return stop(r);
    }
    if (a.kind == V_REF || b.kind == V_REF || a.kind == V_OBJ || b.kind == V_OBJ || a.kind == V_VIEW || b.kind == V_VIEW)
        return unknown(0);
    /* Two strings as they are written. */
    if (op == IRON_TOK_EQUALS && a.literal && b.literal) return truth_of(a.key == b.key);
    if (op == IRON_TOK_EQUALS || op == IRON_TOK_LESS) {
        bool swap = a.kind == V_INT || a.literal;
        Val of = swap ? b : a, c = swap ? a : b;
        uint64_t key = name_of(100 + (uint64_t)op, key_of(r, a), key_of(r, b));
        if (of.kind == V_UNKNOWN && !of.literal && !of.negated && key &&
            (c.kind == V_INT || (c.literal && op == IRON_TOK_EQUALS)))
            return truth_of(assume_of(r, key, op == IRON_TOK_EQUALS ? ASK_EQUAL : swap ? ASK_MORE : ASK_LESS, of.key,
                                      c.kind == V_INT ? c.n : (long long)(c.key >> 2), about(of)));
    }
    return computed(name_of(100 + (uint64_t)op, key_of(r, a), key_of(r, b)), a, b);
}

static Go run_block(Run *r, const Iron_Node *body);
static Go run_statement(Run *r, const Iron_Node *s);

/* What a parameter that is not `var` has. A value that is lent may be the
 * object itself or a copy, by its size. */
static Val passed(Run *r, Val v, bool lent) {
    if (v.kind != V_OBJ) return v;
    const Iron_ObjectDecl *is = r->objs[v.obj].type;
    if (is && is->is_nocopy && !r->objs[v.obj].built) {   /* there is only the one */
        r->objs[v.obj].in_call = true;
        return v;
    }
    bool built = r->objs[v.obj].built;
    r->either = lent || r->objs[v.obj].lent;
    v = copied(r, v, false);
    r->either = false;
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

/* The body of `fn` with what it is given: a function, a method (`recv` is
 * the receiver) or a lambda. The arguments are in the tree, or `made`. */
static Val run_with(Run *r, const Iron_Node *call, Val f, const Val *recv, Iron_Node *const *args, const Val *made, int argc) {
    const Iron_Node *fn = f.func;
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
    if (recv) {
        const char *name = first ? ((const Iron_Param *)params[0])->name : "self";
        arrput(bound, ((Binding){ .decl = first ? params[0] : fn, .name = name, .v = *recv }));
    }
    for (int i = 0; i < argc && !r->left; i++) {
        const Iron_Param *p = (const Iron_Param *)params[first + i];
        Binding b = { .decl = params[first + i], .name = p->name };
        if (!p->name || p->kind != IRON_NODE_PARAM || (!r->joint && (orders_by_hand(p->resolved_type) || (!made && orders_by_hand(type_of(args[i]))))) ||
            (p->is_var && (made || orders(p->resolved_type)))) {
            (void)stop(r);
        } else if (made) {
            b.v = passed(r, made[i], true);
        } else if (p->is_var) {
            b.is_place = place_of(r, args[i], &b.place);
        } else {
            b.v = eval(r, args[i]);
            const Iron_Type *t = bare(p->resolved_type);
            if (t && t->kind == IRON_TYPE_VIEW) {   /* a list that is given to it is lent as it is */
                if (b.v.kind == V_OBJ) b.v = viewed(r, b.v.obj);
            } else if ((!t || t->kind != IRON_TYPE_PTR) && !is_new(args[i])) b.v = passed(r, b.v, t && t->kind == IRON_TYPE_INTERFACE);
        }
        arrput(bound, b);
    }
    Val result = unknown(0);
    if (!r->left) {
        bool top = r->call == NULL, makes = r->makes;
        if (top) r->call = call, r->callee = fn;
        arrput(r->frames, ((Frame){ .first = (int)arrlen(r->bindings), .id = ++r->frame_ids,
                                    .below = fn->kind == IRON_NODE_LAMBDA ? f.frame : -1 }));
        for (ptrdiff_t i = 0; i < arrlen(bound); i++) arrput(r->bindings, bound[i]);
        r->result = (Val){ .kind = V_NULL };
        Go go = run_block(r, body);
        result = go == GO_RETURN ? r->result : unknown(0);
        arrsetlen(r->bindings, arrlast(r->frames).first);
        (void)arrpop(r->frames);
        r->makes = makes;
        if (top) r->call = r->callee = NULL;
    }
    arrfree(bound);
    return result;
}

static Val run_function(Run *r, const Iron_Node *call, Val f, const Val *recv, Iron_Node *const *args, int argc) {
    return run_with(r, call, f, recv, args, NULL, argc);
}

/* Puts the elements of the list, which are all known, in another order;
 * false when that is not followed. */
static bool moves_elements(Run *r, const Iron_MethodCallExpr *mc, int obj, const Val *args, Val *v) {
    const char *m = mc->method;
    const Iron_Type *elem = behind(type_of(mc->object))->array.elem;
    int len = r->objs[obj].len, at = 0;
    *v = unknown(0);
    if ((r->objs[obj].shared && !r->joint) || r->objs[obj].lost || len < 0 || len > LIST_MAX || r->objs[obj].looped > 0) return false;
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
    Val was[LIST_MAX + 1];
    for (int i = 0; i < len; i++) {
        was[i] = slot_get(r, obj, element_name(r, i), elem);
        if (sort && was[i].kind != V_INT) return false;
    }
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
    return true;
}

/* What a loop goes over. `lent`: its elements are read where they are. */
typedef struct { Val from, to, list, values; const Iron_Type *elem, *value; int table; bool range, lent; } Rounds;

static bool round_at(Run *r, const Rounds *q, long long k, bool sure, Val *v);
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

static Val in_span(Run *r, const Span *s, long long k) { return slot_get(r, s->obj, element_name(r, s->from + k), s->elem); }

/* A new list of them, each with all that is its own. */
static Val listed(Run *r, const Span *s) {
    int obj = new_obj(r, true);
    r->objs[obj].len = (int)s->count;
    for (long long k = 0; k < s->count && k < LIST_MAX && !r->left; k++)   /* (the rest is not known) */
        slot_put(r, obj, element_name(r, k), copied(r, in_span(r, s, k), true));
    return (Val){ .kind = V_OBJ, .obj = obj };
}

static bool is_view(const Iron_Type *t) {
    t = bare(t);
    return t && t->kind == IRON_TYPE_VIEW;
}

/* `xs[a..b]` */
static Val slice(Run *r, const Iron_Node *e) {
    const Iron_SliceExpr *x = (const Iron_SliceExpr *)e;
    Val of = eval(r, x->object), a = x->start ? eval(r, x->start) : number(0), b = x->end ? eval(r, x->end) : unknown(0);
    if (r->left) return unknown(0);
    if (is_scalar(type_of(x->object)))   /* of a string */
        return computed(name_of(38, key_of(r, of), name_of(39, key_of(r, a), x->end ? key_of(r, b) : 1)), of, of);
    Span s;
    if (is_view(type_of(e)) || runs_blocks(r, type_of(x->object)) || !span_of(r, of, type_of(x->object), &s)) return stop(r);
    if (!x->end && s.count >= 0) b = number(s.count);
    return part_of_span(r, &s, a, b) ? listed(r, &s) : unknown(0);
}

/* A method of a view. */
static Val view_method(Run *r, const Iron_MethodCallExpr *mc, Val recv) {
    const Iron_Type *type = type_of(mc->object);
    Val args[2] = { unknown(0), unknown(0) };
    if (mc->arg_count > 2) return stop(r);
    for (int i = 0; i < mc->arg_count; i++) args[i] = eval(r, mc->args[i]);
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
        case IRON_INTR_VIEW_TO_LIST: return known && s.count >= 0 ? listed(r, &s) : unknown(0);
        case IRON_INTR_VIEW_INDEX_OF: {
            if (!known || s.count < 0 || s.count > LIST_MAX || args[0].kind != V_INT) return unknown(0);
            long long at = -1;
            for (long long k = 0; k < s.count && at < 0; k++) {
                Val v = in_span(r, &s, k);
                if (v.kind != V_INT) return unknown(0);
                if (v.n == args[0].n) at = k;
            }
            return at < 0 ? (Val){ .kind = V_NULL } : number(at);
        }
        case IRON_INTR_VIEW_STARTS_WITH: case IRON_INTR_VIEW_ENDS_WITH: case IRON_INTR_VIEW_EQUALS:
        case IRON_INTR_VIEW_TO_STRING: case IRON_INTR_VIEW_LOAD_U64_LE_OR:
            return unknown(0);
        case IRON_INTR_VIEW_FILL: case IRON_INTR_VIEW_COPY_FROM: {
            bool fill = mc->intrinsic == IRON_INTR_VIEW_FILL;
            if (!fill && (!span_of(r, args[0], type_of(mc->args[0]), &from) || from.count < 0 || from.count > s.count)) return stop(r);
            if (!known || s.count < 0 || s.count > LIST_MAX || runs_blocks(r, s.elem) || !is_scalar(s.elem)) return stop(r);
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

/* `forEach`, `map`, `filter` and `reduce` of a list: the function runs for
 * one element after the other, and may not change the list meanwhile. */
static Val run_stage(Run *r, const Iron_MethodCallExpr *mc, int obj, const Iron_Type *elem) {
    bool each = is_method(mc, "forEach", 1), map = is_method(mc, "map", 1), filter = is_method(mc, "filter", 1);
    bool reduce = is_method(mc, "reduce", 2);
    const Iron_Type *made = type_of((const Iron_Node *)mc), *of = behind(type_of(mc->object));
    if (of->array.is_unordered || (!each && !map && !filter && !reduce) || r->objs[obj].lost || runs_blocks(r, type_of(mc->object)) || runs_blocks(r, made))
        return stop(r);
    Val so_far = reduce ? given(r, mc->args[0]) : unknown(0);
    const Iron_Node *fn = mc->args[reduce];
    bool closures = r->closures;
    Val f = eval(r, fn);
    /* One that is written here is gone when the stage is done. */
    if (fn->kind == IRON_NODE_LAMBDA) r->closures = closures;
    if (r->left || f.kind != V_FUNC || iron_borrow_decl_is_foreign(f.func)) return stop(r);
    Rounds q = { .list = { .kind = V_REF, .obj = obj }, .elem = elem, .table = -1, .lent = true };
    int out = map || filter ? new_obj(r, true) : -1, count = 0;
    r->objs[obj].looped++;
    for (long long k = 0; !r->left; k++) {
        Val v;
        size_t assumed = arrlenu(r->assumed);
        if (!round_at(r, &q, k, false, &v) || r->left) break;
        if (k >= ROUNDS_MAX && arrlenu(r->assumed) > assumed) (void)stop(r);
        Val args[2] = { reduce ? so_far : v, v };
        ptrdiff_t held = arrlen(r->held);
        Val got = run_with(r, (const Iron_Node *)mc, f, NULL, NULL, args, reduce ? 2 : 1);
        if (r->left) break;
        let_go(r, held, unknown(0));
        if (reduce) so_far = got;
        if (filter && !holds(r, got)) continue;
        if (filter) got = copied(r, slot_get(r, obj, element_name(r, k), elem), true);
        if (out >= 0 && !r->left) slot_put(r, out, element_name(r, count++), got);
    }
    r->objs[obj].looped--;
    if (out < 0) return reduce ? so_far : unknown(0);
    r->objs[out].len = count;
    return (Val){ .kind = V_OBJ, .obj = out };
}

/* What is known at once of the elements: a sum, or whether one is there. */
static Val of_all(Run *r, const Iron_MethodCallExpr *mc, int obj, const Iron_Type *elem, const Val *in) {
    int len = r->objs[obj].lost ? -1 : r->objs[obj].len;
    if (len < 0 || len > LIST_MAX) return unknown(0);
    Val sum = number(0);
    bool found = false;
    for (int k = 0; k < len && !r->left; k++) {
        Val v = slot_get(r, obj, element_name(r, k), elem);
        bool plain = v.kind == V_INT && (!in || in->kind == V_INT), written = in && v.literal && in->literal;
        if (!plain && !written) return unknown(0);
        if (in) found |= written ? v.key == in->key : v.n == in->n;
        else sum = compute(r, IRON_TOK_PLUS, sum, v, elem);
    }
    return in ? truth_of(found) : is_scalar(type_of((const Iron_Node *)mc)) && is_int(elem) ? sum : unknown(0);
}

/* Is all that is in the map or the set known? */
static bool is_whole(const Run *r, int obj) { return r->objs[obj].whole && !r->objs[obj].lost && !r->objs[obj].shared; }

static bool is_table(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_OBJECT && t->object.elem &&
           (iron_builtin_receiver_use(t, "put") != IRON_RECEIVER_UNKNOWN || iron_builtin_receiver_use(t, "add") != IRON_RECEIVER_UNKNOWN);
}

/* The keys, or the values, of a table as a list. They are in no order that
 * the language says, so more than one of them are some elements each. */
static Val entries_of(Run *r, int obj, bool keys) {
    int out = new_obj(r, true), count = (int)arrlen(r->objs[obj].slots);
    r->objs[out].len = count;
    if (count == 1) {
        const Slot s = r->objs[obj].slots[0];
        Val v = s.v;
        if (keys && s.name[1] == '#') {
            v = unknown(strtoull(s.name + 2, NULL, 16));
            v.literal = true;
        } else if (keys) {
            v = number(strtoll(s.name + 1, NULL, 10));
        }
        arrput(r->objs[out].slots, ((Slot){ "[0]", copied(r, v, true) }));
    }
    return (Val){ .kind = V_OBJ, .obj = out };
}

/* A method of a map or a set of the turn, whose entries are all known. False
 * when it is not one of these. */
static bool in_table(Run *r, const Iron_MethodCallExpr *mc, int obj, const Val *args, const Iron_Type *type, Val *v) {
    const char *name = mc->arg_count ? element_of(r, args[0]) : NULL;
    if (name && args[0].kind != V_INT && !args[0].literal) name = NULL;
    Slot *s = name ? slot_in(r, obj, name) : NULL;
    bool map = type->object.elem2 != NULL;
    *v = unknown(0);
    if (is_method(mc, "keys", 0) || is_method(mc, "values", 0)) {
        *v = runs_blocks(r, type) ? stop(r) : entries_of(r, obj, !map || strcmp(mc->method, "keys") == 0);
    } else if (is_method(mc, "len", 0)) {
        *v = number(arrlen(r->objs[obj].slots));
    } else if (!name) {
        return false;
    } else if (is_method(mc, "has", 1)) {
        *v = truth_of(s != NULL);
    } else if (map && !s && (is_method(mc, "get", 1) || is_method(mc, "find", 1))) {
        *v = strcmp(mc->method, "find") == 0 ? (Val){ .kind = V_NULL } : stop(r);   /* (it stops the program) */
    } else if (map && is_method(mc, "get_or", 2)) {
        *v = runs_blocks(r, type) ? stop(r) : s ? copied(r, s->v, true) : args[1];
    } else if (is_method(mc, "remove", 1) || (!map && is_method(mc, "add", 1))) {
        bool add = strcmp(mc->method, "add") == 0;
        *v = truth_of(add ? !s : s != NULL);
        if (add && s) return true;   /* (the item that was there stays) */
        if (runs_blocks(r, type) || r->objs[obj].looped > 0) {
            *v = stop(r);
        } else if (add) {
            slot_put(r, obj, name, args[0]);
        } else if (s) {
            seen_by_calls(r, obj, name);
            s = slot_in(r, obj, name);
            arrdel(r->objs[obj].slots, s - r->objs[obj].slots);
        }
    } else {
        return false;
    }
    return true;
}

/* A built-in method of a list, a map, a set or a StringBuilder. */
static Val run_builtin(Run *r, const Iron_MethodCallExpr *mc, Val recv, bool changes) {
    const Iron_Type *type = behind(type_of(mc->object));
    const char *m = mc->method;
    if (recv.kind != V_REF && recv.kind != V_OBJ) return changes ? stop(r) : unknown(0);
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
        /* A function runs where it is given. */
        if (!t || t->kind == IRON_TYPE_FUNC) return stop(r);
        args[i] = given(r, mc->args[i]);
        if (changes && (r->objs[recv.obj].shared || r->objs[recv.obj].given)) give(r, args[i]);
    }
    if (r->left) return unknown(0);
    bool list = type->kind == IRON_TYPE_ARRAY;
    bool map = type->kind == IRON_TYPE_OBJECT && type->object.elem2 != NULL;
    const Iron_Type *part = list ? type->array.elem : type->kind != IRON_TYPE_OBJECT ? NULL : map ? type->object.elem2 : type->object.elem;
    if (!same_at_any_time(r, obj, part ? "[0]" : "", part)) return stop(r);
    Val moved;
    if (!list && is_table(type) && is_whole(r, obj) && in_table(r, mc, obj, args, type, &moved)) return moved;
    if (list && is_method(mc, "sum", 0)) return of_all(r, mc, obj, part, NULL);
    if (list && is_method(mc, "contains", 1)) return of_all(r, mc, obj, part, &args[0]);
    const Obj o = r->objs[obj];
    if (strcmp(m, "len") == 0)
        return o.len >= 0 && !o.lost ? number(o.len)
             : o.shared && !o.lost ? datum(name_of(10, hash_str(11, o.path) | 1, 1)) : unknown(0);
    if (strcmp(m, "copy") == 0) {
        if (runs_blocks(r, type)) return stop(r);
        return copied(r, (Val){ .kind = V_OBJ, .obj = obj }, true);
    }
    if ((list && (strcmp(m, "get") == 0 || strcmp(m, "get_unchecked") == 0)) || (map && (strcmp(m, "get") == 0 || strcmp(m, "find") == 0))) {
        const char *name = element_of(r, args[0]);
        if (!name || o.lost || (args[0].kind != V_INT && !args[0].literal && !o.shared)) return unknown(0);
        if (list && args[0].kind == V_INT && (args[0].n < 0 || (o.len >= 0 && args[0].n >= o.len))) return (Val){ .kind = V_NULL };
        if (map && !o.shared && o.base < 0 && !slot_in(r, obj, name)) return (Val){ .kind = V_NULL };
        const Iron_Type *elem = list ? type->array.elem : type->object.elem2;
        Val v = slot_get(r, obj, name, elem);
        if (v.kind == V_OBJ && r->objs[v.obj].renews) v = copied(r, v, false);   /* (which a `copy` block changes) */
        if (o.len < 0 && (o.shared || o.base >= 0) && (v.kind == V_REF || v.kind == V_OBJ) && !v.may_be_null &&
            strcmp(m, "get_unchecked") != 0 && r->objs[v.obj].shared) {
            v.may_be_null = true;
            v.key = name_of(12, hash_str(13, r->objs[v.obj].path) | 1, 1);
        }
        return v;
    }
    if (!changes) return unknown(0);
    if (strcmp(m, "view_mut") == 0 || strcmp(m, "spare") == 0) {
        /* (what is written through the view is not followed) */
        arrsetlen(r->objs[obj].slots, 0);
        r->objs[obj].lost = true;
        seen_by_calls(r, obj, NULL);
        return unknown(0);
    }
    bool ends = runs_blocks(r, type);
    if ((list && (strcmp(m, "set") == 0 || strcmp(m, "set_unchecked") == 0) && mc->arg_count == 2) ||
        (map && strcmp(m, "put") == 0 && mc->arg_count == 2)) {
        const char *name = element_of(r, args[0]);
        if (list && args[0].kind == V_INT && (args[0].n < 0 || (o.len >= 0 && args[0].n >= o.len))) return stop(r);
        if (map) wrote(r, obj, "#");
        if (!name || (args[0].kind != V_INT && !args[0].literal && !o.shared)) return stop(r);
        if (!map) wrote(r, obj, name);
        if (r->left) return unknown(0);
        const Slot *was = slot_in(r, obj, name);
        if (was && was->v.kind == V_OBJ && !(args[1].kind == V_OBJ && args[1].obj == was->v.obj)) replaced(r, was->v.obj, 0);
        slot_put(r, obj, name, args[1]);
        return ends ? stop(r) : unknown(0);
    }
    /* The rest changes all of it. */
    wrote(r, obj, "#");
    if (r->left) return unknown(0);
    if (list && moves_elements(r, mc, obj, args, &moved)) return ends ? stop(r) : moved;
    if (list && strcmp(m, "push") == 0 && o.len >= 0 && !o.lost) {
        slot_put(r, obj, element_name(r, o.len), args[0]);
        r->objs[obj].len++;
        return unknown(0);
    }
    if (r->objs[obj].looped > 0) return stop(r);
    /* `take()` moves what it holds to another one, and leaves it empty. */
    bool take = is_method(mc, "take", 0) && !o.shared && !o.given && !o.lost;
    if (take) {
        moved = copied(r, (Val){ .kind = V_OBJ, .obj = obj }, true);
        r->objs[moved.obj].base = o.base;
    }
    arrsetlen(r->objs[obj].slots, 0);
    r->objs[obj].lost = true;
    r->objs[obj].whole = false;
    seen_by_calls(r, obj, NULL);
    if (take || (strcmp(m, "clear") == 0 && !o.shared)) {
        r->objs[obj].whole = is_table(type);
        r->objs[obj].lost = false;
        r->objs[obj].base = -1;
        if (list) r->objs[obj].len = 0;
    }
    if (take) return ends ? stop(r) : moved;
    return ends ? stop(r) : unknown(0);
}

/* What a function that is not followed gives: nothing happens in it when it
 * is `steady` and changes nothing of what it is given. */
static Val unseen(Run *r, const Iron_Node *call, const Iron_BorrowSummary *s, Iron_Node *const *args, int argc) {
    bool quiet = s && s->steady && !s->runs_unknown && !s->unfollowed_call;
    for (int i = 0; quiet && i < s->param_count; i++)
        quiet = !s->params[i].writes && !s->params[i].changes && !s->params[i].shared_writes && !s->params[i].moves;
    if (!quiet) return stop(r);
    uint64_t key = name_of(14, (uint64_t)(uintptr_t)s | 1, 1);
    for (int i = 0; i < argc; i++) {
        if (!is_scalar(type_of(args[i]))) return stop(r);
        key = name_of(15, key, key_of(r, eval(r, args[i])));
    }
    return is_scalar(type_of(call)) ? unknown(key) : unknown(0);
}

/* `Hold(a, b)`: its `init` on a new object. */
static Val construct(Run *r, const Iron_Node *call, Iron_Node *const *args, int argc) {
    const Iron_Type *t = behind(type_of(call));
    if (is_lock(t)) return new_lock(r, args, argc);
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
        }
        if (runs_blocks(r, t)) r->makes = true;
        return v;
    }
    if (!init || init->kind != IRON_NODE_METHOD_DECL || iron_borrow_decl_is_foreign(init) || !((const Iron_MethodDecl *)init)->is_init)
        return stop(r);
    (void)run_function(r, call, (Val){ .kind = V_FUNC, .func = init, .frame = -1 }, &v, args, argc);
    if (runs_blocks(r, t)) r->makes = true;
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
        if (!seen || decl->kind != IRON_NODE_METHOD_DECL) return stop(r);
        if (((const Iron_MethodDecl *)decl)->is_static)
            return run_function(r, e, (Val){ .kind = V_FUNC, .func = decl, .frame = -1 }, NULL, args, argc);
        if (argc == 0) return stop(r);
        object = args[0];
        args++, argc--;
    }
    if (orders_by_hand(type_of(object))) return object == mc->object ? by_hand(r, mc) : stop(r);
    if (orders(type_of(object))) return object == mc->object ? lock_method(r, mc) : stop(r);
    Val recv = eval(r, without_address(object));
    if (r->left) return unknown(0);
    /* A view of all of a list is the list, for as long as it is used. */
    if ((mc->intrinsic == IRON_INTR_LIST_VIEW || mc->intrinsic == IRON_INTR_LIST_VIEW_MUT) && argc == 0 &&
        (recv.kind == V_REF || recv.kind == V_OBJ) && r->objs[recv.obj].list && !r->objs[recv.obj].lost)
        return viewed(r, recv.obj);
    if (mc->intrinsic && is_view(type_of(object))) return view_method(r, mc, recv);
    if (mc->intrinsic || mc->is_builtin_to_string) {
        if (!is_scalar(type_of(object))) return stop(r);
        uint64_t key = name_of(16, hash_str(17, mc->method) | 1, key_of(r, recv));
        for (int i = 0; i < argc; i++) {
            if (!is_scalar(type_of(args[i]))) return stop(r);
            key = name_of(18, key, key_of(r, eval(r, args[i])));
        }
        return unknown(is_scalar(type_of(e)) ? key : 0);
    }
    if (mc->is_value_copy) return copied(r, recv, true);
    if (mc->moves_binding || mc->moves_payload || mc->moves_match_result) return recv;
    bool handle = recv.kind == V_REF;
    if (handle && !seen && (strcmp(mc->method, "copy") == 0 || strcmp(mc->method, "weak") == 0)) {
        const Iron_Type *t = bare(type_of(object));
        if (t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC)) return recv;
    }
    if (handle && !seen && strcmp(mc->method, "shared") == 0) {
        /* A weak handle may outlive the object. */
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
        if (recv.kind != V_OBJ || runs_blocks(r, type_of(object))) return stop(r);
        return copied(r, recv, true);
    }
    if (is_scalar(type_of(object)) && decl && !seen) {
        /* A method of a number or a string, whose body is native. */
        if (!s || !s->steady) return stop(r);
        uint64_t key = name_of(40, (uint64_t)(uintptr_t)s | 1, key_of(r, recv));
        for (int i = 0; i < argc; i++) {
            Val v = eval(r, args[i]);
            key = name_of(41, key, is_scalar(type_of(args[i])) ? key_of(r, v) : 0);
        }
        return is_scalar(type_of(e)) ? unknown(key) : unknown(0);
    }
    const Iron_Type *in = behind(type_of(object));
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
    if ((((const Iron_MethodDecl *)decl)->is_readonly || ((const Iron_MethodDecl *)decl)->is_pure) && (recv.kind == V_OBJ || recv.kind == V_REF) && !r->objs[recv.obj].lent &&
        !r->objs[recv.obj].built) {
        /* It has the object as it was at the call, which runs no block. */
        bool renews = r->objs[recv.obj].renews;
        int of = recv.obj;
        r->objs[of].renews = false;
        recv = copied(r, (Val){ .kind = V_OBJ, .obj = of }, false);
        r->objs[of].renews = r->objs[recv.obj].renews = renews;
    }
    return run_function(r, e, (Val){ .kind = V_FUNC, .func = decl, .frame = -1 }, &recv, args, argc);
}

static Val eval_call(Run *r, const Iron_Node *e) {
    const Iron_CallExpr *ce = (const Iron_CallExpr *)e;
    if (ce->desugared) return eval(r, ce->desugared);
    if (ce->is_primitive_cast) {
        if (ce->arg_count != 1 || !is_scalar(type_of(ce->args[0]))) return stop(r);
        Val v = eval(r, ce->args[0]);
        if (v.kind == V_INT && fits(type_of(e), v.n)) return v;
        const Iron_Type *t = type_of(e);
        return computed(name_of(20 + (t ? (uint64_t)t->kind : 0), key_of(r, v), 1), v, v);
    }
    if (named_type(ce->callee)) return construct(r, e, ce->args, ce->arg_count);
    const Iron_Node *decl = iron_borrow_call_target(r->table, e);
    if (!decl) decl = iron_borrow_bound_callee(e);
    if (decl) {
        if (decl->kind != IRON_NODE_FUNC_DECL) return stop(r);
        if (iron_borrow_decl_is_foreign(decl)) return unseen(r, e, iron_borrow_summary_of(r->table, decl), ce->args, ce->arg_count);
        return run_function(r, e, (Val){ .kind = V_FUNC, .func = decl, .frame = -1 }, NULL, ce->args, ce->arg_count);
    }
    const Iron_Ident *id = ce->callee && ce->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)ce->callee : NULL;
    if (id && id->name && id->resolved_sym && !id->resolved_sym->decl_node) {
        /* A function of the language. */
        bool prints = strcmp(id->name, "print") == 0 || strcmp(id->name, "println") == 0;
        if (strcmp(id->name, "len") == 0 && ce->arg_count == 1) {
            Val v = eval(r, ce->args[0]);
            if (r->left || (v.kind != V_REF && v.kind != V_OBJ) || !r->objs[v.obj].list || r->objs[v.obj].lost) return unknown(0);
            const Iron_Type *of = behind(type_of(ce->args[0]));
            if (!same_length(r, v.obj, !of ? NULL : of->kind == IRON_TYPE_ARRAY ? of->array.elem : of->kind == IRON_TYPE_VIEW ? of->view.elem : NULL))
                return stop(r);
            const Obj *o = &r->objs[v.obj];
            return o->len >= 0 ? number(o->len) : o->shared ? datum(name_of(10, hash_str(11, o->path) | 1, 1)) : unknown(0);
        }
        bool least = strcmp(id->name, "min") == 0, most = strcmp(id->name, "max") == 0;
        uint64_t key = name_of(21, hash_str(22, id->name) | 1, 1);
        Val v[2] = { unknown(0), unknown(0) };
        for (int i = 0; i < ce->arg_count; i++) {
            if (!is_scalar(type_of(ce->args[i]))) return stop(r);
            Val a = eval(r, ce->args[i]);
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
    Val f = eval(r, ce->callee);
    if (r->left || f.kind != V_FUNC || iron_borrow_decl_is_foreign(f.func)) return stop(r);
    return run_function(r, e, f, NULL, ce->args, ce->arg_count);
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
    return assume_of(r, name_of(32, of, which), ASK_EQUAL, of, (long long)(which >> 2), about_place(of));
}

/* `try e`: the value of the `Ok`, or else the function returns the `Err`,
 * which leaves the statement as an end of the turn does (run_statement). */
static Val tried(Run *r, const Iron_UnaryExpr *u, Val v) {
    const Iron_Type *t = bare(type_of(u->operand));
    if (r->left || v.kind != V_OBJ || !t || t->kind != IRON_TYPE_ENUM || !t->enu.decl || runs_blocks(r, t)) return stop(r);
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
    if (ok || r->left) return in;
    int obj = new_obj(r, false);
    r->objs[obj].variant = "Err";
    slot_put(r, obj, payload_name(r, "Err", 0), in);
    if (r->left) return unknown(0);
    r->result = (Val){ .kind = V_OBJ, .obj = obj };
    r->left = r->tried = true;
    return unknown(0);
}

static Val eval_name(Run *r, const Iron_Node *e) {
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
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
        if (constant(init, &n, 0) && fits(type_of(e), n)) return number(n);
    }
    Place p;
    return place_of(r, e, &p) ? read_place(r, p, type_of(e)) : unknown(0);
}

static Val eval(Run *r, const Iron_Node *e) {
    if (!e || r->left) return stop(r);
    if (++r->steps > r->steps_max) return stop(r);
    /* A pointer leads to a place, and what lies there may be replaced. Only
     * the object that was there when it was made is known here. */
    const Iron_Type *is = bare(type_of(e));
    if (is && is->kind == IRON_TYPE_PTR && e->kind != IRON_NODE_NULL_LIT) return stop(r);
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: {
            const char *s = ((const Iron_IntLit *)e)->value;
            long long n;
            if (literal(s, &n) && fits(type_of(e), n)) return number(n);
            return unknown(hash_str(24, s) | 1);
        }
        case IRON_NODE_BOOL_LIT:   return truth_of(((const Iron_BoolLit *)e)->value);
        case IRON_NODE_NULL_LIT:   return (Val){ .kind = V_NULL };
        case IRON_NODE_FLOAT_LIT:  return unknown(hash_str(25, ((const Iron_FloatLit *)e)->value) | 1);
        case IRON_NODE_STRING_LIT: {
            Val v = unknown(hash_str(26, ((const Iron_StringLit *)e)->value) | 1);
            v.literal = true;
            return v;
        }
        case IRON_NODE_INTERP_STRING: {
            const Iron_InterpString *s = (const Iron_InterpString *)e;
            uint64_t key = 27;
            for (int i = 0; i < s->part_count; i++) {
                if (!is_scalar(type_of(s->parts[i]))) return stop(r);
                key = name_of(28, key, key_of(r, eval(r, s->parts[i])));
            }
            return unknown(key);
        }
        case IRON_NODE_IDENT: return eval_name(r, e);
        case IRON_NODE_FIELD_ACCESS:
        case IRON_NODE_INDEX: {
            const Iron_FieldAccess *f = e->kind == IRON_NODE_FIELD_ACCESS ? (const Iron_FieldAccess *)e : NULL;
            if (f && (named_type(f->object) || f->target_text || f->simd_query)) return stop(r);
            if (f && f->object && f->object->kind != IRON_NODE_IDENT && !behind(type_of(f->object))) return stop(r);
            Place p;
            return place_of(r, e, &p) ? read_place(r, p, type_of(e)) : unknown(0);
        }
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            Val v = eval(r, u->operand);
            if (u->op == (Iron_OpKind)IRON_TOK_TRY) return tried(r, u, v);
            if (u->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) return v.kind == V_REF || v.kind == V_OBJ || v.kind == V_VIEW ? v : unknown(0);
            if (u->op == (Iron_OpKind)IRON_TOK_NOT) return v.kind == V_BOOL || v.kind == V_UNKNOWN ? negated(v) : stop(r);
            if (u->op == (Iron_OpKind)IRON_TOK_MINUS && v.kind == V_INT && v.n > LLONG_MIN && fits(type_of(e), -v.n))
                return number(-v.n);
            if (u->op == (Iron_OpKind)IRON_TOK_TILDE && v.kind == V_INT && is_int(type_of(e))) return number(~v.n);
            return is_scalar(type_of(e)) ? computed(name_of(200 + (uint64_t)u->op, key_of(r, v), 1), v, v) : stop(r);
        }
        case IRON_NODE_BINARY: {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            Val left = eval(r, b->left);
            if (b->op == (Iron_OpKind)IRON_TOK_AND || b->op == (Iron_OpKind)IRON_TOK_OR) {
                bool yes = holds(r, left);
                if (r->left || yes == (b->op == (Iron_OpKind)IRON_TOK_OR)) return truth_of(yes);
                return eval(r, b->right);
            }
            Val right = eval(r, b->right);
            return r->left ? unknown(0) : compute(r, b->op, left, right, type_of(e));
        }
        case IRON_NODE_IS: {
            const Iron_IsExpr *is = (const Iron_IsExpr *)e;
            if (is->target_type) {
                Val v = eval(r, is->expr);
                return truth_of(is_type(r, v, type_of(is->expr), is->target_type));
            }
            if (!is->type_name || strcmp(is->type_name, "Null") != 0) return stop(r);
            return truth_of(!is_there(r, eval(r, is->expr)));
        }
        case IRON_NODE_ARRAY_LIT: {
            const Iron_ArrayLit *a = (const Iron_ArrayLit *)e;
            const Iron_Type *t = bare(type_of(e));
            if (a->size || !t || (t->kind != IRON_TYPE_ARRAY && t->kind != IRON_TYPE_TUPLE)) return stop(r);
            int obj = new_obj(r, t->kind == IRON_TYPE_ARRAY);
            r->objs[obj].fixed = t->kind == IRON_TYPE_ARRAY && t->array.size >= 0;
            for (int i = 0; i < a->element_count; i++) slot_put(r, obj, element_name(r, i), given(r, a->elements[i]));
            if (t->kind == IRON_TYPE_ARRAY) r->objs[obj].len = a->element_count;
            return (Val){ .kind = V_OBJ, .obj = obj };
        }
        case IRON_NODE_ENUM_CONSTRUCT: {
            const Iron_EnumConstruct *c = (const Iron_EnumConstruct *)e;
            int obj = new_obj(r, false);
            r->objs[obj].variant = c->variant_name;
            for (int i = 0; i < c->arg_count; i++) slot_put(r, obj, payload_name(r, c->variant_name, i), given(r, c->args[i]));
            return (Val){ .kind = V_OBJ, .obj = obj };
        }
        case IRON_NODE_SLICE: return slice(r, e);
        case IRON_NODE_CALL: {
            Val v = eval_call(r, e);
            if (runs_blocks(r, type_of(e))) r->makes = true;
            return v;
        }
        case IRON_NODE_METHOD_CALL: {
            Val v = eval_method(r, e);
            if (runs_blocks(r, type_of(e))) r->makes = true;
            return v;
        }
        case IRON_NODE_CONSTRUCT: {
            const Iron_ConstructExpr *c = (const Iron_ConstructExpr *)e;
            return c->desugared ? eval(r, c->desugared) : construct(r, e, c->args, c->arg_count);
        }
        case IRON_NODE_RC: {
            const Iron_RcExpr *c = (const Iron_RcExpr *)e;
            Val v = c->list_literal ? stop(r) : eval(r, c->inner);
            if (runs_blocks(r, type_of(e))) r->makes = true;
            if (v.kind == V_LOCK || v.kind == V_SYNC) return v;
            if (v.kind != V_OBJ) return stop(r);
            if (!is_new(c->inner)) v = copied(r, v, false);
            v.kind = V_REF;
            return v;
        }
        case IRON_NODE_HEAP: {
            /* The object is made, and what its name holds later is not known. */
            const Iron_HeapExpr *h = (const Iron_HeapExpr *)e;
            Val v = h->arena_expr ? stop(r) : eval(r, h->inner);
            if (runs_blocks(r, type_of(h->inner))) r->makes = true;
            if (v.kind == V_LOCK || v.kind == V_SYNC || v.kind == V_GUARD) return stop(r);
            return unknown(0);
        }
        case IRON_NODE_LAMBDA:
            r->closures = true;
            /* A copy that a block changes is not what the name has. */
            for (int i = 0; r->blocks && i < ((const Iron_LambdaExpr *)e)->capture_count; i++) {
                if (runs_blocks(r, ((const Iron_LambdaExpr *)e)->captures[i].type)) r->makes = true;   /* it ends with it */
                if (iron_borrow_copy_block_in(((const Iron_LambdaExpr *)e)->captures[i].type)) return stop(r);
            }
            return (Val){ .kind = V_FUNC, .func = e, .frame = arrlast(r->frames).id };
        case IRON_NODE_COMPTIME: return eval(r, ((const Iron_ComptimeExpr *)e)->inner);
        default: return stop(r);
    }
}

/* ── Statements ──────────────────────────────────────────────────────────── */

/* What is kept in a binding, a slot or the result. */
static Val kept(Run *r, const Iron_Node *e) {
    Val v = eval(r, e);
    if (v.kind == V_OBJ && !r->objs[v.obj].list && runs_blocks(r, type_of(e))) r->makes = true;
    return is_new(e) ? v : copied(r, v, false);
}

static const Iron_Node *builtin_range(const Iron_Node *e) {
    const Iron_CallExpr *c = e && e->kind == IRON_NODE_CALL ? (const Iron_CallExpr *)e : NULL;
    const Iron_Ident *id = c && c->callee && c->callee->kind == IRON_NODE_IDENT ? (const Iron_Ident *)c->callee : NULL;
    return id && id->name && strcmp(id->name, "range") == 0 && id->resolved_sym && !id->resolved_sym->decl_node &&
                   (c->arg_count == 1 || c->arg_count == 2) ? e : NULL;
}

static bool rounds_of(Run *r, const Iron_ForStmt *f, Rounds *q) {
    memset(q, 0, sizeof(*q));
    q->table = -1;
    if (f->is_comptime || !f->var_name) return false;
    if (is_table(bare(type_of(f->iterable)))) {
        const Iron_Type *t = bare(type_of(f->iterable));
        Val of = eval(r, f->iterable);
        if (r->left || of.kind != V_OBJ || !is_whole(r, of.obj) || runs_blocks(r, t) || !t->object.elem2 != !f->var_name2) return false;
        q->table = of.obj;
        q->list = entries_of(r, of.obj, true);
        q->elem = t->object.elem;
        if (f->var_name2) q->values = entries_of(r, of.obj, false);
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
    q->list = eval(r, f->iterable);
    q->elem = t->kind == IRON_TYPE_VIEW ? t->view.elem : t->array.elem;
    q->lent = t->kind == IRON_TYPE_VIEW;
    if (q->list.kind >= V_REF && !same_at_any_time(r, q->list.obj, "[0]", q->elem)) (void)stop(r);
    /* It goes over one of a fixed length as it was. */
    if (!r->left && !q->lent && q->list.kind == V_OBJ && r->objs[q->list.obj].fixed && !r->objs[q->list.obj].shared)
        q->list = copied(r, q->list, false);
    return !r->left && (q->list.kind == V_OBJ || q->list.kind == V_REF || q->list.kind == V_VIEW);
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
    if (!part && o->len < 0 && !sure) {
        uint64_t of = o->shared ? hash_str(31, o->path) | 1 : 0;
        About place = about_place(of);
        if (o->shared) place.mask |= bit_of(name_of(10, hash_str(11, o->path) | 1, 1));   /* (how many there are) */
        if (!assume(r, name_of(30, of, key_of(r, number(k))), place)) return false;
    }
    Val in = slot_get(r, q->list.obj, element_name(r, part ? q->list.n + k : k), q->elem);
    r->either = q->lent;
    *v = copied(r, in, false);
    r->either = false;
    return true;
}

static Go run_block(Run *r, const Iron_Node *body) {
    if (!body) return GO_ON;
    if (body->kind != IRON_NODE_BLOCK) return run_statement(r, body);
    const Iron_Block *b = (const Iron_Block *)body;
    Go go = GO_ON;
    int depth = ++r->depth;
    ptrdiff_t held = arrlen(r->held);
    for (int i = 0; i < b->stmt_count && go == GO_ON && !r->left; i++) go = run_statement(r, b->stmts[i]);
    /* What was deferred runs first, the last one first, with the locals and
     * the guards of the block still there (manual 4.9, 6.2). */
    while (!r->left && arrlen(r->defers) && arrlast(r->defers).depth >= depth) {
        const Iron_Node *later = arrpop(r->defers).expr;
        Val result = r->result;
        (void)run_statement(r, later);
        r->result = result;
    }
    if (r->ends_at && depth <= r->ends_at) (void)stop(r);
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
        if (strcmp(is->name, name) != 0) return false;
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
        bind(r, pattern, p->binding_names[i], slot_get(r, v.obj, payload_name(r, p->variant_name, i), type));
    }
    return !r->left;
}

static int plain_operator(int op) {
    switch (op) {
        case IRON_TOK_PLUS_ASSIGN:  return IRON_TOK_PLUS;
        case IRON_TOK_MINUS_ASSIGN: return IRON_TOK_MINUS;
        case IRON_TOK_STAR_ASSIGN:  return IRON_TOK_STAR;
        case IRON_TOK_SLASH_ASSIGN: return IRON_TOK_SLASH;
        case IRON_TOK_AMP_ASSIGN:   return IRON_TOK_AMP;
        case IRON_TOK_PIPE_ASSIGN:  return IRON_TOK_PIPE;
        case IRON_TOK_CARET_ASSIGN: return IRON_TOK_CARET;
        case IRON_TOK_SHL_ASSIGN:   return IRON_TOK_SHL;
        case IRON_TOK_SHR_ASSIGN:   return IRON_TOK_SHR;
        default: return IRON_TOK_EOF;
    }
}

static Go run_one(Run *r, const Iron_Node *s) {
    switch ((int)s->kind) {
        case IRON_NODE_BLOCK: return run_block(r, s);
        case IRON_NODE_VAL_DECL: {
            const Iron_ValDecl *d = (const Iron_ValDecl *)s;
            if (d->binding_count == 0) {
                Val v = kept(r, d->init);
                if (!r->left) bind(r, s, d->name, v);
                return GO_ON;
            }
            Val v = eval(r, d->init);
            const Iron_Type *t = bare(type_of(d->init));
            if (r->left || v.kind != V_OBJ || !t || t->kind != IRON_TYPE_TUPLE) {
                (void)stop(r);
                return GO_ON;
            }
            for (int i = 0; i < d->binding_count; i++)
                if (d->binding_names[i])
                    bind(r, s, d->binding_names[i],
                         copied(r, slot_get(r, v.obj, element_name(r, i), i < t->tuple.elem_count ? t->tuple.elem_types[i] : NULL), false));
            return GO_ON;
        }
        case IRON_NODE_VAR_DECL: {
            const Iron_VarDecl *d = (const Iron_VarDecl *)s;
            Val v = d->init ? kept(r, d->init) : unknown(0);
            if (!r->left) bind(r, s, d->name, v);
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
                Val v = kept(r, a->value);
                Place p;
                if (place_of(r, a->target, &p)) write_place(r, p, v, type);
                return GO_ON;
            }
            int op = plain_operator(a->op);
            Place p;
            if (op == IRON_TOK_EOF || !place_of(r, a->target, &p)) {
                (void)stop(r);
                return GO_ON;
            }
            Val old = read_place(r, p, type), by = eval(r, a->value);
            if (!r->left) write_place(r, p, compute(r, op, old, by, type), type);
            return GO_ON;
        }
        case IRON_NODE_RETURN: {
            const Iron_Node *value = ((const Iron_ReturnStmt *)s)->value;
            Val v = value ? kept(r, value) : (Val){ .kind = V_NULL };
            r->result = v;
            return GO_RETURN;
        }
        case IRON_NODE_BREAK:    return GO_BREAK;
        case IRON_NODE_CONTINUE: return GO_CONTINUE;
        case IRON_NODE_IF: {
            const Iron_IfStmt *f = (const Iron_IfStmt *)s;
            if (f->is_comptime) break;
            ptrdiff_t held = arrlen(r->held);
            bool yes = holds(r, eval(r, f->condition));
            if (r->left) return GO_ON;
            let_go(r, held, unknown(0));   /* before the body (manual 7.3) */
            if (yes) return run_block(r, f->body);
            for (int i = 0; i < f->elif_count; i++) {
                yes = holds(r, eval(r, f->elif_conds[i]));
                if (r->left) return GO_ON;
                let_go(r, held, unknown(0));
                if (yes) return run_block(r, f->elif_bodies[i]);
            }
            return run_block(r, f->else_body);
        }
        case IRON_NODE_WHILE: {
            const Iron_WhileStmt *w = (const Iron_WhileStmt *)s;
            while (!r->left) {
                ptrdiff_t held = arrlen(r->held);
                bool yes = holds(r, eval(r, w->condition));
                if (r->left) break;
                let_go(r, held, unknown(0));
                if (!yes) break;
                Go go = run_block(r, w->body);
                if (go == GO_BREAK) break;
                if (go == GO_RETURN) return go;
            }
            return GO_ON;
        }
        case IRON_NODE_FOR: {
            const Iron_ForStmt *f = (const Iron_ForStmt *)s;
            Rounds q;
            ptrdiff_t held = arrlen(r->held);
            if (f->is_parallel || !rounds_of(r, f, &q)) break;
            let_go(r, held, unknown(0));
            for (long long k = 0; !r->left; k++) {
                Val v;
                size_t assumed = arrlenu(r->assumed);
                if (!round_at(r, &q, k, false, &v) || r->left) break;
                if (k >= ROUNDS_MAX && arrlenu(r->assumed) > assumed) (void)stop(r);
                bind(r, s, f->var_name, v);
                if (f->var_name2) bind(r, s, f->var_name2, slot_get(r, q.values.obj, element_name(r, k), q.value));
                int over = q.range ? -1 : q.table >= 0 ? q.table : q.list.obj;
                int inner = !q.range && v.kind == V_OBJ && r->objs[v.obj].list ? v.obj : -1;
                if (over >= 0) r->objs[over].looped++;
                if (inner >= 0) r->objs[inner].looped++;
                Go go = run_block(r, f->body);
                if (over >= 0) r->objs[over].looped--;
                if (inner >= 0) r->objs[inner].looped--;
                if (go == GO_BREAK) break;
                if (go == GO_RETURN) return go;
            }
            return GO_ON;
        }
        case IRON_NODE_MATCH: {
            const Iron_MatchStmt *m = (const Iron_MatchStmt *)s;
            if (m->is_comptime) break;
            ptrdiff_t held = arrlen(r->held);
            Val v = eval(r, m->subject);
            if (!r->left) let_go(r, held, unknown(0));
            for (int i = 0; i < m->case_count && !r->left; i++) {
                const Iron_MatchCase *c = (const Iron_MatchCase *)m->cases[i];
                if (!c || c->kind != IRON_NODE_MATCH_CASE) break;
                bool yes = matches(r, c->pattern, m->subject, v);
                if (yes && !r->left) return run_block(r, c->body);
            }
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
    bool makes = r->makes;
    r->makes = false;
    ptrdiff_t held = arrlen(r->held);
    Go go = run_one(r, s);
    if (r->tried) {
        r->left = r->tried = false;
        r->bound = unknown(0);
        go = GO_RETURN;
    }
    /* A guard with no name ends with its expression. */
    if (!r->left && arrlen(r->held) > held)
        let_go(r, held, s->kind == IRON_NODE_VAL_DECL || s->kind == IRON_NODE_VAR_DECL ? r->bound : unknown(0));
    /* A value with a `drop` block ends with the statement, or with the block
     * when a binding keeps it. */
    if (r->makes) {
        if (s->kind != IRON_NODE_VAL_DECL && s->kind != IRON_NODE_VAR_DECL) (void)stop(r);
        else if (r->depth > r->ends_at) r->ends_at = r->depth;
    }
    r->makes = makes;
    return r->left ? GO_RETURN : go;
}

/* ── Turns ───────────────────────────────────────────────────────────────── */

static void forget(Run *r) {
    for (ptrdiff_t i = 0; i < arrlen(r->objs); i++) arrfree(r->objs[i].slots);
    arrsetlen(r->objs, 0);
    arrsetlen(r->bindings, 0);
    arrsetlen(r->frames, 0);
    arrsetlen(r->assumed, 0);
    arrput(r->frames, ((Frame){ .first = 0, .id = ++r->frame_ids, .below = -1 }));
    arrsetlen(r->held, 0);
    arrsetlen(r->taken, 0);
    arrsetlen(r->others, 0);
    arrsetlen(r->defers, 0);
    arrsetlen(r->stores, 0);
    arrsetlen(r->twins, 0);
    r->steps = r->depth = r->ends_at = 0;
    r->makes = r->left = r->tried = r->closures = r->gave = false;
    r->call = r->callee = NULL;
    r->turns_of = 0;
}

static void enter_turn(Run *r, const Rounds *q, Val v) {
    bind(r, (const Iron_Node *)r->loop, r->loop->var_name, v);
    r->turns_of = 0;
    if (q->range && v.kind == V_INT && q->to.kind == V_UNKNOWN && !q->to.negated && v.n < LLONG_MAX) {
        r->turns_of = q->to.key;
        r->turns_over = v.n;
    }
}

/* Follows the turn one way; false when there is no such turn. */
static bool run_turn(Run *r, long long *value) {
    forget(r);
    Rounds q;
    Val v;
    if (!rounds_of(r, r->loop, &q) || !round_at(r, &q, r->turn, true, &v) || r->left) return false;
    arrsetlen(r->held, 0);
    arrsetlen(r->taken, 0);
    *value = v.kind == V_INT ? v.n : r->turn;
    r->counted = q.range ? q.from.kind == V_INT && q.to.kind == V_INT : q.list.kind == V_VIEW || r->objs[q.list.obj].len >= 0;
    enter_turn(r, &q, v);
    r->written = (int)arrlen(r->writes);
    (void)run_block(r, r->loop->body);
    r->total += r->steps;
    r->leaves |= r->left;
    for (ptrdiff_t i = r->written; !r->gave && i < arrlen(r->writes); i++) {
        for (int k = 0; k < r->writes[i].held_count; k++) r->writes[i].held[k].kept = !r->writes[i].held[k].path;
        for (int k = 0; k < r->writes[i].taken_count; k++) r->writes[i].taken[k].kept = !r->writes[i].taken[k].path;
    }
    arrput(r->followed, ((Way){ r->turn, r->written, (int)arrlen(r->writes), !r->left && arrlen(r->assumed) <= WAYS_BITS }));
    return true;
}

/* Did `a` assume nothing that `b` did not? */
static bool within(const Write *a, const Write *b) {
    for (int i = 0; i < a->assumed_count; i++) {
        bool same = false;
        for (int k = 0; k < b->assumed_count && !same; k++)
            same = a->assumed[i].key == b->assumed[k].key && a->assumed[i].value == b->assumed[k].value;
        if (!same) return false;
    }
    return true;
}

/* How often the way writes the place. */
static int writes_in(const Run *r, const Way *w, const char *path) {
    int times = 0;
    for (int i = w->first; i < w->end; i++)
        if (strcmp(r->writes[i].path, path) == 0) times += r->writes[i].times;
    return times;
}

/* What the turn assumed for this write says at most whether it makes it: on
 * every other way it makes it as well, or writes nothing in its stead. */
static bool only_whether(const Run *r, const Write *w) {
    if (w->assumed_count == 0) return true;
    if (w->assumed_count > WAYS_BITS) return false;
    const Way *own = &r->followed[w->way];
    for (ptrdiff_t i = 0; i < arrlen(r->followed); i++) {
        const Way *o = &r->followed[i];
        if (o->turn != w->turn || o == own || writes_in(r, o, w->path)) continue;
        if (!o->whole) return false;
        for (int k = o->first; k < o->end; k++)
            if (writes_in(r, own, r->writes[k].path) < writes_in(r, o, r->writes[k].path)) return false;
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
static bool both_happen(const Run *r, const Write *a, const Write *b) {
    if (asks_type(a) || asks_type(b)) return false;
    if (strcmp(a->path, a->global_name) == 0) return within(a, b) || within(b, a);
    return within(a, b) && within(b, a) && only_whether(r, a) && only_whether(r, b);
}

/* The place as the message has it. */
static const char *shown(Run *r, const char *path) {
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
        if (path) return shown(r, strncmp(path, "outer ", 6) == 0 ? path + 6 : path);
    }
    return NULL;
}

typedef struct { char *key; int value; } PathMap;

static void report(Run *r, const Write *a, const Write *b, long long first, long long second, Iron_TurnClash **out) {
    for (ptrdiff_t c = 0; c < arrlen(*out); c++)
        if ((*out)[c].global == b->global && strcmp((*out)[c].name, b->global_name) == 0) return;
    arrput(*out, ((Iron_TurnClash){ .global = b->global, .name = b->global_name, .call = b->call,
                                    .callee = b->callee, .place = shown(r, b->path),
                                    .first = first, .second = second,
                                    .counted = r->counted || b->turn < 2,
                                    .first_lock = lock_shown(r, a), .second_lock = lock_shown(r, b) }));
}

/* ── Every answer ────────────────────────────────────────────────────────── */

/* Which of two places a turn writes may be up to something that is not
 * known: `if page.n == i % 2 { put(pages[i / 2]) } else { put(pages[i % 2]) }`.
 * One answer says nothing then. But every turn gets the same one, so there
 * is a race when each way to answer the questions of all turns has two of
 * them at one place. `Run.world` holds the answers of one such way. */

/* The next way to answer; false when all were taken. */
static bool next_world(Run *r) {
    int asked = (int)arrlen(r->world);
    while (asked > 0 && ((r->ways >> (asked - 1)) & 1)) asked--;
    if (asked == 0) return false;
    r->ways = (r->ways & ((1 << (asked - 1)) - 1)) | (1 << (asked - 1));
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
                if (o->turn == w->turn || o->global != w->global || strcmp(o->path, w->path) != 0 || !can_meet(o, w)) continue;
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
    Write a, b, one, other;
    bool any = false;
    long long first = 0, second = 0;
    r->worlds = true;
    r->total = r->ways = 0;
    arrsetlen(r->world, 0);
    do {
        if (!world_clash(r, values, &one, &other)) {
            any = false;
            break;
        }
        if (!any) a = one, b = other, first = values[a.turn], second = values[b.turn];
        any = true;
    } while (next_world(r));
    if (any) report(r, &a, &b, first, second, out);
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
 * none. */

typedef struct { const char *path; int times; } Count;

typedef struct Pair {
    int      turns;          /* that there are, PAIR_TURNS at the most */
    Rounds   rounds;
    Val      of[PAIR_TURNS];
    int      inner;          /* the turn that comes in between; -1: none */
    int      cut, events;    /* where: before the first turn starts (0), or at its use of a lock number `cut` */
    int      before;         /* turns that ran to their end before these */
    int      between;        /* turns that run to their end while the inner one waits, for `cut` 0 */
    int      wait_at, writes;
    bool     in_inner, waits, met;
    Write    waiting, second;
    PathMap *shared;         /* stb_ds: the places that more than one turn may write, by a bit for each */
    Count   *log;            /* stb_ds: what the turn wrote */
} Pair;

/* What came out of one way to answer. */
typedef struct {
    Count *alone[PAIR_TURNS];
    bool   whole[PAIR_TURNS];
    Write *clashes;          /* stb_ds, two by two */
} World;

static int times_in(const Count *log, const char *path) {
    for (ptrdiff_t i = 0; i < arrlen(log); i++)
        if (strcmp(log[i].path, path) == 0) return log[i].times;
    return 0;
}

static void pair_wrote(Run *r, const Obj *o, const char *path) {
    Pair *p = r->pair;
    ptrdiff_t at = 0;
    while (at < arrlen(p->log) && strcmp(p->log[at].path, path) != 0) at++;
    if (at < arrlen(p->log)) p->log[at].times++;
    else if (at < WRITES_MAX) arrput(p->log, ((Count){ path, 1 }));
    if (p->in_inner) {
        ptrdiff_t s = shgeti(p->shared, path);
        if (s < 0 || !(p->shared[s].value & (p->shared[s].value - 1)) || p->writes++ != p->wait_at) return;
        p->waits = write_made(r, o, path, &p->waiting);
        (void)stop(r);
    } else if (p->waits && p->waiting.global == o->global && strcmp(p->waiting.path, path) == 0) {
        p->met = write_made(r, o, path, &p->second);
        (void)stop(r);
    }
}

static void turn_body(Run *r, int turn) {
    r->turn = turn;
    enter_turn(r, &r->pair->rounds, r->pair->of[turn]);
    (void)run_block(r, r->loop->body);
    r->total += r->steps + 1;
}

/* The other turn runs, until it is about to write. */
static void run_inner(Run *r) {
    Pair *p = r->pair;
    Lock *held = NULL, *mine = NULL;
    for (ptrdiff_t i = 0; i < arrlen(r->held); i++) arrput(held, r->held[i]);
    TurnState outer = turn_aside(r);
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

static void comes_between(Run *r) {
    Pair *p = r->pair;
    if (!p || p->in_inner || p->inner < 0 || p->waits || r->left || r->declaring) return;
    if (++p->events == p->cut) run_inner(r);
}

/* A new state, before any turn. */
static bool begin_run(Run *r) {
    Pair *p = r->pair;
    forget(r);
    p->events = p->writes = 0;
    p->in_inner = p->waits = p->met = false;
    if (!rounds_of(r, r->loop, &p->rounds)) return false;
    r->counted = p->rounds.range ? p->rounds.from.kind == V_INT && p->rounds.to.kind == V_INT : p->rounds.list.kind == V_VIEW || r->objs[p->rounds.list.obj].len >= 0;
    for (p->turns = 0; p->turns < PAIR_TURNS; p->turns++)
        if (!round_at(r, &p->rounds, p->turns, true, &p->of[p->turns])) break;
    return !r->left;
}

/* A third turn runs to its end while another one waits at its write. */
static void run_between(Run *r, int turn) {
    Lock *held = NULL;
    for (ptrdiff_t i = 0; i < arrlen(r->others); i++) arrput(held, r->others[i]);
    TurnState outer = turn_aside(r);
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
    TurnState none = turn_aside(r);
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
        shput(p->shared, p->log[i].path, (at >= 0 ? p->shared[at].value : 0) | (1 << turn));
    }
}

/* What each turn writes alone, and after others. */
static bool look_at_turns(Run *r, World *w) {
    Pair *p = r->pair;
    p->inner = -1;
    if (!begin_run(r) || p->turns < 2) return false;
    int turns = p->turns;
    for (int t = 0; t < turns; t++) {
        if (t && !begin_run(r)) return false;
        w->whole[t] = run_whole(r, t, -1, 0);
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
        if (p->shared[i].value & (p->shared[i].value - 1)) return true;
    return false;
}

/* The turns `outer` and `inner`, after `before` others, and with `between`
 * of them in the middle. False: no more. */
static bool run_against(Run *r, World *w, int outer, int inner, int before, int between) {
    Pair *p = r->pair;
    for (int cut = 0; cut <= (between ? 0 : PAIR_CUTS); cut++) {
        int events = 0;
        for (int at = 0; at < PAIR_WRITES; at++) {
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
            p->before = before;
            p->between = between;
            (void)run_whole(r, outer, inner, cut);
            p->between = 0;
            arrsetlen(p->log, 0);
            events = p->events;
            if (!p->waits) break;
            if (!p->met) continue;
            bool known = false;
            for (ptrdiff_t i = 0; i < arrlen(w->clashes); i += 2) known |= strcmp(w->clashes[i].path, p->second.path) == 0;
            if (known) continue;
            bool swap = p->waiting.turn > p->second.turn;
            arrput(w->clashes, swap ? p->second : p->waiting);
            arrput(w->clashes, swap ? p->waiting : p->second);
            if (arrlen(r->world) == 0 || arrlen(w->clashes) >= 8) return false;
        }
        if (events < cut) break;    /* it has no such place */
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
        if (o == w || times_in(o->alone[turn], path)) continue;
        if (!o->whole[turn]) return false;
        for (ptrdiff_t k = 0; k < arrlen(o->alone[turn]); k++)
            if (times_in(w->alone[turn], o->alone[turn][k].path) < o->alone[turn][k].times) return false;
    }
    return true;
}

static void run_worlds(Run *r, Iron_TurnClash **out) {
    Pair pair;
    World *all = NULL;
    memset(&pair, 0, sizeof(pair));
    r->pair = &pair;
    r->worlds = r->joint = true;
    r->total = r->ways = 0;
    r->steps_max = STEPS_PAIR;
    arrsetlen(r->world, 0);
    long long values[PAIR_TURNS];
    bool every = true, ended;
    do {
        World w;
        memset(&w, 0, sizeof(w));
        run_pairs(r, &w);
        ended = r->total < STEPS_PAIRS || arrlen(w.clashes);
        every &= arrlen(w.clashes) > 0;
        arrput(all, w);
    } while (ended && next_world(r));
    for (int t = 0; t < PAIR_TURNS; t++) values[t] = t < pair.turns && pair.of[t].kind == V_INT ? pair.of[t].n : t;
    for (ptrdiff_t i = 0; i < arrlen(all) && !arrlen(*out); i++)
        for (ptrdiff_t k = 0; k < arrlen(all[i].clashes) && !arrlen(*out); k += 2) {
            const Write *a = &all[i].clashes[k], *b = &all[i].clashes[k + 1];
            bool sure = every && ended;
            /* A setting that is made before the loop, as `mode.set(1)` is. */
            if (!sure && r->set_by_hand) continue;
            if (!sure && (asks_type(a) || asks_type(b))) continue;
            if (!sure && strcmp(a->path, a->global_name) == 0) sure = within(a, b) || within(b, a);
            else if (!sure) sure = ended && within(a, b) && within(b, a) && in_no_other_place(all, &all[i], a->turn, a->path) &&
                                   in_no_other_place(all, &all[i], b->turn, b->path);
            if (sure) report(r, a, b, values[a->turn], values[b->turn], out);
        }
    for (ptrdiff_t i = 0; i < arrlen(all); i++) {
        for (int t = 0; t < PAIR_TURNS; t++) arrfree(all[i].alone[t]);
        arrfree(all[i].clashes);
    }
    arrfree(all);
    shfree(pair.shared);
    arrfree(pair.log);
    r->pair = NULL;
    r->worlds = r->joint = false;
}

/* When other code changes a lock, an atomic or a global that the turns ask,
 * any value may be there when the loop starts. Many of them never are: a
 * count of free places is not set to what makes the turns collide. So the
 * turns must collide from the declared values as well. */
static void against_each_other(Run *r, Iron_TurnClash **out) {
    Iron_TurnClash *found = NULL, *again = NULL;
    r->unsure = r->set_by_hand = false;
    run_worlds(r, &found);
    if (arrlen(found) && r->unsure) {
        r->trusts = true;
        run_worlds(r, &again);
        r->trusts = false;
    }
    if (arrlen(found) && (!r->unsure || (arrlen(again) && again[0].global == found[0].global && strcmp(again[0].name, found[0].name) == 0)))
        arrput(*out, found[0]);
    arrfree(found);
    arrfree(again);
}

/* ── The loop ────────────────────────────────────────────────────────────── */

/* Each turn on its own, a few ways of it. */
static void on_their_own(Run *r, long long *values, Iron_TurnClash **out) {
    int *next = NULL;        /* stb_ds, beside `writes`: an earlier one of the same place, or -1 */
    PathMap *last = NULL;    /* stb_ds */
    for (r->turn = 0; r->turn < TURNS_MAX && r->total < STEPS_LOOP; r->turn++) {
        int first = (int)arrlen(r->writes);
        r->ways = 0;
        if (!run_turn(r, &values[r->turn])) break;
        ptrdiff_t asked = arrlen(r->assumed);
        for (int way = 1; way < 1 << (asked < WAYS_BITS ? asked : WAYS_BITS); way++) {
            r->ways = way;
            if (!run_turn(r, &values[r->turn])) break;
        }
        for (ptrdiff_t i = first; i < arrlen(r->writes); i++) {
            const Write *w = &r->writes[i];
            ptrdiff_t at = shgeti(last, w->path);
            int before = at >= 0 ? last[at].value : -1;
            arrput(next, before);
            shput(last, w->path, (int)i);
            for (int k = before; k >= 0; k = next[k]) {
                const Write *o = &r->writes[k];
                if (o->turn == w->turn || o->global != w->global || strcmp(o->global_name, w->global_name) != 0 ||
                    !can_meet(o, w) || !both_happen(r, o, w))
                    continue;
                report(r, o, w, values[o->turn], values[w->turn], out);
                break;
            }
        }
    }
    shfree(last);
    arrfree(next);
}

void iron_borrow_turn_run(const Iron_BorrowSummaries *table, const Iron_Program *program, const Iron_ForStmt *loop,
                          Iron_Arena *arena, Iron_TurnClash **out) {
    if (!loop || !loop->body || !loop->iterable) return;
    Run r;
    memset(&r, 0, sizeof(r));
    r.table = table;
    r.program = program;
    r.loop = loop;
    r.arena = arena;
    r.blocks = iron_borrow_operand_any_blocks();
    r.steps_max = STEPS_TURN;
    long long values[TURNS_MAX];
    on_their_own(&r, values, out);
    bool leaves = r.leaves;
    if (!arrlen(*out) && r.asks) in_every_world(&r, values, out);
    if (!arrlen(*out) && leaves) against_each_other(&r, out);
    forget(&r);
    for (ptrdiff_t i = 0; i < arrlen(r.made); i++) arrfree(r.made[i].slots);
    iron_turn_facts_free(r.facts);
    if (r.methods) iron_method_index_free(r.methods);
    arrfree(r.made);
    arrfree(r.declared);
    arrfree(r.twins);
    arrfree(r.world);
    arrfree(r.stores);
    arrfree(r.defers);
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
}

typedef struct { const Iron_BorrowSummaries *table; const Iron_Program *program; uint64_t h; } HashLoops;

static bool hash_visit(Iron_Visitor *v, Iron_Node *n) {
    HashLoops *h = v->ctx;
    if (n->kind != IRON_NODE_FOR || !((const Iron_ForStmt *)n)->is_parallel) return true;
    Iron_Arena scratch = iron_arena_create(8192);
    Iron_TurnClash *found = NULL;
    iron_borrow_turn_run(h->table, h->program, (const Iron_ForStmt *)n, &scratch, &found);
    h->h = hash_u64(h->h, (uint64_t)arrlen(found));
    for (ptrdiff_t i = 0; i < arrlen(found); i++) {
        h->h = hash_str(hash_str(h->h, found[i].name), found[i].place);
        h->h = hash_str(hash_str(h->h, found[i].first_lock), found[i].second_lock);
        h->h = hash_u64(hash_u64(h->h, (uint64_t)found[i].first), (uint64_t)found[i].second);
        h->h = hash_u64(h->h, found[i].counted);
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
