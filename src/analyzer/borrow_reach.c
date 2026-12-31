/* borrow_reach.c — what a function can reach: the fully verified fact and
 * strict mode (#966).
 *
 * A stamp speaks for one body. This pass, run on every build once every
 * function has its stamp, follows the calls:
 *
 *   - a function is fully verified when it is verified and every Iron
 *     function it can reach is verified or vouched. Foreign code is outside
 *     the claim and is counted instead (the foreign boundary);
 *   - in a function checked as `strict`, a call that can reach a function
 *     that is not verified is E0381.
 *
 * A call reaches: the function or method it names; through an interface,
 * the method of every type that implements it; through a function value,
 * every function whose value is taken somewhere in the program and every
 * function that writes a lambda, of the same number of parameters. Calls
 * inside a lambda, a spawn or a parallel `for` belong to the function they
 * are written in.
 *
 * Code without an Iron body in this build (the runtime, C, a library read
 * from its stub) has no calls to follow, so a call to it is taken to run
 * what it is given (#3355): the function an argument names, or every
 * function a value of the argument's type may be. What counts is the
 * parameter as declared: code that is given a value of a type parameter
 * cannot call it (`push`, `Channel.send`). The receiver is an argument, and
 * so is a value whose `drop` a library runs. An interface value needs no
 * such rule: a library's interface has no implementor outside it (E0339).
 * A function whose value is taken also counts against `fully_verified` of
 * the function that takes it, as a lambda written there does: C may keep
 * it, and a library may give it to its user. Strict mode reports calls, and
 * does not report that.
 *
 * A global whose type leads to a function hands that function to whoever
 * names the global (#3420). The functions of a program are all in view, so a
 * call through a function value finds them without that. The ones inside a
 * library are not: its stub states above each such global whether every
 * function it may hold is fully verified, and here the global is a unit of
 * its own, a source of function values like a function whose value is taken.
 *
 * Calls the compiler inserts are followed too. A `to_string()` of an
 * interpolation and a deferred call are calls in the tree. The others have
 * no node: a `drop` block runs where a value's scope ends or the value is
 * overwritten, a `copy` block where it is copied, and `hash` and `equals`
 * where it is the key of a Map or a Set. For these a function reaches the
 * blocks of every type one of its expressions has, looking through
 * fields, elements, payloads and handles: more than what runs, never less.
 * A block of a type read from a library stub is declared there without a
 * body and is no unit of the result: its stub states the stamps above the
 * object (borrow_stub.h), and each stated block is a unit of this pass
 * only, with no body and no place in the report. A stub of the format before that states nothing, and its types
 * then count as running a block that is not verified.
 *
 * Nothing here is cached: it reads only stamps and is one walk of each
 * body. E0381 is not a property of the function's own body, so it does not
 * change its stamp and is not part of a stored result (borrow_cache.h). One
 * E0381 is a property of the body and is stored with its result: a call the
 * operand rule can show neither right nor wrong (iron_borrow_call_unproved).
 * It is reported there, and here the function is one that is not verified
 * for those that call it. */

#include "analyzer/analyzer.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_alloc.h"
#include "analyzer/borrow_contract.h"
#include "analyzer/borrow_ratchet.h"
#include "analyzer/borrow_entry.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/borrow_summary.h"
#include "analyzer/stdlib_reach.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const Iron_Node *call;
    int             *targets;    /* stb_ds: units */
    int              value_arity; /* >= 0: through a function value of that many parameters */
    bool             implicit;    /* the compiler inserts the call for a value of this type */
    bool             iface;       /* through an interface: every implementor is a target */
    int              given_to;    /* the unit without a body the call gives the target to, or -1 */
} Site;

/* A call through a function value with an argument that holds code: it
 * hands that over when the function called turns out to have no body. */
typedef struct {
    int              unit;
    const Iron_Node *call;
    const Iron_Type *callee;
} OpenGive;

typedef struct {
    int unit;
    int arity;
} ValueSource;

/* The walk of the types a value holds (type_units). */
typedef struct { const Iron_Type *type; bool key; } HeldType;   /* key: of a Map or a Set */
typedef struct { const Iron_Type *type; int how; } MetType;

/* A type and the functions a value of it leads to (callable_in). */
typedef struct {
    int  *arities;   /* stb_ds */
    bool  handle;    /* through a handle or a pointer: others may share what holds one */
} Callable;

/* A global that holds a function (#3420). */
typedef struct {
    const Iron_Node *decl;
    int              unit;    /* its initializer, or a unit of this pass */
    bool             far;     /* of a library read from its stub */
} Holder;

typedef struct {
    Iron_BorrowResult          *result;
    const Iron_BorrowSummaries *table;
    struct { const Iron_Node *key; int value; }  *unit_of;
    struct { const Iron_Node *key; int *value; } *impls;      /* interface signature -> units */
    struct { const Iron_Node *key; bool value; } *callee_ids; /* identifiers in callee position */
    Site       **sites;      /* per unit, stb_ds */
    ValueSource *sources;    /* stb_ds: what a function value may be */
    int          cur;
    /* Inserted calls. */
    struct { const char *key; int *value; }      *blocks;    /* type name -> drop, copy units */
    HeldType                    *walk_todo;   /* type_units: kept between walks */
    MetType                     *walk_met;
    struct { const Iron_Type *key; int *value; } *of_type;   /* type -> units it may run */
    struct { int key; bool value; }              *cur_seen;  /* units the current one has */
    const char ***builtins;  /* per unit, stb_ds: built-in functions it calls */
    /* Blocks of library types, stated by their stub: units count, count+1, … */
    Iron_BorrowFunc *stub_units;                             /* stb_ds */
    struct { const char *key; int *value; }      *key_blocks; /* type name -> hash, equals */
    struct { const Iron_Type *key; Callable value; } *callable;  /* type -> callable_in */
    Holder                      *holders;     /* stb_ds */
    struct { const Iron_Node *key; int value; } *holder_of;   /* global -> holders */
    int                        **names_held;  /* per unit, stb_ds: the holders of this program it names */
    OpenGive                    *open_gives;  /* stb_ds */
    Iron_BorrowEdge **taken;       /* per unit, stb_ds: the functions whose value it takes */
    /* For dropping run-time checks (#1133): the unit starts a task (a
     * `spawn`, a parallel `for`), or calls a built-in function whose
     * signature can carry a pointer, a handle, a list or a function. */
    bool *starts_task;   /* stb_ds, per unit */
    bool *rough_builtin; /* stb_ds, per unit */
    /* Only whether a kept function reaches a standard library body that was
     * set aside (stdlib_reach.h) is asked: a unit that was not is no target
     * and no source. The walk is the same, so the answer is. */
    bool  only_elided;
    /* For the view of an entry point (borrow_entry.h), only when a report
     * asked for it. */
    bool              entry;
    int             **lambdas;     /* per unit, stb_ds: the parameters of each lambda it writes */
    Iron_Span       **builtin_at;  /* per unit, stb_ds: beside `builtins` */
} Reach;

/* Is `decl`, a unit of the result, one this walk asks about? */
static bool asked(const Reach *x, const Iron_Node *decl) {
    return !x->only_elided || iron_decl_body_elided(decl);
}

/* reason_message of a unit that stands for the blocks of a type whose stub
 * does not state them. */
static const char k_blocks_unknown[] = "the stub does not state the blocks of the type";

/* The same of a global whose stub does not state what it holds. */
static const char k_held_unknown[] = "the stub does not state the functions the global holds";

static int unit_index(Reach *x, const Iron_Node *decl) {
    ptrdiff_t at = decl ? hmgeti(x->unit_of, decl) : -1;
    return at >= 0 ? x->unit_of[at].value : -1;
}

static void add_target(const Reach *x, Site *s, int unit) {
    if (unit < 0) return;
    /* Blocks of library types, past the units of the result, have no body. */
    if (x->only_elided && (unit >= x->result->count || !asked(x, x->result->funcs[unit].decl)))
        return;
    for (int i = 0; i < (int)arrlen(s->targets); i++)
        if (s->targets[i] == unit) return;
    arrput(s->targets, unit);
}

static void add_source(Reach *x, int unit, int arity) {
    /* A global of a library is a unit past those of the result, as in
     * add_target. */
    if (x->only_elided && (unit >= x->result->count || !asked(x, x->result->funcs[unit].decl)))
        return;
    for (int i = 0; i < (int)arrlen(x->sources); i++)
        if (x->sources[i].unit == unit && x->sources[i].arity == arity) return;
    ValueSource s = { unit, arity };
    arrput(x->sources, s);
}

static int decl_arity(const Iron_Node *d) {
    if (d->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)d)->param_count;
    if (d->kind == IRON_NODE_METHOD_DECL) return ((const Iron_MethodDecl *)d)->param_count;
    return -1;
}

/* The call names `decl`: the function itself, or every implementor when it
 * is a signature of an interface. */
static void add_decl_targets(Reach *x, Site *s, const Iron_Node *decl) {
    int unit = unit_index(x, decl);
    if (unit >= 0) {
        add_target(x, s, unit);
        return;
    }
    ptrdiff_t at = hmgeti(x->impls, decl);
    if (at < 0) return;
    s->iface = true;
    for (int i = 0; i < (int)arrlen(x->impls[at].value); i++) add_target(x, s, x->impls[at].value[i]);
}

/* `obj.f(args)` where `f` is a field that holds a function: the number of
 * parameters of that function, else -1. */
static int field_call_arity(const Iron_Node *n) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (!mc->object || !mc->method || mc->intrinsic || mc->is_memberwise || mc->is_builtin_copy ||
        (mc->moves_binding || mc->take_rejected || mc->moves_place) ||
        mc->is_builtin_to_string)
        return -1;
    const Iron_Type *t = ((const Iron_ExprNode *)mc->object)->resolved_type;
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) return -1;
    const Iron_ObjectDecl *od = t->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *fd = (const Iron_Field *)od->fields[i];
        if (!fd || !fd->name || strcmp(fd->name, mc->method) != 0) continue;
        const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
        while (ft && ft->kind == IRON_TYPE_NULLABLE) ft = ft->nullable.inner;
        return (ft && ft->kind == IRON_TYPE_FUNC) ? ft->func.param_count : -1;
    }
    return -1;
}

/* The units a value of type `first` may run without a call being written:
 * the `drop` and `copy` blocks of every object in it, and `hash` and
 * `equals` of the key of a Map or a Set.
 *
 * A pointer is not followed (#1445): destroying or copying a `*T` or a
 * `*unchecked T` leaves the `T` alone, and a pointer has no operation
 * that runs a block of its pointee by itself. A checked pointer reads
 * fields and calls methods; an unchecked one also writes fields. A
 * method is a call the tree has, and a field that is read, copied or
 * overwritten is an expression of its own type, which is followed from
 * there. `free` takes a `heap` binding, whose
 * type is the object, and a `Box[T]` names `T` as its argument. The same
 * holds in `type_blocks` of effects.c and of borrow_stub.c. */
static void type_units(Reach *x, const Iron_Type *first, int **out) {
    /* A list of types still to look at and a set of those met, not
     * recursion with a limit: a long chain of types is followed to its
     * end, since a block left out is a unit nobody looked at (#1617). The
     * list is a stack whose entries are taken in the order they are
     * written. A type met as a key after it was met as something else is
     * looked at again for what a key adds. */
    enum { MET = 1, MET_AS_KEY = 2 };
    /* The set of types met and how: a short list, and past TYPES_LISTED of
     * them a table from a type to its place in the list, so that neither
     * the usual small type nor a long chain pays for the other. */
    enum { TYPES_LISTED = 24 };
    MetType *met = x->walk_met;
    struct { const Iron_Type *key; int value; } *seen = NULL;
    HeldType *todo = x->walk_todo;
    if (met) arrsetlen(met, 0);
    if (todo) arrsetlen(todo, 0);
    #define HELD(x, k) do { HeldType h_ = { (x), (k) }; if (h_.type) arrput(todo, h_); } while (0)
    HELD(first, false);
    while (arrlen(todo) > 0) {
        HeldType h = arrpop(todo);
        const Iron_Type *t = h.type;
        int at = -1;
        if (seen) {
            ptrdiff_t k = hmgeti(seen, t);
            if (k >= 0) at = seen[k].value;
        } else {
            for (int i = 0; at < 0 && i < (int)arrlen(met); i++)
                if (met[i].type == t) at = i;
        }
        int before = at >= 0 ? met[at].how : 0;
        if ((before & MET) && (!h.key || (before & MET_AS_KEY))) continue;
        if (at >= 0) {
            met[at].how |= MET_AS_KEY;
        } else {
            MetType m = { t, MET | (h.key ? MET_AS_KEY : 0) };
            arrput(met, m);
            int n = (int)arrlen(met);
            if (seen) hmput(seen, t, n - 1);
            else if (n > TYPES_LISTED)
                for (int i = 0; i < n; i++) hmput(seen, met[i].type, i);
        }
        bool again = (before & MET) != 0;   /* only what a key adds */
        ptrdiff_t base = arrlen(todo);
        switch ((int)t->kind) {
            case IRON_TYPE_NULLABLE: HELD(t->nullable.inner, h.key); break;
            case IRON_TYPE_RC:       if (!again) HELD(t->rc.inner, false); break;
            case IRON_TYPE_WEAK_RC:  if (!again) HELD(t->weak_rc.inner, false); break;
            case IRON_TYPE_ARRAY:    if (!again) HELD(t->array.elem, false); break;
            case IRON_TYPE_TUPLE:
                for (int i = 0; !again && i < t->tuple.elem_count; i++)
                    HELD(t->tuple.elem_types[i], false);
                break;
            case IRON_TYPE_ENUM:
                if (again) break;
                for (int i = 0; i < t->enu.type_arg_count; i++) HELD(t->enu.type_args[i], false);
                if (t->enu.decl && t->enu.variant_payload_types) {
                    for (int i = 0; i < t->enu.decl->variant_count; i++) {
                        const Iron_EnumVariant *ev =
                            (const Iron_EnumVariant *)t->enu.decl->variants[i];
                        for (int k = 0;
                             ev && t->enu.variant_payload_types[i] && k < ev->payload_count; k++)
                            HELD(t->enu.variant_payload_types[i][k], false);
                    }
                }
                break;
            case IRON_TYPE_OBJECT: {
                const Iron_ObjectDecl *od = t->object.decl;
                if (!od || !od->name) break;
                ptrdiff_t at = again ? -1 : shgeti(x->blocks, od->name);
                for (int i = 0; at >= 0 && i < (int)arrlen(x->blocks[at].value); i++)
                    arrput(*out, x->blocks[at].value[i]);
                if (h.key) {
                    static const char *const names[] = { "hash", "equals" };
                    for (int i = 0; i < 2; i++) {
                        int u = unit_index(x, iron_borrow_method_decl(x->table, od->name, names[i]));
                        if (u >= 0) arrput(*out, u);
                    }
                    ptrdiff_t kat = shgeti(x->key_blocks, od->name);
                    for (int i = 0; kat >= 0 && i < (int)arrlen(x->key_blocks[kat].value); i++)
                        arrput(*out, x->key_blocks[kat].value[i]);
                }
                if (again) break;
                /* Map[K, V], Set[K], Box[T]: the first argument of a keyed
                 * collection is hashed and compared. */
                bool keyed = strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0;
                HELD(t->object.elem, keyed);
                HELD(t->object.elem2, false);
                for (int i = 0; i < od->field_count; i++) {
                    const Iron_Field *fd = (const Iron_Field *)od->fields[i];
                    if (!fd) continue;
                    HELD(fd->resolved_type ? fd->resolved_type : fd->field_type_cached, false);
                }
                break;
            }
            default: break;
        }
        for (ptrdiff_t i = base, k = arrlen(todo) - 1; i < k; i++, k--) {
            HeldType swap = todo[i];
            todo[i] = todo[k];
            todo[k] = swap;
        }
    }
    #undef HELD
    x->walk_todo = todo;
    x->walk_met = met;
    hmfree(seen);
}

/* ── Dropping run-time checks (#1133) ─────────────────────────────────────
 *
 * A type is *plain* when a value of it cannot hold a checked pointer, a
 * heap or arena handle, a `shared` or weak handle, a view, a function, an
 * interface value, a list, a map or a set, or a value of a generic type:
 * nothing a run-time pointer or container check could ever look at. A
 * value of a plain type that crosses from code outside the claim into a
 * function cannot make one of its checks fail. */
static bool elide_type_plain(const Iron_Type *t, const Iron_Type ***seen, int depth) {
    if (!t || depth > 32) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_INT: case IRON_TYPE_INT8: case IRON_TYPE_INT16: case IRON_TYPE_INT32:
        case IRON_TYPE_INT64: case IRON_TYPE_UINT: case IRON_TYPE_UINT8: case IRON_TYPE_UINT16:
        case IRON_TYPE_UINT32: case IRON_TYPE_UINT64: case IRON_TYPE_FLOAT: case IRON_TYPE_FLOAT32:
        case IRON_TYPE_FLOAT64: case IRON_TYPE_BOOL: case IRON_TYPE_STRING: case IRON_TYPE_VOID:
        case IRON_TYPE_NULL: case IRON_TYPE_SIMD:
            return true;
        case IRON_TYPE_NULLABLE:
            return elide_type_plain(t->nullable.inner, seen, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (!elide_type_plain(t->tuple.elem_types[i], seen, depth + 1)) return false;
            return true;
        default:
            break;
    }
    if (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_ENUM) return false;
    /* A type met again on the way is judged where it was met first. */
    for (int i = 0; i < (int)arrlen(*seen); i++)
        if ((*seen)[i] == t) return true;
    arrput(*seen, t);
    if (t->kind == IRON_TYPE_ENUM) {
        for (int i = 0; i < t->enu.type_arg_count; i++)
            if (!elide_type_plain(t->enu.type_args[i], seen, depth + 1)) return false;
        if (!t->enu.decl) return false;
        for (int i = 0; i < t->enu.decl->variant_count; i++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[i];
            if (!ev || ev->payload_count == 0) continue;
            if (!t->enu.variant_payload_types || !t->enu.variant_payload_types[i]) return false;
            for (int k = 0; k < ev->payload_count; k++)
                if (!elide_type_plain(t->enu.variant_payload_types[i][k], seen, depth + 1))
                    return false;
        }
        return true;
    }
    const Iron_ObjectDecl *od = t->object.decl;
    if (!od || !od->name || od->extends_name || t->object.elem || t->object.elem2) return false;
    /* The collections and handles of the runtime keep what they hold
     * out of sight of the field list. */
    static const char *const runtime[] = { "Map", "Set", "Box", "Mutex", "RWLock", "Channel",
                                           "Arena", "Ptr", NULL };
    for (int i = 0; runtime[i]; i++)
        if (strcmp(od->name, runtime[i]) == 0) return false;
    if (od->generic_param_count > 0) return false;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *fd = (const Iron_Field *)od->fields[i];
        if (!fd) return false;
        const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
        if (!elide_type_plain(ft, seen, depth + 1)) return false;
    }
    return true;
}

static bool elide_plain(const Iron_Type *t) {
    const Iron_Type **seen = NULL;
    bool plain = elide_type_plain(t, &seen, 0);
    arrfree(seen);
    return plain;
}

/* A function type whose parameters and result are all plain. */
static bool elide_func_type_plain(const Iron_Type *t) {
    if (!t || t->kind != IRON_TYPE_FUNC) return false;
    for (int i = 0; i < t->func.param_count; i++)
        if (!elide_plain(t->func.param_types[i])) return false;
    return !t->func.return_type || elide_plain(t->func.return_type);
}

/* What a call hands to the declaration's body: its parameters (a `var`
 * parameter is the caller's place, never plain) and, for a method that
 * has one, the receiver. True when every one of them is plain, and the
 * result too when `with_result`. */
static bool elide_decl_plain(const Iron_Node *d, bool with_result) {
    Iron_Node **params = NULL;
    int count = 0;
    const Iron_Type *ret = NULL;
    if (d->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        params = fd->params;
        count = fd->param_count;
        ret = fd->resolved_return_type;
    } else if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        if (md->is_array_extension) return false;
        params = md->params;
        count = md->param_count;
        ret = md->resolved_return_type;
        if (!md->is_static && !md->is_receiver_form) {
            /* `func T.m()`: an implicit receiver of the owning type. */
            const Iron_Type *self = md->owner_sym ? md->owner_sym->type : NULL;
            if (!elide_plain(self)) return false;
        }
    } else {
        return d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_VAR_DECL;
    }
    for (int i = 0; i < count; i++) {
        const Iron_Param *p = (const Iron_Param *)params[i];
        if (!p || p->kind != IRON_NODE_PARAM || p->is_var || p->is_mut_receiver) return false;
        if (!elide_plain(p->resolved_type)) return false;
    }
    return !with_result || !ret || elide_plain(ret);
}

/* ── Code without a body (#3355) ─────────────────────────────────────────── */

/* No body in this build: the runtime's code, C, or a library function. */
static bool bodyless(const Iron_BorrowFunc *f) {
    return f->library || f->stamp == IRON_BORROW_STAMP_FOREIGN;
}

/* The functions a value of type `first` leads to, through anything,
 * pointers included, by their number of parameters (stb_ds, kept in `x`):
 * the code that has the value may call them. A type parameter leads
 * nowhere. */
static const int *callable_in(Reach *x, const Iron_Type *first) {
    if (!first) return NULL;
    ptrdiff_t at = hmgeti(x->callable, first);
    if (at >= 0) return x->callable[at].value.arities;
    int *arities = NULL;
    bool handle = false;
    const Iron_Type **todo = NULL;
    struct { const Iron_Type *key; bool value; } *seen = NULL;
    #define HELD(t_) do { const Iron_Type *h_ = (t_); \
        if (h_ && hmgeti(seen, h_) < 0) { hmput(seen, h_, true); arrput(todo, h_); } } while (0)
    HELD(first);
    while (arrlen(todo) > 0) {
        const Iron_Type *t = arrpop(todo);
        switch ((int)t->kind) {
            case IRON_TYPE_NULLABLE: HELD(t->nullable.inner); break;
            case IRON_TYPE_RC:       HELD(t->rc.inner); handle = true; break;
            case IRON_TYPE_WEAK_RC:  HELD(t->weak_rc.inner); handle = true; break;
            case IRON_TYPE_PTR:      HELD(t->ptr.pointee); handle = true; break;
            case IRON_TYPE_ARRAY:    HELD(t->array.elem); break;
            case IRON_TYPE_VIEW:     HELD(t->view.elem); handle = true; break;
            case IRON_TYPE_TUPLE:
                for (int i = 0; i < t->tuple.elem_count; i++) HELD(t->tuple.elem_types[i]);
                break;
            case IRON_TYPE_FUNC: {
                bool known = false;
                for (int i = 0; i < (int)arrlen(arities) && !known; i++)
                    known = arities[i] == t->func.param_count;
                if (!known) arrput(arities, t->func.param_count);
                /* What it returns is in that code's hands as well. */
                HELD(t->func.return_type);
                break;
            }
            case IRON_TYPE_ENUM:
                for (int i = 0; i < t->enu.type_arg_count; i++) HELD(t->enu.type_args[i]);
                for (int i = 0; t->enu.decl && t->enu.variant_payload_types &&
                                i < t->enu.decl->variant_count; i++) {
                    const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[i];
                    for (int k = 0;
                         ev && t->enu.variant_payload_types[i] && k < ev->payload_count; k++)
                        HELD(t->enu.variant_payload_types[i][k]);
                }
                break;
            case IRON_TYPE_OBJECT: {
                HELD(t->object.elem);
                HELD(t->object.elem2);
                const Iron_ObjectDecl *od = t->object.decl;
                for (int i = 0; od && i < od->field_count; i++) {
                    const Iron_Field *fd = (const Iron_Field *)od->fields[i];
                    if (fd) HELD(fd->resolved_type ? fd->resolved_type : fd->field_type_cached);
                }
                break;
            }
            default: break;
        }
    }
    #undef HELD
    arrfree(todo);
    hmfree(seen);
    Callable c = { arities, handle };
    hmput(x->callable, first, c);
    return arities;
}

/* ── Globals that hold a function (#3420) ────────────────────────────────── */

static const Iron_Type *global_type(const Iron_Node *d) {
    return d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->declared_type
                                         : ((const Iron_VarDecl *)d)->declared_type;
}

static bool is_holder_unit(const Iron_BorrowFunc *f) {
    return f->library && f->decl &&
           (f->decl->kind == IRON_NODE_VAL_DECL || f->decl->kind == IRON_NODE_VAR_DECL);
}

/* Every global whose type leads to a function. One of a library, and one
 * without an initializer, is a unit of this pass only. */
static void collect_holders(Reach *x, const Iron_Program *program, Iron_Arena *arena) {
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL)) continue;
        if (arrlen(callable_in(x, global_type(d))) == 0) continue;
        bool stub = iron_borrow_is_library_stub(d->span.filename);
        /* A stub that states no stamps claims nothing. */
        if (stub && !iron_borrow_stub_states(d)) continue;
        Holder h = { d, stub ? -1 : unit_index(x, d), stub };
        if (h.unit < 0) {
            Iron_BorrowFunc f;
            memset(&f, 0, sizeof(f));
            char name[256];
            const char *own = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->name
                                                            : ((const Iron_VarDecl *)d)->name;
            snprintf(name, sizeof(name), "global %s", own ? own : "(tuple)");
            f.decl = d;
            f.name = iron_arena_strdup(arena, name, strlen(name));
            f.file = d->span.filename ? d->span.filename : "";
            f.line = d->span.line;
            f.stamp = IRON_BORROW_STAMP_VERIFIED;
            if (stub) {
                f.group = IRON_BORROW_GROUP_LIBRARY;
                f.library = true;
                if (!iron_borrow_stub_stamp(d, &f.stamp, &f.full)) {
                    f.stamp = IRON_BORROW_STAMP_VERIFIED;
                    f.reason_message = k_held_unknown;
                }
            }
            if (arrlenu(x->stub_units) >= (size_t)(INT_MAX - x->result->count))
                iron_oom_abort("borrow global count");
            h.unit = x->result->count + (int)arrlen(x->stub_units);
            arrput(x->stub_units, f);
        }
        hmput(x->holder_of, d, (int)arrlen(x->holders));
        arrput(x->holders, h);
    }
}

static void give(Reach *x, const Iron_Node *call, int to, const Iron_Type *t, const Iron_Node *arg);

/* The current unit names the global `d`. */
static void name_holder(Reach *x, const Iron_Node *d, const Iron_Node *at) {
    ptrdiff_t k = d ? hmgeti(x->holder_of, d) : -1;
    if (k < 0) return;
    const Holder *h = &x->holders[x->holder_of[k].value];
    if (h->unit == x->cur) return;
    if (!h->far) {
        arrput(x->names_held[x->cur], h->unit);
        return;
    }
    const int *arities = callable_in(x, global_type(d));
    for (int i = 0; i < (int)arrlen(arities); i++) add_source(x, h->unit, arities[i]);
    Iron_BorrowEdge e = { h->unit, IRON_BORROW_VIA_VALUE, at->span };
    arrput(x->taken[x->cur], e);
    /* One that can change (`V = f`, `L.push(f)`, a `var` argument, a handle)
     * is code without a body that is given a function: the library runs what
     * it finds there. Every way to change it names it. */
    if (d->kind == IRON_NODE_VAR_DECL || x->callable[hmgeti(x->callable, global_type(d))].value.handle)
        give(x, at, h->unit, global_type(d), NULL);
}

/* Whether a function of the program may give the global another value, or
 * change what holds the function where it is. */
static bool holder_changes(Reach *x, const Holder *h) {
    if (x->callable[hmgeti(x->callable, global_type(h->decl))].value.handle) return true;
    for (int u = 0; u < x->result->count; u++) {
        const Iron_BorrowSummary *sm = iron_borrow_summary_of(x->table, x->result->funcs[u].decl);
        if (!sm) continue;
        if (sm->writes_globals) return true;
        for (int i = 0; i < sm->written_global_count; i++)
            if (sm->written_globals[i].decl == h->decl) return true;
    }
    return false;
}

/* The functions a global of this program may hold besides those of its
 * initializer: when something may store another one there, every function
 * whose value is taken, of the same number of parameters. */
static void close_holders(Reach *x, int **callers) {
    for (int i = 0; i < (int)arrlen(x->holders); i++) {
        const Holder *h = &x->holders[i];
        if (h->far || !holder_changes(x, h)) continue;
        const int *arities = callable_in(x, global_type(h->decl));
        for (int k = 0; k < (int)arrlen(x->sources); k++)
            for (int j = 0; j < (int)arrlen(arities); j++)
                if (x->sources[k].arity == arities[j] && x->sources[k].unit != h->unit)
                    arrput(callers[x->sources[k].unit], h->unit);
    }
}

/* The current unit gives a value of type `t` to the unit `to`, which has no
 * body. `arg` is the expression, NULL when there is none to look at. */
static void give(Reach *x, const Iron_Node *call, int to, const Iron_Type *t, const Iron_Node *arg) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t) return;
    if (t->kind == IRON_TYPE_FUNC && arg) {
        const Iron_Node *fn = iron_borrow_function_value(arg);
        bool lambda = fn && fn->kind == IRON_NODE_LAMBDA;   /* its calls are this unit's own */
        int unit = lambda ? -1 : unit_index(x, fn);
        if (lambda || unit >= 0) {
            if (unit >= 0) {
                Site s = { call, NULL, -1, false, false, to };
                add_target(x, &s, unit);
                arrput(x->sites[x->cur], s);
            }
            t = t->func.return_type;
        }
    }
    const int *arities = callable_in(x, t);
    for (int i = 0; i < (int)arrlen(arities); i++) {
        Site s = { call, NULL, arities[i], false, false, to };
        arrput(x->sites[x->cur], s);
    }
}

/* What a call of the unit `to`, which has no body, hands it: the arguments,
 * by the types of the parameters, and the receiver. */
static void give_arguments(Reach *x, const Iron_Node *call, int to) {
    const Iron_Node *d = x->result->funcs[to].decl;
    Iron_Node **args = NULL, **params = NULL;
    int arg_count = 0, count = 0, recv = 0;
    if (call->kind == IRON_NODE_CALL) {
        args = ((const Iron_CallExpr *)call)->args;
        arg_count = ((const Iron_CallExpr *)call)->arg_count;
    } else if (call->kind == IRON_NODE_METHOD_CALL) {
        args = ((const Iron_MethodCallExpr *)call)->args;
        arg_count = ((const Iron_MethodCallExpr *)call)->arg_count;
    } else if (call->kind == IRON_NODE_CONSTRUCT) {
        args = ((const Iron_ConstructExpr *)call)->args;
        arg_count = ((const Iron_ConstructExpr *)call)->arg_count;
    }
    if (d->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)d)->params;
        count = ((const Iron_FuncDecl *)d)->param_count;
    } else if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        params = md->params;
        count = md->param_count;
        recv = iron_method_recv_count(md);
        if (!md->is_static && !md->is_init && !md->is_array_extension && md->owner_sym)
            give(x, call, to, md->owner_sym->type, NULL);
    }
    for (int i = recv; i < count; i++) {
        const Iron_Param *p = (const Iron_Param *)params[i];
        if (!p || p->kind != IRON_NODE_PARAM) continue;
        const Iron_Node *arg = i - recv < arg_count ? args[i - recv] : NULL;
        const Iron_Type *t = p->resolved_type;
        if (!t && arg) {
            /* A type that mentions a type parameter is not resolved
             * (`f: func(T) -> U` of `map`): a function there is the
             * argument's type, and anything else is not callable. */
            const Iron_TypeAnnotation *ann = (const Iron_TypeAnnotation *)p->type_ann;
            if (ann && ann->kind == IRON_NODE_TYPE_ANNOTATION && ann->is_func)
                t = ((const Iron_ExprNode *)arg)->resolved_type;
        }
        give(x, call, to, t, arg);
    }
}

/* After the walk: the calls through a function value that may run a
 * function without a body (`val f = c_apply`, then `f(g)`). */
static void close_open_gives(Reach *x) {
    for (int i = 0; i < (int)arrlen(x->open_gives); i++) {
        const OpenGive *g = &x->open_gives[i];
        int to = -1;
        for (int k = 0; k < (int)arrlen(x->sources) && to < 0; k++)
            if (x->sources[k].arity == g->callee->func.param_count &&
                (x->sources[k].unit >= x->result->count ||   /* a library's global */
                 bodyless(&x->result->funcs[x->sources[k].unit])))
                to = x->sources[k].unit;
        if (to < 0) continue;
        x->cur = g->unit;
        for (int k = 0; k < g->callee->func.param_count; k++)
            give(x, g->call, to, g->callee->func.param_types[k], NULL);
    }
}

/* An expression of the current unit: the blocks its value may run. One
 * site for each block, at the first expression that has it. */
static void implicit_site(Reach *x, const Iron_Node *n) {
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    if (!t) return;
    switch ((int)t->kind) {
        case IRON_TYPE_OBJECT: case IRON_TYPE_ENUM: case IRON_TYPE_NULLABLE: case IRON_TYPE_RC:
        case IRON_TYPE_WEAK_RC: case IRON_TYPE_PTR: case IRON_TYPE_ARRAY: case IRON_TYPE_TUPLE:
            break;
        default: return;
    }
    ptrdiff_t at = hmgeti(x->of_type, t);
    if (at < 0) {
        int *units = NULL;
        type_units(x, t, &units);
        hmput(x->of_type, t, units);
        at = hmgeti(x->of_type, t);
    }
    int *units = x->of_type[at].value;
    Site s = { n, NULL, -1, true, false, -1 };
    for (int i = 0; i < (int)arrlen(units); i++) {
        /* A block does not insert itself. */
        if (units[i] == x->cur || hmgeti(x->cur_seen, units[i]) >= 0) continue;
        hmput(x->cur_seen, units[i], true);
        add_target(x, &s, units[i]);
    }
    if (arrlen(s.targets) == 0) return;
    arrput(x->sites[x->cur], s);
    /* The block of a library runs there, with all the value holds. */
    for (int i = 0; i < (int)arrlen(s.targets); i++) {
        if (s.targets[i] < x->result->count) continue;
        const Iron_ObjectDecl *od =
            (const Iron_ObjectDecl *)x->stub_units[s.targets[i] - x->result->count].decl;
        for (int k = 0; k < od->field_count; k++) {
            const Iron_Field *fd = (const Iron_Field *)od->fields[k];
            if (fd)
                give(x, n, s.targets[i],
                     fd->resolved_type ? fd->resolved_type : fd->field_type_cached, NULL);
        }
    }
}

/* A call written in the current unit. */
static void add_call(Reach *x, Site s) {
    if (arrlen(s.targets) == 0 && s.value_arity < 0) return;
    arrput(x->sites[x->cur], s);
    for (int i = 0; i < (int)arrlen(s.targets); i++)
        if (bodyless(&x->result->funcs[s.targets[i]])) give_arguments(x, s.call, s.targets[i]);
}

static bool reach_visit(Iron_Visitor *v, Iron_Node *n) {
    Reach *x = (Reach *)v->ctx;
    if (x->blocks && n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_AWAIT) implicit_site(x, n);
    if (n->kind == IRON_NODE_SPAWN ||
        (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel))
        x->starts_task[x->cur] = true;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        Site s = { n, NULL, -1, false, false, -1 };
        const Iron_Node *callee = iron_borrow_callee_of(x->table, n);
        if (n->kind == IRON_NODE_CALL) {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
            bool ident = ce->callee && ce->callee->kind == IRON_NODE_IDENT;
            if (callee) hmput(x->callee_ids, ce->callee, true);
            if (!callee && !ce->desugared && !ce->is_primitive_cast && ce->callee) {
                const Iron_Symbol *sym = ident ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
                if (sym && sym->sym_kind == IRON_SYM_FUNCTION && !sym->decl_node && sym->name) {
                    /* `println`, `len`: no declaration, the runtime's code. */
                    const char **list = x->builtins[x->cur];
                    bool known = false;
                    for (int i = 0; i < (int)arrlen(list) && !known; i++)
                        known = strcmp(list[i], sym->name) == 0;
                    if (!known) {
                        arrput(x->builtins[x->cur], sym->name);
                        if (x->entry) arrput(x->builtin_at[x->cur], n->span);
                    }
                    if (!elide_func_type_plain(sym->type)) x->rough_builtin[x->cur] = true;
                } else if (sym && sym->sym_kind == IRON_SYM_TYPE) {
                    /* `T(a, b)`: the type's `init`. */
                    callee = iron_borrow_init_decl(x->table, ((const Iron_Ident *)ce->callee)->name,
                                                   ce->arg_count);
                } else if (!sym || sym->sym_kind == IRON_SYM_VARIABLE ||
                           sym->sym_kind == IRON_SYM_PARAM || sym->sym_kind == IRON_SYM_FIELD) {
                    const Iron_Type *t = ((const Iron_ExprNode *)ce->callee)->resolved_type;
                    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
                    if (t && t->kind == IRON_TYPE_FUNC) {
                        s.value_arity = t->func.param_count;
                        OpenGive g = { x->cur, n, t };
                        bool holds = false;
                        for (int i = 0; i < t->func.param_count && !holds; i++)
                            holds = arrlen(callable_in(x, t->func.param_types[i])) > 0;
                        if (holds) arrput(x->open_gives, g);
                    }
                }
            }
        }
        if (!callee && n->kind == IRON_NODE_METHOD_CALL) s.value_arity = field_call_arity(n);
        if (callee) add_decl_targets(x, &s, callee);
        add_call(x, s);
    } else if (n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_ConstructExpr *ce = (const Iron_ConstructExpr *)n;
        if (!ce->desugared && ce->type_name) {
            Site s = { n, NULL, -1, false, false, -1 };
            const Iron_Node *init = iron_borrow_init_decl(x->table, ce->type_name, ce->arg_count);
            if (init) add_decl_targets(x, &s, init);
            add_call(x, s);
        }
    } else if (n->kind == IRON_NODE_IDENT) {
        /* A function named anywhere but as the callee: its value is taken. */
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym && sym->sym_kind == IRON_SYM_FUNCTION && sym->decl_node &&
            hmgeti(x->callee_ids, (const Iron_Node *)n) < 0) {
            int unit = unit_index(x, sym->decl_node);
            if (unit >= 0) {
                add_source(x, unit, decl_arity(sym->decl_node));
                Iron_BorrowEdge e = { unit, IRON_BORROW_VIA_VALUE, n->span };
                arrput(x->taken[x->cur], e);
            }
        } else if (sym && sym->sym_kind == IRON_SYM_VARIABLE) {
            name_holder(x, sym->decl_node, n);
        }
    } else if (n->kind == IRON_NODE_LAMBDA) {
        add_source(x, x->cur, ((const Iron_LambdaExpr *)n)->param_count);
        if (x->entry) arrput(x->lambdas[x->cur], ((const Iron_LambdaExpr *)n)->param_count);
    }
    return true;
}

static Iron_Node *unit_body(const Iron_Node *d) {
    switch ((int)d->kind) {
        case IRON_NODE_FUNC_DECL:   return ((const Iron_FuncDecl *)d)->body;
        case IRON_NODE_METHOD_DECL: return ((const Iron_MethodDecl *)d)->body;
        case IRON_NODE_VAL_DECL:    return ((const Iron_ValDecl *)d)->init;
        case IRON_NODE_VAR_DECL:    return ((const Iron_VarDecl *)d)->init;
        default:                    return NULL;
    }
}

/* Which methods stand behind each interface signature. */
static void collect_impls(Reach *x, Iron_Program *program) {
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        for (int k = 0; od->name && k < od->implements_count; k++) {
            const char *iface = od->implements_names ? od->implements_names[k] : NULL;
            for (int j = 0; iface && j < total; j++) {
                const Iron_Node *cand = program->decls[j];
                if (!cand || cand->kind != IRON_NODE_INTERFACE_DECL) continue;
                const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)cand;
                if (!id->name || strcmp(id->name, iface) != 0) continue;
                for (int m = 0; m < id->method_count; m++) {
                    const Iron_Node *sig = id->method_sigs[m];
                    const char *name = (sig && sig->kind == IRON_NODE_FUNC_DECL)
                                           ? ((const Iron_FuncDecl *)sig)->name : NULL;
                    int impl = name ? unit_index(x, iron_borrow_method_decl(x->table, od->name, name))
                                    : -1;
                    if (impl < 0) continue;
                    ptrdiff_t at = hmgeti(x->impls, sig);
                    int *list = at >= 0 ? x->impls[at].value : NULL;
                    arrput(list, impl);
                    hmput(x->impls, sig, list);
                }
            }
        }
    }
}

/* The `drop` and `copy` blocks of each type, and the methods a keyed
 * collection calls. Left empty when the program has none of them, so that
 * such a program pays nothing for the inserted calls. */
static void collect_blocks(Reach *x) {
    bool any = false;
    for (int u = 0; u < x->result->count; u++) {
        const Iron_Node *d = x->result->funcs[u].decl;
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        if (!md->type_name || !asked(x, d)) continue;
        if (md->is_drop || md->is_copy) {
            ptrdiff_t at = shgeti(x->blocks, md->type_name);
            int *list = at >= 0 ? x->blocks[at].value : NULL;
            arrput(list, u);
            shput(x->blocks, md->type_name, list);
            any = true;
        } else if (md->method_name && !md->is_static &&
                   (strcmp(md->method_name, "hash") == 0 || strcmp(md->method_name, "equals") == 0)) {
            any = true;
        }
    }
    /* A marker entry keeps the table non-NULL when only `hash` exists. */
    if (any && !x->blocks) shput(x->blocks, "", NULL);
}

/* The blocks of the types that come from a library stub, as the stub
 * states them: one unit each, after the units of the result. */
static void collect_stub_blocks(Reach *x, Iron_Program *program, Iron_Arena *arena) {
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        if (!od->name) continue;
        Iron_BorrowStubBlock blocks[IRON_BORROW_STUB_BLOCKS];
        int n = iron_borrow_stub_blocks(d, blocks);
        if (n == 0) continue;
        for (int k = 0; k < (n < 0 ? 1 : n); k++) {
            Iron_BorrowFunc f;
            memset(&f, 0, sizeof(f));
            char name[256];
            if (n < 0) snprintf(name, sizeof(name), "%s", od->name);
            else snprintf(name, sizeof(name), "%s.%s", od->name, blocks[k].block);
            f.decl = d;
            f.name = iron_arena_strdup(arena, name, strlen(name));
            f.file = d->span.filename ? d->span.filename : "";
            f.line = d->span.line;
            f.group = IRON_BORROW_GROUP_LIBRARY;
            f.library = true;
            f.stamp = n < 0 ? IRON_BORROW_STAMP_VERIFIED : blocks[k].stamp;
            f.full = n < 0 ? false : blocks[k].full;
            if (n < 0) f.reason_message = k_blocks_unknown;
            if (arrlenu(x->stub_units) >= (size_t)(INT_MAX - x->result->count))
                iron_oom_abort("borrow library block count");
            int unit = x->result->count + (int)arrlen(x->stub_units);
            arrput(x->stub_units, f);
            bool key = n > 0 && (strcmp(blocks[k].block, "hash") == 0 ||
                                 strcmp(blocks[k].block, "equals") == 0);
            if (key || n < 0) {
                ptrdiff_t at = shgeti(x->key_blocks, od->name);
                int *list = at >= 0 ? x->key_blocks[at].value : NULL;
                arrput(list, unit);
                shput(x->key_blocks, od->name, list);
            }
            if (!key) {
                ptrdiff_t at = shgeti(x->blocks, od->name);
                int *list = at >= 0 ? x->blocks[at].value : NULL;
                arrput(list, unit);
                shput(x->blocks, od->name, list);
            } else if (!x->blocks) {
                shput(x->blocks, "", NULL);
            }
        }
    }
}

/* The number of calls on the shortest way from each unit to a unit of
 * `seeds`, and the unit to call next on that way (-1 at a seed). A way does
 * not pass through a unit of `stop` (may be NULL). */
static void distances(int count, int **callers, const bool *seeds, const bool *stop, int *dist,
                      int *next) {
    int *queue = NULL;
    for (int u = 0; u < count; u++) {
        dist[u] = seeds[u] ? 0 : INT_MAX;
        next[u] = -1;
        if (seeds[u]) arrput(queue, u);
    }
    for (int head = 0; head < (int)arrlen(queue); head++) {
        int at = queue[head];
        for (int i = 0; i < (int)arrlen(callers[at]); i++) {
            int from = callers[at][i];
            if (dist[from] != INT_MAX || (stop && stop[from])) continue;
            dist[from] = dist[at] + 1;
            next[from] = at;
            arrput(queue, from);
        }
    }
    arrfree(queue);
}

/* The target of `s` nearest to a seed, or -1. */
static int nearest(const Site *s, const int *dist) {
    int best = -1;
    for (int i = 0; i < (int)arrlen(s->targets); i++) {
        int t = s->targets[i];
        if (dist[t] != INT_MAX && (best < 0 || dist[t] < dist[best])) best = t;
    }
    return best;
}

static bool is_runtime_stub(const Iron_BorrowFunc *f) {
    return !(f->decl->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)f->decl)->is_extern);
}

static bool is_carrier(const Iron_Type *t) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_ARRAY))
        t = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t->array.elem;
    return t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_VIEW ||
                 t->kind == IRON_TYPE_FUNC);
}

/* A function without a body that takes or returns a pointer, a view or a
 * function and declares no summary: the default ("borrows its arguments
 * for the call and keeps nothing") is an assumption about its code. */
static bool is_assumed(const Iron_BorrowFunc *f) {
    if (f->summary_declared || !f->decl) return false;
    Iron_Node **params = NULL;
    int count = 0;
    const Iron_Type *ret = NULL;
    if (f->decl->kind == IRON_NODE_FUNC_DECL) {
        params = ((const Iron_FuncDecl *)f->decl)->params;
        count = ((const Iron_FuncDecl *)f->decl)->param_count;
        ret = ((const Iron_FuncDecl *)f->decl)->resolved_return_type;
    } else if (f->decl->kind == IRON_NODE_METHOD_DECL) {
        params = ((const Iron_MethodDecl *)f->decl)->params;
        count = ((const Iron_MethodDecl *)f->decl)->param_count;
        ret = ((const Iron_MethodDecl *)f->decl)->resolved_return_type;
    } else {
        return false;
    }
    bool takes = false;
    for (int i = 0; i < count; i++) {
        const Iron_Param *p = (const Iron_Param *)params[i];
        if (p && p->kind == IRON_NODE_PARAM && is_carrier(p->resolved_type)) takes = true;
    }
    return takes || is_carrier(ret);
}

/* The function itself is where a way to unverified code ends: it failed a
 * rule, or it is a library function whose stub does not say ` full`, which
 * means the library's own build found that it reaches such a function. A
 * stub that records no stamp is foreign and claims nothing. */
static bool reaches_unverified(const Iron_BorrowFunc *f) {
    if (f->stamp == IRON_BORROW_STAMP_UNVERIFIED) return true;
    /* A call of its own body that nothing shows to be right. */
    if (f->unproved && f->stamp == IRON_BORROW_STAMP_VERIFIED) return true;
    return f->library && f->stamp != IRON_BORROW_STAMP_FOREIGN && !f->full;
}

/* The code a function is given to, as the source names it: `map` of a list
 * is filed under the type "__Array", and a global is a unit "global G". */
static const char *given_name(const Iron_BorrowFunc *f) {
    if (strncmp(f->name, "__Array.", 8) == 0) return f->name + 8;
    return is_holder_unit(f) ? f->name + strlen("global ") : f->name;
}

/* Why the way ends at `f`: the failure of its body, or the call of it that
 * nothing shows to be right. 0 for a library function. */
static int end_reason(const Iron_BorrowFunc *f, Iron_Span *span, const char **message) {
    bool open = !f->reason_code && f->unproved;
    *span = open ? f->unproved_span : f->reason_span;
    *message = open ? f->unproved : f->reason_message;
    return open ? IRON_ERR_BORROW_STRICT_CALL : f->reason_code;
}

/* One call in a strict function that can reach a function that is not
 * verified and that nothing else reports. */
static void report_strict(const Iron_BorrowFunc *funcs, const Site *s, int target, const int *next,
                          Iron_Arena *arena, Iron_DiagList *diags) {
    int end = target, steps = 1;
    while (next[end] >= 0) { end = next[end]; steps++; }
    const Iron_BorrowFunc *bad = &funcs[end];
    Iron_Span why_span;
    const char *why_message;
    int why = end_reason(bad, &why_span, &why_message);

    char msg[768], label[768], related[640];
    bool inside = bad->library && bad->stamp != IRON_BORROW_STAMP_UNVERIFIED;
    bool unknown = bad->reason_message == k_blocks_unknown;
    bool held = is_holder_unit(bad);
    char what[400];
    if (held)
        snprintf(what, sizeof(what), "the library's global `%s` holds, %s", bad->name + strlen("global "),
                 bad->reason_message == k_held_unknown
                     ? "whose stub does not say whether it is verified"
                 : inside ? "which can reach code that is not verified"
                          : "which is not verified");
    bool block = bad->decl && bad->decl->kind == IRON_NODE_OBJECT_DECL;
    if (unknown)
        snprintf(msg, sizeof(msg),
                 "a value used here holds the library type `%s`, whose stub does not say whether "
                 "its `drop`, `copy`, `hash` and `equals` are verified", bad->name);
    else if (held && end != target)
        snprintf(msg, sizeof(msg), "`%s` can reach a function %s", funcs[target].name, what);
    else if (held && s->given_to >= 0) {
        const char *to = given_name(&funcs[s->given_to]);
        snprintf(msg, sizeof(msg), "the function given to `%s` here may be one %s", to, what);
    } else if (held)
        snprintf(msg, sizeof(msg), "the function value called here may be one %s", what);
    else if (block && s->implicit && end == target)
        snprintf(msg, sizeof(msg),
                 "the compiler runs `%s` of a library type for a value used here, and it %s",
                 bad->name, inside ? "can reach code that is not verified" : "is not verified");
    else if (inside && end == target)
        snprintf(msg, sizeof(msg),
                 "`%s` is a library function that can reach code that is not verified, and "
                 "this function is checked as strict", bad->name);
    else if (inside)
        snprintf(msg, sizeof(msg),
                 "`%s` can reach the library function `%s`, which can reach code that is not "
                 "verified", funcs[target].name, bad->name);
    else if (s->implicit && end == target)
        snprintf(msg, sizeof(msg),
                 "the compiler runs `%s` for a value used here, and it is not verified", bad->name);
    else if (s->implicit)
        snprintf(msg, sizeof(msg),
                 "the compiler runs `%s` for a value used here, and it can reach `%s`, which is "
                 "not verified", funcs[target].name, bad->name);
    else if (s->given_to >= 0) {
        const char *to = given_name(&funcs[s->given_to]), *name = funcs[target].name;
        char how[400], tail[300];
        const char *and = ", which";
        if (s->value_arity >= 0) {
            snprintf(how, sizeof(how), "the function given to `%s` here may be `%s`", to, name);
        } else {
            snprintf(how, sizeof(how), "`%s` may call `%s`, which is given to it here", to, name);
            and = " and";
        }
        if (end == target) snprintf(tail, sizeof(tail), "%s is not verified", and);
        else snprintf(tail, sizeof(tail), "%s can reach `%s`, and that is not verified", and,
                      bad->name);
        snprintf(msg, sizeof(msg), "%s%s", how, tail);
    } else if (s->value_arity >= 0 && end == target)
        snprintf(msg, sizeof(msg),
                 "the function value called here may be `%s`, which is not verified", bad->name);
    else if (s->value_arity >= 0)
        snprintf(msg, sizeof(msg),
                 "the function value called here may be `%s`, which can reach `%s`, and that is "
                 "not verified", funcs[target].name, bad->name);
    else if (end == target)
        snprintf(msg, sizeof(msg), "`%s` is not verified, and this function is checked as strict",
                 bad->name);
    else
        snprintf(msg, sizeof(msg), "`%s` can reach `%s`, which is not verified",
                 funcs[target].name, bad->name);

    /* The way there, callee by callee. */
    size_t used = 0;
    label[0] = '\0';
    if (steps > 2) {
        for (int at = target; at >= 0 && used + 8 < sizeof(label); at = next[at]) {
            int n = snprintf(label + used, sizeof(label) - used, "%s`%s`", used ? " calls " : "",
                             funcs[at].name);
            if (n < 0 || (size_t)n >= sizeof(label) - used) break;
            used += (size_t)n;
        }
    }
    if (why)
        snprintf(related, sizeof(related), "E%04d: %s", why,
                 why_message ? why_message : "");
    Iron_Span none;
    memset(&none, 0, sizeof(none));
    char hint[640];
    if (unknown)
        snprintf(hint, sizeof(hint),
                 "the stub of `%s` was written by a compiler that did not record them: build "
                 "the library again with this one", bad->name);
    else if (held && bad->reason_message == k_held_unknown)
        snprintf(hint, sizeof(hint),
                 "the stub was written by a compiler that did not record it: build the library "
                 "again with this one");
    else if (bad->library)
        snprintf(hint, sizeof(hint),
                 "`%s` comes from a library stub: run `--report-borrow` on the library to see "
                 "what it does not verify, or call it from a function marked `//iron:noborrow`",
                 bad->name);
    else
        snprintf(hint, sizeof(hint),
                 "make `%s` pass, or mark it `//iron:noborrow` once it has been reviewed",
                 bad->name);
    /* The failure is usually in another file, where a second location is
     * not shown: say it in words as well. */
    char note[900];
    note[0] = '\0';
    if (why)
        snprintf(note, sizeof(note), "`%s` fails at %s:%u: %s (E%04d)", bad->name, bad->file,
                 (unsigned)why_span.line,
                 why_message ? why_message : "", why);
    iron_diag_emit_labeled(diags, arena, IRON_DIAG_ERROR, IRON_ERR_BORROW_STRICT_CALL,
                           s->call->span, msg, label[0] ? label : NULL,
                           why ? why_span : none,
                           why ? related : NULL, note[0] ? note : NULL, hint);
}

/* `a` calls `b` calls `c`: the shortest way from `u` to a function that is
 * not verified, for the report. */
static const char *path_text(const Iron_BorrowFunc *funcs, int u, const int *next,
                             Iron_Arena *arena) {
    char buf[1024];
    size_t used = 0;
    buf[0] = '\0';
    int end = u;
    for (int at = next[u]; at >= 0; at = next[at]) {
        int n = snprintf(buf + used, sizeof(buf) - used, "%s%s", used ? " -> " : "",
                         funcs[at].name);
        if (n < 0 || (size_t)n >= sizeof(buf) - used) break;
        used += (size_t)n;
        end = at;
    }
    const Iron_BorrowFunc *bad = &funcs[end];
    Iron_Span why_span;
    const char *why_message;
    int why = end_reason(bad, &why_span, &why_message);
    /* The function itself: a call of its own body. */
    if (end == u) used += (size_t)snprintf(buf, sizeof(buf), "%.900s", bad->name);
    if (why && used + 32 < sizeof(buf))
        snprintf(buf + used, sizeof(buf) - used, " (E%04d at %s:%u)", why, bad->file,
                 (unsigned)why_span.line);
    return iron_arena_strdup(arena, buf, strlen(buf));
}

/* Iron_BorrowFunc.elidable (#1133): the function conditions for dropping a
 * function's run-time checks. A unit is *clean* when:
 *
 *   - it has an Iron body in this build: not a library function, not a
 *     block a stub states, not a function without a body; except that a
 *     function without a body is clean when it declares no summary (a
 *     declared summary is trusted, not checked) and takes and returns only
 *     plain values, and a built-in function is clean when its signature is
 *     plain;
 *   - it is verified, and its analysis finished;
 *   - it starts no task (B7 has open gaps).
 *
 * A function is elidable when it is clean, a function or a method (not a
 * test block, not a global initializer), every unit it can reach is clean,
 * and nothing it is handed can come from code that is not:
 *
 *   - every unit that can call it (directly, through an interface, a
 *     function value or an inserted call) is clean and reaches only clean
 *     units, and is itself elidable in this sense; or it takes only plain
 *     values, so that what a caller hands it cannot fail a check;
 *   - its value is never taken, or it takes only plain values: code
 *     outside the call graph (C given a function value) may call it;
 *   - no global it reads, itself or through what it calls, may be written
 *     by a unit that is not clean or that reaches one, and it touches no
 *     global the summaries cannot name (one declared `globals(r)`, a
 *     lock, a channel) while such a unit exists.
 *
 * Without following values through the program this is coarse: a program
 * whose `main` calls one vouched function drops nothing in the functions
 * that take pointers from main. It never lets a value from outside the
 * claim reach a dropped check. */
static bool global_in(const Iron_BorrowGlobal *g, const Iron_BorrowGlobal *set, int n) {
    for (int i = 0; i < n; i++) {
        if (g->decl && set[i].decl) {
            if (g->decl == set[i].decl) return true;
        } else if (g->name && set[i].name && strcmp(g->name, set[i].name) == 0) {
            return true;
        }
    }
    return false;
}

static const char *elide_why_unclean(const Iron_BorrowFunc *f, bool task, bool builtin) {
    if (f->library) return "a library function";
    if (f->stamp == IRON_BORROW_STAMP_FOREIGN)
        return f->summary_declared ? "a function without a body that declares a summary"
                                   : "a function without a body that handles pointers, handles, "
                                     "lists or functions";
    if (f->stamp == IRON_BORROW_STAMP_VOUCHED) return "vouched";
    if (f->incomplete) return "its analysis did not finish";
    if (f->stamp != IRON_BORROW_STAMP_VERIFIED) return "not verified";
    if (f->unproved) return "a call in it may replace what it uses";
    if (task) return "starts a task";
    if (builtin) return "calls a built-in function that handles pointers, handles, lists or functions";
    return NULL;
}

static void compute_elidable(Reach *x, Iron_BorrowFunc *funcs, const Iron_BorrowFunc *all,
                             int real, int count, int **callers, Iron_Arena *arena) {
    bool *bad = (bool *)iron_arena_alloc(arena, (size_t)count, 1);
    bool *fed = (bool *)iron_arena_alloc(arena, (size_t)count, 1);
    bool *plain_in = (bool *)iron_arena_alloc(arena, (size_t)count, 1);
    int *dist = (int *)iron_arena_alloc(arena, sizeof(int) * (size_t)count, _Alignof(int));
    int *next = (int *)iron_arena_alloc(arena, sizeof(int) * (size_t)count, _Alignof(int));
    int *from = (int *)iron_arena_alloc(arena, sizeof(int) * (size_t)count, _Alignof(int));
    if (!bad || !fed || !plain_in || !dist || !next || !from) return;
    bool any_bad = false;
    for (int u = 0; u < count; u++) {
        const Iron_BorrowFunc *f = &all[u];
        plain_in[u] = u < real && f->decl && elide_decl_plain(f->decl, false);
        if (u >= real) {
            bad[u] = true;
        } else if (f->stamp == IRON_BORROW_STAMP_FOREIGN && !f->library) {
            bad[u] = f->summary_declared || !f->decl || !elide_decl_plain(f->decl, true);
        } else {
            bad[u] = elide_why_unclean(f, x->starts_task[u], x->rough_builtin[u]) != NULL;
        }
        fed[u] = false;
        from[u] = -1;
    }
    /* Every unit that reaches an unclean one (itself included). */
    distances(count, callers, bad, NULL, dist, next);
    for (int u = 0; u < count; u++) any_bad = any_bad || dist[u] != INT_MAX;

    /* The globals such units may write: a global initializer writes its
     * own global. */
    Iron_BorrowGlobal *dirty = NULL;
    bool dirty_unnamed = false;
    for (int u = 0; u < real; u++) {
        if (dist[u] == INT_MAX) continue;
        const Iron_BorrowSummary *sm = iron_borrow_summary_of(x->table, all[u].decl);
        if (sm) {
            for (int i = 0; i < sm->written_global_count; i++) arrput(dirty, sm->written_globals[i]);
            if (sm->writes_globals) dirty_unnamed = true;
        } else if (all[u].decl && (all[u].decl->kind == IRON_NODE_FUNC_DECL ||
                                   all[u].decl->kind == IRON_NODE_METHOD_DECL) &&
                   all[u].stamp != IRON_BORROW_STAMP_FOREIGN) {
            dirty_unnamed = true;
        }
        const Iron_Node *d = all[u].decl;
        if (d && (d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_VAR_DECL)) {
            Iron_BorrowGlobal g = { .name = d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->name
                                                                          : ((const Iron_VarDecl *)d)->name,
                                    .decl = d };
            arrput(dirty, g);
        }
    }

    /* Fed from outside the claim: a unit that is called by one that
     * reaches unclean code or is fed itself, whose value is taken, or that
     * reads a dirty global; unless it takes only plain values (for the
     * first two). */
    int *queue = NULL;
    for (int u = 0; u < real; u++) {
        if (dist[u] != INT_MAX) continue;
        const Iron_BorrowSummary *sm = iron_borrow_summary_of(x->table, all[u].decl);
        bool reads_dirty = false;
        if (sm && any_bad) {
            reads_dirty = sm->reads_globals || sm->touches_guarded ||
                          (dirty_unnamed && sm->read_global_count + sm->written_global_count > 0);
            for (int i = 0; !reads_dirty && i < sm->read_global_count; i++)
                reads_dirty = global_in(&sm->read_globals[i], dirty, (int)arrlen(dirty));
            for (int i = 0; !reads_dirty && i < sm->written_global_count; i++)
                reads_dirty = global_in(&sm->written_globals[i], dirty, (int)arrlen(dirty));
        } else if (!sm && any_bad) {
            reads_dirty = true;
        }
        bool taken = false;
        for (int k = 0; k < (int)arrlen(x->sources) && !taken; k++) taken = x->sources[k].unit == u;
        if (reads_dirty || (taken && !plain_in[u])) {
            fed[u] = true;
            arrput(queue, u);
        }
    }
    for (int u = 0; u < count; u++)
        if (dist[u] != INT_MAX) arrput(queue, u);
    for (int head = 0; head < (int)arrlen(queue); head++) {
        int at = queue[head];
        for (int i = 0; i < (int)arrlen(x->sites[at]); i++) {
            const Site *s = &x->sites[at][i];
            for (int k = 0; k < (int)arrlen(s->targets); k++) {
                int t = s->targets[k];
                if (t >= real || fed[t] || dist[t] != INT_MAX || plain_in[t]) continue;
                fed[t] = true;
                from[t] = at;
                arrput(queue, t);
            }
        }
    }
    arrfree(queue);
    arrfree(dirty);

    char buf[512];
    for (int u = 0; u < real; u++) {
        Iron_BorrowFunc *f = &funcs[u];
        f->elidable = false;
        f->elide_blocker = NULL;
        const Iron_Node *d = f->decl;
        bool callable = d && ((d->kind == IRON_NODE_FUNC_DECL && !((const Iron_FuncDecl *)d)->is_test) ||
                              d->kind == IRON_NODE_METHOD_DECL);
        const char *why = elide_why_unclean(f, x->starts_task[u], x->rough_builtin[u]);
        if (f->stamp == IRON_BORROW_STAMP_FOREIGN && !f->library) continue;
        if (!callable) {
            f->elide_blocker = "not a function or a method";
        } else if (why) {
            f->elide_blocker = why;
        } else if (dist[u] != INT_MAX) {
            int end = u;
            while (next[end] >= 0) end = next[end];
            const char *what = elide_why_unclean(&all[end], end < real && x->starts_task[end],
                                                 end < real && x->rough_builtin[end]);
            if (!what && end < real && all[end].stamp == IRON_BORROW_STAMP_FOREIGN)
                what = all[end].summary_declared
                           ? "a function without a body that declares a summary"
                           : "a function without a body that handles pointers, handles, lists or "
                             "functions";
            snprintf(buf, sizeof(buf), "reaches %s (%s)", all[end].name,
                     what ? what : "outside the claim");
            f->elide_blocker = iron_arena_strdup(arena, buf, strlen(buf));
        } else if (fed[u]) {
            if (from[u] >= 0)
                snprintf(buf, sizeof(buf), "is handed values by %s, which can reach code outside "
                                           "the claim", all[from[u]].name);
            else
                snprintf(buf, sizeof(buf), "its value is taken, or it reads globals that code "
                                           "outside the claim may write");
            f->elide_blocker = iron_arena_strdup(arena, buf, strlen(buf));
        } else {
            f->elidable = true;
        }
    }
}

/* Where what is known of `f` comes from. A function without a body and
 * without a summary is taken at the default summary; that says something
 * only when a value it takes or returns can hold a pointer, a handle, a
 * list or a function. */
static Iron_BorrowOrigin origin_of(const Iron_BorrowFunc *f) {
    if (f->reason_message == k_blocks_unknown || f->reason_message == k_held_unknown)
        return IRON_BORROW_ORIGIN_MISSING;
    if (f->library && f->stamp != IRON_BORROW_STAMP_FOREIGN) return IRON_BORROW_ORIGIN_CONTRACT;
    if (f->stamp == IRON_BORROW_STAMP_FOREIGN) {
        if (f->summary_declared)
            return f->group == IRON_BORROW_GROUP_LIBRARY ? IRON_BORROW_ORIGIN_CONTRACT
                                                         : IRON_BORROW_ORIGIN_DECLARED;
        return is_assumed(f) || !elide_decl_plain(f->decl, true) ? IRON_BORROW_ORIGIN_MISSING
                                                                 : IRON_BORROW_ORIGIN_DECLARED;
    }
    if (f->stamp == IRON_BORROW_STAMP_VOUCHED) return IRON_BORROW_ORIGIN_DECLARED;
    if (f->incomplete) return IRON_BORROW_ORIGIN_INCOMPLETE;
    return f->stamp == IRON_BORROW_STAMP_UNVERIFIED ? IRON_BORROW_ORIGIN_FAILED
                                                    : IRON_BORROW_ORIGIN_INFERRED;
}

/* The call graph as borrow_entry.c reads it. Taken before the calls through
 * a function value get their targets: there such a call goes nowhere, and
 * the functions it may call are reached where their value is taken. */
static void build_entry(const Reach *x, const Iron_Program *program, Iron_BorrowResult *result,
                        const Iron_BorrowFunc *all, int count, Iron_Arena *arena) {
    Iron_BorrowGraph g;
    memset(&g, 0, sizeof(g));
    g.units = all;
    g.unit_count = count;
    g.builtins = x->builtins;
    g.builtin_at = x->builtin_at;
    g.lambdas = x->lambdas;
    g.edges = BORROW_ARRAY(arena, Iron_BorrowEdge *, (size_t)count);
    g.open = BORROW_ARRAY(arena, Iron_BorrowOpenCall *, (size_t)count);
    int *arity = BORROW_ARRAY(arena, int, (size_t)count);
    memset(g.edges, 0, sizeof(*g.edges) * (size_t)count);
    memset(g.open, 0, sizeof(*g.open) * (size_t)count);
    for (int u = 0; u < count; u++) {
        arity[u] = all[u].decl ? decl_arity(all[u].decl) : -1;
        for (int i = 0; i < (int)arrlen(x->sites[u]); i++) {
            const Site *s = &x->sites[u][i];
            Iron_BorrowVia via = s->implicit ? IRON_BORROW_VIA_INSERTED
                               : s->iface    ? IRON_BORROW_VIA_INTERFACE : IRON_BORROW_VIA_CALL;
            for (int k = 0; k < (int)arrlen(s->targets); k++) {
                Iron_BorrowEdge e = { s->targets[k], via, s->call->span };
                arrput(g.edges[u], e);
            }
            if ((s->value_arity >= 0 && s->given_to < 0) || s->iface) {
                Iron_BorrowOpenCall c = { s->iface ? IRON_BORROW_UNRESOLVED_INTERFACE
                                                   : IRON_BORROW_UNRESOLVED_VALUE,
                                          s->value_arity, s->targets, (int)arrlen(s->targets),
                                          s->call->span };
                arrput(g.open[u], c);
            }
        }
        for (int i = 0; i < (int)arrlen(x->taken[u]); i++) arrput(g.edges[u], x->taken[u][i]);
    }
    g.arity = arity;
    iron_borrow_entry_build(program, result, &g, arena);
    for (int u = 0; u < count; u++) {
        arrfree(g.edges[u]);
        arrfree(g.open[u]);
    }
}

static int cmp_names(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int cmp_foreign(const void *a, const void *b) {
    const Iron_BorrowForeign *x = (const Iron_BorrowForeign *)a;
    const Iron_BorrowForeign *y = (const Iron_BorrowForeign *)b;
    int c = strcmp(x->name, y->name);
    return c ? c : (int)x->is_extern - (int)y->is_extern;
}

static bool facts_wanted(const Iron_BorrowResult *result) {
    if (!iron_analysis_diagnostics_only()) return true;
    if (iron_borrow_contracts_compare() || iron_borrow_ratchet_counts()) return true;
    for (int u = 0; u < result->count; u++)
        if (result->funcs[u].enforcement.mode == IRON_BORROW_STRICT) return true;
    return false;
}

void iron_borrow_reach(Iron_Program *program, Iron_BorrowResult *result, Iron_Arena *arena,
                       Iron_DiagList *diags, const _Atomic bool *cancel_flag) {
    if (!program || !result || result->count == 0) return;
    if (cancel_flag && atomic_load_explicit(cancel_flag, memory_order_relaxed)) return;
    int count = result->count;
    Iron_BorrowFunc *funcs = result->funcs;

    /* The facts are for code generation, the reports, contracts and the
     * ratchet, and the one error is for strict code. */
    bool facts = facts_wanted(result);
    if (!facts && !iron_stdlib_elided_any()) return;

    Reach x;
    memset(&x, 0, sizeof(x));
    x.only_elided = !facts;
    x.result = result;
    x.table = result->summaries;
    x.entry = iron_borrow_entry_requested();
    for (int u = 0; u < count; u++) hmput(x.unit_of, funcs[u].decl, u);
    arrsetlen(x.sites, (size_t)count);
    memset(x.sites, 0, sizeof(Site *) * (size_t)count);
    arrsetlen(x.builtins, (size_t)count);
    memset(x.builtins, 0, sizeof(const char **) * (size_t)count);
    arrsetlen(x.starts_task, (size_t)count);
    memset(x.starts_task, 0, sizeof(bool) * (size_t)count);
    arrsetlen(x.rough_builtin, (size_t)count);
    memset(x.rough_builtin, 0, sizeof(bool) * (size_t)count);
    collect_impls(&x, program);
    collect_blocks(&x);
    if (facts) collect_stub_blocks(&x, program, arena);
    if (facts) collect_holders(&x, program, arena);
    /* The units of the result, then the blocks of library types. Read
     * through `all`; what this pass writes goes to `funcs`, which none of
     * the reads below depends on. */
    int real = count;
    count += (int)arrlen(x.stub_units);
    Iron_BorrowFunc *all = funcs;
    if (count > real) {
        all = BORROW_ARRAY(arena, Iron_BorrowFunc, (size_t)count);
        memcpy(all, funcs, sizeof(*all) * (size_t)real);
        memcpy(all + real, x.stub_units, sizeof(*all) * (size_t)(count - real));
        arrsetlen(x.sites, (size_t)count);
        memset(x.sites + real, 0, sizeof(Site *) * (size_t)(count - real));
        arrsetlen(x.builtins, (size_t)count);
        memset(x.builtins + real, 0, sizeof(const char **) * (size_t)(count - real));
        arrsetlen(x.starts_task, (size_t)count);
        memset(x.starts_task + real, 0, sizeof(bool) * (size_t)(count - real));
        arrsetlen(x.rough_builtin, (size_t)count);
        memset(x.rough_builtin + real, 0, sizeof(bool) * (size_t)(count - real));
    }

    arrsetlen(x.taken, (size_t)count);
    memset(x.taken, 0, sizeof(*x.taken) * (size_t)count);
    arrsetlen(x.names_held, (size_t)count);
    memset(x.names_held, 0, sizeof(*x.names_held) * (size_t)count);
    if (x.entry) {
        arrsetlen(x.lambdas, (size_t)count);
        memset(x.lambdas, 0, sizeof(*x.lambdas) * (size_t)count);
        arrsetlen(x.builtin_at, (size_t)count);
        memset(x.builtin_at, 0, sizeof(*x.builtin_at) * (size_t)count);
    }
    for (int u = 0; u < count; u++) all[u].origin = origin_of(&all[u]);
    for (int u = 0; u < real; u++) funcs[u].origin = all[u].origin;

    Iron_Visitor walk = { &x, reach_visit, NULL };
    for (int u = 0; u < real; u++) {
        if (funcs[u].stamp == IRON_BORROW_STAMP_FOREIGN) continue;
        Iron_Node *body = unit_body(funcs[u].decl);
        if (!body) continue;
        x.cur = u;
        hmfree(x.cur_seen);
        iron_ast_walk(body, &walk);
    }
    close_open_gives(&x);

    if (x.entry) build_entry(&x, program, result, all, count, arena);

    /* A call through a function value: whatever such a value may be. */
    bool elided = iron_stdlib_elided_any();
    int **callers = NULL;
    arrsetlen(callers, (size_t)count);
    memset(callers, 0, sizeof(int *) * (size_t)count);
    for (int u = 0; u < count; u++) {
        for (int i = 0; i < (int)arrlen(x.sites[u]); i++) {
            Site *s = &x.sites[u][i];
            /* A unit is a source once for each number of parameters, and a
             * call through a value names nothing else. (What a global of a
             * library holds is not given to it.) */
            if (s->value_arity >= 0)
                for (int k = 0; k < (int)arrlen(x.sources); k++)
                    if (x.sources[k].arity == s->value_arity && x.sources[k].unit != s->given_to)
                        arrput(s->targets, x.sources[k].unit);
            /* A kept function that can reach one whose body was set aside
             * makes this analysis void (stdlib_reach.h). */
            if (elided && u < real && !iron_decl_body_elided(funcs[u].decl))
                for (int k = 0; k < (int)arrlen(s->targets); k++)
                    if (s->targets[k] < real && iron_decl_body_elided(funcs[s->targets[k]].decl))
                        iron_stdlib_elide_reached(funcs[u].decl, funcs[s->targets[k]].decl);
            if (!facts) continue;
            for (int k = 0; k < (int)arrlen(s->targets); k++) {
                int t = s->targets[k];
                /* Units are taken in order: `u` is the last one if it is there. */
                int n = (int)arrlen(callers[t]);
                if (n == 0 || callers[t][n - 1] != u) arrput(callers[t], u);
            }
        }
    }

    bool *seeds = facts ? (bool *)iron_arena_alloc(arena, (size_t)count, 1) : NULL;
    int *dist = facts ? (int *)iron_arena_alloc(arena, sizeof(int) * (size_t)count,
                                                _Alignof(int)) : NULL;
    int *next = facts ? (int *)iron_arena_alloc(arena, sizeof(int) * (size_t)count,
                                                _Alignof(int)) : NULL;
    if (seeds && dist && next) {
        /* Strict. One mistake is reported once: a function that fails
         * where the checker is enforced has its own error, and a strict
         * function that calls into unverified code has this one, so their
         * callers are not told again. What is reported is the first call
         * out of strict code on the way to a function that is not verified
         * and not enforced: a vendored package that does not check itself,
         * a library. */
        bool *strict = (bool *)iron_arena_alloc(arena, (size_t)count, 1);
        bool any_strict = false, any_silent = false;
        for (int u = 0; strict && u < count; u++) {
            /* A library function has no body here, so nothing reports its
             * failure in this build whatever the mode. */
            seeds[u] = all[u].library
                           ? reaches_unverified(&all[u])
                           : (all[u].stamp == IRON_BORROW_STAMP_UNVERIFIED &&
                              all[u].enforcement.mode == IRON_BORROW_OFF) ||
                             (all[u].unproved && all[u].stamp == IRON_BORROW_STAMP_VERIFIED &&
                              all[u].enforcement.mode != IRON_BORROW_STRICT);
            strict[u] = all[u].enforcement.mode == IRON_BORROW_STRICT &&
                        !all[u].enforcement.vouched && !all[u].library &&
                        all[u].stamp != IRON_BORROW_STAMP_FOREIGN;
            any_silent = any_silent || seeds[u];
            any_strict = any_strict || strict[u];
        }
        if (any_strict && any_silent) {
            distances(count, callers, seeds, strict, dist, next);
            for (int u = 0; u < count; u++) {
                if (!strict[u]) continue;
                const Iron_Node *told = NULL;
                for (int i = 0; i < (int)arrlen(x.sites[u]); i++) {
                    const Site *s = &x.sites[u][i];
                    int t = nearest(s, dist);
                    if (t < 0) continue;
                    /* The sites of what a call gives follow its own. */
                    if (s->given_to >= 0 && s->call == told) continue;
                    told = s->call;
                    report_strict(all, s, t, next, arena, diags);
                }
            }
        }

        /* From here on a function also reaches the ones whose value it
         * takes. */
        for (int u = 0; u < real; u++)
            for (int i = 0; i < (int)arrlen(x.taken[u]); i++)
                arrput(callers[x.taken[u][i].to], u);
        /* And what a global it names holds. */
        for (int u = 0; u < real; u++)
            for (int i = 0; i < (int)arrlen(x.names_held[u]); i++)
                arrput(callers[x.names_held[u][i]], u);
        close_holders(&x, callers);
        /* The functions inside a library are in no list of values taken
         * here. One that hands out a function and is not ` full` may hand
         * out one that is not verified, so whoever calls a function value
         * of that kind may be running it. (An `init` hands out what it is
         * given.) */
        for (int t = 0; t < real; t++) {
            const Iron_Node *d = all[t].decl;
            if (!all[t].library || !reaches_unverified(&all[t]) || !d) continue;
            const Iron_Type *ret = d->kind == IRON_NODE_FUNC_DECL
                                       ? ((const Iron_FuncDecl *)d)->resolved_return_type
                                   : d->kind == IRON_NODE_METHOD_DECL &&
                                             !((const Iron_MethodDecl *)d)->is_init
                                       ? ((const Iron_MethodDecl *)d)->resolved_return_type : NULL;
            const int *arities = callable_in(&x, ret);
            for (int u = 0; u < real && arrlen(arities) > 0; u++)
                for (int i = 0; i < (int)arrlen(x.sites[u]); i++)
                    for (int k = 0; k < (int)arrlen(arities); k++)
                        if (x.sites[u][i].value_arity == arities[k]) arrput(callers[t], u);
        }

        /* Fully verified: no way to a function that is not verified. */
        for (int u = 0; u < count; u++) seeds[u] = reaches_unverified(&all[u]);
        distances(count, callers, seeds, NULL, dist, next);
        for (int u = 0; u < real; u++) {
            Iron_BorrowFunc *f = &funcs[u];
            f->fully_verified = f->stamp == IRON_BORROW_STAMP_VERIFIED && dist[u] == INT_MAX;
            f->unverified_path = (f->stamp == IRON_BORROW_STAMP_VERIFIED && dist[u] != INT_MAX &&
                                  !f->library)
                                     ? path_text(all, u, next, arena) : NULL;
            /* What the stub of a library records with ` full`: for a
             * function read from a stub it is already what the stub says. */
            if (!f->library)
                f->full = (f->stamp == IRON_BORROW_STAMP_VERIFIED ||
                           f->stamp == IRON_BORROW_STAMP_VOUCHED) && dist[u] == INT_MAX;
        }

        int held_max = 0;
        for (int i = 0; i < (int)arrlen(x.holders); i++) held_max += x.holders[i].far ? 0 : 1;
        if (held_max > 0) {
            result->held = BORROW_ARRAY(arena, Iron_BorrowHeld, (size_t)held_max);
            for (int i = 0; i < (int)arrlen(x.holders); i++) {
                const Holder *h = &x.holders[i];
                if (h->far) continue;
                Iron_BorrowHeld out = { h->decl, all[h->unit].stamp, dist[h->unit] == INT_MAX };
                result->held[result->held_count++] = out;
            }
        }

        /* The foreign boundary of the package: what its code reaches that
         * has no Iron body. */
        int *stack = NULL;
        Iron_BorrowForeign *reached = NULL;
        memset(seeds, 0, (size_t)count);
        for (int u = 0; u < real; u++) {
            if (funcs[u].group != IRON_BORROW_GROUP_PACKAGE ||
                funcs[u].stamp == IRON_BORROW_STAMP_FOREIGN)
                continue;
            seeds[u] = true;
            arrput(stack, u);
        }
        while (arrlen(stack) > 0) {
            int at = arrpop(stack);
            for (int i = 0; i < (int)arrlen(x.builtins[at]); i++) {
                Iron_BorrowForeign f = { x.builtins[at][i], false, false };
                arrput(reached, f);
            }
            for (int i = 0; i < (int)arrlen(x.sites[at]); i++) {
                const Site *s = &x.sites[at][i];
                for (int k = 0; k < (int)arrlen(s->targets); k++) {
                    int t = s->targets[k];
                    if (seeds[t]) continue;
                    seeds[t] = true;
                    if (all[t].stamp != IRON_BORROW_STAMP_FOREIGN) {
                        arrput(stack, t);
                    } else {
                        Iron_BorrowForeign f = { all[t].name, !is_runtime_stub(&all[t]),
                                                 is_assumed(&all[t]) };
                        arrput(reached, f);
                    }
                }
            }
        }
        arrfree(stack);
        /* By name, each once. */
        int n = (int)arrlen(reached);
        if (n > 0) {
            qsort(reached, (size_t)n, sizeof(*reached), cmp_foreign);
            result->foreign = (Iron_BorrowForeign *)iron_arena_alloc(
                arena, sizeof(Iron_BorrowForeign) * (size_t)n, _Alignof(Iron_BorrowForeign));
            for (int i = 0; result->foreign && i < n; i++) {
                if (i > 0 && cmp_foreign(&reached[i - 1], &reached[i]) == 0) continue;
                result->foreign[result->foreign_count++] = reached[i];
                if (reached[i].assumed) result->foreign_assumed++;
                if (reached[i].is_extern) result->foreign_extern++;
                else result->foreign_runtime++;
            }
        }
        arrfree(reached);

        /* What each function calls there itself. */
        const char **names = NULL;
        for (int u = 0; u < real; u++) {
            arrsetlen(names, 0);
            for (int i = 0; i < (int)arrlen(x.builtins[u]); i++) arrput(names, x.builtins[u][i]);
            for (int i = 0; i < (int)arrlen(x.sites[u]); i++) {
                const Site *s = &x.sites[u][i];
                /* A call through a value names no function. */
                if (s->value_arity >= 0 || s->given_to >= 0) continue;
                for (int k = 0; k < (int)arrlen(s->targets); k++)
                    if (all[s->targets[k]].stamp == IRON_BORROW_STAMP_FOREIGN)
                        arrput(names, all[s->targets[k]].name);
            }
            int m = (int)arrlen(names);
            if (m == 0) continue;
            qsort(names, (size_t)m, sizeof(*names), cmp_names);
            funcs[u].foreign_calls = (const char **)iron_arena_alloc(
                arena, sizeof(char *) * (size_t)m, _Alignof(const char *));
            for (int i = 0; funcs[u].foreign_calls && i < m; i++)
                if (i == 0 || strcmp(names[i - 1], names[i]) != 0)
                    funcs[u].foreign_calls[funcs[u].foreign_call_count++] = names[i];
        }
        arrfree(names);

        compute_elidable(&x, funcs, all, real, count, callers, arena);
    }

    for (int u = 0; u < count; u++) {
        for (int i = 0; i < (int)arrlen(x.sites[u]); i++) arrfree(x.sites[u][i].targets);
        arrfree(x.sites[u]);
        arrfree(x.builtins[u]);
        arrfree(callers[u]);
        arrfree(x.taken[u]);
        arrfree(x.names_held[u]);
        if (!x.entry) continue;
        arrfree(x.lambdas[u]);
        arrfree(x.builtin_at[u]);
    }
    arrfree(x.taken);
    arrfree(x.names_held);
    arrfree(x.holders);
    hmfree(x.holder_of);
    arrfree(x.lambdas);
    arrfree(x.builtin_at);
    arrfree(x.sites);
    arrfree(x.builtins);
    arrfree(x.starts_task);
    arrfree(x.rough_builtin);
    arrfree(callers);
    arrfree(x.sources);
    arrfree(x.open_gives);
    for (int i = 0; i < (int)hmlen(x.callable); i++) arrfree(x.callable[i].value.arities);
    hmfree(x.callable);
    for (int i = 0; i < (int)hmlen(x.impls); i++) arrfree(x.impls[i].value);
    hmfree(x.impls);
    hmfree(x.unit_of);
    hmfree(x.callee_ids);
    hmfree(x.cur_seen);
    for (int i = 0; i < (int)shlen(x.blocks); i++) arrfree(x.blocks[i].value);
    shfree(x.blocks);
    for (int i = 0; i < (int)hmlen(x.of_type); i++) arrfree(x.of_type[i].value);
    hmfree(x.of_type);
    arrfree(x.walk_todo);
    arrfree(x.walk_met);
    for (int i = 0; i < (int)shlen(x.key_blocks); i++) arrfree(x.key_blocks[i].value);
    shfree(x.key_blocks);
    arrfree(x.stub_units);
}
