/* borrow_operands.c — B3: an operand read in place is not changed by a later
 * operand of the same operation (#1522).
 *
 * The operands of an operation are evaluated in program order (manual
 * 7.5.1) and the operation runs after the last of them. An operand that
 * names a place (a binding, a field, an element, what a list or map getter
 * lends) is not copied when it is evaluated: the operation is handed the
 * string, the list header, the interface value or the object as it sits in
 * the place, or the address of the place. Until the operation has run,
 * that operand is in use. A later operand that replaces the place, or
 * adds to, removes from or replaces a list the place is read out of, frees
 * what the earlier operand refers to:
 *
 *     width(xs[0], drain(xs))        xs[0] is read, drain empties xs,
 *                                    width reads the freed string
 *
 * The operations: a call and a construction through an `init` (the
 * arguments), a method call (the receiver, then the arguments), a binary
 * operator, a string interpolation, a subscript and a slice (the list,
 * then the index), a compound assignment (the place, then the value).
 * The values stored by a positional construction, a list literal, an enum
 * construction and the storing built-ins (`push`, `insert`, `set`, `put`,
 * `add`, the default of `get_or`) are copied or retained when they are
 * read and are not in use afterwards.
 *
 * An operand is held in one of two ways:
 *
 *   - by value, when its type owns memory (a string, a list, a map, an
 *     interface value, a function, a handle, an object, tuple, optional or
 *     enum holding one): any change of the place, of a place that contains
 *     it or of a place inside it ends what was read, except a change made
 *     through a handle the value holds, which the value does not own;
 *   - by address (a `var` argument, the receiver of a method that changes
 *     it, the place of a compound assignment): the address stays good
 *     unless the place lies inside a growable list, a map, an optional or
 *     behind a handle, and that container is changed or replaced.
 *
 * What a later operand changes is read from its tree: the built-in
 * methods that change a collection, assignments in a lambda written there
 * (taken to run), and for each call what the callee changes, itself or
 * through what it calls, placed in this function through the arguments
 * (iron_borrow_structural_writes_of). The same list of changes of the
 * operation's own callee is compared with the arguments it holds by
 * value: `f(g)` where `f` assigns the global `g` reads its parameter
 * after the string it was lent is gone.
 *
 * Two places are the same when they have the same root and the same
 * steps. Two different roots may still name one value when both are
 * references: `self`, a `var` parameter, a global, a local whose address
 * was taken or that a closure shares, and anything behind a pointer or a
 * handle. Those are compared by the type of what is referred to and the
 * steps below it. A call of a function value changes what cannot be seen
 * here: every such reference is taken to be changed by it.
 *
 * A callee that is given a function may hold a place of its own choosing
 * while the function runs (`run(f)` doing `after(self.items, f)`): the
 * call lends nothing that is changed, and the callee cannot know what `f`
 * changes. Its list says which places it lends while which parameter runs
 * (IRON_OPW_LENDS, "A place lent while a function the caller gave runs"),
 * and the call that knows the function compares the two (#1534). */

#include "analyzer/view_check.h"
#include "analyzer/borrow_operands.h"
#include "analyzer/borrow_origins.h"
#include "analyzer/borrow_runs.h"
#include "analyzer/borrow_builtins.h"
#include "analyzer/borrow_flow.h"
#include "analyzer/borrow_stub.h"
#include "analyzer/generics.h"
#include "analyzer/intrinsics.h"
#include "hir/stdlib_origin.h"
#include "util/strbuf.h"
#include "analyzer/scope.h"
#include "analyzer/types.h"
#include "analyzer/list_ownership.h"
#include "lexer/lexer.h"
#include "vendor/stb_ds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STEPS IRON_OPERAND_STEPS
/* Operands kept on the stack; a longer list is allocated. */
#define OPERANDS_FEW 8

/* A place: a root and the steps from it. */
typedef struct {
    const Iron_Symbol *root;        /* NULL for `self`, a global a callee names, a change behind a handle */
    const Iron_Node   *decl;        /* the declaration of the root, or NULL */
    bool               self;
    const char        *steps[STEPS];
    const Iron_Type   *types[STEPS]; /* of the value step i is taken from; NULL: not known */
    int                depth;
    bool               cut;         /* deeper than STEPS: the place is somewhere under this one */
    int                past;        /* `cut` for its length alone: how many steps it has that are not kept */
    bool               indirect;    /* reached through a parameter, `self`, a pointer or a handle */
    int                handle;      /* steps[handle..] lie behind the last pointer or handle; -1 */
    int                alias;       /* steps[alias..] lie under a reference; -1: a private local */
    const Iron_Type   *pointee;     /* the type the reference of `alias` refers to */
    int                unstable;    /* the last step whose storage a change above it frees; -1 */
    bool               far_global;  /* a global of a library, which has no declaration here */
    const Iron_Type   *type;        /* of the place itself */
    const Iron_Type   *cut_from;    /* cut by its depth: of the value the last kept step leads to */
    /* A change: made by a function without a body, whose summary names the
     * place and not what is done under it. */
    bool               opaque;
    /* A change: read from an entry that an earlier entry of the same list
     * covers (Iron_OperandWrite.covered). */
    bool               covered;
    /* A change: the place is a list that is only added to
     * (Iron_OperandWrite.adds). */
    bool               adds;
    /* A change: what is replaced owns no memory and has a `drop` block
     * (Iron_OperandWrite.drops). */
    bool               drops;
    /* A change: made inside the value of the place (Iron_OperandWrite.inside). */
    bool               inside;
    /* A place read through the view parameter of a lambda, in a reading
     * where the parameter stands for a view a callee gives it. */
    bool               given;
} Path;

typedef struct { const Iron_Symbol *key; char value; } SymSet;
struct ImplList { const Iron_Node *key; const Iron_Node **value; };
typedef struct { const Iron_Node *key; char value; } NodeSet;

typedef struct {
    Iron_BorrowFunc            *fn;
    const Iron_BorrowSummaries *summaries;
    Iron_Arena                 *arena;
    Iron_DiagList              *diags;
    SymSet                     *shared_locals;   /* address taken, or shared with a closure */
    bool                        scanned;
    NodeSet                    *reported;
    /* Set: the operands are only collected here (iron_borrow_kept_operands). */
    Iron_KeptOperand          **collect;
    /* The lambdas already checked with views in the place of their
     * parameters, with those views (given_lambda_check): stb_ds array. */
    struct LambdaSeen          *lambda_seen;
    struct ViewMatch           *matches;         /* stb_ds: see "A match arm that views its subject" */
    struct ViewBinding         *views;           /* stb_ds */
    NodeSet                    *replaced;        /* view variables a call assigns before anything reads them */
    struct ViewGiven           *given;           /* stb_ds: what a call leaves in them (note_given) */
    struct { const Iron_Node *key; const Iron_Node *value; } *subjects; /* pattern -> the subject it is matched with */
    bool                        view_assigned;   /* a variable became a view after its declaration */
    struct { const Iron_Node *key; int value; } *views_first, *views_last; /* a declaration -> its entries of `views` */
    struct PlaceArm            *place_arms;      /* stb_ds: see "A type match that was lent its subject" */
    struct PinMatch            *pin_matches;     /* stb_ds: see "What a type match keeps in place" */
    struct { const Iron_Node *key; const Iron_Node *value; } *headers;     /* what a `for` is over -> the loop */
    struct NarrowOpen          *open;            /* the call being checked: see "A part of an interface value" */
    /* The walk is made for the callers of the function (round_facts,
     * #2726): the loops are noted, each with the bindings that view its
     * element, and nothing is reported. */
    bool                        rounds;
} Operands;

static bool shared_has(const Operands *c, const Iron_Symbol *sym) {
    /* A lookup in a map that was never written allocates one: no map, no
     * entry. */
    SymSet *set = c->shared_locals;
    return set && hmgeti(set, sym) >= 0;
}

/* ── Types ───────────────────────────────────────────────────────────────── */

static const Iron_Type *expr_type(const Iron_Node *e) {
    switch ((int)e->kind) {
        case IRON_NODE_IDENT: case IRON_NODE_FIELD_ACCESS: case IRON_NODE_INDEX:
        case IRON_NODE_METHOD_CALL: case IRON_NODE_CALL: case IRON_NODE_UNARY:
        case IRON_NODE_BINARY: case IRON_NODE_SLICE:
            return ((const Iron_ExprNode *)e)->resolved_type;
        default:
            return NULL;
    }
}

static const Iron_Type *strip_null(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t;
}

static bool is_handle(const Iron_Type *t) {
    t = strip_null(t);
    return t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC);
}

/* What a pointer or a handle refers to. */
static const Iron_Type *referred(const Iron_Type *t) {
    for (int i = 0; t && i < 8; i++) {
        if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else if (t->kind == IRON_TYPE_WEAK_RC) t = t->weak_rc.inner;
        else break;
    }
    return t;
}

static const char *object_name(const Iron_Type *t) {
    return t && t->kind == IRON_TYPE_OBJECT && t->object.decl ? t->object.decl->name : NULL;
}

static bool named(const Iron_Type *t, const char *name) {
    const char *n = object_name(t);
    return n && strcmp(n, name) == 0;
}

/* Does a value of this type own memory that replacing it gives back? A
 * type that is not known is taken to. A checked pointer owns nothing. */
static bool owns_memory(const Iron_Type *t, int depth) {
    if (!t || depth > 12) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_BOOL: case IRON_TYPE_VOID: case IRON_TYPE_NULL: case IRON_TYPE_PTR:
        case IRON_TYPE_SIMD: case IRON_TYPE_VIEW: case IRON_TYPE_ERROR:
            return false;
        case IRON_TYPE_ENUM:
            return t->enu.decl ? t->enu.decl->has_payloads : true;
        case IRON_TYPE_NULLABLE:
            return owns_memory(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return t->array.size < 0 || owns_memory(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (owns_memory(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || t->object.elem || t->object.elem2) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached)
                                        : NULL;
                if (!f || f->kind != IRON_NODE_FIELD || owns_memory(ft, depth + 1)) return true;
            }
            /* No field owns anything; a `drop` block still runs. */
            return false;
        }
        default:
            return !iron_type_is_numeric(t);
    }
}

/* Does a value of this type hold a `StringBuilder` where it lies: a
 * builder, or an object, an optional, a tuple or an array of fixed size
 * that holds one? Its fields are numbers, so owns_memory() says no, and for
 * an operand that is right: a value with a builder in it is never copied,
 * it is lent where it lies, and reads the builder that is there. The
 * variable of a `for` loop is a copy of the bytes of its element all the
 * same, and keeps the buffer a builder left (#2344): the rule for that
 * variable asks this as well. */
static bool builder_part(const Iron_Type *t, int depth) {
    if (!t || depth > 12) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE:
            return builder_part(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return t->array.size >= 0 && builder_part(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (builder_part(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || t->object.elem || t->object.elem2) return false;
            if (named(t, "StringBuilder")) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached)
                                        : NULL;
                if (f && f->kind == IRON_NODE_FIELD && builder_part(ft, depth + 1)) return true;
            }
            return false;
        }
        default:
            return false;
    }
}

/* ── Blocks a value runs without a call being written ────────────────────── */

/* The `drop` and `copy` blocks of the program by the name of their type,
 * and for each type seen the blocks a value of it may run when it is
 * copied, replaced or goes out of scope. Kept for one program
 * (iron_borrow_operand_forget). */
typedef struct { const char *key; const Iron_Node **value; } BlocksByName;
typedef struct { const Iron_Type *key; const Iron_Node **value; } BlocksByType;
typedef struct { const Iron_Type *key; char value; } TypeFlag;
static _Thread_local BlocksByName *g_blocks;
static _Thread_local BlocksByType *g_type_blocks;
static _Thread_local BlocksByType *g_type_replaced;   /* `drop` blocks: replaced_blocks_of() */
static _Thread_local BlocksByType *g_type_owned;      /* owned_blocks_of() */
static _Thread_local TypeFlag     *g_type_copies;     /* iron_borrow_copy_block_in() */
static _Thread_local TypeFlag     *g_type_open;   /* any block of the program */
static _Thread_local bool          g_blocks_read;
/* What the lambdas of the program captured (captured_blocks). */
typedef struct { const Iron_Node **blocks; bool open; } Captured;
static _Thread_local Captured         *g_lambdas;
static _Thread_local const Iron_Node **g_captured;
static _Thread_local bool              g_captured_read;
static _Thread_local BlocksByType     *g_type_ends;   /* ends_of() */
static _Thread_local uint64_t          g_ways;        /* iron_borrow_operand_ways_hash() */
static _Thread_local bool              g_ways_read;

static void forget_signatures(void);
static void forget_stub_changes(void);

/* Listing for a library stub: a list also says that the function calls an
 * interface method (IRON_OPW_CALLS) and that it runs blocks its types do
 * not name (IRON_OPW_BLOCKS). Only the stub's writer asks for them: no
 * rule of this program's check reads either. */
static _Thread_local bool g_far_markers;

void iron_borrow_operand_far_markers(bool on) {
    g_far_markers = on;
}

/* The implementations behind each interface signature that was asked
 * for, found once for the program (stb_ds): the search reads every
 * declaration. */
static _Thread_local struct ImplList *g_impl_lists;

static void forget_rounds(void);
static void forget_during(void);
static void forget_given(void);
static void forget_tasks(void);

void iron_borrow_operand_forget(void) {
    iron_borrow_runs_forget();
    forget_stub_changes();
    forget_rounds();
    forget_during();
    forget_given();
    forget_tasks();
    iron_borrow_origins_forget();
    for (int i = 0; i < (int)hmlen(g_impl_lists); i++) arrfree(g_impl_lists[i].value);
    hmfree(g_impl_lists);
    g_impl_lists = NULL;
    for (int i = 0; i < (int)shlen(g_blocks); i++) arrfree(g_blocks[i].value);
    shfree(g_blocks);
    for (int i = 0; i < (int)hmlen(g_type_blocks); i++) arrfree(g_type_blocks[i].value);
    hmfree(g_type_blocks);
    for (int i = 0; i < (int)hmlen(g_type_replaced); i++) arrfree(g_type_replaced[i].value);
    hmfree(g_type_replaced);
    g_type_replaced = NULL;
    for (int i = 0; i < (int)hmlen(g_type_owned); i++) arrfree(g_type_owned[i].value);
    hmfree(g_type_owned);
    hmfree(g_type_copies);
    g_type_copies = NULL;
    g_type_owned = NULL;
    hmfree(g_type_open);
    g_type_open = NULL;
    for (ptrdiff_t i = 0; i < arrlen(g_lambdas); i++) arrfree(g_lambdas[i].blocks);
    arrfree(g_lambdas);
    arrfree(g_captured);
    for (ptrdiff_t i = 0; i < hmlen(g_type_ends); i++) arrfree(g_type_ends[i].value);
    hmfree(g_type_ends);
    g_captured_read = false;
    g_ways_read = false;
    g_blocks = NULL;
    g_type_blocks = NULL;
    g_blocks_read = false;
    forget_signatures();
}

/* The function of a library stub whose line states what the library's
 * blocks change. */
static bool is_stub_blocks(const Iron_Node *d) {
    if (!d || d->kind != IRON_NODE_FUNC_DECL) return false;
    const char *name = ((const Iron_FuncDecl *)d)->name;
    return name && strncmp(name, IRON_STUB_CHANGES_BLOCKS, sizeof(IRON_STUB_CHANGES_BLOCKS) - 1) == 0 &&
           d->span.filename && iron_borrow_is_library_stub(d->span.filename);
}

bool iron_borrow_operand_is_stub_blocks(const Iron_Node *d) { return is_stub_blocks(d); }

static void read_blocks(void) {
    const Iron_Program *program = iron_borrow_structural_program();
    if (g_blocks_read || !program) return;
    g_blocks_read = true;
    int total = program->decl_count + program->prelude_decl_count;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (d && d->kind == IRON_NODE_FUNC_DECL && is_stub_blocks(d)) {
            /* What the blocks of a library change, those of types its stub
             * does not declare included: a value of an interface, a
             * function or a type parameter may hold one of them. Under its
             * own name it is a block of no type, and one of "any block". */
            const char *name = ((const Iron_FuncDecl *)d)->name;
            if (shgeti(g_blocks, name) < 0) shput(g_blocks, name, NULL);
            ptrdiff_t own = shgeti(g_blocks, name);
            arrput(g_blocks[own].value, d);
            continue;
        }
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        if ((!md->is_drop && !md->is_copy) || !md->type_name || !md->body) continue;
        ptrdiff_t at = shgeti(g_blocks, md->type_name);
        if (at < 0) {
            shput(g_blocks, md->type_name, NULL);
            at = shgeti(g_blocks, md->type_name);
        }
        arrput(g_blocks[at].value, d);
    }
}

/* The blocks of the objects that implement the interface `name` (added to
 * `out`), and the types of their fields (added to `todo`). An object of a
 * library that its stub does not declare may be one: the blocks of a
 * library that stand under its stub's function are in it. */
static void implementor_blocks(const char *name, const Iron_Node ***out, const Iron_Type ***todo) {
    const Iron_Program *program = iron_borrow_structural_program();
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (d && is_stub_blocks(d)) arrput(*out, d);
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        bool one = false;
        for (int k = 0; !one && od->implements_names && k < od->implements_count; k++)
            one = od->implements_names[k] && strcmp(od->implements_names[k], name) == 0;
        if (!one || !od->name) continue;
        ptrdiff_t at = shgeti(g_blocks, od->name);
        for (int k = 0; at >= 0 && k < (int)arrlen(g_blocks[at].value); k++)
            arrput(*out, g_blocks[at].value[k]);
        for (int k = 0; k < od->field_count; k++) {
            const Iron_Field *fd = (const Iron_Field *)od->fields[k];
            if (!fd || fd->kind != IRON_NODE_FIELD) continue;
            const Iron_Type *ft = fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
            if (ft) arrput(*todo, ft);
        }
    }
}

/* The blocks a value of type `first` may run, its own and those of every
 * type it holds: a list of types still to look at and a set of those met,
 * not recursion with a limit, so a long chain of types is followed to its
 * end and a type nested deep is not taken for one that runs any block
 * (#1622; the walk of effects.c, #1617). The list is a stack whose entries
 * are taken in the order they are written, so the blocks come out as a
 * walk by recursion gives them.
 *
 * `implementors`: an interface value is one of the objects of the program
 * that implement the interface, and runs their blocks and those of what
 * they hold, not any block of the program.
 *
 * `owned`: not those of what lies behind a `shared` handle or in a function
 * value, which other holders may keep.
 *
 * Without `open`: only the blocks the type itself shows. */
enum {
    BLOCKS_IMPLEMENTORS = 1,   /* `implementors` above */
    BLOCKS_OWNED        = 2,   /* `owned` */
    BLOCKS_CAPTURED     = 4    /* a function value runs those of what the lambdas captured */
};

static const Iron_Node **captured_blocks(void);

static void collect_blocks(const Iron_Type *first, int how, const Iron_Node ***out, bool *open) {
    const bool implementors = how & BLOCKS_IMPLEMENTORS, owned = how & BLOCKS_OWNED;
    /* The set of types met: a short list, and past TYPES_LISTED of them a
     * table too. */
    enum { TYPES_LISTED = 24 };
    const Iron_Type **met = NULL;
    struct { const Iron_Type *key; bool value; } *seen = NULL;
    const Iron_Type **todo = NULL;
    #define HELD(x) do { const Iron_Type *x_ = (x); if (x_) arrput(todo, x_); } while (0)
    HELD(first);
    while (arrlen(todo) > 0) {
        const Iron_Type *t = arrpop(todo);
        bool again = false;
        if (seen) {
            again = hmgeti(seen, t) >= 0;
        } else {
            for (int i = 0; !again && i < (int)arrlen(met); i++) again = met[i] == t;
        }
        if (again) continue;
        if (seen) {
            hmput(seen, t, true);
        } else {
            arrput(met, t);
            if (arrlen(met) > TYPES_LISTED)
                for (int i = 0; i < (int)arrlen(met); i++) hmput(seen, met[i], true);
        }
        ptrdiff_t base = arrlen(todo);
        switch ((int)t->kind) {
            case IRON_TYPE_NULLABLE: HELD(t->nullable.inner); break;
            case IRON_TYPE_RC:       if (!owned) HELD(t->rc.inner); break;
            case IRON_TYPE_ARRAY:    HELD(t->array.elem); break;
            case IRON_TYPE_TUPLE:
                for (int i = 0; i < t->tuple.elem_count; i++) HELD(t->tuple.elem_types[i]);
                break;
            case IRON_TYPE_ENUM:
                for (int i = 0; i < t->enu.type_arg_count; i++) HELD(t->enu.type_args[i]);
                if (t->enu.decl && t->enu.variant_payload_types) {
                    for (int i = 0; i < t->enu.decl->variant_count; i++) {
                        const Iron_EnumVariant *ev =
                            (const Iron_EnumVariant *)t->enu.decl->variants[i];
                        for (int k = 0;
                             ev && t->enu.variant_payload_types[i] && k < ev->payload_count; k++)
                            HELD(t->enu.variant_payload_types[i][k]);
                    }
                }
                break;
            case IRON_TYPE_OBJECT: {
                const Iron_ObjectDecl *od = t->object.decl;
                if (!od || !od->name) break;
                ptrdiff_t at = shgeti(g_blocks, od->name);
                for (int i = 0; at >= 0 && i < (int)arrlen(g_blocks[at].value); i++)
                    arrput(*out, g_blocks[at].value[i]);
                HELD(t->object.elem);
                HELD(t->object.elem2);
                for (int i = 0; i < od->field_count; i++) {
                    const Iron_Field *fd = (const Iron_Field *)od->fields[i];
                    if (!fd || fd->kind != IRON_NODE_FIELD) continue;
                    HELD(fd->resolved_type ? fd->resolved_type : fd->field_type_cached);
                }
                break;
            }
            case IRON_TYPE_INTERFACE:
                if (implementors && t->interface.decl && t->interface.decl->name) {
                    implementor_blocks(t->interface.decl->name, out, &todo);
                    break;
                }
                /* fall through */
            case IRON_TYPE_FUNC: case IRON_TYPE_GENERIC_PARAM: case IRON_TYPE_ERROR:
                if (!open || (owned && t->kind == IRON_TYPE_FUNC)) break;
                if ((how & BLOCKS_CAPTURED) && t->kind == IRON_TYPE_FUNC) {
                    const Iron_Node **held = captured_blocks();
                    for (ptrdiff_t i = 0; i < arrlen(held); i++) arrput(*out, held[i]);
                    break;
                }
                /* What an interface value is, what a closure captured and what
                 * a type parameter stands for are not known here: any block of
                 * the program. */
                *open = true;
                for (int i = 0; i < (int)shlen(g_blocks); i++)
                    for (int k = 0; k < (int)arrlen(g_blocks[i].value); k++)
                        arrput(*out, g_blocks[i].value[k]);
                break;
            default: break;
        }
        /* The entries just written, turned so that the first is taken first. */
        for (ptrdiff_t i = base, k = arrlen(todo) - 1; i < k; i++, k--) {
            const Iron_Type *swap = todo[i];
            todo[i] = todo[k];
            todo[k] = swap;
        }
    }
    #undef HELD
    arrfree(todo);
    arrfree(met);
    hmfree(seen);
}

/* The blocks a value of type `t` may run (stb_ds array, kept). */
static bool open_kind(const Iron_Type *t) {
    switch ((int)t->kind) {
        case IRON_TYPE_OBJECT: case IRON_TYPE_ENUM: case IRON_TYPE_NULLABLE: case IRON_TYPE_RC:
        case IRON_TYPE_ARRAY: case IRON_TYPE_TUPLE: case IRON_TYPE_INTERFACE: case IRON_TYPE_FUNC:
        case IRON_TYPE_GENERIC_PARAM: case IRON_TYPE_ERROR:
            return true;
        default: return false;
    }
}

/* Does a value of type `t` hold one whose blocks its type does not name
 * (an interface value, a function, a type parameter)? Whatever the
 * program has blocks or not: a library asks for the programs that use it. */
static bool blocks_open(const Iron_Type *t) {
    if (!t || !open_kind(t)) return false;
    ptrdiff_t at = hmgeti(g_type_open, t);
    if (at < 0) {
        const Iron_Node **found = NULL;
        bool open = false;
        read_blocks();
        collect_blocks(t, 0, &found, &open);
        arrfree(found);
        hmput(g_type_open, t, (char)open);
        at = hmgeti(g_type_open, t);
    }
    return g_type_open[at].value != 0;
}

static const Iron_Node **blocks_of(const Iron_Type *t) {
    read_blocks();
    if (!t || !g_blocks) return NULL;
    switch ((int)t->kind) {
        case IRON_TYPE_OBJECT: case IRON_TYPE_ENUM: case IRON_TYPE_NULLABLE: case IRON_TYPE_RC:
        case IRON_TYPE_ARRAY: case IRON_TYPE_TUPLE: case IRON_TYPE_INTERFACE: case IRON_TYPE_FUNC:
        case IRON_TYPE_GENERIC_PARAM: case IRON_TYPE_ERROR:
            break;
        default: return NULL;
    }
    ptrdiff_t at = hmgeti(g_type_blocks, t);
    if (at < 0) {
        const Iron_Node **found = NULL;
        bool open = false;
        collect_blocks(t, 0, &found, &open);
        hmput(g_type_blocks, t, found);
        at = hmgeti(g_type_blocks, t);
    }
    return g_type_blocks[at].value;
}

/* ── What one value ends ─────────────────────────────────────────────────── */

/* A function value is one closure, and an interface value one object: the
 * blocks its type stands for are alternatives, of which one value runs those
 * of one closure or of one object. The rules above need only what may run;
 * a rule that takes two blocks as run one after the other asks here (#3673). */

static bool holds_function(const Iron_Type *t) {
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    return t && (t->kind == IRON_TYPE_FUNC || t->kind == IRON_TYPE_OBJECT || t->kind == IRON_TYPE_ENUM ||
                 t->kind == IRON_TYPE_ARRAY || t->kind == IRON_TYPE_TUPLE);
}

static bool in_blocks(const Iron_Node *const *list, const Iron_Node *b) {
    for (ptrdiff_t i = 0; i < arrlen(list); i++)
        if (list[i] == b) return true;
    return false;
}

static bool lambda_captures(Iron_Visitor *v, Iron_Node *n) {
    (void)v;
    if (n->kind != IRON_NODE_LAMBDA) return true;
    const Iron_LambdaExpr *l = (const Iron_LambdaExpr *)n;
    Captured one = { NULL, false };
    for (int i = 0; i < l->capture_count; i++) {
        const Iron_Type *t = l->captures[i].type;
        if (!t) {
            for (ptrdiff_t k = 0; k < shlen(g_blocks); k++)
                for (ptrdiff_t b = 0; b < arrlen(g_blocks[k].value); b++) arrput(one.blocks, g_blocks[k].value[b]);
            continue;
        }
        collect_blocks(t, BLOCKS_IMPLEMENTORS | BLOCKS_CAPTURED, &one.blocks, &one.open);
        /* (A closure in a closure may be any of them.) */
        if (holds_function(t) && blocks_open(t)) one.open = true;
    }
    if (!arrlen(one.blocks) && !one.open) return true;
    for (ptrdiff_t i = 0; i < arrlen(one.blocks); i++)
        if (!in_blocks(g_captured, one.blocks[i])) arrput(g_captured, one.blocks[i]);
    arrput(g_lambdas, one);
    return true;
}

/* The blocks of what some lambda of the program captured, and those a
 * library says its own may run. */
static const Iron_Node **captured_blocks(void) {
    if (g_captured_read) return g_captured;
    g_captured_read = true;
    const Iron_Program *program = iron_borrow_structural_program();
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        Iron_Node *d = program->decls[i];
        if (!d) continue;
        const Iron_MethodDecl *md = d->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)d : NULL;
        /* (A stub of before format 27 does not say which its lambdas hold.) */
        bool old = md && (md->is_drop || md->is_copy) && md->body && d->span.filename &&
                   iron_borrow_is_library_stub(d->span.filename) &&
                   iron_stub_borrow_version(d->span.filename) < IRON_STUB_BLOCKS_FORMAT;
        if ((old || is_stub_blocks(d)) && !in_blocks(g_captured, d)) arrput(g_captured, d);
        Iron_Visitor v = { NULL, lambda_captures, NULL };
        iron_ast_walk(d, &v);
    }
    return g_captured;
}

/* The blocks the end of a value of type `t` may run (stb_ds array, kept). */
static const Iron_Node **ends_of(const Iron_Type *t) {
    if (!t || !arrlen(blocks_of(t))) return NULL;
    ptrdiff_t at = hmgeti(g_type_ends, t);
    if (at < 0) {
        const Iron_Node **found = NULL;
        bool open = false;
        collect_blocks(t, BLOCKS_IMPLEMENTORS | BLOCKS_CAPTURED, &found, &open);
        hmput(g_type_ends, t, found);
        at = hmgeti(g_type_ends, t);
    }
    return g_type_ends[at].value;
}

bool iron_borrow_operand_ends(const Iron_Type *t, const Iron_Node *block) {
    return in_blocks(ends_of(t), block);
}

static bool ends_then(const Iron_Type *t, const Iron_Node *a, const Iron_Node *b, int depth);

static const Iron_Type *type_of_field(const Iron_ObjectDecl *od, int i) {
    const Iron_Field *fd = (const Iron_Field *)od->fields[i];
    if (!fd || fd->kind != IRON_NODE_FIELD) return NULL;
    return fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
}

/* An object runs its own `drop` block, and then those of its fields from
 * the last to the first. (Of copies no order is taken.) */
static bool object_ends_then(const Iron_ObjectDecl *od, const Iron_Node *a, const Iron_Node *b, int depth) {
    const bool copies = a->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)a)->is_copy;
    ptrdiff_t own = od->name ? shgeti(g_blocks, od->name) : -1;
    bool before = own >= 0 && in_blocks(g_blocks[own].value, a);   /* `a` ran */
    bool later = own >= 0 && in_blocks(g_blocks[own].value, b);    /* `b` ran */
    if (copies && before && later) return true;
    for (int i = od->field_count - 1; i >= 0; i--) {
        const Iron_Type *ft = type_of_field(od, i);
        const Iron_Node **held = ft ? ends_of(ft) : NULL;
        bool has_a = in_blocks(held, a), has_b = in_blocks(held, b);
        if (before && has_b) return true;
        if (copies && later && has_a) return true;
        if (has_a && has_b && ends_then(ft, a, b, depth + 1)) return true;
        before = before || has_a;
        later = later || has_b;
    }
    return false;
}

static bool ends_then(const Iron_Type *t, const Iron_Node *a, const Iron_Node *b, int depth) {
    enum { DEPTH = 6 };   /* deeper is taken for true */
    while (t && (t->kind == IRON_TYPE_NULLABLE || t->kind == IRON_TYPE_RC))
        t = t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    /* What a library hides may be of any of its types, in one value. */
    if (!t || depth > DEPTH || is_stub_blocks(a) || is_stub_blocks(b)) return true;
    if (t->kind == IRON_TYPE_OBJECT && t->object.decl && !t->object.elem && !t->object.elem2)
        return object_ends_then(t->object.decl, a, b, depth);
    if (t->kind == IRON_TYPE_FUNC) {
        /* (In any order: the captures have none that is written down.) */
        (void)captured_blocks();
        for (ptrdiff_t i = 0; i < arrlen(g_lambdas); i++)
            if (g_lambdas[i].open || (in_blocks(g_lambdas[i].blocks, a) && in_blocks(g_lambdas[i].blocks, b)))
                return true;
        /* (One of an old stub is in no lambda seen here.) */
        for (int k = 0; k < 2; k++) {
            const char *file = (k ? b : a)->span.filename;
            if (file && iron_borrow_is_library_stub(file) &&
                iron_stub_borrow_version(file) < IRON_STUB_BLOCKS_FORMAT)
                return true;
        }
        return false;
    }
    if (t->kind != IRON_TYPE_INTERFACE || !t->interface.decl || !t->interface.decl->name) return true;
    const Iron_Program *program = iron_borrow_structural_program();
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_ObjectDecl *od = program->decls[i] && program->decls[i]->kind == IRON_NODE_OBJECT_DECL
                                        ? (const Iron_ObjectDecl *)program->decls[i] : NULL;
        bool one = false;
        for (int k = 0; od && !one && od->implements_names && k < od->implements_count; k++)
            one = od->implements_names[k] && strcmp(od->implements_names[k], t->interface.decl->name) == 0;
        if (one && object_ends_then(od, a, b, depth)) return true;
    }
    return false;
}

bool iron_borrow_operand_ends_then(const Iron_Type *t, const Iron_Node *a, const Iron_Node *b) {
    return ends_then(t, a, b, 0);
}

static uint64_t ways_mix(uint64_t h, const void *data, size_t size) {
    for (size_t i = 0; i < size; i++) h = (h ^ ((const unsigned char *)data)[i]) * 1099511628211ull;
    return h;
}

static uint64_t ways_list(uint64_t h, const Iron_Node *const *blocks) {
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++) {
        const Iron_MethodDecl *md =
            blocks[i]->kind == IRON_NODE_METHOD_DECL ? (const Iron_MethodDecl *)blocks[i] : NULL;
        const char *name = md ? md->type_name : ((const Iron_FuncDecl *)blocks[i])->name;
        h = ways_mix(h, name, strlen(name) + 1);
        h = ways_mix(h, md && md->is_copy ? "c" : "d", 1);
    }
    return ways_mix(h, ";", 1);
}

uint64_t iron_borrow_operand_ways_hash(const Iron_Type *t) {
    read_blocks();
    if (!g_blocks || !arrlen(blocks_of(t))) return 0;
    if (g_ways_read) return g_ways;
    g_ways_read = true;
    uint64_t h = 14695981039346656037ull;
    (void)captured_blocks();
    for (ptrdiff_t i = 0; i < arrlen(g_lambdas); i++) {
        h = ways_mix(h, g_lambdas[i].open ? "o" : "l", 1);
        h = ways_list(h, g_lambdas[i].blocks);
    }
    const Iron_Program *program = iron_borrow_structural_program();
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_OBJECT_DECL || !((const Iron_ObjectDecl *)d)->name) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        bool named = false;
        for (int k = 0; k < od->field_count; k++) {
            const Iron_Type *ft = type_of_field(od, k);
            const Iron_Node **held = ft ? ends_of(ft) : NULL;
            if (!arrlen(held)) continue;
            if (!named) h = ways_mix(h, od->name, strlen(od->name) + 1);
            named = true;
            h = ways_mix(h, &k, sizeof(k));
            h = ways_list(h, held);
        }
    }
    g_ways = h ? h : 1;
    return g_ways;
}

/* The `drop` blocks that run when a place of type `t` loses its value to
 * another (stb_ds array, kept). An interface value runs those of the
 * objects that implement the interface. */
static const Iron_Node **drops_of(const Iron_Type *t, bool owned, BlocksByType **kept) {
    if (arrlen(blocks_of(t)) == 0) return NULL;
    ptrdiff_t at = hmgeti(*kept, t);
    if (at < 0) {
        const Iron_Node **found = NULL, **drops = NULL;
        bool open = false;
        collect_blocks(t, BLOCKS_IMPLEMENTORS | (owned ? BLOCKS_OWNED : 0), &found, &open);
        for (int i = 0; i < (int)arrlen(found); i++) {
            /* (The blocks of a library stand under one function for both.) */
            bool skip = found[i]->kind == IRON_NODE_METHOD_DECL &&
                        ((const Iron_MethodDecl *)found[i])->is_copy;
            for (int k = 0; !skip && k < (int)arrlen(drops); k++) skip = drops[k] == found[i];
            if (!skip) arrput(drops, found[i]);
        }
        arrfree(found);
        hmput(*kept, t, drops);
        at = hmgeti(*kept, t);
    }
    return (*kept)[at].value;
}

static const Iron_Node **replaced_blocks_of(const Iron_Type *t) {
    return drops_of(t, false, &g_type_replaced);
}

/* Those of them that are not behind a handle or in a function value. */
static const Iron_Node **owned_blocks_of(const Iron_Type *t) {
    return drops_of(t, true, &g_type_owned);
}

const Iron_Node **iron_borrow_operand_blocks_of(const Iron_Type *t) {
    return blocks_of(t);
}

bool iron_borrow_operand_any_blocks(void) {
    read_blocks();
    return g_blocks != NULL;
}

bool iron_borrow_operand_some_block(bool (*is_one)(const Iron_Node *block, void *ctx), void *ctx) {
    read_blocks();
    for (ptrdiff_t i = 0; i < shlen(g_blocks); i++)
        for (ptrdiff_t k = 0; k < arrlen(g_blocks[i].value); k++)
            if (is_one(g_blocks[i].value[k], ctx)) return true;
    return false;
}

static bool is_expression(const Iron_Node *n) {
    return n->kind >= IRON_NODE_INT_LIT && n->kind <= IRON_NODE_AWAIT;
}

/* A value of a library type runs a `drop` block its stub states for it
 * (Format 2, borrow_stub.h), which is not declared here. */
static bool stated_drop(const Iron_Type *t, int depth) {
    if (!t || depth > 12) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return stated_drop(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:    return stated_drop(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (stated_drop(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            Iron_BorrowStubBlock blocks[IRON_BORROW_STUB_BLOCKS];
            int n = od ? iron_borrow_stub_blocks((const Iron_Node *)od, blocks) : 0;
            for (int i = 0; i < n; i++)
                if (strcmp(blocks[i].block, "drop") == 0) return true;
            for (int i = 0; od && i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && f->kind == IRON_NODE_FIELD &&
                    stated_drop(f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1))
                    return true;
            }
            return false;
        }
        default: return false;
    }
}

/* May a `drop` block run when a value of type `t` is replaced, its own or
 * that of something it holds? */
static bool ends_with_block(const Iron_Type *t) {
    return t && t->kind != IRON_TYPE_ERROR &&
           (arrlen(replaced_blocks_of(t)) > 0 || stated_drop(t, 0));
}

/* Is a value of type `t` one that owns no memory and runs a `drop` block
 * when another takes its place: an object of numbers with such a block, and
 * an object, an optional, a tuple or an array of fixed size that holds one?
 * Nothing is freed, so owns_memory() says no. The value in them is ended
 * all the same: the program stops where the round of a `for` loop keeps a
 * copy of the element's bytes (iron_lent_guard_round, #2382) and where a
 * call was lent the value (iron_lent_guard_object, #2390), and the rules
 * for that variable (#2392) and for operands (#2581) ask this as well. */
static bool drops_alone(const Iron_Type *t) {
    /* (A type that did not resolve has its own error.) */
    return t && !owns_memory(t, 0) && !builder_part(t, 0) && ends_with_block(t);
}

/* ── Places ──────────────────────────────────────────────────────────────── */

static bool is_global_decl(const Iron_Node *d) {
    return d && ((d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global) ||
                 (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global));
}

/* The built-in table a receiver's methods are in, or -1. */
static int builtin_recv(const Iron_Type *t) {
    t = referred(t);
    if (!t) return -1;
    if (t->kind == IRON_TYPE_ARRAY) return IRON_BORROW_BUILTIN_LIST;
    if (t->kind == IRON_TYPE_STRING) return IRON_BORROW_BUILTIN_STRING;
    if (t->kind == IRON_TYPE_VIEW) return IRON_BORROW_BUILTIN_VIEW;
    if (named(t, "Map")) return IRON_BORROW_BUILTIN_MAP;
    if (named(t, "Set")) return IRON_BORROW_BUILTIN_SET;
    if (named(t, "StringBuilder")) return IRON_BORROW_BUILTIN_STRING_BUILDER;
    return -1;
}

/* `xs.get(i)`, `xs.get_unchecked(i)`, `m.get(k)`: the element where it is. */
static bool is_getter(const Iron_BorrowSummaries *table, const Iron_Node *e) {
    if (e->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    if (!mc->object || !mc->method || iron_borrow_callee_of(table, e)) return false;
    int recv = builtin_recv(expr_type(mc->object));
    if (recv == IRON_BORROW_BUILTIN_LIST)
        return strcmp(mc->method, "get") == 0 || strcmp(mc->method, "get_unchecked") == 0;
    return recv == IRON_BORROW_BUILTIN_MAP && strcmp(mc->method, "get") == 0;
}

/* The place goes on for `more` steps, which are not kept. */
static void path_goes_on(Path *p, int more) {
    if (!p->cut) p->cut_from = p->type;
    if (!p->cut || p->past > 0) p->past += more;
    p->cut = true;
}

/* How many steps `p` may have once the `more` steps that a callee names are
 * under it. A path that a function writes is kept whole (STEPS). One that
 * grows through calls of functions that call themselves on a part of what
 * they were given has no end when a value of the type it starts at can hold
 * another of its own type, and each part of its own type multiplies the
 * paths: such a path is cut earlier (#1738). */
static int steps_grown(const Path *p, int more) {
    if (p->depth + more <= IRON_OPERAND_GROWN) return STEPS;
    const Iron_Type *from = p->depth > 0 ? p->types[0] : p->type;
    return iron_borrow_type_holds_itself(from) ? IRON_OPERAND_GROWN : STEPS;
}

/* One step further, from a place of type `p->type`. */
static void extend(Path *p, const char *step, bool element, const Iron_Type *to) {
    const Iron_Type *from = p->type;
    const Iron_Type *in = strip_null(from);
    if (p->depth >= STEPS) {
        path_goes_on(p, 1);
        p->type = NULL;
        return;
    }
    p->types[p->depth] = from;
    if (is_handle(from)) {
        p->handle = p->depth;
        if (p->alias < 0) p->alias = p->depth;
        p->indirect = true;
        p->pointee = referred(from);
        p->unstable = p->depth;
    } else if (from && from->kind == IRON_TYPE_NULLABLE) {
        p->unstable = p->depth;
    }
    if (element && in) {
        const Iron_Type *c = referred(in);
        bool fixed = c && c->kind == IRON_TYPE_ARRAY && c->array.size >= 0 && !c->array.is_bounded;
        if (!fixed) p->unstable = p->depth;
    }
    p->steps[p->depth++] = element ? NULL : step;
    p->type = to;
}

/* The place `e` names; false when it names none (a call's result, a
 * literal, a type). `shared`: the locals that are references. */
static _Thread_local bool g_site_read;

/* Whether `origin`, what a view of type `t` was followed to, is a view
 * parameter with the same elements (iron_borrow_view_origin stops at
 * one: its list is the caller's). */
static bool view_parameter(const Iron_Node *origin, const Iron_Type *t) {
    if (!origin || origin->kind != IRON_NODE_IDENT || !t || t->kind != IRON_TYPE_VIEW) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)origin)->resolved_sym;
    const Iron_Type *ot = referred(((const Iron_ExprNode *)origin)->resolved_type);
    return sym && sym->decl_node && sym->decl_node->kind == IRON_NODE_PARAM && ot &&
           ot->kind == IRON_TYPE_VIEW && iron_type_equals(t->view.elem, ot->view.elem);
}

/* What a callee writes through a view parameter it writes in the list the
 * argument is a view of (#2426): that list, when the view has one to name
 * it by; the argument itself otherwise. */
static const Iron_Node *view_argument(const Iron_Node *arg) {
    const Iron_Type *t = arg && is_expression(arg)
        ? referred(((const Iron_ExprNode *)arg)->resolved_type) : NULL;
    if (!t || t->kind != IRON_TYPE_VIEW) return arg;
    const Iron_Node *origin = g_site_read ? iron_borrow_view_origin_read(arg)
                                          : iron_borrow_view_origin(arg);
    const Iron_Type *lt = origin && is_expression(origin)
        ? referred(((const Iron_ExprNode *)origin)->resolved_type) : NULL;
    if (lt && lt->kind == IRON_TYPE_ARRAY && lt->array.elem &&
        iron_type_equals(t->view.elem, lt->array.elem))
        return origin;
    /* A slice of a view parameter, or a `val` bound to one, is a view of
     * the list the parameter is a view of: named by the parameter, as the
     * parameter itself is. */
    if (view_parameter(origin, t)) return origin;
    return arg;
}

/* Set while a call is read once for each view a name in it may be
 * (iron_borrow_read_site): path_of() then names an element of a view that
 * has no one list by the list of the reading. */

static bool path_of(const Operands *c, const Iron_BorrowSummaries *table, const Iron_Node *e,
                    Path *p);
static bool given_pick_place(const Iron_Node *e, Path *p);

/* The place the argument `arg` of a call stands for where the callee names
 * a place under its parameter (a place it lends, lend_hold): the argument
 * itself, and for a view what it is a view of. False when nothing else can
 * reach it: a value of its own, a view of a temporary. `*under`: the view
 * is of something stored somewhere under the place (the result of a
 * function that was given it, #2547), and the place is cut there. */
static bool argument_place(const Operands *c, const Iron_BorrowSummaries *table,
                           const Iron_Node *arg, Path *p, bool *under) {
    *under = false;
    const Iron_Type *t = arg && is_expression(arg)
        ? referred(((const Iron_ExprNode *)arg)->resolved_type) : NULL;
    if (!t || t->kind != IRON_TYPE_VIEW) return path_of(c, table, arg, p);
    const Iron_Node *origin = g_site_read ? iron_borrow_view_origin_read(arg)
                                          : iron_borrow_view_origin(arg);
    if (!origin) return false;
    const Iron_Type *lt = is_expression(origin)
        ? referred(((const Iron_ExprNode *)origin)->resolved_type) : NULL;
    if (!path_of(c, table, origin, p)) return false;
    if ((lt && lt->kind == IRON_TYPE_ARRAY && lt->array.elem &&
         iron_type_equals(t->view.elem, lt->array.elem)) ||
        view_parameter(origin, t))
        return true;
    *under = true;
    p->cut = true;
    return true;
}

/* The type a step takes a value of type `from` to: an element, or the
 * field `step`. NULL when not known. */
static const Iron_Type *step_type(const Iron_Type *from, const char *step) {
    from = referred(from);
    if (!from) return NULL;
    if (!step) return from->kind == IRON_TYPE_ARRAY ? from->array.elem : NULL;
    if (from->kind != IRON_TYPE_OBJECT || !from->object.decl) return NULL;
    const Iron_ObjectDecl *od = from->object.decl;
    if (od->generic_param_count > 0) return NULL;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->kind == IRON_NODE_FIELD && f->name && strcmp(f->name, step) == 0)
            return f->resolved_type ? f->resolved_type : f->field_type_cached;
    }
    return NULL;
}

/* The name `e` of a view parameter of a lambda, read as a view a callee
 * gives it (iron_borrow_view_given_read): the place that view is of, as if
 * it were written here. False for any other name. */
static bool given_place(const Operands *c, const Iron_Node *e, Path *p) {
    const Iron_Type *t = referred(((const Iron_ExprNode *)e)->resolved_type);
    if (!t || t->kind != IRON_TYPE_VIEW) return false;
    const Iron_Symbol *root = NULL;
    const char *steps[STEPS];
    int depth = 0;
    bool cut = false;
    if (!iron_borrow_view_given_read(e, &root, steps, STEPS - 1, &depth, &cut) || !root ||
        !root->type)
        return false;
    memset(p, 0, sizeof(*p));
    p->handle = p->alias = p->unstable = -1;
    p->type = root->type;
    p->root = root;
    p->decl = root->decl_node;
    const Iron_Node *d = root->decl_node;
    bool param = root->sym_kind == IRON_SYM_FIELD ||
                 (d && d->kind == IRON_NODE_PARAM &&
                  (((const Iron_Param *)d)->is_var || ((const Iron_Param *)d)->is_mut_receiver));
    bool reference = param || is_global_decl(d) || (c && shared_has(c, root));
    p->indirect = param;
    if (reference) {
        p->alias = 0;
        p->pointee = referred(p->type);
    }
    for (int i = 0; i < depth; i++) {
        const Iron_Type *to = step_type(p->type, steps[i]);
        extend(p, steps[i], !steps[i], to);
        /* A step whose type is not known: somewhere under what is named. */
        if (!to) { p->cut = true; break; }
    }
    /* A place that was cut, or is deeper than an operand is read. */
    if (cut) p->cut = true;
    p->given = true;
    return true;
}

/* The variable of a `for` loop over a list, or over a view of one, is an
 * element of the list: nothing keeps it for the round. For
 * iron_borrow_kept_operands() it is that place (the rule for the variable
 * itself reports such a change apart, note_loop). */
static bool round_place(const Operands *c, const Iron_BorrowSummaries *table,
                        const Iron_Symbol *sym, const Iron_Type *type, Path *p) {
    const Iron_Node *d = sym->decl_node;
    if (!d || d->kind != IRON_NODE_FOR) return false;
    const Iron_ForStmt *fs = (const Iron_ForStmt *)d;
    const Iron_Type *t = fs->iterable && is_expression(fs->iterable)
        ? referred(((const Iron_ExprNode *)fs->iterable)->resolved_type) : NULL;
    if (fs->var_name2 || !t ||
        !(t->kind == IRON_TYPE_VIEW || (t->kind == IRON_TYPE_ARRAY && t->array.size < 0)))
        return false;
    Path of;
    bool under;
    if (!argument_place(c, table, fs->iterable, &of, &under)) return false;
    *p = of;
    extend(p, NULL, true, type);
    return true;
}

static bool path_of(const Operands *c, const Iron_BorrowSummaries *table, const Iron_Node *e,
                    Path *p) {
    if (!e) return false;
    switch ((int)e->kind) {
        case IRON_NODE_UNARY: {
            const Iron_UnaryExpr *u = (const Iron_UnaryExpr *)e;
            if (u->op != (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) return false;
            return path_of(c, table, u->operand, p);
        }
        case IRON_NODE_IDENT: {
            const Iron_Ident *id = (const Iron_Ident *)e;
            memset(p, 0, sizeof(*p));
            p->handle = p->alias = p->unstable = -1;
            p->type = id->resolved_type;
            if (id->name && strcmp(id->name, "self") == 0) {
                p->self = true;
                p->indirect = true;
                p->alias = 0;
                p->pointee = referred(p->type);
                return true;
            }
            const Iron_Symbol *sym = id->resolved_sym;
            if (!sym || (sym->sym_kind != IRON_SYM_VARIABLE && sym->sym_kind != IRON_SYM_PARAM &&
                         sym->sym_kind != IRON_SYM_FIELD))
                return false;
            /* The view parameter of a lambda, in a reading where it stands
             * for a view a callee gives it: the place that is a view of. */
            if (g_site_read && sym->sym_kind == IRON_SYM_PARAM &&
                (given_pick_place(e, p) || (c && given_place(c, e, p))))
                return true;
            if (c && c->collect && round_place(c, table, sym, id->resolved_type, p)) return true;
            p->root = sym;
            p->decl = sym->decl_node;
            const Iron_Node *d = sym->decl_node;
            bool param = sym->sym_kind == IRON_SYM_FIELD ||
                         (d && d->kind == IRON_NODE_PARAM &&
                          (((const Iron_Param *)d)->is_var || ((const Iron_Param *)d)->is_mut_receiver));
            bool reference = param || is_global_decl(d) || (c && shared_has(c, sym));
            p->indirect = param;
            if (reference) {
                p->alias = 0;
                p->pointee = referred(p->type);
            }
            return true;
        }
        case IRON_NODE_FIELD_ACCESS: {
            const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
            if (!fa->object || !fa->field || fa->target_text || fa->simd_query) return false;
            if (!path_of(c, table, fa->object, p)) return false;
            extend(p, fa->field, false, fa->resolved_type);
            return true;
        }
        case IRON_NODE_INDEX: {
            const Iron_IndexExpr *ix = (const Iron_IndexExpr *)e;
            if (!ix->object || ix->type_arg_count > 0) return false;
            const Iron_Type *ot = referred(expr_type(ix->object));
            /* A subscript of a string makes a new string. */
            if (ot && ot->kind == IRON_TYPE_STRING) return false;
            const Iron_Node *of = ix->object;
            if (ot && ot->kind == IRON_TYPE_VIEW) {
                /* An element of a view is an element of what it is a view
                 * of, named as the structural rule names it (#2734). */
                const Iron_Node *origin = g_site_read ? iron_borrow_view_origin_read(of)
                                                      : iron_borrow_view_origin(of);
                const Iron_Type *lt = origin && is_expression(origin)
                    ? referred(((const Iron_ExprNode *)origin)->resolved_type) : NULL;
                if ((lt && lt->kind == IRON_TYPE_ARRAY && lt->array.elem &&
                     iron_type_equals(ot->view.elem, lt->array.elem)) ||
                    view_parameter(origin, ot))
                    of = origin;
            }
            if (!path_of(c, table, of, p)) return false;
            extend(p, NULL, true, ix->resolved_type);
            return true;
        }
        case IRON_NODE_METHOD_CALL: {
            if (!is_getter(table, e)) break;
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            if (!path_of(c, table, mc->object, p)) return false;
            extend(p, NULL, true, mc->resolved_type);
            return true;
        }
        default:
            break;
    }
    /* A handle or a pointer that is the result of a call or of any other
     * expression: what it refers to is some value of its type. */
    if (is_expression(e) && is_handle(((const Iron_ExprNode *)e)->resolved_type)) {
        memset(p, 0, sizeof(*p));
        p->handle = p->alias = p->unstable = -1;
        p->type = ((const Iron_ExprNode *)e)->resolved_type;
        p->indirect = true;
        p->alias = 0;
        p->pointee = referred(p->type);
        return true;
    }
    return false;
}

static const char *global_name(const Iron_Node *d) {
    if (!d) return NULL;
    if (d->kind == IRON_NODE_VAR_DECL) return ((const Iron_VarDecl *)d)->name;
    if (d->kind == IRON_NODE_VAL_DECL) return ((const Iron_ValDecl *)d)->name;
    return NULL;
}

static bool step_eq(const char *a, const char *b) {
    return a == b || (a && b && strcmp(a, b) == 0);
}

/* ── What a function changes ─────────────────────────────────────────────── */

#define WRITES_MAX 64
/* Entries kept under one that covers them (Iron_OperandWrite.covered). */
#define COVERED_MAX 64
/* Entries that end a value with a `drop` block and free nothing
 * (Iron_OperandWrite.drops). They count apart: the readers they do not
 * concern keep the list they had. */
#define DROPS_MAX 32

static bool same_hidden(const Iron_OperandWrite *a, const Iron_OperandWrite *b) {
    return a->hidden == b->hidden ||
           (a->hidden && b->hidden && strcmp(a->hidden, b->hidden) == 0);
}

bool iron_borrow_operand_writes_same(const Iron_OperandWrite *a, const Iron_OperandWrite *b) {
    if (a->kind != b->kind || a->index != b->index || a->global != b->global ||
        a->depth != b->depth || a->opaque != b->opaque || a->covered != b->covered ||
        a->adds != b->adds || a->drops != b->drops || a->inside != b->inside || a->listed != b->listed || !same_hidden(a, b))
        return false;
    bool lends = a->kind == IRON_OPW_LENDS || a->kind == IRON_OPW_HELD ||
                 a->kind == IRON_OPW_GIVES || a->kind == IRON_OPW_PASSES;
    if ((a->kind == IRON_OPW_GIVES || a->kind == IRON_OPW_PASSES) && (a->slot != b->slot || a->group != b->group || a->beside != b->beside))
        return false;
    if (lends &&
        (a->base != b->base || a->base_index != b->base_index || a->by_address != b->by_address))
        return false;
    /* (The change of a held place is one record for each change:
     * during_intern.) */
    if (a->kind == IRON_OPW_HELD && (a->during != b->during || a->own != b->own)) return false;
    if ((a->kind == IRON_OPW_HANDLE || (lends && a->base == IRON_OPW_HANDLE)) &&
        !iron_type_equals(a->pointee, b->pointee))
        return false;
    for (int i = 0; i < a->depth; i++)
        if (!step_eq(a->steps[i], b->steps[i])) return false;
    for (int i = 0; i < (a->depth ? a->depth : 1); i++)
        if (a->types[i] != b->types[i] &&
            (!a->types[i] || !b->types[i] || !iron_type_equals(a->types[i], b->types[i])))
            return false;
    return true;
}

/* A place lent while a function runs is kept apart from the changes: it
 * is not covered by another entry, and it stays when the changes become
 * "anything". More than LENDS_MAX of them become one that names no place
 * and no parameter. */
#define LENDS_MAX 16

static void add_lend(Iron_OperandWrite **list, const Iron_OperandWrite *w) {
    int lends = 0, drops = 0;
    for (int i = 0; i < (int)arrlen(*list); i++) {
        const Iron_OperandWrite *o = &(*list)[i];
        if (o->kind != IRON_OPW_LENDS) continue;
        if (o->drops) drops++;
        else lends++;
        /* (Which says nothing of a part with a `drop` block.) */
        if (!w->drops && o->base == IRON_OPW_ALL && (o->index < 0 || o->index == w->index)) return;
        if (iron_borrow_operand_writes_same(o, w)) return;
    }
    /* (More than are kept: the run-time guard of the value stops them.) */
    if (w->drops) {
        if (drops < DROPS_MAX) arrput(*list, *w);
        return;
    }
    if (lends < LENDS_MAX && !(w->base == IRON_OPW_ALL && w->index < 0)) {
        arrput(*list, *w);
        return;
    }
    Iron_OperandWrite any;
    memset(&any, 0, sizeof(any));
    any.kind = IRON_OPW_LENDS;
    any.base = IRON_OPW_ALL;
    any.index = -1;
    any.cause = w->cause;
    int kept = 0;
    for (int i = 0; i < (int)arrlen(*list); i++)
        if ((*list)[i].kind != IRON_OPW_LENDS || (*list)[i].drops) (*list)[kept++] = (*list)[i];
    arrsetlen(*list, kept);
    arrput(*list, any);
}

/* The changes that IRON_OPW_HELD entries name: one record for each, kept
 * until the next program (two entries with the same change point to one
 * record, and a list that is computed again finds the one it had). */
static _Thread_local Iron_OperandWrite **g_during;   /* stb_ds, each malloc'd */

static void forget_during(void) {
    for (int i = 0; i < (int)arrlen(g_during); i++) free(g_during[i]);
    arrfree(g_during);
    g_during = NULL;
}

static const Iron_OperandWrite *during_intern(const Iron_OperandWrite *w) {
    for (int i = 0; i < (int)arrlen(g_during); i++)
        if (iron_borrow_operand_writes_same(g_during[i], w)) return g_during[i];
    Iron_OperandWrite *kept = (Iron_OperandWrite *)malloc(sizeof(*kept));
    if (!kept) return NULL;   /* NULL: any change, which says more */
    *kept = *w;
    arrput(g_during, kept);
    return kept;
}

/* A place held while a change is made (IRON_OPW_HELD) is kept apart from
 * the changes as a place lent is. More than HELD_MAX of them become one
 * that names no place and no change. */
#define HELD_MAX 24

/* The entry with its place reduced to its root: somewhere under it. */
static Iron_OperandWrite held_root(const Iron_OperandWrite *w) {
    Iron_OperandWrite r = *w;
    const Iron_Type *first = w->types[0];
    r.depth = 0;
    memset(r.steps, 0, sizeof(r.steps));
    memset(r.types, 0, sizeof(r.types));
    r.types[0] = first;
    r.opaque = true;
    r.by_address = false;
    return r;
}

/* Of a part with a `drop` block: the value is held for that alone, or the
 * change frees nothing. */
static bool held_drops(const Iron_OperandWrite *w) {
    return w->drops || (w->during && w->during->drops);
}

static bool held_covers(const Iron_OperandWrite *o, const Iron_OperandWrite *w) {
    return !held_drops(w) && !held_drops(o) && o->opaque && o->depth == 0 && o->base == w->base && o->base_index == w->base_index &&
           o->global == w->global && o->during == w->during && o->own == w->own &&
           (o->base != IRON_OPW_HANDLE || iron_type_equals(o->pointee, w->pointee));
}

static void add_held(Iron_OperandWrite **list, const Iron_OperandWrite *w) {
    int held = 0, drops = 0;
    for (int i = 0; i < (int)arrlen(*list); i++) {
        const Iron_OperandWrite *o = &(*list)[i];
        if (o->kind != IRON_OPW_HELD) continue;
        if (held_drops(o)) drops++;
        else held++;
        if (o->base == IRON_OPW_ALL && !o->during) return;
        if (iron_borrow_operand_writes_same(o, w)) return;
        /* Under a root that stands for all of its places already. */
        if (w->base != IRON_OPW_ALL && held_covers(o, w)) return;
    }
    /* (As for a place that is lent, add_lend.) */
    if (held_drops(w)) {
        if (drops < DROPS_MAX) arrput(*list, *w);
        return;
    }
    if (held < HELD_MAX && !(w->base == IRON_OPW_ALL && !w->during)) {
        arrput(*list, *w);
        return;
    }
    /* Too many: first each place by its root alone (the list it lies in
     * stays named, and the change), which is what most of them share. */
    if (!(w->base == IRON_OPW_ALL && !w->during)) {
        Iron_OperandWrite *roots = NULL;
        for (int i = 0; i <= (int)arrlen(*list); i++) {
            const Iron_OperandWrite *o = i < (int)arrlen(*list) ? &(*list)[i] : w;
            if (o->kind != IRON_OPW_HELD || held_drops(o)) continue;
            Iron_OperandWrite r = o->base == IRON_OPW_ALL ? *o : held_root(o);
            bool have = false;
            for (int k = 0; !have && k < (int)arrlen(roots); k++)
                have = iron_borrow_operand_writes_same(&roots[k], &r);
            if (!have) arrput(roots, r);
        }
        if ((int)arrlen(roots) < HELD_MAX) {
            int kept = 0;
            for (int i = 0; i < (int)arrlen(*list); i++)
                if ((*list)[i].kind != IRON_OPW_HELD) (*list)[kept++] = (*list)[i];
            arrsetlen(*list, kept);
            for (int k = 0; k < (int)arrlen(roots); k++) arrput(*list, roots[k]);
            arrfree(roots);
            return;
        }
        arrfree(roots);
    }
    Iron_OperandWrite any;
    memset(&any, 0, sizeof(any));
    any.kind = IRON_OPW_HELD;
    any.base = IRON_OPW_ALL;
    any.own = true;
    any.cause = w->cause;
    int kept = 0;
    for (int i = 0; i < (int)arrlen(*list); i++)
        if ((*list)[i].kind != IRON_OPW_HELD) (*list)[kept++] = (*list)[i];
    arrsetlen(*list, kept);
    arrput(*list, any);
}

/* A view given to a function the function was given (IRON_OPW_GIVES),
 * kept apart in the same way. */
#define GIVES_MAX 32

static void add_gives(Iron_OperandWrite **list, const Iron_OperandWrite *w) {
    int gives = 0;
    for (int i = 0; i < (int)arrlen(*list); i++) {
        const Iron_OperandWrite *o = &(*list)[i];
        if (o->kind != IRON_OPW_GIVES) continue;
        gives++;
        if (o->base == IRON_OPW_ALL && o->index < 0) return;
        if (iron_borrow_operand_writes_same(o, w)) return;
    }
    if (gives < GIVES_MAX && !(w->base == IRON_OPW_ALL && w->index < 0)) {
        arrput(*list, *w);
        return;
    }
    Iron_OperandWrite any;
    memset(&any, 0, sizeof(any));
    any.kind = IRON_OPW_GIVES;
    any.base = IRON_OPW_ALL;
    any.index = -1;
    any.slot = -1;
    any.group = -1;
    any.beside = true;
    any.cause = w->cause;
    int kept = 0;
    for (int i = 0; i < (int)arrlen(*list); i++)
        if ((*list)[i].kind != IRON_OPW_GIVES) (*list)[kept++] = (*list)[i];
    arrsetlen(*list, kept);
    arrput(*list, any);
}

/* A function given to a function the function was given (IRON_OPW_PASSES),
 * kept apart in the same way. */
#define PASSES_MAX 32

static void any_passed(Iron_OperandWrite *w, Iron_Span cause) {
    memset(w, 0, sizeof(*w));
    w->kind = IRON_OPW_PASSES;
    w->base = IRON_OPW_ALL;
    w->index = w->slot = w->group = -1;
    w->cause = cause;
}

static void add_passes(Iron_OperandWrite **list, const Iron_OperandWrite *w) {
    int passes = 0;
    for (int i = 0; i < (int)arrlen(*list); i++) {
        const Iron_OperandWrite *o = &(*list)[i];
        if (o->kind != IRON_OPW_PASSES) continue;
        passes++;
        if (o->index < 0 || iron_borrow_operand_writes_same(o, w)) return;
    }
    if (passes < PASSES_MAX && w->index >= 0) {
        arrput(*list, *w);
        return;
    }
    Iron_OperandWrite any;
    any_passed(&any, w->cause);
    int kept = 0;
    for (int i = 0; i < (int)arrlen(*list); i++)
        if ((*list)[i].kind != IRON_OPW_PASSES) (*list)[kept++] = (*list)[i];
    arrsetlen(*list, kept);
    arrput(*list, any);
}

static bool is_note(Iron_OperandWriteKind kind) {
    return kind == IRON_OPW_LENDS || kind == IRON_OPW_HELD || kind == IRON_OPW_GIVES ||
           kind == IRON_OPW_PASSES;
}

static void add_write(Iron_OperandWrite **list, const Iron_OperandWrite *w) {
    if (w->kind == IRON_OPW_LENDS) {
        add_lend(list, w);
        return;
    }
    if (w->kind == IRON_OPW_HELD) {
        add_held(list, w);
        return;
    }
    if (w->kind == IRON_OPW_GIVES) {
        add_gives(list, w);
        return;
    }
    if (w->kind == IRON_OPW_PASSES) {
        add_passes(list, w);
        return;
    }
    int changes = 0, under = 0, drops = 0, above = -1;
    bool again = false;
    for (int i = 0; i < (int)arrlen(*list); i++) {
        Iron_OperandWrite *o = &(*list)[i];
        if (is_note(o->kind)) continue;
        if (o->drops) drops++;
        else if (o->covered) under++;
        else changes++;
        /* (One read from a stub that lists what is far: the entries after
         * it are those, and they are kept as the others are.) */
        if (o->kind == IRON_OPW_ALL && (!o->listed || w->kind == IRON_OPW_ALL)) {
            if (!w->listed) o->listed = false;
            if (w->inside) o->inside = true;
            return;
        }
        if (o->kind == IRON_OPW_ALL) continue;
        /* One that covers it is there already. (An entry that frees nothing
         * answers for no other place than its own.) */
        if (o->drops && !w->drops && o->depth != w->depth) continue;
        if (o->kind == w->kind && o->index == w->index && o->global == w->global &&
            o->depth <= w->depth &&
            /* (A place that was cut is answered for as the place it is.) */
            (o->opaque || !w->opaque ||
             (w->depth >= IRON_OPERAND_GROWN && o->depth < w->depth)) &&
            (o->kind != IRON_OPW_HANDLE || iron_type_equals(o->pointee, w->pointee)) &&
            /* Two globals of a library are told apart by the name its stub
             * states, or by their type only. */
            (o->kind != IRON_OPW_GLOBAL || o->global || same_hidden(o, w)) &&
            (o->kind != IRON_OPW_GLOBAL || o->global ||
             (o->types[0] && w->types[0] && iron_type_equals(o->types[0], w->types[0])))) {
            bool prefix = true;
            for (int k = 0; prefix && k < o->depth; k++) prefix = step_eq(o->steps[k], w->steps[k]);
            if (!prefix) continue;
            if (w->inside && (o->depth == w->depth || o->opaque)) o->inside = true;
            /* The same place, added to there and now changed in a way
             * that may release what it holds: it may. */
            if (o->depth == w->depth && o->adds && !w->adds) o->adds = false;
            if (o->drops && !w->drops) o->drops = false;
            if (o->covered) {
                /* An entry that is not shown to every reader answers for
                 * no entry that is. */
                again = true;
                continue;
            }
            /* The same place, or anything under the one that is there. */
            if (o->depth == w->depth || o->opaque) return;
            /* A place in the one that is there: `xs[..]` after `xs`. The
             * entry for `xs` says the list is changed, which a loop over
             * it leaves to its run-time check, and no longer that an
             * element is replaced, which nothing stops (#2135): kept,
             * marked, for the reader that asks (callee_changes). */
            if (above < 0) above = i;
        }
    }
    /* (More than are kept: the run-time guard of the round stops them.) */
    if (w->drops && !again && drops >= DROPS_MAX) return;
    if (above >= 0 || w->covered) {
        if (again) return;
        /* Too many to keep: the entry above stands for all of them. */
        if (!w->drops && under >= COVERED_MAX && above >= 0) {
            (*list)[above].opaque = true;
            (*list)[above].adds = false;
            if (w->inside) (*list)[above].inside = true;
            return;
        }
        Iron_OperandWrite kept = *w;
        kept.covered = true;
        arrput(*list, kept);
        return;
    }
    if ((!w->drops && changes >= WRITES_MAX) || w->kind == IRON_OPW_ALL) {
        Iron_OperandWrite all;
        memset(&all, 0, sizeof(all));
        all.kind = IRON_OPW_ALL;
        all.cause = w->cause;
        /* (Too many to keep, and one of them was made inside a value.) */
        all.inside = w->inside;
        int kept = 0;
        for (int i = 0; i < (int)arrlen(*list); i++) {
            if (is_note((*list)[i].kind)) (*list)[kept++] = (*list)[i];
            else if ((*list)[i].inside) all.inside = true;
        }
        arrsetlen(*list, kept);
        arrput(*list, all);
        return;
    }
    arrput(*list, *w);
}

static uint64_t type_hash(uint64_t h, const Iron_Type *t, int depth) {
    if (!t || depth > 6) return (h ^ 0x3f) * 0x100000001b3ull;
    h = (h ^ (uint64_t)t->kind) * 0x100000001b3ull;
    const char *name = NULL;
    switch ((int)t->kind) {
        case IRON_TYPE_OBJECT:
            name = t->object.decl ? t->object.decl->name : NULL;
            h = type_hash(h, t->object.elem, depth + 1);
            h = type_hash(h, t->object.elem2, depth + 1);
            break;
        case IRON_TYPE_INTERFACE: name = t->interface.decl ? t->interface.decl->name : NULL; break;
        case IRON_TYPE_ENUM: name = t->enu.decl ? t->enu.decl->name : NULL; break;
        case IRON_TYPE_NULLABLE: h = type_hash(h, t->nullable.inner, depth + 1); break;
        case IRON_TYPE_RC: h = type_hash(h, t->rc.inner, depth + 1); break;
        case IRON_TYPE_WEAK_RC: h = type_hash(h, t->weak_rc.inner, depth + 1); break;
        case IRON_TYPE_PTR: h = type_hash(h, t->ptr.pointee, depth + 1); break;
        case IRON_TYPE_ARRAY:
            h = (h ^ (uint64_t)(uint32_t)t->array.size) * 0x100000001b3ull;
            h = type_hash(h, t->array.elem, depth + 1);
            break;
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++) h = type_hash(h, t->tuple.elem_types[i], depth + 1);
            break;
        case IRON_TYPE_GENERIC_PARAM: name = t->generic_param.name; break;
        default: break;
    }
    for (const char *s = name; s && *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
    return h;
}

static uint64_t write_hash(uint64_t h, const Iron_OperandWrite *w) {
    {
        if (w->kind == IRON_OPW_CALLS && w->global && w->global->kind == IRON_NODE_FUNC_DECL) {
            const char *nm = ((const Iron_FuncDecl *)w->global)->name;
            for (const char *c = nm; c && *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
            h = (h ^ ((uint64_t)w->global->span.line << 20)) * 0x100000001b3ull;
        }
        h = (h ^ ((uint64_t)w->kind | ((uint64_t)(uint32_t)w->index << 8) |
                  ((uint64_t)w->depth << 40) | (w->opaque ? 1ull << 56 : 0) |
                  (w->covered ? 1ull << 57 : 0) | (w->adds ? 1ull << 58 : 0) |
                  (w->inside ? 1ull << 60 : 0) | (w->drops ? 1ull << 61 : 0) |
                  (w->listed ? 1ull << 59 : 0))) * 0x100000001b3ull;
        if (is_note(w->kind))
            h = (h ^ ((uint64_t)w->base | ((uint64_t)(uint32_t)w->base_index << 8) |
                      (w->by_address ? 1ull << 40 : 0) | (w->own ? 1ull << 41 : 0) |
                      (w->during ? 1ull << 42 : 0) |
                      ((uint64_t)(uint8_t)w->slot << 44))) * 0x100000001b3ull;
        if (w->kind == IRON_OPW_PASSES && w->global) {
            /* A function or a lambda: where it is written. */
            const char *nm = w->global->kind == IRON_NODE_FUNC_DECL
                ? ((const Iron_FuncDecl *)w->global)->name : NULL;
            for (const char *c = nm; c && *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001b3ull;
            h = (h ^ (((uint64_t)w->global->span.line << 32) | w->global->span.col)) * 0x100000001b3ull;
        }
        for (const char *s = w->hidden ? w->hidden : global_name(w->global); s && *s; s++)
            h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        h = type_hash(h, w->pointee, 0);
        for (int k = 0; k < (w->depth ? w->depth : 1); k++) h = type_hash(h, w->types[k], 0);
        for (int k = 0; k < w->depth; k++) {
            for (const char *s = w->steps[k] ? w->steps[k] : "[]"; *s; s++)
                h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
            h = (h ^ 0x2e) * 0x100000001b3ull;
        }
        if (w->cause.filename)
            for (const char *s = w->cause.filename; *s; s++) h = (h ^ (unsigned char)*s) * 0x100000001b3ull;
        h = (h ^ (((uint64_t)w->cause.line << 32) | w->cause.col)) * 0x100000001b3ull;
    }
    return h;
}

uint64_t iron_borrow_operand_writes_hash(const Iron_OperandWrite *list) {
    uint64_t h = 0x9e3779b97f4a7c15ull ^ (uint64_t)arrlen(list);
    for (int i = 0; i < (int)arrlen(list); i++) {
        h = write_hash(h, &list[i]);
        if (list[i].kind == IRON_OPW_HELD && list[i].during) h = write_hash(h, list[i].during);
    }
    return h;
}

/* A change, in the function that is being read: a place, or one of the
 * kinds that name none. */
typedef struct {
    Iron_OperandWriteKind kind;     /* PARAM: `path` is the place; else as the write */
    Path                  path;
    Iron_Span             cause;    /* where, in the callee that does it (line 0: here) */
    const Iron_Node      *callee;   /* the function a call of which brings it, or NULL */
    const Iron_Node      *at;       /* the node in this function */
    const Iron_Node      *through;  /* the receiver or argument the callee reaches it through */
    /* UNKNOWN: the function value that is run, when it is a binding (its
     * declaration), and whether it is a lambda or a function named at
     * this call, whose changes are listed apart. */
    const Iron_Node      *fn_decl;
    /* The expression it is read from, or the call of a field that holds it
     * (`k.run()`); NULL: not known (function_origins, #2148). */
    const Iron_Node      *fn;
    bool                  arg_known;
    /* IRON_OPW_UNKNOWN: a function given by name runs one of its own
     * parameters, which whoever calls it fills. Every reader takes that
     * for a function value it knows nothing of; the view rule reads what
     * is given at the call that fills it (unknown_sink, #2376). */
    bool                  filled_by_caller;
    /* PARAM: the place is given to a function value, which may replace it
     * whatever the parameter it is given from. */
    bool                  given;
    /* Read from one implementation of an interface method, for the element
     * of a `for` loop (callee_changes): the list of the signature, which
     * every other client reads, starts with what its summary says, a
     * global as a whole, and that hides which part of it is changed. */
    bool                  impl;
    /* ALL, of a function of a library stub: what it changes far from what
     * the call gives it is listed beside it (Iron_OperandWrite.listed). */
    bool                  listed;
} Change;

/* Set while the changes of one implementation are read that way. */
static _Thread_local bool g_impl_walk;

typedef void (*ChangeSink)(void *ctx, const Change *ch);

static bool has_view_param(const Iron_Node *decl);

static void decl_params(const Iron_Node *decl, Iron_Node ***params, int *count, int *recv) {
    *recv = 0;
    *params = NULL;
    *count = 0;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        *params = ((const Iron_FuncDecl *)decl)->params;
        *count = ((const Iron_FuncDecl *)decl)->param_count;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        *params = ((const Iron_MethodDecl *)decl)->params;
        *count = ((const Iron_MethodDecl *)decl)->param_count;
        *recv = iron_method_recv_count((const Iron_MethodDecl *)decl);
    } else if (decl->kind == IRON_NODE_LAMBDA) {
        /* A lambda read as a function of its own (lambda_list). */
        *params = ((const Iron_LambdaExpr *)decl)->params;
        *count = ((const Iron_LambdaExpr *)decl)->param_count;
    }
}

static void call_parts(const Iron_Node *call, const Iron_Node **receiver, Iron_Node ***args,
                       int *argc) {
    *receiver = NULL;
    *args = NULL;
    *argc = 0;
    if (call->kind == IRON_NODE_CALL) {
        *args = ((const Iron_CallExpr *)call)->args;
        *argc = ((const Iron_CallExpr *)call)->arg_count;
    } else if (call->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)call;
        *args = mc->args;
        *argc = mc->arg_count;
        *receiver = mc->object;
        /* `T.make(...)`: the type is no receiver. */
        if (mc->object && mc->object->kind == IRON_NODE_IDENT) {
            const Iron_Symbol *sym = ((const Iron_Ident *)mc->object)->resolved_sym;
            if (sym && sym->sym_kind != IRON_SYM_VARIABLE && sym->sym_kind != IRON_SYM_PARAM &&
                sym->sym_kind != IRON_SYM_FIELD)
                *receiver = NULL;
        }
    } else if (call->kind == IRON_NODE_CONSTRUCT) {
        *args = ((const Iron_ConstructExpr *)call)->args;
        *argc = ((const Iron_ConstructExpr *)call)->arg_count;
    }
}

static const Iron_Node *function_named(const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    const Iron_Node *d = sym && sym->sym_kind == IRON_SYM_FUNCTION ? sym->decl_node : NULL;
    return d && d->kind == IRON_NODE_FUNC_DECL ? d : NULL;
}

static bool is_func_type(const Iron_Type *t) {
    t = strip_null(t);
    return t && t->kind == IRON_TYPE_FUNC;
}

static void emit_kind(ChangeSink sink, void *ctx, Iron_OperandWriteKind kind, const Iron_Node *at,
                      const Iron_Node *callee, Iron_Span cause) {
    Change ch;
    memset(&ch, 0, sizeof(ch));
    ch.kind = kind;
    ch.at = at;
    ch.callee = callee;
    ch.cause = cause;
    ch.impl = g_impl_walk;
    sink(ctx, &ch);
}

/* A function value is run: `fn` is the expression that names it, or NULL. */
static void emit_unknown(ChangeSink sink, void *ctx, const Iron_Node *at, const Iron_Node *callee,
                         Iron_Span cause, const Iron_Node *fn) {
    Change ch;
    memset(&ch, 0, sizeof(ch));
    ch.kind = IRON_OPW_UNKNOWN;
    ch.at = at;
    ch.callee = callee;
    ch.cause = cause;
    ch.impl = g_impl_walk;
    ch.fn = fn;
    if (fn && (fn->kind == IRON_NODE_LAMBDA || function_named(fn))) ch.arg_known = true;
    else if (fn && fn->kind == IRON_NODE_IDENT && ((const Iron_Ident *)fn)->resolved_sym)
        ch.fn_decl = ((const Iron_Ident *)fn)->resolved_sym->decl_node;
    sink(ctx, &ch);
}

static void view_sink(void *ctx, const Change *ch);
static void late_sink(void *ctx, const Change *ch);
static void write_sink(void *ctx, const Change *ch);
static void later_sink(void *ctx, const Change *ch);
static void held_meet(void *ctx, const Change *ch);

/* Is this reader one that compares a change with what an operation or a
 * callee was lent? */
static bool lent_reader(ChangeSink sink) { return sink == later_sink || sink == held_meet; }

/* Does this reader mind a value that is replaced, frees no memory and runs
 * its `drop` block (Path.drops)? The variable of a `for` loop is held to
 * it (note_loop), a value that is lent is (other_kind_lent), and the
 * lists of the functions keep it for those. */
static bool minds_drops(ChangeSink sink) {
    return sink == view_sink || sink == late_sink || sink == write_sink || lent_reader(sink);
}

static void emit_through(ChangeSink sink, void *ctx, const Path *p, const Iron_Node *at,
                         const Iron_Node *callee, Iron_Span cause, const Iron_Node *through) {
    if (p->drops && !minds_drops(sink)) return;
    Change ch;
    memset(&ch, 0, sizeof(ch));
    ch.kind = IRON_OPW_PARAM;
    ch.path = *p;
    ch.at = at;
    ch.callee = callee;
    ch.cause = cause;
    ch.through = through;
    ch.impl = g_impl_walk;
    sink(ctx, &ch);
}

static void emit_place(ChangeSink sink, void *ctx, const Path *p, const Iron_Node *at,
                       const Iron_Node *callee, Iron_Span cause) {
    if (p->drops && !minds_drops(sink)) return;
    Change ch;
    memset(&ch, 0, sizeof(ch));
    ch.kind = IRON_OPW_PARAM;
    ch.path = *p;
    ch.at = at;
    ch.callee = callee;
    ch.cause = cause;
    sink(ctx, &ch);
}

static const Iron_Node *held_lambda(const Iron_Node *x);
static const Iron_Node *val_lambda(const Iron_Node *e);
static const Iron_Node *val_function(const Iron_Node *e);
static void lambda_changes(const Operands *c, const Iron_BorrowSummaries *table,
                           const Iron_Node *lambda, ChangeSink sink, void *ctx);
static bool is_stub_function(const Iron_Node *decl);
static bool has_function_param(const Iron_Node *decl);
static void write_sink(void *ctx, const Change *ch);

/* A function whose changes are known from its summary alone: no body to
 * read (`extern`, a runtime function of the standard library). Not the
 * signature of an interface method, whose list is what its implementations
 * do, nor a function of a library stub, whose list its library wrote. */
static bool summary_only(const Iron_Node *callee) {
    if (!callee) return false;
    /* (The test that reads the name of the file last: most callees have a
     * body.) */
    bool bodiless = iron_borrow_decl_is_foreign(callee);
    if (!bodiless && callee->kind == IRON_NODE_FUNC_DECL) bodiless = !((const Iron_FuncDecl *)callee)->body;
    if (!bodiless && callee->kind == IRON_NODE_METHOD_DECL)
        bodiless = !((const Iron_MethodDecl *)callee)->body;
    return bodiless && !iron_borrow_operand_is_signature(callee) && !is_stub_function(callee);
}

/* Set while a body is read for the places it lends while one of its
 * parameters runs (lend_visit): a call of a lambda a `val` holds is then
 * followed without a function being checked. */
static _Thread_local bool g_lend_walk;
/* Set while the changes of a statement are read for the views of a `match`
 * (view_changes): that rule reports a change it is sure of and leaves the
 * others to the pin of the generated code, and a lambda kept in a `val`
 * that a callee may run is not one it is sure of. */
static _Thread_local bool g_view_walk;
/* Set with it when the node is in the body of a `for` loop whose variable
 * is followed, or a task has such a variable: only then are the
 * implementations behind an interface signature read one by one. */
static _Thread_local bool g_loop_walk;
/* Set while they are read for the arms of a type match on a place that was
 * lent its value (place_changes): a change made inside a value is then read
 * from an entry that another one covers as well. */
/* Set while the rule of #2411 reads what a node changes: what is done to a
 * part of a value is asked apart from what is done to the value. */
static _Thread_local bool g_pin_walk;
static _Thread_local bool g_place_walk;
/* Set while a node is asked whether it runs a function value of an origin
 * the code does not show (iron_borrow_operand_runs_unknown): the blocks
 * that may run where the node is written are asked apart, by a reader that
 * knows which expressions only look into a value. */
static _Thread_local bool g_no_blocks;

/* The changes of `callee`, as the call `call` makes them here. `only_far`:
 * the callee's parameters are not this call's arguments (a function given
 * by name, which someone else calls). */
static void write_changes(const Operands *c, const Iron_BorrowSummaries *table,
                          const Iron_Node *call, const Iron_Node *callee,
                          const Iron_OperandWrite *ws, int n, bool only_far, ChangeSink sink,
                          void *ctx);

static void callee_changes(const Operands *c, const Iron_BorrowSummaries *table,
                           const Iron_Node *call, const Iron_Node *callee, bool only_far,
                           ChangeSink sink, void *ctx) {
    const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(callee);
    Iron_Node **params, **args;
    int count, recv, argc;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv);
    call_parts(call, &receiver, &args, &argc);
    /* For the element of a `for` loop: each implementation's own list, as
     * a call of that method would bring it (Change.impl). */
    if (g_loop_walk && c && !g_impl_walk && iron_borrow_operand_is_signature(callee)) {
        const Iron_Node **impls = NULL;
        iron_borrow_operand_implementations(table, callee, &impls);
        g_impl_walk = true;
        for (int i = 0; i < (int)arrlen(impls); i++)
            if (impls[i] != callee) callee_changes(c, table, call, impls[i], only_far, sink, ctx);
        g_impl_walk = false;
        arrfree(impls);
    }
    /* A call through an interface: the list below is what the methods of
     * this program do. That the method is called is kept for a program
     * that has others (a consumer of this one's stub), when a stub is
     * being written. */
    if (g_far_markers && iron_borrow_operand_is_signature(callee)) {
        Change ch;
        memset(&ch, 0, sizeof(ch));
        ch.kind = IRON_OPW_CALLS;
        ch.at = call;
        ch.callee = callee;
        ch.path.decl = callee;
        sink(ctx, &ch);
    }
    write_changes(c, table, call, callee, ws, (int)arrlen(ws), only_far, sink, ctx);
}

/* The entries `ws[0..n)` of the list of `callee`, as the call `call` makes
 * them here. */
static void write_changes(const Operands *c, const Iron_BorrowSummaries *table,
                          const Iron_Node *call, const Iron_Node *callee,
                          const Iron_OperandWrite *ws, int n, bool only_far, ChangeSink sink,
                          void *ctx) {
    Iron_Node **params, **args;
    int count, recv, argc;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv);
    call_parts(call, &receiver, &args, &argc);
    for (int i = 0; i < n; i++) {
        const Iron_OperandWrite *w = &ws[i];
        Path p;
        const Iron_Node *through = NULL;
        /* An entry that an earlier one covers: for the list of the
         * function that makes this call, which keeps it as it is, and for
         * the variable of a `for` loop (view_sink). What was lent is shown
         * it for the sake of a part with a `drop` block: a list that is
         * added to ends none, and answers for no element that is replaced
         * (other_kind_lent). */
        if (w->covered && !g_loop_walk && !g_pin_walk && !(g_place_walk && w->inside) && sink != write_sink &&
            !lent_reader(sink))
            continue;
        memset(&p, 0, sizeof(p));
        p.handle = p.alias = p.unstable = -1;
        switch (w->kind) {
            case IRON_OPW_UNKNOWN:
                /* The callee runs one of its parameters: the argument. */
                if (!only_far && w->index >= recv && w->index < count && count - recv == argc) {
                    const Iron_Node *fn = args[w->index - recv];
                    const Iron_Type *ft = fn && fn->kind != IRON_NODE_LAMBDA && is_expression(fn)
                                              ? ((const Iron_ExprNode *)fn)->resolved_type : NULL;
                    /* Not a function: nothing is run. */
                    if (ft && !is_func_type(ft)) continue;
                    emit_unknown(sink, ctx, call, callee, w->cause, fn);
                    /* A lambda kept in a `val` is that lambda: what its
                     * body does is known as well (#1534). For the list of
                     * a function its body was read where it is written. */
                    const Iron_Node *kept = fn ? val_lambda(fn) : NULL;
                    if (kept && (c || g_lend_walk) && !g_view_walk) lambda_changes(c, table, kept, sink, ctx);
                    /* So is a function a `val` names. */
                    const Iron_Node *named = fn && !g_view_walk && !function_named(fn) ? val_function(fn) : NULL;
                    if (named) callee_changes(c, table, call, named, true, sink, ctx);
                } else if (only_far && w->index >= recv && w->index < count) {
                    Change ch;
                    memset(&ch, 0, sizeof(ch));
                    ch.kind = IRON_OPW_UNKNOWN;
                    ch.at = call;
                    ch.callee = callee;
                    ch.cause = w->cause;
                    ch.impl = g_impl_walk;
                    ch.filled_by_caller = true;
                    sink(ctx, &ch);
                } else
                    emit_unknown(sink, ctx, call, callee, w->cause, NULL);
                continue;
            case IRON_OPW_LENDS: case IRON_OPW_HELD: case IRON_OPW_GIVES: case IRON_OPW_PASSES:
                /* No change: read where the call is given a function
                 * (check_lends), and where it gives a view (check_held). */
                continue;
            case IRON_OPW_ALL: {
                Change ch;
                memset(&ch, 0, sizeof(ch));
                ch.kind = IRON_OPW_ALL;
                ch.at = call;
                ch.callee = callee;
                ch.cause = w->cause;
                ch.impl = g_impl_walk;
                ch.listed = w->listed;
                ch.path.inside = w->inside;
                sink(ctx, &ch);
                continue;
            }
            case IRON_OPW_GLOBALS: case IRON_OPW_BLOCKS:
                emit_kind(sink, ctx, w->kind, call, callee, w->cause);
                continue;
            case IRON_OPW_CALLS: {
                Change ch;
                memset(&ch, 0, sizeof(ch));
                ch.kind = IRON_OPW_CALLS;
                ch.at = call;
                ch.callee = callee;
                ch.cause = w->cause;
                ch.path.decl = w->global;
                sink(ctx, &ch);
                continue;
            }
            case IRON_OPW_GLOBAL:
                p.decl = w->global;
                p.far_global = !w->global;
                p.alias = 0;
                p.type = w->types[0];
                break;
            case IRON_OPW_HANDLE:
                p.handle = p.alias = 0;
                p.indirect = true;
                p.pointee = w->pointee;
                p.type = w->types[0];
                break;
            case IRON_OPW_SELF: case IRON_OPW_PARAM: {
                if (only_far) continue;
                const Iron_Node *arg = NULL;
                if (w->kind == IRON_OPW_SELF) arg = receiver;
                else if (w->index - recv >= 0 && w->index - recv < argc && count - recv == argc)
                    arg = args[w->index - recv];
                else {
                    /* The arguments cannot be told apart, or the index names
                     * none of them: any of them. */
                    for (int k = 0; k < argc; k++)
                        if (path_of(c, table, view_argument(args[k]), &p)) {
                            p.covered = w->covered;
                            p.adds = w->adds && w->depth == 0;
                            p.inside = w->inside;
                            p.drops = w->drops;
                            emit_through(sink, ctx, &p, call, callee, w->cause, args[k]);
                        }
                    continue;
                }
                if (!arg || !path_of(c, table, view_argument(arg), &p)) continue;
                through = arg;
                break;
            }
        }
        int limit = steps_grown(&p, w->depth);
        for (int k = 0; k < w->depth; k++) {
            const char *step = w->steps[k];
            /* The types below the argument are the callee's to know: only
             * the first step can cross the handle the argument is. */
            const Iron_Type *from = p.type;
            if (p.depth >= limit) { path_goes_on(&p, w->depth - k); break; }
            if (k == 0 && is_handle(from)) {
                p.handle = p.depth;
                if (p.alias < 0) p.alias = p.depth;
                p.indirect = true;
                p.pointee = referred(from);
            }
            p.types[p.depth] = k == 0 && from ? from : w->types[k];
            p.steps[p.depth++] = step;
            p.type = NULL;
        }
        if (w->depth > 0) p.type = NULL;
        p.opaque = w->opaque || (w->depth == 0 && summary_only(callee));
        p.covered = w->covered;
        /* (A place cut short names more than the list that is added to.) */
        p.adds = w->adds && !p.cut && !p.opaque;
        p.inside = w->inside;
        p.drops = w->drops;
        emit_through(sink, ctx, &p, call, callee, w->cause, through);
    }
}

static bool unknown_method(const Iron_MethodCallExpr *mc, bool *field);
static void value_call_arguments(const Operands *c, const Iron_BorrowSummaries *table,
                                 const Iron_Node *n, Iron_Node **args, int argc, ChangeSink sink,
                                 void *ctx);

/* What the built-in method `mc` changes of its receiver. */
static void builtin_changes(const Operands *c, const Iron_BorrowSummaries *table, Iron_Node *n,
                            ChangeSink sink, void *ctx) {
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    const Iron_Type *rt = expr_type(mc->object);
    int recv = builtin_recv(rt);
    Path p;
    if (mc->moves_binding || mc->take_rejected || mc->moves_place) {
        /* `x.take()` moves the value out (#1473): the whole place is
         * written, as by an assignment, and runs no code of the program.
         * One that was rejected moves nothing. */
        if ((mc->moves_binding || mc->moves_place) && path_of(c, table, mc->object, &p))
            emit_place(sink, ctx, &p, n, NULL, (Iron_Span){0});
        return;
    }
    if (recv < 0) {
        /* A function kept in a field is run; a method of a type that is
         * not known may also change its receiver. */
        bool field = false;
        if (!unknown_method(mc, &field)) return;
        if (!field && path_of(c, table, mc->object, &p))
            emit_place(sink, ctx, &p, n, NULL, (Iron_Span){0});
        emit_unknown(sink, ctx, n, NULL, (Iron_Span){0}, field ? n : NULL);
        if (field) value_call_arguments(c, table, n, mc->args, mc->arg_count, sink, ctx);
        return;
    }
    const Iron_BorrowBuiltin *b = iron_borrow_builtin((Iron_BorrowBuiltinRecv)recv, mc->method);
    /* `free()` has no row in the table: it ends the storage. */
    bool frees = mc->method && strcmp(mc->method, "free") == 0;
    /* `reverse()` and `sort()` keep every slot of a list where it is. In a
     * fixed array or a bounded vector the elements are the slots: one
     * whose bytes include an interface value takes another value (#2124). */
    if (recv == IRON_BORROW_BUILTIN_LIST && mc->method &&
        (strcmp(mc->method, "reverse") == 0 || strcmp(mc->method, "sort") == 0)) {
        const Iron_Type *at = referred(rt);
        if (at && at->kind == IRON_TYPE_ARRAY && at->array.size >= 0 &&
            iron_type_stores_interface(at->array.elem) && path_of(c, table, mc->object, &p)) {
            extend(&p, NULL, true, NULL);
            emit_place(sink, ctx, &p, n, NULL, (Iron_Span){0});
        }
        return;
    }
    if (!frees && (!b || !b->summary)) return;
    bool restructures = frees || strstr(b->summary, "restructures(self)") != NULL;
    /* `set`, `fill`, `copy_from`: an element is replaced where it is. */
    bool stores = !frees && strstr(b->summary, ">self") != NULL;
    if (!restructures && !stores) return;
    if (!path_of(c, table, mc->object, &p)) return;
    if (!restructures) extend(&p, NULL, true, NULL);
    else if (is_handle(p.type)) {
        /* The list behind a handle: the handle itself stays. */
        extend(&p, "items", false, NULL);
    }
    /* A list that is added to releases none of its elements: what a loop
     * over a bounded vector, or over an array stored in an element of the
     * list, is held to (Iron_OperandWrite.adds). */
    p.adds = restructures && !frees && !p.cut && recv == IRON_BORROW_BUILTIN_LIST &&
             (strcmp(mc->method, "push") == 0 || strcmp(mc->method, "insert") == 0 ||
              strcmp(mc->method, "spare") == 0);
    emit_place(sink, ctx, &p, n, NULL, (Iron_Span){0});
}

/* A method call the checker has no declaration for, on a value that is
 * not a built-in collection: a function kept in a field, a method of a type
 * parameter. `*field`: the name is a field of the receiver's type. */
static bool unknown_method(const Iron_MethodCallExpr *mc, bool *field) {
    const Iron_Type *rt = expr_type(mc->object);
    const Iron_Type *t = referred(rt);
    *field = false;
    if (builtin_recv(rt) >= 0) return false;
    if (mc->intrinsic || mc->is_builtin_copy || mc->is_builtin_to_string || mc->is_builtin_len ||
        mc->is_memberwise || mc->is_task_take ||
        (mc->moves_binding || mc->take_rejected || mc->moves_place))
        return false;
    if (t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_ENUM ||
              t->kind == IRON_TYPE_TUPLE))
        return false;
    if (t && t->kind == IRON_TYPE_OBJECT && t->object.decl) {
        const Iron_ObjectDecl *od = t->object.decl;
        for (int i = 0; i < od->field_count && !*field; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            *field = f && f->kind == IRON_NODE_FIELD && f->name && mc->method &&
                     strcmp(f->name, mc->method) == 0;
        }
    }
    return true;
}

/* A call written `f(...)` with no declaration behind it. A built-in
 * function, a cast, a positional construction and a desugared container
 * constructor run no code of the program; anything else is a function
 * value. */
static bool value_call(const Iron_CallExpr *ce) {
    const Iron_Node *target = ce->callee;
    const Iron_Symbol *sym = target && target->kind == IRON_NODE_IDENT
                                 ? ((const Iron_Ident *)target)->resolved_sym : NULL;
    bool quiet = ce->desugared || ce->is_primitive_cast ||
                 (sym && (sym->sym_kind == IRON_SYM_FUNCTION || sym->sym_kind == IRON_SYM_TYPE ||
                          sym->sym_kind == IRON_SYM_ENUM || sym->sym_kind == IRON_SYM_ENUM_VARIANT)) ||
                 (target && target->kind == IRON_NODE_IDENT && !sym);
    return !quiet;
}

/* A writable view given to a function value: the function may assign
 * through it, and what it assigns is an element of the list the view is of
 * (#2426), as for a function that has a name and writes through its view
 * parameter. A view of elements that own no memory frees nothing by a
 * write. */
static void value_call_views(const Operands *c, const Iron_BorrowSummaries *table,
                             const Iron_Node *n, Iron_Node **args, int argc, ChangeSink sink,
                             void *ctx) {
    for (int i = 0; i < argc; i++) {
        Path p;
        const Iron_Type *vt = args[i] && is_expression(args[i])
            ? referred(((const Iron_ExprNode *)args[i])->resolved_type) : NULL;
        if (!vt || vt->kind != IRON_TYPE_VIEW || !vt->view.is_mut ||
            !owns_memory(vt->view.elem, 0) || !path_of(c, table, view_argument(args[i]), &p))
            continue;
        extend(&p, NULL, true, NULL);
        emit_through(sink, ctx, &p, n, NULL, (Iron_Span){0}, args[i]);
    }
}

/* Is the argument the address of a place, or a pointer? */
static bool given_by_address(const Iron_Node *arg) {
    if (arg->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)arg)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        return true;
    const Iron_Type *t = is_expression(arg)
        ? strip_null(((const Iron_ExprNode *)arg)->resolved_type) : NULL;
    return !t || t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_ERROR;
}

/* What a function value may do to the places it is given. It gets every
 * argument by value and writes none of them: a function with a `var`
 * parameter has no value (E0395, #1541), and a parameter is not assigned,
 * added to or changed by a method (E0266, E0234, E0235). What it reaches
 * behind a handle it is given, through a capture or in a global is what
 * the unknown change of the call stands for (#1540). The place an argument
 * is the address of counts as replaced, and so does an element of the list
 * a writable view is of. */
static void value_call_arguments(const Operands *c, const Iron_BorrowSummaries *table,
                                 const Iron_Node *n, Iron_Node **args, int argc, ChangeSink sink,
                                 void *ctx) {
    value_call_views(c, table, n, args, argc, sink, ctx);
    for (int i = 0; i < argc; i++) {
        Path p;
        if (!args[i] || !given_by_address(args[i]) || !path_of(c, table, args[i], &p) ||
            !owns_memory(p.type, 0))
            continue;
        Change ch;
        memset(&ch, 0, sizeof(ch));
        ch.kind = IRON_OPW_PARAM;
        ch.path = p;
        ch.at = n;
        ch.given = true;
        sink(ctx, &ch);
    }
}

/* Is `callee` a function of a library, written in Iron there, whose stub
 * lists what it holds, calls and changes (`//iron:clashes`, format 11)? Not
 * the signature of an interface method, and not a C function the library
 * declares. */
bool iron_borrow_stub_states_calls(const Iron_Node *callee) {
    if (!callee) return false;
    const char *file = callee->span.filename;
    if (!file || !iron_borrow_is_library_stub(file) || iron_borrow_stub_unreadable(file) ||
        iron_stub_borrow_version(file) < 11)
        return false;
    if (callee->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)callee)->is_extern) return false;
    return (callee->kind == IRON_NODE_FUNC_DECL || callee->kind == IRON_NODE_METHOD_DECL) &&
           !iron_borrow_operand_is_signature(callee);
}

/* ── Where a block may run ───────────────────────────────────────────────── */

/* What the map of a caller says of an expression. */
enum { BLOCK_READ = 1, BLOCK_COPIED = 2 };

/* A value that is only looked into runs no block: the object of a field
 * read or write (`r.k`, `r.k = 1`), of an index (`rs[0]`), the receiver of
 * a method that has a body (`r.get()`, which takes it by reference), a
 * function value that is called, and an argument of a function, a method
 * or an `init` that has a body (`use(r)`: a parameter is lent its
 * argument, which is neither copied at the call nor ended where the
 * callee returns), when it is a name or such a path itself. Nothing is
 * copied and nothing ends there
 * (tests/integration/borrow_accept/blocks_not_run_by_reads.iron holds the
 * compiler to that). Not the receiver or an argument of a built-in method
 * or of a function without a body: `rs.clear()` ends the elements and
 * `rs.push(r)` copies `r`. Marks what `n` only looks into. */
static void mark_read_in_place(const Iron_Node *e, Iron_BlockReads **set) {
    if (e && e->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        e = ((const Iron_UnaryExpr *)e)->operand;
    if (e && (e->kind == IRON_NODE_IDENT || e->kind == IRON_NODE_FIELD_ACCESS ||
              e->kind == IRON_NODE_INDEX))
        hmput(*set, e, BLOCK_READ);
}

static bool only_lent(const Iron_Type *t);

/* A name, an element, or a field of one: what stays where it is. A field of
 * a new object is moved out of it (`P(x).a`). */
static bool is_place(const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
    return e && (e->kind == IRON_NODE_IDENT || e->kind == IRON_NODE_INDEX);
}

/* `e` is kept by what it is written in: a name and a part of a value are
 * copied there, and any other value is moved. One that holds an interface
 * value or a `nocopy` part is never copied by its name. */
static void mark_copied(const Iron_Node *e, Iron_BlockReads **set) {
    if (!is_place(e)) return;
    const Iron_Type *t = ((const Iron_ExprNode *)e)->resolved_type;
    if (arrlen(iron_borrow_operand_blocks_of(t)) && !only_lent(t)) hmput(*set, e, BLOCK_COPIED);
}

/* The values that `n` keeps. */
static void mark_kept(const Iron_Node *n, Iron_BlockReads **set) {
    Iron_Node **kept = NULL;
    int count = 0;
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: mark_copied(((const Iron_ValDecl *)n)->init, set); return;
        case IRON_NODE_VAR_DECL: mark_copied(((const Iron_VarDecl *)n)->init, set); return;
        case IRON_NODE_ASSIGN:
            if (((const Iron_AssignStmt *)n)->op == IRON_TOK_ASSIGN)
                mark_copied(((const Iron_AssignStmt *)n)->value, set);
            return;
        case IRON_NODE_ARRAY_LIT:
            kept = ((const Iron_ArrayLit *)n)->elements;
            count = ((const Iron_ArrayLit *)n)->element_count;
            break;
        case IRON_NODE_ENUM_CONSTRUCT:
            kept = ((const Iron_EnumConstruct *)n)->args;
            count = ((const Iron_EnumConstruct *)n)->arg_count;
            break;
        case IRON_NODE_CONSTRUCT:
            /* (One with an `init` lends it what it is given, which
             * mark_read_in_place says.) */
            kept = ((const Iron_ConstructExpr *)n)->args;
            count = ((const Iron_ConstructExpr *)n)->arg_count;
            break;
        case IRON_NODE_CALL: {
            /* `P(a, b)`: an object by its fields, or with an `init`. */
            const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
            const Iron_Symbol *sym = ce->callee && ce->callee->kind == IRON_NODE_IDENT
                                         ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
            if (!sym || sym->sym_kind != IRON_SYM_TYPE) return;
            kept = ce->args;
            count = ce->arg_count;
            break;
        }
        case IRON_NODE_RETURN: {
            /* What the caller lent, `self` too, is copied; a local is moved. */
            const Iron_Node *e = ((const Iron_ReturnStmt *)n)->value;
            const Iron_Node *root = e;
            while (root && root->kind == IRON_NODE_FIELD_ACCESS) root = ((const Iron_FieldAccess *)root)->object;
            const Iron_Symbol *sym = root && root->kind == IRON_NODE_IDENT
                                         ? ((const Iron_Ident *)root)->resolved_sym : NULL;
            if (sym && sym->sym_kind == IRON_SYM_PARAM) mark_copied(e, set);
            return;
        }
        case IRON_NODE_METHOD_CALL: {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
            const Iron_Type *t = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
            if (!t || !mc->method) return;
            bool list = t->kind == IRON_TYPE_ARRAY &&
                        (strcmp(mc->method, "push") == 0 || strcmp(mc->method, "insert") == 0);
            bool map = t->kind == IRON_TYPE_OBJECT && t->object.elem2 && strcmp(mc->method, "put") == 0;
            if (!list && !map) return;
            kept = mc->args;
            count = mc->arg_count;
            break;
        }
        default: return;
    }
    for (int i = 0; i < count; i++) mark_copied(kept[i], set);
}

void iron_borrow_blocks_note(const Iron_BorrowSummaries *table, const Iron_Node *n,
                             Iron_BlockReads **set) {
    if (g_blocks) mark_kept(n, set);
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        mark_read_in_place(((const Iron_FieldAccess *)n)->object, set);
        return;
    }
    if (n->kind == IRON_NODE_INDEX) {
        mark_read_in_place(((const Iron_IndexExpr *)n)->object, set);
        return;
    }
    /* `for q in rs` walks the list where it is: neither the list nor an
     * element is copied, and `q` is the element itself. */
    if (n->kind == IRON_NODE_FOR) {
        const Iron_ForStmt *fs = (const Iron_ForStmt *)n;
        const Iron_Type *t = fs->iterable ? ((const Iron_ExprNode *)fs->iterable)->resolved_type : NULL;
        if (!fs->is_parallel && !fs->is_comptime && t && t->kind == IRON_TYPE_ARRAY)
            mark_read_in_place(fs->iterable, set);
        return;
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return;
    if (n->kind == IRON_NODE_CALL) mark_read_in_place(((const Iron_CallExpr *)n)->callee, set);
    const Iron_Node *callee = iron_borrow_call_target(table, n);
    Iron_Node *body = !callee ? NULL
                    : callee->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)callee)->body
                    : callee->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)callee)->body
                                                            : NULL;
    /* (One of a library has its body there.) */
    if (!iron_borrow_stub_states_calls(callee) &&
        (!body || iron_borrow_decl_is_foreign(callee) || iron_borrow_operand_is_signature(callee)))
        return;
    Iron_Node **args;
    int arg_count;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &arg_count);
    mark_read_in_place(receiver, set);
    for (int i = 0; i < arg_count; i++) mark_read_in_place(args[i], set);
}

/* May the value of `n` run a block where it is written? Not a value that
 * is only looked into, and not the name of a function or of a type, which
 * is no value that is copied or ends (a function value held by a binding
 * is one: it may be a closure that holds anything). */
static bool may_run_blocks(const Iron_Node *n, Iron_BlockReads *read_in_place) {
    if (!is_expression(n)) return false;
    /* stb_ds allocates on a lookup in an empty map; the set is the caller's. */
    if (read_in_place) {
        ptrdiff_t at = hmgeti(read_in_place, n);
        if (at >= 0 && read_in_place[at].value == BLOCK_READ) return false;
    }
    if (n->kind == IRON_NODE_IDENT) {
        const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
        if (sym && (sym->sym_kind == IRON_SYM_FUNCTION || sym->sym_kind == IRON_SYM_TYPE))
            return false;
    }
    return true;
}

/* What a lambda or a task written at `n` captures; false for any other
 * node. The closure holds a copy of each value, or the cell of a `var`:
 * the copies are made where it is written and end with it. A capture it
 * only borrows is left with its owner. */
static bool captures_of(const Iron_Node *n, const Iron_CaptureEntry **caps, int *count) {
    if (n->kind == IRON_NODE_LAMBDA) {
        *caps = ((const Iron_LambdaExpr *)n)->captures;
        *count = ((const Iron_LambdaExpr *)n)->capture_count;
    } else if (n->kind == IRON_NODE_SPAWN) {
        *caps = ((const Iron_SpawnStmt *)n)->captures;
        *count = ((const Iron_SpawnStmt *)n)->capture_count;
    } else if (n->kind == IRON_NODE_FOR && ((const Iron_ForStmt *)n)->is_parallel) {
        *caps = ((const Iron_ForStmt *)n)->pfor_captures;
        *count = ((const Iron_ForStmt *)n)->pfor_capture_count;
    } else {
        return false;
    }
    if (!*caps) *count = 0;
    return true;
}

void iron_borrow_blocks_at(const Iron_Node *n, Iron_BlockReads *read_in_place,
                           const Iron_Node ***out) {
    const Iron_CaptureEntry *caps;
    int count;
    if (captures_of(n, &caps, &count)) {
        for (int i = 0; i < count; i++) {
            if (caps[i].is_borrowed) continue;
            const Iron_Node **blocks = blocks_of(caps[i].type);
            for (int k = 0; k < (int)arrlen(blocks); k++) arrput(*out, blocks[k]);
        }
        return;
    }
    if (!may_run_blocks(n, read_in_place)) return;
    const Iron_Node **blocks = blocks_of(((const Iron_ExprNode *)n)->resolved_type);
    for (int k = 0; k < (int)arrlen(blocks); k++) arrput(*out, blocks[k]);
}

bool iron_borrow_block_shown(const Iron_Node *n, const Iron_Node *block) {
    if (!is_expression(n)) return false;
    const Iron_Node **found = NULL;
    bool shown = false;
    read_blocks();
    collect_blocks(((const Iron_ExprNode *)n)->resolved_type, 0, &found, NULL);
    for (int i = 0; !shown && i < (int)arrlen(found); i++) shown = found[i] == block;
    arrfree(found);
    return shown;
}

/* Finds a use of `self` that is not another field of it by name. */
typedef struct { const char *field; const Iron_Node *plain; bool found; } SelfUse;

static bool self_use_visit(Iron_Visitor *v, Iron_Node *n) {
    SelfUse *x = (SelfUse *)v->ctx;
    if (n->kind == IRON_NODE_FIELD_ACCESS) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)n;
        if (fa->field && strcmp(fa->field, x->field) != 0) x->plain = fa->object;
    } else if (n->kind == IRON_NODE_IDENT && n != x->plain && ((const Iron_Ident *)n)->name &&
               strcmp(((const Iron_Ident *)n)->name, "self") == 0) {
        x->found = true;
    }
    return !x->found;
}

/* Does the assignment `as` give its place a first value? The value of an
 * arm of a value `match`, and in an `init` the statement of its body that
 * stores a field no statement before it names, nor hands on with `self`:
 * the object is new, and its field holds nothing yet. */
static bool first_store(const Iron_Node *decl, const Iron_AssignStmt *as) {
    if (as->match_arm_value) return true;
    if (!decl || decl->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)decl)->is_init ||
        as->target->kind != IRON_NODE_FIELD_ACCESS)
        return false;
    const Iron_FieldAccess *fa = (const Iron_FieldAccess *)as->target;
    const Iron_Node *body = ((const Iron_MethodDecl *)decl)->body;
    if (!fa->field || !fa->object || fa->object->kind != IRON_NODE_IDENT ||
        !((const Iron_Ident *)fa->object)->name ||
        strcmp(((const Iron_Ident *)fa->object)->name, "self") != 0 || !body ||
        body->kind != IRON_NODE_BLOCK)
        return false;
    SelfUse use = { fa->field, NULL, false };
    Iron_Visitor v = { &use, self_use_visit, NULL };
    const Iron_Block *b = (const Iron_Block *)body;
    for (int i = 0; i < b->stmt_count; i++) {
        if (b->stmts[i] == (const Iron_Node *)as) {
            iron_ast_walk(as->value, &v);
            return !use.found;
        }
        iron_ast_walk(b->stmts[i], &v);
        if (use.found) return false;
    }
    return false;
}

void iron_borrow_shown_blocks_at(const Iron_Node *n, Iron_BlockReads *read_in_place,
                                 const Iron_Node ***out) {
    const Iron_CaptureEntry *caps;
    int count;
    read_blocks();
    if (captures_of(n, &caps, &count)) {
        for (int i = 0; i < count; i++)
            if (!caps[i].is_borrowed && arrlen(blocks_of(caps[i].type)))
                collect_blocks(caps[i].type, BLOCKS_IMPLEMENTORS, out, NULL);
        return;
    }
    if (!may_run_blocks(n, read_in_place)) return;
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    if (arrlen(blocks_of(t))) collect_blocks(t, BLOCKS_IMPLEMENTORS, out, NULL);
}

static bool always_holds(const Iron_Type *t, const Iron_Node *block, int depth);

static bool object_always_holds(const Iron_ObjectDecl *od, const Iron_Node *block, int depth) {
    if (!od || !od->name) return false;
    ptrdiff_t at = shgeti(g_blocks, od->name);
    for (int i = 0; at >= 0 && i < (int)arrlen(g_blocks[at].value); i++)
        if (g_blocks[at].value[i] == block) return true;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *fd = (const Iron_Field *)od->fields[i];
        if (!fd || fd->kind != IRON_NODE_FIELD) continue;
        if (always_holds(fd->resolved_type ? fd->resolved_type : fd->field_type_cached, block, depth + 1))
            return true;
    }
    return false;
}

/* The same for the objects that implement the interface `name`: all of
 * them, and none that is not in view. */
static bool implementors_always_hold(const char *name, const Iron_Node *block, int depth) {
    const Iron_Program *program = iron_borrow_structural_program();
    if (!name || !program || !iron_borrow_whole_program(program)) return false;
    int total = program->decl_count + program->prelude_decl_count;
    bool any = false;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (d && is_stub_blocks(d)) return false;
        if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
        bool one = false;
        for (int k = 0; !one && od->implements_names && k < od->implements_count; k++)
            one = od->implements_names[k] && strcmp(od->implements_names[k], name) == 0;
        if (!one) continue;
        if (!object_always_holds(od, block, depth)) return false;
        any = true;
    }
    return any;
}

/* Does every value of type `t` hold one, by value, whose block is `block`?
 * Not what may be absent: an element of a list or a map, an optional, the
 * payload of a variant, one implementor of several. */
static bool always_holds(const Iron_Type *t, const Iron_Node *block, int depth) {
    if (!t || depth > 32) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (always_holds(t->tuple.elem_types[i], block, depth + 1)) return true;
            return false;
        case IRON_TYPE_ARRAY:
            return t->array.size > 0 && always_holds(t->array.elem, block, depth + 1);
        case IRON_TYPE_OBJECT: return object_always_holds(t->object.decl, block, depth);
        case IRON_TYPE_INTERFACE:
            return t->interface.decl && implementors_always_hold(t->interface.decl->name, block, depth);
        default: return false;
    }
}

/* The call of a method of a list, a map or a set that gives a copy of what
 * is in it: of all, or of one element if there is one. */
static bool copies_elements(const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = mc->object ? ((const Iron_ExprNode *)mc->object)->resolved_type : NULL;
    if (!t || !mc->method) return false;
    if (t->kind != IRON_TYPE_ARRAY && !(t->kind == IRON_TYPE_OBJECT && t->object.elem2)) return false;
    return (strcmp(mc->method, "copy") == 0 && is_place(mc->object)) || strcmp(mc->method, "get") == 0;
}

bool iron_borrow_copied_at(const Iron_Node *n, const Iron_BlockReads *set) {
    if (!is_expression(n)) return false;
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    if (n->kind == IRON_NODE_SLICE) return t && t->kind == IRON_TYPE_ARRAY;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        return copies_elements(mc) || (mc->is_builtin_copy && is_place(mc->object));
    }
    Iron_BlockReads *marks = (Iron_BlockReads *)set;   /* (a lookup may store in the map) */
    ptrdiff_t at = marks ? hmgeti(marks, n) : -1;
    return at >= 0 && marks[at].value == BLOCK_COPIED;
}

Iron_CopyTime iron_borrow_copy_time(const Iron_Node *n, const Iron_BlockReads *set,
                                    const Iron_Node *block) {
    if (block->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)block)->is_copy)
        return IRON_COPY_NOT_SHOWN;
    const Iron_CaptureEntry *caps;
    int count;
    if (n->kind != IRON_NODE_FOR && captures_of(n, &caps, &count)) {
        /* (The turns of a loop are lent what they name.) */
        Iron_CopyTime when = IRON_COPY_NOT_SHOWN;
        for (int i = 0; i < count; i++) {
            if (caps[i].is_borrowed || caps[i].is_mutable || only_lent(caps[i].type) ||
                !iron_borrow_copy_block_in(caps[i].type))
                continue;
            if (always_holds(caps[i].type, block, 0)) return IRON_COPY_HERE;
            when = IRON_COPY_MAYBE_HERE;
        }
        return when;
    }
    if (!iron_borrow_copied_at(n, set)) return IRON_COPY_NOT_SHOWN;
    const Iron_Type *t = ((const Iron_ExprNode *)n)->resolved_type;
    if (!iron_borrow_copy_block_in(t)) return IRON_COPY_NOT_SHOWN;
    if (n->kind == IRON_NODE_SLICE || (n->kind == IRON_NODE_METHOD_CALL && copies_elements((const Iron_MethodCallExpr *)n)))
        return IRON_COPY_MAYBE_HERE;
    return always_holds(t, block, 0) ? IRON_COPY_HERE : IRON_COPY_MAYBE_HERE;
}

void iron_borrow_blocks_replaced(const Iron_Node *decl, const Iron_Node *n,
                                 const Iron_Node ***out) {
    if (n->kind != IRON_NODE_ASSIGN) return;
    const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
    if (as->op != IRON_TOK_ASSIGN || !as->target || !is_expression(as->target)) return;
    const Iron_Node **blocks =
        replaced_blocks_of(((const Iron_ExprNode *)as->target)->resolved_type);
    if (arrlen(blocks) == 0 || first_store(decl, as)) return;
    for (int k = 0; k < (int)arrlen(blocks); k++) arrput(*out, blocks[k]);
}

/* ── What ends without an expression (#3130) ─────────────────────────────── */

static void add_blocks(const Iron_Node **blocks, const Iron_Node ***out) {
    for (int k = 0; k < (int)arrlen(blocks); k++) arrput(*out, blocks[k]);
}

/* Those of a copy of a value that is still where it was read: what the copy
 * owns, and behind a handle or a function value what both refer to. */
static void add_copy(const Iron_Type *t, Iron_EndBlocks *out) {
    add_blocks(owned_blocks_of(t), &out->owned);
    add_blocks(replaced_blocks_of(t), &out->late);
}

static bool is_lock_guard(const Iron_Type *t) {
    return named(t, "MutexGuard") || named(t, "RWReadGuard") || named(t, "RWWriteGuard");
}

/* Can a value of this type not be copied by naming it, and not out of a map
 * either: is it lent wherever it is read? (A list can be copied out.) */
static bool only_lent(const Iron_Type *t) {
    return iron_type_holds_interface(t) || iron_type_nocopy_part(t) || iron_type_kept_nocopy_part(t);
}

static bool never_copied_by_naming(const Iron_Type *t) {
    return iron_type_owns_list(t) || only_lent(t);
}

static const Iron_Type *type_of_expression(const Iron_Node *n) {
    return n && (is_expression(n) || n->kind == IRON_NODE_ENUM_CONSTRUCT)
               ? ((const Iron_ExprNode *)n)->resolved_type : NULL;
}

/* `xs.get(i)`, and `m.get(k)` of a map whose values cannot be copied out,
 * lend what is there: the collection, or NULL for any other node. */
static const Iron_Node *lent_by_get(const Iron_Node *n) {
    if (n->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *m = (const Iron_MethodCallExpr *)n;
    const Iron_Type *t = type_of_expression(m->object);
    if (!m->method || strcmp(m->method, "get") != 0 || !t) return NULL;
    bool lent = t->kind == IRON_TYPE_ARRAY ||
                (named(t, "Map") && t->object.elem2 && only_lent(t->object.elem2));
    return lent ? m->object : NULL;
}

/* The value `e` is a part of, where it is read: `x` of `x.f[i]`. */
static const Iron_Node *whole_of(const Iron_Node *e) {
    while (e) {
        const Iron_Node *from = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                              : e->kind == IRON_NODE_INDEX ? ((const Iron_IndexExpr *)e)->object
                                                           : lent_by_get(e);
        if (!from) break;
        e = from;
    }
    return e;
}

/* The declaration of the binding `e` is, or is a part of by value; NULL when
 * a handle, a pointer or an element of a list is on the way. */
static const Iron_Node *binding_by_value(const Iron_Node *e) {
    while (e && e->kind == IRON_NODE_FIELD_ACCESS) {
        e = ((const Iron_FieldAccess *)e)->object;
        const Iron_Type *t = type_of_expression(e);
        if (!t || (t->kind != IRON_TYPE_OBJECT && t->kind != IRON_TYPE_TUPLE)) return NULL;
    }
    return e && e->kind == IRON_NODE_IDENT ? iron_flow_ident_binding(e).decl : NULL;
}

/* Is `e` a `val`, or a part of one by value, that keeps what it holds as
 * long as it lives? Not one that `take()` may move away (a lock cannot be),
 * nor a `heap` value, which `free` ends. */
static bool held_by_val(const Iron_Node *e) {
    const Iron_Node *d = binding_by_value(e);
    if (!d || d->kind != IRON_NODE_VAL_DECL) return false;
    const Iron_ValDecl *v = (const Iron_ValDecl *)d;
    if (v->init && v->init->kind == IRON_NODE_HEAP) return false;
    const Iron_Type *t = v->declared_type ? v->declared_type : type_of_expression(v->init);
    return t && (named(t, "Mutex") || named(t, "RWLock") || !never_copied_by_naming(t));
}

/* What a lambda captured by value ends with it. The cell of a `var` does
 * not: the variable is declared around the lambda and outlives a value of
 * it that is not handed on. */
static void add_captured(const Iron_CaptureEntry *caps, int count, Iron_EndBlocks *out) {
    for (int i = 0; i < count; i++) {
        if (caps[i].is_borrowed || caps[i].is_mutable || !caps[i].type) continue;
        add_copy(caps[i].type, out);
        const Iron_Node *d = caps[i].sym ? caps[i].sym->decl_node : NULL;
        const Iron_ValDecl *v = d && d->kind == IRON_NODE_VAL_DECL ? (const Iron_ValDecl *)d : NULL;
        bool kept = v && !(v->init && v->init->kind == IRON_NODE_HEAP) &&
                    !never_copied_by_naming(caps[i].type);
        if (kept) arrsetlen(out->late, 0);
    }
}

void iron_borrow_blocks_of_local(const Iron_Node *decl, int binding, Iron_EndBlocks *out) {
    const Iron_Type *t;
    const Iron_Node *init;
    bool is_val = decl->kind == IRON_NODE_VAL_DECL;
    if (is_val) {
        const Iron_ValDecl *v = (const Iron_ValDecl *)decl;
        init = v->init;
        t = v->declared_type && v->binding_count == 0 ? v->declared_type : type_of_expression(init);
        if (v->binding_count > 0) {
            if (t && t->kind == IRON_TYPE_TUPLE && binding < t->tuple.elem_count)
                t = t->tuple.elem_types[binding];
        }
    } else if (decl->kind == IRON_NODE_VAR_DECL) {
        const Iron_VarDecl *v = (const Iron_VarDecl *)decl;
        init = v->init;
        t = v->declared_type ? v->declared_type : type_of_expression(init);
    } else {
        return;
    }
    if (!t || (init && init->kind == IRON_NODE_HEAP)) return;
    if (is_lock_guard(t)) {
        /* A guard refers to its lock, and the value ends with that. */
        const Iron_Node *lock = init && init->kind == IRON_NODE_METHOD_CALL
                                    ? ((const Iron_MethodCallExpr *)init)->object : NULL;
        const Iron_Node *whole = lock ? whole_of(lock) : NULL;
        if (is_val && lock && held_by_val(lock)) return;
        add_blocks(replaced_blocks_of(t), whole && whole->kind == IRON_NODE_IDENT ? &out->late
                                                                                  : &out->owned);
        return;
    }
    if (init && init->kind == IRON_NODE_IDENT) {
        /* A function by its name owns nothing. */
        const Iron_Symbol *sym = ((const Iron_Ident *)init)->resolved_sym;
        if (is_val && sym && sym->sym_kind == IRON_SYM_FUNCTION) return;
    }
    const Iron_CaptureEntry *caps;
    int count;
    if (is_val && init && init->kind == IRON_NODE_LAMBDA) {
        if (captures_of(init, &caps, &count)) add_captured(caps, count, out);
        return;
    }
    /* A `val` of interface type holds the object it was made with. */
    const Iron_Type *made = type_of_expression(init), *held = t;
    while (held && held->kind == IRON_TYPE_NULLABLE) held = held->nullable.inner;
    if (is_val && held && held->kind == IRON_TYPE_INTERFACE && made && made->kind == IRON_TYPE_OBJECT)
        t = made;
    const Iron_Node *whole = init ? whole_of(init) : NULL;
    if (whole && whole->kind == IRON_NODE_IDENT) {
        add_copy(t, out);
        if (is_val && held_by_val(init)) arrsetlen(out->late, 0);
        return;
    }
    add_blocks(replaced_blocks_of(t), &out->owned);
}

void iron_borrow_blocks_of_payload(const Iron_Node *subject, const Iron_Type *type,
                                   bool captured, Iron_EndBlocks *out) {
    if (!type) return;
    const Iron_Node *whole = subject ? whole_of(subject) : NULL;
    bool place = whole && whole->kind == IRON_NODE_IDENT;
    if (!never_copied_by_naming(type)) {
        add_copy(type, out);
        if (held_by_val(subject)) arrsetlen(out->late, 0);
    } else if (place) {
        /* Lent: what replaces the subject while the arm runs leaves the old
         * value to the end of the arm. A `var` of the function gives it back
         * at once, and a `val` is not replaced. */
        const Iron_Node *d = binding_by_value(subject);
        bool local = d && ((d->kind == IRON_NODE_VAL_DECL) ||
                           (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global));
        if (!local || captured) add_blocks(replaced_blocks_of(type), &out->late);
    }
}

void iron_borrow_blocks_of_round(const Iron_Node *loop, bool second, Iron_EndBlocks *out) {
    const Iron_ForStmt *fs = (const Iron_ForStmt *)loop;
    const Iron_Type *t = type_of_expression(fs->iterable);
    if (!named(t, "Map") && !named(t, "Set")) return;
    t = second ? t->object.elem2 : t->object.elem;
    if (!t) return;
    if (only_lent(t)) add_blocks(replaced_blocks_of(t), &out->late);
    else add_copy(t, out);
}

static const Iron_Node *addressed(const Iron_Node *e);

void iron_borrow_blocks_of_kept(const Iron_Node *e, const Iron_Node ***out) {
    const Iron_Type *t = type_of_expression(addressed(e));
    if (t) add_blocks(replaced_blocks_of(t), out);
}

bool iron_borrow_copy_block_in(const Iron_Type *t) {
    if (!t || t->kind == IRON_TYPE_ERROR || t->kind == IRON_TYPE_FUNC || arrlen(blocks_of(t)) == 0)
        return false;
    ptrdiff_t at = hmgeti(g_type_copies, t);
    if (at < 0) {
        /* (A handle and a function value are shared, not copied.) */
        const Iron_Node **found = NULL;
        bool open = false;
        collect_blocks(t, BLOCKS_IMPLEMENTORS | BLOCKS_OWNED, &found, &open);
        int copies = 0;
        for (int i = 0; !copies && i < (int)arrlen(found); i++)
            copies = found[i]->kind != IRON_NODE_METHOD_DECL ||
                     ((const Iron_MethodDecl *)found[i])->is_copy;
        arrfree(found);
        hmput(g_type_copies, t, copies);
        at = hmgeti(g_type_copies, t);
    }
    return g_type_copies[at].value != 0;
}

bool iron_borrow_copies_at(const Iron_Node *n) {
    const Iron_CaptureEntry *caps;
    int count;
    if (!captures_of(n, &caps, &count)) return iron_borrow_copy_block_in(type_of_expression(n));
    for (int i = 0; i < count; i++)
        if (!caps[i].is_borrowed && iron_borrow_copy_block_in(caps[i].type)) return true;
    return false;
}

/* The value of `n` is a temporary, unless a place holds it: a name and a
 * part of a value are where they are. */
static void add_temporary(const Iron_Node *n, bool copied_only, const Iron_Node ***out) {
    const Iron_CaptureEntry *caps;
    int count;
    if (n->kind == IRON_NODE_LAMBDA) {
        if (!captures_of(n, &caps, &count)) return;
        Iron_EndBlocks ends = { NULL, NULL };
        add_captured(caps, count, &ends);
        add_blocks(ends.owned, out);
        add_blocks(ends.late, out);
        arrfree(ends.owned);
        arrfree(ends.late);
        return;
    }
    if (whole_of(n) != n || n->kind == IRON_NODE_IDENT || n->kind == IRON_NODE_HEAP ||
        (n->kind == IRON_NODE_UNARY &&
         ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS))
        return;
    const Iron_Type *t = type_of_expression(n);
    if (!t || (copied_only && iron_type_nocopy_part(t))) return;
    if (is_lock_guard(t) && n->kind == IRON_NODE_METHOD_CALL &&
        held_by_val(((const Iron_MethodCallExpr *)n)->object))
        return;
    add_blocks(blocks_of(t), out);
}

void iron_borrow_blocks_of_temporary(const Iron_Node *n, const Iron_Node ***out) {
    add_temporary(n, false, out);
}

typedef struct { const Iron_Node *kept; const Iron_Node ***out; } Temporaries;

static bool temporaries_visit(Iron_Visitor *v, Iron_Node *n) {
    Temporaries *x = v->ctx;
    if (!is_expression(n) && n->kind != IRON_NODE_ENUM_CONSTRUCT) return false;
    if (n != x->kept) add_temporary(n, false, x->out);
    return n->kind != IRON_NODE_LAMBDA;   /* its body runs at a time of its own */
}

/* What an address is taken of, and the place itself for any other node. */
static const Iron_Node *addressed(const Iron_Node *e) {
    return e && e->kind == IRON_NODE_UNARY &&
                   ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS
               ? ((const Iron_UnaryExpr *)e)->operand : e;
}

/* What a `match` binds to its end for a subject that is read through a view
 * or a pointer without a name: the temporary the path starts at, found
 * through the receiver of a call that returns one, the views and pointers
 * the call is given, and for a pointer a value that owns what it can refer
 * to, a `Box` (subject_bind_sources, hir_lower.c, #3142). A path that does
 * not come to a view or a pointer adds nothing: its whole value is counted
 * already. */
static void add_match_sources(const Iron_Node *n, bool through, int depth, const Iron_Node ***out) {
    const Iron_Node *e = whole_of(addressed(n));
    const Iron_Type *t = type_of_expression(e);
    if (!t || depth > 64) return;
    bool pointer = t->kind == IRON_TYPE_PTR;
    if (!pointer && t->kind != IRON_TYPE_VIEW) {
        if (through) add_temporary(e, false, out);
        return;
    }
    if (e->kind == IRON_NODE_UNARY) {
        add_match_sources(((const Iron_UnaryExpr *)e)->operand, true, depth + 1, out);
        return;
    }
    if (e->kind != IRON_NODE_CALL && e->kind != IRON_NODE_METHOD_CALL) return;
    Iron_Node **args;
    int count;
    const Iron_Node *receiver;
    call_parts(e, &receiver, &args, &count);
    for (int i = -1; i < count; i++) {
        const Iron_Node *op = i < 0 ? receiver : args[i];
        const Iron_Type *held = type_of_expression(addressed(op));
        if (!held) continue;
        if (i < 0 || held->kind == IRON_TYPE_VIEW || held->kind == IRON_TYPE_PTR ||
            (pointer && !is_lock_guard(held) && iron_type_kept_nocopy_part(held)))
            add_match_sources(op, true, depth + 1, out);
    }
}

void iron_borrow_blocks_of_match_sources(const Iron_Node *subject, const Iron_Node ***out) {
    add_match_sources(subject, false, 0, out);
}

void iron_borrow_blocks_of_temporaries(const Iron_Node *n, Iron_Temporaries which,
                                       const Iron_Node ***out) {
    if (which == IRON_TEMPORARIES_ENTERED) {
        const Iron_Node *whole = whole_of(n);
        if (whole) add_temporary(whole, false, out);
        return;
    }
    if (which == IRON_TEMPORARIES_CALL) {
        Iron_Node **args;
        int count;
        const Iron_Node *receiver;
        call_parts(n, &receiver, &args, &count);
        for (int i = -1; i < count; i++) {
            const Iron_Node *given = addressed(i < 0 ? receiver : args[i]);
            given = given ? whole_of(given) : NULL;
            if (given) add_temporary(given, true, out);
        }
        return;
    }
    Temporaries x = { which == IRON_TEMPORARIES_KEPT ? n : NULL, out };
    Iron_Visitor v = { &x, temporaries_visit, NULL };
    iron_ast_walk((Iron_Node *)n, &v);
}

/* The lambda a `val` was declared with, when `x` names such a `val`. */
static const Iron_Node *held_lambda(const Iron_Node *x) {
    if (!x || x->kind != IRON_NODE_IDENT) return NULL;
    const Iron_Symbol *sym = ((const Iron_Ident *)x)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d || d->kind != IRON_NODE_VAL_DECL) return NULL;
    const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
    return vd->binding_count == 0 && vd->init && vd->init->kind == IRON_NODE_LAMBDA ? vd->init : NULL;
}

/* Does `x` name a global `val`? (For one that held_lambda() answers.) */
static bool global_lambda(const Iron_Node *x) {
    if (!x || x->kind != IRON_NODE_IDENT) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)x)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    return d && d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global;
}

/* The lambda a call runs when its callee is one this function wrote: a
 * `val` bound to it, or the lambda itself, called where it is written
 * (#2696). */
static const Iron_Node *called_lambda(const Iron_Node *callee) {
    return callee && callee->kind == IRON_NODE_LAMBDA ? callee : held_lambda(callee);
}

static void lambda_changes(const Operands *c, const Iron_BorrowSummaries *table,
                           const Iron_Node *lambda, ChangeSink sink, void *ctx);

/* What the lambda of a global changes, for the list of a function that
 * calls it: a part that only has a `drop` block is changed by what the
 * list names alone (#2581). One that runs itself is read once. */
static _Thread_local const Iron_Node **g_globals_read;   /* stb_ds */

static void global_lambda_changes(const Iron_BorrowSummaries *table, const Iron_Node *lambda,
                                  ChangeSink sink, void *ctx) {
    for (int i = 0; i < (int)arrlen(g_globals_read); i++)
        if (g_globals_read[i] == lambda) return;
    if (arrlen(g_globals_read) >= 5) return;   /* (More is read as "anything", lambda_changes.) */
    arrput(g_globals_read, lambda);
    lambda_changes(NULL, table, lambda, sink, ctx);
    (void)arrpop(g_globals_read);
    if (arrlen(g_globals_read) == 0) {
        arrfree(g_globals_read);
        g_globals_read = NULL;
    }
}

/* The function a `val`, a global one too, is bound to by name. */
static const Iron_Node *val_function(const Iron_Node *e) {
    for (int hop = 0; e && hop < 64 && e->kind == IRON_NODE_IDENT; hop++) {
        const Iron_Node *named = function_named(e);
        if (named) return named;
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count != 0)
            return NULL;
        e = ((const Iron_ValDecl *)d)->init;
    }
    return NULL;
}

/* The lambda a `val` is bound to, by way of other ones too (`val g = f`). */
static const Iron_Node *val_lambda(const Iron_Node *e) {
    for (int hop = 0; e && hop < 64 && e->kind == IRON_NODE_IDENT; hop++) {
        const Iron_Node *kept = held_lambda(e);
        if (kept) return kept;
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count != 0)
            return NULL;
        e = ((const Iron_ValDecl *)d)->init;
    }
    return NULL;
}

/* What is read is changed by a function a `val` names, which a call may
 * run (node_changes): in an arm, generated code keeps the payload until the
 * arm ends, as for any other function value (view_sink). */
static _Thread_local bool g_named_walk;
/* A call is read again for what it changes by a task it leaves running: the
 * lambdas written in it, which the flow has read where they are, as well. */
static _Thread_local bool g_task_walk;
/* The lambdas the view rule has read for the node it asks about. */
static _Thread_local struct LambdaRead { const Iron_Node *lambda; bool named; } *g_lambdas_read;

/* The node is read as a part of an operand that is evaluated while the
 * operands before it are in use (later_visit). */
static _Thread_local bool g_later_walk;

/* Whether the call `n`, which has no declaration behind it, may run a
 * function it is given: a function value, a function kept in a field, a
 * method of a type that is not known, a method of a list, a map or a set
 * that does not store its argument (a stage, a sort). A construction, a
 * cast and a built-in function run nothing and keep what they are given. */
static bool may_run_argument(const Iron_Node *n) {
    if (n->kind == IRON_NODE_CALL) return value_call((const Iron_CallExpr *)n);
    if (n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    bool field = false;
    if (builtin_recv(expr_type(mc->object)) < 0) return unknown_method(mc, &field);
    const char *m = mc->method ? mc->method : "";
    return strcmp(m, "push") != 0 && strcmp(m, "insert") != 0 && strcmp(m, "set") != 0 &&
           strcmp(m, "set_unchecked") != 0 && strcmp(m, "put") != 0 && strcmp(m, "get_or") != 0 &&
           strcmp(m, "add") != 0;
}

/* The changes one node makes: an assignment, a built-in method, a call. */
/* Does a function of type `t` take a function? */
static bool takes_function(const Iron_Type *t) {
    while (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    if (!t || t->kind != IRON_TYPE_FUNC) return false;
    for (int i = 0; i < t->func.param_count; i++) {
        const Iron_Type *pt = t->func.param_types[i];
        while (pt && pt->kind == IRON_TYPE_NULLABLE) pt = pt->nullable.inner;
        if (pt && pt->kind == IRON_TYPE_FUNC) return true;
    }
    return false;
}

/* Does `fn` run a function it is given for one of its parameters, or hand
 * it to something that may (its list says IRON_OPW_UNKNOWN for it)? */
static bool runs_a_parameter(const Iron_Node *fn) {
    const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(fn);
    Iron_Node **params;
    int count, recv;
    decl_params(fn, &params, &count, &recv);
    for (int i = 0; i < (int)arrlen(ws); i++)
        if (ws[i].kind == IRON_OPW_UNKNOWN && ws[i].index >= recv && ws[i].index < count)
            return true;
    return false;
}

/* Is `n` a handle, a function value, an interface value or a value of no
 * known type that is read where it is? Naming one copies nothing. */
static bool only_named(const Iron_Node *n) {
    if (n->kind != IRON_NODE_IDENT && n->kind != IRON_NODE_FIELD_ACCESS && n->kind != IRON_NODE_INDEX)
        return false;
    const Iron_Type *t = strip_null(((const Iron_ExprNode *)n)->resolved_type);
    return !t || t->kind == IRON_TYPE_FUNC || t->kind == IRON_TYPE_INTERFACE ||
           t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_ERROR;
}

static void node_changes(const Operands *c, const Iron_BorrowSummaries *table, Iron_Node *n,
                         ChangeSink sink, void *ctx) {
    /* A value that is copied, replaced or dropped runs the `copy` and
     * `drop` blocks of its type and of what it holds: what they change
     * elsewhere is a change made here. */
    if (is_expression(n) && !function_named(n) && !g_no_blocks &&
        !(c && c->collect && only_named(n))) {
        const Iron_Node **blocks = blocks_of(((const Iron_ExprNode *)n)->resolved_type);
        for (int i = 0; i < (int)arrlen(blocks); i++)
            callee_changes(c, table, n, blocks[i], true, sink, ctx);
        /* Listing what a function changes for a stub: the blocks of the
         * programs that use it are not in this list. */
        if (!c && g_far_markers && blocks_open(((const Iron_ExprNode *)n)->resolved_type))
            emit_kind(sink, ctx, IRON_OPW_BLOCKS, n, NULL, (Iron_Span){0});
    }
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        Path p;
        if (!as->target || !path_of(c, table, as->target, &p)) return;
        /* A number written into a place frees nothing. A builder that is
         * replaced gives back its buffer, which the variable of a loop
         * over what it is in may still have (builder_part). */
        if (!owns_memory(p.type, 0) && !builder_part(p.type, 0)) {
            /* It may run a `drop` block: the round of a loop over what it
             * is in may still read the value that block was run for (#2392). */
            if (!drops_alone(p.type)) return;
            p.drops = true;
        }
        emit_place(sink, ctx, &p, n, NULL, (Iron_Span){0});
        return;
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return;
    const Iron_Node *callee = iron_borrow_call_target(table, n);
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    if (!callee) {
        if (n->kind == IRON_NODE_METHOD_CALL) {
            builtin_changes(c, table, n, sink, ctx);
        } else if (n->kind == IRON_NODE_CALL) {
            const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
            const Iron_Node *target = ce->callee;
            const Iron_Node *held = called_lambda(target);
            if (held) {
                /* A lambda this function wrote: its body is read where it
                 * is written when the function's own changes are listed,
                 * and here when a call of it is a later operand. */
                if (c || g_lend_walk) lambda_changes(c, table, held, sink, ctx);
                /* The lambda of a global is written in no function, so no
                 * list of changes holds what it does: for the list of the
                 * function that calls it, the call is a function value
                 * read out of storage too, as a call of a global bound to
                 * a named function is (#2639). */
                if (held != target && global_lambda(target)) {
                    if (!c && !g_lend_walk && !g_view_walk) global_lambda_changes(table, held, sink, ctx);
                    emit_unknown(sink, ctx, n, NULL, (Iron_Span){0}, target);
                    value_call_arguments(c, table, n, args, argc, sink, ctx);
                }
                return;
            }
            if (value_call(ce)) {
                emit_unknown(sink, ctx, n, NULL, (Iron_Span){0}, target);
                value_call_arguments(c, table, n, args, argc, sink, ctx);
                /* A `val` that names a function or a lambda is that one.
                 * Any value is taken to be changed by a function that is
                 * not known, but for a part that only has a `drop` block:
                 * for that one the change must be seen (#2581). */
                const Iron_Node *named = val_function(target);
                bool was = g_named_walk;
                g_named_walk = true;
                const Iron_Node *kept = g_view_walk || g_pin_walk || c || g_lend_walk ? val_lambda(target) : NULL;
                if (named) callee_changes(c, table, n, named, false, sink, ctx);
                else if (kept) lambda_changes(c, table, kept, sink, ctx);
                g_named_walk = was;
            }
        }
    } else {
        callee_changes(c, table, n, callee, false, sink, ctx);
    }
    /* A function handed to the call may run during it. */
    const Iron_BorrowSummary *s = callee ? iron_borrow_summary_of(table, callee) : NULL;
    Iron_Node **params = NULL;
    int count = 0, recv = 0;
    if (callee) decl_params(callee, &params, &count, &recv);
    for (int i = 0; i < argc; i++) {
        const Iron_Node *a = args[i];
        if (!a) continue;
        const Iron_Node *fn = a->kind == IRON_NODE_LAMBDA ? NULL : function_named(a);
        /* A method of the runtime (`forEach`, `map`) or a callee with no
         * body runs what it is given with values no call names, the
         * elements of a list. When those are functions, a function that is
         * given runs function values of an origin the code does not show:
         * `gs.forEach(plain)` runs every function in `gs` (#2570). (A
         * lambda's body is read where it is written.) Not a function of a
         * library whose stub says what it calls a parameter with. */
        bool fills = a->kind != IRON_NODE_LAMBDA && takes_function(expr_type(a)) &&
                     (!callee || (iron_borrow_decl_is_foreign(callee) &&
                                  !iron_borrow_operand_is_signature(callee) &&
                                  !iron_borrow_stub_states_calls(callee)));
        if (fn) {
            callee_changes(c, table, n, fn, true, sink, ctx);
            if (fills && runs_a_parameter(fn))
                emit_unknown(sink, ctx, n, callee, (Iron_Span){0}, NULL);
            continue;
        }
        if (a->kind != IRON_NODE_LAMBDA && !is_func_type(expr_type(a))) continue;
        if (fills) emit_unknown(sink, ctx, n, callee, (Iron_Span){0}, NULL);
        bool calls = true;
        if (callee && count - recv == argc) {
            int slot = iron_borrow_summary_slot(s, callee, recv + i);
            calls = iron_borrow_summary_param(s, slot)->calls ||
                    iron_borrow_decl_is_foreign(callee) || g_task_walk;
        }
        if (a->kind == IRON_NODE_LAMBDA) {
            /* For the list of a function its body is read where it is
             * written. A call that is a later operand runs it while the
             * operands before it are in use, and the walk of those
             * operands does not enter a lambda: what it writes through a
             * writable view it captures is a change of the list the view
             * is of, which no other entry of the call names (#2426; a
             * local it captures is a shared local, reached by the
             * unknown change of the call). Only there: the call that is
             * given the lambda itself compares it apart (check_call). */
            if (calls && (g_view_walk ? g_task_walk : g_later_walk && (c || g_lend_walk)) &&
                (callee || may_run_argument(n)))
                lambda_changes(c, table, a, sink, ctx);
            continue;
        }
        if (!calls) continue;
        emit_unknown(sink, ctx, n, callee, (Iron_Span){0}, a);
        /* What is written at the call is taken to run, and a `val` that
         * names a lambda or a function is that one (#3019, #2581). For the
         * list of a function a lambda is read where it is written. */
        if (!callee && !may_run_argument(n)) continue;
        const Iron_Node *kept = val_lambda(a), *named = kept ? NULL : val_function(a);
        if (kept && !g_view_walk && !g_pin_walk && !(g_later_walk && (c || g_lend_walk))) continue;
        bool was = g_named_walk;
        g_named_walk = true;
        if (kept) lambda_changes(c, table, kept, sink, ctx);
        else if (named) callee_changes(c, table, n, named, true, sink, ctx);
        g_named_walk = was;
    }
}

typedef struct {
    const Operands             *c;
    const Iron_BorrowSummaries *table;
    ChangeSink                  sink;
    void                       *ctx;
    int                         depth;
} BodyWalk;

static _Thread_local int g_lambda_depth;

static bool body_visit(Iron_Visitor *v, Iron_Node *n) {
    BodyWalk *b = v->ctx;
    node_changes(b->c, b->table, n, b->sink, b->ctx);
    return true;
}

/* What running `lambda` changes: every statement of its body, and of the
 * lambdas written in it, is taken to run. */
static void lambda_changes(const Operands *c, const Iron_BorrowSummaries *table,
                           const Iron_Node *lambda, ChangeSink sink, void *ctx) {
    Iron_Node *body = ((const Iron_LambdaExpr *)lambda)->body;
    if (!body) return;
    if (g_view_walk) {
        /* One lambda does the same however often it is run, and a chain of
         * them is read to its end. */
        if (g_lambda_depth == 0) arrsetlen(g_lambdas_read, 0);
        for (int i = 0; i < (int)arrlen(g_lambdas_read); i++)
            if (g_lambdas_read[i].lambda == lambda && g_lambdas_read[i].named <= g_named_walk) return;
        struct LambdaRead x = { lambda, g_named_walk };
        arrput(g_lambdas_read, x);
    }
    if (g_lambda_depth >= (g_view_walk ? 200 : 6)) {
        /* Too deep to read: it may change anything. */
        emit_kind(sink, ctx, IRON_OPW_ALL, lambda, NULL, (Iron_Span){0});
        return;
    }
    g_lambda_depth++;
    BodyWalk b = { c, table, sink, ctx, 0 };
    Iron_Visitor v = { &b, body_visit, NULL };
    iron_ast_walk(body, &v);
    g_lambda_depth--;
}

/* ── The table's side: a change as the callers of `decl` see it ──────────── */

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node            *decl;
    Iron_OperandWrite         **found;
} WriteSink;

/* The place `p` of the body of `decl` as a caller of `decl` can name it:
 * the kind, the index, the global, the pointee and the steps of `w`. False
 * for a place no caller can reach: a local, a parameter passed by value
 * (unless `given`: handed on to a function value). */
static bool place_write(const Iron_Node *decl, const Path *p, bool given, Iron_OperandWrite *w) {
    int from = 0;
    if (p->handle >= 0 && (p->handle < p->depth || (!p->decl && !p->self))) {
        /* Behind a pointer or a handle: whose, the caller cannot tell. */
        w->kind = IRON_OPW_HANDLE;
        w->pointee = p->pointee;
        from = p->handle;
    } else if (p->self) {
        if (decl->kind != IRON_NODE_METHOD_DECL) return false;
        w->kind = IRON_OPW_SELF;
    } else if (p->root && p->root->sym_kind == IRON_SYM_FIELD) {
        w->kind = IRON_OPW_SELF;
        if (p->depth < STEPS) w->steps[w->depth++] = p->root->name;
        for (int k = 0; k < p->depth && w->depth < STEPS; k++) {
            w->types[w->depth] = p->types[k];
            w->steps[w->depth++] = p->steps[k];
        }
        return true;
    } else if (p->far_global) {
        w->kind = IRON_OPW_GLOBAL;
    } else {
        const Iron_Node *d = p->decl;
        if (!d) return false;
        if (is_global_decl(d)) {
            w->kind = IRON_OPW_GLOBAL;
            w->global = d;
        } else if (d->kind == IRON_NODE_PARAM) {
            Iron_Node **params;
            int count, recv;
            decl_params(decl, &params, &count, &recv);
            const Iron_Param *pm = (const Iron_Param *)d;
            /* A parameter passed by value is the callee's own, unless it
             * is given on to a function value: what that replaces is the
             * storage the caller still refers to. */
            /* (A view is not: what is written through a view parameter is
             * written in the list of the caller it is a view of, #2426.) */
            const Iron_Type *pt = referred(pm->resolved_type);
            bool through_view = pt && pt->kind == IRON_TYPE_VIEW && p->depth > 0;
            if (!pm->is_var && !pm->is_mut_receiver && !given && !through_view) return false;
            int at = -1;
            for (int i = 0; i < count; i++)
                if (params[i] == d) at = i;
            if (at < 0) return false;   /* of a lambda in the body */
            if (at < recv) w->kind = IRON_OPW_SELF;
            else { w->kind = IRON_OPW_PARAM; w->index = at; }
        } else {
            return false;   /* a local */
        }
    }
    for (int k = from; k < p->depth && w->depth < STEPS; k++) {
        w->types[w->depth] = p->types[k];
        w->steps[w->depth++] = p->steps[k];
    }
    if (w->depth == 0) w->types[0] = p->type;
    return true;
}

/* What the function value `fn` (Change.fn) of the body of `decl` may be
 * (borrow_origins.h). True when it can only be a parameter of `decl`: the
 * callers know what they gave for it. */
static bool function_origins(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                             const Iron_Node *fn, const Iron_Node *at, Iron_FnOrigins *out) {
    memset(out, 0, sizeof(*out));
    if (!fn || !has_function_param(decl)) return false;
    if (fn == at && fn->kind == IRON_NODE_METHOD_CALL)
        iron_borrow_field_call_origins(table, decl, (const Iron_MethodCallExpr *)fn, at, out);
    else
        iron_borrow_function_origins(table, decl, fn, at, out);
    return arrlen(out->params) > 0 && arrlen(out->lambdas) == 0 && !out->other;
}

static bool only_own_params(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                            const Iron_Node *fn, const Iron_Node *at) {
    Iron_FnOrigins from;
    bool own = function_origins(table, decl, fn, at, &from);
    iron_borrow_origins_free(&from);
    return own;
}

static void write_sink(void *ctx, const Change *ch) {
    WriteSink *s = ctx;
    Iron_OperandWrite w;
    memset(&w, 0, sizeof(w));
    w.cause = ch->cause.line ? ch->cause : ch->at->span;
    if (ch->kind != IRON_OPW_PARAM) {
        w.kind = ch->kind;
        w.inside = ch->kind == IRON_OPW_ALL && ch->path.inside;
        if (ch->kind == IRON_OPW_CALLS || ch->kind == IRON_OPW_BLOCKS) {
            /* One of each is enough, wherever it is done. */
            memset(&w.cause, 0, sizeof(w.cause));
            w.global = ch->kind == IRON_OPW_CALLS ? ch->path.decl : NULL;
        }
        if (ch->kind == IRON_OPW_UNKNOWN) {
            /* A lambda or a function named at the call: what it changes is
             * listed with this function's own changes. */
            if (ch->arg_known) return;
            /* A parameter of this function that is run: the caller knows
             * what it gave. */
            w.index = -1;
            Iron_FnOrigins from;
            bool own = function_origins(s->table, s->decl, ch->fn, ch->at, &from);
            for (int i = 0; i < (int)arrlen(from.params); i++) {
                w.index = from.params[i];
                add_write(s->found, &w);
            }
            iron_borrow_origins_free(&from);
            if (own) return;
            w.index = -1;
        }
        add_write(s->found, &w);
        return;
    }
    if (place_write(s->decl, &ch->path, ch->given, &w)) {
        /* (Of a place that is deeper than what is kept: somewhere under it.) */
        w.opaque = ch->path.opaque || ch->path.cut;
        w.covered = ch->path.covered;
        w.adds = ch->path.adds && !ch->path.cut && !w.opaque;
        w.inside = ch->path.inside;
        w.drops = ch->path.drops;
        add_write(s->found, &w);
    }
}

static void lend_visit(const Iron_BorrowSummaries *table, const Iron_Node *decl, Iron_Node *n,
                       Iron_OperandWrite **found);
static void held_visit(const Iron_BorrowSummaries *table, const Iron_Node *decl, Iron_Node *n,
                       Iron_OperandWrite **found);
void iron_borrow_operand_write_visit(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                     Iron_Node *n, Iron_OperandWrite **found) {
    if (n->kind != IRON_NODE_ASSIGN && !is_expression(n)) return;
    WriteSink s = { table, decl, found };
    node_changes(NULL, table, n, write_sink, &s);
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
        n->kind == IRON_NODE_CONSTRUCT)
        lend_visit(table, decl, n, found);
    held_visit(table, decl, n, found);
}

/* The blocks the parameters of `decl` may run when the function returns. */
/* ── May a node assign a global as a whole? ──────────────────────────────── */

typedef struct {
    const Iron_Node *global;
    const Iron_Node *but_params;
    bool             found;
} AssignSink;

static bool function_shown(const Iron_Node *decl, const Iron_Node *d);

static void assign_sink(void *ctx, const Change *ch) {
    AssignSink *s = ctx;
    if (ch->kind == IRON_OPW_PARAM) {
        /* The global itself, and not a place under it or behind the handle
         * it holds. */
        if (ch->path.decl == s->global && ch->path.depth == 0 && !ch->path.self) s->found = true;
    } else if (ch->kind == IRON_OPW_UNKNOWN) {
        /* A lambda written at the call is part of the tree the caller
         * reads, and what a function named there changes was listed with
         * the call. */
        if (ch->arg_known) return;
        /* (A lambda bound to a `val` is read by the caller, by its name; of a
         * function bound to one the changes are not listed with the call.) */
        const Iron_Node *d = ch->fn_decl;
        for (int guard = 0; d && d->kind == IRON_NODE_VAL_DECL && guard < 64; guard++) {
            const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
            if (vd->is_global || vd->binding_count > 0 || !vd->init) break;
            if (vd->init->kind == IRON_NODE_LAMBDA) return;
            if (vd->init->kind != IRON_NODE_IDENT) break;
            const Iron_Symbol *sym = ((const Iron_Ident *)vd->init)->resolved_sym;
            d = sym ? sym->decl_node : NULL;
            if (d && d->kind == IRON_NODE_FUNC_DECL && sym->sym_kind == IRON_SYM_FUNCTION) {
                if (iron_borrow_operand_writes_assign_global(iron_borrow_structural_writes_of(d),
                                                             s->global, false))
                    s->found = true;
                return;
            }
        }
        if (s->but_params && ch->fn_decl && function_shown(s->but_params, ch->fn_decl)) return;
        s->found = true;
    } else if (ch->kind != IRON_OPW_CALLS && ch->kind != IRON_OPW_BLOCKS) {
        /* Some global, or anything. (That a library runs methods and blocks
         * it does not name says nothing by itself: what those of this
         * program do is in the list, stub_far_changes.) */
        s->found = true;
    }
}

bool iron_borrow_operand_may_assign_global(const Iron_BorrowSummaries *table, Iron_Node *n,
                                           const Iron_Node *global, const Iron_Node *but_params) {
    if (!n || !global) return true;
    if (n->kind != IRON_NODE_ASSIGN && !is_expression(n)) return false;
    if (n->kind == IRON_NODE_ASSIGN) {
        /* Whatever its type: a pointer owns nothing, and an assignment of
         * one is no change for the operand rule. */
        const Iron_Node *t = ((const Iron_AssignStmt *)n)->target;
        const Iron_Symbol *sym = t && t->kind == IRON_NODE_IDENT
                                     ? ((const Iron_Ident *)t)->resolved_sym : NULL;
        if (sym && sym->decl_node == global) return true;
    }
    AssignSink s = { global, but_params, false };
    node_changes(NULL, table, n, assign_sink, &s);
    return s.found;
}

static void assign_local_sink(void *ctx, const Change *ch) {
    AssignSink *s = ctx;
    if (ch->kind == IRON_OPW_PARAM && ch->path.decl == s->global && ch->path.depth == 0 &&
        !ch->path.self)
        s->found = true;
}

bool iron_borrow_operand_assigns_local(const Iron_BorrowSummaries *table, Iron_Node *n,
                                       const Iron_Node *local) {
    if (!n || !local || (n->kind != IRON_NODE_ASSIGN && !is_expression(n))) return false;
    AssignSink s = { local, NULL, false };
    node_changes(NULL, table, n, assign_local_sink, &s);
    return s.found;
}

bool iron_borrow_operand_writes_assign_global(const Iron_OperandWrite *writes,
                                              const Iron_Node *global, bool but_params) {
    for (int i = 0; i < (int)arrlen(writes); i++) {
        const Iron_OperandWrite *w = &writes[i];
        switch (w->kind) {
            case IRON_OPW_GLOBAL:
                if (w->depth == 0 && (!w->global || w->global == global)) return true;
                break;
            /* Under what the caller gives, and what is no change. */
            case IRON_OPW_PARAM: case IRON_OPW_SELF: case IRON_OPW_HANDLE:
            case IRON_OPW_LENDS: case IRON_OPW_HELD: case IRON_OPW_GIVES: case IRON_OPW_PASSES:
                break;
            case IRON_OPW_UNKNOWN:
                if (!but_params || w->index < 0) return true;
                break;
            /* (As in assign_sink.) */
            case IRON_OPW_CALLS: case IRON_OPW_BLOCKS:
                break;
            /* Some global, or anything. */
            case IRON_OPW_GLOBALS: case IRON_OPW_ALL:
                return true;
        }
    }
    return false;
}

/* ── Does a node run a function value of an origin the code does not show? ─ */

typedef struct {
    const Iron_Node *decl;
    bool             found;
} UnknownSink;

/* Is the function a name stands for shown where it is used: a `val` bound
 * to a lambda or to a named function, or a parameter of `decl` (the call
 * that gives it knows what it changes), through `val`s bound to those? */
static bool function_shown(const Iron_Node *decl, const Iron_Node *d) {
    for (int guard = 0; d && d->kind == IRON_NODE_VAL_DECL && guard < 64; guard++) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count > 0 || !vd->init) return false;
        if (vd->init->kind == IRON_NODE_LAMBDA) return true;
        if (vd->init->kind != IRON_NODE_IDENT) return false;
        const Iron_Symbol *sym = ((const Iron_Ident *)vd->init)->resolved_sym;
        d = sym ? sym->decl_node : NULL;
        if (d && d->kind == IRON_NODE_FUNC_DECL) return sym->sym_kind == IRON_SYM_FUNCTION;
    }
    if (!d || d->kind != IRON_NODE_PARAM || !decl) return false;
    Iron_Node **params;
    int count, recv;
    decl_params(decl, &params, &count, &recv);
    for (int i = 0; i < count; i++)
        if (params[i] == d) return true;
    return false;
}

static void unknown_sink(void *ctx, const Change *ch) {
    UnknownSink *s = ctx;
    if (ch->kind != IRON_OPW_UNKNOWN || ch->arg_known || ch->filled_by_caller) return;
    if (ch->fn_decl && function_shown(s->decl, ch->fn_decl)) return;
    s->found = true;
}

bool iron_borrow_operand_runs_unknown(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                      Iron_Node *n) {
    if (!n || (n->kind != IRON_NODE_ASSIGN && !is_expression(n))) return false;
    UnknownSink s = { decl, false };
    g_no_blocks = true;
    node_changes(NULL, table, n, unknown_sink, &s);
    g_no_blocks = false;
    return s.found;
}

bool iron_borrow_operand_function_runs_unknown(const Iron_BorrowSummaries *table,
                                               const Iron_Node *fn) {
    if (!fn) return false;
    UnknownSink s = { NULL, false };
    callee_changes(NULL, table, fn, fn, true, unknown_sink, &s);
    return s.found;
}

static void param_blocks(const Iron_Node *decl, const Iron_Node ***out) {
    Iron_Node **params;
    int count, recv;
    decl_params(decl, &params, &count, &recv);
    for (int i = 0; i < count; i++) {
        const Iron_Param *pm = params[i] && params[i]->kind == IRON_NODE_PARAM
                                   ? (const Iron_Param *)params[i] : NULL;
        const Iron_Node **blocks = pm ? blocks_of(pm->resolved_type) : NULL;
        for (int k = 0; k < (int)arrlen(blocks); k++)
            if (blocks[k] != decl) arrput(*out, blocks[k]);
    }
}

void iron_borrow_operand_write_params(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                      Iron_OperandWrite **found) {
    const Iron_Node **blocks = NULL;
    param_blocks(decl, &blocks);
    WriteSink s = { table, decl, found };
    for (int i = 0; i < (int)arrlen(blocks); i++)
        callee_changes(NULL, table, decl, blocks[i], true, write_sink, &s);
    arrfree(blocks);
    Iron_Node **params;
    int count, recv;
    decl_params(decl, &params, &count, &recv);
    for (int i = 0; g_far_markers && i < count; i++) {
        const Iron_Param *pm = params[i] && params[i]->kind == IRON_NODE_PARAM
                                   ? (const Iron_Param *)params[i] : NULL;
        if (!pm || !blocks_open(pm->resolved_type)) continue;
        Iron_OperandWrite w;
        memset(&w, 0, sizeof(w));
        w.kind = IRON_OPW_BLOCKS;
        add_write(found, &w);
        break;
    }
}

void iron_borrow_operand_param_edges(const Iron_Node *decl, const Iron_Node ***out) {
    param_blocks(decl, out);
}

/* Is `decl` a method signature of an interface? One with a default body
 * is still a signature: the body is copied into each implementor that does
 * not write its own (iface_defaults.c), and the copies are what runs. The
 * body under the signature is not analyzed and says nothing. */
typedef struct { const Iron_Node *key; const Iron_InterfaceDecl *value; } SignatureSet;
static _Thread_local SignatureSet       *g_signatures;
static _Thread_local const Iron_Program *g_signatures_of;

static void forget_signatures(void) {
    hmfree(g_signatures);
    g_signatures = NULL;
    g_signatures_of = NULL;
}

bool iron_borrow_operand_is_signature(const Iron_Node *decl) {
    const Iron_Program *program = iron_borrow_structural_program();
    if (!program || !decl || decl->kind != IRON_NODE_FUNC_DECL) return false;
    /* Asked once for every call in the program: the signatures are read
     * once, not looked for among the declarations each time. */
    if (g_signatures_of != program) {
        forget_signatures();
        g_signatures_of = program;
        int total = program->decl_count + program->prelude_decl_count;
        for (int j = 0; j < total; j++) {
            const Iron_Node *cand = program->decls[j];
            if (!cand || cand->kind != IRON_NODE_INTERFACE_DECL) continue;
            const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)cand;
            for (int m = 0; m < id->method_count; m++)
                if (id->method_sigs[m]) hmput(g_signatures, (const Iron_Node *)id->method_sigs[m], id);
        }
    }
    return g_signatures && hmgeti(g_signatures, decl) >= 0;
}

/* The interface `sig` is a method signature of, or NULL. */
static const Iron_InterfaceDecl *signature_interface(const Iron_Node *sig) {
    if (!iron_borrow_operand_is_signature(sig)) return NULL;
    return hmget(g_signatures, sig);
}

static void implementations_find(const Iron_BorrowSummaries *table, const Iron_Node *sig,
                                 const Iron_Node ***out);
const char *iron_borrow_operand_signature_interface(const Iron_Node *decl) {
    if (!iron_borrow_operand_is_signature(decl)) return NULL;
    ptrdiff_t at = hmgeti(g_signatures, decl);
    if (at < 0) return NULL;
    const Iron_InterfaceDecl *id = g_signatures[at].value;
    return id ? id->name : NULL;
}

void iron_borrow_operand_implementations(const Iron_BorrowSummaries *table, const Iron_Node *sig,
                                         const Iron_Node ***out) {
    if (!iron_borrow_structural_program() || !iron_borrow_operand_is_signature(sig)) return;
    ptrdiff_t at = hmgeti(g_impl_lists, sig);
    if (at < 0) {
        const Iron_Node **found = NULL;
        implementations_find(table, sig, &found);
        hmput(g_impl_lists, sig, found);
        at = hmgeti(g_impl_lists, sig);
    }
    const Iron_Node **list = g_impl_lists[at].value;
    for (int i = 0; i < (int)arrlen(list); i++) arrput(*out, list[i]);
}

static void implementations_find(const Iron_BorrowSummaries *table, const Iron_Node *sig,
                                 const Iron_Node ***out) {
    const Iron_Program *program = iron_borrow_structural_program();
    if (!program || !iron_borrow_operand_is_signature(sig)) return;
    const char *method = ((const Iron_FuncDecl *)sig)->name;
    int total = program->decl_count + program->prelude_decl_count;
    for (int j = 0; method && j < total; j++) {
        const Iron_Node *cand = program->decls[j];
        if (!cand || cand->kind != IRON_NODE_INTERFACE_DECL) continue;
        const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)cand;
        bool has = false;
        for (int m = 0; m < id->method_count && !has; m++) has = id->method_sigs[m] == sig;
        if (!has || !id->name) continue;
        for (int i = 0; i < total; i++) {
            const Iron_Node *d = program->decls[i];
            if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
            const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
            for (int k = 0; od->name && od->implements_names && k < od->implements_count; k++) {
                if (!od->implements_names[k] || strcmp(od->implements_names[k], id->name) != 0) continue;
                const Iron_Node *impl = iron_borrow_method_decl(table, od->name, method);
                if (impl && impl != sig) arrput(*out, impl);
            }
        }
    }
}

/* ── What a function of a library stub changes (#1635) ───────────────────── */

/* A declaration of a stub has no body to read, and its summary states
 * flows, not the places the function changes: a write through a handle, a
 * function value kept in a field and run, the block of a value it ends
 * leave no item in it. The library's build knows the list, so it writes it
 * above the declaration:
 *
 *     //iron:changes handle{Cell}{shared Cell}.s
 *     pub func wipe(c: shared Cell) -> Int {
 *
 * `none`, `all`, or items separated by spaces:
 *
 *     self PATH          under the receiver
 *     param(N) PATH      under the argument of parameter N (the receiver counted)
 *     global(NAME) PATH  under a global of the library
 *     handle{T} PATH     under some value of type T behind a pointer or a handle
 *     globals            some global that has no name here
 *     runs(N), runs      it runs the function given for parameter N, or one it keeps
 *     calls(I.m)         it calls the method `m` of the interface `I` of the library
 *     blocks             it copies or ends a value of an interface, a function or
 *                        a type parameter: any `drop` or `copy` block may run
 *
 * The last two are what the library's build could not list: the methods
 * and blocks of the program that uses it. The reader adds, for `calls`,
 * what the implementations outside the stub change, and for `blocks`, what
 * the blocks outside the stub change. An implementation that changes its
 * receiver or a `var` parameter changes a place the library chose, which
 * the stub does not say: anything.
 *
 * After the steps of a place (format 9, #2288): `*` when anything under
 * it may be changed, `+` when it is a list that is only added to. A line
 * that starts with `all` goes on with the items above that are no change
 * of the receiver or of an argument (what the function changes far from
 * what a call gives it), `global(NAME){}*` for a global whose types cannot
 * be written, `handle{T}{T}*` for a place behind a handle whose steps
 * cannot, and `unlisted` when there is more than those say. `all` alone in
 * a stub of format 8 is `all unlisted`.
 *
 * After the changes, and after `all` too (format 8, #1534), what the
 * function lends to a call of its own while a function it is given runs:
 *
 *     lends(N)PLACE          the value of PLACE, while the function given
 *                            for parameter N runs (`_`: any function)
 *     lends_address(N)PLACE  the address of PLACE
 *
 * PLACE is `self PATH`, `param(M) PATH`, `global(NAME) PATH` or
 * `handle{T} PATH` without the space, or `any` for a place that cannot be
 * written. A stub of format 7 has no such item: its functions lend any
 * place while any function they are given runs.
 *
 * PATH is the steps of the place, each after the type of the value it is
 * taken from: `{T}.field`, `{T}[]` for an element; a place with no step is
 * `{T}`, its own type; `{}` is a type that is not known. A type is spelled
 * as in source (iron_type_to_string). The reader does not parse types: the
 * stub ends with a function that is never called,
 *
 *     func __iron_changes_types_cells(_0: Cell, _1: shared Cell) {
 *     }
 *
 * whose parameters are the types the lists of the stub name, so the
 * consumer's own front end resolves each, and a type is looked up by its
 * spelling. A list that cannot be read, or that is not there (a stub older
 * than format 7), is "anything". */


/* Can a consumer of the stub resolve the spelling of `t`? Only what the
 * stub is sure to declare: a type of the language, or a plain object, enum
 * or interface of the library's own source. */
static bool type_in_stub(const Iron_Type *t, int depth) {
    if (!t || depth > 12) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_BOOL: case IRON_TYPE_STRING:
            return true;
        case IRON_TYPE_NULLABLE: return type_in_stub(t->nullable.inner, depth + 1);
        case IRON_TYPE_WEAK_RC:  return type_in_stub(t->weak_rc.inner, depth + 1);
        case IRON_TYPE_PTR:      return type_in_stub(t->ptr.pointee, depth + 1);
        case IRON_TYPE_RC: {
            /* `shared [T]` is spelled as written, not as its wrapper. */
            const Iron_Type *in = t->rc.inner;
            if (in && in->kind == IRON_TYPE_OBJECT && in->object.decl && in->object.decl->name &&
                strncmp(in->object.decl->name, "__RcList__", 10) == 0) {
                const Iron_ObjectDecl *od = in->object.decl;
                const Iron_Field *f0 = od->field_count > 0 ? (const Iron_Field *)od->fields[0] : NULL;
                const Iron_Type *lt = f0 ? f0->resolved_type : NULL;
                return lt && lt->kind == IRON_TYPE_ARRAY && type_in_stub(lt, depth + 1);
            }
            return type_in_stub(in, depth + 1);
        }
        case IRON_TYPE_ARRAY:
            return !t->array.storage_align && type_in_stub(t->array.elem, depth + 1);
        /* A view parameter is the root of what a function holds or changes
         * in a list of its caller's (#2734). */
        case IRON_TYPE_VIEW:
            return type_in_stub(t->view.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (!type_in_stub(t->tuple.elem_types[i], depth + 1)) return false;
            return t->tuple.elem_count >= 2;
        case IRON_TYPE_OBJECT: case IRON_TYPE_ENUM: case IRON_TYPE_INTERFACE: {
            const char *name = NULL, *file = NULL;
            int generic = 0;
            if (t->kind == IRON_TYPE_OBJECT) {
                const Iron_ObjectDecl *od = t->object.decl;
                if (!od || t->object.elem || t->object.elem2 || od->is_patch) return false;
                name = od->name; file = od->span.filename; generic = od->generic_param_count;
            } else if (t->kind == IRON_TYPE_ENUM) {
                const Iron_EnumDecl *ed = t->enu.decl;
                if (!ed || t->enu.type_arg_count > 0) return false;
                name = ed->name; file = ed->span.filename; generic = ed->generic_param_count;
            } else {
                const Iron_InterfaceDecl *id = t->interface.decl;
                if (!id) return false;
                name = id->name; file = id->span.filename;
            }
            int args = 0;
            if (!name || !file || generic > 0 || iron_generics_argument_texts(name, &args)) return false;
            /* Of the library's own source, a vendored package in it (the
             * stub declares its types as well, #1770): a type of another
             * library or of the standard library is one the consumer may
             * not have. */
            if (iron_origin_is_other_library(file) || iron_origin_is_standard(file))
                return false;
            const Iron_Program *program = iron_borrow_structural_program();
            for (int i = 0; program && i < program->decl_count; i++)
                if (program->decls[i] == (const Iron_Node *)(t->kind == IRON_TYPE_OBJECT
                                              ? (const void *)t->object.decl
                                              : t->kind == IRON_TYPE_ENUM ? (const void *)t->enu.decl
                                                                          : (const void *)t->interface.decl))
                    return true;
            return false;
        }
        default:
            return iron_type_is_numeric(t);
    }
}

/* `{T}`; false when the type cannot be named in a stub. */
static bool changes_type(Iron_StrBuf *sb, const Iron_Type *t, Iron_Arena *arena,
                         const char ***types) {
    if (!t) {
        iron_strbuf_append(sb, "{}", 2);
        return true;
    }
    if (!type_in_stub(t, 0)) return false;
    /* As the checker sees it: by now the backend holds `[T; N]` as `[T; <=N]`,
     * and a consumer's checker tells the two apart. */
    const char *text = iron_type_to_string_as_checked(t, arena);
    if (!text || !*text || strpbrk(text, "{}\n")) return false;
    iron_strbuf_appendf(sb, "{%s}", text);
    bool seen = false;
    for (int i = 0; !seen && i < (int)arrlen(*types); i++) seen = strcmp((*types)[i], text) == 0;
    if (!seen) arrput(*types, text);
    return true;
}

static bool plain_word(const char *s) {
    if (!s || !*s) return false;
    for (const char *c = s; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_'))
            return false;
    return true;
}

static const char *list_text(const Iron_OperandWrite *ws, Iron_Arena *arena, const char ***types);

const char *iron_borrow_operand_changes_text(const Iron_Node *decl, Iron_Arena *arena,
                                             const char ***types) {
    if (!decl || (decl->kind != IRON_NODE_FUNC_DECL && decl->kind != IRON_NODE_METHOD_DECL))
        return NULL;
    return list_text(iron_borrow_structural_writes_of(decl), arena, types);
}

const char *iron_borrow_operand_blocks_text(Iron_Arena *arena, const char ***types) {
    const Iron_Program *program = iron_borrow_structural_program();
    Iron_OperandWrite *all = NULL;
    for (int i = 0; program && i < program->decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        const char *file = d->span.filename;
        if ((!md->is_drop && !md->is_copy) || !md->body) continue;
        /* The library's own: a block of another library is in that one's stub. */
        if (file && iron_borrow_is_library_stub(file)) continue;
        const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(d);
        for (int k = 0; k < (int)arrlen(ws); k++) {
            Iron_OperandWrite w = ws[k];
            /* What a block changes of the value it is run for is that
             * value's holder's affair, as with a block that is read. */
            if (w.kind == IRON_OPW_SELF || w.kind == IRON_OPW_PARAM) continue;
            /* A block is given no function, and no view. */
            if (is_note(w.kind)) continue;
            if (w.kind == IRON_OPW_UNKNOWN) w.index = -1;
            memset(&w.cause, 0, sizeof(w.cause));
            add_write(&all, &w);
        }
    }
    const char *text = arrlen(all) == 0 ? NULL : list_text(all, arena, types);
    arrfree(all);
    return text;
}

/* The steps of a place, each after the type it is taken from; false when
 * a type or a step cannot be written in a stub. */
static bool path_text_stub(Iron_StrBuf *sb, const Iron_OperandWrite *w, Iron_Arena *arena,
                           const char ***named) {
    if (w->depth == 0) return changes_type(sb, w->types[0], arena, named);
    for (int k = 0; k < w->depth; k++) {
        if (!changes_type(sb, w->types[k], arena, named)) return false;
        if (!w->steps[k]) iron_strbuf_append(sb, "[]", 2);
        else if (plain_word(w->steps[k])) iron_strbuf_appendf(sb, ".%s", w->steps[k]);
        else return false;
    }
    return true;
}

/* The root of a place: `self`, `param(N)`, `global(NAME)`, `handle{T}`. */
static bool root_text_stub(Iron_StrBuf *sb, Iron_OperandWriteKind kind, int index,
                           const Iron_OperandWrite *w, Iron_Arena *arena, const char ***named) {
    if (kind == IRON_OPW_SELF) {
        iron_strbuf_append(sb, "self", 4);
    } else if (kind == IRON_OPW_PARAM) {
        iron_strbuf_appendf(sb, "param(%d)", index);
    } else if (kind == IRON_OPW_GLOBAL) {
        /* `_`: a global of another library, which has no name here. */
        if (w->global && !plain_word(global_name(w->global))) return false;
        iron_strbuf_appendf(sb, "global(%s)", w->global ? global_name(w->global) : "_");
    } else if (kind == IRON_OPW_HANDLE) {
        iron_strbuf_append(sb, "handle", 6);
        /* The type behind the handle is one the comparison needs. */
        if (!w->pointee || !changes_type(sb, w->pointee, arena, named)) return false;
    } else {
        return false;
    }
    return true;
}

/* `lends(N)PLACE`, `lends_address(N)PLACE`; `_` for N when the function is
 * not one parameter, `any` for a place that cannot be written. */
static void lend_text_stub(Iron_StrBuf *out, const Iron_OperandWrite *w, Iron_Arena *arena,
                           const char ***named) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    const char **mine = NULL;
    bool ok = w->base != IRON_OPW_ALL && root_text_stub(&sb, w->base, w->base_index, w, arena, &mine) &&
              path_text_stub(&sb, w, arena, &mine);
    bool address = ok && w->by_address;
    iron_strbuf_append(out, address ? "lends_address" : "lends", address ? 13 : 5);
    if (w->index >= 0) iron_strbuf_appendf(out, "(%d)", w->index);
    else iron_strbuf_append(out, "(_)", 3);
    if (ok) {
        const char *got = iron_strbuf_get(&sb);
        iron_strbuf_append(out, got, strlen(got));
        if (w->drops) iron_strbuf_append_char(out, '~');
        for (int i = 0; i < (int)arrlen(mine); i++) arrput(*named, mine[i]);
    } else {
        iron_strbuf_append(out, "any", 3);
    }
    arrfree(mine);
    iron_strbuf_free(&sb);
}

static void place_marks_stub(Iron_StrBuf *sb, const Iron_OperandWrite *w);

/* One change, as an item of a list: for the change a place is held under. */
static bool change_item_stub(Iron_StrBuf *sb, const Iron_OperandWrite *w, Iron_Arena *arena,
                             const char ***named) {
    switch (w->kind) {
        case IRON_OPW_ALL: iron_strbuf_append(sb, "all", 3); return true;
        case IRON_OPW_GLOBALS: iron_strbuf_append(sb, "globals", 7); return true;
        case IRON_OPW_UNKNOWN:
            if (w->index >= 0) iron_strbuf_appendf(sb, "runs(%d)", w->index);
            else iron_strbuf_append(sb, "runs", 4);
            return true;
        case IRON_OPW_SELF: case IRON_OPW_PARAM: case IRON_OPW_GLOBAL: case IRON_OPW_HANDLE:
            if (!root_text_stub(sb, w->kind, w->index, w, arena, named) ||
                !path_text_stub(sb, w, arena, named))
                return false;
            place_marks_stub(sb, w);
            return true;
        case IRON_OPW_BLOCKS: case IRON_OPW_CALLS: case IRON_OPW_LENDS: case IRON_OPW_HELD:
        case IRON_OPW_GIVES: case IRON_OPW_PASSES:
            return false;
    }
    return false;
}

/* `while=CHANGE held(o)PLACE`, `held_address`, `(l)` for a place read for
 * an operation and changed by a later operand; `any` for a place that
 * cannot be written. A change that cannot be written is left out, and the
 * item then says "any change": `held(o)any` alone is all there is to say. */
static void held_text_stub(Iron_StrBuf *out, const Iron_OperandWrite *w, Iron_Arena *arena,
                           const char ***named) {
    Iron_StrBuf sb = iron_strbuf_create(64), ch = iron_strbuf_create(64);
    const char **mine = NULL;
    bool change = w->during && change_item_stub(&ch, w->during, arena, &mine);
    bool ok = change && w->base != IRON_OPW_ALL &&
              root_text_stub(&sb, w->base, w->base_index, w, arena, &mine) &&
              path_text_stub(&sb, w, arena, &mine);
    bool address = ok && w->by_address;
    if (change) {
        const char *got = iron_strbuf_get(&ch);
        iron_strbuf_append(out, "while=", 6);
        iron_strbuf_append(out, got, strlen(got));
        iron_strbuf_append_char(out, ' ');
    }
    iron_strbuf_append(out, address ? "held_address" : "held", address ? 12 : 4);
    iron_strbuf_append(out, change && !w->own ? "(l)" : "(o)", 3);
    if (ok) {
        const char *got = iron_strbuf_get(&sb);
        iron_strbuf_append(out, got, strlen(got));
        if (w->opaque) iron_strbuf_append_char(out, '*');
        if (w->drops) iron_strbuf_append_char(out, '~');
    } else {
        iron_strbuf_append(out, "any", 3);
    }
    for (int i = 0; change && i < (int)arrlen(mine); i++) arrput(*named, mine[i]);
    arrfree(mine);
    iron_strbuf_free(&sb);
    iron_strbuf_free(&ch);
}

/* `gives(N:S)PLACE`: the function given for params[N] is called with a
 * view of the place as its argument S; `*` after the place for a view of
 * something stored under it; `gives(_)any` when that cannot be written. */
static void gives_text_stub(Iron_StrBuf *out, const Iron_OperandWrite *w, Iron_Arena *arena,
                            const char ***named) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    const char **mine = NULL;
    /* (A local of the function, note_private, has no name in a stub.) */
    bool ok = w->base != IRON_OPW_ALL && w->index >= 0 && w->slot >= 0 &&
              (w->base != IRON_OPW_GLOBAL || !w->global || is_global_decl(w->global)) &&
              root_text_stub(&sb, w->base, w->base_index, w, arena, &mine) &&
              path_text_stub(&sb, w, arena, &mine);
    if (ok) {
        const char *got = iron_strbuf_get(&sb);
        iron_strbuf_appendf(out, "gives(%d:%d)", w->index, w->slot);
        iron_strbuf_append(out, got, strlen(got));
        if (w->opaque) iron_strbuf_append_char(out, '*');
        for (int i = 0; i < (int)arrlen(mine); i++) arrput(*named, mine[i]);
    } else {
        iron_strbuf_append(out, "gives(_)any", 11);
    }
    arrfree(mine);
    iron_strbuf_free(&sb);
}

/* `passes(N:S)param(M)`: the function given for params[N] is called with
 * the one given for params[M] as its argument S; `any` for a function of
 * the library's own, which has no name in a stub, or one it does not know;
 * `passes(_)any` for more than is recorded. */
static void passes_text_stub(Iron_StrBuf *out, const Iron_OperandWrite *w) {
    if (w->index < 0) {
        iron_strbuf_append(out, "passes(_)any", 12);
        return;
    }
    if (w->slot < 0) iron_strbuf_appendf(out, "passes(%d:_)", w->index);
    else iron_strbuf_appendf(out, "passes(%d:%d)", w->index, w->slot);
    if (w->base == IRON_OPW_PARAM) iron_strbuf_appendf(out, "param(%d)", w->base_index);
    else iron_strbuf_append(out, "any", 3);
}

/* After the steps of a place: `*` when anything under it may be changed
 * (Iron_OperandWrite.opaque), `+` when it is a list that is only added to
 * (Iron_OperandWrite.adds), `~` when what is replaced frees nothing and
 * runs a `drop` block (Iron_OperandWrite.drops). */
static void place_marks_stub(Iron_StrBuf *sb, const Iron_OperandWrite *w) {
    if (w->opaque) iron_strbuf_append_char(sb, '*');
    if (w->adds) iron_strbuf_append_char(sb, '+');
    if (w->drops) iron_strbuf_append_char(sb, '~');
}

/* What follows `all`: the entries of `ws` that are no change of what a
 * call gives the function (its receiver, its arguments), each as it is
 * written in a list, and `unlisted` when one of them cannot be written or
 * the list itself is "anything". A global whose types cannot be written is
 * named with none and `*`: anything under it. A place behind a handle
 * whose steps cannot be written is the value behind the handle and `*`. */
static void far_text_stub(Iron_StrBuf *out, const Iron_OperandWrite *ws, Iron_Arena *arena,
                          const char ***named) {
    bool unlisted = false;
    for (int i = 0; i < (int)arrlen(ws); i++) {
        const Iron_OperandWrite *w = &ws[i];
        switch (w->kind) {
            case IRON_OPW_LENDS: case IRON_OPW_HELD: case IRON_OPW_GIVES: case IRON_OPW_PASSES:
            case IRON_OPW_SELF: case IRON_OPW_PARAM:
                continue;
            case IRON_OPW_ALL: unlisted = true; continue;
            case IRON_OPW_GLOBALS: iron_strbuf_append(out, " globals", 8); continue;
            case IRON_OPW_BLOCKS: iron_strbuf_append(out, " blocks", 7); continue;
            case IRON_OPW_UNKNOWN:
                if (w->index >= 0) iron_strbuf_appendf(out, " runs(%d)", w->index);
                else iron_strbuf_append(out, " runs", 5);
                continue;
            case IRON_OPW_CALLS: {
                const Iron_InterfaceDecl *id = signature_interface(w->global);
                const char *method = id ? ((const Iron_FuncDecl *)w->global)->name : NULL;
                Iron_Type it;
                memset(&it, 0, sizeof(it));
                it.kind = IRON_TYPE_INTERFACE;
                it.interface.decl = (Iron_InterfaceDecl *)id;
                if (!id || !plain_word(id->name) || !plain_word(method) || !type_in_stub(&it, 0))
                    unlisted = true;
                else
                    iron_strbuf_appendf(out, " calls(%s.%s)", id->name, method);
                continue;
            }
            case IRON_OPW_GLOBAL: case IRON_OPW_HANDLE: {
                Iron_StrBuf sb = iron_strbuf_create(64);
                const char **mine = NULL;
                if (root_text_stub(&sb, w->kind, w->index, w, arena, &mine) &&
                    path_text_stub(&sb, w, arena, &mine)) {
                    place_marks_stub(&sb, w);
                    const char *got = iron_strbuf_get(&sb);
                    iron_strbuf_append_char(out, ' ');
                    iron_strbuf_append(out, got, strlen(got));
                    for (int k = 0; k < (int)arrlen(mine); k++) arrput(*named, mine[k]);
                } else if (w->kind == IRON_OPW_GLOBAL && (!w->global || plain_word(global_name(w->global)))) {
                    iron_strbuf_appendf(out, " global(%s){}*", w->global ? global_name(w->global) : "_");
                } else if (w->kind == IRON_OPW_HANDLE && w->pointee) {
                    /* The steps cannot be written: anything under a value
                     * of the type behind the handle. */
                    Iron_StrBuf any = iron_strbuf_create(64);
                    const char **its = NULL;
                    if (changes_type(&any, w->pointee, arena, &its)) {
                        const char *t = iron_strbuf_get(&any);
                        iron_strbuf_appendf(out, " handle%s%s*", t, t);
                        for (int k = 0; k < (int)arrlen(its); k++) arrput(*named, its[k]);
                    } else {
                        unlisted = true;
                    }
                    arrfree(its);
                    iron_strbuf_free(&any);
                } else {
                    unlisted = true;
                }
                arrfree(mine);
                iron_strbuf_free(&sb);
                continue;
            }
        }
    }
    if (unlisted) iron_strbuf_append(out, " unlisted", 9);
}

/* Can the place of the entry, and its change, be written in a stub? */
static bool drops_writable(const Iron_OperandWrite *w, Iron_Arena *arena) {
    Iron_StrBuf sb = iron_strbuf_create(64);
    const char **mine = NULL;
    bool ok = w->base != IRON_OPW_ALL &&
              (!w->during || change_item_stub(&sb, w->during, arena, &mine)) &&
              root_text_stub(&sb, w->base, w->base_index, w, arena, &mine) &&
              path_text_stub(&sb, w, arena, &mine);
    arrfree(mine);
    iron_strbuf_free(&sb);
    return ok;
}

static const char *list_text(const Iron_OperandWrite *ws, Iron_Arena *arena, const char ***types) {
    if (arrlen(ws) == 0) return "none";
    Iron_StrBuf sb = iron_strbuf_create(128);
    /* What the function lends while a function it is given runs is written
     * after its changes, and after `all` too. */
    Iron_StrBuf lends = iron_strbuf_create(64);
    const char **named = NULL, **lend_named = NULL;
    bool ok = true, first = true, any_change = false;
    for (int i = 0; i < (int)arrlen(ws); i++) {
        if (!is_note(ws[i].kind)) continue;
        /* (One held for a part with a `drop` block is compared by its name:
         * without one it says nothing, and is left out.) */
        if ((ws[i].kind == IRON_OPW_LENDS || ws[i].kind == IRON_OPW_HELD) && held_drops(&ws[i]) &&
            !drops_writable(&ws[i], arena))
            continue;
        iron_strbuf_append_char(&lends, ' ');
        if (ws[i].kind == IRON_OPW_LENDS) lend_text_stub(&lends, &ws[i], arena, &lend_named);
        else if (ws[i].kind == IRON_OPW_HELD) held_text_stub(&lends, &ws[i], arena, &lend_named);
        else if (ws[i].kind == IRON_OPW_PASSES) passes_text_stub(&lends, &ws[i]);
        else gives_text_stub(&lends, &ws[i], arena, &lend_named);
    }
    for (int i = 0; ok && i < (int)arrlen(ws); i++) {
        const Iron_OperandWrite *w = &ws[i];
        /* (An entry that an earlier one covers is written after it, as it
         * is in the list: the consumer's list marks it again, add_write.) */
        if (is_note(w->kind)) continue;
        any_change = true;
        if (!first) iron_strbuf_append_char(&sb, ' ');
        first = false;
        switch (w->kind) {
            case IRON_OPW_LENDS: case IRON_OPW_HELD: case IRON_OPW_GIVES: case IRON_OPW_PASSES: continue;
            case IRON_OPW_ALL: ok = false; continue;
            case IRON_OPW_GLOBALS: iron_strbuf_append(&sb, "globals", 7); continue;
            case IRON_OPW_BLOCKS: iron_strbuf_append(&sb, "blocks", 6); continue;
            case IRON_OPW_CALLS: {
                /* An interface of the library's own source: the stub
                 * declares it, and a consumer may implement it. */
                const Iron_InterfaceDecl *id = signature_interface(w->global);
                const char *method = id ? ((const Iron_FuncDecl *)w->global)->name : NULL;
                Iron_Type it;
                memset(&it, 0, sizeof(it));
                it.kind = IRON_TYPE_INTERFACE;
                it.interface.decl = (Iron_InterfaceDecl *)id;
                if (!id || !plain_word(id->name) || !plain_word(method) || !type_in_stub(&it, 0)) {
                    ok = false;
                    continue;
                }
                iron_strbuf_appendf(&sb, "calls(%s.%s)", id->name, method);
                continue;
            }
            case IRON_OPW_UNKNOWN:
                if (w->index >= 0) iron_strbuf_appendf(&sb, "runs(%d)", w->index);
                else iron_strbuf_append(&sb, "runs", 4);
                continue;
            case IRON_OPW_SELF: case IRON_OPW_PARAM: case IRON_OPW_GLOBAL: case IRON_OPW_HANDLE:
                ok = root_text_stub(&sb, w->kind, w->index, w, arena, &named);
                break;
        }
        if (!ok) break;
        ok = path_text_stub(&sb, w, arena, &named);
        if (ok) place_marks_stub(&sb, w);
    }
    const char *text = "all";
    const char *lent = iron_strbuf_get(&lends);
    Iron_StrBuf whole = iron_strbuf_create(128);
    if (ok && any_change) {
        const char *got = iron_strbuf_get(&sb);
        iron_strbuf_append(&whole, got, strlen(got));
        /* The types of a list that is written, and of no other. */
        for (int i = 0; i < (int)arrlen(named); i++) arrput(lend_named, named[i]);
    } else if (any_change) {
        /* A list that cannot be written as it is: `all` for what the
         * function is given, and after it what it changes far from that,
         * item by item, or `unlisted` when one of those cannot be written
         * either (#2288). */
        iron_strbuf_append(&whole, "all", 3);
        far_text_stub(&whole, ws, arena, &lend_named);
    } else if (lent && *lent) {
        lent++;   /* no change before it: no space */
    }
    if (lent && *lent) iron_strbuf_append(&whole, lent, strlen(lent));
    const char *got = iron_strbuf_get(&whole);
    const char *copy = got ? iron_arena_strdup(arena, got, strlen(got)) : NULL;
    if (copy) {
        text = copy;
        for (int i = 0; i < (int)arrlen(lend_named); i++) {
            bool seen = false;
            for (int k = 0; !seen && k < (int)arrlen(*types); k++)
                seen = strcmp((*types)[k], lend_named[i]) == 0;
            if (!seen) arrput(*types, lend_named[i]);
        }
    }
    arrfree(named);
    arrfree(lend_named);
    iron_strbuf_free(&sb);
    iron_strbuf_free(&lends);
    iron_strbuf_free(&whole);
    return text;
}

/* The types a stub's lists name, by spelling, and the strings the lists
 * read from it own (iron_borrow_operand_forget). */
typedef struct {
    const char       *file;
    const char      **texts;   /* stb_ds */
    const Iron_Type **types;   /* stb_ds */
} StubTypes;
static _Thread_local StubTypes  *g_stub_types;   /* stb_ds */
/* The parts of a long `//iron:clashes` line, joined (clashes_directive). */
typedef struct { const Iron_Node *key; const char *value; } JoinedLine;
static _Thread_local JoinedLine *g_joined_lines;   /* stb_ds; the texts are in g_stub_arena */
static _Thread_local Iron_Arena  g_stub_arena;
static _Thread_local bool        g_stub_arena_made;

static void forget_stub_changes(void) {
    for (int i = 0; i < (int)arrlen(g_stub_types); i++) {
        arrfree(g_stub_types[i].texts);
        arrfree(g_stub_types[i].types);
    }
    arrfree(g_stub_types);
    g_stub_types = NULL;
    hmfree(g_joined_lines);
    g_joined_lines = NULL;
    if (g_stub_arena_made) iron_arena_free(&g_stub_arena);
    g_stub_arena_made = false;
}

static Iron_Arena *stub_arena(void) {
    if (!g_stub_arena_made) {
        g_stub_arena = iron_arena_create(4096);
        g_stub_arena_made = true;
    }
    return &g_stub_arena;
}

static const StubTypes *stub_types(const char *file) {
    for (int i = 0; i < (int)arrlen(g_stub_types); i++)
        if (g_stub_types[i].file == file || strcmp(g_stub_types[i].file, file) == 0)
            return &g_stub_types[i];
    StubTypes st = { file, NULL, NULL };
    const Iron_Program *program = iron_borrow_structural_program();
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_FUNC_DECL || !d->span.filename) continue;
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)d;
        if (!fd->name || strcmp(d->span.filename, file) != 0 || !iron_borrow_is_library_stub(file) ||
            strncmp(fd->name, IRON_STUB_CHANGES_TYPES, sizeof(IRON_STUB_CHANGES_TYPES) - 1) != 0)
            continue;
        for (int k = 0; k < fd->param_count; k++) {
            const Iron_Param *pm = fd->params[k] && fd->params[k]->kind == IRON_NODE_PARAM
                                       ? (const Iron_Param *)fd->params[k] : NULL;
            const Iron_Type *t = pm ? pm->resolved_type : NULL;
            if (!t || t->kind == IRON_TYPE_ERROR) continue;
            arrput(st.texts, iron_type_to_string(t, stub_arena()));
            arrput(st.types, t);
        }
    }
    arrput(g_stub_types, st);
    return &g_stub_types[arrlen(g_stub_types) - 1];
}

/* `{T}` at `*at`: the type into `*out` (NULL for `{}`); false when it is
 * not written so or names a type the stub does not list. */
static bool read_type(const StubTypes *st, const char **at, const Iron_Type **out) {
    const char *s = *at;
    if (*s != '{') return false;
    const char *end = strchr(s, '}');
    if (!end) return false;
    size_t len = (size_t)(end - s - 1);
    *at = end + 1;
    *out = NULL;
    if (len == 0) return true;
    for (int i = 0; i < (int)arrlen(st->texts); i++) {
        if (strlen(st->texts[i]) == len && memcmp(st->texts[i], s + 1, len) == 0) {
            *out = st->types[i];
            return true;
        }
    }
    return false;
}

static bool word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* `(123)` at `*at`. */
static bool read_index(const char **at, int *out) {
    const char *s = *at;
    if (*s != '(' || s[1] < '0' || s[1] > '9') return false;
    long v = 0;
    for (s++; *s >= '0' && *s <= '9'; s++) {
        v = v * 10 + (*s - '0');
        if (v > 100000) return false;
    }
    if (*s != ')') return false;
    *at = s + 1;
    *out = (int)v;
    return true;
}

static bool starts(const char **at, const char *word) {
    size_t n = strlen(word);
    if (strncmp(*at, word, n) != 0 || word_char((*at)[n])) return false;
    *at += n;
    return true;
}

/* A global of the stub `file` by name, or NULL: a private global of the
 * library has no declaration in a consumer. */
static const Iron_Node *stub_global(const char *file, const char *name, size_t len) {
    const Iron_Program *program = iron_borrow_structural_program();
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        const char *n = is_global_decl(d) ? global_name(d) : NULL;
        /* (Two globals of one name in a program are an error, E0201.) */
        if (n && d->span.filename && strlen(n) == len && memcmp(n, name, len) == 0 &&
            (iron_origin_in_slice() ? !iron_origin_is_standard(d->span.filename)
                                    : strcmp(d->span.filename, file) == 0))
            return d;
    }
    return NULL;
}

/* For the `//iron:clashes` line, which borrow_structural.c writes and reads
 * (#1770): the types and the names of a stub are spelled as in a list of
 * changes. */
bool iron_borrow_stub_type_text(Iron_StrBuf *sb, const Iron_Type *t, Iron_Arena *arena,
                                const char ***types) {
    return changes_type(sb, t, arena, types);
}

bool iron_borrow_stub_type_read(const char *file, const char **at, const Iron_Type **out) {
    return read_type(stub_types(file), at, out);
}

const Iron_Node *iron_borrow_stub_global(const char *file, const char *name, size_t len) {
    return stub_global(file, name, len);
}

Iron_Arena *iron_borrow_stub_arena(void) { return stub_arena(); }

/* The signature of method `m` of the interface `iface` the stub `file`
 * declares, or NULL. */
static const Iron_Node *stub_signature(const char *file, const char *iface, size_t ilen,
                                       const char *m, size_t mlen) {
    const Iron_Program *program = iron_borrow_structural_program();
    int total = program ? program->decl_count + program->prelude_decl_count : 0;
    for (int i = 0; i < total; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_INTERFACE_DECL || !d->span.filename) continue;
        const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)d;
        if (!id->name || strlen(id->name) != ilen || memcmp(id->name, iface, ilen) != 0 ||
            (!iron_origin_in_slice() && strcmp(d->span.filename, file) != 0))
            continue;
        for (int k = 0; k < id->method_count; k++) {
            const Iron_Node *sig = id->method_sigs[k];
            const char *name = sig && sig->kind == IRON_NODE_FUNC_DECL
                                   ? ((const Iron_FuncDecl *)sig)->name : NULL;
            if (name && strlen(name) == mlen && memcmp(name, m, mlen) == 0) return sig;
        }
    }
    return NULL;
}

/* The text after `word` of the `//iron:WORD` directive of `decl`; NULL when
 * it has none or more than one. */
static const char *stub_line_of(const Iron_Node *decl, const char *word) {
    const Iron_Directive *dirs = NULL;
    int count = 0;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        dirs = ((const Iron_FuncDecl *)decl)->directives;
        count = ((const Iron_FuncDecl *)decl)->directive_count;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        dirs = ((const Iron_MethodDecl *)decl)->directives;
        count = ((const Iron_MethodDecl *)decl)->directive_count;
    }
    const char *found = NULL;
    size_t len = strlen(word);
    for (int i = 0; i < count; i++) {
        const char *v = dirs[i].value;
        if (dirs[i].trailing || !dirs[i].key || strcmp(dirs[i].key, "iron") != 0 || !v) continue;
        if (strncmp(v, word, len) != 0 || (v[len] != ' ' && v[len] != '\t')) continue;
        if (found) return NULL;
        found = v + len;
    }
    return found;
}

static const char *changes_directive(const Iron_Node *decl) {
    return stub_line_of(decl, "changes");
}

/* The text of the `//iron:clashes` line of `decl`: one line, or the parts
 * `1/N`, `2/N` ... of a long one in their order (a comment is cut at 8 KB,
 * clashes_write). NULL when it has none. "?", which no reader takes, for a
 * line with nothing on it, one stated twice and parts that are not all
 * there: what is missing would be taken for "holds nothing". */
static const char *clashes_directive(const Iron_Node *decl) {
    static const char k_bad[] = "?";
    const Iron_Directive *dirs = NULL;
    int count = 0;
    if (decl->kind == IRON_NODE_FUNC_DECL) {
        dirs = ((const Iron_FuncDecl *)decl)->directives;
        count = ((const Iron_FuncDecl *)decl)->directive_count;
    } else if (decl->kind == IRON_NODE_METHOD_DECL) {
        dirs = ((const Iron_MethodDecl *)decl)->directives;
        count = ((const Iron_MethodDecl *)decl)->directive_count;
    }
    const char *one = NULL;
    int found = 0, total = 0;
    Iron_StrBuf joined;
    memset(&joined, 0, sizeof(joined));
    for (int i = 0; i < count; i++) {
        const char *v = dirs[i].value;
        if (dirs[i].trailing || !dirs[i].key || strcmp(dirs[i].key, "iron") != 0 || !v) continue;
        if (strncmp(v, "clashes", 7) != 0 || (v[7] && v[7] != ' ' && v[7] != '\t')) continue;
        v += 7;
        while (*v == ' ' || *v == '\t') v++;
        found++;
        if (found == 1) one = *v ? v : k_bad;
        if (*v < '0' || *v > '9') {
            if (total) { iron_strbuf_free(&joined); return k_bad; }
            continue;
        }
        if (found > 1 && !total) return k_bad;
        ptrdiff_t kept = hmgeti(g_joined_lines, decl);
        if (kept >= 0) return g_joined_lines[kept].value;
        char *end = NULL;
        long part = strtol(v, &end, 10);
        long of = *end == '/' ? strtol(end + 1, &end, 10) : 0;
        if (part != found || of < 2 || of > 100000 || (total && of != total) || *end != ' ') {
            if (total) iron_strbuf_free(&joined);
            return k_bad;
        }
        if (!total) joined = iron_strbuf_create(16384);
        else iron_strbuf_append(&joined, " ", 1);
        total = (int)of;
        while (*end == ' ') end++;
        iron_strbuf_append(&joined, end, strlen(end));
    }
    if (total) {
        const char *text = k_bad;
        if (found == total) {
            const char *got = iron_strbuf_get(&joined);
            text = iron_arena_strdup(stub_arena(), got, strlen(got));
        }
        iron_strbuf_free(&joined);
        hmput(g_joined_lines, decl, text);
        return text;
    }
    return found > 1 ? k_bad : one;
}

const char *iron_borrow_stub_clashes_line(const Iron_Node *decl) {
    const char *file = decl ? decl->span.filename : NULL;
    if (!file || !iron_borrow_is_library_stub(file) || iron_borrow_stub_unreadable(file) ||
        iron_stub_borrow_version(file) < 11)
        return NULL;
    return clashes_directive(decl);
}

/* A function whose list does not say what it lends: any place, while any
 * function it is given runs. */
static void add_unknown_lend(Iron_OperandWrite **found) {
    Iron_OperandWrite w;
    memset(&w, 0, sizeof(w));
    w.kind = IRON_OPW_LENDS;
    w.base = IRON_OPW_ALL;
    w.index = -1;
    add_write(found, &w);
}

/* What the function holds while it makes a change is not known: anything,
 * under any change. */
static void add_unknown_held(Iron_OperandWrite **found) {
    Iron_OperandWrite w;
    memset(&w, 0, sizeof(w));
    w.kind = IRON_OPW_HELD;
    w.base = IRON_OPW_ALL;
    w.own = true;
    add_write(found, &w);
}

static void add_unknown_passes(Iron_OperandWrite **found) {
    Iron_OperandWrite w;
    any_passed(&w, (Iron_Span){0});
    add_write(found, &w);
}

static bool has_higher_param(const Iron_Node *decl);

/* The list a declaration of a library stub states, into `found`; false
 * when it states none that can be read. */
static bool stub_changes(const Iron_Node *decl, Iron_OperandWrite **found) {
    const char *file = decl->span.filename;
    if (!file || iron_borrow_stub_unreadable(file) || iron_stub_borrow_version(file) < 7) return false;
    /* Format 7 has no `lends` item: what a function of such a stub lends
     * while it runs a function it is given is not known. */
    bool lends_stated = iron_stub_borrow_version(file) >= 8;
    /* Format 8 has `all` alone: whether the function changes something far
     * from what it is given is not stated, so it may. */
    bool far_stated = iron_stub_borrow_version(file) >= 9;
    /* Format 9 has no `held` item: what a function that is given a view
     * holds under it while it makes a change is not known. */
    bool held_stated = iron_stub_borrow_version(file) >= 10 || !has_view_param(decl);
    /* Format 11 has no `passes` item: what a function that takes a function
     * of functions gives that one is not known. */
    bool passes_stated = iron_stub_borrow_version(file) >= 12 || !has_higher_param(decl);
    const char *s = changes_directive(decl);
    if (!s) return false;
    while (*s == ' ' || *s == '\t') s++;
    if (strcmp(s, "none") == 0) {
        if (!lends_stated) add_unknown_lend(found);
        if (!held_stated) add_unknown_held(found);
        if (!passes_stated) add_unknown_passes(found);
        return true;
    }
    if (!*s || (!lends_stated && strcmp(s, "all") == 0)) return false;
    const StubTypes *st = stub_types(file);
    Iron_OperandWrite *list = NULL;
    bool ok = true;
    /* `all`, then what it changes far from what it is given (format 9) and
     * what it lends. */
    bool all = false;
    if (starts(&s, "all")) {
        Iron_OperandWrite w;
        memset(&w, 0, sizeof(w));
        w.kind = IRON_OPW_ALL;
        w.listed = far_stated;
        arrput(list, w);
        all = true;
        if (*s && *s != ' ' && *s != '\t') ok = false;
        while (*s == ' ' || *s == '\t') s++;
    }
    const Iron_OperandWrite *pending = NULL;
    while (ok && *s) {
        Iron_OperandWrite w;
        memset(&w, 0, sizeof(w));
        bool place = true;
        bool lend = false;
        /* `while=CHANGE`: the change the next item, a `held`, is held under. */
        bool during = held_stated && strncmp(s, "while=", 6) == 0;
        if (during) s += 6;
        if (during && starts(&s, "all")) {
            w.kind = IRON_OPW_ALL;
            place = false;
        } else if (held_stated && !during && (starts(&s, "held_address") || starts(&s, "held"))) {
            /* `held(o)` or `held(l)`, then `any` or a place. */
            lend = true;
            w.kind = IRON_OPW_HELD;
            w.by_address = s[-2] == 's';
            w.during = pending;
            pending = NULL;
            if (s[0] == '(' && (s[1] == 'o' || s[1] == 'l') && s[2] == ')') {
                w.own = s[1] == 'o';
                s += 3;
            } else {
                ok = false;
            }
            if (ok && starts(&s, "any")) {
                w.base = IRON_OPW_ALL;
                w.by_address = false;
                place = false;
            } else if (ok && starts(&s, "self")) {
                w.base = IRON_OPW_SELF;
            } else if (ok && starts(&s, "param")) {
                w.base = IRON_OPW_PARAM;
                ok = read_index(&s, &w.base_index);
            } else if (ok && starts(&s, "global")) {
                w.base = IRON_OPW_GLOBAL;
                const char *close = *s == '(' ? strchr(s, ')') : NULL;
                if (!close || close == s + 1) { ok = false; break; }
                w.global = stub_global(file, s + 1, (size_t)(close - s - 1));
                s = close + 1;
            } else if (ok && starts(&s, "handle")) {
                w.base = IRON_OPW_HANDLE;
                ok = read_type(st, &s, &w.pointee) && w.pointee;
            } else {
                ok = false;
            }
        } else if (held_stated && !during && starts(&s, "gives")) {
            /* `gives(N:S)` and a place, or `gives(_)any`. */
            lend = true;
            w.kind = IRON_OPW_GIVES;
            w.index = w.slot = -1;
            /* (A stub does not say what else the call gives.) */
            w.beside = true;
            if (s[0] == '(' && s[1] == '_' && s[2] == ')') {
                s += 3;
            } else if (*s == '(') {
                char *end = NULL;
                long a = strtol(s + 1, &end, 10);
                long b = end && *end == ':' ? strtol(end + 1, &end, 10) : -1;
                if (!end || *end != ')' || a < 0 || b < 0 || a > 255 || b > 255) { ok = false; break; }
                w.index = (int)a;
                w.slot = (int)b;
                s = end + 1;
            } else {
                ok = false;
            }
            if (ok && starts(&s, "any")) {
                w.base = IRON_OPW_ALL;
                w.index = w.slot = -1;
                place = false;
            } else if (ok && starts(&s, "self")) {
                w.base = IRON_OPW_SELF;
            } else if (ok && starts(&s, "param")) {
                w.base = IRON_OPW_PARAM;
                ok = read_index(&s, &w.base_index);
            } else if (ok && starts(&s, "global")) {
                w.base = IRON_OPW_GLOBAL;
                const char *close = *s == '(' ? strchr(s, ')') : NULL;
                if (!close || close == s + 1) { ok = false; break; }
                w.global = stub_global(file, s + 1, (size_t)(close - s - 1));
                s = close + 1;
            } else if (ok && starts(&s, "handle")) {
                w.base = IRON_OPW_HANDLE;
                ok = read_type(st, &s, &w.pointee) && w.pointee;
            } else {
                ok = false;
            }
        } else if (passes_stated && !during && starts(&s, "passes")) {
            /* `passes(N:S)` or `passes(N:_)`, then `param(M)` or `any`;
             * `passes(_)any`. (A stub does not say which call: the group
             * is that of every view the library gives.) */
            lend = true;
            place = false;
            w.kind = IRON_OPW_PASSES;
            w.index = w.slot = -1;
            w.base = IRON_OPW_ALL;
            if (s[0] == '(' && s[1] == '_' && s[2] == ')') {
                s += 3;
            } else if (*s == '(') {
                char *end = NULL;
                long a = strtol(s + 1, &end, 10), b = -1;
                if (!end || *end != ':' || a < 0 || a > 255) { ok = false; break; }
                if (end[1] == '_') end += 2;
                else {
                    b = strtol(end + 1, &end, 10);
                    if (b < 0 || b > 255) { ok = false; break; }
                }
                if (!end || *end != ')') { ok = false; break; }
                w.index = (int)a;
                w.slot = (int)b;
                s = end + 1;
            } else {
                ok = false;
            }
            if (ok && starts(&s, "any")) {
                w.base = IRON_OPW_ALL;
            } else if (ok && w.index >= 0 && starts(&s, "param")) {
                w.base = IRON_OPW_PARAM;
                ok = read_index(&s, &w.base_index);
            } else {
                ok = false;
            }
        } else if (lends_stated && (starts(&s, "lends_address") || starts(&s, "lends"))) {
            /* `lends(N)` or `lends(_)`, then `any` or a place. */
            lend = true;
            w.kind = IRON_OPW_LENDS;
            /* The word just read ends in `lends` or in `address`. */
            w.by_address = s[-2] == 's';
            w.index = -1;
            if (s[0] == '(' && s[1] == '_' && s[2] == ')') s += 3;
            else ok = read_index(&s, &w.index);
            if (ok && starts(&s, "any")) {
                w.base = IRON_OPW_ALL;
                w.by_address = false;
                place = false;
            } else if (ok && starts(&s, "self")) {
                w.base = IRON_OPW_SELF;
            } else if (ok && starts(&s, "param")) {
                w.base = IRON_OPW_PARAM;
                ok = read_index(&s, &w.base_index);
            } else if (ok && starts(&s, "global")) {
                w.base = IRON_OPW_GLOBAL;
                const char *close = *s == '(' ? strchr(s, ')') : NULL;
                if (!close || close == s + 1) { ok = false; break; }
                w.global = stub_global(file, s + 1, (size_t)(close - s - 1));
                s = close + 1;
            } else if (ok && starts(&s, "handle")) {
                w.base = IRON_OPW_HANDLE;
                ok = read_type(st, &s, &w.pointee) && w.pointee;
            } else {
                ok = false;
            }
        } else if (all && !far_stated && !during) {
            ok = false;
        } else if (all && !during && starts(&s, "unlisted")) {
            /* More than the items say. */
            list[0].listed = false;
            if (*s && *s != ' ' && *s != '\t') ok = false;
            while (*s == ' ' || *s == '\t') s++;
            continue;
        } else if (starts(&s, "globals")) {
            w.kind = IRON_OPW_GLOBALS;
            place = false;
        } else if (starts(&s, "blocks")) {
            w.kind = IRON_OPW_BLOCKS;
            place = false;
        } else if (starts(&s, "calls")) {
            w.kind = IRON_OPW_CALLS;
            place = false;
            const char *close = *s == '(' ? strchr(s, ')') : NULL;
            const char *dot = close ? memchr(s, '.', (size_t)(close - s)) : NULL;
            if (!dot || dot == s + 1 || close == dot + 1) { ok = false; break; }
            for (const char *c = s + 1; ok && c < close; c++) ok = c == dot || word_char(*c);
            if (!ok) break;
            w.global = stub_signature(file, s + 1, (size_t)(dot - s - 1), dot + 1,
                                      (size_t)(close - dot - 1));
            s = close + 1;
            /* An interface the stub does not declare has no implementation
             * outside the library. */
            if (!w.global) {
                if (*s && *s != ' ' && *s != '\t') ok = false;
                while (*s == ' ' || *s == '\t') s++;
                continue;
            }
        } else if (starts(&s, "runs")) {
            w.kind = IRON_OPW_UNKNOWN;
            w.index = -1;
            if (*s == '(') ok = read_index(&s, &w.index);
            place = false;
        } else if (starts(&s, "self")) {
            w.kind = IRON_OPW_SELF;
        } else if (starts(&s, "param")) {
            w.kind = IRON_OPW_PARAM;
            ok = read_index(&s, &w.index);
        } else if (starts(&s, "global")) {
            w.kind = IRON_OPW_GLOBAL;
            const char *close = *s == '(' ? strchr(s, ')') : NULL;
            if (!close || close == s + 1) { ok = false; break; }
            w.global = stub_global(file, s + 1, (size_t)(close - s - 1));
            /* (A private global: the consumer has no declaration of it, and
             * a function of the library may hold a view of it all the same
             * while it runs another one, #1770.) */
            if (!w.global && !(close == s + 2 && s[1] == '_'))
                w.hidden = iron_arena_strdup(stub_arena(), s + 1, (size_t)(close - s - 1));
            s = close + 1;
        } else if (starts(&s, "handle")) {
            w.kind = IRON_OPW_HANDLE;
            ok = read_type(st, &s, &w.pointee) && w.pointee;
        } else {
            ok = false;
        }
        if (!ok) break;
        if (place) {
            /* `{T}` alone, or `{T}` and a step, up to the next item. */
            const Iron_Type *t = NULL;
            ok = read_type(st, &s, &t);
            if (ok && *s != '.' && *s != '[') {
                w.types[0] = t;
            } else {
                while (ok) {
                    if (w.depth >= STEPS) { ok = false; break; }
                    w.types[w.depth] = t;
                    if (s[0] == '[' && s[1] == ']') {
                        w.steps[w.depth++] = NULL;
                        s += 2;
                    } else if (*s == '.' && word_char(s[1])) {
                        const char *e = s + 1;
                        while (word_char(*e)) e++;
                        w.steps[w.depth++] = iron_arena_strdup(stub_arena(), s + 1, (size_t)(e - s - 1));
                        if (!w.steps[w.depth - 1]) ok = false;
                        s = e;
                    } else {
                        ok = false;
                    }
                    if (!ok || *s != '{') break;
                    ok = read_type(st, &s, &t);
                }
            }
            /* `*`: anything under it; `+`: a list that is only added to. */
            if (ok && (!lend || w.kind == IRON_OPW_GIVES || w.kind == IRON_OPW_HELD) && *s == '*') {
                w.opaque = true;
                s++;
            }
            if (ok && !lend && *s == '+') { w.adds = true; s++; }
            if (ok && (!lend || w.kind == IRON_OPW_LENDS || w.kind == IRON_OPW_HELD) && *s == '~') { w.drops = true; s++; }
        }
        /* An item ends at a space or at the end of the line. */
        if (ok && *s && *s != ' ' && *s != '\t') ok = false;
        while (*s == ' ' || *s == '\t') s++;
        if (ok && (int)arrlen(list) >= WRITES_MAX + COVERED_MAX + LENDS_MAX + HELD_MAX + GIVES_MAX + PASSES_MAX + 3 * DROPS_MAX + 1)
            ok = false;
        if (ok && during) {
            /* Kept for the item that follows. */
            pending = during_intern(&w);
            if (!pending) ok = false;
            continue;
        }
        /* A place in one an earlier item names: the library's build kept
         * it under that item (Iron_OperandWrite.covered), for a loop over
         * the list. */
        for (int i = 0; ok && !lend && place && !w.covered && i < (int)arrlen(list); i++) {
            const Iron_OperandWrite *o = &list[i];
            if (o->kind != w.kind || o->covered || o->index != w.index || o->global != w.global ||
                o->depth >= w.depth ||
                (o->kind == IRON_OPW_HANDLE && !iron_type_equals(o->pointee, w.pointee)) ||
                (o->kind == IRON_OPW_GLOBAL && !o->global &&
                 !(o->types[0] && w.types[0] && iron_type_equals(o->types[0], w.types[0]))))
                continue;
            bool prefix = true;
            for (int k = 0; prefix && k < o->depth; k++) prefix = step_eq(o->steps[k], w.steps[k]);
            w.covered = prefix;
        }
        if (ok) arrput(list, w);
    }
    /* As the library's build listed them: no item is merged into another. */
    if (pending) ok = false;   /* a change with no `held` after it */
    for (int i = 0; ok && i < (int)arrlen(list); i++) arrput(*found, list[i]);
    arrfree(list);
    if (ok && !lends_stated) add_unknown_lend(found);
    if (ok && !held_stated) add_unknown_held(found);
    if (ok && !passes_stated) add_unknown_passes(found);
    return ok;
}

/* Did the build of the library whose stub is `file` count what `d` does
 * in its own lists? A declaration of that stub with no body here, which is
 * the library's code. One with a body under the stub's name is not: an
 * instance of a generic type of the library made for this program, the
 * copy of an interface's default method in a type of this program. */
static bool stated_by(const Iron_Node *d, const char *file) {
    /* In a slice, all of the program: what is not as it was when the list was
     * written has made the list's own file one of those in full. */
    if (iron_origin_in_slice())
        return d->span.filename && !iron_origin_is_standard(d->span.filename);
    if (!d->span.filename || strcmp(d->span.filename, file) != 0) return false;
    return iron_borrow_decl_is_foreign(d) || is_stub_blocks(d);
}

/* The declarations of this program that stand behind the `calls` and
 * `blocks` items of a stub declaration's list: implementations and blocks
 * that are not in the stub itself (stb_ds, appended). */
static void stub_far(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                     const Iron_OperandWrite *list, const Iron_Node ***impls,
                     const Iron_Node ***blocks) {
    const char *file = decl->span.filename;
    bool all_blocks = false;
    for (int i = 0; i < (int)arrlen(list); i++) {
        if (list[i].kind == IRON_OPW_BLOCKS) all_blocks = true;
        if (list[i].kind != IRON_OPW_CALLS || !list[i].global) continue;
        const Iron_Node **found = NULL;
        iron_borrow_operand_implementations(table, list[i].global, &found);
        for (int k = 0; k < (int)arrlen(found); k++)
            if (!stated_by(found[k], file)) arrput(*impls, found[k]);
        arrfree(found);
    }
    if (!all_blocks) return;
    read_blocks();
    for (int i = 0; i < (int)shlen(g_blocks); i++) {
        for (int k = 0; k < (int)arrlen(g_blocks[i].value); k++) {
            const Iron_Node *b = g_blocks[i].value[k];
            if (!stated_by(b, file)) arrput(*blocks, b);
        }
    }
}

static bool is_stub_function(const Iron_Node *decl) {
    return decl && decl->span.filename && iron_borrow_is_library_stub(decl->span.filename) &&
           (decl->kind == IRON_NODE_FUNC_DECL || decl->kind == IRON_NODE_METHOD_DECL);
}

void iron_borrow_operand_stub_edges(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                    const Iron_Node ***out) {
    if (!is_stub_function(decl)) return;
    Iron_OperandWrite *list = NULL;
    if (stub_changes(decl, &list)) stub_far(table, decl, list, out, out);
    arrfree(list);
}

/* What the program around a stub declaration adds to the list it states. */
static void stub_far_changes(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                             Iron_OperandWrite **found) {
    const Iron_Node **impls = NULL, **blocks = NULL;
    Iron_OperandWrite *stated = NULL;
    for (int i = 0; i < (int)arrlen(*found); i++) arrput(stated, (*found)[i]);
    stub_far(table, decl, stated, &impls, &blocks);
    arrfree(stated);
    WriteSink sink = { table, decl, found };
    for (int i = 0; i < (int)arrlen(blocks); i++)
        callee_changes(NULL, table, decl, blocks[i], true, write_sink, &sink);
    for (int i = 0; i < (int)arrlen(impls); i++) {
        const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(impls[i]);
        for (int k = 0; k < (int)arrlen(ws); k++) {
            Iron_OperandWrite w = ws[k];
            /* Its receiver and its `var` arguments are places of the
             * library's choosing. */
            if (w.kind == IRON_OPW_SELF || w.kind == IRON_OPW_PARAM) {
                memset(&w, 0, sizeof(w));
                w.kind = IRON_OPW_ALL;
            } else if (w.kind == IRON_OPW_UNKNOWN) {
                w.index = -1;
            } else if (w.kind == IRON_OPW_LENDS) {
                /* Which function the library gives it, and for which
                 * receiver, the stub does not say. */
                memset(&w, 0, sizeof(w));
                w.kind = IRON_OPW_LENDS;
                w.base = IRON_OPW_ALL;
                w.index = -1;
            } else if (w.kind == IRON_OPW_HELD) {
                /* Nor which view. */
                memset(&w, 0, sizeof(w));
                w.kind = IRON_OPW_HELD;
                w.base = IRON_OPW_ALL;
                w.own = true;
            } else if (w.kind == IRON_OPW_GIVES) {
                memset(&w, 0, sizeof(w));
                w.kind = IRON_OPW_GIVES;
                w.base = IRON_OPW_ALL;
                w.index = w.slot = -1;
                w.group = -1;
                w.beside = true;
            } else if (w.kind == IRON_OPW_PASSES) {
                any_passed(&w, (Iron_Span){0});
            }
            add_write(found, &w);
        }
    }
    arrfree(impls);
    arrfree(blocks);
}

void iron_borrow_operand_write_summary(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                       Iron_OperandWrite **found) {
    const Iron_BorrowSummary *s = iron_borrow_summary_of(table, decl);
    Iron_Node **params;
    int count, recv;
    decl_params(decl, &params, &count, &recv);
    Iron_OperandWrite w;
    /* A declaration of a library stub: the list its library's build wrote
     * above it, which is everything the function changes. Without one it
     * may change anything: its summary does not say what it writes through
     * a handle, runs out of a field or ends (#1635). */
    if (is_stub_function(decl)) {
        s = NULL;
        if (stub_changes(decl, found)) {
            stub_far_changes(table, decl, found);
        } else {
            arrsetlen(*found, 0);
            memset(&w, 0, sizeof(w));
            w.kind = IRON_OPW_ALL;
            add_write(found, &w);
            add_unknown_lend(found);
            if (has_view_param(decl)) add_unknown_held(found);
            if (has_higher_param(decl)) add_unknown_passes(found);
        }
    }
    for (int i = -1; s && i < count; i++) {
        if (i >= 0 && i < recv) continue;
        int slot = i < 0 ? iron_borrow_summary_self_slot(s) : iron_borrow_summary_slot(s, decl, i);
        if (slot < 0 || !iron_borrow_summary_writes_slot(s, slot)) continue;
        const Iron_BorrowParamSummary *ps = iron_borrow_summary_param(s, slot);
        memset(&w, 0, sizeof(w));
        w.kind = i < 0 ? IRON_OPW_SELF : IRON_OPW_PARAM;
        w.index = i < 0 ? 0 : i;
        w.cause = ps->cause[IRON_BORROW_FACT_RESTRUCTURES];
        /* A method cannot replace its receiver: what one called through an
         * interface changes, it changes in the value that is there. */
        w.inside = i < 0 && iron_borrow_operand_is_signature(decl);
        add_write(found, &w);
    }
    /* The signature of an interface method: its summary names a global
     * its implementations write, and their lists say how. Where every
     * list that names the global itself says it is a list that is only
     * added to, the entry made here says so too (#2288): it comes first,
     * and would otherwise answer "it may release what it holds" for them. */
    Iron_OperandWrite *theirs = NULL;
    if (s && s->written_global_count > 0 && iron_borrow_operand_is_signature(decl)) {
        const Iron_Node **sig_impls = NULL;
        iron_borrow_operand_implementations(table, decl, &sig_impls);
        for (int i = 0; i < (int)arrlen(sig_impls); i++) {
            const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(sig_impls[i]);
            for (int k = 0; k < (int)arrlen(ws); k++)
                if (ws[k].kind == IRON_OPW_GLOBAL || ws[k].kind == IRON_OPW_ALL ||
                    ws[k].kind == IRON_OPW_GLOBALS)
                    add_write(&theirs, &ws[k]);
        }
        arrfree(sig_impls);
    }
    for (int i = 0; s && i < s->written_global_count; i++) {
        const Iron_BorrowGlobal *g = &s->written_globals[i];
        memset(&w, 0, sizeof(w));
        /* A global the program cannot see is one of those it cannot name. */
        w.kind = is_global_decl(g->decl) ? IRON_OPW_GLOBAL : IRON_OPW_GLOBALS;
        w.global = is_global_decl(g->decl) ? g->decl : NULL;
        for (int k = 0; w.global && k < (int)arrlen(theirs); k++) {
            const Iron_OperandWrite *o = &theirs[k];
            if (o->kind == IRON_OPW_ALL || o->kind == IRON_OPW_GLOBALS) { w.adds = false; break; }
            if (o->global == w.global && o->depth == 0 && !o->covered) w.adds = o->adds;
        }
        add_write(found, &w);
    }
    arrfree(theirs);
    if (s && s->writes_globals) {
        memset(&w, 0, sizeof(w));
        w.kind = IRON_OPW_GLOBALS;
        add_write(found, &w);
    }
    /* A function it is given and runs. */
    for (int i = recv; s && i < count; i++) {
        int slot = iron_borrow_summary_slot(s, decl, i);
        const Iron_Param *pm = params[i] && params[i]->kind == IRON_NODE_PARAM
                                   ? (const Iron_Param *)params[i] : NULL;
        /* Code without a body is taken to run every function it is given. */
        bool runs = slot >= 0 && iron_borrow_summary_param(s, slot)->calls;
        if (!runs && pm && (!pm->resolved_type || is_func_type(pm->resolved_type)) &&
            iron_borrow_decl_is_foreign(decl))
            runs = true;
        if (!runs) continue;
        memset(&w, 0, sizeof(w));
        w.kind = IRON_OPW_UNKNOWN;
        w.index = i;
        add_write(found, &w);
    }
    /* The signature of an interface method: what each implementation does. */
    const Iron_Node **impls = NULL;
    iron_borrow_operand_implementations(table, decl, &impls);
    for (int i = 0; i < (int)arrlen(impls); i++) {
        const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(impls[i]);
        Iron_Node **iparams;
        int icount, irecv;
        decl_params(impls[i], &iparams, &icount, &irecv);
        for (int k = 0; k < (int)arrlen(ws); k++) {
            w = ws[k];
            /* An index counts the implementation's parameters, its `self`
             * included; the signature has no `self`. The same argument is
             * the same distance past the receiver in both. */
            if ((w.kind == IRON_OPW_PARAM || w.kind == IRON_OPW_UNKNOWN ||
                 w.kind == IRON_OPW_LENDS || w.kind == IRON_OPW_GIVES || w.kind == IRON_OPW_PASSES) &&
                w.index >= irecv)
                w.index = w.index - irecv + recv;
            if (is_note(w.kind) && w.base == IRON_OPW_PARAM && w.base_index >= irecv)
                w.base_index = w.base_index - irecv + recv;
            if (w.kind == IRON_OPW_HELD && w.during && irecv != recv &&
                (w.during->kind == IRON_OPW_PARAM || w.during->kind == IRON_OPW_UNKNOWN) &&
                w.during->index >= irecv) {
                Iron_OperandWrite d = *w.during;
                d.index = d.index - irecv + recv;
                w.during = during_intern(&d);
            }
            add_write(found, &w);
        }
    }
    arrfree(impls);
}

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node          ***out;
} EdgeWalk;

static bool edge_visit(Iron_Visitor *v, Iron_Node *n) {
    EdgeWalk *w = v->ctx;
    const Iron_Node *callee = n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
                                      n->kind == IRON_NODE_CONSTRUCT
                                  ? iron_borrow_callee_of(w->table, n) : NULL;
    if (callee) arrput(*w->out, callee);
    iron_borrow_operand_write_edges(w->table, n, w->out);
    return true;
}

void iron_borrow_operand_write_edges(const Iron_BorrowSummaries *table, Iron_Node *n,
                                     const Iron_Node ***out) {
    if (is_expression(n)) {
        const Iron_Node **blocks = blocks_of(((const Iron_ExprNode *)n)->resolved_type);
        for (int i = 0; i < (int)arrlen(blocks); i++) arrput(*out, blocks[i]);
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return;
    const Iron_Node *callee = iron_borrow_call_target(table, n);
    if (callee && callee != iron_borrow_callee_of(table, n)) arrput(*out, callee);
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    for (int i = 0; i < argc; i++) {
        const Iron_Node *fn = args[i] ? val_function(args[i]) : NULL;
        if (fn) arrput(*out, fn);
    }
    /* A `val` that names a function, called. */
    const Iron_Node *fn = !callee && n->kind == IRON_NODE_CALL ? val_function(((const Iron_CallExpr *)n)->callee) : NULL;
    if (fn) arrput(*out, fn);
    /* The lambda of a global, called: what it calls. */
    const Iron_Node *target = !callee && n->kind == IRON_NODE_CALL ? ((const Iron_CallExpr *)n)->callee : NULL;
    const Iron_Node *lambda = target && global_lambda(target) ? held_lambda(target) : NULL;
    static _Thread_local int depth;
    if (!lambda || !((const Iron_LambdaExpr *)lambda)->body || depth >= 5) return;
    depth++;
    EdgeWalk w = { table, out };
    Iron_Visitor v = { &w, edge_visit, NULL };
    iron_ast_walk(((const Iron_LambdaExpr *)lambda)->body, &v);
    depth--;
}

/* ── Holds ───────────────────────────────────────────────────────────────── */

typedef enum { HELD_NOT, HELD_VALUE, HELD_ADDRESS } Held;

typedef struct {
    Held             how;
    Path             path;
    const Iron_Node *expr;
    /* Held by a callee that is running when the change is made: it may
     * have read an element before the element is replaced. */
    bool             during;
    /* The place lies in an interface value that an `is` test narrowed, and
     * the call uses it there: the interface value is the first `narrowed`
     * steps of the path (mark_narrowed). 0: no such place. */
    int              narrowed;
    /* Of a place a callee lends that its list does not name in full: it may
     * lie in such an interface value (`narrowed` is 1). */
    bool             unnamed;
    /* Not an operand of the call: a place the callee `lender` lends to a
     * call of its own while it runs a function this call gives it (#1534). */
    const Iron_Node *lender;
    Iron_Span        lent_at;
    /* Of such a place, when the callee was given a part of a value and
     * not a variable (`visit(n.kids[i], f)`): the type of that argument
     * and the number of steps the callee's entry adds to it. The function
     * that makes the call lends "those steps of some value of that type"
     * to its own callers (lend_note). */
    const Iron_Type *part_of;
    int              tail;
    /* `round`: the element the variable of a `for` loop is a copy of the
     * bytes of (#2135). A change counts when it reaches the element of the
     * outermost loop the variable is read out of, which is the first
     * `round_min` steps of the path: the list above it is the affair of
     * the pin of the loop and of the rule that reads what is done to a
     * list. What lies behind a growable list stored in the element is not
     * in the copy, which has the header of that list and reads its buffer
     * where it is now (steps_meet). */
    bool             round;
    int              round_min;
    /* The outermost loop is over an array of fixed size or a bounded
     * vector: no pin stands for it, so a change of it, or of a place around
     * it, that may release what it holds ends the element as well (#2288).
     * One that only adds to a list (Path.adds) moves nothing the variable
     * refers to: a bounded vector that is pushed to, a list on the way to
     * the array that grows. */
    bool             round_unpinned;
    /* The loop itself is over an array of fixed size or a bounded vector:
     * it walks the bytes it copied when it started, so an element that is
     * ended in one round is read, as it was, by the rounds after it. A
     * loop over a list reads its buffer anew at each round. */
    bool             round_copied;
    /* Held against a change that is known to end a value with a `drop`
     * block, which stops the program, and against nothing else: the operand
     * (#2581) or the element owns no memory, or the loop is over a list of the variable of an outer
     * one (what frees memory there is #2856). What a function value may do
     * is not such a change (#4240). */
    bool             ends_only;
    /* The operand is a view of a list, an array or a String that lies
     * behind a `shared` handle (#2674): `path` is that handle, the one
     * nearest to what the view is of, held as the handle itself is when it
     * is the operand. A view retains nothing, so the object lives for as
     * long as the place the handle was read out of keeps it. */
    const Iron_Node *view_through;
    /* A place a callee holds, placed here through a view the call gives
     * (#2734): the generated code keeps nothing reached through a view, so
     * what a function value may do to it is not left to that (later_sink). */
    bool             via_view;
    /* Held, as far as anything says, by a function nothing is known of
     * that is given a view of the place (unknown_function_holds). */
    bool             by_unknown;
} Hold;

static bool is_shared_local(const Operands *c, const Path *p) {
    return p->root && shared_has(c, p->root);
}

/* A `val` global read without crossing a pointer or a handle: nothing
 * assigns it. */
static bool is_constant_global(const Path *p) {
    const Iron_Node *d = p->decl;
    return d && d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->is_global && p->handle < 0;
}

/* A place in the storage of a `val`, or of a parameter passed by value, no
 * pointer or handle crossed. Nothing changes it while the name is in
 * scope, whoever shares it: it is not assigned, a method that changes it is
 * E0235, a pointer to it is read-only (E0234). (The caller's place behind
 * the parameter is held by the caller.) */
static bool is_fixed_place(const Path *p) {
    const Iron_Node *d = p->decl;
    if (!d || !p->root || p->self || p->cut || p->handle >= 0) return false;
    if (d->kind == IRON_NODE_VAL_DECL) return true;
    if (d->kind != IRON_NODE_PARAM) return false;
    const Iron_Param *pm = (const Iron_Param *)d;
    const Iron_Type *t = strip_null(pm->resolved_type);
    return !pm->is_var && !pm->is_mut_receiver && t && t->kind != IRON_TYPE_VIEW &&
           t->kind != IRON_TYPE_PTR;
}

/* Does the place start at a handle a local `val` was given when its object
 * was made (`val a = shared C(1)`), and cross no other one? A `val` names
 * that object for as long as it is in scope. */
static bool in_fresh_object(const Path *p) {
    const Iron_Node *d = p->decl;
    if (!d || !p->root || p->cut || p->handle != 0 || p->depth == 0 ||
        d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->is_global ||
        ((const Iron_ValDecl *)d)->binding_count != 0)
        return false;
    const Iron_Node *init = ((const Iron_ValDecl *)d)->init;
    const Iron_Node *made = init && init->kind == IRON_NODE_RC ? ((const Iron_RcExpr *)init)->inner : NULL;
    const Iron_Type *t = strip_null(p->types[0]);
    return made && t && t->kind == IRON_TYPE_RC && is_expression(made) &&
           !is_handle(((const Iron_ExprNode *)made)->resolved_type);
}

/* Two places in two objects: each starts at the `val` its object was made
 * for. Whatever else names the objects, they are two (#1540). */
static bool in_two_objects(const Path *p, const Path *q) {
    return p->decl != q->decl && in_fresh_object(p) && in_fresh_object(q);
}

static bool is_mutable_global(const Path *p) {
    const Iron_Node *d = p->decl;
    return d && d->kind == IRON_NODE_VAR_DECL && ((const Iron_VarDecl *)d)->is_global;
}

static const Iron_Type *end_type(const Path *p);
static bool only_own_params(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                            const Iron_Node *fn, const Iron_Node *at);

/* Are the steps of the place its own: all of them, or the first ones? */
static const Iron_Type *end_type(const Path *p);
static bool steps_known(const Path *p) { return !p->cut || p->past > 0; }

/* Does the change end a part with a `drop` block of a held value? The place
 * that is changed is the value, or one around it, or lies under it by the
 * steps from `from` on. An element of a list the value owns is such a part:
 * the program stops when one is written while the value is lent. What lies
 * behind a handle, or in a map or a `Box`, is not. */
static bool ends_part(const Path *ch, int from) {
    if (ch->depth <= from) return true;
    for (int k = from; k < ch->depth; k++) {
        const Iron_Type *t = strip_null(ch->types[k]);
        if (!t || is_handle(t) || t->kind == IRON_TYPE_VIEW ||
            (t->kind == IRON_TYPE_OBJECT && (t->object.elem || t->object.elem2)))
            return false;
    }
    return ch->drops || drops_alone(end_type(ch));
}

/* Do the steps of a change, from `cs`, meet those of a held place, from
 * `ps`? `k`: the held place's last unstable step, counted from `ps`. */
static bool steps_meet(const Hold *h, int pfrom, const Path *ch, int cfrom) {
    const Path *p = &h->path;
    int pn = p->depth - pfrom, cn = ch->depth - cfrom;
    int common = pn < cn ? pn : cn;
    for (int i = 0; i < common; i++)
        if (!step_eq(p->steps[pfrom + i], ch->steps[cfrom + i])) return false;
    if (h->how == HELD_ADDRESS) {
        /* The container of the last unstable step, or a place around it. */
        int k = p->unstable - pfrom;
        if (p->cut) return true;
        return k >= 0 && cn <= k && !ch->cut;
    }
    /* An element replaced where it is leaves the list that holds it as
     * it was read: the same buffer, the same length. A fixed array and a
     * bounded vector are read element by element: what was read keeps the
     * element that is released. */
    const Iron_Type *held = strip_null(p->type);
    /* A callee that is running may have read an element before it is
     * replaced: that is harmless only for elements that own no memory
     * (the variable of a loop of the callee is the bytes of the element:
     * a builder in it counts, builder_part). */
    if (cn > pn && !p->cut && !ch->steps[cfrom + pn] && held && held->kind == IRON_TYPE_ARRAY &&
        held->array.size < 0 &&
        (!h->during ||
         (!owns_memory(held->array.elem, 0) && !builder_part(held->array.elem, 0))))
        return false;
    /* A change behind a handle the held value holds is not in the value. */
    if (cn > pn && !p->cut && ch->handle >= p->depth - pfrom + cfrom && ch->handle < ch->depth)
        return false;
    /* Nor is, for the copy of an element a loop variable is, what lies
     * behind a growable list stored in the element: an element of that
     * list, or a place in one (`gs[..].rows[..].name` for `g` of
     * `for g in gs`). The list itself, grown, shrunk or replaced, is. A
     * step whose type is not known is taken to be in the copy. */
    if (h->round && ch->adds) {
        /* A bounded vector that is added to keeps every element where it
         * is, in storage that does not move: the vector the loop is over,
         * one on the way to it, one stored in the element (the variable
         * has its own copy of those bytes). */
        const Iron_Type *added = strip_null(end_type(ch));
        if (added && added->kind == IRON_TYPE_ARRAY && added->array.size >= 0 &&
            added->array.is_bounded)
            return false;
    }
    if (h->round && !p->cut) {
        /* The list the loop is over, or a place around it. */
        if (!ch->cut && !ch->opaque && cn < h->round_min - pfrom &&
            (!h->round_unpinned || ch->adds))
            return false;
        for (int k = cfrom + pn; k < ch->depth; k++) {
            const Iron_Type *from = referred(ch->types[k]);
            if (!ch->steps[k] && from && from->kind == IRON_TYPE_ARRAY && from->array.size < 0)
                return false;
        }
    }
    return h->round || !(h->ends_only || ch->drops) || ends_part(ch, cfrom + pn);
}

/* Does a value of type `t` hold a value of type `u` in memory it owns?
 * `freed`: when the value of type `t` is replaced or ended, which frees
 * what its lists, maps and handles own too; otherwise when it is read as
 * it is, where a list, a map and a handle stay what they were. */
static bool type_holds(const Iron_Type *t, const Iron_Type *u, bool freed, const Iron_Type **seen,
                       int *seen_count) {
    if (!t || !u) return true;
    if (iron_type_equals(t, u)) return true;
    for (int i = 0; i < *seen_count; i++)
        if (seen[i] == t) return false;
    if (*seen_count >= 32) return true;
    seen[(*seen_count)++] = t;
    switch ((int)t->kind) {
        case IRON_TYPE_BOOL: case IRON_TYPE_VOID: case IRON_TYPE_NULL: case IRON_TYPE_PTR:
        case IRON_TYPE_SIMD: case IRON_TYPE_VIEW: case IRON_TYPE_ERROR: case IRON_TYPE_STRING:
        case IRON_TYPE_WEAK_RC:
            return false;
        case IRON_TYPE_NULLABLE:
            return type_holds(t->nullable.inner, u, freed, seen, seen_count);
        case IRON_TYPE_RC:
            return freed && type_holds(t->rc.inner, u, freed, seen, seen_count);
        case IRON_TYPE_ARRAY:
            if (t->array.size < 0 && !freed) return false;
            return type_holds(t->array.elem, u, freed, seen, seen_count);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (type_holds(t->tuple.elem_types[i], u, freed, seen, seen_count)) return true;
            return false;
        case IRON_TYPE_ENUM:
            if (!t->enu.decl) return true;
            if (!t->enu.decl->has_payloads) return false;
            if (!t->enu.variant_payload_types) return true;
            for (int i = 0; i < t->enu.decl->variant_count; i++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[i];
                for (int k = 0; ev && t->enu.variant_payload_types[i] && k < ev->payload_count; k++)
                    if (type_holds(t->enu.variant_payload_types[i][k], u, freed, seen, seen_count))
                        return true;
            }
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return true;
            /* Map[K, V], Set[K], Box[T]: entries, as a list's elements. */
            if (t->object.elem || t->object.elem2) {
                if (!freed) return false;
                if (t->object.elem && type_holds(t->object.elem, u, freed, seen, seen_count)) return true;
                if (t->object.elem2 && type_holds(t->object.elem2, u, freed, seen, seen_count)) return true;
            }
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (!f || f->kind != IRON_NODE_FIELD) return true;
                if (type_holds(f->resolved_type ? f->resolved_type : f->field_type_cached, u, freed,
                               seen, seen_count))
                    return true;
            }
            return false;
        }
        default:
            /* A number holds nothing; an interface value, a function and a
             * type not known here may hold anything. */
            return !iron_type_is_numeric(t);
    }
}

/* The type of the value at the end of a path, or NULL when not known. */
static const Iron_Type *end_type(const Path *p) {
    if (p->cut) return NULL;
    if (p->type || p->depth == 0) return p->type;
    const Iron_Type *from = referred(p->types[p->depth - 1]);
    const char *step = p->steps[p->depth - 1];
    if (!from) return NULL;
    if (!step) return from->kind == IRON_TYPE_ARRAY ? from->array.elem : NULL;
    if (from->kind != IRON_TYPE_OBJECT || !from->object.decl) return NULL;
    const Iron_ObjectDecl *od = from->object.decl;
    if (od->generic_param_count > 0) return NULL;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->kind == IRON_NODE_FIELD && f->name && strcmp(f->name, step) == 0)
            return f->resolved_type ? f->resolved_type : f->field_type_cached;
    }
    return NULL;
}

/* Is the first reference of the path a handle held by a local binding or
 * a value parameter? */
static bool kept_by_handle(const Path *p) {
    if (p->self || !p->root || !p->decl || p->alias != 0 || p->handle != 0) return false;
    const Iron_Type *t = strip_null(p->depth > 0 ? p->types[0] : p->type);
    if (!t || t->kind != IRON_TYPE_RC) return false;
    if (p->decl->kind == IRON_NODE_PARAM) {
        const Iron_Param *pm = (const Iron_Param *)p->decl;
        return !pm->is_var && !pm->is_mut_receiver;
    }
    return (p->decl->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)p->decl)->is_global) ||
           (p->decl->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)p->decl)->is_global);
}

/* A local of this function named directly, no pointer or handle crossed:
 * its own storage. */
static bool own_storage(const Path *p) {
    const Iron_Node *d = p->decl;
    if (p->self || p->indirect || p->handle >= 0 || !p->root || !d) return false;
    return (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) ||
           (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global);
}

/* A place inside an object that a `shared` handle owns: the first step
 * from the root crosses the handle, and no step crosses a pointer, which
 * may lead anywhere. */
static bool in_shared_object(const Path *p) {
    const Iron_Type *t = p->depth > 0 ? strip_null(p->types[0]) : NULL;
    if (p->cut || !t || (t->kind != IRON_TYPE_RC && t->kind != IRON_TYPE_WEAK_RC)) return false;
    for (int i = 1; i < p->depth; i++) {
        const Iron_Type *s = strip_null(p->types[i]);
        if (!s || s->kind == IRON_TYPE_PTR) return false;
    }
    return true;
}

/* A global or a local named directly whose value is not a pointer or a
 * handle: the path starts in the variable's own storage. */
static bool variable_storage(const Path *p) {
    const Iron_Node *d = p->decl;
    /* (A global written by a callee has its declaration and no symbol; a
     * global of a library, read from its stub, has neither.) */
    if (p->self || p->indirect || (!d && !p->far_global)) return false;
    if (d && d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL) return false;
    return !is_handle(p->depth > 0 ? p->types[0] : p->type);
}

/* The operand is a function value, read out of its place once, before the
 * operation runs: the generated code holds it until the operation is over,
 * in every mode (HOLD_COPY in src/hir/hir_to_lir.c), so the call goes on with the
 * function it was given whatever becomes of the place. It is `val f = g`
 * and `f` for the operand, which is accepted. A change of the place that is
 * in view is still reported; one that is only possible, because a function
 * value nothing is known of runs, is not: that is every call of a function
 * kept in a `var` global (#3365). (Not what a function reads under a view
 * it is given, and not the address of a place.) */
static bool reads_function(const Hold *h) {
    return h->how == HELD_VALUE && !h->view_through && !h->via_view && !h->by_unknown &&
           h->expr && is_expression(h->expr) && is_func_type(expr_type(h->expr)) && !h->lender;
}

/* Do the two places start at one variable? One declaration;
 * `val (left, right) = ...` declares two variables. */
static bool one_root(const Path *p, const Path *q) {
    return (p->self && q->self) ||
           (p->decl && p->decl == q->decl &&
            (!p->root || !q->root || p->root == q->root ||
             (p->root->name && q->root->name && strcmp(p->root->name, q->root->name) == 0)));
}

/* The place of a `var` parameter, named by it. */
static bool in_var_parameter(const Path *p) {
    return p->root && !p->self && p->handle < 0 && p->decl && p->decl->kind == IRON_NODE_PARAM &&
           ((const Iron_Param *)p->decl)->is_var;
}

/* `*remote`: the two places have no name, no object and no step in common.
 * One may hold the other by its type, or they are two `var` parameters of
 * one type (possible_only). */
static bool change_meets(const Operands *c, const Hold *h, const Change *ch, bool *remote) {
    const Path *p = &h->path;
    *remote = false;
    if (ch->kind == IRON_OPW_ALL) return true;
    /* Stated beside the changes they stand for. */
    if (ch->kind == IRON_OPW_CALLS || ch->kind == IRON_OPW_BLOCKS) return false;
    if (ch->kind == IRON_OPW_GLOBALS) return is_mutable_global(p) || (h->view_through && p->cut);
    if (ch->kind == IRON_OPW_UNKNOWN)
        return !reads_function(h) && !is_fixed_place(p) &&
               (is_mutable_global(p) || is_shared_local(c, p) || p->cut ||
                (p->alias >= 0 && !is_constant_global(p)));
    const Path *q = &ch->path;
    if (one_root(p, q)) {
        if (steps_meet(h, 0, q, 0)) return true;
        /* The element of a loop, behind a handle, and a change behind a
         * handle reached from the same variable by other steps
         * (`l.lines` and `l.other`): two handles may hold one list, as
         * two reached from two variables may. Compared by type below. */
        if (!(h->round && p->handle >= 0 && q->handle >= 0 && !p->cut && !q->cut))
            return false;
    }
    /* Two references may name one value, or one a part of the other's:
     * a value of the same type somewhere along each, and the same steps
     * below it. Two bindings named directly are two values. */
    /* Past the steps that are kept a path may cross a handle to anything:
     * it meets every change made through a reference or to a variable
     * that others can reach, and a cut change meets every such place. */
    if (p->cut && h->view_through && !q->cut) {
        /* The handle lies in a list this function has a view of and
         * cannot name (hold_of): any place others can reach may be that
         * list or hold it, unless a value of its type holds no such
         * handle, which then ends none. */
        const Iron_Type *changed = end_type(q);
        const Iron_Type *held[32];
        int held_count = 0;
        if (changed && !type_holds(changed, strip_null(expr_type(h->view_through)), true, held,
                                   &held_count))
            return false;
    }
    if (p->cut) return q->cut || q->indirect || q->alias >= 0;
    if (q->cut) return p->indirect || p->alias >= 0;
    if (p->alias < 0 || q->alias < 0 || (!p->indirect && !q->indirect)) return false;
    /* Another name of a place nothing changes is not the one changed. */
    if (is_fixed_place(p) || in_two_objects(p, q)) return false;
    /* An object behind a `shared` handle is on the heap: no local of this
     * function is a part of it, whoever shares the local. */
    if ((own_storage(p) && in_shared_object(q)) || (own_storage(q) && in_shared_object(p))) return false;
    bool p_variable = variable_storage(p), q_variable = variable_storage(q);
    for (int i = p->alias; i <= p->depth; i++) {
        const Iron_Type *pt = referred(i < p->depth ? p->types[i] : p->type);
        if (!pt) continue;
        for (int j = q->alias; j <= q->depth; j++) {
            const Iron_Type *qt = referred(j < q->depth ? q->types[j] : q->type);
            /* A variable named directly is its own storage: not a field
             * or an element of another value. */
            if ((q_variable && j == 0 && i > 0) || (p_variable && i == 0 && j > 0)) continue;
            if (qt && iron_type_equals(pt, qt) && steps_meet(h, i, q, j)) {
                *remote = in_var_parameter(p) && in_var_parameter(q);
                return true;
            }
        }
    }
    *remote = true;
    const Iron_Type *seen[32];
    int seen_count = 0;
    /* The element of a loop: a value around its list that is replaced is
     * the list's affair, as above (Hold.round_min). */
    if (h->round) return false;
    /* What the held reference refers to may lie inside the value that is
     * replaced: `var s: String` given `p.nm`, and `p` replaced. */
    const Iron_Type *referent = referred(p->alias < p->depth ? p->types[p->alias] : p->type);
    const Iron_Type *replaced = end_type(q);
    /* A number written into a place frees nothing. */
    if (replaced && !owns_memory(replaced, 0)) return false;
    /* An object reached through a handle that is a local or a value
     * parameter lives as long as the handle the argument was read from:
     * the local holds it, and the caller of this function is held to the
     * rule for the place it lent the handle from. */
    if (p->indirect && !kept_by_handle(p) &&
        (!referent || !replaced || type_holds(replaced, referent, true, seen, &seen_count)))
        return true;
    /* And the other way: what the changed reference refers to may be a
     * part of the value that is held as it was read. */
    if (h->how == HELD_VALUE && q->indirect) {
        const Iron_Type *part = referred(q->alias < q->depth ? q->types[q->alias] : q->type);
        const Iron_Type *whole = end_type(p);
        seen_count = 0;
        if (!part || !whole || type_holds(whole, part, false, seen, &seen_count)) return true;
    }
    return false;
}

/* A change the hold is not held against: what frees nothing, for anything
 * but the element of a loop (Path.drops), and what is anything else for a
 * loop that is held to that alone (Hold.ends_only). */
static bool other_kind(const Hold *h, const Change *ch) {
    if (!h->ends_only) return ch->path.drops && !h->round;
    return ch->kind != IRON_OPW_PARAM || !(ch->path.drops || drops_alone(end_type(&ch->path)));
}

/* The same for a value that is lent to an operation or a call (#2581). The
 * generated code guards the bytes it was read from, and the program stops
 * when a part with a `drop` block is released there, or handed out, before
 * the operation is over (iron_lent_guard_object, #2390). It goes on after
 * any other change, so a value that owns nothing else is not held against
 * one that is only possible: what a function value nothing is known of may
 * do, a place the list of a function does not name in full, a list that is
 * added to (the guard goes with the element). A value that owns memory as
 * well is held to those for the memory. Not the address of a place, which
 * reads nothing of the old value. */
static bool other_kind_lent(const Hold *h, const Change *ch) {
    if (ch->path.drops || h->ends_only)
        return h->how != HELD_VALUE || ch->kind != IRON_OPW_PARAM || h->path.cut || ch->path.cut ||
               ch->path.opaque || ch->path.adds || ch->given;
    return ch->path.covered;
}

/* Does the change hit the value that is lent? One of a part with a `drop`
 * block does only where both places start at one variable: two references
 * to values of one type may be one value, nearly always are not, and the
 * program stops when they are. `*remote`: what change_meets says. */
static bool lent_hit(const Operands *c, const Hold *h, const Change *ch, bool *remote) {
    *remote = false;
    if (other_kind_lent(h, ch)) return false;
    if (h->ends_only || ch->path.drops)
        return one_root(&h->path, &ch->path) && steps_meet(h, 0, &ch->path, 0);
    return change_meets(c, h, ch, remote);
}

static bool change_hits(const Operands *c, const Hold *h, const Change *ch) {
    bool remote;
    return change_meets(c, h, ch, &remote);
}

/* ── A part of an interface value (#3447) ────────────────────────────────────
 *
 * `if self.shape is Sq { self.shape.e.go() }`: the interface value keeps
 * its implementor in its own bytes, so `go` is given an address in it, and
 * a function that runs meanwhile and replaces `self.shape` takes the
 * storage away. The generated code pins the interface value for the call
 * (iron_narrow_pin) and the replacement stops the program. The same for a
 * `var` and a pointer parameter, and for a list, a map or an interface
 * value given by value, which is read where it lies.
 *
 * A change that is known to be of the interface value, or of a value around
 * it, is E0377: both places start at one variable and have the same steps.
 * A change that is only possible is not: a function value the callee runs,
 * the same field of an object that may be this one or another, a value
 * that may hold this object, a function whose list is "anything". A method
 * that runs a handler, or that changes another object of the type, is
 * right far more often than not. But nothing shows then that the program
 * does not stop there, so the function is not fully verified, and `strict`
 * reports the call (E0381, iron_borrow_call_unproved).
 *
 * (A list, a map or an object that holds one, given by value, was compared
 * by type before this rule and is still E0377 there: change_hits.) */

typedef enum { NARROW_KEPT, NARROW_POSSIBLE, NARROW_CHANGED } NarrowChange;

typedef struct NarrowOpen {
    bool   set;
    Hold   hold;
    Change change;
} NarrowOpen;

/* The declared type of the field `step` of a value of type `from`, or of
 * its element. Unlike step_type, also for a generic object: a type
 * parameter is no interface. */
static const Iron_Type *declared_step(const Iron_Type *from, const char *step) {
    from = referred(from);
    if (!from) return NULL;
    if (!step) return from->kind == IRON_TYPE_ARRAY ? from->array.elem : NULL;
    if (from->kind != IRON_TYPE_OBJECT || !from->object.decl) return NULL;
    const Iron_ObjectDecl *od = from->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->kind == IRON_NODE_FIELD && f->name && strcmp(f->name, step) == 0)
            return f->resolved_type ? f->resolved_type : f->field_type_cached;
    }
    return NULL;
}

/* The number of steps to the last interface value the path goes into: the
 * value there is read as an implementor and was declared as the interface.
 * 0 when there is none. (A path that is cut at STEPS has the steps up to
 * there; a test narrows no place that is deeper.) */
static int narrowed_steps(const Path *p) {
    for (int k = p->depth; k > 0; k--) {
        const Iron_Type *read = strip_null(k < p->depth ? p->types[k] : p->cut ? p->cut_from : p->type);
        if (!read || read->kind == IRON_TYPE_INTERFACE) continue;
        const Iron_Type *declared = strip_null(declared_step(p->types[k - 1], p->steps[k - 1]));
        if (declared && declared->kind == IRON_TYPE_INTERFACE) return k;
    }
    return 0;
}

/* A value given to a call by value that the call reads where it lies, with
 * a pin: it holds a list, a map, a set or an interface value. Anything else
 * (a number, a String, a handle, a function) is held by a count or copied. */
static bool lent_in_place(const Iron_Type *t, int depth) {
    if (!t || depth > 8) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_INTERFACE: return true;
        case IRON_TYPE_NULLABLE:  return lent_in_place(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return t->array.size < 0 || lent_in_place(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (lent_in_place(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_ENUM:
            return t->enu.decl && t->enu.decl->has_payloads;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od || t->object.elem || t->object.elem2) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && f->kind == IRON_NODE_FIELD &&
                    lent_in_place(f->resolved_type ? f->resolved_type : f->field_type_cached, depth + 1))
                    return true;
            }
            return false;
        }
        default: return false;
    }
}

/* Whether anything outside the function can reach the place at all. */
static bool narrowed_reachable(const Path *p) {
    return p->alias >= 0 && !is_constant_global(p);
}

/* The operands of a call that lie in an interface value an `is` test
 * narrowed, and that the call uses where they are. Returns their number. */
static int mark_narrowed(Hold *holds, const bool *address, const bool *stored, int count, int kept) {
    int n = 0;
    for (int i = 0; i < count; i++) {
        Hold *h = &holds[i];
        const Iron_Node *e = h->expr;
        h->narrowed = 0;
        if (!e || stored[i] || i == kept || !is_expression(e) || h->view_through) continue;
        bool by_address = address[i] ||
                          (e->kind == IRON_NODE_UNARY &&
                           ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS);
        const Iron_Type *t = expr_type(e);
        /* A handle is retained for the call, a function value is held. */
        /* (Nor does the end of an interface value lent as a whole end it for
         * the call: it is parked, #2023.) */
        const Iron_Type *value = strip_null(t);
        if (!by_address && (h->how != HELD_VALUE || is_handle(t) || is_func_type(t) ||
                            (value && value->kind == IRON_TYPE_INTERFACE) || !lent_in_place(t, 0)))
            continue;
        if (!narrowed_reachable(&h->path)) continue;
        h->narrowed = narrowed_steps(&h->path);
        if (h->narrowed > 0) n++;
    }
    return n;
}

/* Whether the path crosses a handle or a pointer past its step `from`. */
static bool crosses_after(const Path *p, int from) {
    for (int i = from + 1; i < p->depth; i++) {
        const Iron_Type *t = strip_null(p->types[i]);
        if (!t || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_WEAK_RC || t->kind == IRON_TYPE_PTR)
            return true;
    }
    return false;
}

/* What the change `ch`, made by the callee while the call runs, does to the
 * interface value the held place lies in. `decl`: the function that makes
 * the call. */
static NarrowChange narrowed_change(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                    const Hold *h, const Change *ch) {
    const Path *p = &h->path;
    /* Every change that has a name was compared with it (change_hits). */
    if (h->unnamed && ch->kind != IRON_OPW_UNKNOWN) return NARROW_KEPT;
    switch ((int)ch->kind) {
        case IRON_OPW_UNKNOWN:
            /* A parameter of this function: its callers are told that the
             * place is lent while it runs (lend_note), and compare. */
            if (ch->arg_known || only_own_params(table, decl, ch->fn, ch->at)) return NARROW_KEPT;
            return NARROW_POSSIBLE;
        case IRON_OPW_ALL:
            return ch->listed ? NARROW_KEPT : NARROW_POSSIBLE;
        case IRON_OPW_GLOBALS:
            return NARROW_POSSIBLE;
        case IRON_OPW_CALLS: case IRON_OPW_BLOCKS: case IRON_OPW_LENDS: case IRON_OPW_HELD:
        case IRON_OPW_GIVES: case IRON_OPW_PASSES:
            return NARROW_KEPT;
        default:
            break;
    }
    const Path *q = &ch->path;
    bool same = (p->self && q->self) ||
                (p->decl && p->decl == q->decl &&
                 (!p->root || !q->root || p->root == q->root ||
                  (p->root->name && q->root->name && strcmp(p->root->name, q->root->name) == 0)));
    /* The change is of the interface value or of a value around it: no step
     * past it, and the steps it has are those of the place. */
    if (same) {
        int common = 0;
        while (common < q->depth && common < h->narrowed && step_eq(p->steps[common], q->steps[common]))
            common++;
        if (common == q->depth) return q->cut ? NARROW_POSSIBLE : NARROW_CHANGED;
        /* Another part of one value, unless the steps go on through a
         * handle or a pointer (`self.next.shape`), which may lead back.
         * Compared by type below. */
        if (!q->cut && !crosses_after(p, common) && !crosses_after(q, common)) return NARROW_KEPT;
    }
    if (q->alias < 0 || (!p->indirect && !q->indirect && !q->cut)) return NARROW_KEPT;
    if ((own_storage(p) && in_shared_object(q)) || (own_storage(q) && in_shared_object(p)))
        return NARROW_KEPT;
    if (q->cut) return NARROW_POSSIBLE;
    const Iron_Type *replaced = end_type(q);
    if (replaced && !owns_memory(replaced, 0)) return NARROW_KEPT;
    bool p_variable = variable_storage(p), q_variable = variable_storage(q);
    for (int i = p->alias; i <= h->narrowed; i++) {
        const Iron_Type *pt = referred(i < p->depth ? p->types[i] : p->type);
        for (int j = q->alias; pt && j <= q->depth; j++) {
            const Iron_Type *qt = referred(j < q->depth ? q->types[j] : q->type);
            if ((q_variable && j == 0 && i > 0) || (p_variable && i == 0 && j > 0)) continue;
            if (!qt || !iron_type_equals(pt, qt) || q->depth - j > h->narrowed - i) continue;
            bool meet = true;
            for (int k = 0; meet && k < q->depth - j; k++) meet = step_eq(p->steps[i + k], q->steps[j + k]);
            /* The same field of some object of the type: this one or
             * another. */
            if (meet) return NARROW_POSSIBLE;
        }
    }
    /* Another value that may own the object the place is in. */
    const Iron_Type *referent = referred(p->alias < p->depth ? p->types[p->alias] : p->type);
    const Iron_Type *seen[32];
    int seen_count = 0;
    if (p->indirect && !kept_by_handle(p) &&
        (!referent || !replaced || type_holds(replaced, referent, true, seen, &seen_count)))
        return NARROW_POSSIBLE;
    return NARROW_KEPT;
}

/* ── Reports ─────────────────────────────────────────────────────────────── */

static void path_text(const Path *p, char *buf, size_t size) {
    const char *root = !p->self && !p->root && p->decl && p->decl->kind == IRON_NODE_PARAM
                           ? ((const Iron_Param *)p->decl)->name : p->self ? "self" : p->root && p->root->name ? p->root->name : global_name(p->decl);
    size_t at = (size_t)snprintf(buf, size, "%s", root ? root : "the result of a call");
    for (int i = 0; i < p->depth && at < size; i++) {
        if (!p->steps[i]) at += (size_t)snprintf(buf + at, size - at, "[..]");
        else if (strcmp(p->steps[i], "items") == 0 && i == p->handle && builtin_recv(p->types[i]) >= 0)
            continue;   /* what a `shared` list, map or set refers to, not a field named `items` */
        else at += (size_t)snprintf(buf + at, size - at, ".%s", p->steps[i]);
    }
}

static void callee_text(const Iron_Node *d, char *buf, size_t size) {
    if (d->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        snprintf(buf, size, "%s.%s", md->type_name ? md->type_name : "?",
                 md->method_name ? md->method_name : "?");
    } else if (is_stub_blocks(d)) {
        /* Not a function of the library: what its blocks change. */
        snprintf(buf, size, "a block of library %s",
                 ((const Iron_FuncDecl *)d)->name + sizeof(IRON_STUB_CHANGES_BLOCKS) - 1);
    } else if (d->kind == IRON_NODE_FUNC_DECL) {
        snprintf(buf, size, "%s", ((const Iron_FuncDecl *)d)->name ? ((const Iron_FuncDecl *)d)->name : "?");
    } else if (d->kind == IRON_NODE_LAMBDA) {
        snprintf(buf, size, "func(..) at line %u", (unsigned)d->span.line);
    } else {
        snprintf(buf, size, "?");
    }
}

static const char *operation_word(const Iron_Node *op) {
    switch ((int)op->kind) {
        case IRON_NODE_BINARY: return "operator";
        case IRON_NODE_INTERP_STRING: return "string interpolation";
        case IRON_NODE_INDEX: case IRON_NODE_SLICE: return "subscript";
        case IRON_NODE_ASSIGN: return "assignment";
        default: return "call";
    }
}

/* The place of a hold that is not an operand: what the callee lends. */
static void lent_text(Operands *c, const Hold *h, char *buf, size_t size) {
    const Path *p = &h->path;
    if (p->self || p->root || p->decl) {
        path_text(p, buf, size);
        return;
    }
    if (!p->pointee || p->depth == 0) {
        snprintf(buf, size, "a place of its own");
        return;
    }
    const char *type = iron_type_to_string(p->pointee, c->arena);
    size_t at = (size_t)snprintf(buf, size, "%s", type ? type : "?");
    for (int i = 0; i < p->depth && at < size; i++) {
        if (!p->steps[i]) at += (size_t)snprintf(buf + at, size - at, "[..]");
        else at += (size_t)snprintf(buf + at, size - at, ".%s", p->steps[i]);
    }
}

/* A place the callee lends to a call of its own while it runs a function
 * this call gives it, changed by that function (#1534). */
static void report_lent(Operands *c, const Hold *h, const Change *ch, const char *held_path) {
    char held[160], who[160], lender[160], msg[520], label[520], note[520], where[320], help[320];
    const Path *p = &h->path;
    bool named = p->self || p->root || p->decl;
    if (named) snprintf(held, sizeof(held), "%s", held_path);
    else lent_text(c, h, held, sizeof(held));
    callee_text(h->lender, lender, sizeof(lender));
    where[0] = '\0';
    if (h->lent_at.line != 0) {
        const char *file = h->lent_at.filename ? h->lent_at.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)h->lent_at.line);
    }
    who[0] = '\0';
    if (ch->callee) callee_text(ch->callee, who, sizeof(who));
    if (ch->kind == IRON_OPW_UNKNOWN)
        snprintf(label, sizeof(label), "this function value may change it");
    else if (who[0])
        snprintf(label, sizeof(label), "`%s` changes it here", who);
    else
        snprintf(label, sizeof(label), "changed here, while `%s` runs this function", lender);
    if (named || p->depth > 0)
        snprintf(msg, sizeof(msg),
                 "`%s` is in use by `%s` while it runs the function it is given, and the function changes it",
                 held, lender);
    else
        snprintf(msg, sizeof(msg),
                 "`%s` has %s in use while it runs the function it is given, and the function may change it",
                 lender, held);
    snprintf(note, sizeof(note), "`%s` lends it to a call of its own while the function runs%s",
             lender, where);
    snprintf(help, sizeof(help), "make the change after `%s` returns, or give it a function that leaves the place alone",
             lender);
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                  ch->at->span, msg, label, h->expr->span, note, help);
}

/* Whether the call `op` hands out a view: its result is one, or it is
 * given one that a `var` parameter may assign. */
static bool hands_out_view(const Iron_Node *op) {
    if (!op || (op->kind != IRON_NODE_CALL && op->kind != IRON_NODE_METHOD_CALL)) return false;
    const Iron_Type *result = expr_type(op);
    if (result && result->kind == IRON_TYPE_VIEW) return true;
    const Iron_Node *receiver;
    Iron_Node **args;
    int argc;
    call_parts(op, &receiver, &args, &argc);
    for (int i = 0; i < argc; i++) {
        const Iron_Type *t = args[i] && is_expression(args[i]) ? expr_type(args[i]) : NULL;
        if (t && t->kind == IRON_TYPE_VIEW) return true;
    }
    return false;
}

/* The same, asked of every call the rule looks at, so by what it has at
 * hand: a view a `var` parameter may assign is an operand taken by its
 * address. */
static bool may_hand_out_view(const Iron_Node *op, const bool *address, int count) {
    if (!op || (op->kind != IRON_NODE_CALL && op->kind != IRON_NODE_METHOD_CALL)) return false;
    const Iron_Type *result = expr_type(op);
    if (result && result->kind == IRON_TYPE_VIEW) return true;
    for (int i = 0; address && i < count; i++)
        if (address[i]) return hands_out_view(op);
    return false;
}

/* Whether operand `arg` of the call `op` is given to a parameter that
 * hands the caller's place to the callee beside its value (#2781,
 * iron_params_lend_source): a String, an array of fixed size or a bounded
 * vector given to a function that returns a view. The view is of the
 * caller's place, in every build: a change of that place while the call
 * holds it leaves the view on bytes that are gone or are another value,
 * and no run-time check stands in the way. */
bool iron_borrow_operand_lends_source(const Iron_BorrowSummaries *summaries, const Iron_Node *op,
                                      const Iron_Node *arg) {
    if (!op || !arg || (op->kind != IRON_NODE_CALL && op->kind != IRON_NODE_METHOD_CALL)) return false;
    /* The cheap question first: the call hands out a view (its result,
     * or a view it is given to assign). */
    if (!hands_out_view(op)) return false;
    const Iron_Node *receiver;
    Iron_Node **args;
    int argc;
    call_parts(op, &receiver, &args, &argc);
    int at = -1;
    for (int i = 0; i < argc; i++)
        if (args[i] == arg) at = i;
    if (at < 0) return false;
    const Iron_Node *callee = iron_borrow_call_target(summaries, (Iron_Node *)op);
    if (callee) {
        Iron_Node **params = NULL;
        int pcount = 0, recv = 0;
        decl_params(callee, &params, &pcount, &recv);
        if (pcount - recv != argc) return false;
        return iron_params_lend_source(params, pcount, expr_type(op), recv + at);
    }
    if (op->kind != IRON_NODE_CALL) {
        /* A function value read out of a field (`h.f(g)`): by what the
         * call is given and what it returns. */
        const Iron_Type *rt = expr_type(op);
        const Iron_Type *at_type = is_expression(arg) ? expr_type(arg) : NULL;
        /* A narrowed optional is still typed `T?` where it is named. */
        if (at_type && at_type->kind == IRON_TYPE_NULLABLE) at_type = at_type->nullable.inner;
        return receiver && rt && rt->kind == IRON_TYPE_VIEW && iron_type_keeps_bytes_inline(at_type);
    }
    const Iron_CallExpr *ce = (const Iron_CallExpr *)op;
    return ce->callee && iron_func_type_lends_source(expr_type(ce->callee), at);
}

static bool operand_lends_source(Operands *c, const Iron_Node *op, const Iron_Node *arg) {
    return iron_borrow_operand_lends_source(c->summaries, op, arg);
}

/* Whether the call `op` gives some operand to such a parameter. */
static bool lends_some_source(Operands *c, const Iron_Node *op) {
    if (!op || (op->kind != IRON_NODE_CALL && op->kind != IRON_NODE_METHOD_CALL)) return false;
    const Iron_Node *receiver;
    Iron_Node **args;
    int argc;
    call_parts(op, &receiver, &args, &argc);
    for (int i = 0; i < argc; i++)
        if (operand_lends_source(c, op, args[i])) return true;
    return false;
}

/* Whether `op` has its error. One that is an error of every build is not
 * hidden behind one that is not: a call that gives an operand to such a
 * parameter is looked at until that operand has its own, or is clear. */
static bool settled(Operands *c, const Iron_Node *op) {
    ptrdiff_t at = hmgeti(c->reported, op);
    if (at < 0) return false;
    return c->reported[at].value >= 2 || !lends_some_source(c, op);
}
/* Asked of every call: nothing was reported for most. */
#define SETTLED(c, op) (hmlen((c)->reported) > 0 && settled((c), (op)))

/* A change that a function value may make through a writable view it is
 * given (value_call_views): no callee to name, and the view it goes
 * through. */
static bool given_view(const Change *ch) {
    if (ch->callee || !ch->through || !is_expression(ch->through)) return false;
    const Iron_Type *t = referred(((const Iron_ExprNode *)ch->through)->resolved_type);
    return t && t->kind == IRON_TYPE_VIEW;
}

static void report(Operands *c, const Iron_Node *op, const Hold *h, const Change *ch, bool own) {
    if (c->collect) {
        Iron_KeptOperand one = { op, h->expr };
        arrput(*c->collect, one);
        return;
    }
    bool every_build = operand_lends_source(c, op, h->expr);
    ptrdiff_t seen = hmgeti(c->reported, op);
    if (seen >= 0 && (c->reported[seen].value >= 2 || !every_build)) return;
    hmput(c->reported, op, every_build ? 2 : 1);
    /* The older part of B3 reports a change under a pinned element there:
     * for an operand the callee takes a view of in its place, that error
     * is one of every build. */
    if (every_build ? iron_borrow_violation_promote(c->fn, IRON_ERR_BORROW_STRUCTURAL, ch->at->span)
                    : iron_borrow_violation_at(c->fn, IRON_ERR_BORROW_STRUCTURAL, ch->at->span))
        return;
    char held[160], what[160], who[160], msg[520], label[520], where[320];
    path_text(&h->path, held, sizeof(held));
    if (h->lender) {
        report_lent(c, h, ch, held);
        return;
    }
    where[0] = '\0';
    if (ch->cause.line != 0) {
        const char *file = ch->cause.filename ? ch->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)ch->cause.line);
    }
    who[0] = '\0';
    if (ch->callee) callee_text(ch->callee, who, sizeof(who));
    if (ch->kind == IRON_OPW_PARAM && (ch->path.decl || ch->path.self)) {
        path_text(&ch->path, what, sizeof(what));
        if (who[0]) snprintf(label, sizeof(label), "`%s` changes `%s`%s", who, what, where);
        else if (given_view(ch))
            snprintf(label, sizeof(label),
                     "the function value is given a writable view and may assign `%s` through it", what);
        else snprintf(label, sizeof(label), "`%s` is changed here", what);
    } else if (ch->kind == IRON_OPW_PARAM) {
        snprintf(label, sizeof(label), "%s%s%s changes a value of this type through a pointer or a handle%s",
                 who[0] ? "`" : "", who[0] ? who : "this", who[0] ? "`" : "", where);
    } else if (ch->kind == IRON_OPW_UNKNOWN) {
        snprintf(label, sizeof(label), "%s%s%s runs a function value, which may change `%s`%s",
                 who[0] ? "`" : "", who[0] ? who : "this call", who[0] ? "`" : "", held, where);
    } else {
        snprintf(label, sizeof(label), "%s%s%s may change `%s`%s", who[0] ? "`" : "",
                 who[0] ? who : "this call", who[0] ? "`" : "", held, where);
    }
    const char *word = operation_word(op);
    if (h->view_through) {
        /* `held` is the handle; the view is the operand. */
        char note[240];
        if (own)
            snprintf(msg, sizeof(msg),
                     "a view read through `%s` is given to this call, which changes `%s` while the view is in use",
                     held, held);
        else
            snprintf(msg, sizeof(msg),
                     "a view read through `%s` is taken for this %s, and `%s` is changed by a later operand before the %s uses the view",
                     held, word, held, word);
        snprintf(note, sizeof(note),
                 "the view is taken here; what it reads lives only while `%s` keeps its object", held);
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, ch->at->span, msg, label,
            h->expr->span, note,
            own ? "bind the handle to a `val` before the call and take the view through that, or make the change after the call"
                : "evaluate the later operand into a `val` before this statement");
        return;
    }
    if (own && h->expr == op)
        snprintf(msg, sizeof(msg),
                 "`%s` holds values whose `drop` or `copy` block changes it: an operation that ends or copies them would use it after the change",
                 held);
    else if (own)
        snprintf(msg, sizeof(msg),
                 "`%s` is lent to this call, which changes it while the parameter still refers to it",
                 held);
    else
        snprintf(msg, sizeof(msg),
                 "`%s` is read for this %s and changed by a later operand before the %s uses it",
                 held, word, word);
    (every_build ? iron_borrow_violation_always : iron_borrow_violation_labeled)(
        c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, ch->at->span, msg, label,
        h->expr->span,
        own ? "lent here until the call returns"
            : h->how == HELD_ADDRESS ? "its place is taken here for the operation"
                                     : "read here, in use until the operation has run",
        /* A value that holds a builder has no copy to pass. */
        own ? builder_part(h->path.type, 0)
                  ? "make the change after the call, or before it"
                  : "pass a copy of it, or make the change after the call"
            : h->how == HELD_ADDRESS
                  ? "evaluate the later operand into a `val` before this statement"
                  : "evaluate the later operand into a `val` before this statement, or pass a copy of the earlier one");
}

/* The call `op` uses a part of an interface value that something it runs
 * may replace, which nothing here shows it does (narrowed_change). */
static void report_open(Operands *c, const Iron_Node *op, const NarrowOpen *o) {
    if (iron_borrow_violation_at(c->fn, IRON_ERR_BORROW_STRICT_CALL, op->span)) return;
    const Change *ch = &o->change;
    char held[160], part[160], who[160], msg[640], label[520], where[320];
    /* A place behind a handle has no root to name: `Desk.shape`. */
    Path whole = o->hold.path;
    const Iron_Type *of = referred(whole.pointee);
    Iron_Symbol named = { .name = of && of->kind == IRON_TYPE_OBJECT && of->object.decl
                                      ? of->object.decl->name : NULL };
    if (!whole.self && !whole.root && !whole.decl && named.name) whole.root = &named;
    path_text(&whole, part, sizeof(part));
    whole.depth = o->hold.narrowed;
    path_text(&whole, held, sizeof(held));
    where[0] = who[0] = '\0';
    if (ch->cause.line != 0) {
        const char *file = ch->cause.filename ? ch->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)ch->cause.line);
    }
    if (ch->callee) callee_text(ch->callee, who, sizeof(who));
    if (o->hold.lender) callee_text(o->hold.lender, who, sizeof(who));
    if (o->hold.unnamed)
        snprintf(msg, sizeof(msg),
                 "this call may use a part of an interface value, and may run code that replaces it");
    else if (o->hold.path.cut)
        snprintf(msg, sizeof(msg),
                 "this call uses a part of the interface value `%s`, and may run code that replaces `%s`", held, held);
    else if (o->hold.path.depth > o->hold.narrowed)
        snprintf(msg, sizeof(msg),
                 "this call uses `%s`, a part of the interface value `%s`, and may run code that replaces `%s`",
                 part, held, held);
    else
        snprintf(msg, sizeof(msg),
                 "this call uses the interface value `%s` as what its test found, and may run code that replaces it",
                 held);
    char does[280];
    if (o->hold.unnamed) {
        snprintf(does, sizeof(does), "runs a function value while it uses a place that its list of changes "
                 "does not name, and nothing says what the function changes");
    } else if (ch->kind == IRON_OPW_UNKNOWN) {
        snprintf(does, sizeof(does), "runs a function value, and nothing says what it changes");
    } else if (ch->kind == IRON_OPW_PARAM) {
        char what[160] = "";
        if (ch->path.decl || ch->path.self) path_text(&ch->path, what, sizeof(what));
        snprintf(does, sizeof(does), "replaces %s%s%s, which may be this value or hold it",
                 what[0] ? "`" : "", what[0] ? what : "a value behind a pointer or a handle",
                 what[0] ? "`" : "");
    } else {
        snprintf(does, sizeof(does), "may change anything");
    }
    snprintf(label, sizeof(label), "%s%s%s %s%s", who[0] ? "`" : "", who[0] ? who : "this call",
             who[0] ? "`" : "", does, where);
    iron_borrow_call_unproved(c->fn, c->arena, c->diags, op->span, msg, label,
                              "make the call on a copy of the implementor in a local `var` and assign "
                              "the interface value from it, run the function after the call, or mark "
                              "this function `//iron:noborrow` once it has been reviewed");
}

/* ── The walk ────────────────────────────────────────────────────────────── */

static bool scan_visit(Iron_Visitor *v, Iron_Node *n) {
    Operands *c = v->ctx;
    if (n->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
        const Iron_Node *e = ((const Iron_UnaryExpr *)n)->operand;
        while (e && (e->kind == IRON_NODE_FIELD_ACCESS || e->kind == IRON_NODE_INDEX))
            e = e->kind == IRON_NODE_FIELD_ACCESS ? ((const Iron_FieldAccess *)e)->object
                                                  : ((const Iron_IndexExpr *)e)->object;
        if (e && e->kind == IRON_NODE_IDENT && ((const Iron_Ident *)e)->resolved_sym)
            hmput(c->shared_locals, (const Iron_Symbol *)((const Iron_Ident *)e)->resolved_sym, 1);
    } else if (n->kind == IRON_NODE_LAMBDA) {
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)n;
        for (int i = 0; i < le->capture_count; i++)
            if (le->captures[i].sym && (le->captures[i].is_mutable || le->captures[i].is_borrowed))
                hmput(c->shared_locals, (const Iron_Symbol *)le->captures[i].sym, 1);
    }
    return true;
}

/* The locals of the function that something else may refer to. */
static void scan(Operands *c) {
    if (c->scanned) return;
    c->scanned = true;
    Iron_Visitor v = { c, scan_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
}

/* Does the generated code keep a value of type `t` for the operation that
 * reads it by a retain or by the copy a `val` would make, which runs no
 * block of the program (HOLD_COPY, HOLD_RC in src/hir/hir_to_lir.c)? A
 * value that owns a list, a map or a set, or holds an interface value, is
 * pinned: a change of it stops the program. One with a part that is never
 * copied is read where it lies. */
static bool kept_by_retain(const Iron_Type *t) {
    t = strip_null(t);
    if (!t) return false;
    switch ((int)t->kind) {
        case IRON_TYPE_STRING: case IRON_TYPE_FUNC:
            return true;
        case IRON_TYPE_RC: case IRON_TYPE_WEAK_RC:
            /* A built-in method of a list, a map or a set works on what the
             * handle refers to, and the retain does not keep that as it
             * was. */
            return builtin_recv(t) < 0;
        case IRON_TYPE_OBJECT: case IRON_TYPE_TUPLE: case IRON_TYPE_ENUM:
            return !iron_type_owns_list_storage(t) && !iron_type_held_interface(t) &&
                   !iron_type_lent_part(t) && !blocks_open(t) && arrlen(blocks_of(t)) == 0;
        default:
            return false;
    }
}

/* A change that is only possible, of an operand that is kept by a retain:
 * the operation goes on with the value it read, as the order of the
 * operands says, whether or not the change was one of the place it was
 * read from (#1540; for a function value #3365). Possible is a change of a
 * value that may hold the operand by its type (`remote`: `out += q.next()`
 * where `q` takes from a list of strings), one of another `var` parameter,
 * and what a function value nothing is known of may reach of a place behind
 * `self`, a parameter or a handle. A change under the name of the operand,
 * of the same part of an object of the same type (`width(c.s, wipe(c))`),
 * and one of a global or of a local a closure shares by a function value,
 * are reported. */
static bool possible_only(Operands *c, const Iron_Node *op, const Hold *h, const Change *ch,
                          bool remote) {
    const Path *p = &h->path;
    if (h->how != HELD_VALUE || h->view_through || h->via_view || h->by_unknown || h->lender ||
        h->round || h->narrowed > 0 || p->given || !h->expr || !is_expression(h->expr) ||
        !kept_by_retain(((const Iron_ExprNode *)h->expr)->resolved_type))
        return false;
    if (ch->kind == IRON_OPW_UNKNOWN ? is_mutable_global(p) || is_shared_local(c, p)
                                     : ch->kind != IRON_OPW_PARAM || !remote)
        return false;
    /* A compound assignment also stores where it read. The retain keeps
     * the value and not that place, when the place can move. */
    if (op->kind == IRON_NODE_ASSIGN && (p->unstable >= 0 || p->cut)) return false;
    /* A view the call hands out of the operand is read after the retain
     * has ended (#2781). */
    return !operand_lends_source(c, op, h->expr);
}

typedef struct {
    Operands        *c;
    const Iron_Node *op;
    const Hold      *holds;
    int              count;
    bool             done;
    bool             own;    /* the changes are the operation's own callee's */
} Later;

static int literal_index(const Iron_Node *e);
static int place_indices(const Iron_BorrowSummaries *table, const Iron_Node *e, int *out);

/* How often an operation names one binding. */
typedef struct {
    const Iron_Symbol *root;
    int                mentions;
} NamedCount;

static bool named_visit(Iron_Visitor *v, Iron_Node *n) {
    NamedCount *m = v->ctx;
    if (n->kind == IRON_NODE_IDENT && ((const Iron_Ident *)n)->resolved_sym == m->root) m->mentions++;
    return true;
}

/* Is `e` a place written with nothing but names, fields and literal
 * indices into lists and arrays (not into a view, whose first element may
 * be any one of its list)? */
static bool written_place(const Iron_Node *e) {
    while (e) {
        if (e->kind == IRON_NODE_IDENT) return true;
        if (e->kind == IRON_NODE_UNARY &&
            ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
            e = ((const Iron_UnaryExpr *)e)->operand;
        } else if (e->kind == IRON_NODE_FIELD_ACCESS) {
            e = ((const Iron_FieldAccess *)e)->object;
        } else if (e->kind == IRON_NODE_INDEX) {
            const Iron_IndexExpr *ix = (const Iron_IndexExpr *)e;
            const Iron_Type *t = strip_null(expr_type(ix->object));
            if (!t || t->kind != IRON_TYPE_ARRAY || literal_index(ix->index) < 0) return false;
            e = ix->object;
        } else {
            return false;
        }
    }
    return false;
}

/* The call changes what it was given in one element of a list and holds
 * another element of it: `accounts[1].absorb(accounts[0])` (#1540). They
 * are two when both are written with literal indices that differ, at a step
 * no pointer or handle lies behind, and nothing moves the elements while
 * the call has them: the list belongs to a local that nothing else refers
 * to, and the call names it nowhere else, so neither the function called
 * nor another operand reaches the list. */
static bool elements_apart(const Later *l, const Hold *h, const Change *ch) {
    const Path *p = &h->path, *q = &ch->path;
    if (!l->own || g_lambda_depth > 0 || ch->at != l->op || ch->kind != IRON_OPW_PARAM || !ch->through ||
        h->lender || h->view_through || h->via_view || h->by_unknown || h->narrowed > 0 || h->round ||
        p->given || p->cut || q->cut || !p->root || p->root != q->root || p->self ||
        is_shared_local(l->c, p) || !written_place(h->expr) || !written_place(ch->through))
        return false;
    const Iron_Node *d = p->decl;
    if (!d || d->kind != IRON_NODE_VAR_DECL || ((const Iron_VarDecl *)d)->is_global) return false;
    int pi[STEPS], qi[STEPS];
    int pn = place_indices(l->c->summaries, h->expr, pi);
    int qn = place_indices(l->c->summaries, ch->through, qi);
    if (pn > STEPS || qn > STEPS || pn > p->depth || qn > q->depth) return false;
    bool apart = false;
    for (int k = 0; k < pn && k < qn && !apart; k++) {
        if (!step_eq(p->steps[k], q->steps[k])) return false;
        apart = !p->steps[k] && pi[k] >= 0 && qi[k] >= 0 && pi[k] != qi[k] && p->handle < 0 &&
                q->handle < 0;
    }
    if (!apart) return false;
    NamedCount m = { p->root, 0 };
    Iron_Visitor v = { &m, named_visit, NULL };
    iron_ast_walk((Iron_Node *)l->op, &v);
    return m.mentions == 2;
}

/* The place a change is written at, in the function that is checked: the
 * target of an assignment, the receiver of a built-in method, the argument
 * a callee makes the change through. NULL for any other. */
static const Iron_Node *change_written(const Change *ch) {
    if (ch->through) return ch->through;
    if (ch->callee || !ch->at) return NULL;
    if (ch->at->kind == IRON_NODE_ASSIGN) return ((const Iron_AssignStmt *)ch->at)->target;
    return ch->at->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)ch->at)->object : NULL;
}

/* Does the operation `op`, or a lambda it is given, move elements of a list
 * of the variable `of` is a place of? */
typedef struct {
    const Operands *c;
    const Path     *of;
    int             depth;
    bool            found;
} MovedWalk;

static bool moved_visit(Iron_Visitor *v, Iron_Node *n) {
    MovedWalk *m = v->ctx;
    if (m->found) return false;
    if (n->kind == IRON_NODE_IDENT && m->depth < 6) {
        const Iron_Node *lambda = val_lambda(n);
        if (lambda && ((const Iron_LambdaExpr *)lambda)->body) {
            m->depth++;
            iron_ast_walk(((const Iron_LambdaExpr *)lambda)->body, v);
            m->depth--;
        }
        return true;
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return true;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    static const char *const moving[] = { "insert", "remove", "reverse", "sort" };
    Path p;
    for (int i = 0; mc->method && i < (int)(sizeof(moving) / sizeof(moving[0])); i++)
        if (strcmp(mc->method, moving[i]) == 0 &&
            builtin_recv(expr_type(mc->object)) == IRON_BORROW_BUILTIN_LIST &&
            path_of(m->c, m->c->summaries, mc->object, &p) && one_root(&p, m->of))
            m->found = true;
    return !m->found;
}

static bool elements_moved(const Operands *c, const Iron_Node *op, const Path *of) {
    MovedWalk m = { c, of, 0, false };
    Iron_Visitor v = { &m, moved_visit, NULL };
    iron_ast_walk((Iron_Node *)op, &v);
    return m.found;
}

/* A part with a `drop` block of another element than the one that is lent:
 * both are written with literal indices that differ at the first list or
 * array they have in common (`show(hs[0], func() { hs[1].r = Res(2) })`).
 * Not when the operation itself moves the elements of that variable. What
 * a function it calls moves is not asked: where an element that moved is
 * ended the program stops, for the guard goes with the element. */
static bool lent_another_element(const Later *l, const Hold *h, const Change *ch) {
    const Path *p = &h->path, *q = &ch->path;
    if (!h->ends_only && !q->drops) return false;
    const Iron_Node *at = change_written(ch);
    if (!at || h->lender || h->via_view || p->cut || q->cut || !one_root(p, q) ||
        !written_place(h->expr) || !written_place(at))
        return false;
    int pi[STEPS], qi[STEPS];
    int pn = place_indices(l->c->summaries, h->expr, pi);
    int qn = place_indices(l->c->summaries, at, qi);
    if (pn > STEPS || qn > STEPS || pn > p->depth || qn > q->depth) return false;
    for (int k = 0; k < pn && k < qn; k++) {
        if (!step_eq(p->steps[k], q->steps[k])) return false;
        if (p->steps[k]) continue;
        if (pi[k] < 0 || qi[k] < 0) return false;
        if (pi[k] != qi[k]) return !elements_moved(l->c, l->op, p);
    }
    return false;
}

static void later_sink(void *ctx, const Change *ch) {
    Later *l = ctx;
    /* A lambda or a function named at the call, run by the callee: its
     * changes are compared apart, where the callee uses what it was lent
     * after running it (check_call). */
    if (l->own && ch->kind == IRON_OPW_UNKNOWN && ch->arg_known) return;
    for (int i = 0; i < l->count && !l->done; i++) {
        if (l->own && l->holds[i].narrowed > 0 && ch->through != l->holds[i].expr) {
            NarrowChange nc = narrowed_change(l->c->summaries, l->c->fn->decl, &l->holds[i], ch);
            NarrowOpen *o = l->c->open;
            if (nc == NARROW_POSSIBLE && o && !o->set) *o = (NarrowOpen){ true, l->holds[i], *ch };
            if (nc == NARROW_CHANGED && l->holds[i].how != HELD_VALUE) {
                report(l->c, l->op, &l->holds[i], ch, true);
                l->done = settled(l->c, l->op);
                continue;
            }
        }
        bool remote;
        if (l->holds[i].how == HELD_NOT || !lent_hit(l->c, &l->holds[i], ch, &remote)) continue;
        /* A function value the callee runs reaches a global, and a local
         * that a closure or a pointer of this function shares. Whether it
         * reaches a place behind `self`, a `var` parameter, a pointer or
         * a handle is not known here, and nearly every method lends such
         * a place to the next: not followed ("Not followed" in
         * BORROW-CHECK.md). */
        if (l->own && ch->kind == IRON_OPW_UNKNOWN && !l->holds[i].via_view &&
            !l->holds[i].path.given &&
            !is_mutable_global(&l->holds[i].path) && !is_shared_local(l->c, &l->holds[i].path))
            continue;
        /* Through the parameter it was lent to: the callee's own affair. */
        if (l->own && ch->through == l->holds[i].expr) continue;
        if (possible_only(l->c, l->op, &l->holds[i], ch, remote) ||
            elements_apart(l, &l->holds[i], ch) ||
            lent_another_element(l, &l->holds[i], ch))
            continue;
        report(l->c, l->op, &l->holds[i], ch, l->own);
        l->done = settled(l->c, l->op);
    }
}

static bool later_visit(Iron_Visitor *v, Iron_Node *n) {
    Later *l = v->ctx;
    if (l->done) return false;
    /* A lambda or a task written as an operand does not run while the
     * operands are evaluated. */
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    bool was = g_later_walk;
    g_later_walk = true;
    node_changes(l->c, l->c->summaries, n, later_sink, l);
    g_later_walk = was;
    return !l->done;
}

/* A view written as an operand (`gx.items.view()`, `lib.b.title.bytes()`,
 * a slice of one) of something that lies behind a `shared` handle: the
 * handle nearest to what the view is of, as it is written. NULL for any
 * other operand, for a view of something behind no such handle, and for a
 * view whose source is not followed.
 *
 * A view is a pointer and a length: it retains nothing. The list it reads
 * lives in the object, and the object lives while the place the handle was
 * read out of keeps it. A function that runs before the view is last read
 * and points that place elsewhere, replaces a value around it or removes
 * the element that holds it ends the object under the view (#2674). That
 * is what happens to a handle that is itself the operand (`hold(gx, f)`
 * lends `gx` until the call returns), so the view is held as that handle
 * is, by the same comparison. A view bound to a name through a handle is
 * E0370 on every build: an operand is the one place such a view is
 * written. */
static bool map_get_lends(const Iron_MethodCallExpr *mc);
static bool list_get(const Iron_MethodCallExpr *mc);

static const Iron_Node *view_through_handle(const Iron_Node *e) {
    const Iron_Type *vt = is_expression(e) ? expr_type(e) : NULL;
    if (!vt || vt->kind != IRON_TYPE_VIEW) return NULL;
    const Iron_Node *n = iron_borrow_view_source(e);
    for (int steps = 0; n && steps < 64; steps++) {
        const Iron_Type *t = is_expression(n) ? strip_null(expr_type(n)) : NULL;
        if (!t || t->kind == IRON_TYPE_VIEW) return NULL;
        if (n->kind == IRON_NODE_METHOD_CALL) {
            /* `xs.get(i)` reads the element `xs[i]` reads, and so does the
             * `get` of a map that lends the value where the table keeps
             * it. The result of any other call, the `get` of a map that
             * hands out a copy among them, is a temporary of the statement:
             * it keeps what it holds until the operation has run. */
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
            if (!list_get(mc) && !map_get_lends(mc)) return NULL;
            if (t->kind == IRON_TYPE_RC) return n;
            n = mc->object;
            continue;
        }
        if (t->kind == IRON_TYPE_RC) return n->kind == IRON_NODE_CALL ? NULL : n;
        if (n->kind == IRON_NODE_FIELD_ACCESS) {
            n = ((const Iron_FieldAccess *)n)->object;
        } else if (n->kind == IRON_NODE_INDEX) {
            n = ((const Iron_IndexExpr *)n)->object;
        } else if (n->kind == IRON_NODE_UNARY &&
                   ((const Iron_UnaryExpr *)n)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) {
            n = ((const Iron_UnaryExpr *)n)->operand;
        } else {
            return NULL;
        }
    }
    return NULL;
}

/* How the operand `e` is held while the operands after it are evaluated. */
/* `lent`: the value is given to a call that is about to run. One that
 * holds a `StringBuilder` and owns nothing else (the builder, an object
 * or an array of fixed size of them) is never copied: the callee has the
 * caller's while it runs, and a view or a loop variable it took of it is
 * left with the buffer a change of the builder gives back (#2344). Held
 * for the call, as a value that owns a list is. The rule that reads the
 * callee's body (borrow_structural.c, the clash) reports the same where
 * it can; this is what answers for a callee it cannot read: a function
 * value, a lambda, a method called through an interface, and a view the
 * callee never binds (`g.sb.push_bytes(p.sb.bytes())` with `p` lent
 * `g`). While the operands are evaluated nothing of this is held: the
 * callee reads the builder that is there when it starts. */
static Hold hold_of(Operands *c, const Iron_BorrowSummaries *table, const Iron_Node *e,
                    bool by_address, bool lent) {
    Hold h;
    memset(&h, 0, sizeof(h));
    h.expr = e;
    if (!e) return h;
    if (e->kind == IRON_NODE_UNARY &&
        ((const Iron_UnaryExpr *)e)->op == (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS)
        by_address = true;
    const Iron_Node *through = by_address ? NULL : view_through_handle(e);
    if (through) {
        /* What a temporary holds (the result of a call) lives for the
         * statement: hold_of() says so for the handle. */
        Hold of = hold_of(c, table, through, false, lent);
        if (of.how != HELD_VALUE) return h;
        h.how = HELD_VALUE;
        h.path = of.path;
        h.view_through = through;
        /* The handle is an element of a view, or lies in one, that has no
         * list this function can name (a view parameter, a `var` view
         * that was assigned): the list is the caller's, a place any
         * reference may reach, and not the storage of the view variable
         * the path starts at. */
        const Iron_Type *root = strip_null(h.path.depth > 0 ? h.path.types[0] : h.path.type);
        if (root && root->kind == IRON_TYPE_VIEW) {
            h.path.cut = true;
            h.path.indirect = true;
            h.path.alias = 0;
        }
        return h;
    }
    if (e->kind != IRON_NODE_IDENT && e->kind != IRON_NODE_FIELD_ACCESS &&
        e->kind != IRON_NODE_INDEX && e->kind != IRON_NODE_METHOD_CALL &&
        e->kind != IRON_NODE_UNARY)
        return h;
    /* A view is not a value that is lent: what is read under it is held
     * where it is read (in a reading where the view parameter of a lambda
     * stands for the place it is a view of, path_of names that place). */
    const Iron_Type *et = is_expression(e) ? referred(((const Iron_ExprNode *)e)->resolved_type) : NULL;
    if (et && et->kind == IRON_TYPE_VIEW) return h;
    if (c) scan(c);
    if (!path_of(c, table, e, &h.path)) return h;
    if (by_address) {
        /* Past the steps that are kept nothing says the place is stable. */
        if (h.path.unstable >= 0 || h.path.cut) h.how = HELD_ADDRESS;
        return h;
    }
    /* A handle that is the result of a call is held by the temporary. */
    if (!h.path.root && !h.path.self && h.path.depth == 0) return h;
    if (owns_memory(h.path.type, 0) || (lent && builder_part(h.path.type, 0)))
        h.how = HELD_VALUE;
    else if (!(c && c->collect) && drops_alone(h.path.type)) {
        h.how = HELD_VALUE;
        h.ends_only = true;
    }
    return h;
}

/* A name whose value runs a `copy` or `drop` block when it is stored. */
static bool runs_blocks(const Iron_Node *e) {
    return e->kind == IRON_NODE_IDENT && !function_named(e) &&
           arrlen(blocks_of(((const Iron_ExprNode *)e)->resolved_type)) > 0;
}

static bool trivial(const Iron_Node *e) {
    switch ((int)e->kind) {
        case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT:
        case IRON_NODE_BOOL_LIT: case IRON_NODE_NULL_LIT: case IRON_NODE_IDENT:
            return true;
        default:
            return false;
    }
}

static bool operand_lends_source(Operands *c, const Iron_Node *op, const Iron_Node *arg);

/* An operand the callee may take a view of in the caller's place (#2781)
 * is held as a value that owns memory is, whatever its type: the view is
 * of the bytes of the place, so a change of an array of numbers counts as
 * the change of a String does. */
static void hold_source(Operands *c, const Iron_Node *op, Hold *h) {
    if (h->how != HELD_NOT || !h->expr || !operand_lends_source(c, op, h->expr)) return;
    if (!h->path.root && !h->path.self && h->path.depth == 0) return;
    h->how = HELD_VALUE;
}

/* Is `op` the store `xs.set(i, v)` of a list? It finds its list after the
 * index and the value have run, as `xs[i] = v` does (store_target_after in
 * src/hir/hir_to_lir.c, #2892). */
static bool stores_element(const Operands *c, const Iron_Node *op) {
    if (!op || op->kind != IRON_NODE_METHOD_CALL || iron_borrow_call_target(c->summaries, op)) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)op;
    const Iron_Type *t = expr_type(mc->object);
    return mc->method && !is_handle(t) && builtin_recv(t) == IRON_BORROW_BUILTIN_LIST &&
           (strcmp(mc->method, "set") == 0 || strcmp(mc->method, "set_unchecked") == 0);
}

/* The operands of `op` in program order, `address[i]` when operand i is
 * taken by address: each is held while those after it are evaluated. */
static void check_operands(Operands *c, const Iron_Node *op, Iron_Node **operands,
                           const bool *address, const bool *stored, int count) {
    Hold few[OPERANDS_FEW];
    Hold *holds = count > OPERANDS_FEW ? (Hold *)malloc(sizeof(Hold) * (size_t)count) : few;
    int held = 0, n = 0;
    if (!holds) { c->fn->incomplete = true; return; }
    bool view_call = may_hand_out_view(op, address, count);
    for (int i = 0; i < count; i++) {
        Iron_Node *e = operands[i];
        if (!e) continue;
        /* The index counts in the list that was named, so a change of the
         * list by the index is still one of an operand in use. The value
         * runs before the list is found: only the place has to stay. */
        if (i == 2 && n == 2 && stores_element(c, op)) {
            if (holds[0].how != HELD_NOT) held--;
            holds[0] = hold_of(c, c->summaries, operands[0], true, false);
            if (holds[0].how != HELD_NOT) held++;
        }
        if (held > 0 && (!trivial(e) || runs_blocks(e)) && !SETTLED(c, op)) {
            Later l = { c, op, holds, n, false, false };
            Iron_Visitor v = { &l, later_visit, NULL };
            iron_ast_walk(e, &v);
        }
        holds[n] = stored && stored[i] ? (Hold){ .how = HELD_NOT, .expr = e }
                                       : hold_of(c, c->summaries, e, address && address[i], false);
        if (view_call && !(stored && stored[i])) hold_source(c, op, &holds[n]);
        if (holds[n].how != HELD_NOT) held++;
        n++;
    }
    if (holds != few) free(holds);
}

/* A list given twice to a call that may grow it, or an element address
 * beside the list that may grow, is E0328 or E0330 on every build
 * (list_ownership.c, which runs first), reported at the argument. */
static bool already_ownership_error(const Operands *c, Iron_Node **operands, int count) {
    for (int i = 0; c->diags && i < c->diags->count; i++) {
        const Iron_Diagnostic *d = &c->diags->items[i];
        if (d->code != IRON_ERR_PTR_INTO_LIST && d->code != IRON_ERR_LIST_IMPLICIT_COPY) continue;
        for (int k = 0; k < count; k++) {
            const Iron_Span *sp = &operands[k]->span;
            if (d->span.line == sp->line && d->span.col == sp->col &&
                (d->span.filename == sp->filename ||
                 (d->span.filename && sp->filename && strcmp(d->span.filename, sp->filename) == 0)))
                return true;
        }
    }
    return false;
}

static bool pointer_receiver(const Iron_Node *callee) {
    if (!callee) return false;
    if (callee->kind == IRON_NODE_METHOD_DECL) {
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)callee;
        return !md->is_static && !md->is_readonly && !md->is_pure;
    }
    /* The signature of an interface method. */
    if (callee->kind == IRON_NODE_FUNC_DECL) {
        const Iron_FuncDecl *fd = (const Iron_FuncDecl *)callee;
        return !fd->is_readonly && !fd->is_pure;
    }
    return false;
}

/* The arguments a built-in stores: read once, copied or retained there. */
static void builtin_stored(const Iron_MethodCallExpr *mc, int recv, bool *stored, int base) {
    const char *m = mc->method;
    int last = base + mc->arg_count - 1;
    if (mc->arg_count == 0) return;
    if (recv == IRON_BORROW_BUILTIN_LIST &&
        (!strcmp(m, "push") || !strcmp(m, "insert") || !strcmp(m, "set") || !strcmp(m, "set_unchecked")))
        stored[last] = true;
    if (recv == IRON_BORROW_BUILTIN_MAP && !strcmp(m, "put")) {
        stored[base] = true;
        stored[last] = true;
    }
    if (recv == IRON_BORROW_BUILTIN_MAP && !strcmp(m, "get_or")) stored[last] = true;
    if (recv == IRON_BORROW_BUILTIN_SET && !strcmp(m, "add")) stored[last] = true;
}

static bool builtin_mutates(int recv, const char *method) {
    const Iron_BorrowBuiltin *b = recv >= 0 ? iron_borrow_builtin((Iron_BorrowBuiltinRecv)recv, method) : NULL;
    return b && b->summary && strstr(b->summary, "restructures(self)") != NULL;
}

/* The arrays of check_call, one entry for each operand. */
typedef struct {
    Iron_Node **operands;
    bool       *address, *stored;
    Hold       *holds, *mine;
} CallScratch;

/* The lambdas written in an argument, those inside another lambda apart
 * (they are read with it). */
static bool given_visit(Iron_Visitor *v, Iron_Node *n) {
    Later *l = v->ctx;
    if (l->done) return false;
    if (n->kind != IRON_NODE_LAMBDA) return true;
    lambda_changes(l->c, l->c->summaries, n, later_sink, l);
    return false;
}

/* The operands of the call `n` in program order (the function value or
 * the receiver, then the arguments) into `x`, with how each is taken.
 * Returns their number; `*base`: the first argument; `*kept`: the operand
 * that is a closure held by a local binding for the call, or -1. */
static int call_operands(const Iron_BorrowSummaries *table, Iron_Node *n, CallScratch *x,
                         int *base_out, int *kept_out, const Iron_Node **callee_out) {
    Iron_Node **operands = x->operands;
    bool *address = x->address, *stored = x->stored;
    int count = 0;
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    *base_out = 0;
    *kept_out = -1;
    *callee_out = NULL;
    if (n->kind == IRON_NODE_CALL && ((const Iron_CallExpr *)n)->is_primitive_cast) return 0;
    const Iron_Node *callee = iron_borrow_call_target(table, n);
    Iron_Node **params = NULL;
    int pcount = 0, recv = 0;
    if (callee) decl_params(callee, &params, &pcount, &recv);
    bool positional = false;
    int kept = -1;
    if (!callee && n->kind == IRON_NODE_CONSTRUCT) positional = true;
    if (!callee && n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        const Iron_Symbol *sym = ce->callee && ce->callee->kind == IRON_NODE_IDENT
                                     ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
        if (sym && sym->sym_kind == IRON_SYM_TYPE && !ce->desugared) positional = true;
        /* A function value is read before its arguments. */
        if (!sym && ce->callee && ce->callee->kind != IRON_NODE_IDENT) operands[count++] = ce->callee;
        else if (sym && (sym->sym_kind == IRON_SYM_VARIABLE || sym->sym_kind == IRON_SYM_PARAM)) {
            /* A closure called through a local binding is kept for the
             * call: one that replaces the binding it is in goes on running
             * (tests/integration/v4/regressions/closure_replaces_itself).
             * One called from a global, a field or an element is not. */
            const Iron_Node *d = sym->decl_node;
            if (d && ((d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var) ||
                      (d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) ||
                      (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global)))
                kept = count;
            operands[count++] = ce->callee;
        }
    }
    int base = 0;
    if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        if (mc->is_memberwise) positional = true;
        if (receiver) {
            int kind = callee ? -1 : builtin_recv(expr_type(receiver));
            /* A binding given by address to a method that changes it. */
            /* A method that changes its receiver is given its address;
             * a handle is read like any other value. */
            /* A method of the runtime (`map`, `forEach`) reads the list
             * it is given as it was when the call was made. */
            bool by_address = !is_handle(expr_type(receiver)) &&
                              (callee ? pointer_receiver(callee) &&
                                            (!iron_borrow_decl_is_foreign(callee) ||
                                             iron_borrow_operand_is_signature(callee))
                                      : builtin_mutates(kind, mc->method));
            address[count] = by_address;
            operands[count++] = (Iron_Node *)receiver;
            base = count;
            if (!callee && kind >= 0) builtin_stored(mc, kind, stored, base);
        }
    }
    base = count;
    for (int i = 0; i < argc; i++) {
        const Iron_Param *p = callee && pcount - recv == argc && params[recv + i] &&
                                      params[recv + i]->kind == IRON_NODE_PARAM
                                  ? (const Iron_Param *)params[recv + i] : NULL;
        if (positional) stored[count] = true;
        if (p && p->is_var) address[count] = true;
        operands[count++] = args[i];
    }
    *base_out = base;
    *kept_out = kept;
    *callee_out = callee;
    return count;
}

/* How the call holds each of its operands while it runs, into `x->holds`.
 * Returns how many it holds. `c`: NULL when no function is being checked
 * (the locals that are shared are then not known, which matters to none
 * of the places a caller can name). */
static int call_holds(Operands *c, const Iron_BorrowSummaries *table, CallScratch *x, int count,
                      int base, int kept) {
    Iron_Node **operands = x->operands;
    bool *address = x->address, *stored = x->stored;
    Hold *holds = x->holds;
    int held = 0;
    for (int i = 0; i < count; i++) {
        /* A method called through a `shared` handle keeps the object alive
         * while it runs (#544). */
        const Iron_Type *ot = strip_null(expr_type(operands[i]));
        bool kept_alive = i < base && ot && ot->kind == IRON_TYPE_RC;
        /* By value, or by an address that a change of its container
         * ends (an element, a place behind a handle). */
        bool function = address[i] && is_func_type(ot);
        holds[i] = (stored[i] || kept_alive || i == kept)
                       ? (Hold){ .how = HELD_NOT, .expr = operands[i] }
                       : hold_of(c, table, operands[i], address[i] && !function, true);
        holds[i].during = true;
        /* By address: the receiver of a method, and an element given to a
         * `var` parameter (the older part of this rule does not follow a
         * change of the list that is made through an interface call). A
         * `var` argument or a receiver behind a handle keeps the object
         * alive for the call (#544), and an interface value in a variable
         * or a field that is replaced while one of its methods runs stops
         * at a run-time check; one that is an element of a list that is
         * replaced does not. */
        bool element = false;
        for (int k = 0; k < holds[i].path.depth; k++)
            if (!holds[i].path.steps[k]) element = true;
        bool moves = element || holds[i].path.cut;
        if (holds[i].how == HELD_ADDRESS &&
            ((i >= base && !moves) || !address[i] || !ot ||
             (ot->kind == IRON_TYPE_INTERFACE && !moves)))
            holds[i].how = HELD_NOT;
        if (holds[i].how != HELD_NOT) held++;
    }
    return held;
}

/* ── A place lent while a function the caller gave runs (#1534) ──────────── */

/* Whether `p` lies under a view parameter of `decl` (NULL: of any
 * function): an element of the list the caller gave a view of, or a place
 * in one. */
static bool under_view_param(const Iron_Node *decl, const Path *p) {
    const Iron_Node *d = p->decl;
    if (p->self || !d || d->kind != IRON_NODE_PARAM || p->depth == 0) return false;
    const Iron_Type *pt = referred(((const Iron_Param *)d)->resolved_type);
    if (!pt || pt->kind != IRON_TYPE_VIEW) return false;
    if (!decl) return true;
    Iron_Node **params;
    int count, recv;
    decl_params(decl, &params, &count, &recv);
    for (int i = recv; i < count; i++)
        if (params[i] == d) return true;
    return false;
}

static bool has_view_param(const Iron_Node *decl) {
    Iron_Node **params;
    int count, recv;
    decl_params(decl, &params, &count, &recv);
    for (int i = recv; i < count; i++) {
        const Iron_Type *pt = params[i] && params[i]->kind == IRON_NODE_PARAM
            ? referred(((const Iron_Param *)params[i])->resolved_type) : NULL;
        if (pt && pt->kind == IRON_TYPE_VIEW) return true;
    }
    return false;
}

/* Has `decl` a parameter that is a function of functions? */
static bool has_higher_param(const Iron_Node *decl) {
    Iron_Node **params;
    int count, recv;
    decl_params(decl, &params, &count, &recv);
    for (int i = recv; i < count; i++) {
        const Iron_Type *pt = params[i] && params[i]->kind == IRON_NODE_PARAM
            ? ((const Iron_Param *)params[i])->resolved_type : NULL;
        if (takes_function(pt)) return true;
    }
    return false;
}

static bool has_function_param(const Iron_Node *decl) {
    Iron_Node **params;
    int count, recv;
    decl_params(decl, &params, &count, &recv);
    for (int i = recv; i < count; i++)
        if (params[i] && params[i]->kind == IRON_NODE_PARAM &&
            is_func_type(((const Iron_Param *)params[i])->resolved_type))
            return true;
    return false;
}

/* The place a `lends` entry of `callee` names, as the call `call` places
 * it in this function, held as the callee holds it. False when it is a
 * place nothing else can reach (the receiver or a `var` argument that is
 * no place). */
static bool lend_hold(const Operands *c, const Iron_BorrowSummaries *table, const Iron_Node *call,
                      const Iron_Node *callee, const Iron_OperandWrite *w, Hold *h) {
    Iron_Node **params, **args;
    int count, recv, argc;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv);
    call_parts(call, &receiver, &args, &argc);
    memset(h, 0, sizeof(*h));
    h->how = w->by_address ? HELD_ADDRESS : HELD_VALUE;
    h->ends_only = w->drops;
    h->during = true;
    h->expr = call;
    h->lender = callee;
    h->lent_at = w->cause;
    Path *p = &h->path;
    p->handle = p->alias = p->unstable = -1;
    bool anywhere = false;
    switch (w->base) {
        case IRON_OPW_GLOBAL:
            p->decl = w->global;
            p->far_global = !w->global;
            p->alias = 0;
            p->type = w->types[0];
            break;
        case IRON_OPW_HANDLE:
            p->handle = p->alias = 0;
            p->indirect = true;
            p->pointee = w->pointee;
            p->type = w->types[0];
            break;
        case IRON_OPW_SELF: case IRON_OPW_PARAM: {
            const Iron_Node *arg = NULL;
            if (w->base == IRON_OPW_SELF) arg = receiver;
            else if (w->base_index - recv >= 0 && w->base_index - recv < argc && count - recv == argc)
                arg = args[w->base_index - recv];
            else { anywhere = true; break; }
            bool under = false;
            if (!arg || !argument_place(c, table, arg, p, &under)) return false;
            h->expr = arg;
            const Iron_Type *at = is_expression(arg) ? referred(expr_type(arg)) : NULL;
            h->via_view = at && at->kind == IRON_TYPE_VIEW;
            /* Somewhere under the place: no steps to add. */
            if (under) return true;
            if (p->depth > 0 || (!p->root && !p->self)) {
                h->part_of = p->type;
                h->tail = w->depth;
                /* Without its type the part cannot be named. */
                if (!p->type) anywhere = true;
            }
            break;
        }
        case IRON_OPW_GLOBALS: case IRON_OPW_UNKNOWN: case IRON_OPW_CALLS: case IRON_OPW_BLOCKS:
        case IRON_OPW_LENDS: case IRON_OPW_HELD: case IRON_OPW_GIVES: case IRON_OPW_PASSES:
        case IRON_OPW_ALL:
            anywhere = true;
            break;
    }
    if (anywhere) {
        /* A place the entry cannot name: any place a reference reaches. */
        h->part_of = NULL;
        memset(p, 0, sizeof(*p));
        p->handle = p->unstable = -1;
        p->alias = 0;
        p->indirect = true;
        p->cut = true;
        h->unnamed = w->kind == IRON_OPW_LENDS;
        h->narrowed = h->unnamed ? 1 : 0;
        return true;
    }
    /* The steps, as if the place were written here: each from the type the
     * callee took it from, the first from the argument's own. A type that
     * is not known hides a handle or a list the step may cross. */
    bool unknown = false;
    int limit = steps_grown(p, w->depth);
    for (int k = 0; k < w->depth && !p->cut; k++) {
        if (p->depth >= limit) { path_goes_on(p, w->depth - k); p->type = NULL; break; }
        const Iron_Type *from = k == 0 && p->type ? p->type : w->types[k];
        if (!from) unknown = true;
        p->type = from;
        extend(p, w->steps[k], !w->steps[k], NULL);
    }
    if (w->depth > 0 && !p->cut) p->type = unknown ? NULL : end_type(p);
    if (unknown) p->cut = true;
    /* Somewhere under the place (note_base). */
    if (w->opaque && (w->kind == IRON_OPW_HELD || w->kind == IRON_OPW_GIVES)) p->cut = true;
    if (w->kind == IRON_OPW_LENDS && !p->cut && narrowed_reachable(p)) {
        /* A part of an interface value (mark_narrowed). An entry has the
         * type each step is taken from and not the type at the end; a whole
         * interface value is lent by address only as what a test found. */
        const Iron_Type *end = strip_null(p->type);
        if (w->by_address && p->depth > 0 && end && end->kind == IRON_TYPE_INTERFACE)
            h->narrowed = p->depth;
        else if (w->by_address || (end && end->kind != IRON_TYPE_INTERFACE && lent_in_place(p->type, 0)))
            h->narrowed = narrowed_steps(p);
        if (w->by_address && h->narrowed > 0 && p->unstable < 0) h->how = HELD_NOT;
    } else if (w->kind == IRON_OPW_LENDS && p->cut && narrowed_reachable(p)) {
        h->unnamed = true;
        h->narrowed = 1;
    }
    return true;
}

/* -- The table's side: what a function lends while a parameter runs -- */

/* The place `p` that a call in the body of `decl` holds, as a caller of
 * `decl` can name it. Unlike a change (place_write) it keeps its root
 * where the caller knows the root: the receiver, a global, a parameter,
 * one passed by value included when the place lies behind the handle it
 * holds. The caller then places it through its own argument, as if it had
 * written the call itself, and two fields of one object stay apart. Only
 * a place behind a handle that a local holds is named by its type. False
 * for a place no caller can reach. */
static bool lend_place(const Iron_Node *decl, const Path *p, Iron_OperandWrite *w) {
    if (p->self) {
        if (decl->kind != IRON_NODE_METHOD_DECL) return false;
        w->kind = IRON_OPW_SELF;
    } else if (p->root && p->root->sym_kind == IRON_SYM_FIELD) {
        return place_write(decl, p, false, w);
    } else if (p->far_global || is_global_decl(p->decl)) {
        w->kind = IRON_OPW_GLOBAL;
        w->global = p->far_global ? NULL : p->decl;
    } else if (p->decl && p->decl->kind == IRON_NODE_PARAM) {
        Iron_Node **params;
        int count, recv;
        decl_params(decl, &params, &count, &recv);
        const Iron_Param *pm = (const Iron_Param *)p->decl;
        bool behind = p->handle >= 0 && p->handle < p->depth;
        /* (An element of a view parameter is the caller's where it lies,
         * #2734.) */
        const Iron_Type *pt = referred(pm->resolved_type);
        bool through_view = pt && pt->kind == IRON_TYPE_VIEW && p->depth > 0;
        if (!pm->is_var && !pm->is_mut_receiver && !behind && !through_view) return false;
        int at = -1;
        for (int i = 0; i < count; i++)
            if (params[i] == p->decl) at = i;
        /* Of a lambda in the body: by the type behind the handle, if any. */
        if (at < 0) return place_write(decl, p, false, w);
        if (at < recv) w->kind = IRON_OPW_SELF;
        else { w->kind = IRON_OPW_PARAM; w->index = at; }
    } else {
        /* A local: only what lies behind a handle it holds. */
        return place_write(decl, p, false, w);
    }
    for (int k = 0; k < p->depth && w->depth < STEPS; k++) {
        w->types[w->depth] = p->types[k];
        w->steps[w->depth++] = p->steps[k];
    }
    if (w->depth == 0) w->types[0] = p->type;
    return true;
}

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node            *decl;
    Iron_OperandWrite         **found;
    const Hold                 *holds;
    int                         count;
    const Iron_Node            *call;
    NodeSet                    *lambdas;    /* read already */
} LendSink;

static void lend_origins(LendSink *s, const Iron_Node *fn, const Iron_Node *at);

/* The parameter `index` of `s->decl` may run during `s->call`: each place
 * the call holds that a function from outside can reach is lent. */
static void lend_note(LendSink *s, int index) {
    for (int i = 0; i < s->count; i++) {
        const Hold *h = &s->holds[i];
        const Path *p = &h->path;
        if (h->how == HELD_NOT && h->narrowed == 0) continue;
        if (h->ends_only && p->cut) continue;
        bool by_address = h->how == HELD_ADDRESS || (h->how == HELD_NOT && h->narrowed > 0);
        /* A private local, a parameter passed by value and a `val` global
         * are out of the function's reach. (Not what a view parameter is a
         * view of: that is the caller's list.) */
        if (!p->cut && ((p->alias < 0 && !under_view_param(s->decl, p)) || is_constant_global(p)))
            continue;
        Iron_OperandWrite w, place;
        memset(&w, 0, sizeof(w));
        memset(&place, 0, sizeof(place));
        w.kind = IRON_OPW_LENDS;
        w.index = index;
        w.drops = h->ends_only;
        w.cause = s->call->span;
        if (p->cut) {
            /* Deeper than the steps that are kept. */
            w.base = IRON_OPW_ALL;
        } else if (h->part_of) {
            /* What a callee lends of a part of a value it was given: the
             * callee's steps, of some value of the part's type. Placing
             * them under the part's own path would grow with every call
             * of a function that calls itself (`n.kids[..].kids[..]`). */
            w.base = IRON_OPW_HANDLE;
            w.pointee = referred(h->part_of);
            int from = p->depth - h->tail;
            if (from < 0 || !w.pointee) continue;
            for (int k = from; k < p->depth; k++) {
                w.types[w.depth] = k == from ? h->part_of : p->types[k];
                w.steps[w.depth++] = p->steps[k];
            }
            if (w.depth == 0) w.types[0] = h->part_of;
            w.by_address = by_address;
        } else {
            if (!lend_place(s->decl, p, &place)) continue;
            w.base = place.kind;
            w.base_index = place.index;
            w.global = place.global;
            w.pointee = place.pointee;
            w.depth = place.depth;
            memcpy(w.steps, place.steps, sizeof(w.steps));
            memcpy(w.types, place.types, sizeof(w.types));
            w.by_address = by_address;
        }
        add_write(s->found, &w);
    }
}

static void lend_sink(void *ctx, const Change *ch) {
    LendSink *s = ctx;
    /* More than is recorded (a lambda too deep to read, a callee whose
     * list is `all`): any of the parameters may run. */
    if (ch->kind == IRON_OPW_ALL) {
        lend_note(s, -1);
        return;
    }
    if (ch->kind != IRON_OPW_UNKNOWN || ch->arg_known) return;
    /* (A field call is told by `fn` being the call: `at` is that then, and
     * else the call that lends, which is where a `var` is read.) */
    lend_origins(s, ch->fn, ch->fn == ch->at ? ch->at : s->call);
}


static bool lend_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    LendSink *s = v->ctx;
    if (n->kind != IRON_NODE_LAMBDA) return true;
    lambda_changes(NULL, s->table, n, lend_sink, s);
    return false;
}

/* The function value `fn` may run while `s->call` does: a parameter of the
 * function itself, whatever way it came there (borrow_origins.h), or a
 * lambda that runs one, read once. Whether the callee runs what it is given
 * is not asked, as for a lambda written at a call (check_call_in). */
static void lend_origins(LendSink *s, const Iron_Node *fn, const Iron_Node *at) {
    Iron_FnOrigins from;
    function_origins(s->table, s->decl, fn, at, &from);
    for (int i = 0; i < (int)arrlen(from.params); i++) lend_note(s, from.params[i]);
    for (int i = 0; i < (int)arrlen(from.lambdas); i++) {
        if (hmgeti(s->lambdas, from.lambdas[i]) >= 0) continue;
        hmput(s->lambdas, from.lambdas[i], 1);
        lambda_changes(NULL, s->table, from.lambdas[i], lend_sink, s);
    }
    iron_borrow_origins_free(&from);
}

static void lend_argument(LendSink *s, Iron_Node *a) {
    if (!a) return;
    if (a->kind != IRON_NODE_LAMBDA && is_expression(a) && is_func_type(expr_type(a))) lend_origins(s, a, s->call);
    if (a->kind == IRON_NODE_IDENT) return;
    /* The lambdas written in it. */
    Iron_Visitor v = { s, lend_lambda_visit, NULL };
    iron_ast_walk(a, &v);
}

/* The arguments of a call that the `lends` entry `w` of its callee says
 * may be run: one, or all of them. */
static void lend_arguments(const Iron_Node *callee, const Iron_OperandWrite *w, int argc,
                           int *first, int *last) {
    Iron_Node **params;
    int count, recv;
    decl_params(callee, &params, &count, &recv);
    *first = 0;
    *last = argc - 1;
    if (w->index >= recv && w->index - recv < argc && count - recv == argc)
        *first = *last = w->index - recv;
}

static bool has_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    bool *found = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) *found = true;
    return !*found;
}

/* Whether one of the arguments can carry a function: its type is one or
 * is not known, or a lambda is written in it (`wrap(func() { .. })`). A
 * literal, and a name or a path of another type, carry none. */
static bool carry_function(Iron_Node **args, int argc) {
    for (int i = 0; i < argc; i++) {
        Iron_Node *a = args[i];
        if (!a) continue;
        switch ((int)a->kind) {
            case IRON_NODE_INT_LIT: case IRON_NODE_FLOAT_LIT: case IRON_NODE_STRING_LIT:
            case IRON_NODE_BOOL_LIT: case IRON_NODE_NULL_LIT:
                continue;
            default:
                break;
        }
        if (a->kind == IRON_NODE_LAMBDA) return true;
        const Iron_Type *t = is_expression(a) ? expr_type(a) : NULL;
        if (!t || is_func_type(t)) return true;
        if (a->kind == IRON_NODE_IDENT || a->kind == IRON_NODE_FIELD_ACCESS || a->kind == IRON_NODE_INDEX)
            continue;
        bool found = false;
        Iron_Visitor v = { &found, has_lambda_visit, NULL };
        iron_ast_walk(a, &v);
        if (found) return true;
    }
    return false;
}

/* One call of the body of `decl`: the places it holds while a parameter
 * of `decl` may run, its own operands and what its callee lends in turn. */
static void lend_visit(const Iron_BorrowSummaries *table, const Iron_Node *decl, Iron_Node *n,
                       Iron_OperandWrite **found) {
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    if (argc == 0 || !has_function_param(decl)) return;
    /* Nothing to find where no argument can carry a function: each is a
     * literal, or a name or a path whose type is known and is no function.
     * (A call or a construction among them may hold a lambda.) */
    const Iron_Node *run = NULL;    /* the function value that is called */
    bool field = false;
    if (n->kind == IRON_NODE_CALL) {
        const Iron_Node *target = ((const Iron_CallExpr *)n)->callee;
        if (target && is_expression(target) && !function_named(target) && is_func_type(expr_type(target)))
            run = target;
    } else if (n->kind == IRON_NODE_METHOD_CALL && !iron_borrow_call_target(table, n) &&
               unknown_method((const Iron_MethodCallExpr *)n, &field) && field) {
        run = n;
    }
    bool carries = run != NULL;
    if (!carries && !carry_function(args, argc)) return;
    int cap = argc + 2;
    Iron_Node *operands[OPERANDS_FEW];
    bool address[OPERANDS_FEW], stored[OPERANDS_FEW];
    Hold holds[OPERANDS_FEW];
    CallScratch x = { operands, address, stored, holds, NULL };
    if (cap > OPERANDS_FEW) {
        x.operands = (Iron_Node **)malloc(sizeof(Iron_Node *) * (size_t)cap);
        x.address = (bool *)malloc(sizeof(bool) * (size_t)cap);
        x.stored = (bool *)malloc(sizeof(bool) * (size_t)cap);
        x.holds = (Hold *)malloc(sizeof(Hold) * (size_t)cap);
    }
    bool was = g_lend_walk;
    g_lend_walk = true;
    if (x.operands && x.address && x.stored && x.holds) {
        memset(x.address, 0, sizeof(bool) * (size_t)cap);
        memset(x.stored, 0, sizeof(bool) * (size_t)cap);
        int base, kept;
        const Iron_Node *callee;
        int count = call_operands(table, n, &x, &base, &kept, &callee);
        int lent = count > 0 ? call_holds(NULL, table, &x, count, base, kept) : 0;
        if (count > 0) lent += mark_narrowed(x.holds, x.address, x.stored, count, kept);
        if (lent > 0) {
            LendSink s = { table, decl, found, x.holds, count, n, NULL };
            for (int i = 0; i < argc; i++) lend_argument(&s, args[i]);
            /* The parameter is the function that is called, and is given
             * the place: `f(self.items)`. */
            if (!callee && run) lend_origins(&s, run, n);
            hmfree(s.lambdas);
        }
        const Iron_OperandWrite *ws = callee ? iron_borrow_structural_writes_of(callee) : NULL;
        for (int i = 0; i < (int)arrlen(ws); i++) {
            Hold h;
            if (ws[i].kind != IRON_OPW_LENDS || !lend_hold(NULL, table, n, callee, &ws[i], &h))
                continue;
            LendSink s = { table, decl, found, &h, 1, n, NULL };
            int first, last;
            lend_arguments(callee, &ws[i], argc, &first, &last);
            for (int k = first; k <= last; k++) lend_argument(&s, args[k]);
            hmfree(s.lambdas);
        }
    } else {
        /* Not read: it may lend anything while anything runs. */
        Iron_OperandWrite w;
        memset(&w, 0, sizeof(w));
        w.kind = IRON_OPW_LENDS;
        w.base = IRON_OPW_ALL;
        w.index = -1;
        w.cause = n->span;
        add_write(found, &w);
    }
    g_lend_walk = was;
    if (cap > OPERANDS_FEW) {
        free(x.operands);
        free(x.address);
        free(x.stored);
        free(x.holds);
    }
}

/* -- The checker's side -- */

/* The call `n` is given functions, and its callee lends places of its
 * own choosing while it runs them: what each function changes, against
 * each place. A function this function knows is a lambda written at the
 * call or kept in a `val`, and a function given by name. Any other is a
 * value: it reaches a global and a local that a closure or a pointer
 * shares, and what else it reaches is not followed ("Not followed" in
 * BORROW-CHECK.md). */
static void check_lends(Operands *c, Iron_Node *n, const Iron_Node *callee, Iron_Node **args,
                        int argc) {
    const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(callee);
    for (int i = 0; i < (int)arrlen(ws); i++) {
        if (ws[i].kind != IRON_OPW_LENDS) continue;
        if (hmgeti(c->reported, n) >= 0) return;
        Hold h;
        scan(c);
        if (!lend_hold(c, c->summaries, n, callee, &ws[i], &h)) continue;
        int first, last;
        lend_arguments(callee, &ws[i], argc, &first, &last);
        Later l = { c, n, &h, 1, false, true };
        for (int k = first; k <= last && !l.done; k++) {
            Iron_Node *a = args[k];
            if (!a) continue;
            const Iron_Node *named = val_function(a);
            const Iron_Node *kept = val_lambda(a);
            if (named) callee_changes(c, c->summaries, n, named, true, later_sink, &l);
            else if (kept) lambda_changes(c, c->summaries, kept, later_sink, &l);
            if (!function_named(a) && !held_lambda(a)) {
                Iron_Visitor v = { &l, given_visit, NULL };
                iron_ast_walk(a, &v);
                if (!l.done && a->kind != IRON_NODE_LAMBDA && is_expression(a) &&
                    is_func_type(((const Iron_ExprNode *)a)->resolved_type))
                    emit_unknown(later_sink, &l, n, callee, ws[i].cause, a);
            }
        }
    }
}
/* ── A place held while the function makes a change (#2734) ────────────────
 *
 * `func walk(v: View[H]) { show(v[0].shape) }`, with a `show` that
 * replaces the elements of a global list and then reads its parameter:
 * the place that is lent is an element of a list of the caller's, which
 * `walk` cannot name, so nothing in `walk` says whether the change hits
 * it. The same for an operand read under a view parameter while a later
 * operand makes the change, and for a place `walk` can name (a global, its
 * receiver) while the change is written through a view parameter
 * (`show(xs[0].note, repl(m))`): two views, or a view and a global, are
 * one list or two by the caller's choice.
 *
 * So the function says it to its callers (IRON_OPW_HELD): the place, as a
 * place it lends is said, and the change, as a change it makes is said.
 * The call that gives the view places both through its arguments. When
 * they then have names in the caller, they are compared as the operand and
 * the change of a call written there would be, and a hit is E0377 at the
 * call. When one of them still lies under a view parameter of the caller,
 * it is an entry of the caller's own list. */

/* A place that is held, with the changes made while it is: for the list of
 * `decl` (`c` NULL), where a pair the function cannot compare becomes an
 * entry, and for the check of a call (`c`), where a change that hits the
 * place is reported at `call`. */
typedef struct {
    Operands           *c;
    Iron_Node          *call;
    const Iron_Node    *decl;
    Iron_OperandWrite **found;
    const Hold         *holds;
    int                 count;
    bool                own;
    bool                any;    /* an entry that names no change */
    bool                done;
    const Iron_BorrowSummaries *table;  /* for the list of `decl` */
} HeldAt;

/* Whether `p` is rooted at a view parameter of `decl`. */
static bool at_view_param(const Iron_Node *decl, const Path *p) {
    Path q = *p;
    q.depth = 1;
    return under_view_param(decl, &q);
}

/* The place `p` of the body of `decl`, as an entry of its list names a
 * place it lends, holds or gives a view of (`base` and the steps). A view
 * parameter names the list it is a view of. `opaque`: somewhere under the
 * place. False for a place no caller can reach. */
static bool note_base(const Iron_Node *decl, const Path *p, Iron_OperandWrite *w) {
    if (!p->self && !p->root && !p->decl && !p->far_global && !p->pointee) {
        /* No name at all: any place a reference reaches. */
        w->base = IRON_OPW_ALL;
        return true;
    }
    Path q = *p;
    q.cut = false;
    Iron_OperandWrite place;
    memset(&place, 0, sizeof(place));
    if (q.depth == 0 && at_view_param(decl, &q)) {
        Iron_Node **params;
        int count, recv;
        decl_params(decl, &params, &count, &recv);
        place.kind = IRON_OPW_PARAM;
        for (int i = recv; i < count; i++)
            if (params[i] == q.decl) place.index = i;
        place.types[0] = q.type;
    } else if (!lend_place(decl, &q, &place)) {
        return false;
    }
    w->base = place.kind;
    w->base_index = place.index;
    w->global = place.global;
    w->pointee = place.pointee;
    w->depth = place.depth;
    memcpy(w->steps, place.steps, sizeof(w->steps));
    memcpy(w->types, place.types, sizeof(w->types));
    w->opaque = p->cut;
    return true;
}

/* May the change of the place `q` reach a place in a list of elements of
 * type `elem`, whichever list that is? By the types alone: the list, or a
 * value that holds it, is the value that is changed or lies in it; or the
 * place that is changed lies in an element of the list, which a variable
 * named directly does not. A type that is not known may be anything. */
static bool change_may_reach(const Iron_Type *elem, const Path *q) {
    if (!elem || !owns_memory(elem, 0) || q->cut) return true;
    bool variable = variable_storage(q);
    for (int j = 0; j <= q->depth; j++) {
        const Iron_Type *t = referred(j < q->depth ? q->types[j] : end_type(q));
        if (!t) return true;
        const Iron_Type *seen[32];
        int seen_count = 0;
        if (type_holds(t, elem, true, seen, &seen_count)) return true;
        seen_count = 0;
        if (!variable && type_holds(elem, t, true, seen, &seen_count)) return true;
    }
    return false;
}

/* The type of the elements of the view parameter the place `p` of the
 * body of `decl` is rooted at; NULL when it is not, or not known. */
static const Iron_Type *view_param_elem(const Iron_Node *decl, const Path *p) {
    if (p->cut || !at_view_param(decl, p) || !p->decl || p->decl->kind != IRON_NODE_PARAM) return NULL;
    const Iron_Type *t = referred(((const Iron_Param *)p->decl)->resolved_type);
    return t && t->kind == IRON_TYPE_VIEW ? t->view.elem : NULL;
}

/* A view of a place only the function itself can name (a list that is a
 * local of it), given to a function it was given: no caller reaches the
 * place, but the function behind the parameter is held to it all the same
 * when it is given two views of it (`g(l.view(), l.view_mut())`). The
 * entry names the local by its declaration, which stands for nothing else
 * in a caller. */
/* A place in a local variable itself: not behind a reference or a handle.
 * (Also a local of a callee, read back from that callee's entry where the
 * function is handed on: it has no symbol here.) */
static bool private_local(const Path *p) {
    const Iron_Node *d = p->decl;
    bool local = d && ((d->kind == IRON_NODE_VAL_DECL && !((const Iron_ValDecl *)d)->is_global) ||
                       (d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global));
    return local && !p->self && !p->indirect && p->handle < 0;
}

static bool note_private(const Path *p, Iron_OperandWrite *w) {
    if (!private_local(p)) return false;
    w->base = IRON_OPW_GLOBAL;
    w->global = p->decl;
    w->depth = p->depth;
    for (int k = 0; k < p->depth; k++) {
        w->steps[k] = p->steps[k];
        w->types[k] = p->types[k];
    }
    if (p->depth == 0) w->types[0] = p->type;
    w->opaque = p->cut;
    return true;
}

/* The place `p` of a lambda that is read as a function (lambda_list), when
 * it is one of the function the lambda is written in: a local by its
 * declaration, and any other (a `var` parameter, `self`) as a place the
 * list cannot name. */
static bool captured_note(const Iron_Node *decl, const Path *p, Iron_OperandWrite *w) {
    if (decl->kind != IRON_NODE_LAMBDA) return false;
    Iron_Node **params;
    int count, recv;
    decl_params(decl, &params, &count, &recv);
    for (int i = 0; i < count; i++)
        if (params[i] == p->decl) return false;
    memset(w, 0, sizeof(*w));
    if (note_private(p, w)) w->kind = w->base;
    else w->kind = w->base = IRON_OPW_ALL;
    return true;
}

static void held_entry(HeldAt *k, const Change *ch, int runs);

/* A change made while the holds of `k` are in use, for the list of
 * `k->decl`: an entry for each hold the function cannot compare it with. */
static void held_note(HeldAt *k, const Change *ch) {
    if (ch->kind == IRON_OPW_CALLS || ch->kind == IRON_OPW_BLOCKS) return;
    /* A lambda or a function named at the call: its changes come apart. */
    if (k->own && ch->kind == IRON_OPW_UNKNOWN && ch->arg_known) return;
    if (ch->kind == IRON_OPW_UNKNOWN) {
        /* A function the function was given may run: an entry for each it
         * may be, and one for a function that is not known. During the call
         * itself the place is lent while a given one runs (lend_note). */
        Iron_FnOrigins from;
        bool only = function_origins(k->table, k->decl, ch->fn, ch->at, &from);
        bool told = k->own && !k->holds[0].lender;
        for (int i = 0; !told && i < (int)arrlen(from.params); i++) held_entry(k, ch, from.params[i]);
        iron_borrow_origins_free(&from);
        if (only) return;
    }
    held_entry(k, ch, -1);
}

/* `runs`: for a function value that is run, the parameter it is; -1: none. */
static void held_entry(HeldAt *k, const Change *ch, int runs) {
    bool change_view = ch->kind == IRON_OPW_PARAM && under_view_param(k->decl, &ch->path);
    for (int i = 0; i < k->count; i++) {
        const Hold *h = &k->holds[i];
        if (h->how == HELD_NOT || other_kind_lent(h, ch)) continue;
        bool nameless = !h->path.self && !h->path.root && !h->path.decl && !h->path.far_global &&
                        !h->path.pointee;
        bool hold_view = h->path.cut ? nameless || at_view_param(k->decl, &h->path)
                                     : under_view_param(k->decl, &h->path);
        if (!hold_view && !change_view) continue;
        /* One view parameter for both: compared where it is written. */
        if (hold_view && change_view && !nameless && h->path.decl == ch->path.decl) continue;
        if (k->own && ch->through && ch->through == h->expr) continue;
        /* A change of a place that no list of the view's elements can be,
         * hold or lie in (a list of another type that is added to): no
         * caller can make the two one. */
        if (hold_view && !change_view && ch->kind == IRON_OPW_PARAM && !h->path.cut) {
            const Iron_Type *elem = view_param_elem(k->decl, &h->path);
            if (elem && !change_may_reach(elem, &ch->path)) continue;
        }
        Iron_OperandWrite w, d;
        memset(&w, 0, sizeof(w));
        memset(&d, 0, sizeof(d));
        if (ch->kind == IRON_OPW_PARAM) {
            if (!place_write(k->decl, &ch->path, ch->given, &d) && !captured_note(k->decl, &ch->path, &d))
                continue;
            d.opaque = ch->path.opaque || ch->path.cut;
            d.adds = ch->path.adds && !ch->path.cut && !d.opaque;
            d.drops = ch->path.drops;
        } else {
            d.kind = ch->kind;
            if (ch->kind == IRON_OPW_UNKNOWN) d.index = runs;
        }
        d.cause = ch->cause.line ? ch->cause : ch->at->span;
        if (!note_base(k->decl, &h->path, &w)) {
            if (!captured_note(k->decl, &h->path, &w)) continue;
            w.base = w.kind;
        }
        /* (A part with a `drop` block is compared by its name alone.) */
        if (w.base == IRON_OPW_ALL && (h->ends_only || ch->path.drops)) continue;
        w.kind = IRON_OPW_HELD;
        w.drops = h->ends_only;
        w.by_address = h->how == HELD_ADDRESS && w.base != IRON_OPW_ALL;
        w.own = k->own;
        w.during = during_intern(&d);
        w.cause = h->lent_at.line ? h->lent_at : h->expr->span;
        add_write(k->found, &w);
    }
}

static void report_held(Operands *c, const Iron_Node *call, const Hold *h, const Change *ch,
                        bool own);

/* The same change, for the check of a call: against each place as the call
 * names it. */
static void held_check(HeldAt *k, const Change *ch) {
    if (k->done || ch->kind == IRON_OPW_CALLS || ch->kind == IRON_OPW_BLOCKS) return;
    /* A lambda or a function named at the call: held_changes() reads what
     * it changes. */
    if (k->own && ch->kind == IRON_OPW_UNKNOWN && ch->arg_known) return;
    for (int i = 0; i < k->count && !k->done; i++) {
        const Hold *h = &k->holds[i];
        bool remote;
        if (h->how == HELD_NOT || !lent_hit(k->c, h, ch, &remote)) continue;
        /* As for an operand of a call written here (later_sink): what a
         * function value reaches behind a reference is not followed. */
        if (k->own && !k->any && ch->kind == IRON_OPW_UNKNOWN && !h->via_view && !h->path.given &&
            !is_mutable_global(&h->path) && !is_shared_local(k->c, &h->path))
            continue;
        if (k->own && !k->any && ch->through && ch->through == h->expr) continue;
        report_held(k->c, k->call, h, ch, k->own);
        k->done = true;
    }
}

static void held_meet(void *ctx, const Change *ch) {
    HeldAt *k = ctx;
    if (k->c) held_check(k, ch);
    else held_note(k, ch);
}

typedef struct {
    const Operands             *c;
    const Iron_BorrowSummaries *table;
    ChangeSink                  sink;
    void                       *ctx;
} GivenWalk;

static bool given_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    GivenWalk *g = v->ctx;
    if (n->kind != IRON_NODE_LAMBDA) return true;
    lambda_changes(g->c, g->table, n, g->sink, g->ctx);
    return false;
}

/* What the function the argument `a` of `n` is, or holds, changes when the
 * callee runs it: a function by its name, a lambda kept in a `val`, the
 * lambdas written in the argument. */
static void given_changes(const Operands *c, const Iron_BorrowSummaries *table, Iron_Node *n,
                          Iron_Node *a, ChangeSink sink, void *ctx) {
    const Iron_Node *named = val_function(a);
    const Iron_Node *kept = val_lambda(a);
    if (named) {
        callee_changes(c, table, n, named, true, sink, ctx);
    } else if (kept) {
        lambda_changes(c, table, kept, sink, ctx);
    } else {
        GivenWalk g = { c, table, sink, ctx };
        Iron_Visitor v = { &g, given_lambda_visit, NULL };
        iron_ast_walk(a, &v);
    }
}

/* What the call `n` itself changes while it holds what it was lent: its
 * callee, and the functions it is given, as check_call_own() reads them. */
static void own_changes(const Operands *c, const Iron_BorrowSummaries *table, Iron_Node *n,
                        const Iron_Node *callee, Iron_Node **args, int argc, ChangeSink sink,
                        void *ctx) {
    if (callee && arrlen(iron_borrow_structural_writes_of(callee)) > 0)
        callee_changes(c, table, n, callee, false, sink, ctx);
    if (!callee && n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        const Iron_Node *lambda = called_lambda(ce->callee);
        if (lambda) lambda_changes(c, table, lambda, sink, ctx);
        else if (value_call(ce)) {
            emit_unknown(sink, ctx, n, NULL, (Iron_Span){0}, ce->callee);
            value_call_views(c, table, n, args, argc, sink, ctx);
        }
    } else if (!callee && n->kind == IRON_NODE_METHOD_CALL) {
        bool field = false;
        if (unknown_method((const Iron_MethodCallExpr *)n, &field)) {
            emit_unknown(sink, ctx, n, NULL, (Iron_Span){0}, field ? n : NULL);
            if (field) value_call_views(c, table, n, args, argc, sink, ctx);
        }
    }
    for (int i = 0; i < argc; i++)
        if (args[i]) given_changes(c, table, n, args[i], sink, ctx);
}

/* The places the entry `w` (IRON_OPW_HELD) of `callee` names at the call
 * `n`, appended to `out` (stb_ds). */
static void held_holds(const Operands *c, const Iron_BorrowSummaries *table, Iron_Node *n,
                       const Iron_Node *callee, const Iron_OperandWrite *w, Hold **out) {
    Hold h;
    if (lend_hold(c, table, n, callee, w, &h)) {
        h.during = w->own;
        arrput(*out, h);
    }
    if (w->base != IRON_OPW_ALL) return;
    /* A place the entry cannot name: also somewhere under each view the
     * call gives, which may be a view of a list no reference reaches. */
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    for (int i = 0; i < argc; i++) {
        const Iron_Type *t = args[i] && is_expression(args[i]) ? referred(expr_type(args[i])) : NULL;
        bool under;
        if (!t || t->kind != IRON_TYPE_VIEW) continue;
        Hold v;
        memset(&v, 0, sizeof(v));
        if (!argument_place(c, table, args[i], &v.path, &under)) continue;
        v.path.cut = true;
        v.how = HELD_VALUE;
        v.during = true;
        v.expr = args[i];
        v.lender = callee;
        v.lent_at = w->cause;
        v.via_view = true;
        arrput(*out, v);
    }
}

/* The change the entry `w` (IRON_OPW_HELD) of `callee` names, as the call
 * `n` makes it here. */
static void held_changes(const Operands *c, const Iron_BorrowSummaries *table, Iron_Node *n,
                         const Iron_Node *callee, const Iron_OperandWrite *w, ChangeSink sink,
                         void *ctx) {
    Iron_Node **params, **args;
    int count, recv, argc;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv);
    call_parts(n, &receiver, &args, &argc);
    const Iron_OperandWrite *d = w->during;
    if (!d) {
        own_changes(c, table, n, callee, args, argc, sink, ctx);
        return;
    }
    if (d->kind == IRON_OPW_UNKNOWN && d->index >= recv && d->index - recv < argc &&
        count - recv == argc) {
        /* A function the call gives: what it changes, when this function
         * knows it. */
        Iron_Node *a = args[d->index - recv];
        if (!a) return;
        const Iron_Type *ft = a->kind != IRON_NODE_LAMBDA && is_expression(a) ? expr_type(a) : NULL;
        if (ft && !is_func_type(ft)) return;
        given_changes(c, table, n, a, sink, ctx);
        if (a->kind != IRON_NODE_LAMBDA && !function_named(a) && !held_lambda(a))
            emit_unknown(sink, ctx, n, callee, d->cause, a);
        return;
    }
    write_changes(c, table, n, callee, d, 1, false, sink, ctx);
}

/* The function a name stands for through a `val` that was given it
 * (`val f = walk`): what it lends and holds is known as for its name. */
static const Iron_Node *through_val(const Iron_Node *e) {
    for (int hop = 0; e && hop < 64 && e->kind == IRON_NODE_IDENT; hop++) {
        const Iron_Node *named = function_named(e);
        if (named) return hop > 0 ? named : NULL;
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        const Iron_Node *d = sym ? sym->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_VAL_DECL) return NULL;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count != 0) return NULL;
        e = vd->init;
    }
    return NULL;
}

/* The function the call `n` runs, when it is called through such a `val`
 * (`f(xs.view())`). */
static const Iron_Node *bound_function(const Iron_Node *n) {
    return n->kind == IRON_NODE_CALL ? through_val(((const Iron_CallExpr *)n)->callee) : NULL;
}

/* ── A view given to a function the function was given (#2734) ─────────────
 *
 * `func apply(g: func(View[H]) -> Void, v: View[H]) { g(v) }` with
 * `apply(walk, xs.view())`: what `walk` holds under its view parameter is
 * held under `xs`, and only the call that names both `walk` and the view
 * can say so. `apply` says which view it gives (IRON_OPW_GIVES); the call
 * that names the function reads that function's own entries (what it
 * holds while it makes a change, what it lends while a function runs) with
 * the view in the place of its parameter. A lambda written in the function
 * is read with its view parameter standing for each view it is given: by
 * the structural rule's readings where a function is checked
 * (iron_borrow_read_site), by g_given_params where its list is made. */

/* `group`: the call of the function that gives the view (views of two
 * calls are never one function's at one time); negative when not known. */
typedef struct { int slot; Path path; const Iron_Node *arg; int group; bool beside; } GivenView;

static bool same_group(int a, int b) { return a < 0 || b < 0 || a == b; }

typedef struct { const Iron_Node *call; int seen; int at; } GroupWalk;

static bool group_visit(Iron_Visitor *v, Iron_Node *n) {
    GroupWalk *g = v->ctx;
    if (n->kind != IRON_NODE_CALL) return g->at < 0;
    g->seen++;
    if (n == g->call) g->at = g->seen;
    return g->at < 0;
}

/* The number of the call `n` of the body of `decl` among the calls that
 * give views: the function and the place of the call in it, so that it is
 * the same in every reading and every round, and stays what it is where
 * the function is handed on. (Two calls that share a number are read as
 * one, which compares more.) Never negative, never 0 (a list read from a
 * stub, which does not say). */
static int call_group(const Iron_Node *decl, const Iron_Node *n) {
    GroupWalk g = { n, 0, -1 };
    Iron_Visitor v = { &g, group_visit, NULL };
    iron_ast_walk((Iron_Node *)decl, &v);
    char name[160];
    callee_text(decl, name, sizeof(name));
    if (decl->kind == IRON_NODE_LAMBDA)
        snprintf(name, sizeof(name), "%u:%u", (unsigned)decl->span.line, (unsigned)decl->span.col);
    unsigned h = 2166136261u;
    for (const char *c = name; *c; c++) h = (h ^ (unsigned char)*c) * 16777619u;
    h = h * 31u + (unsigned)(g.at < 0 ? 0 : g.at);
    int group = (int)(h & 0x3fffffffu);
    return group ? group : 1;
}
typedef struct { const Iron_Node *key; Path *value; } GivenParam;   /* stb_ds array of places */
typedef struct { const Iron_Node *param; Path path; } GivenPick;

/* The view parameters of the lambdas of the functions whose lists were
 * made, with the places they were given views of: kept for the program. */
static _Thread_local GivenParam *g_given_params;
/* The reading in force: each parameter of the site with one of its places. */
static _Thread_local GivenPick  *g_given_pick;

static void forget_given(void) {
    for (int i = 0; i < (int)hmlen(g_given_params); i++) arrfree(g_given_params[i].value);
    hmfree(g_given_params);
    g_given_params = NULL;
    arrfree(g_given_pick);
    g_given_pick = NULL;
}

static bool given_pick_place(const Iron_Node *e, Path *p) {
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    for (int i = 0; sym && i < (int)arrlen(g_given_pick); i++) {
        if (g_given_pick[i].param != sym->decl_node) continue;
        *p = g_given_pick[i].path;
        p->given = true;
        return true;
    }
    return false;
}

static bool path_same(const Path *a, const Path *b) {
    if (a->root != b->root || a->decl != b->decl || a->self != b->self || a->depth != b->depth ||
        a->cut != b->cut || a->pointee != b->pointee)
        return false;
    for (int i = 0; i < a->depth; i++)
        if (!step_eq(a->steps[i], b->steps[i])) return false;
    return true;
}

/* The steps of the entry `w` under the place `h->path`, as if the place
 * were written here (lend_hold). */
static void hold_steps(Hold *h, const Iron_OperandWrite *w) {
    Path *p = &h->path;
    bool unknown = false;
    int limit = steps_grown(p, w->depth);
    for (int k = 0; k < w->depth && !p->cut; k++) {
        if (p->depth >= limit) { path_goes_on(p, w->depth - k); p->type = NULL; break; }
        const Iron_Type *from = k == 0 && p->type ? p->type : w->types[k];
        if (!from) unknown = true;
        p->type = from;
        extend(p, w->steps[k], !w->steps[k], NULL);
    }
    if (w->depth > 0 && !p->cut) p->type = unknown ? NULL : end_type(p);
    if (unknown || w->opaque) p->cut = true;
}

static void held_site_walk(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                           Iron_Node *body, Iron_OperandWrite **found);
static void report_held(Operands *c, const Iron_Node *call, const Hold *h, const Change *ch,
                        bool own);
typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node            *decl;
    Iron_OperandWrite         **found;
} HeldWalk;

/* A place nothing names: any a reference reaches. */
static bool nameless(const Path *p) {
    return !p->self && !p->root && !p->decl && !p->far_global && !p->pointee;
}

/* May a view of elements `a` and one of elements `b` be of one list, or of
 * a list and one that an element of it holds? */
static bool elems_meet(const Iron_Type *a, const Iron_Type *b) {
    const Iron_Type *seen[32];
    int count = 0;
    if (type_holds(a, b, true, seen, &count)) return true;
    count = 0;
    return type_holds(b, a, true, seen, &count);
}

static bool view_params_meet(const Iron_Node *fn, int i, int j) {
    Iron_Node **params;
    int count, recv;
    decl_params(fn, &params, &count, &recv);
    if (i < 0 || j < 0 || i >= count || j >= count) return true;
    const Iron_Type *a = params[i] && params[i]->kind == IRON_NODE_PARAM
        ? referred(((const Iron_Param *)params[i])->resolved_type) : NULL;
    const Iron_Type *b = params[j] && params[j]->kind == IRON_NODE_PARAM
        ? referred(((const Iron_Param *)params[j])->resolved_type) : NULL;
    if (!a || !b || a->kind != IRON_TYPE_VIEW || b->kind != IRON_TYPE_VIEW) return true;
    return elems_meet(a->view.elem, b->view.elem);
}

/* The function `fn` runs, called by the callee of `n` or by what that
 * calls, with its parameters views of the places of `gv`: each place it
 * holds under them, against the change it makes meanwhile. */
static void given_function_holds(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n,
                           const Iron_Node *fn, const Iron_OperandWrite *ws, const GivenView *gv) {
    for (int i = 0; i < (int)arrlen(ws); i++) {
        const Iron_OperandWrite *w = &ws[i];
        if (w->kind != IRON_OPW_HELD && w->kind != IRON_OPW_LENDS) continue;
        if (w->base == IRON_OPW_SELF) continue;
        if (k->c && hmgeti(k->c->reported, n) >= 0) return;
        bool own = w->kind == IRON_OPW_HELD ? w->own : true;
        Hold *hs = NULL;
        int *hg = NULL;   /* the group of each */
        Hold h;
        if (w->base == IRON_OPW_PARAM || w->base == IRON_OPW_ALL) {
            for (int g = 0; g < (int)arrlen(gv); g++) {
                if (w->base == IRON_OPW_PARAM && gv[g].slot >= 0 && gv[g].slot != w->base_index)
                    continue;
                memset(&h, 0, sizeof(h));
                h.path = gv[g].path;
                h.how = w->by_address ? HELD_ADDRESS : HELD_VALUE;
                h.ends_only = w->drops;
                h.expr = gv[g].arg;
                h.lender = fn;
                h.lent_at = w->cause;
                h.via_view = true;
                if (w->base == IRON_OPW_ALL) h.path.cut = true;
                else hold_steps(&h, w);
                arrput(hs, h);
                arrput(hg, gv[g].group);
            }
        }
        if (w->base != IRON_OPW_PARAM && lend_hold(k->c, table, n, fn, w, &h)) {
            h.expr = n;
            arrput(hs, h);
            arrput(hg, -1);
        }
        for (int g = 0; g < (int)arrlen(hs); g++) hs[g].during = own;
        if (arrlen(hs) > 0) {
            HeldAt u = *k;
            u.holds = hs;
            u.count = (int)arrlen(hs);
            u.own = own;
            u.any = w->kind == IRON_OPW_HELD && !w->during;
            u.done = false;
            const Iron_OperandWrite *d = w->kind == IRON_OPW_HELD ? w->during : NULL;
            if (w->kind == IRON_OPW_LENDS) {
                /* While a function it is given runs: which, its caller
                 * does not say here. */
                emit_unknown(held_meet, &u, n, fn, w->cause, NULL);
            } else if (!d) {
                emit_kind(held_meet, &u, IRON_OPW_ALL, n, fn, w->cause);
            } else if (d->kind == IRON_OPW_PARAM) {
                for (int g = 0; g < (int)arrlen(gv); g++) {
                    if (gv[g].slot >= 0 && gv[g].slot != d->index) continue;
                    Hold under;
                    memset(&under, 0, sizeof(under));
                    under.path = gv[g].path;
                    hold_steps(&under, d);
                    under.path.type = NULL;
                    under.path.opaque = d->opaque;
                    under.path.adds = d->adds && !under.path.cut && !d->opaque;
                    under.path.drops = d->drops;
                    /* The views of one call of the function only: those of
                     * another call are not this one's. */
                    Hold *sub = NULL;
                    for (int j = 0; j < (int)arrlen(hs); j++) {
                        if (!same_group(hg[j], gv[g].group)) continue;
                        /* Two views nothing is known of: by their types. */
                        if (w->base == IRON_OPW_PARAM && nameless(&hs[j].path) && nameless(&gv[g].path) &&
                            !view_params_meet(fn, w->base_index, d->index))
                            continue;
                        arrput(sub, hs[j]);
                    }
                    if (arrlen(sub) > 0) {
                        HeldAt u2 = u;
                        u2.holds = sub;
                        u2.count = (int)arrlen(sub);
                        /* (Through another parameter of `fn` than the one
                         * the place is held under, whatever expression the
                         * two views were made by: not "through what it was
                         * lent".) */
                        emit_through(held_meet, &u2, &under.path, n, fn, d->cause, NULL);
                    }
                    arrfree(sub);
                }
            } else if (d->kind == IRON_OPW_UNKNOWN && d->index >= 0) {
                emit_unknown(held_meet, &u, n, fn, d->cause, NULL);
            } else if (d->kind != IRON_OPW_SELF) {
                write_changes(k->c, table, n, fn, d, 1, true, held_meet, &u);
            }
        }
        arrfree(hs);
        arrfree(hg);
    }
}

/* Does a function of type `ft` take a writable view and another view that
 * may be of one list? */
static bool func_views_meet(const Iron_Type *ft) {
    for (int i = 0; i < ft->func.param_count; i++) {
        const Iron_Type *a = referred(ft->func.param_types[i]);
        if (!a) return true;
        if (a->kind != IRON_TYPE_VIEW || !a->view.is_mut) continue;
        for (int j = 0; j < ft->func.param_count; j++) {
            const Iron_Type *b = j == i ? NULL : referred(ft->func.param_types[j]);
            if (j != i && (!b || (b->kind == IRON_TYPE_VIEW && elems_meet(a->view.elem, b->view.elem))))
                return true;
        }
    }
    return false;
}

/* A function this call gives its callee that is known by nothing here (the
 * result of a call, a field, an element): it may hold any place under a
 * view it is given while it writes through a writable view of the same
 * call. `ft` is its type, NULL when not known. */
static void unknown_function_holds(HeldAt *k, Iron_Node *n, const Iron_Node *callee,
                                   const Iron_Type *ft, const GivenView *gv) {
    ft = strip_null(ft);
    if (ft && ft->kind != IRON_TYPE_FUNC) ft = NULL;
    /* A function that takes no writable view writes through none. */
    bool writes = !ft;
    int views = 0;
    for (int i = 0; ft && i < ft->func.param_count; i++) {
        const Iron_Type *t = referred(ft->func.param_types[i]);
        if (!t || t->kind != IRON_TYPE_VIEW) continue;
        views++;
        if (t->view.is_mut) writes = true;
    }
    if (!writes || (ft && views < 2)) return;
    for (int g = 0; g < (int)arrlen(gv); g++) {
        if (k->c && hmgeti(k->c->reported, n) >= 0) return;
        int slot = gv[g].slot;
        if (ft && slot >= 0 && slot < ft->func.param_count) {
            const Iron_Type *t = referred(ft->func.param_types[slot]);
            if (t && t->kind == IRON_TYPE_VIEW && !t->view.is_mut) continue;
        }
        Hold *sub = NULL;
        for (int j = 0; j < (int)arrlen(gv); j++) {
            if (!same_group(gv[j].group, gv[g].group)) continue;
            /* One parameter is one of the two; a view the callee does not
             * say the parameter of may be any, this one twice as well. */
            if (slot >= 0 && (j == g || gv[j].slot == slot)) continue;
            if (ft && nameless(&gv[j].path) && nameless(&gv[g].path) && !func_views_meet(ft)) continue;
            /* Two local variables are two lists. */
            if (j != g && private_local(&gv[j].path) && private_local(&gv[g].path) &&
                gv[j].path.decl != gv[g].path.decl)
                continue;
            Hold h;
            memset(&h, 0, sizeof(h));
            h.path = gv[j].path;
            h.path.cut = true;
            h.how = HELD_VALUE;
            h.during = true;
            h.expr = gv[j].arg;
            h.lender = callee;
            h.lent_at = n->span;
            h.via_view = true;
            h.by_unknown = true;
            arrput(sub, h);
        }
        if (arrlen(sub) > 0) {
            HeldAt u = *k;
            u.holds = sub;
            u.count = (int)arrlen(sub);
            u.own = true;
            u.any = false;
            u.done = false;
            Path p = gv[g].path;
            if (!p.cut) extend(&p, NULL, true, NULL);
            p.type = NULL;
            p.opaque = true;
            p.adds = false;
            emit_through(held_meet, &u, &p, n, callee, n->span, NULL);
        }
        arrfree(sub);
    }
}

static void given_lambda_check(HeldAt *k, Iron_Node *n, const Iron_Node *callee,
                               const Iron_Node *lambda, const GivenView *gv);

/* The lambda `lambda` of the body of `k->decl` runs with its parameters
 * views of the places of `gv`: its body is read once more with them, for
 * the list. */
static void given_lambda(HeldAt *k, const Iron_BorrowSummaries *table, const Iron_Node *lambda,
                         const GivenView *gv) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    for (int g = 0; g < (int)arrlen(gv); g++) {
        for (int i = 0; i < le->param_count; i++) {
            const Iron_Node *param = le->params[i];
            const Iron_Type *pt = param && param->kind == IRON_NODE_PARAM
                ? referred(((const Iron_Param *)param)->resolved_type) : NULL;
            if (!pt || pt->kind != IRON_TYPE_VIEW || (gv[g].slot >= 0 && gv[g].slot != i)) continue;
            ptrdiff_t at = hmgeti(g_given_params, param);
            Path *have = at >= 0 ? g_given_params[at].value : NULL;
            bool known = false;
            for (int j = 0; !known && j < (int)arrlen(have); j++) known = path_same(&have[j], &gv[g].path);
            if (known) continue;
            arrput(have, gv[g].path);
            hmput(g_given_params, param, have);
        }
    }
    if (le->body) held_site_walk(table, k->decl, le->body, k->found);
}

/* ── A function given to a function value (#2991) ─────────────────────────
 *
 * `func call(a: func(G) -> Void, g: G) { a(g) }` with `call(ap, inner)`:
 * what `ap` does with the function it is given (the views it gives it, the
 * places it lends while it runs) it does with `inner`, and only the call
 * that names `ap` can say so. `call` says that it runs the one with the
 * other (IRON_OPW_PASSES); the call reads the list of `ap` as if it had
 * written `ap(inner)`. A function value nothing is known of in the place
 * of `ap` may give `inner` any view, and one list twice. */

/* What an expression of function type is. */
typedef enum { FN_KNOWN, FN_LAMBDA, FN_MINE, FN_UNKNOWN } FnKind;
typedef struct {
    FnKind           kind;
    const Iron_Node *decl;    /* KNOWN: the function; LAMBDA: the lambda */
    const Iron_Node *owner;   /* LAMBDA: the function it is written in, NULL for a global's */
    bool             far;     /* LAMBDA: not written in the function that is read */
    int              index;   /* MINE: the parameter of the function that is read */
    const Iron_Type *type;    /* NULL: not known */
    const Iron_Node *arg;     /* the expression, for the report */
} FnRef;
/* A function given as the argument `slot` (-1: any) of a function. Two of
 * one slot are two calls that are told apart by nothing. */
typedef struct { int slot; FnRef fn; } GivenFn;

/* Whether `t` may be the type of a function: one, a type parameter, or not
 * known. */
static bool may_be_function(const Iron_Type *t) {
    const Iron_Type *s = strip_null(t);
    return !s || s->kind == IRON_TYPE_FUNC || s->kind == IRON_TYPE_GENERIC_PARAM;
}

/* The parameter of `decl` the name `e` stands for, directly or through a
 * `val`, when it may be a function; -1 when it is none. */
static int passed_param(const Iron_Node *decl, const Iron_Node *e) {
    const Iron_Node *d = NULL;
    for (int hop = 0; e && hop < 64 && e->kind == IRON_NODE_IDENT; hop++) {
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        d = sym ? sym->decl_node : NULL;
        if (!d || d->kind != IRON_NODE_VAL_DECL) break;
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count != 0) return -1;
        e = vd->init;
        d = NULL;
    }
    if (!d || d->kind != IRON_NODE_PARAM || !may_be_function(((const Iron_Param *)d)->resolved_type))
        return -1;
    Iron_Node **params;
    int count, recv;
    decl_params(decl, &params, &count, &recv);
    for (int i = recv; i < count; i++)
        if (params[i] == d) return i;
    return -1;
}

/* What the expression `e` of the body of `decl` is, when it may be a
 * function. */
static bool fn_ref(const Iron_Node *decl, const Iron_Node *e, FnRef *r) {
    if (!e || !is_expression(e)) return false;
    memset(r, 0, sizeof(*r));
    r->index = -1;
    r->arg = e;
    r->type = ((const Iron_ExprNode *)e)->resolved_type;
    const Iron_Node *named = function_named(e);
    if (!named) named = through_val(e);
    if (named) {
        r->kind = FN_KNOWN;
        r->decl = named;
        return true;
    }
    if (e->kind != IRON_NODE_LAMBDA && !may_be_function(r->type)) return false;
    const Iron_Node *lambda = e->kind == IRON_NODE_LAMBDA ? e : val_lambda(e);
    if (lambda) {
        r->kind = FN_LAMBDA;
        r->decl = lambda;
        r->owner = decl;
        for (const Iron_Node *x = e; x && x->kind == IRON_NODE_IDENT;) {
            const Iron_Symbol *sym = ((const Iron_Ident *)x)->resolved_sym;
            const Iron_Node *d = sym ? sym->decl_node : NULL;
            if (!d || d->kind != IRON_NODE_VAL_DECL) break;
            if (((const Iron_ValDecl *)d)->is_global) { r->far = true; r->owner = NULL; break; }
            x = ((const Iron_ValDecl *)d)->init;
        }
        return true;
    }
    r->index = passed_param(decl, e);
    if (r->index < 0) {
        /* Through a `var`, a value it was put in, the result of a call. */
        Iron_FnOrigins from;
        if (function_origins(iron_borrow_structural_summaries(), decl, e, NULL, &from) &&
            arrlen(from.params) == 1)
            r->index = from.params[0];
        iron_borrow_origins_free(&from);
    }
    r->kind = r->index >= 0 ? FN_MINE : FN_UNKNOWN;
    return true;
}

static void unknown_ref(FnRef *r, const Iron_Type *type, const Iron_Node *arg) {
    memset(r, 0, sizeof(*r));
    r->kind = FN_UNKNOWN;
    r->index = -1;
    r->type = type;
    r->arg = arg;
}

/* -- The list of a lambda --
 *
 * What a lambda holds, lends, gives and passes, with its parameters named
 * as those of a function are: read where it is needed, since the table has
 * an entry for functions alone. The lambdas read for one answer are kept
 * until it is given (a chain of them is otherwise read twice for each one
 * in it). A lambda that is met while it is being read is one nothing is
 * known of. */
typedef struct { const Iron_Node *key; Iron_OperandWrite *value; } LambdaList;
static _Thread_local LambdaList *g_lambda_lists;
static _Thread_local NodeSet    *g_lambda_open;
/* The function the lambda that is read is written in: the names of views
 * are kept by function (given_readings). */
static _Thread_local const Iron_Node *g_lambda_owner;

static bool lambda_list_visit(Iron_Visitor *v, Iron_Node *n) {
    HeldWalk *w = v->ctx;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT)
        lend_visit(w->table, w->decl, n, w->found);
    held_visit(w->table, w->decl, n, w->found);
    return true;
}

/* (stb_ds, the caller's to free.) */
static Iron_OperandWrite *lambda_list(const Iron_BorrowSummaries *table, const Iron_Node *lambda,
                                      const Iron_Node *owner) {
    Iron_OperandWrite *out = NULL;
    ptrdiff_t at = hmgeti(g_lambda_lists, lambda);
    if (at >= 0) {
        const Iron_OperandWrite *have = g_lambda_lists[at].value;
        for (int i = 0; i < (int)arrlen(have); i++) arrput(out, have[i]);
        return out;
    }
    Iron_Node *body = ((const Iron_LambdaExpr *)lambda)->body;
    if (!body || hmgeti(g_lambda_open, lambda) >= 0) {
        add_unknown_held(&out);
        add_unknown_lend(&out);
        add_unknown_passes(&out);
        Iron_OperandWrite w;
        memset(&w, 0, sizeof(w));
        w.kind = IRON_OPW_GIVES;
        w.base = IRON_OPW_ALL;
        w.index = w.slot = w.group = -1;
        w.beside = true;
        add_write(&out, &w);
        return out;
    }
    if (!has_view_param(lambda) && !has_function_param(lambda)) return NULL;
    hmput(g_lambda_open, lambda, 1);
    GivenParam *outer = g_given_params;
    GivenPick *outer_pick = g_given_pick;
    const Iron_Node *outer_owner = g_lambda_owner;
    g_given_params = NULL;
    g_given_pick = NULL;
    g_lambda_owner = owner;
    HeldWalk w = { table, lambda, &out };
    Iron_Visitor v = { &w, lambda_list_visit, NULL };
    iron_ast_walk(body, &v);
    for (int i = 0; i < (int)hmlen(g_given_params); i++) arrfree(g_given_params[i].value);
    hmfree(g_given_params);
    arrfree(g_given_pick);
    g_given_params = outer;
    g_given_pick = outer_pick;
    g_lambda_owner = outer_owner;
    (void)hmdel(g_lambda_open, lambda);
    if (hmlen(g_lambda_open) == 0) {
        for (int i = 0; i < (int)hmlen(g_lambda_lists); i++) arrfree(g_lambda_lists[i].value);
        hmfree(g_lambda_lists);
        hmfree(g_lambda_open);
        g_lambda_lists = NULL;
        g_lambda_open = NULL;
        return out;
    }
    Iron_OperandWrite *kept = NULL;
    for (int i = 0; i < (int)arrlen(out); i++) arrput(kept, out[i]);
    hmput(g_lambda_lists, lambda, kept);
    return out;
}

/* The list of a function that is known (KNOWN, LAMBDA). `*own` is what the
 * caller frees. */
static const Iron_OperandWrite *ref_list(const Iron_BorrowSummaries *table, const FnRef *r,
                                         Iron_OperandWrite **own) {
    *own = NULL;
    if (r->kind == FN_KNOWN) return iron_borrow_structural_writes_of(r->decl);
    if (r->kind == FN_LAMBDA) *own = lambda_list(table, r->decl, r->owner);
    return *own;
}

static uint64_t passed_hash(uint64_t h, const Iron_OperandWrite *ws, NodeSet **seen) {
    for (int i = 0; i < (int)arrlen(ws); i++) {
        const Iron_OperandWrite *w = &ws[i];
        if (w->kind != IRON_OPW_PASSES || !w->global || hmgeti(*seen, w->global) >= 0) continue;
        hmput(*seen, w->global, 1);
        FnRef r;
        memset(&r, 0, sizeof(r));
        r.kind = w->global->kind == IRON_NODE_LAMBDA ? FN_LAMBDA : FN_KNOWN;
        r.decl = w->global;
        r.owner = w->owner;
        Iron_OperandWrite *own;
        const Iron_OperandWrite *theirs = ref_list(iron_borrow_structural_summaries(), &r, &own);
        h = (h ^ iron_borrow_operand_writes_hash(theirs)) * 0x100000001b3ull;
        h = passed_hash(h, theirs, seen);
        arrfree(own);
    }
    return h;
}

uint64_t iron_borrow_operand_passed_hash(const Iron_Node *decl) {
    NodeSet *seen = NULL;
    uint64_t h = passed_hash(0x70617373ull, iron_borrow_structural_writes_of(decl), &seen);
    hmfree(seen);
    return h;
}

/* -- What is given to a function -- */

/* The views of `gv` are given to the function `g`, by the callee `callee`
 * of `n` or by what that runs (NULL: not known which): what `g` holds under
 * them. */
static void give_views(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n,
                       const Iron_Node *callee, const FnRef *g, const GivenView *gv) {
    if (arrlen(gv) == 0) return;
    bool any = false;
    for (int i = 0; !any && i < (int)arrlen(gv); i++) any = nameless(&gv[i].path);
    if (g->kind == FN_KNOWN || (g->kind == FN_LAMBDA && (g->far || any))) {
        Iron_OperandWrite *own;
        const Iron_OperandWrite *ws = ref_list(table, g, &own);
        given_function_holds(k, table, n, g->decl, ws, gv);
        arrfree(own);
    } else if (g->kind == FN_LAMBDA && k->c) {
        /* (The readings of the structural rule give the parameter the
         * views that rule knows by name; these are all of them.) */
        given_lambda_check(k, n, callee, g->decl, gv);
    } else if (g->kind == FN_LAMBDA) {
        given_lambda(k, table, g->decl, gv);
    } else if (g->kind == FN_UNKNOWN) {
        unknown_function_holds(k, n, callee, g->type, gv);
        /* The callee gives it, beside a view, a function of its own
         * making: whether that changes what the view is of (a list
         * that is a local of the callee) only the callee's body says,
         * and what this function holds meanwhile nothing says. */
        for (int i = 0; k->c && i < (int)arrlen(gv); i++) {
            if (!gv[i].beside || hmgeti(k->c->reported, n) >= 0) continue;
            Hold h;
            memset(&h, 0, sizeof(h));
            h.path = gv[i].path;
            h.path.cut = true;
            h.how = HELD_VALUE;
            h.during = true;
            h.expr = gv[i].arg ? gv[i].arg : n;
            h.lender = callee;
            h.lent_at = n->span;
            h.via_view = true;
            h.by_unknown = true;
            Change ch;
            memset(&ch, 0, sizeof(ch));
            ch.kind = IRON_OPW_UNKNOWN;
            ch.at = n;
            ch.callee = callee;
            ch.cause = n->span;
            report_held(k->c, n, &h, &ch, true);
        }
    } else if (!k->c) {
        /* A function this function was given, handed on: the view is
         * given to that one. (Where the function is checked: its callers
         * name it.) */
        for (int i = 0; i < (int)arrlen(gv); i++) {
            Iron_OperandWrite w;
            memset(&w, 0, sizeof(w));
            if (!note_base(k->decl, &gv[i].path, &w) && !note_private(&gv[i].path, &w)) continue;
            w.kind = IRON_OPW_GIVES;
            w.index = w.base == IRON_OPW_ALL ? -1 : g->index;
            w.slot = w.base == IRON_OPW_ALL ? -1 : gv[i].slot;
            w.group = w.base == IRON_OPW_ALL || gv[i].group < 0 ? -1 : gv[i].group;
            w.beside = gv[i].beside;
            w.cause = n->span;
            add_write(k->found, &w);
        }
    }
}

/* A function runs only what one of its parameters is, and is given to that
 * what a parameter of the parameter is: each step goes down one level of a
 * function type, so the readings of a call end. What is bounded is their
 * number, and past the bound the answer is "anything" (too_many_passes). */
#define PASS_STEPS 4096
#define PASS_DEPTH 256
static _Thread_local int g_pass_steps;

static void run_given(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n, const FnRef *a,
                      const GivenFn *fns, const GivenView *views, int group, int depth);

/* More functions run with one another than are read: whatever they do. In
 * the function that is checked the call is reported as one that gives `g`
 * to a function nothing is known of; in a list, the function may do
 * anything with what it is given. */
static void too_many_passes(HeldAt *k, Iron_Node *n, const FnRef *g) {
    if (!k->c) {
        add_unknown_held(k->found);
        add_unknown_lend(k->found);
        add_unknown_passes(k->found);
        return;
    }
    Hold h;
    memset(&h, 0, sizeof(h));
    h.path.handle = h.path.unstable = -1;
    h.path.indirect = h.path.cut = true;
    h.how = HELD_VALUE;
    h.during = true;
    h.expr = g->arg ? g->arg : n;
    h.lender = g->kind == FN_KNOWN || g->kind == FN_LAMBDA ? g->decl : NULL;
    h.lent_at = n->span;
    h.via_view = true;
    h.by_unknown = !h.lender;
    Change ch;
    memset(&ch, 0, sizeof(ch));
    ch.kind = IRON_OPW_UNKNOWN;
    ch.at = n;
    ch.cause = n->span;
    report_held(k->c, n, &h, &ch, true);
}

/* The function `g` is run by a function nothing is known of: with any
 * view, one list twice among them, and with any function. */
static void given_any(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n, const FnRef *g,
                      int depth) {
    const Iron_Type *ft = strip_null(g->type);
    if (ft && ft->kind != IRON_TYPE_FUNC) ft = NULL;
    bool views = !ft;
    GivenFn *fns = NULL;
    for (int i = 0; ft && i < ft->func.param_count; i++) {
        const Iron_Type *t = referred(ft->func.param_types[i]);
        if (!t || t->kind == IRON_TYPE_VIEW || t->kind == IRON_TYPE_GENERIC_PARAM) views = true;
        if (is_func_type(t)) {
            GivenFn f = { i, { 0 } };
            unknown_ref(&f.fn, t, g->arg);
            arrput(fns, f);
        }
    }
    if (views) {
        GivenView v;
        memset(&v, 0, sizeof(v));
        v.slot = v.group = -1;
        v.path.handle = v.path.unstable = -1;
        v.path.indirect = v.path.cut = true;
        v.arg = n;
        GivenView *gv = NULL;
        arrput(gv, v);
        give_views(k, table, n, NULL, g, gv);
        arrfree(gv);
    }
    if (arrlen(fns) > 0) run_given(k, table, n, g, fns, NULL, -1, depth + 1);
    arrfree(fns);
}

/* The places the entry `w` (GIVES, LENDS) of the function `fn` names, when
 * `fn` runs with `views` as its arguments and is no callee of `n`. */
static void passed_places(const HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n,
                          const Iron_Node *fn, const Iron_OperandWrite *w, const GivenView *views,
                          Hold **out) {
    Hold h;
    if (w->base != IRON_OPW_PARAM) {
        if (lend_hold(k->c, table, n, fn, w, &h)) {
            h.expr = n;
            arrput(*out, h);
        }
        if (w->base != IRON_OPW_ALL) return;
    }
    bool found = false;
    for (int i = 0; i < (int)arrlen(views); i++) {
        if (w->base == IRON_OPW_PARAM && views[i].slot >= 0 && views[i].slot != w->base_index) continue;
        memset(&h, 0, sizeof(h));
        h.path = views[i].path;
        h.how = w->by_address ? HELD_ADDRESS : HELD_VALUE;
        h.ends_only = w->drops;
        h.during = true;
        h.expr = views[i].arg ? views[i].arg : n;
        h.lender = fn;
        h.lent_at = w->cause;
        h.via_view = true;
        if (w->base == IRON_OPW_ALL) h.path.cut = true;
        else hold_steps(&h, w);
        arrput(*out, h);
        found = true;
    }
    if (found || w->base != IRON_OPW_PARAM) return;
    /* An argument the list does not record (a handle): the parameter
     * itself, which is one value for all that `fn` does with it. */
    Iron_Node **params;
    int count, recv;
    decl_params(fn, &params, &count, &recv);
    memset(&h, 0, sizeof(h));
    h.path.handle = h.path.alias = h.path.unstable = -1;
    h.path.type = w->types[0];
    if (w->base_index >= 0 && w->base_index < count) h.path.decl = params[w->base_index];
    h.how = w->by_address ? HELD_ADDRESS : HELD_VALUE;
    h.ends_only = w->drops;
    h.during = true;
    h.expr = n;
    h.lender = fn;
    h.lent_at = w->cause;
    hold_steps(&h, w);
    arrput(*out, h);
}

/* While the function `g` runs, the place `h` is held by the function that
 * runs it: what `g` changes, against the place. */
static void lent_while(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n, const FnRef *g,
                       const Hold *h) {
    if (g->kind == FN_MINE) {
        if (k->c) return;
        LendSink s = { table, k->decl, k->found, h, 1, n, NULL };
        lend_note(&s, g->index);
        return;
    }
    HeldAt u = *k;
    u.holds = h;
    u.count = 1;
    u.own = true;
    u.any = false;
    u.done = false;
    if (g->kind == FN_KNOWN) callee_changes(k->c, table, n, g->decl, true, held_meet, &u);
    else if (g->kind == FN_LAMBDA) lambda_changes(g->far ? NULL : k->c, table, g->decl, held_meet, &u);
    else emit_unknown(held_meet, &u, n, h->lender, h->lent_at, NULL);
}

/* The function the entry `w` (PASSES) of `fn` hands on, of those `fn` was
 * given: appended to `out`. */
static void passed_functions(const Iron_OperandWrite *w, const GivenFn *fns, Iron_Node *n, int slot,
                             GivenFn **out) {
    GivenFn f = { slot, { 0 } };
    if (w->base == IRON_OPW_GLOBAL && w->global) {
        f.fn.kind = w->global->kind == IRON_NODE_LAMBDA ? FN_LAMBDA : FN_KNOWN;
        f.fn.decl = w->global;
        f.fn.owner = w->owner;
        f.fn.far = true;
        f.fn.index = -1;
        f.fn.type = w->pointee;
        f.fn.arg = n;
        arrput(*out, f);
        return;
    }
    bool found = false;
    for (int i = 0; w->base == IRON_OPW_PARAM && i < (int)arrlen(fns); i++) {
        if (fns[i].slot >= 0 && fns[i].slot != w->base_index) continue;
        f.fn = fns[i].fn;
        arrput(*out, f);
        found = true;
    }
    /* (A parameter of a type parameter that this call gives something
     * else than a function.) */
    if (found || w->base == IRON_OPW_PARAM) return;
    unknown_ref(&f.fn, w->pointee, n);
    arrput(*out, f);
}

/* The function `fn` (its list `ws`) runs with the functions `fns` as its
 * arguments: those it hands on to one of them, with the views it gives
 * that one in the same call. `callee`: `fn` is what the call `n` runs, and
 * its places are those of the arguments of `n`. */
static void run_passes(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n,
                       const Iron_Node *fn, const Iron_OperandWrite *ws, const GivenFn *fns,
                       const GivenView *views, bool callee, int depth) {
    for (int i = 0; i < (int)arrlen(ws); i++) {
        const Iron_OperandWrite *w = &ws[i];
        if (w->kind != IRON_OPW_PASSES) continue;
        if (k->c && hmgeti(k->c->reported, n) >= 0) return;
        if (w->index < 0) {
            /* More than is recorded: each may be run by any other. */
            for (int j = 0; j < (int)arrlen(fns); j++) given_any(k, table, n, &fns[j].fn, depth + 1);
            return;
        }
        /* One reading for each call of the function value. */
        bool seen = false;
        for (int j = 0; !seen && j < i; j++)
            seen = ws[j].kind == IRON_OPW_PASSES && ws[j].index == w->index && ws[j].group == w->group;
        if (seen) continue;
        GivenFn *theirs = NULL;
        GivenView *gv = NULL;
        for (int j = i; j < (int)arrlen(ws); j++)
            if (ws[j].kind == IRON_OPW_PASSES && ws[j].index == w->index && ws[j].group == w->group)
                passed_functions(&ws[j], fns, n, ws[j].slot, &theirs);
        for (int j = 0; j < (int)arrlen(ws); j++) {
            if (ws[j].kind != IRON_OPW_GIVES || !same_group(ws[j].group, w->group) ||
                (ws[j].index >= 0 && ws[j].index != w->index))
                continue;
            Hold *places = NULL;
            if (callee) held_holds(k->c, table, n, fn, &ws[j], &places);
            else passed_places(k, table, n, fn, &ws[j], views, &places);
            for (int p = 0; p < (int)arrlen(places); p++) {
                GivenView v = { ws[j].slot, places[p].path, places[p].expr, ws[j].group, ws[j].beside };
                arrput(gv, v);
            }
            arrfree(places);
        }
        for (int j = 0; arrlen(theirs) > 0 && j < (int)arrlen(fns); j++)
            if (fns[j].slot < 0 || fns[j].slot == w->index)
                run_given(k, table, n, &fns[j].fn, theirs, gv, w->group, depth + 1);
        arrfree(theirs);
        arrfree(gv);
    }
}

typedef struct { const Operands *c; bool found; } ReportedIn;

static bool reported_in_visit(Iron_Visitor *v, Iron_Node *n) {
    ReportedIn *r = v->ctx;
    NodeSet *set = r->c->reported;
    if (set && hmgeti(set, n) >= 0) r->found = true;
    return !r->found;
}

/* Was something in the body of `lambda` reported already? */
static bool reported_in(const Operands *c, const Iron_Node *lambda) {
    ReportedIn r = { c, false };
    Iron_Visitor v = { &r, reported_in_visit, NULL };
    Iron_Node *body = ((const Iron_LambdaExpr *)lambda)->body;
    if (body) iron_ast_walk(body, &v);
    return r.found;
}

/* The function `a` runs with the functions `fns` and the views `views` as
 * its arguments, in the call numbered `group`: what it does with the
 * functions. (What it holds under the views is give_views()'s.) */
static void run_given(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n, const FnRef *a,
                      const GivenFn *fns, const GivenView *views, int group, int depth) {
    if (arrlen(fns) == 0 || (k->c && hmgeti(k->c->reported, n) >= 0)) return;
    if (depth > PASS_DEPTH || ++g_pass_steps > PASS_STEPS) {
        too_many_passes(k, n, &fns[0].fn);
        return;
    }
    if (a->kind == FN_MINE) {
        for (int i = 0; !k->c && i < (int)arrlen(fns); i++) {
            const FnRef *g = &fns[i].fn;
            Iron_OperandWrite w;
            any_passed(&w, n->span);
            w.index = a->index;
            w.slot = fns[i].slot;
            w.group = group;
            if (g->kind == FN_KNOWN || g->kind == FN_LAMBDA) {
                w.base = IRON_OPW_GLOBAL;
                w.global = g->decl;
                w.owner = g->owner;
                w.pointee = g->type;
            } else if (g->kind == FN_MINE) {
                w.base = IRON_OPW_PARAM;
                w.base_index = g->index;
            } else {
                w.pointee = g->type;
            }
            add_write(k->found, &w);
        }
        return;
    }
    if (a->kind == FN_UNKNOWN) {
        for (int i = 0; i < (int)arrlen(fns); i++) given_any(k, table, n, &fns[i].fn, depth);
        return;
    }
    /* A lambda of the function that is checked is read where it is written
     * too: what was reported there is not reported again at the call. */
    if (k->c && a->kind == FN_LAMBDA && !a->far && reported_in(k->c, a->decl)) return;
    Iron_OperandWrite *own;
    const Iron_OperandWrite *ws = ref_list(table, a, &own);
    for (int f = 0; f < (int)arrlen(fns); f++) {
        GivenView *gv = NULL;
        for (int i = 0; i < (int)arrlen(ws); i++) {
            const Iron_OperandWrite *w = &ws[i];
            if (w->kind != IRON_OPW_GIVES && w->kind != IRON_OPW_LENDS) continue;
            if (w->index >= 0 && fns[f].slot >= 0 && w->index != fns[f].slot) continue;
            Hold *places = NULL;
            passed_places(k, table, n, a->decl, w, views, &places);
            for (int p = 0; p < (int)arrlen(places); p++) {
                if (w->kind == IRON_OPW_LENDS) {
                    if (!k->c || hmgeti(k->c->reported, n) < 0) lent_while(k, table, n, &fns[f].fn, &places[p]);
                    continue;
                }
                GivenView v = { w->slot, places[p].path, places[p].expr, w->group, w->beside };
                arrput(gv, v);
            }
            arrfree(places);
        }
        give_views(k, table, n, a->decl, &fns[f].fn, gv);
        arrfree(gv);
    }
    run_passes(k, table, n, a->decl, ws, fns, views, false, depth);
    arrfree(own);
}

/* The functions among the arguments of `n`; `first`: the index of the
 * parameter the first argument is for. */
static GivenFn *function_arguments(const Iron_Node *decl, const Iron_Node *n, int first) {
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    GivenFn *out = NULL;
    call_parts(n, &receiver, &args, &argc);
    for (int i = 0; i < argc; i++) {
        GivenFn f = { first + i, { 0 } };
        if (args[i] && fn_ref(decl, args[i], &f.fn)) arrput(out, f);
    }
    return out;
}

/* The type of the function kept in the field the method call `mc` runs. */
static const Iron_Type *field_function(const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = referred(expr_type(mc->object));
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    for (int i = 0; od && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->kind == IRON_NODE_FIELD && f->name && mc->method && strcmp(f->name, mc->method) == 0)
            return f->resolved_type ? f->resolved_type : f->field_type_cached;
    }
    return NULL;
}

/* The function value the call `n` runs, when it runs one. */
static bool value_ref(const Iron_Node *decl, const Iron_Node *n, FnRef *r) {
    if (n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        if (!called_lambda(ce->callee) && !value_call(ce)) return false;
        return fn_ref(decl, ce->callee, r);
    }
    if (n->kind != IRON_NODE_METHOD_CALL) return false;
    bool field = false;
    if (!unknown_method((const Iron_MethodCallExpr *)n, &field) || !field) return false;
    unknown_ref(r, field_function((const Iron_MethodCallExpr *)n), n);
    return true;
}

/* The views among the arguments of the call `n` of a function value. */
static GivenView *value_views(const HeldAt *k, const Iron_BorrowSummaries *table, const Iron_Node *n) {
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    GivenView *gv = NULL;
    call_parts(n, &receiver, &args, &argc);
    for (int i = 0; i < argc; i++) {
        const Iron_Type *t = args[i] && is_expression(args[i]) ? referred(expr_type(args[i])) : NULL;
        Path p;
        bool under;
        if (!t || t->kind != IRON_TYPE_VIEW || !argument_place(k->c, table, args[i], &p, &under))
            continue;
        GivenView v = { i, p, args[i], 0, false };
        arrput(gv, v);
    }
    return gv;
}

/* The call `n` of the body of `k->decl` runs a function value with
 * functions, or a method of a list that runs what it is given for elements
 * that are functions. */
static void value_passes_from(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n, int group) {
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    if (argc == 0) return;
    FnRef a;
    const Iron_Node *callee = iron_borrow_call_target(table, n);
    if (!callee && value_ref(k->decl, n, &a)) {
        GivenFn *fns = function_arguments(k->decl, n, 0);
        /* (The views beside them: only a function that is known, or one of
         * the callers', asks for those of the same call.) */
        GivenView *gv = arrlen(fns) > 0 && a.kind == FN_LAMBDA ? value_views(k, table, n) : NULL;
        run_given(k, table, n, &a, fns, gv, group, 0);
        arrfree(gv);
        arrfree(fns);
        return;
    }
    /* A stage of the runtime (node_changes: `fills`). */
    if (callee ? !iron_borrow_decl_is_foreign(callee) || iron_borrow_operand_is_signature(callee) ||
                     is_stub_function(callee)
               : n->kind != IRON_NODE_METHOD_CALL || !may_run_argument(n))
        return;
    for (int i = 0; i < argc; i++) {
        const Iron_Type *ft = args[i] && is_expression(args[i])
            ? strip_null(((const Iron_ExprNode *)args[i])->resolved_type) : NULL;
        if (!takes_function(ft) || !fn_ref(k->decl, args[i], &a)) continue;
        GivenFn *fns = NULL;
        for (int j = 0; j < ft->func.param_count; j++) {
            if (!is_func_type(ft->func.param_types[j])) continue;
            GivenFn f = { j, { 0 } };
            unknown_ref(&f.fn, ft->func.param_types[j], receiver ? receiver : n);
            arrput(fns, f);
        }
        run_given(k, table, n, &a, fns, NULL, group, 0);
        arrfree(fns);
    }
}

static void value_passes(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n, int group) {
    int outer = g_pass_steps;   /* (a lambda is read while another call is) */
    g_pass_steps = 0;
    value_passes_from(k, table, n, group);
    g_pass_steps = outer;
}

/* The views the callee of `n` gives the functions this call gives it, and
 * what each of those functions holds under them; and the functions it gives
 * them. */
static void gives_at(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n,
                     const Iron_Node *callee) {
    const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(callee);
    bool gives = false, passes = false;
    for (int i = 0; i < (int)arrlen(ws); i++) {
        if (ws[i].kind == IRON_OPW_GIVES) gives = true;
        if (ws[i].kind == IRON_OPW_PASSES) passes = true;
    }
    if (!gives && !passes) return;
    Iron_Node **params, **args;
    int count, recv, argc;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv);
    call_parts(n, &receiver, &args, &argc);
    bool matched = count - recv == argc;
    GivenFn *fns = function_arguments(k->decl, n, recv);
    for (int a = 0; gives && a < (int)arrlen(fns); a++) {
        const FnRef *g = &fns[a].fn;
        if (g->kind == FN_MINE && k->c) continue;
        /* A value whose type is not known, or not a function's. */
        if (g->kind == FN_UNKNOWN && !is_func_type(g->type)) continue;
        GivenView *gv = NULL;
        for (int i = 0; i < (int)arrlen(ws); i++) {
            const Iron_OperandWrite *w = &ws[i];
            if (w->kind != IRON_OPW_GIVES) continue;
            if (w->index >= 0 && matched && w->index != fns[a].slot) continue;
            Hold *places = NULL;
            held_holds(k->c, table, n, callee, w, &places);
            for (int p = 0; p < (int)arrlen(places); p++) {
                GivenView v = { w->slot, places[p].path, places[p].expr, w->group, w->beside };
                arrput(gv, v);
            }
            arrfree(places);
        }
        give_views(k, table, n, callee, g, gv);
        arrfree(gv);
    }
    for (int a = 0; !matched && a < (int)arrlen(fns); a++) fns[a].slot = -1;
    if (passes) {
        int outer = g_pass_steps;
        g_pass_steps = 0;
        run_passes(k, table, n, callee, ws, fns, NULL, true, 0);
        g_pass_steps = outer;
    }
    arrfree(fns);
}

/* The call `n` of the body of `decl` runs a function `decl` was given, or
 * a lambda `decl` wrote, with views: which, for the callers and for the
 * body of the lambda. */
static void gives_note(const Iron_BorrowSummaries *table, const Iron_Node *decl, Iron_Node *n,
                       Iron_OperandWrite **found) {
    if (n->kind == IRON_NODE_CONSTRUCT) return;
    HeldAt at = { NULL, n, decl, found, NULL, 0, true, false, false, table };
    value_passes(&at, table, n, call_group(decl, n));
    FnRef value;
    if (value_ref(decl, n, &value) && value.kind == FN_UNKNOWN) {
        /* A function nothing is known of that is given two of the views
         * `decl` has: whether they are of one list, its callers say. */
        GivenView *mine = value_views(&at, table, n);
        unknown_function_holds(&at, n, NULL, value.type, mine);
        arrfree(mine);
    }
    if (n->kind != IRON_NODE_CALL) return;
    const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
    const Iron_Node *lambda = called_lambda(ce->callee);
    Iron_FnOrigins from;
    memset(&from, 0, sizeof(from));
    if (!lambda && ce->callee && is_expression(ce->callee) && is_func_type(expr_type(ce->callee)))
        function_origins(table, decl, ce->callee, n, &from);
    if (arrlen(from.params) == 0 && !lambda) {
        iron_borrow_origins_free(&from);
        return;
    }
    GivenView *gv = NULL;
    int group = call_group(decl, n);
    /* A function given in the same call that is not one `decl` was given:
     * a lambda of its own, a function by its name, a value. */
    bool beside = false;
    for (int i = 0; !beside && i < ce->arg_count; i++) {
        Iron_Node *a = ce->args[i];
        if (!a || !is_expression(a) || !(a->kind == IRON_NODE_LAMBDA || is_func_type(expr_type(a))))
            continue;
        beside = a->kind == IRON_NODE_LAMBDA || !only_own_params(table, decl, a, n);
    }
    for (int i = 0; i < ce->arg_count; i++) {
        const Iron_Type *t = ce->args[i] && is_expression(ce->args[i])
            ? referred(expr_type(ce->args[i])) : NULL;
        Path p;
        bool under;
        if (!t || t->kind != IRON_TYPE_VIEW || !argument_place(NULL, table, ce->args[i], &p, &under))
            continue;
        if (lambda) {
            GivenView v = { i, p, ce->args[i], 0, false };
            arrput(gv, v);
            continue;
        }
        Iron_OperandWrite w;
        memset(&w, 0, sizeof(w));
        if (!note_base(decl, &p, &w) && !note_private(&p, &w)) continue;
        w.kind = IRON_OPW_GIVES;
        w.slot = w.base == IRON_OPW_ALL ? -1 : i;
        w.group = w.base == IRON_OPW_ALL ? -1 : group;
        w.beside = beside;
        w.cause = n->span;
        for (int f = 0; f < (int)arrlen(from.params); f++) {
            w.index = w.base == IRON_OPW_ALL ? -1 : from.params[f];
            add_write(found, &w);
        }
    }
    iron_borrow_origins_free(&from);
    if (arrlen(gv) > 0) {
        HeldAt k = { NULL, n, decl, found, NULL, 0, true, false, false, table };
        given_lambda(&k, table, lambda, gv);
    }
    arrfree(gv);
}

/* -- The table's side -- */

static bool held_later_visit(Iron_Visitor *v, Iron_Node *n) {
    GivenWalk *g = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    bool was = g_later_walk;
    g_later_walk = true;
    node_changes(NULL, g->table, n, g->sink, g->ctx);
    g_later_walk = was;
    return true;
}

/* The operands of an operation of the body of `decl`, in program order:
 * each is held while those after it are evaluated (check_operands). */
static void held_operands(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                          Iron_Node **operands, const bool *address, const bool *stored,
                          int count, Iron_OperandWrite **found) {
    Hold few[OPERANDS_FEW];
    Hold *holds = count > OPERANDS_FEW ? (Hold *)malloc(sizeof(Hold) * (size_t)count) : few;
    int held = 0, n = 0;
    if (!holds) {
        add_unknown_held(found);
        return;
    }
    for (int i = 0; i < count; i++) {
        Iron_Node *e = operands[i];
        if (!e) continue;
        if (held > 0 && (!trivial(e) || runs_blocks(e))) {
            HeldAt k = { NULL, e, decl, found, holds, n, false, false, false, table };
            GivenWalk g = { NULL, table, held_meet, &k };
            Iron_Visitor v = { &g, held_later_visit, NULL };
            iron_ast_walk(e, &v);
        }
        holds[n] = stored && stored[i] ? (Hold){ .how = HELD_NOT, .expr = e }
                                       : hold_of(NULL, table, e, address && address[i], false);
        if (holds[n].how != HELD_NOT) held++;
        n++;
    }
    if (holds != few) free(holds);
}

/* What the callee of `n` holds under a view, or beside one, that this call
 * gives it: each place against its change, both as the call places them. */
static void held_entries(HeldAt *k, const Iron_BorrowSummaries *table, Iron_Node *n,
                         const Iron_Node *callee) {
    const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(callee);
    for (int i = 0; i < (int)arrlen(ws); i++) {
        if (ws[i].kind != IRON_OPW_HELD) continue;
        if (k->c && hmgeti(k->c->reported, n) >= 0) return;
        Hold *theirs = NULL;
        held_holds(k->c, table, n, callee, &ws[i], &theirs);
        if (arrlen(theirs) > 0) {
            HeldAt u = *k;
            u.holds = theirs;
            u.count = (int)arrlen(theirs);
            u.own = ws[i].own;
            u.any = !ws[i].during;
            u.done = false;
            held_changes(k->c, table, n, callee, &ws[i], held_meet, &u);
        }
        arrfree(theirs);
    }
    /* What the callee lends while it runs a function this call gives it,
     * when this function names that function (`gw(v, rep)` with `v` its
     * own view parameter): the place against what the function changes.
     * (Where this function is checked, check_lends compares the places it
     * can name; a parameter of its own handed on is lend_visit's.) */
    for (int i = 0; !k->c && i < (int)arrlen(ws); i++) {
        if (ws[i].kind != IRON_OPW_LENDS) continue;
        Hold h;
        if (!lend_hold(NULL, table, n, callee, &ws[i], &h)) continue;
        Iron_Node **args;
        int argc, first, last;
        const Iron_Node *receiver;
        call_parts(n, &receiver, &args, &argc);
        lend_arguments(callee, &ws[i], argc, &first, &last);
        HeldAt u = *k;
        u.holds = &h;
        u.count = 1;
        u.own = true;
        u.any = false;
        u.done = false;
        for (int a = first; a <= last; a++) {
            Iron_Node *arg = args[a];
            if (!arg) continue;
            if (arg->kind != IRON_NODE_LAMBDA && is_expression(arg) && is_func_type(expr_type(arg)) &&
                only_own_params(table, k->decl, arg, n))
                continue;
            given_changes(NULL, table, n, arg, held_meet, &u);
            if (arg->kind != IRON_NODE_LAMBDA && !function_named(arg) && !held_lambda(arg) &&
                is_expression(arg) && is_func_type(expr_type(arg)))
                emit_unknown(held_meet, &u, n, callee, ws[i].cause, arg);
        }
    }
    gives_at(k, table, n, callee);
}

/* One call of the body of `decl`. */
static void held_call(const Iron_BorrowSummaries *table, const Iron_Node *decl, Iron_Node *n,
                      Iron_OperandWrite **found, bool views) {
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    int cap = argc + 2;
    Iron_Node *operands[OPERANDS_FEW];
    bool address[OPERANDS_FEW], stored[OPERANDS_FEW];
    Hold holds[OPERANDS_FEW];
    CallScratch x = { operands, address, stored, holds, NULL };
    if (cap > OPERANDS_FEW) {
        x.operands = (Iron_Node **)malloc(sizeof(Iron_Node *) * (size_t)cap);
        x.address = (bool *)malloc(sizeof(bool) * (size_t)cap);
        x.stored = (bool *)malloc(sizeof(bool) * (size_t)cap);
        x.holds = (Hold *)malloc(sizeof(Hold) * (size_t)cap);
    }
    if (x.operands && x.address && x.stored && x.holds) {
        memset(x.address, 0, sizeof(bool) * (size_t)cap);
        memset(x.stored, 0, sizeof(bool) * (size_t)cap);
        int base, kept;
        const Iron_Node *callee;
        int count = call_operands(table, n, &x, &base, &kept, &callee);
        if (views && count >= 2)
            held_operands(table, decl, x.operands, x.address, x.stored, count, found);
        if (views && count > 0 && call_holds(NULL, table, &x, count, base, kept) > 0) {
            HeldAt k = { NULL, n, decl, found, x.holds, count, true, false, false, table };
            own_changes(NULL, table, n, callee, args, argc, held_meet, &k);
        }
        /* What the callee holds in turn, under a view or beside one this
         * call gives it, and the views it gives the functions it is given. */
        if (!callee) callee = bound_function(n);
        if (callee && (has_view_param(callee) || has_function_param(callee))) {
            HeldAt k = { NULL, n, decl, found, NULL, 0, true, false, false, table };
            held_entries(&k, table, n, callee);
        }
    } else {
        /* Not read: it may hold anything under any change. */
        add_unknown_held(found);
    }
    if (cap > OPERANDS_FEW) {
        free(x.operands);
        free(x.address);
        free(x.stored);
        free(x.holds);
    }
}

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node            *decl;
    Iron_OperandWrite         **found;
    bool                        views;   /* `decl` has a view parameter */
} HeldSite;

/* One node of the body of `decl`: a call, or another operation whose
 * operands are read in order (walk_visit). */
static void held_site(void *ctx, Iron_Node *n) {
    HeldSite *s = ctx;
    bool was = g_lend_walk;
    g_lend_walk = true;
    switch ((int)n->kind) {
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT:
            gives_note(s->table, s->decl, n, s->found);
            held_call(s->table, s->decl, n, s->found, s->views);
            /* What is lent while a function parameter runs, under this
             * reading too: a `var` copy of a view parameter is the
             * parameter (lend_visit reads the names as they are written). */
            if (s->views) lend_visit(s->table, s->decl, n, s->found);
            break;
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *b = (Iron_BinaryExpr *)n;
            Iron_Node *ops[2] = { b->left, b->right };
            if (b->left && b->right && !trivial(b->right))
                held_operands(s->table, s->decl, ops, NULL, NULL, 2, s->found);
            break;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *is = (Iron_InterpString *)n;
            if (is->part_count >= 2)
                held_operands(s->table, s->decl, is->parts, NULL, NULL, is->part_count, s->found);
            break;
        }
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *ix = (Iron_IndexExpr *)n;
            Iron_Node *ops[2] = { ix->object, ix->index };
            if (ix->object && ix->index && ix->type_arg_count == 0 && !trivial(ix->index))
                held_operands(s->table, s->decl, ops, NULL, NULL, 2, s->found);
            break;
        }
        case IRON_NODE_SLICE: {
            Iron_SliceExpr *sl = (Iron_SliceExpr *)n;
            Iron_Node *ops[3] = { sl->object, sl->start, sl->end };
            held_operands(s->table, s->decl, ops, NULL, NULL, 3, s->found);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            if (as->op == IRON_TOK_ASSIGN || !as->target || !as->value || trivial(as->value)) break;
            Iron_Node *ops[2] = { as->target, as->value };
            Path p;
            bool by_address = !path_of(NULL, s->table, as->target, &p) || !owns_memory(p.type, 0);
            bool address[2] = { by_address, false };
            held_operands(s->table, s->decl, ops, address, NULL, 2, s->found);
            break;
        }
        default:
            break;
    }
    g_lend_walk = was;
}

#define GIVEN_NAMES 4
#define GIVEN_READINGS 64

typedef struct { const Iron_Node *params[GIVEN_NAMES]; int count; bool more; } GivenNames;

static void given_name_add(GivenNames *g, const Iron_Node *d) {
    for (int i = 0; i < g->count; i++)
        if (g->params[i] == d) return;
    if (g->count < GIVEN_NAMES) g->params[g->count++] = d;
    else g->more = true;
}

static bool given_names_visit(Iron_Visitor *v, Iron_Node *n) {
    GivenNames *g = v->ctx;
    if (n->kind != IRON_NODE_IDENT) return true;
    const Iron_Symbol *sym = ((const Iron_Ident *)n)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!d) return true;
    if (d->kind == IRON_NODE_PARAM) {
        if (hmgeti(g_given_params, d) >= 0) given_name_add(g, d);
        return true;
    }
    /* A `val` or a `var` that holds a view: the parameter it is a copy of
     * (`val w = v`, a slice of it); every such parameter when it has no
     * one source. */
    if (d->kind != IRON_NODE_VAL_DECL && d->kind != IRON_NODE_VAR_DECL) return true;
    const Iron_Type *t = referred(((const Iron_ExprNode *)n)->resolved_type);
    if (!t || t->kind != IRON_TYPE_VIEW) return true;
    const Iron_Node *o = iron_borrow_view_origin(n);
    const Iron_Symbol *os = o && o->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)o)->resolved_sym : NULL;
    if (os && os->decl_node && os->decl_node->kind == IRON_NODE_PARAM) {
        if (hmgeti(g_given_params, os->decl_node) >= 0) given_name_add(g, os->decl_node);
    } else if (!o) {
        for (int i = 0; i < (int)hmlen(g_given_params); i++) given_name_add(g, g_given_params[i].key);
    }
    return true;
}

/* The site `n` of the body of `decl`, read by `run` once for each view a
 * name of it may be; a view parameter of a lambda that is given views
 * (g_given_params): once for each choice of theirs. False when there are
 * more names or more choices than are read. */
static bool given_readings(const Iron_Node *decl, Iron_Node *n,
                           void (*run)(void *ctx, Iron_Node *n), void *ctx) {
    GivenNames names = { { NULL }, 0, false };
    if (hmlen(g_given_params) > 0) {
        Iron_Visitor v = { &names, given_names_visit, NULL };
        iron_ast_walk(n, &v);
    }
    /* The names of views are kept by function: for a lambda that is read as
     * one, those of the function it is written in. */
    if (decl->kind == IRON_NODE_LAMBDA) decl = g_lambda_owner;
    if (names.count == 0) {
        if (decl) iron_borrow_read_site(decl, run, ctx, n);
        else run(ctx, n);
        return true;
    }
    int choice[GIVEN_NAMES] = { 0 }, sizes[GIVEN_NAMES], readings = 0;
    /* (Copies: a reading may give a lambda more places.) */
    Path *places[GIVEN_NAMES];
    for (int i = 0; i < names.count; i++) {
        ptrdiff_t at = hmgeti(g_given_params, names.params[i]);
        places[i] = NULL;
        for (int j = 0; j < (int)arrlen(g_given_params[at].value); j++)
            arrput(places[i], g_given_params[at].value[j]);
        sizes[i] = (int)arrlen(places[i]);
    }
    GivenPick *outer = g_given_pick;
    for (bool more = true; more && readings < GIVEN_READINGS; readings++) {
        g_given_pick = NULL;
        for (int i = 0; i < names.count; i++) {
            GivenPick pick = { names.params[i], places[i][choice[i]] };
            arrput(g_given_pick, pick);
        }
        if (decl) iron_borrow_read_site(decl, run, ctx, n);
        else run(ctx, n);
        arrfree(g_given_pick);
        more = false;
        for (int i = 0; !more && i < names.count; i++) {
            if (++choice[i] < sizes[i]) more = true;
            else choice[i] = 0;
        }
        if (!more) { readings++; break; }
    }
    g_given_pick = outer;
    for (int i = 0; i < names.count; i++) arrfree(places[i]);
    return !names.more && readings < GIVEN_READINGS;
}

static void held_visit(const Iron_BorrowSummaries *table, const Iron_Node *decl, Iron_Node *n,
                       Iron_OperandWrite **found) {
    switch ((int)n->kind) {
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT:
            break;
        case IRON_NODE_BINARY: case IRON_NODE_INTERP_STRING: case IRON_NODE_INDEX:
        case IRON_NODE_SLICE: case IRON_NODE_ASSIGN:
            if (!has_view_param(decl)) return;
            break;
        default:
            return;
    }
    bool views = has_view_param(decl);
    if (!views && !has_function_param(decl)) return;
    /* Read once for each view a name of the site may be, as the call is
     * when it is checked (check_call_site): a `var` copy of the parameter
     * is the parameter. */
    HeldSite s = { table, decl, found, views };
    bool was = g_site_read;
    g_site_read = true;
    /* More names or more choices than are read: anything. */
    if (!given_readings(decl, n, held_site, &s)) add_unknown_held(found);
    g_site_read = was;
}

static bool held_walk_visit(Iron_Visitor *v, Iron_Node *n) {
    HeldWalk *w = v->ctx;
    held_visit(w->table, w->decl, n, w->found);
    return true;
}

static void held_site_walk(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                           Iron_Node *body, Iron_OperandWrite **found) {
    HeldWalk w = { table, decl, found };
    Iron_Visitor v = { &w, held_walk_visit, NULL };
    iron_ast_walk(body, &v);
}

/* -- The checker's side -- */

/* The place the callee `h->lender` holds for a call or an operation of its
 * own, changed by the callee before it is done with it. */
static void report_held(Operands *c, const Iron_Node *call, const Hold *h, const Change *ch,
                        bool own) {
    if (hmgeti(c->reported, call) >= 0) return;
    hmput(c->reported, call, 1);
    if (iron_borrow_violation_at(c->fn, IRON_ERR_BORROW_STRUCTURAL, call->span)) return;
    char held[160], what[160], who[160], lender[160], msg[560], label[560], note[560], where[320],
         lent[320];
    const Path *p = &h->path;
    if (p->self || p->root || p->decl) path_text(p, held, sizeof(held));
    else lent_text(c, h, held, sizeof(held));
    if (h->lender) callee_text(h->lender, lender, sizeof(lender));
    else snprintf(lender, sizeof(lender), "the function value");
    where[0] = lent[0] = who[0] = '\0';
    if (ch->cause.line != 0) {
        const char *file = ch->cause.filename ? ch->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)ch->cause.line);
    }
    if (h->lent_at.line != 0) {
        const char *file = h->lent_at.filename ? h->lent_at.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(lent, sizeof(lent), ", %s:%u", slash ? slash + 1 : file, (unsigned)h->lent_at.line);
    }
    if (ch->callee) callee_text(ch->callee, who, sizeof(who));
    else snprintf(who, sizeof(who), "%s", lender);
    if (ch->kind == IRON_OPW_PARAM && (ch->path.decl || ch->path.self)) {
        path_text(&ch->path, what, sizeof(what));
        snprintf(label, sizeof(label), "`%s` changes `%s`%s", who, what, where);
    } else if (ch->kind == IRON_OPW_PARAM) {
        snprintf(label, sizeof(label),
                 "`%s` changes a value of this type through a pointer or a handle%s", who, where);
    } else if (ch->kind == IRON_OPW_UNKNOWN) {
        snprintf(label, sizeof(label), "`%s` runs a function value, which may change `%s`%s", who,
                 held, where);
    } else {
        snprintf(label, sizeof(label), "`%s` may change `%s`%s", who, held, where);
    }
    if (h->by_unknown) {
        /* Nothing says what the function holds: it may hold anything
         * under the view. */
        const char *tick = p->self || p->root || p->decl ? "`" : "";
        snprintf(msg, sizeof(msg),
                 "a function value that is not known here is given a view of %s%s%s and may still read a value under it when the list is changed",
                 tick, held, tick);
        if (ch->kind == IRON_OPW_PARAM && (ch->path.decl || ch->path.self))
            snprintf(label, sizeof(label),
                     "it is given a writable view of `%s` in the same call and may write through it", what);
        else if (ch->kind == IRON_OPW_PARAM)
            snprintf(label, sizeof(label),
                     "it is given a writable view in the same call and may write through it");
        else
            snprintf(label, sizeof(label),
                     "it is given a function beside the view, which may change what the view is of");
        snprintf(note, sizeof(note), "the view is given here%s", lent);
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span,
                                      msg, label, h->expr->span, note,
                                      "call a function by its name or a lambda here, or give it a view of a copy");
        return;
    }
    if (nameless(p) && h->via_view && h->lender) {
        /* Given to a function value that nothing is known of (given_any). */
        snprintf(msg, sizeof(msg),
                 "`%s` is given to a function value that is not known here, which may give it any view: it still reads a value under one when the list is changed",
                 lender);
        if (ch->kind == IRON_OPW_PARAM && nameless(&ch->path))
            snprintf(label, sizeof(label), "`%s` changes the list through a view it is given%s", lender, where);
        snprintf(note, sizeof(note), "`%s` holds a value under a view it is given here%s", lender, lent);
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span,
                                      msg, label, h->expr->span, note,
                                      "call the function that gives the views by its name, or let the function make the change after its call has returned");
        return;
    }
    if (own)
        snprintf(msg, sizeof(msg),
                 "`%s` is lent by `%s` to a call of its own, which changes it while the parameter still refers to it",
                 held, lender);
    else
        snprintf(msg, sizeof(msg),
                 "`%s` is read by `%s` for an operation of its own and changed by a later operand before the operation uses it",
                 held, lender);
    snprintf(note, sizeof(note),
             own ? "`%s` lends a part of what it is given here until a call of its own returns%s"
                 : "`%s` reads a part of what it is given here for an operation of its own%s",
             lender, lent);
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, call->span,
                                  msg, label, h->expr->span, note,
                                  own ? "give it a view of a copy, or let it make the change after its call has returned"
                                      : "give it a view of a copy, or let it evaluate the later operand into a `val` first");
}

/* The call `n` gives its callee views, or names beside them what the
 * callee holds: each place the callee holds while it makes a change,
 * against that change, both as this call places them; and what the
 * functions this call names hold under the views the callee gives them. */
static void check_held(Operands *c, Iron_Node *n, const Iron_Node *callee) {
    bool any = false;
    /* Only a function that has a view or a function parameter says such a
     * thing (held_visit): the list of any other is not asked for here. */
    if (!has_view_param(callee) && !has_function_param(callee)) return;
    const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(callee);
    for (int i = 0; !any && i < (int)arrlen(ws); i++)
        any = ws[i].kind == IRON_OPW_HELD || ws[i].kind == IRON_OPW_GIVES ||
              ws[i].kind == IRON_OPW_PASSES;
    if (!any) return;
    scan(c);
    HeldAt k = { c, n, c->fn->decl, NULL, NULL, 0, true, false, false, c->summaries };
    held_entries(&k, c->summaries, n, callee);
}

static void check_call_own(Operands *c, Iron_Node *n, const Iron_Node *callee, Hold *holds,
                           int count, Iron_Node **args, int argc);

/* The call `n` runs a function value with views: a lambda this function
 * wrote is checked with its view parameters standing for them; a function
 * nothing is known of may hold under one view while it writes through
 * another. (A function this function was given: its callers name it,
 * IRON_OPW_GIVES.) */
static void check_value_views(Operands *c, Iron_Node *n) {
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    HeldAt k = { c, n, c->fn->decl, NULL, NULL, 0, true, false, false, c->summaries };
    FnRef a;
    if (value_ref(c->fn->decl, n, &a) && a.kind != FN_MINE && a.kind != FN_KNOWN) {
        scan(c);
        GivenView *gv = value_views(&k, c->summaries, n);
        if (arrlen(gv) > 0 && a.kind == FN_LAMBDA && !a.far) given_lambda_check(&k, n, NULL, a.decl, gv);
        else if (arrlen(gv) > 0) unknown_function_holds(&k, n, NULL, a.type, gv);
        arrfree(gv);
    }
    if (hmgeti(c->reported, n) >= 0) return;
    /* The functions it is given beside them, or alone. */
    bool gives = false;
    for (int i = 0; !gives && i < argc; i++)
        gives = args[i] && is_expression(args[i]) &&
                (args[i]->kind == IRON_NODE_LAMBDA ||
                 is_func_type(((const Iron_ExprNode *)args[i])->resolved_type));
    if (!gives) return;
    scan(c);
    value_passes(&k, c->summaries, n, 0);
}

static void check_call_in(Operands *c, Iron_Node *n, CallScratch *x) {
    Iron_Node **operands = x->operands;
    bool *address = x->address, *stored = x->stored;
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    int base, kept;
    const Iron_Node *callee;
    int count = call_operands(c->summaries, n, x, &base, &kept, &callee);
    if (count >= 2) check_operands(c, n, operands, address, stored, count);
    if (count < 1 || SETTLED(c, n)) return;
    /* What the call itself changes, against what it is lent by value: the
     * callee's own changes, and those of a lambda written as an argument
     * that the callee runs before it is done with the other argument. */
    Hold *holds = x->holds;
    int held = call_holds(c, c->summaries, x, count, base, kept);
    bool view_call = may_hand_out_view(n, address, count);
    for (int i = base; view_call && i < count; i++) {
        if (holds[i].how != HELD_NOT || stored[i]) continue;
        hold_source(c, n, &holds[i]);
        if (holds[i].how != HELD_NOT) held++;
    }
    if (!c->collect && iron_borrow_violation_at(c->fn, IRON_ERR_BORROW_STRUCTURAL, n->span) &&
        !lends_some_source(c, n))
        return;
    held += mark_narrowed(holds, address, stored, count, kept);
    if (held && !already_ownership_error(c, operands, count)) check_call_own(c, n, callee, holds, count, args, argc);
    if (c->collect) return;
    /* What the callee lends to a call of its own while it runs a function
     * this call gives it. After the call's own operands: a place that is
     * both is reported as the operand it is. */
    /* (A `val` bound to a function by its name is that function.) */
    const Iron_Node *holder = callee ? callee : bound_function(n);
    if (holder && hmgeti(c->reported, n) < 0 && carry_function(args, argc))
        check_lends(c, n, holder, args, argc);
    /* What the callee holds under a view this call gives it, or beside
     * one, while it makes a change. */
    if (holder && hmgeti(c->reported, n) < 0) check_held(c, n, holder);
    if (n->kind != IRON_NODE_CONSTRUCT && (!holder || iron_borrow_decl_is_foreign(holder)) &&
        hmgeti(c->reported, n) < 0)
        check_value_views(c, n);
}

/* What the call `n` itself changes, against the operands it holds. */
static void check_call_own(Operands *c, Iron_Node *n, const Iron_Node *callee, Hold *holds,
                           int count, Iron_Node **args, int argc) {
    Later l = { c, n, holds, count, false, true };
    if (callee && arrlen(iron_borrow_structural_writes_of(callee)) > 0)
        callee_changes(c, c->summaries, n, callee, false, later_sink, &l);
    /* The function called is a value: a lambda this function wrote is what
     * its body does; any other may be any function of the program. */
    if (!callee && n->kind == IRON_NODE_CALL) {
        const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
        const Iron_Node *lambda = called_lambda(ce->callee);
        if (lambda) lambda_changes(c, c->summaries, lambda, later_sink, &l);
        else if (value_call(ce)) {
            emit_unknown(later_sink, &l, n, NULL, (Iron_Span){0}, ce->callee);
            /* It may write through a writable view it is given (#2426). */
            value_call_views(c, c->summaries, n, args, argc, later_sink, &l);
        }
    } else if (!callee && n->kind == IRON_NODE_METHOD_CALL) {
        bool field = false;
        if (unknown_method((const Iron_MethodCallExpr *)n, &field)) {
            /* `h.f(x)` with `f` a field reads the function out of `h` and
             * is done with `h`: the function is not given it, and is held
             * for the call as one called by a name is (#3365). */
            const Iron_Node *object = ((const Iron_MethodCallExpr *)n)->object;
            Held was = holds[0].how;
            bool done = field && count > 0 && holds[0].expr == object && was == HELD_VALUE &&
                        !holds[0].view_through;
            if (done) holds[0].how = HELD_NOT;
            emit_unknown(later_sink, &l, n, NULL, (Iron_Span){0}, field ? n : NULL);
            if (done) holds[0].how = was;
            if (field) value_call_views(c, c->summaries, n, args, argc, later_sink, &l);
        }
    }
    /* A lambda written in an argument, or a function named as one, may be
     * run by the callee between the read of what the call was lent and its
     * use (`width(k, f())` in the callee). Whether the callee runs it is
     * not asked: it may run it from a list, a field or another closure it
     * put it in, which its summary does not say. */
    for (int i = 0; i < argc && !l.done; i++) {
        if (!args[i]) continue;
        const Iron_Node *named = val_function(args[i]);
        /* A lambda kept in a `val` is the same lambda. */
        const Iron_Node *kept_lambda = val_lambda(args[i]);
        Later inner = { c, n, holds, count, false, true };
        if (named) {
            callee_changes(c, c->summaries, n, named, true, later_sink, &inner);
        } else if (kept_lambda) {
            lambda_changes(c, c->summaries, kept_lambda, later_sink, &inner);
        } else {
            Iron_Visitor v = { &inner, given_visit, NULL };
            iron_ast_walk(args[i], &v);
        }
        l.done = inner.done;
    }
}

static void check_call(Operands *c, Iron_Node *n) {
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    /* The function value or the receiver, then the arguments. */
    int cap = argc + 2;
    Iron_Node *operands[OPERANDS_FEW];
    bool address[OPERANDS_FEW], stored[OPERANDS_FEW];
    Hold holds[OPERANDS_FEW], mine[OPERANDS_FEW];
    CallScratch x = { operands, address, stored, holds, mine };
    if (cap > OPERANDS_FEW) {
        x.operands = (Iron_Node **)malloc(sizeof(Iron_Node *) * (size_t)cap);
        x.address = (bool *)malloc(sizeof(bool) * (size_t)cap);
        x.stored = (bool *)malloc(sizeof(bool) * (size_t)cap);
        x.holds = (Hold *)malloc(sizeof(Hold) * (size_t)cap);
        x.mine = (Hold *)malloc(sizeof(Hold) * (size_t)cap);
    }
    if (x.operands && x.address && x.stored && x.holds && x.mine) {
        memset(x.address, 0, sizeof(bool) * (size_t)cap);
        memset(x.stored, 0, sizeof(bool) * (size_t)cap);
        NarrowOpen open = { 0 };
        c->open = &open;
        check_call_in(c, n, &x);
        c->open = NULL;
        if (open.set && hmgeti(c->reported, n) < 0) report_open(c, n, &open);
    } else {
        /* Not checked is not verified. */
        c->fn->incomplete = true;
    }
    if (cap > OPERANDS_FEW) {
        free(x.operands);
        free(x.address);
        free(x.stored);
        free(x.holds);
        free(x.mine);
    }
}

/* A place whose type holds values with a `drop` or `copy` block: an
 * operation on it that ends or copies them (`clear()`, `remove`, a slice,
 * `copy()`) runs the blocks while it works on the place, so a block that
 * changes the place frees what the operation is using. */
static void check_blocks(Operands *c, Iron_Node *n) {
    if (function_named(n)) return;
    const Iron_Node **blocks = blocks_of(((const Iron_ExprNode *)n)->resolved_type);
    if (arrlen(blocks) == 0 || hmgeti(c->reported, n) >= 0) return;
    Hold h;
    memset(&h, 0, sizeof(h));
    h.expr = n;
    scan(c);
    if (!path_of(c, c->summaries, n, &h.path)) return;
    /* A `shared` list, map or set: the operation works on what the handle
     * refers to, which is where a block's `put` or `push` lands. */
    if (is_handle(h.path.type)) extend(&h.path, "items", false, NULL);
    h.how = HELD_VALUE;
    h.during = true;
    Later l = { c, n, &h, 1, false, true };
    for (int i = 0; i < (int)arrlen(blocks) && !l.done; i++)
        callee_changes(c, c->summaries, n, blocks[i], true, later_sink, &l);
}


/* ── A match arm that views its subject (#1571) ──────────────────────────── */

/* An arm of a `match` that binds a payload does not always copy it. A
 * payload that owns a list, is or holds an interface value or a nocopy
 * part, or is a value of a recursive enum, is read where the subject
 * keeps it (iron_type_pattern_views_payload, hir_to_lir.c), and the
 * binding of an arm of a type match on a local is the local itself, read
 * as the type the arm names. Such a binding is a view: replacing the
 * subject, or a place the subject lies in, frees what it refers to, or
 * leaves it looking at a value of another type.
 *
 * The rule: after the subject of a match may have been changed, no view an
 * arm of that match bound is read. "After" is the order of evaluation
 * (borrow_flow.h): a change in one branch does not count in the other, and
 * a change in a loop counts for the next round. An arm that replaces the
 * subject last, or that copies what it needs first, is accepted:
 *
 *     State.Running(name, steps) -> {
 *         self.total = steps.sum()
 *         self.state = State.Idle          the arm is done with `steps`
 *     }
 *
 * What a view is: the binding of such an arm; the bindings of a `match`
 * on a view or on a part of one, and the variable of a `for` loop over
 * one; a `val` bound to a lambda that captures one.
 *
 * What a change is: what the operand rule above takes for one, against
 * the subject held by value (change_hits), made by a statement of the arm,
 * by what it calls and by a lambda written in it.
 *
 * How it is reported (the decision recorded on #1571):
 *   - the subject is a binding or a path of fields, and the change names
 *     the same variable (itself, or through a callee that is given it):
 *     an error on every build, with or without `--borrow-check`. Nothing
 *     stops this program at run time;
 *   - the subject is an element of a list, or lies in one, and the change
 *     is of the list or of a place around it: lowering pins the list for
 *     each arm that binds a view, as a `for` loop does for its body
 *     (hir_to_lir.c), so the program stops at run time; with the borrow
 *     checker it is E0377. As for the loop, this does not wait for a read
 *     of the payload: the change is reported where it is made in such an
 *     arm, so that what the checker accepts is not stopped by the pin. An
 *     arm that binds no view (`Slot.Empty -> xs.clear()`) is free. An
 *     element assigned where it is (`xs[0] = v` under `match xs[0]`) moves no
 *     buffer and the pin does not see it: an error on every build;
 *   - a change that only may reach the subject (through another reference
 *     to a value of its type, by a function value): E0377 with the borrow
 *     checker, as for the operands of a call. */
typedef struct ViewMatch {
    const Iron_Node *match;
    Hold             hold;       /* the subject */
    int              list_steps; /* steps up to the last list the subject is an element of; -1: none */
    bool             reported;
    bool             reported_always; /* as an error of every build: one of the checker's hides none */
    bool             has_cause;
    Change           cause;      /* the change that last set a bit of this match */
    bool             has_sure;
    Change           sure;       /* the same, of those nothing stops the program at */
    const Iron_Node *task_use;   /* where a task reads a view of this match, or NULL */
    const Iron_Node *task;       /* the `spawn` of that task */
    bool             task_many;  /* more than one such task may run: `await` of one ends nothing */
    /* Not a `match`: a `for` loop, whose variable views the element of the
     * round (note_loop). `match` is the loop and `hold` the element. */
    bool             loop;
    /* Such a loop over an array of fixed size or a bounded vector, when a
     * round starts after one that may have ended an element (#2288). */
    bool             next_round;
    /* Such a loop over a view that was bound under another match (`val v
     * = g.names.view()` in a round of `for g in gs`): that match plus
     * one, whose view each round of this loop reads again; 0: none. */
    int              over;
    /* A loop noted for the callers of the function (Operands.rounds): it
     * has no hold, only its bindings are read. `outer_round`: the loop
     * whose variable its iterable is read out of (`for s in h.items` in
     * `for h in v`), as that match plus one: a use of `s` is a use of the
     * element `h` is as well. 0: none. */
    bool             noted;
    int              outer_round;
    /* Such a loop over an array of fixed size or a bounded vector, which
     * walks the elements as they were when it started (#2288): a round
     * after a call reads what the call may have ended. */
    bool             round_copy;
} ViewMatch;

typedef struct ViewBinding {
    Iron_FlowBinding binding;
    int              match;      /* index in Operands.matches */
    bool             own;        /* bound by an arm of that match itself */
    bool             loop;       /* the variable of a `for` loop over a view */
    int              next;       /* the next entry of the same declaration, or -1 */
} ViewBinding;

/* What the call `call` leaves in the variable `binding`, given for a `var`
 * view parameter: a view of `source`, an argument. `replaces`: and nothing
 * of what the variable was a view of. */
typedef struct ViewGiven {
    const Iron_Node *call;
    Iron_FlowBinding binding;
    const Iron_Node *source;     /* NULL: only `replaces` is said */
    bool             replaces;
} ViewGiven;

/* A binding may be a view of several subjects: a variable that is
 * assigned in two arms, or given to a function beside two payloads, and
 * what is made out of it (#2823). One entry of Operands.views for each;
 * view_of() gives the first, which for the variable of a loop and the
 * binding of an arm is the loop or the match itself. The next entry for
 * the binding from `from` on, or -1. */
static int view_entry_next(const Operands *c, Iron_FlowBinding b, int from) {
    if (!b.decl || !b.name || hmlen(c->views_first) == 0) return -1;
    ptrdiff_t at = from > 0 && from <= (int)arrlen(c->views) &&
                           c->views[from - 1].binding.decl == b.decl
                       ? -1 : hmgeti(((Operands *)c)->views_first, b.decl);
    int i = from > 0 && from <= (int)arrlen(c->views) && c->views[from - 1].binding.decl == b.decl
                ? c->views[from - 1].next : at >= 0 ? c->views_first[at].value : -1;
    for (; i >= 0; i = c->views[i].next)
        if (i >= from && c->views[i].binding.name && strcmp(c->views[i].binding.name, b.name) == 0)
            return i;
    return -1;
}

static int view_of(const Operands *c, Iron_FlowBinding b, const ViewBinding **entry) {
    int i = view_entry_next(c, b, 0);
    if (i < 0) return -1;
    if (entry) *entry = &c->views[i];
    return c->views[i].match;
}

/* The view an expression is read out of, when it names a place under one:
 * `j`, `j.steps`, `j.steps[0]`, `xs.get(0)`. A call's result, a slice and
 * an operator's result are values of their own. */
static const Iron_Node *view_root(const Operands *c, const Iron_Node *e, int *match) {
    for (int guard = 0; e && guard < 64; guard++) {
        switch ((int)e->kind) {
            case IRON_NODE_IDENT: {
                int m = view_of(c, iron_flow_ident_binding(e), NULL);
                if (m < 0) return NULL;
                *match = m;
                return e;
            }
            case IRON_NODE_FIELD_ACCESS: e = ((const Iron_FieldAccess *)e)->object; break;
            case IRON_NODE_INDEX: e = ((const Iron_IndexExpr *)e)->object; break;
            case IRON_NODE_UNARY: e = ((const Iron_UnaryExpr *)e)->operand; break;
            case IRON_NODE_METHOD_CALL:
                if (!is_getter(c->summaries, e)) return NULL;
                e = ((const Iron_MethodCallExpr *)e)->object;
                break;
            default: return NULL;
        }
    }
    return NULL;
}

static void view_index(Operands *c, int i) {
    const Iron_Node *decl = c->views[i].binding.decl;
    c->views[i].next = -1;
    ptrdiff_t last = hmgeti(c->views_last, decl);
    if (last >= 0) c->views[c->views_last[last].value].next = i;
    else hmput(c->views_first, decl, i);
    hmput(c->views_last, decl, i);
}

static void add_view(Operands *c, const Iron_Node *decl, const char *name, int match, bool own,
                     bool loop) {
    if (!decl || !name) return;
    ViewBinding v = { { decl, name }, match, own, loop, -1 };
    arrput(c->views, v);
    view_index(c, (int)arrlen(c->views) - 1);
}

/* Takes back the last `count` entries. */
static void drop_views(Operands *c, int count) {
    if (count <= 0) return;
    arrsetlen(c->views, arrlen(c->views) - count);
    hmfree(c->views_first);
    hmfree(c->views_last);
    for (int i = 0; i < (int)arrlen(c->views); i++) view_index(c, i);
}

/* The same for the binding the name `root` is. */
static int view_next(const Operands *c, const Iron_Node *root, int from) {
    if (!root || root->kind != IRON_NODE_IDENT) return -1;
    return view_entry_next(c, iron_flow_ident_binding(root), from);
}

/* Is the binding a view of match `match`? */
static bool view_is_of(const Operands *c, const Iron_Node *decl, const char *name, int match) {
    Iron_FlowBinding b = { decl, name };
    for (int i = view_entry_next(c, b, 0); i >= 0; i = view_entry_next(c, b, i + 1))
        if (c->views[i].match == match) return true;
    return false;
}

/* The binding is a view, not its own, of every subject the name `root`
 * is a view of beside `first`. */
static void add_views_of(Operands *c, const Iron_Node *decl, const char *name,
                         const Iron_Node *root, int first, bool loop) {
    if (!decl || !name) return;
    int count = (int)arrlen(c->views);
    for (int i = view_next(c, root, 0); i >= 0 && i < count; i = view_next(c, root, i + 1)) {
        int m = c->views[i].match;
        if (m != first && !view_is_of(c, decl, name, m)) add_view(c, decl, name, m, false, loop);
    }
}

static bool carries_reference(const Iron_Type *t, int depth);

/* The names a value is read out of or refers to (view_roots). */
typedef struct {
    const Operands   *c;
    const Iron_Node **found;     /* stb_ds: IDENT nodes, each a view of some match */
    NodeSet          *inner;     /* what the lambda that is read declares itself */
  } ViewRoots;

static bool roots_lambda_visit(Iron_Visitor *v, Iron_Node *n) {
    ViewRoots *r = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_PATTERN: case IRON_NODE_FOR: case IRON_NODE_VAL_DECL:
        case IRON_NODE_VAR_DECL: case IRON_NODE_PARAM:
            hmput(r->inner, (const Iron_Node *)n, 1);
            break;
        case IRON_NODE_IDENT: {
            Iron_FlowBinding b = iron_flow_ident_binding(n);
            if (view_entry_next(r->c, b, 0) >= 0 && hmgeti(r->inner, b.decl) < 0)
                arrput(r->found, (const Iron_Node *)n);
            break;
        }
        default:
            break;
    }
    return true;
}

static bool roots_made_visit(Iron_Visitor *v, Iron_Node *n) {
    ViewRoots *r = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA) {
        /* It reads what it names when it runs; what it declares is its own. */
        Iron_Visitor lv = { r, roots_lambda_visit, NULL };
        iron_ast_walk(n, &lv);
        return false;
    }
    if (n->kind == IRON_NODE_IDENT) {
        if (view_entry_next(r->c, iron_flow_ident_binding(n), 0) >= 0)
            arrput(r->found, (const Iron_Node *)n);
        return true;
    }
    /* A number or a truth value refers to nothing: the bound of a slice. */
    const Iron_Type *t = is_expression(n) ? strip_null(((const Iron_ExprNode *)n)->resolved_type) : NULL;
    return !(t && (t->kind == IRON_TYPE_BOOL || iron_type_is_numeric(t) ||
                   (t->kind == IRON_TYPE_ENUM && t->enu.decl && !t->enu.decl->has_payloads)));
}

/* The views `e` is read out of or refers to once it is evaluated, as the
 * names of them in `e` (stb_ds array, the caller's to free; NULL: none).
 * A place names the view it lies under (view_root). What a call makes of a
 * view and may refer to it (`keep.slice(0, 2)`, `q.view()`, `first(q)`)
 * refers to every view it is given, and so does a place under that; a
 * lambda refers to the views it names (#3019). A value that carries no
 * reference (a copy, a String, a number) refers to none. */
static const Iron_Node **view_roots(const Operands *c, const Iron_Node *e) {
    if (arrlen(c->views) == 0) return NULL;
    ViewRoots r = { c, NULL, NULL };
    for (int guard = 0; e && guard < 64; guard++) {
        const Iron_Node *in = NULL;
        switch ((int)e->kind) {
            case IRON_NODE_IDENT:
                if (view_entry_next(c, iron_flow_ident_binding(e), 0) >= 0) arrput(r.found, e);
                return r.found;
            case IRON_NODE_FIELD_ACCESS: in = ((const Iron_FieldAccess *)e)->object; break;
            case IRON_NODE_INDEX: in = ((const Iron_IndexExpr *)e)->object; break;
            case IRON_NODE_UNARY: in = ((const Iron_UnaryExpr *)e)->operand; break;
            case IRON_NODE_METHOD_CALL:
                if (is_getter(c->summaries, e)) in = ((const Iron_MethodCallExpr *)e)->object;
                break;
            default: break;
        }
        if (in) {
            e = in;
            continue;
        }
        if (e->kind != IRON_NODE_LAMBDA &&
            (!is_expression(e) || !carries_reference(((const Iron_ExprNode *)e)->resolved_type, 0)))
            return NULL;
        Iron_Visitor v = { &r, roots_made_visit, NULL };
        iron_ast_walk((Iron_Node *)e, &v);
        hmfree(r.inner);
        return r.found;
    }
    return NULL;
}

/* The matches the names in `roots` are views of, each once (stb_ds). */
static int *roots_matches(const Operands *c, const Iron_Node **roots) {
    int *ids = NULL;
    for (int k = 0; k < (int)arrlen(roots); k++)
        for (int i = view_next(c, roots[k], 0); i >= 0; i = view_next(c, roots[k], i + 1)) {
            bool have = false;
            for (int j = 0; j < (int)arrlen(ids) && !have; j++) have = ids[j] == c->views[i].match;
            if (!have) arrput(ids, c->views[i].match);
        }
    return ids;
}

/* The bindings of `pat`, a pattern of an enum of type `et`, that view the
 * payload: added as views of `match`. Returns how many. */
static int pattern_views(Operands *c, const Iron_Node *pat, const Iron_Type *et, int match,
                         bool own, int depth) {
    if (!pat || pat->kind != IRON_NODE_PATTERN || !et || et->kind != IRON_TYPE_ENUM ||
        !et->enu.decl || depth > 16)
        return 0;
    const Iron_Pattern *p = (const Iron_Pattern *)pat;
    const Iron_EnumDecl *ed = et->enu.decl;
    int variant = -1;
    for (int i = 0; i < ed->variant_count && variant < 0; i++) {
        const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
        if (ev && ev->name && p->variant_name && strcmp(ev->name, p->variant_name) == 0) variant = i;
    }
    int found = 0;
    for (int k = 0; k < p->binding_count; k++) {
        /* A payload whose type is not known here is taken to be viewed. */
        const Iron_Type *pt = variant >= 0 && et->enu.variant_payload_types &&
                              et->enu.variant_payload_types[variant] &&
                              k < ((const Iron_EnumVariant *)ed->variants[variant])->payload_count
                                  ? et->enu.variant_payload_types[variant][k] : NULL;
        const Iron_Node *nested =
            p->nested_patterns && k < (int)arrlen(p->nested_patterns) ? p->nested_patterns[k] : NULL;
        if (nested) {
            found += pattern_views(c, nested, pt, match, own, depth + 1);
            continue;
        }
        const char *name = p->binding_names ? p->binding_names[k] : NULL;
        if (!name) continue;
        if (pt && !iron_type_pattern_views_payload(pt) && !iron_type_enum_has_boxed_payload(pt))
            continue;
        if (!own && view_is_of(c, pat, name, match)) continue;
        add_view(c, pat, name, match, own, false);
        found++;
    }
    return found;
}

/* A local of the function or a parameter of it: what a type match reads
 * in place (hir_lower.c looks the subject's name up among them). */
static bool local_ident(const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_IDENT) return false;
    const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
    const Iron_Node *d = sym ? sym->decl_node : NULL;
    if (!sym || !d || is_global_decl(d)) return false;
    return sym->sym_kind == IRON_SYM_VARIABLE || sym->sym_kind == IRON_SYM_PARAM;
}

/* A place that evaluating again does nothing but read, as the lowering
 * takes it (match_place_reads_only, hir_to_lir.c). */
static bool reads_only(const Iron_Node *e) {
    for (int guard = 0; e && guard < 32; guard++) {
        if (e->kind == IRON_NODE_IDENT) return true;
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            e = ((const Iron_FieldAccess *)e)->object;
        } else if (e->kind == IRON_NODE_INDEX) {
            const Iron_Node *ix = ((const Iron_IndexExpr *)e)->index;
            if (!ix || (ix->kind != IRON_NODE_INT_LIT && ix->kind != IRON_NODE_IDENT)) return false;
            e = ((const Iron_IndexExpr *)e)->object;
        } else {
            return false;
        }
    }
    return false;
}

/* Does a `get` of a map lend the value where the table keeps it
 * (iron_hir_map_get_lends, hir.c)? Any other map hands out a copy. */
static bool map_get_lends(const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = mc->object ? expr_type(mc->object) : NULL;
    if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
    return mc->method && strcmp(mc->method, "get") == 0 && named(t, "Map") && t->object.elem2 &&
           iron_type_map_value_lends(t->object.elem2);
}

static bool list_get(const Iron_MethodCallExpr *mc) {
    const Iron_Type *t = mc->object ? expr_type(mc->object) : NULL;
    return t && t->kind == IRON_TYPE_ARRAY && mc->method &&
           (strcmp(mc->method, "get") == 0 || strcmp(mc->method, "get_unchecked") == 0);
}

/* Is the subject of a match, or what it is read out of, a value of its
 * own: the result of a call, a getter or a `get` that hands out a copy?
 * The match keeps it until it ends, and nothing an arm does replaces it
 * (iron_hir_expr_is_place, hir.c). */
static bool subject_is_temporary(const Iron_Node *e) {
    for (int guard = 0; e && guard < 64; guard++) {
        switch ((int)e->kind) {
            case IRON_NODE_IDENT: return false;
            case IRON_NODE_FIELD_ACCESS: e = ((const Iron_FieldAccess *)e)->object; break;
            case IRON_NODE_INDEX: e = ((const Iron_IndexExpr *)e)->object; break;
            case IRON_NODE_UNARY: e = ((const Iron_UnaryExpr *)e)->operand; break;
            case IRON_NODE_METHOD_CALL: {
                const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
                if (!list_get(mc) && !map_get_lends(mc)) return true;
                e = mc->object;
                break;
            }
            default: return true;
        }
    }
    return true;
}

/* The step of `path`, the place of the match subject `e`, that is an
 * element of the innermost list the lowering pins for an arm that views
 * the payload (match_subject_lists, hir_to_lir.c): a growable list that is
 * a place to read again. -1 when no list is pinned: a fixed array, a list
 * that is the result of a call or an element at a computed index, or a
 * subject whose steps are not the ones written. */
static int pinned_step(const Iron_Node *e, const Path *path) {
    if (!steps_known(path)) return -1;
    int k = path->depth + path->past - 1;
    for (int guard = 0; e && k >= 0 && guard < 32; guard++) {
        const Iron_Node *list = NULL;
        if (e->kind == IRON_NODE_FIELD_ACCESS) {
            if (k < path->depth && !path->steps[k]) return -1;
            e = ((const Iron_FieldAccess *)e)->object;
        } else if (e->kind == IRON_NODE_INDEX) {
            list = ((const Iron_IndexExpr *)e)->object;
            e = list;
        } else if (e->kind == IRON_NODE_METHOD_CALL &&
                   map_get_lends((const Iron_MethodCallExpr *)e)) {
            /* The table is pinned until the match ends (#1523). */
            return k < path->depth && path->steps[k] ? -1 : k;
        } else if (e->kind == IRON_NODE_METHOD_CALL && list_get((const Iron_MethodCallExpr *)e)) {
            list = ((const Iron_MethodCallExpr *)e)->object;
            e = list;
        } else {
            return -1;
        }
        if (list) {
            if (k < path->depth && path->steps[k]) return -1;
            const Iron_Type *lt = expr_type(list);
            if (lt && lt->kind == IRON_TYPE_ARRAY && lt->array.size < 0 && !lt->array.is_bounded &&
                reads_only(list))
                return k;
        }
        k--;
    }
    return -1;
}

/* The bindings of `pat`, the pattern of an arm of a match on a value of
 * type `base`, that view the subject: added as views of `match`. */
static int arm_views(Operands *c, const Iron_Node *pat, const Iron_Type *base, int match, bool own) {
    if (base->kind != IRON_TYPE_INTERFACE) return pattern_views(c, pat, base, match, own, 0);
    const Iron_Pattern *p = (const Iron_Pattern *)pat;
    int found = 0;
    for (int k = 0; k < p->binding_count; k++) {
        const char *name = p->binding_names ? p->binding_names[k] : NULL;
        if (!name || (!own && view_is_of(c, pat, name, match))) continue;
        add_view(c, pat, name, match, own, false);
        found++;
    }
    return found;
}

static void note_subject(Operands *c, const Iron_Node *pat, const Iron_Node *subject, int depth) {
    if (!pat || pat->kind != IRON_NODE_PATTERN || depth > 16) return;
    hmput(c->subjects, pat, subject);
    const Iron_Pattern *p = (const Iron_Pattern *)pat;
    for (int k = 0; p->nested_patterns && k < (int)arrlen(p->nested_patterns); k++)
        note_subject(c, p->nested_patterns[k], subject, depth + 1);
}

/* `n` is a `match`: note the arms that view its subject. */
static void note_match(Operands *c, const Iron_Node *n) {
    const Iron_MatchStmt *ms = (const Iron_MatchStmt *)n;
    if (ms->is_comptime || !ms->subject || !is_expression(ms->subject)) return;
    const Iron_Type *st = ((const Iron_ExprNode *)ms->subject)->resolved_type;
    const Iron_Type *base = strip_null(st);
    if (!base) return;
    bool type_match = base->kind == IRON_TYPE_INTERFACE;
    if (!type_match && (base->kind != IRON_TYPE_ENUM || !base->enu.decl || !base->enu.decl->has_payloads))
        return;
    /* A type match on anything but a local is not a view of the place: it
     * is on a copy, or is lent the value (note_place_match). */
    if (type_match && !local_ident(ms->subject)) return;
    /* A match on a view, or on a part of one: its bindings are views of
     * the same subject, of each one when the view is of several. */
    const Iron_Node **roots = view_roots(c, ms->subject);
    int *of = roots_matches(c, roots);
    arrfree(roots);
    bool derived = arrlen(of) > 0;
    if (!derived) arrput(of, (int)arrlen(c->matches));
    int found = 0;
    for (int i = 0; i < ms->case_count; i++) {
        const Iron_MatchCase *mc = (const Iron_MatchCase *)ms->cases[i];
        if (!mc || mc->kind != IRON_NODE_MATCH_CASE || !mc->pattern ||
            mc->pattern->kind != IRON_NODE_PATTERN)
            continue;
        note_subject(c, mc->pattern, ms->subject, 0);
        for (int o = 0; o < (int)arrlen(of); o++) found += arm_views(c, mc->pattern, base, of[o], !derived);
    }
    arrfree(of);
    if (derived || found == 0) return;
    if (subject_is_temporary(ms->subject)) {
        drop_views(c, found);
        return;
    }
    ViewMatch m;
    memset(&m, 0, sizeof(m));
    m.match = n;
    m.hold.expr = ms->subject;
    m.list_steps = -1;
    scan(c);
    if (!path_of(c, c->summaries, ms->subject, &m.hold.path) ||
        (!m.hold.path.root && !m.hold.path.self && m.hold.path.depth == 0)) {
        /* No place: a temporary, which the match keeps until it ends. The
         * views of its arms are of nothing that can be replaced. */
        drop_views(c, found);
        return;
    }
    m.hold.how = HELD_VALUE;
    m.list_steps = pinned_step(ms->subject, &m.hold.path);
    arrput(c->matches, m);
}

/* The variables of `fs` are elements of each view its iterable is read out
 * of or made from. `held`: not of the variable of another loop. Returns how
 * many views they were not of before. */
static int add_loop_views(Operands *c, const Iron_ForStmt *fs, bool held) {
    const Iron_Node **roots = view_roots(c, fs->iterable);
    int *of = roots_matches(c, roots);
    int added = 0;
    const char *names[2] = { fs->var_name, fs->var_name2 };
    for (int o = 0; o < (int)arrlen(of); o++) {
        if (held && c->matches[of[o]].loop) continue;
        for (int k = 0; k < 2; k++) {
            if (!names[k] || view_is_of(c, (const Iron_Node *)fs, names[k], of[o])) continue;
            add_view(c, (const Iron_Node *)fs, names[k], of[o], false, true);
            added++;
        }
    }
    arrfree(of);
    arrfree(roots);
    return added;
}

/* `for x in <a view>`: the loop reads the view on every round, and its
 * variable is an element of it. */
static bool note_loop(Operands *c, const Iron_Node *n, int over);
static int mentions_view(const Operands *c, const Iron_Node *e);

static void note_for(Operands *c, const Iron_Node *n) {
    const Iron_ForStmt *fs = (const Iron_ForStmt *)n;
    int m = -1;
    if (fs->is_comptime || !fs->iterable) return;
    if (!c->rounds) hmput(c->headers, (const Iron_Node *)fs->iterable, n);
    if (c->rounds) {
        /* For the callers: every loop, whose variables are the element of
         * the round, under the loop its iterable is read out of. */
        if (!fs->var_name || !fs->body || fs->is_parallel) return;
        bool under = arrlen(c->views) > 0 && view_root(c, fs->iterable, &m);
        /* A view made out of the variable (`for s in h.parts.view()`,
         * a slice of one, what a call makes of it) is read where it sits
         * on every round. */
        const Iron_Type *it = is_expression(fs->iterable) ? strip_null(expr_type(fs->iterable)) : NULL;
        if (!under && arrlen(c->views) > 0 && it && it->kind == IRON_TYPE_VIEW) {
            m = mentions_view(c, fs->iterable);
            under = m >= 0;
        }
        ViewMatch vm;
        memset(&vm, 0, sizeof(vm));
        vm.match = n;
        vm.list_steps = -1;
        vm.loop = true;
        vm.noted = true;
        vm.outer_round = under ? m + 1 : 0;
        const Iron_Type *lt = is_expression(fs->iterable) ? strip_null(expr_type(fs->iterable)) : NULL;
        vm.round_copy = lt && lt->kind == IRON_TYPE_ARRAY && lt->array.size >= 0;
        vm.hold.expr = fs->iterable;
        add_view(c, n, fs->var_name, (int)arrlen(c->matches), true, false);
        add_view(c, n, fs->var_name2, (int)arrlen(c->matches), true, false);
        arrput(c->matches, vm);
        return;
    }
    const Iron_Node *over = arrlen(c->views) > 0 ? view_root(c, fs->iterable, &m) : NULL;
    if (!over) {
        bool held = note_loop(c, n, -1);
        /* A loop over what is made out of a view (`keep.slice(0, 2)`,
         * `q.view()`) is a loop over the view. (An element of a loop
         * around it that is held as such is named by note_loop.) */
        add_loop_views(c, fs, held);
        return;
    }
    /* A view of a list in the variable of a loop, bound in a round of
     * that loop (`val v = g.names.view()`, then `for s in v`): `s` is an
     * element of `gs[..].names`, which the copy `g` is does not hold when
     * the list is a growable one. The loop is held by that element, and
     * each of its rounds reads `v` again (ViewMatch.over, #2414). */
    const Iron_Type *it = is_expression(fs->iterable)
                              ? ((const Iron_ExprNode *)fs->iterable)->resolved_type : NULL;
    if (c->matches[m].loop && it &&
        (it->kind == IRON_TYPE_VIEW || (it->kind == IRON_TYPE_ARRAY && ends_with_block(it->array.elem))) &&
        note_loop(c, n, m)) {
        if (it->kind == IRON_TYPE_ARRAY) arrlast(c->matches).hold.ends_only = true;
        add_views_of(c, n, fs->var_name, over, m, true);
        add_views_of(c, n, fs->var_name2, over, m, true);
        return;
    }
    add_view(c, n, fs->var_name, m, false, true);
    add_view(c, n, fs->var_name2, m, false, true);
    /* (Of each subject the view looped over is a view of.) */
    add_views_of(c, n, fs->var_name, over, m, true);
    add_views_of(c, n, fs->var_name2, over, m, true);
}

/* The list a `shared [T]` handle holds, or NULL. */
static const Iron_Type *shared_list_items(const Iron_Type *t) {
    t = strip_null(t);
    const Iron_Type *in = t && t->kind == IRON_TYPE_RC ? t->rc.inner : NULL;
    if (!in || in->kind != IRON_TYPE_OBJECT || !in->object.decl || !in->object.decl->name ||
        strncmp(in->object.decl->name, "__RcList__", 10) != 0)
        return NULL;
    const Iron_ObjectDecl *od = in->object.decl;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (f && f->kind == IRON_NODE_FIELD && f->name && strcmp(f->name, "items") == 0)
            return f->resolved_type ? f->resolved_type : f->field_type_cached;
    }
    return NULL;
}

/* ── The variable of a `for` loop views its element (#2135) ──────────────── */

/* The variable of `for s in xs` is the element as it sits in the list: its
 * bytes, copied without a retain (borrow_structural.c, #1538). For one
 * round of the loop it is a view of that element, as the binding of a
 * `match` arm is a view of the payload, and the same flow answers for it:
 * a change that reaches the element, or may reach it, and after it a read
 * of the variable in the same round, the variable lent to the call that
 * makes the change, or a task that reads it.
 *
 * The rule of #1538 reads what the body of the loop does and what the
 * functions it calls do, from their bodies, and reports the change where
 * it is made; a site it has reported gets no second report here. What it
 * cannot read is what this adds, from the same lists of changes as the
 * operands of a call are compared with: a method called through an
 * interface (what its implementations change), a function value read out
 * of storage (anything a reference reaches), a function without a body
 * (what its summary or its stub says), and an element of a `shared` list
 * kept in a field, which that rule has no place for.
 *
 * Held: a list, a `shared` list, an array of fixed size or a bounded
 * vector that is a place (not the result of a call), whose elements own
 * memory or hold a `StringBuilder` (builder_part). The element of each round is read when the round starts, so
 * nothing is carried from one round to the next. An error with the borrow
 * checker only, as every change the body of the loop does not make itself
 * (#1538): a default build accepts it. */
/* Is `e` read out of a value that a `get` of a map handed out as a copy
 * (map_get_lends says which maps lend the value where it is)? A loop over
 * an array in such a value walks the copy, which nothing else names. */
static bool in_map_copy(const Iron_Node *e) {
    for (int guard = 0; e && guard < 64; guard++) {
        switch ((int)e->kind) {
            case IRON_NODE_FIELD_ACCESS: e = ((const Iron_FieldAccess *)e)->object; break;
            case IRON_NODE_INDEX: e = ((const Iron_IndexExpr *)e)->object; break;
            case IRON_NODE_UNARY: e = ((const Iron_UnaryExpr *)e)->operand; break;
            case IRON_NODE_METHOD_CALL: {
                const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
                const Iron_Type *t = mc->object ? expr_type(mc->object) : NULL;
                if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
                if (mc->method && strcmp(mc->method, "get") == 0 && named(t, "Map") &&
                    !map_get_lends(mc))
                    return true;
                e = mc->object;
                break;
            }
            default: return false;
        }
    }
    return false;
}

/* The list a loop reads when its iterable is a view of a growable list
 * made in the loop header (`xs.view()`, `xs.view_mut()`,
 * `xs.view_mut().as_view()`, and `xs.view().slice(a, b)` with bounds that
 * only read): such a loop is compiled as the loop over the
 * list (#2357, for_view_list in hir_to_lir.c), so its variable is the
 * element as the variable of that loop is. NULL for any other iterable. */
static const Iron_Node *header_view_list(const Iron_Node *e) {
    const Iron_Type *vt = is_expression(e) ? ((const Iron_ExprNode *)e)->resolved_type : NULL;
    if (!vt || vt->kind != IRON_TYPE_VIEW) return NULL;
    for (int depth = 0; depth < 8 && e && e->kind == IRON_NODE_METHOD_CALL &&
                        ((const Iron_MethodCallExpr *)e)->intrinsic == IRON_INTR_VIEW_AS_READ &&
                        ((const Iron_MethodCallExpr *)e)->arg_count == 0; depth++)
        e = ((const Iron_MethodCallExpr *)e)->object;
    /* A slice of it made there too, with bounds that only read: the loop
     * over the list from the one bound to the other. */
    const Iron_MethodCallExpr *slice = iron_for_header_slice(e);
    if (slice) {
        e = slice->object;
        for (int depth = 0; depth < 8 && e && e->kind == IRON_NODE_METHOD_CALL &&
                            ((const Iron_MethodCallExpr *)e)->intrinsic == IRON_INTR_VIEW_AS_READ &&
                            ((const Iron_MethodCallExpr *)e)->arg_count == 0; depth++)
            e = ((const Iron_MethodCallExpr *)e)->object;
    }
    if (!e || e->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    if (mc->arg_count != 0 || !is_expression(mc->object) ||
        (mc->intrinsic != IRON_INTR_LIST_VIEW && mc->intrinsic != IRON_INTR_LIST_VIEW_MUT))
        return NULL;
    const Iron_Type *lt = ((const Iron_ExprNode *)mc->object)->resolved_type;
    if (!lt || lt->kind != IRON_TYPE_ARRAY || lt->array.size >= 0 || lt->array.is_bounded ||
        !lt->array.elem || lt->array.elem->kind == IRON_TYPE_INTERFACE ||
        !iron_type_equals(vt->view.elem, lt->array.elem))
        return NULL;
    return mc->object;
}

/* `over`: the match of the view the loop is over, when that view was
 * bound under one (note_for), or -1. True when the loop is held; with
 * `over`, only when its element is named through the variable of the
 * loop that match is. */
static bool note_loop(Operands *c, const Iron_Node *n, int over) {
    const Iron_ForStmt *loop = (const Iron_ForStmt *)n;
    if (!loop->var_name || loop->var_name2 || !loop->body || loop->is_parallel ||
        !is_expression(loop->iterable))
        return false;
    /* The loop over a view of a list made in its header is the loop over
     * the list. */
    const Iron_Node *of_view = header_view_list(loop->iterable);
    const Iron_Node *iterable = of_view ? of_view : loop->iterable;
    /* Any other view (of an array of fixed size or a bounded vector, a
     * slice, a view bound to a `val`, the result of a call that hands its
     * view on) is read where its source has the elements, and nothing is
     * pinned for it: the variable is the element of the source, which is
     * named as the structural rule names it (view_origin, #2414). A view
     * parameter and a view that rule does not follow have no place here. */
    bool viewed = false;
    const Iron_Type *vt = ((const Iron_ExprNode *)iterable)->resolved_type;
    if (!of_view && vt && vt->kind == IRON_TYPE_VIEW) {
        const Iron_Node *origin = iron_borrow_view_origin(iterable);
        const Iron_Type *ot =
            origin && is_expression(origin) ? strip_null(((const Iron_ExprNode *)origin)->resolved_type) : NULL;
        const Iron_Type *oitems = shared_list_items(ot);
        const Iron_Type *olt = oitems ? strip_null(oitems) : ot;
        if (!olt || olt->kind != IRON_TYPE_ARRAY || !olt->array.elem ||
            !iron_type_equals(vt->view.elem, olt->array.elem))
            return false;
        iterable = origin;
        viewed = true;
    }
    const Iron_Type *t = strip_null(((const Iron_ExprNode *)iterable)->resolved_type);
    const Iron_Type *items = shared_list_items(t);
    const Iron_Type *lt = items ? strip_null(items) : t;
    if (!lt || lt->kind != IRON_TYPE_ARRAY ||
        (!owns_memory(lt->array.elem, 0) && !builder_part(lt->array.elem, 0) &&
         !drops_alone(lt->array.elem)))
        return false;
    ViewMatch m;
    memset(&m, 0, sizeof(m));
    scan(c);
    Path *p = &m.hold.path;
    if (!path_of(c, c->summaries, iterable, p) || (!p->root && !p->self && p->depth == 0))
        return false;
    /* A list of the variable of a loop that is held here (`for s in
     * g.names` in `for g in gs`): the list is in the element `g` is, and
     * is named through it, `gs[..].names`. */
    const ViewMatch *outer = NULL;
    for (int i = 0; p->root && p->decl && i < (int)arrlen(c->matches) && !outer; i++) {
        const ViewMatch *o = &c->matches[i];
        const Iron_ForStmt *of = o->loop ? (const Iron_ForStmt *)o->match : NULL;
        if (of && o->match == p->decl && p->root->name && strcmp(of->var_name, p->root->name) == 0)
            outer = o;
    }
    if (outer) {
        Path under = outer->hold.path;
        for (int k = 0; k < p->depth; k++)
            extend(&under, p->steps[k], !p->steps[k], k + 1 < p->depth ? p->types[k + 1] : p->type);
        *p = under;
    }
    if (items) extend(p, "items", false, items);
    extend(p, NULL, true, lt->array.elem);
    if (p->cut) {
        /* (Deeper than the steps that are kept: held as what is there.) */
        if (p->past == 0) return false;
        p->type = lt->array.elem;
    }
    if (over >= 0 && (!outer || outer != &c->matches[over])) return false;
    m.over = over + 1;
    m.match = n;
    m.hold.expr = iterable;
    m.hold.how = HELD_VALUE;
    /* An array of fixed size and a bounded vector have no pin: a change
     * that names one, or a place around it, ends every element unless it
     * only adds to a list (steps_meet). */
    m.hold.round_min = outer ? outer->hold.round_min : p->depth;
    bool own_copy = in_map_copy(iterable);
    m.hold.round_unpinned =
        outer ? outer->hold.round_unpinned : viewed || (lt->array.size >= 0 && !own_copy);
    /* A view walks no copy: each round reads the element where it is. */
    m.hold.round_copied = lt->array.size >= 0 && !own_copy && !viewed;
    m.hold.round = true;
    m.hold.ends_only = !owns_memory(lt->array.elem, 0) && !builder_part(lt->array.elem, 0);
    m.list_steps = -1;
    m.loop = true;
    add_view(c, n, loop->var_name, (int)arrlen(c->matches), true, false);
    arrput(c->matches, m);
    return true;
}

/* Can a value of this type refer to storage it does not own: a pointer, a
 * `View`, a function value (what it captured)? */
static bool carries_reference(const Iron_Type *t, int depth) {
    if (!t || depth > 8) return true;
    switch ((int)t->kind) {
        case IRON_TYPE_PTR: case IRON_TYPE_VIEW: case IRON_TYPE_FUNC:
            return true;
        case IRON_TYPE_NULLABLE:
            return carries_reference(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return carries_reference(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE:
            for (int i = 0; i < t->tuple.elem_count; i++)
                if (carries_reference(t->tuple.elem_types[i], depth + 1)) return true;
            return false;
        case IRON_TYPE_OBJECT: {
            const Iron_ObjectDecl *od = t->object.decl;
            if (!od) return true;
            if (t->object.elem && carries_reference(t->object.elem, depth + 1)) return true;
            if (t->object.elem2 && carries_reference(t->object.elem2, depth + 1)) return true;
            for (int i = 0; i < od->field_count; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (!f || f->kind != IRON_NODE_FIELD) continue;
                const Iron_Type *ft = f->resolved_type ? f->resolved_type : f->field_type_cached;
                if (ft && carries_reference(ft, depth + 1)) return true;
            }
            return false;
        }
        case IRON_TYPE_ENUM: {
            const Iron_EnumDecl *ed = t->enu.decl;
            if (!ed || !ed->has_payloads) return false;
            if (!t->enu.variant_payload_types) return true;
            for (int i = 0; i < ed->variant_count; i++) {
                const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[i];
                const Iron_Type **pts = (const Iron_Type **)t->enu.variant_payload_types[i];
                for (int k = 0; ev && pts && k < ev->payload_count; k++) {
                    const Iron_Type *pt = pts[k];
                    /* A value of the enum inside itself adds nothing. */
                    if (pt && pt->kind == IRON_TYPE_ENUM && pt->enu.decl == ed) continue;
                    if (carries_reference(pt, depth + 1)) return true;
                }
            }
            return false;
        }
        default:
            return false;
    }
}

typedef struct {
    const Operands *c;
    int             match;
} Mention;

static bool mention_visit(Iron_Visitor *v, Iron_Node *n) {
    Mention *mt = v->ctx;
    if (mt->match < 0 && n->kind == IRON_NODE_IDENT)
        mt->match = view_of(mt->c, iron_flow_ident_binding(n), NULL);
    return mt->match < 0;
}

/* The match a view named anywhere in `e` belongs to, or -1. */
static int mentions_view(const Operands *c, const Iron_Node *e) {
    Mention mt = { c, -1 };
    Iron_Visitor v = { &mt, mention_visit, NULL };
    if (e) iron_ast_walk((Iron_Node *)e, &v);
    return mt.match;
}

typedef struct {
    Operands         *c;
    const Iron_Node  *decl;
    const char       *name;
    int               added;
} Mentions;

static bool mentions_visit(Iron_Visitor *v, Iron_Node *n) {
    Mentions *mt = v->ctx;
    if (n->kind != IRON_NODE_IDENT) return true;
    Iron_FlowBinding b = iron_flow_ident_binding(n);
    if (!b.decl || !b.name) return true;
    int count = (int)arrlen(mt->c->views);
    for (int i = 0; i < count; i++) {
        ViewBinding e = mt->c->views[i];
        if (e.binding.decl != b.decl || !e.binding.name || strcmp(e.binding.name, b.name) != 0)
            continue;
        if (view_is_of(mt->c, mt->decl, mt->name, e.match)) continue;
        add_view(mt->c, mt->decl, mt->name, e.match, false, false);
        mt->added++;
    }
    return true;
}

/* The binding `decl` is a view of every match a view named anywhere in
 * `e` belongs to. Returns how many it was not one of before. */
static int add_views_mentioned(Operands *c, const Iron_Node *decl, const char *name,
                               const Iron_Node *e) {
    Mentions mt = { c, decl, name, 0 };
    Iron_Visitor v = { &mt, mentions_visit, NULL };
    if (e && decl && name) iron_ast_walk((Iron_Node *)e, &v);
    return mt.added;
}


/* A binding that is given something made out of a view and may refer to
 * it afterwards: `val f = func() { ... v ... }`, `val p: *Token = v`,
 * `val w = v.steps.view()`, `val h = Holder(v)` with a pointer field,
 * `p = first(v)`. It is a view of the same subject. A value that carries
 * no reference (`val n = v.len()`, `val kept = v.copy()`) is its own. */
static void note_bound(Operands *c, const Iron_Node *n) {
    const Iron_Node *init = NULL, *decl = n;
    const char *name = NULL;
    const Iron_Type *type = NULL;
    if (n->kind == IRON_NODE_VAL_DECL) {
        init = ((const Iron_ValDecl *)n)->init;
        name = ((const Iron_ValDecl *)n)->name;
        type = ((const Iron_ValDecl *)n)->declared_type;
    } else if (n->kind == IRON_NODE_VAR_DECL) {
        init = ((const Iron_VarDecl *)n)->init;
        name = ((const Iron_VarDecl *)n)->name;
        type = ((const Iron_VarDecl *)n)->declared_type;
    } else {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        if (!as->target || as->target->kind != IRON_NODE_IDENT) return;
        Iron_FlowBinding b = iron_flow_ident_binding(as->target);
        init = as->value;
        decl = b.decl;
        name = b.name;
        type = expr_type(as->target);
    }
    if (!init || !name || !decl) return;
    /* (The variable of a loop and the binding of an arm are not assigned.) */
    const ViewBinding *is = NULL;
    if (view_of(c, (Iron_FlowBinding){ decl, name }, &is) >= 0 && (is->own || is->loop)) return;
    if (!type && is_expression(init)) type = ((const Iron_ExprNode *)init)->resolved_type;
    if (init->kind != IRON_NODE_LAMBDA && type && !carries_reference(type, 0)) return;
    if (add_views_mentioned(c, decl, name, init) > 0 && n->kind == IRON_NODE_ASSIGN)
        c->view_assigned = true;
}

/* A view variable given for a `var` parameter beside something made out of
 * a view: the function may assign it a view of that argument (manual
 * 2.3.1), so afterwards it is a view of the same subject, as the binding
 * `keep = first(p)` gives the result to is (#2823). An argument the
 * function assigns the parameter from when its body is read
 * (iron_view_var_param_from), else by the types, as the view rule does:
 * an argument that can hold what such a view is a view of. */
static void note_given(Operands *c, const Iron_Node *n) {
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    const Iron_Node *callee = iron_borrow_call_target(c->summaries, (Iron_Node *)n);
    if (!callee) return;
    Iron_Node **params = NULL;
    int pcount = 0, recv = 0;
    decl_params(callee, &params, &pcount, &recv);
    if (pcount - recv != argc) return;
    for (int i = 0; i < argc; i++) {
        const Iron_Param *p = params[recv + i] && params[recv + i]->kind == IRON_NODE_PARAM
                                  ? (const Iron_Param *)params[recv + i] : NULL;
        const Iron_Type *dt = args[i] ? expr_type(args[i]) : NULL;
        if (!p || !p->is_var || !dt || dt->kind != IRON_TYPE_VIEW ||
            args[i]->kind != IRON_NODE_IDENT)
            continue;
        Iron_FlowBinding b = iron_flow_ident_binding(args[i]);
        const ViewBinding *is = NULL;
        if (!b.decl || !b.name || (view_of(c, b, &is) >= 0 && (is->own || is->loop))) continue;
        /* Without a pair of the parameter with itself the function assigns
         * it on every way to its end before anything reads it (OutPair). */
        bool known = !iron_borrow_decl_is_foreign(callee) && !iron_borrow_operand_is_signature(callee);
        if (known && !c->rounds && hmgeti(c->replaced, args[i]) < 0 &&
            !iron_view_var_param_from((Iron_Program *)iron_borrow_structural_program(), callee,
                                      (const Iron_Node *)p, (const Iron_Node *)p)) {
            hmput(c->replaced, (const Iron_Node *)args[i], 1);
            ViewGiven g = { n, b, NULL, true };
            arrput(c->given, g);
        }
        for (int j = 0; j < argc; j++) {
            const Iron_Type *at = j != i && args[j] ? expr_type(args[j]) : NULL;
            if (!at || (at->kind != IRON_TYPE_VIEW && !iron_borrow_view_source_in(at, dt))) continue;
            if (params[recv + j] && params[recv + j]->kind == IRON_NODE_PARAM &&
                !iron_borrow_decl_is_foreign(callee) && !iron_borrow_operand_is_signature(callee) &&
                !iron_view_var_param_from((Iron_Program *)iron_borrow_structural_program(), callee,
                                          (const Iron_Node *)p, params[recv + j]))
                continue;
            if (add_views_mentioned(c, b.decl, b.name, args[j]) > 0) c->view_assigned = true;
            bool noted = false;
            for (int k = (int)arrlen(c->given) - 1; k >= 0 && !noted; k--)
                noted = c->given[k].call == n && c->given[k].source == args[j] &&
                        iron_flow_binding_eq(c->given[k].binding, b);
            if (noted || c->rounds) continue;
            ViewGiven g = { n, b, args[j], false };
            arrput(c->given, g);
        }
    }
}

/* The variables that became views after their declaration, by an
 * assignment or a call, are named by what is written before it as well: in
 * a loop, `keep = keep2` above the match that assigns `keep2`. The notes
 * are made again until no binding is a view of a match it was not one of
 * (#3019). A `match` and a loop that were noted as over a place of their
 * own stay so, beside the views they are found to be of. */
typedef struct { Operands *c; bool grew; } Renote;

static bool renote_visit(Iron_Visitor *v, Iron_Node *n) {
    Renote *r = v->ctx;
    Operands *c = r->c;
    int before = (int)arrlen(c->views);
    switch ((int)n->kind) {
        case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: case IRON_NODE_ASSIGN:
            note_bound(c, n);
            break;
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT:
            note_given(c, n);
            break;
        case IRON_NODE_FOR: {
            const Iron_ForStmt *fs = (const Iron_ForStmt *)n;
            /* (For the callers every match is a loop, and the variable of one
             * inside is an element of the one around: round_facts.) */
            if (!fs->is_comptime && fs->iterable) add_loop_views(c, fs, !c->rounds);
            break;
        }
        case IRON_NODE_MATCH: {
            const Iron_MatchStmt *ms = (const Iron_MatchStmt *)n;
            if (ms->is_comptime || !ms->subject || !is_expression(ms->subject)) break;
            const Iron_Type *base = strip_null(((const Iron_ExprNode *)ms->subject)->resolved_type);
            const Iron_Node **roots = view_roots(c, ms->subject);
            int *of = roots_matches(c, roots);
            for (int i = 0; base && arrlen(of) > 0 && i < ms->case_count; i++) {
                const Iron_MatchCase *mc = (const Iron_MatchCase *)ms->cases[i];
                if (!mc || mc->kind != IRON_NODE_MATCH_CASE || !mc->pattern ||
                    hmgeti(c->subjects, mc->pattern) < 0)
                    continue;
                for (int o = 0; o < (int)arrlen(of); o++) arm_views(c, mc->pattern, base, of[o], false);
            }
            arrfree(of);
            arrfree(roots);
            break;
        }
        default:
            break;
    }
    if ((int)arrlen(c->views) != before) r->grew = true;
    return true;
}

static void note_again(Operands *c) {
    if (!c->view_assigned) return;
    /* (Every pass but the last adds an entry, of a binding and a match.) */
    Renote r = { c, true };
    while (r.grew) {
        r.grew = false;
        Iron_Visitor v = { &r, renote_visit, NULL };
        iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    }
}

/* The state of the flow: for each match, in this order, a bit for "the
 * subject was replaced since an arm was last entered and nothing stops the
 * program", one for "it may have been, or a pinned list was changed", one
 * for "an arm of the match that binds a view is running", which is when its
 * list is pinned, and one for "a task that reads a view of the match was
 * started". The first two answer for the bindings of the arms, which are
 * read from the subject when the arm is entered.
 *
 * What is made out of them is a view of what the subject was then, and is
 * not read again when the arm is entered another time (#3019). So each
 * other entry of Operands.views, a binding and a match, has three bits of
 * its own: the binding is a view of the match now (`held`), and the
 * subject was replaced, or may have been, since it became one. A
 * declaration, an assignment and a call that assigns a `var` view
 * parameter set them from the views the new value is made of. */
typedef struct {
    Operands *c;
    int       words;     /* 64-bit words for one bit per match */
    int       ewords;    /* and for one bit per entry of Operands.views */
    bool      copied;    /* a loop over an array of fixed size or a bounded vector is held */
    int      *first;     /* per match: its first entry that is not its own, or -1 */
    int      *next;      /* per entry: the next one of the same match */
    const Iron_Node **early;  /* stb_ds: lambdas of the call that is read that run before it changes anything */
    struct { const Iron_Node *key; bool value; } *late;  /* the lambdas asked about (runs_late) */
    struct TaskSite *sites;   /* stb_ds: where the function starts a task that changes something */
    int       swords;    /* 64-bit words for one bit per entry of `sites` */
    const Iron_Node **reassigned;  /* stb_ds: the `var` handles given another task */
} ViewFlow;

/* A place of the function that starts a task: a `spawn`, or a call of a
 * function that leaves one running. Which subjects the task replaces, or
 * may replace, is the same wherever the flow stands. */
typedef struct TaskSite {
    const Iron_Node  *at;
    const Iron_Node **spawns;  /* stb_ds: of a call: the tasks it leaves running */
    bool              more;    /* a function given to that call leaves one as well */
    const Iron_Node  *inside;  /* the `spawn` this one is written in, or NULL */
    uint64_t         *sure, *may;   /* one bit per match */
} TaskSite;
/* The four above, one for "an element of the array this loop copied
 * when it started may have been ended in a round of it" (#2288): set by a
 * change in the body, cleared where the loop is entered, read where a
 * round starts, and one for "the subject was replaced, and what the arm
 * reads is kept until the arm ends". After the entries, for each place that starts a task: "the
 * task was not awaited", and "another one started there was not either",
 * which no `await` ends. */
#define VIEW_PLANES 6
#define ENTRY_PLANES 4
static size_t view_state_size(const ViewFlow *vf) {
    return sizeof(uint64_t) * (VIEW_PLANES * (size_t)vf->words + ENTRY_PLANES * (size_t)vf->ewords +
                               2 * (size_t)vf->swords);
}
/* 0: the task may be running, 1: more than one of that place may be. */
static uint64_t *site_plane(const ViewFlow *vf, uint64_t *state, int plane) {
    return state + VIEW_PLANES * vf->words + ENTRY_PLANES * vf->ewords + plane * vf->swords;
}
/* 0: held, 1: replaced and nothing stops the program, 2: may have been, 3:
 * replaced for a reader that comes after the arm (view_scope_exit). */
static uint64_t *entry_plane(const ViewFlow *vf, uint64_t *state, int plane) {
    return state + VIEW_PLANES * vf->words + plane * vf->ewords;
}

static bool bit_get(const uint64_t *bits, int i) { return (bits[i / 64] >> (i % 64)) & 1u; }
static void bit_set(uint64_t *bits, int i, bool on) {
    if (on) bits[i / 64] |= (uint64_t)1 << (i % 64);
    else bits[i / 64] &= ~((uint64_t)1 << (i % 64));
}

static void view_init(Iron_Flow *f, void *state) {
    const ViewFlow *vf = iron_flow_ctx(f);
    memset(state, 0, view_state_size(vf));
}

static void view_copy(Iron_Flow *f, void *dst, const void *src) {
    const ViewFlow *vf = iron_flow_ctx(f);
    memcpy(dst, src, view_state_size(vf));
}

static bool view_join(Iron_Flow *f, void *dst, const void *src) {
    const ViewFlow *vf = iron_flow_ctx(f);
    uint64_t *d = dst;
    const uint64_t *s = src;
    bool changed = false;
    for (int i = 0; i < (int)(view_state_size(vf) / sizeof(uint64_t)); i++) {
        uint64_t joined = d[i] | s[i];
        if (joined != d[i]) changed = true;
        d[i] = joined;
    }
    return changed;
}

/* How a view meets the change of its subject. */
typedef enum { VIEW_READ_AFTER, VIEW_LENT, VIEW_TASK, VIEW_NEXT_ROUND } ViewUse;

/* A view of match `m` is used at `use` when the subject is changed by
 * `ch`: read after it, lent to the call that makes it, or read by a task
 * that runs beside it. */
static void view_emit_in(Operands *c, int m, bool always, const Change *ch, const Iron_Node *use,
                         const char *name, ViewUse how);
static void view_emit(Iron_Flow *f, int m, bool always, const Change *ch, const Iron_Node *use,
                      const char *name, ViewUse how) {
    ViewFlow *vf = iron_flow_ctx(f);
    if (!iron_flow_final(f)) return;
    view_emit_in(vf->c, m, always, ch, use, name, how);
}

static void view_emit_in(Operands *c, int m, bool always, const Change *ch, const Iron_Node *use,
                         const char *name, ViewUse how) {
    ViewMatch *vm = &c->matches[m];
    if (always ? vm->reported_always : vm->reported) return;
    vm->reported = true;
    if (always) vm->reported_always = true;
    /* A view of the payload, or of the loop variable, is a view of the
     * subject or of the list (#2710): a change that names it under a read
     * of that view is E0370 on every build (view_check.c, which runs
     * first), and the statement gets no second error for it. */
    for (int i = 0; c->diags && i < c->diags->count; i++) {
        const Iron_Diagnostic *d = &c->diags->items[i];
        if (d->code == IRON_ERR_VIEW_SOURCE && d->span.line >= ch->at->span.line &&
            d->span.line <= (ch->at->span.end_line ? ch->at->span.end_line : ch->at->span.line) &&
            (d->span.filename == ch->at->span.filename ||
             (d->span.filename && ch->at->span.filename &&
              strcmp(d->span.filename, ch->at->span.filename) == 0)))
            return;
    }
    /* The older parts of B3 report a change of a pinned list there. One
     * that is an error with the checker only (a `for` loop over the list
     * the subject lies in) says nothing to a default build, where nothing
     * stops this program: it gives way to this one (#2652). */
    if (iron_borrow_violation_at(c->fn, IRON_ERR_BORROW_STRUCTURAL, ch->at->span) &&
        !(always && iron_borrow_violation_yield(c->fn, IRON_ERR_BORROW_STRUCTURAL, ch->at->span)))
        return;
    if (!always && iron_borrow_told_elsewhere(ch->at)) return;
    char held[160], what[160], who[160], msg[520], label[520], where[320], used[240];
    path_text(&vm->hold.path, held, sizeof(held));
    where[0] = '\0';
    if (ch->cause.line != 0) {
        const char *file = ch->cause.filename ? ch->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)ch->cause.line);
    }
    who[0] = '\0';
    if (ch->callee) callee_text(ch->callee, who, sizeof(who));
    if (ch->kind == IRON_OPW_PARAM && (ch->path.decl || ch->path.self)) {
        path_text(&ch->path, what, sizeof(what));
        if (who[0]) snprintf(label, sizeof(label), "`%s` changes `%s`%s", who, what, where);
        else if (given_view(ch))
            snprintf(label, sizeof(label),
                     "the function value is given a writable view and may assign `%s` through it", what);
        else snprintf(label, sizeof(label), "`%s` is changed here", what);
    } else if (ch->kind == IRON_OPW_PARAM) {
        snprintf(label, sizeof(label), "%s%s%s changes a value of this type through a pointer or a handle%s",
                 who[0] ? "`" : "", who[0] ? who : "this", who[0] ? "`" : "", where);
    } else if (ch->kind == IRON_OPW_UNKNOWN) {
        snprintf(label, sizeof(label), "%s%s%s runs a function value, which may change `%s`%s",
                 who[0] ? "`" : "", who[0] ? who : "this call", who[0] ? "`" : "", held, where);
    } else {
        snprintf(label, sizeof(label), "%s%s%s may change `%s`%s", who[0] ? "`" : "",
                 who[0] ? who : "this call", who[0] ? "`" : "", held, where);
    }
    if (vm->loop) {
        /* The list, as the program names it. */
        Path list = vm->hold.path;
        list.depth--;
        /* `l.lines` for the list behind the handle `l.lines`. */
        if (list.depth > 0 && list.steps[list.depth - 1] &&
            strcmp(list.steps[list.depth - 1], "items") == 0 && is_handle(list.types[list.depth - 1]))
            list.depth--;
        path_text(&list, held, sizeof(held));
        if (!name) name = "the loop variable";
        if (how == VIEW_LENT) {
            snprintf(msg, sizeof(msg),
                     "`%s` is an element of `%s` as it sits there, and it is lent to a call that may change that element",
                     name, held);
            snprintf(used, sizeof(used), "`%s` is lent here until the call returns", name);
        } else if (how == VIEW_TASK) {
            snprintf(msg, sizeof(msg),
                     "`%s` is an element of `%s` as it sits there, and that element may be changed while a task reads `%s`",
                     name, held, name);
            snprintf(used, sizeof(used), "the task reads `%s` here, at any time after it is started", name);
        } else if (how == VIEW_NEXT_ROUND) {
            snprintf(msg, sizeof(msg),
                     "`%s` is an element of `%s` as it was when the loop started, and an element may be changed before a later round of the loop reads it",
                     name, held);
            snprintf(used, sizeof(used),
                     "the loop is over an array of fixed size or a bounded vector: the next round reads its element as it was");
            iron_borrow_note_step(c->fn, "origin", vm->hold.expr->span,
                                  "iterated here: the loop variable is the element as it sits in the array");
            iron_borrow_violation_labeled(
                c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, ch->at->span, msg, label,
                use->span, used,
                "make the change after the loop, leave the loop right after the change, or loop"
                " over a `copy()` of the array");
            return;
        } else {
            snprintf(msg, sizeof(msg),
                     "`%s` is an element of `%s` as it sits there, and that element may be changed before this round of the loop is done with `%s`",
                     name, held, name);
            snprintf(used, sizeof(used), "`%s` is read here, after the change", name);
        }
        iron_borrow_note_step(c->fn, "origin", vm->hold.expr->span,
                              "iterated here: the loop variable is the element as it sits in the list");
        iron_borrow_violation_labeled(
            c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, ch->at->span, msg, label,
            use->span, used,
            "finish with the loop variable before the change, copy what is needed first"
            " (`val kept = s.copy()`), or loop over a `copy()` of the list");
        return;
    }
    if (!name) name = "the payload";
    const char *hint = "finish with the payload before the change, or copy what is needed first (`val kept = xs.copy()`)";
    if (how == VIEW_LENT) {
        snprintf(msg, sizeof(msg),
                 "`%s` is the subject of a `match` whose arm reads its payload in place, and `%s` is lent to a call that changes it",
                 held, name);
        snprintf(used, sizeof(used), "`%s` is lent here until the call returns", name);
        hint = "pass a copy of it (`xs.copy()`), or make the change after the `match`";
    } else if (how == VIEW_TASK) {
        snprintf(msg, sizeof(msg),
                 "`%s` is the subject of a `match` whose arm reads its payload in place, and it is changed while a task reads `%s`",
                 held, name);
        snprintf(used, sizeof(used), "the task reads `%s` here, at any time after it is started", name);
        hint = "give the task a copy of what it needs (`val kept = xs.copy()`)";
    } else {
        snprintf(msg, sizeof(msg),
                 "`%s` is the subject of a `match` whose arm reads its payload in place, and it is changed before the arm is done with `%s`",
                 held, name);
        snprintf(used, sizeof(used), "`%s` is read here, after the change", name);
    }
    iron_borrow_note_step(c->fn, "origin", vm->hold.expr->span,
                          "the arm's bindings view the payload of this subject");
    if (always)
        iron_borrow_violation_always(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                     ch->at->span, msg, label, use->span, used, hint);
    else
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                      ch->at->span, msg, label, use->span, used, hint);
}

/* Was the subject of entry `i` replaced (`always`), or may it have been
 * (`checked`), since the entry's binding was read from it? */
static void entry_stale(const ViewFlow *vf, const uint64_t *state, int i, bool *always, bool *checked) {
    const ViewBinding *v = &vf->c->views[i];
    if (v->own) {
        *always = bit_get(state, v->match);
        *checked = bit_get(state + vf->words, v->match);
    } else {
        const uint64_t *planes = state + VIEW_PLANES * vf->words;
        *always = bit_get(planes + vf->ewords, i);
        *checked = bit_get(planes + 2 * vf->ewords, i);
    }
}

/* The view of entry `i` is read at `use`: after the subject was changed? */
static void view_report(Iron_Flow *f, uint64_t *state, int i, const Iron_Node *use,
                        const char *name) {
    ViewFlow *vf = iron_flow_ctx(f);
    int m = vf->c->views[i].match;
    ViewMatch *vm = &vf->c->matches[m];
    bool always, checked;
    entry_stale(vf, state, i, &always, &checked);
    if (!always && !checked) return;
    if (always ? !vm->has_sure : !vm->has_cause) return;
    view_emit(f, m, always, always ? &vm->sure : &vm->cause, use, name, VIEW_READ_AFTER);
}

typedef struct {
    Iron_Flow *f;
    ViewFlow  *vf;
    uint64_t  *state;
    bool       freed;    /* the change is a `free` */
    TaskSite  *task;     /* it is made by the task started there */
    const Iron_Node *far;   /* and that `spawn` is written in a function this call runs */
    bool       of_callee;   /* set when such a task changes what only that function can name */
} ViewSink;

/* The list the subject of match `m` is an element of is changed while an
 * arm that views the payload runs. The list is pinned for that arm, as it
 * is for a `for` loop over it, whether or not the arm reads the payload
 * again: the program would stop here. */
static void view_report_pinned(Iron_Flow *f, int m, const Change *ch) {
    ViewFlow *vf = iron_flow_ctx(f);
    Operands *c = vf->c;
    ViewMatch *vm = &c->matches[m];
    if (!iron_flow_final(f) || vm->reported) return;
    vm->reported = true;
    if (iron_borrow_violation_at(c->fn, IRON_ERR_BORROW_STRUCTURAL, ch->at->span)) return;
    char held[160], what[160], who[160], msg[520], label[520], where[320];
    path_text(&vm->hold.path, held, sizeof(held));
    path_text(&ch->path, what, sizeof(what));
    where[0] = '\0';
    if (ch->cause.line != 0) {
        const char *file = ch->cause.filename ? ch->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)ch->cause.line);
    }
    who[0] = '\0';
    if (ch->callee) callee_text(ch->callee, who, sizeof(who));
    if (who[0]) snprintf(label, sizeof(label), "`%s` changes `%s`%s", who, what, where);
    else snprintf(label, sizeof(label), "`%s` is changed here", what);
    snprintf(msg, sizeof(msg),
             "`%s` is changed while an arm of a `match` on `%s` reads the payload in place",
             what, held);
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                  ch->at->span, msg, label, vm->hold.expr->span,
                                  "the arm's bindings view the payload of this element, and the list is pinned until the arm ends",
                                  "make the change after the `match`; the list cannot lose elements, be replaced or grow past its capacity while the arm runs");
}

static bool same_variable(const Path *p, const Path *q) {
    return (p->self && q->self) ||
           (p->decl && p->decl == q->decl &&
            (!p->root || !q->root || p->root == q->root ||
             (p->root->name && q->root->name && strcmp(p->root->name, q->root->name) == 0)));
}

/* Is `d` a parameter of the function that is checked, or a local `val`
 * bound to one? */
static bool given_function(const Operands *c, const Iron_Node *d) {
    for (int guard = 0; d && d->kind == IRON_NODE_VAL_DECL && guard < 8; guard++) {
        const Iron_ValDecl *vd = (const Iron_ValDecl *)d;
        if (vd->is_global || vd->binding_count > 0 || !vd->init || vd->init->kind != IRON_NODE_IDENT)
            return false;
        const Iron_Symbol *sym = ((const Iron_Ident *)vd->init)->resolved_sym;
        d = sym ? sym->decl_node : NULL;
    }
    if (!d || d->kind != IRON_NODE_PARAM) return false;
    Iron_Node **params;
    int count, recv;
    decl_params(c->fn->decl, &params, &count, &recv);
    for (int i = 0; i < count; i++)
        if (params[i] == d) return true;
    return false;
}

/* Is `d` a `val` bound to a lambda or a function? What that one changes is
 * read with the call that may run it. */
static bool bound_to_function(const Iron_Node *d) {
    if (!d || d->kind != IRON_NODE_VAL_DECL || ((const Iron_ValDecl *)d)->binding_count != 0) return false;
    const Iron_Node *init = ((const Iron_ValDecl *)d)->init;
    return init && (init->kind == IRON_NODE_LAMBDA || val_lambda(init) || val_function(init));
}

/* Is the root of `p` something a caller of the function names: `self`, a
 * parameter, a global? */
static bool caller_names(const Operands *c, const Path *p) {
    if (p->self) return true;
    if (!p->decl) return false;
    if (is_global_decl(p->decl)) return true;
    return p->decl->kind == IRON_NODE_PARAM && given_function(c, p->decl);
}

/* A function or a method of the program whose body says what it does. */
static bool body_is_read(const Iron_Node *callee) {
    if (iron_borrow_decl_is_foreign(callee) || is_stub_function(callee) ||
        iron_borrow_operand_is_signature(callee))
        return false;
    if (callee->kind == IRON_NODE_FUNC_DECL) return ((const Iron_FuncDecl *)callee)->body != NULL;
    if (callee->kind == IRON_NODE_METHOD_DECL) return ((const Iron_MethodDecl *)callee)->body != NULL;
    return false;
}

/* A function of a library stub whose list of changes is `all`, called
 * under a loop: the library cannot name a variable of this program, so
 * what it may change of the element is what the call gives it, the
 * receiver or an argument that is the variable the loop is over, given to
 * a `var` parameter or as a pointer or a handle. What it changes far from
 * that (through a handle it kept, by running a function it kept, in the
 * methods and blocks of the program) the stub lists after `all`, and those
 * entries are read as any others; a stub that says `unlisted`, or one
 * older than format 9, has an `all` that is anything (#2288). */
static bool stub_all_reaches(const Operands *c, const Path *p, const Change *ch) {
    Iron_Node **params, **args;
    int count, recv, argc;
    const Iron_Node *receiver;
    Path q;
    decl_params(ch->callee, &params, &count, &recv);
    call_parts(ch->at, &receiver, &args, &argc);
    if (receiver && path_of(c, c->summaries, receiver, &q) && same_variable(p, &q)) return true;
    for (int k = 0; k < argc; k++) {
        if (!args[k] || !path_of(c, c->summaries, args[k], &q) || !same_variable(p, &q)) continue;
        const Iron_Param *pm = count - recv == argc && params[k + recv] &&
                                       params[k + recv]->kind == IRON_NODE_PARAM
                                   ? (const Iron_Param *)params[k + recv] : NULL;
        const Iron_Type *at = is_expression(args[k]) ? ((const Iron_ExprNode *)args[k])->resolved_type : NULL;
        if (!pm || pm->is_var || pm->is_mut_receiver || !at || is_handle(at)) return true;
    }
    return false;
}

/* Is `binding` declared outside the match or loop `vm`? */
static bool declared_outside(const ViewMatch *vm, Iron_FlowBinding binding) {
    const Iron_Span *in = &vm->match->span, *at = &binding.decl->span;
    if (in->line == 0 || in->end_line == 0 || at->line == 0 || in->filename != at->filename) return true;
    return at->line < in->line || (at->line == in->line && at->col < in->col) ||
           at->line > in->end_line || (at->line == in->end_line && at->col > in->end_col);
}

/* A checked pointer that is read when what it points to is gone stops the
 * program itself. */
static bool stops_itself(Iron_FlowBinding binding) {
    const Iron_Node *d = binding.decl;
    const Iron_Type *t = d->kind == IRON_NODE_VAR_DECL ? ((const Iron_VarDecl *)d)->declared_type
                         : d->kind == IRON_NODE_VAL_DECL ? ((const Iron_ValDecl *)d)->declared_type : NULL;
    t = strip_null(t);
    return t && t->kind == IRON_TYPE_PTR;
}

/* The subject of match `m` is changed by `ch`: `plane` 0, nothing stops
 * the program, 1, it only may be. For the arm's bindings and for whatever
 * is a view of it now. 2: nothing stops the program once the arm that runs
 * is over: for the views that outlive it, or are handed on to one that does. */
static void view_mark(ViewSink *s, int m, int plane, const Change *ch) {
    bool after = plane == 2;
    ViewFlow *vf = s->vf;
    ViewMatch *vm = &vf->c->matches[m];
    uint64_t *bits = s->state + (after ? 5 : plane) * vf->words;
    bool fresh = !(plane == 1 ? vm->has_cause : vm->has_sure);
    if (!bit_get(bits, m)) {
        bit_set(bits, m, true);
        fresh = true;
    }
    uint64_t *held = entry_plane(vf, s->state, 0), *stale = entry_plane(vf, s->state, 1 + plane);
    for (int i = vf->first[m]; i >= 0; i = vf->next[i]) {
        if (!bit_get(held, i) || bit_get(stale, i)) continue;
        if ((after || (plane == 0 && g_named_walk)) && stops_itself(vf->c->views[i].binding)) continue;
        bit_set(stale, i, true);
        fresh = true;
    }
    /* It may be made at any time until the task is awaited: a view that
     * is made meanwhile is held against it as well (view_becomes). */
    if (s->task) bit_set(plane == 1 ? s->task->may : s->task->sure, m, true);
    if (!fresh) return;
    if (plane != 1) {
        vm->sure = *ch;
        vm->has_sure = true;
    } else {
        vm->cause = *ch;
        vm->has_cause = true;
    }
}

static void view_sink(void *ctx, const Change *ch) {
    ViewSink *s = ctx;
    Operands *c = s->vf->c;
    /* A lambda or a function named at the call, which the callee runs: the
     * body of the lambda is read where it is written, and what the
     * function changes far from its arguments was listed with the call. */
    if (ch->kind == IRON_OPW_UNKNOWN && ch->arg_known) return;
    Change here;
    if (s->far) {
        /* Made by a task a called function started: what it names is a
         * global, or that function's own. */
        const Path *p = &ch->path;
        if (ch->kind == IRON_OPW_PARAM && p->handle < 0 &&
            (p->self || (p->root && p->root->sym_kind == IRON_SYM_FIELD) ||
             (p->decl && !is_global_decl(p->decl)))) {
            if (!private_local(p)) s->of_callee = true;
            return;
        }
        /* A function it was given: what the call gives says what that is. */
        if (ch->kind == IRON_OPW_UNKNOWN && ch->fn_decl && ch->fn_decl->kind == IRON_NODE_PARAM) {
            s->of_callee = true;
            return;
        }
        here = *ch;
        if (here.cause.line == 0) here.cause = ch->at->span;
        here.at = s->far;
        here.callee = iron_borrow_call_target(c->summaries, (Iron_Node *)s->far);
        ch = &here;
    }
    bool joined = !ch->impl && ch->callee && iron_borrow_operand_is_signature(ch->callee);
    for (int m = 0; m < (int)arrlen(c->matches); m++) {
        ViewMatch *vm = &c->matches[m];
        /* A call through an interface: a loop reads what each
         * implementation changes, a `match` what the signature's list says. */
        if (vm->loop ? joined : ch->impl || ch->path.covered) continue;
        if (other_kind(&vm->hold, ch)) continue;
        if (!change_hits(c, &vm->hold, ch)) continue;
        const Path *p = &vm->hold.path;
        /* `free h` under `match h`: the match read the value out of the
         * object before; a place inside the object is gone with it. */
        if (s->freed && p->depth == 0) continue;
        if (vm->loop) {
            /* A number, a Bool or a plain enum written into the element
             * frees nothing the variable refers to. A builder that is
             * changed leaves its buffer. */
            const Iron_Type *written = ch->kind == IRON_OPW_PARAM ? end_type(&ch->path) : NULL;
            bool drops = ch->path.drops || drops_alone(written);
            if (written && !owns_memory(written, 0) && !builder_part(written, 0) && !drops)
                continue;
            /* A function value has no `var` parameter (E0395): a place it
             * is given by value is not replaced through the argument. */
            if (ch->kind == IRON_OPW_PARAM && ch->given) continue;
            /* A function value that is run reaches a global, and a local
             * that a closure or a pointer of this function shares. Whether
             * it reaches a list behind `self`, a `var` parameter, a pointer
             * or a handle is not known here, and a loop over such a list
             * that runs the functions kept in it, or beside it, is how
             * handlers and rules are written: not followed, as for the
             * operands of the call that runs one (later_sink; "Not
             * followed" in BORROW-CHECK.md). */
            if (ch->kind == IRON_OPW_UNKNOWN && !is_mutable_global(p) && !is_shared_local(c, p))
                continue;
            /* A function this function was given: the call that gives it
             * is where what it changes is known, and the loop it runs in
             * is held there (borrow_structural.c, #1723). */
            if (ch->kind == IRON_OPW_UNKNOWN && given_function(c, ch->fn_decl)) continue;
            /* (A stub that states nothing for the function is not known
             * to be the library's own account: anything.) */
            if (ch->kind == IRON_OPW_ALL && ch->listed && ch->callee && ch->at &&
                is_stub_function(ch->callee) && !stub_all_reaches(c, p, ch))
                continue;
            /* Two names the callers of this function can tell apart or
             * not (its receiver, a parameter, a global), and a change made
             * here or by a function whose body is read: the rule of #1538
             * lists it as a clash of this function and reports the call
             * that gives one place for both. */
            if (ch->kind == IRON_OPW_PARAM && !same_variable(p, &ch->path) &&
                caller_names(c, p) && caller_names(c, &ch->path) &&
                (!ch->callee || (!ch->impl && body_is_read(ch->callee))))
                continue;
            /* With the borrow checker only, whoever makes the change: the
             * body of the loop is read by the rule of #1538, on every
             * build. */
            /* In a round of a loop that walks a copy of its array: the
             * rounds after this one read the element as it was. (A value
             * that only has a `drop` block is read by them as it was too,
             * and the program stops only when its element is still to come.
             * Which element is changed is not known here, and a loop that
             * renews the one it has finished with is correct: not followed.) */
            if (vm->hold.round_copied && !drops && bit_get(s->state + 2 * s->vf->words, m)) {
                bit_set(s->state + 4 * s->vf->words, m, true);
                if (!vm->has_cause) {
                    vm->cause = *ch;
                    vm->has_cause = true;
                }
            }
            if (vm->task_use && bit_get(s->state + 3 * s->vf->words, m))
                view_emit(s->f, m, false, ch, vm->task_use,
                          ((const Iron_Ident *)vm->task_use)->name, VIEW_TASK);
            view_mark(s, m, 1, ch);
            continue;
        }
        /* The same variable, by name or through a callee that was given
         * it: the subject is replaced. Anything else may be. (Of two places
         * that are deeper than the steps that are kept, and the same up to
         * there, one is taken to be the other: nothing else stops the arm
         * from reading what was freed, #1738.) */
        bool sure = ch->kind == IRON_OPW_PARAM && steps_known(p) && steps_known(&ch->path) &&
                    same_variable(p, &ch->path);
        /* The list the subject is an element of, or a place around that
         * list: pinned for the match. */
        bool pinned = sure && vm->list_steps >= 0 && ch->path.depth <= vm->list_steps &&
                      !ch->path.cut &&
                      /* (Cut in the list of a callee: it may lie past the list.) */
                      !(ch->path.opaque && ch->path.depth >= IRON_OPERAND_GROWN);
        if (pinned && bit_get(s->state + 2 * s->vf->words, m)) {
            view_report_pinned(s->f, m, ch);
            /* A task may as well do it when the arm is over. */
            if (s->task) view_mark(s, m, ch->path.adds ? 1 : 2, ch);
            continue;
        }
        /* A function value of an origin the code does not show, and a
         * variable others can reach: under a plain view of it that is an
         * error of every build, and here nothing is kept once the arm is
         * over. (A function this one was given: its callers know, #3089.) */
        if (ch->kind == IRON_OPW_UNKNOWN && !ch->filled_by_caller && !given_function(c, ch->fn_decl) &&
            !bound_to_function(ch->fn_decl) && (is_mutable_global(p) || is_shared_local(c, p))) {
            bool was = g_named_walk;
            g_named_walk = true;
            view_mark(s, m, 1, ch);
            view_mark(s, m, bit_get(s->state + 2 * s->vf->words, m) ? 2 : 0, ch);
            g_named_walk = was;
            continue;
        }
        /* No arm of the match runs, so no pin is left, and what still
         * views the payload was kept past the arm (#3013). A list that is
         * only added to moves its elements and frees none: the payload's
         * own buffer stays where it is. */
        bool stops = !sure || (pinned && ch->path.adds);
        if (vm->task_use && bit_get(s->state + 3 * s->vf->words, m))
            view_emit(s->f, m, sure && !pinned, ch, vm->task_use,
                      ((const Iron_Ident *)vm->task_use)->name, VIEW_TASK);
        if (!stops && g_named_walk && !s->task && bit_get(s->state + 2 * s->vf->words, m)) {
            view_mark(s, m, 1, ch);
            view_mark(s, m, 2, ch);
            continue;
        }
        view_mark(s, m, stops ? 1 : 0, ch);
    }
}

/* Can a change made by `n` matter to a view? The variable of a `for` loop
 * is read in the body of its loop only, unless a task has it: a node
 * outside every such loop is not asked what it changes, which for a call
 * is the list of its callee and of what that calls. */
static bool view_changes_wanted(const ViewFlow *vf, const Iron_Node *n, bool *loops) {
    const Operands *c = vf->c;
    bool wanted = false;
    *loops = false;
    for (int m = 0; m < (int)arrlen(c->matches); m++) {
        const ViewMatch *vm = &c->matches[m];
        if (!vm->loop) {
            wanted = true;
            continue;
        }
        const Iron_Span *in = &vm->match->span, *at = &n->span;
        if (vm->task_use || in->line == 0 || in->end_line == 0 || at->line == 0 ||
            in->filename != at->filename ||
            ((at->line > in->line || (at->line == in->line && at->col >= in->col)) &&
             (at->line < in->end_line || (at->line == in->end_line && at->col <= in->end_col)))) {
            *loops = true;
            return true;
        }
    }
    return wanted;
}

static void view_changes_by(Iron_Flow *f, uint64_t *state, Iron_Node *n, TaskSite *task) {
    ViewFlow *vf = iron_flow_ctx(f);
    bool loops;
    if (!view_changes_wanted(vf, n, &loops)) return;
    ViewSink s = { f, vf, state, false, task, NULL, false };
    bool was = g_view_walk, was_loop = g_loop_walk;
    g_view_walk = true;
    g_loop_walk = loops;
    node_changes(vf->c, vf->c->summaries, n, view_sink, &s);
    g_view_walk = was;
    g_loop_walk = was_loop;
}

static void view_changes(Iron_Flow *f, uint64_t *state, Iron_Node *n) {
    view_changes_by(f, state, n, NULL);
}

static bool view_any(const ViewFlow *vf, const uint64_t *state) {
    for (int i = 0; i < 2 * vf->words; i++)
        if (state[i]) return true;
    const uint64_t *stale = state + VIEW_PLANES * vf->words + vf->ewords;
    for (int i = 0; i < 2 * vf->ewords; i++)
        if (stale[i]) return true;
    return false;
}

/* An operand of `n` that is read out of a view: the operation uses it
 * when it runs, after every operand was evaluated. */
/* The views `operand` is read out of or made from and still refers to once
 * it is evaluated (view_roots): a number or a truth value read out of a
 * view is a value of its own from then on. */
static const Iron_Node **held_views(const Operands *c, const Iron_Node *operand) {
    if (!operand || arrlen(c->views) == 0) return NULL;
    const Iron_Type *t = strip_null(expr_type(operand));
    if (t && (t->kind == IRON_TYPE_BOOL || iron_type_is_numeric(t) ||
              (t->kind == IRON_TYPE_ENUM && t->enu.decl && !t->enu.decl->has_payloads)))
        return NULL;
    return view_roots(c, operand);
}

/* An operand that reads no view when the call runs: a variable the callee
 * assigns before it reads it, a lambda it runs before it changes anything. */
static bool operand_is_free(const ViewFlow *vf, const Iron_Node *operand) {
    if (!operand) return true;
    if (operand->kind == IRON_NODE_IDENT) return hmgeti(vf->c->replaced, operand) >= 0;
    for (int i = 0; operand->kind == IRON_NODE_LAMBDA && i < (int)arrlen(vf->early); i++)
        if (vf->early[i] == operand) return true;
    return false;
}

static void view_operand(Iron_Flow *f, uint64_t *state, const Iron_Node *operand) {
    ViewFlow *vf = iron_flow_ctx(f);
    if (operand_is_free(vf, operand)) return;
    const Iron_Node **roots = held_views(vf->c, operand);
    /* (Each subject each name is a view of.) */
    for (int k = 0; k < (int)arrlen(roots); k++)
        for (int i = view_next(vf->c, roots[k], 0); i >= 0; i = view_next(vf->c, roots[k], i + 1))
            view_report(f, state, i, roots[k], ((const Iron_Ident *)roots[k])->name);
    arrfree(roots);
}

/* The operands `n` uses when it runs, each given to `operand`. */
static void operands_used(const Operands *c, Iron_Flow *f, uint64_t *state, Iron_Node *n,
                          void (*operand)(Iron_Flow *f, uint64_t *state, const Iron_Node *e)) {
    switch ((int)n->kind) {
        case IRON_NODE_IDENT:
            operand(f, state, n);
            break;
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT: {
            Iron_Node **args;
            int argc;
            const Iron_Node *receiver;
            call_parts(n, &receiver, &args, &argc);
            /* A positional construction stores a copy of each value, taken
             * when it is read (check_call_in). */
            if (!iron_borrow_call_target(c->summaries, n)) {
                if (n->kind == IRON_NODE_CONSTRUCT) break;
                if (n->kind == IRON_NODE_METHOD_CALL && ((const Iron_MethodCallExpr *)n)->is_memberwise)
                    break;
                if (n->kind == IRON_NODE_CALL) {
                    const Iron_CallExpr *ce = (const Iron_CallExpr *)n;
                    const Iron_Symbol *sym = ce->callee && ce->callee->kind == IRON_NODE_IDENT
                                                 ? ((const Iron_Ident *)ce->callee)->resolved_sym : NULL;
                    if (sym && sym->sym_kind == IRON_SYM_TYPE && !ce->desugared) break;
                }
            }
            if (n->kind == IRON_NODE_CALL) operand(f, state, ((const Iron_CallExpr *)n)->callee);
            operand(f, state, receiver);
            for (int i = 0; i < argc; i++) operand(f, state, args[i]);
            break;
        }
        case IRON_NODE_BINARY:
            operand(f, state, ((const Iron_BinaryExpr *)n)->left);
            operand(f, state, ((const Iron_BinaryExpr *)n)->right);
            break;
        case IRON_NODE_INTERP_STRING: {
            const Iron_InterpString *is = (const Iron_InterpString *)n;
            for (int i = 0; i < is->part_count; i++) operand(f, state, is->parts[i]);
            break;
        }
        case IRON_NODE_INDEX:
            operand(f, state, ((const Iron_IndexExpr *)n)->object);
            break;
        case IRON_NODE_SLICE:
            operand(f, state, ((const Iron_SliceExpr *)n)->object);
            break;
        case IRON_NODE_ASSIGN:
            /* A compound assignment reads its place when it runs, and a
             * place under a view is read through it; a variable that is
             * given another value is not read. */
            if (((const Iron_AssignStmt *)n)->op != IRON_TOK_ASSIGN || !((const Iron_AssignStmt *)n)->target ||
                ((const Iron_AssignStmt *)n)->target->kind != IRON_NODE_IDENT)
                operand(f, state, ((const Iron_AssignStmt *)n)->target);
            operand(f, state, ((const Iron_AssignStmt *)n)->value);
            break;
        default:
            break;
    }
}

static void view_uses(Iron_Flow *f, uint64_t *state, Iron_Node *n) {
    ViewFlow *vf = iron_flow_ctx(f);
    if (!view_any(vf, state)) return;
    operands_used(vf->c, f, state, n, view_operand);
}

/* A view given to a call that changes the subject: the callee's parameter
 * refers to the payload until the call returns, as an argument read out
 * of the subject itself would (the rule for operands above). */
static void view_lent(Iron_Flow *f, uint64_t *state, const uint64_t *before, const Iron_Node *operand) {
    ViewFlow *vf = iron_flow_ctx(f);
    if (operand_is_free(vf, operand)) return;
    const Iron_Node **roots = held_views(vf->c, operand);
    /* (Each subject each name is a view of.) */
    for (int k = 0; k < (int)arrlen(roots); k++) {
        for (int i = view_next(vf->c, roots[k], 0); i >= 0; i = view_next(vf->c, roots[k], i + 1)) {
            bool always, checked, was_always, was_checked;
            entry_stale(vf, state, i, &always, &checked);
            entry_stale(vf, before, i, &was_always, &was_checked);
            always = always && !was_always;
            checked = checked && !was_checked;
            int m = vf->c->views[i].match;
            const ViewMatch *vm = &vf->c->matches[m];
            if ((!always && !checked) || (always ? !vm->has_sure : !vm->has_cause)) continue;
            view_emit(f, m, always, always ? &vm->sure : &vm->cause, roots[k],
                      ((const Iron_Ident *)roots[k])->name, VIEW_LENT);
        }
    }
    arrfree(roots);
}

/* The entries of the views that `source` is made of, for each name in it
 * (view_roots): added to `*out` (stb_ds). */
static void source_entries(const Operands *c, const Iron_Node *source, int **out) {
    const Iron_Node **roots = source ? view_roots(c, source) : NULL;
    for (int k = 0; k < (int)arrlen(roots); k++)
        for (int i = view_next(c, roots[k], 0); i >= 0; i = view_next(c, roots[k], i + 1))
            arrput(*out, i);
    arrfree(roots);
}

/* The entries of what the loop `fs` is over. */
static const char HEADER_NAME[] = "(for)";
static void header_entries(const Operands *c, const Iron_Node *fs, int **out) {
    Iron_FlowBinding b = { fs, HEADER_NAME };
    for (int i = view_entry_next(c, b, 0); i >= 0; i = view_entry_next(c, b, i + 1)) arrput(*out, i);
}

/* `binding` is given a value made of the views of the entries `from`: it
 * is a view of what they are views of, as they are now. `replaces`: and
 * of nothing else. */
static void view_becomes(ViewFlow *vf, uint64_t *state, Iron_FlowBinding binding, const int *from,
                         bool replaces) {
    const Operands *c = vf->c;
    uint64_t *held = entry_plane(vf, state, 0);
    uint64_t *planes[3] = { entry_plane(vf, state, 1), entry_plane(vf, state, 2), entry_plane(vf, state, 3) };
    /* (The value may be made of the variable itself: `v = v.slice(1, 2)`.) */
    typedef struct { int entry; bool held, always, checked, after; } Now;
    Now *now = NULL;
    for (int e = view_entry_next(c, binding, 0); e >= 0; e = view_entry_next(c, binding, e + 1)) {
        if (c->views[e].own) continue;
        int m = c->views[e].match;
        Now x = { e, false, false, false, false };
        bool outlives = declared_outside(&c->matches[m], binding);
        /* A task that is running may replace the subject after the arm. */
        bool sure = false, may = false;
        if (vf->swords && outlives)
            for (int k = 0; k < (int)arrlen(vf->sites); k++) {
                if (!bit_get(site_plane(vf, state, 0), k)) continue;
                sure |= bit_get(vf->sites[k].sure, m);
                may |= bit_get(vf->sites[k].may, m);
            }
        for (int k = 0; k < (int)arrlen(from); k++) {
            int i = from[k];
            if (c->views[i].match != m || (!c->views[i].own && !bit_get(held, i))) continue;
            bool always, checked;
            entry_stale(vf, state, i, &always, &checked);
            x.held = true;
            /* (In the arm it is read as the arm's own binding is.) */
            bool runs = bit_get(state + 2 * vf->words, m);
            x.always |= always || (sure && !runs);
            x.after |= sure && runs && !stops_itself(binding);
            x.checked |= checked || may;
            x.after |= !stops_itself(binding) && (c->views[i].own ? bit_get(state + 5 * vf->words, m) : bit_get(planes[2], i));
        }
        arrput(now, x);
    }
    for (int k = 0; k < (int)arrlen(now); k++) {
        int e = now[k].entry;
        if (now[k].held || replaces) bit_set(held, e, now[k].held);
        if (now[k].always || replaces) bit_set(planes[0], e, now[k].always);
        if (now[k].checked || replaces) bit_set(planes[1], e, now[k].checked);
        if (now[k].after || replaces) bit_set(planes[2], e, now[k].after);
    }
    arrfree(now);
}

static void view_made(ViewFlow *vf, uint64_t *state, Iron_FlowBinding binding,
                      const Iron_Node *source, bool replaces) {
    if (view_entry_next(vf->c, binding, 0) < 0) return;
    int *from = NULL;
    source_entries(vf->c, source, &from);
    view_becomes(vf, state, binding, from, replaces);
    arrfree(from);
}

/* ── A lambda the callee runs before it changes anything (#3019) ──────────
 *
 * A lambda given to a call reads the views it names when the callee runs
 * it. `func each(a: func() -> Void, b: func() -> Void) { a() b() }` runs
 * `a` first: what `b` changes was read before. That is read off the body of
 * the callee: the parameter is only called, or handed to a function of
 * which the same is true, and on no path does anything come before that
 * may change the subject of a view of the function that makes the call. */
typedef struct LateRun {
    Operands         c;
    const Iron_Node *param;
    bool             late;
    int              depth;
    const struct LateRun *of;   /* the reading that asks this one, or NULL */
    const Operands  *views;     /* the function whose views the lambda names */
    const Iron_Node *call;      /* the call in `of`, or in that function, of `c.fn` */
} LateRun;

typedef struct { const LateRun *run; const Operands *views; bool hit; } LateSink;
static void late_sink(void *ctx, const Change *ch);

static bool runs_late(const Iron_BorrowSummaries *table, const Iron_Node *callee,
                      const Iron_Node *param, const LateRun *of, const Operands *views,
                      const Iron_Node *call);

static bool names_param(const LateRun *l, const Iron_Node *e) {
    return e && e->kind == IRON_NODE_IDENT && iron_flow_ident_binding(e).decl == l->param;
}

/* Is `n` a call that runs the parameter, or hands it to a function that
 * runs it before it changes anything? */
static bool runs_param(LateRun *l, Iron_Node *n) {
    if (n->kind == IRON_NODE_CALL && names_param(l, ((const Iron_CallExpr *)n)->callee)) return true;
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    for (int i = 0; i < argc; i++)
        if (names_param(l, args[i])) return true;
    return false;
}

static bool late_inside_visit(Iron_Visitor *v, Iron_Node *n) {
    LateRun *l = v->ctx;
    if (names_param(l, n)) l->late = true;
    return !l->late;
}

static bool late_uses_visit(Iron_Visitor *v, Iron_Node *n) {
    LateRun *l = v->ctx;
    if (l->late) return false;
    if (names_param(l, n)) {
        l->late = true;     /* kept, returned, compared: not followed */
        return false;
    }
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) {
        /* When it runs is not followed: it may not name the parameter. */
        Iron_Visitor in = { l, late_inside_visit, NULL };
        iron_ast_walk(n, &in);
        return false;
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL) return true;
    Iron_Node **args, **params = NULL;
    int argc, count = 0, recv = 0;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    if (receiver) iron_ast_walk((Iron_Node *)receiver, v);
    const Iron_Node *callee = iron_borrow_call_target(l->c.summaries, n);
    if (callee) decl_params(callee, &params, &count, &recv);
    if (n->kind == IRON_NODE_CALL && !names_param(l, ((const Iron_CallExpr *)n)->callee) &&
        ((const Iron_CallExpr *)n)->callee)
        iron_ast_walk(((const Iron_CallExpr *)n)->callee, v);
    int given = 0;
    for (int i = 0; i < argc && !l->late; i++) {
        if (!names_param(l, args[i])) {
            if (args[i]) iron_ast_walk(args[i], v);
        } else if (given++ > 0 || !callee || count - recv != argc || !params[recv + i] ||
                   runs_late(l->c.summaries, callee, params[recv + i], l, l->views, n)) {
            l->late = true;
        }
    }
    return false;
}

static void late_init(Iron_Flow *f, void *state) { (void)f; *(uint64_t *)state = 0; }
static void late_copy(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    *(uint64_t *)dst = *(const uint64_t *)src;
}
static bool late_join(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    uint64_t was = *(uint64_t *)dst;
    *(uint64_t *)dst |= *(const uint64_t *)src;
    return *(uint64_t *)dst != was;
}

/* The argument the call `call` of `callee` gives for its parameter `d`. */
static const Iron_Node *argument_for(const Iron_Node *call, const Iron_Node *callee, const Iron_Node *d) {
    Iron_Node **params, **args;
    int count, recv, argc;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv);
    call_parts(call, &receiver, &args, &argc);
    for (int i = recv; count - recv == argc && i < count; i++)
        if (params[i] == d) return args[i - recv];
    return NULL;
}

/* A change made in the callee before it runs the lambda, as the function
 * that names the views sees it: may it reach the subject of one? */
static void late_sink(void *ctx, const Change *ch) {
    LateSink *s = ctx;
    /* (Named where it is given: what it does is listed beside this.) */
    if (s->hit || (ch->kind == IRON_OPW_UNKNOWN && ch->arg_known)) return;
    const LateRun *l = s->run;
    if (!l) {
        for (int m = 0; m < (int)arrlen(s->views->matches) && !s->hit; m++)
            s->hit = !other_kind(&s->views->matches[m].hold, ch) &&
                     change_hits(s->views, &s->views->matches[m].hold, ch);
        return;
    }
    const Operands *outer = l->of ? &l->of->c : l->views;
    const Iron_Node *callee = l->c.fn->decl;
    LateSink up = { l->of, l->views, false };
    if (ch->kind == IRON_OPW_UNKNOWN && ch->fn_decl && ch->fn_decl->kind == IRON_NODE_PARAM) {
        const Iron_Node *fn = argument_for(l->call, callee, ch->fn_decl);
        const Iron_Node *lambda = !fn ? NULL : fn->kind == IRON_NODE_LAMBDA ? fn : val_lambda(fn);
        const Iron_Node *named = fn && !lambda ? val_function(fn) : NULL;
        if (lambda) lambda_changes(outer, outer->summaries, lambda, late_sink, &up);
        else if (named) callee_changes(outer, outer->summaries, l->call, named, true, late_sink, &up);
        else emit_unknown(late_sink, &up, l->call, callee, (Iron_Span){0}, fn);
    } else {
        Iron_OperandWrite *found = NULL;
        WriteSink w = { outer->summaries, callee, &found };
        write_sink(&w, ch);
        write_changes(outer, outer->summaries, l->call, callee, found, (int)arrlen(found), false,
                      late_sink, &up);
        arrfree(found);
    }
    s->hit = up.hit;
}

/* What `n` changes, a lambda it runs included, which the view rule reads
 * where it is written. */
static void changes_told(const Operands *c, Iron_Node *n, ChangeSink sink, void *ctx) {
    bool was = g_view_walk, was_later = g_later_walk;
    g_view_walk = false;
    g_later_walk = true;
    node_changes(c, c->summaries, n, sink, ctx);
    g_view_walk = was;
    g_later_walk = was_later;
}

static void late_node(Iron_Flow *f, void *state, Iron_Node *n) {
    LateRun *l = iron_flow_ctx(f);
    bool call = n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL;
    bool runs = call && runs_param(l, n);
    if (runs && *(uint64_t *)state) l->late = true;
    /* What the parameter itself changes is read where it is written. */
    if (runs && n->kind == IRON_NODE_CALL && names_param(l, ((const Iron_CallExpr *)n)->callee)) return;
    LateSink s = { l, l->views, false };
    changes_told(&l->c, n, late_sink, &s);
    if (s.hit) *(uint64_t *)state = 1;
}

static void late_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    if (n->kind == IRON_NODE_ASSIGN) late_node(f, state, n);
    else if (n->kind == IRON_NODE_FREE || n->kind == IRON_NODE_SPAWN) *(uint64_t *)state = 1;
}

/* The end of a block runs the `drop` blocks of its locals. */
static void late_scope_exit(Iron_Flow *f, void *state, const Iron_Node *scope,
                            const Iron_FlowBinding *locals, int count, Iron_FlowExitKind kind) {
    LateRun *l = iron_flow_ctx(f);
    LateSink s = { l, l->views, false };
    (void)kind;
    for (int i = 0; i < count; i++) {
        const Iron_Node *d = locals[i].decl, *init;
        const Iron_Type *t;
        if (d->kind == IRON_NODE_VAL_DECL) {
            t = ((const Iron_ValDecl *)d)->declared_type;
            init = ((const Iron_ValDecl *)d)->init;
        } else if (d->kind == IRON_NODE_VAR_DECL) {
            t = ((const Iron_VarDecl *)d)->declared_type;
            init = ((const Iron_VarDecl *)d)->init;
        } else {
            continue;   /* the variable of a loop or of an arm owns nothing */
        }
        if (!t && init && is_expression(init)) t = ((const Iron_ExprNode *)init)->resolved_type;
        if (!t ? iron_borrow_operand_any_blocks() : blocks_open(t)) s.hit = true;
        const Iron_Node **blocks = t ? blocks_of(t) : NULL;
        for (int k = 0; k < (int)arrlen(blocks); k++)
            callee_changes(&l->c, l->c.summaries, scope, blocks[k], true, late_sink, &s);
    }
    if (s.hit) *(uint64_t *)state = 1;
}

static Iron_FlowClosureAction late_closure(Iron_Flow *f, void *state, Iron_Node *node,
                                           Iron_FlowClosureKind kind) {
    (void)f; (void)state; (void)node;
    /* (A lambda does not name the parameter: late_uses_visit.) */
    return kind == IRON_FLOW_CLOSURE_PARALLEL_FOR ? IRON_FLOW_CLOSURE_INLINE : IRON_FLOW_CLOSURE_SKIP;
}

/* Does the call `call` of `callee`, in its own body, give it what it was
 * given itself, numbers and texts aside? */
static bool same_arguments(const Iron_Node *call, const Iron_Node *callee) {
    Iron_Node **params, **args;
    int count, recv, argc;
    const Iron_Node *receiver;
    decl_params(callee, &params, &count, &recv);
    call_parts(call, &receiver, &args, &argc);
    if (receiver || recv > 0 || count != argc) return false;
    for (int i = 0; i < count; i++) {
        if (!params[i] || params[i]->kind != IRON_NODE_PARAM || !args[i]) return false;
        const Iron_Param *pm = (const Iron_Param *)params[i];
        const Iron_Type *t = pm->resolved_type;
        if (!pm->is_var && t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL ||
                                 t->kind == IRON_TYPE_STRING))
            continue;
        if (args[i]->kind != IRON_NODE_IDENT || iron_flow_ident_binding(args[i]).decl != params[i])
            return false;
    }
    return true;
}

/* May `callee` run its parameter `param` after it, or something it runs,
 * may have changed the subject of a view of `views`? True when that is not known. */
static bool runs_late(const Iron_BorrowSummaries *table, const Iron_Node *callee,
                      const Iron_Node *param, const LateRun *of, const Operands *views,
                      const Iron_Node *call) {
    /* A function that hands the parameter on to itself, with everything it
     * can make a change through: that run of it is as this one, and what it
     * changes comes after it. */
    if (of && of->param == param && same_arguments(call, callee)) return false;
    int depth = of ? of->depth + 1 : 0;
    if (depth > 4 || !callee || !param || param->kind != IRON_NODE_PARAM || !body_is_read(callee) ||
        ((const Iron_Param *)param)->is_var)
        return true;
    LateRun l;
    memset(&l, 0, sizeof(l));
    Iron_BorrowFunc fn;
    memset(&fn, 0, sizeof(fn));
    fn.decl = callee;
    l.c.fn = &fn;
    l.c.summaries = table;
    l.param = param;
    l.depth = depth;
    l.of = of;
    l.views = views;
    l.call = call;
    const Iron_Node *body = callee->kind == IRON_NODE_FUNC_DECL
                                ? ((const Iron_FuncDecl *)callee)->body
                                : ((const Iron_MethodDecl *)callee)->body;
    Iron_Visitor uses = { &l, late_uses_visit, NULL };
    iron_ast_walk((Iron_Node *)body, &uses);
    if (!l.late) {
        Iron_Arena scratch = iron_arena_create(4096);
        l.c.arena = &scratch;
        Iron_FlowClient client;
        memset(&client, 0, sizeof(client));
        client.ctx = &l;
        client.state_size = sizeof(uint64_t);
        client.init = late_init;
        client.copy = late_copy;
        client.join = late_join;
        client.expr = late_node;
        client.stmt = late_stmt;
        client.scope_exit = late_scope_exit;
        client.closure = late_closure;
        if (!iron_flow_run(&client, (Iron_Node *)callee, &scratch, NULL)) l.late = true;
        iron_arena_free(&scratch);
    }
    hmfree(l.c.shared_locals);
    return l.late;
}

static bool later_args_visit(Iron_Visitor *v, Iron_Node *n) {
    LateSink *s = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || s->hit) return false;
    if (n->kind == IRON_NODE_AWAIT || !is_expression(n)) s->hit = true;
    else changes_told(s->views, n, late_sink, s);
    return !s->hit;
}

/* The lambdas among the arguments of the call `n` that name a view and
 * that the callee runs before it changes anything. */
static void early_lambdas(ViewFlow *vf, const Iron_Node *n) {
    Iron_Node **args, **params = NULL;
    int argc, count = 0, recv = 0;
    const Iron_Node *receiver, *callee = NULL;
    call_parts(n, &receiver, &args, &argc);
    for (int i = 0; i < argc; i++) {
        if (!args[i] || args[i]->kind != IRON_NODE_LAMBDA) continue;
        /* What a later argument changes is changed before the call. (A
         * lambda among them changes nothing until it is run.) */
        const Iron_Node **roots = view_roots(vf->c, args[i]);
        bool names = arrlen(roots) > 0;
        arrfree(roots);
        if (!names) continue;
        LateSink later = { NULL, vf->c, false };
        Iron_Visitor changes = { &later, later_args_visit, NULL };
        for (int j = i + 1; j < argc && !later.hit; j++)
            if (args[j]) iron_ast_walk(args[j], &changes);
        if (later.hit) continue;
        if (!callee) {
            callee = iron_borrow_call_target(vf->c->summaries, (Iron_Node *)n);
            if (!callee) return;
            decl_params(callee, &params, &count, &recv);
            if (count - recv != argc) return;
        }
        ptrdiff_t at = hmgeti(vf->late, args[i]);
        bool late = at >= 0 ? vf->late[at].value
                            : runs_late(vf->c->summaries, callee, params[recv + i], NULL, vf->c, n);
        if (at < 0) hmput(vf->late, (const Iron_Node *)args[i], late);
        if (!late) arrput(vf->early, (const Iron_Node *)args[i]);
    }
}

/* ── The tasks that are still running (#3019) ───────────────────────────────
 *
 * What a task changes is changed at any time until it is awaited, so a view
 * that is made meanwhile and outlives its arm is held against it too. A
 * task may be started by a function that is called: `func bg() {
 * spawn("t") { slow() } }`. */
typedef struct {
    const Iron_Node *key;
    struct {
        const Iron_Node **left;     /* stb_ds: the tasks its body starts and does not await */
        const Iron_Node **runs;     /* stb_ds: the functions it names or calls */
        bool              none;     /* no function it reaches leaves a task running */
    } value;
} TaskFacts;
static _Thread_local TaskFacts *g_task_facts;

static void forget_tasks(void) {
    arrfree(g_lambdas_read);
    g_lambdas_read = NULL;
    for (int i = 0; i < (int)hmlen(g_task_facts); i++) {
        arrfree(g_task_facts[i].value.left);
        arrfree(g_task_facts[i].value.runs);
    }
    hmfree(g_task_facts);
    g_task_facts = NULL;
}

typedef struct {
    const Iron_BorrowSummaries *table;
    const Iron_Node  *root;     /* the function, lambda or task that is read */
    const Iron_Node  *handle;   /* the `val` whose value is read */
    const Iron_Node **left, **runs;
} TaskScan;

static bool task_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    TaskScan *t = v->ctx;
    const Iron_Node *root = t->root;
    if (n->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)n)->init &&
        ((const Iron_ValDecl *)n)->init->kind == IRON_NODE_SPAWN) {
        t->handle = n;
    } else if (n->kind == IRON_NODE_SPAWN || n->kind == IRON_NODE_LAMBDA) {
        if (n->kind == IRON_NODE_SPAWN) {
            const Iron_Node *h = t->handle && ((const Iron_ValDecl *)t->handle)->init == n ? t->handle : NULL;
            if (!h || !iron_borrow_task_awaited((Iron_Node *)root, n, h, NULL)) arrput(t->left, n);
        }
        Iron_Node *body = n->kind == IRON_NODE_SPAWN ? ((const Iron_SpawnStmt *)n)->body
                                                     : ((const Iron_LambdaExpr *)n)->body;
        t->root = n;
        if (body) iron_ast_walk(body, v);
        t->root = root;
        return false;
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
               n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node *callee = iron_borrow_call_target(t->table, n);
        if (callee) arrput(t->runs, callee);
        iron_borrow_operand_implementations(t->table, callee, &t->runs);
    } else if (n->kind == IRON_NODE_IDENT) {
        const Iron_Node *named = val_function(n), *kept = named ? NULL : val_lambda(n);
        if (named) arrput(t->runs, named);
        if (kept) arrput(t->runs, kept);
    }
    return true;
}

static ptrdiff_t task_facts(const Iron_BorrowSummaries *table, const Iron_Node *fn) {
    ptrdiff_t at = hmgeti(g_task_facts, fn);
    if (at >= 0) return at;
    TaskFacts x;
    memset(&x, 0, sizeof(x));
    x.key = fn;
    Iron_Node *body = fn->kind == IRON_NODE_FUNC_DECL     ? ((const Iron_FuncDecl *)fn)->body
                      : fn->kind == IRON_NODE_METHOD_DECL ? ((const Iron_MethodDecl *)fn)->body
                      : fn->kind == IRON_NODE_LAMBDA      ? ((const Iron_LambdaExpr *)fn)->body : NULL;
    if (body) {
        TaskScan t = { table, fn, NULL, NULL, NULL };
        Iron_Visitor v = { &t, task_scan_visit, NULL };
        iron_ast_walk(body, &v);
        x.value.left = t.left;
        x.value.runs = t.runs;
    }
    hmputs(g_task_facts, x);
    return hmgeti(g_task_facts, fn);
}

/* The tasks that running `fns` leaves behind, added to `*out`. */
static void tasks_left(const Iron_BorrowSummaries *table, const Iron_Node **fns, const Iron_Node ***out) {
    struct { const Iron_Node *key; char value; } *seen = NULL;
    const Iron_Node **todo = NULL;
    int before = (int)arrlen(*out);
    for (int i = 0; i < (int)arrlen(fns); i++) arrput(todo, fns[i]);
    while (arrlen(todo) > 0) {
        const Iron_Node *fn = arrpop(todo);
        if (!fn || hmgeti(seen, fn) >= 0) continue;
        hmput(seen, fn, 1);
        ptrdiff_t at = task_facts(table, fn);
        if (g_task_facts[at].value.none) continue;
        for (int i = 0; i < (int)arrlen(g_task_facts[at].value.left); i++)
            arrput(*out, g_task_facts[at].value.left[i]);
        for (int i = 0; i < (int)arrlen(g_task_facts[at].value.runs); i++)
            arrput(todo, g_task_facts[at].value.runs[i]);
    }
    /* None of what was met leaves one: asked once. */
    for (int i = 0; (int)arrlen(*out) == before && i < (int)hmlen(seen); i++) {
        ptrdiff_t at = hmgeti(g_task_facts, seen[i].key);
        g_task_facts[at].value.none = true;
    }
    arrfree(todo);
    hmfree(seen);
}

typedef struct {
    const Iron_Node *given;     /* what every `return` so far gives: a `spawn` or a call; NULL: none */
    int              loops;
    bool             other;     /* a `return` of something else */
} GivenTask;

/* The `spawn` or call whose handle `e` is: a name of it, or `h.take()`.
 * NULL when it goes through one of `vars`, or with `vals` any `var`. */
static const Iron_Node *handle_origin(const Iron_Node *e, const Iron_Node **vars, bool vals) {
    for (int hop = 0; e && hop < 64; hop++) {
        if (e->kind == IRON_NODE_SPAWN) return e;
        if (e->kind == IRON_NODE_METHOD_CALL) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            if (mc->method && strcmp(mc->method, "take") == 0 && mc->arg_count == 0 && mc->object &&
                mc->object->kind == IRON_NODE_IDENT) {
                e = mc->object;
                continue;
            }
        }
        if (e->kind != IRON_NODE_IDENT) return e;
        const Iron_Node *d = iron_flow_ident_binding(e).decl;
        /* (`spawn` itself may declare the handle.) */
        if (!d || d->kind == IRON_NODE_SPAWN) return d;
        if (d->kind == IRON_NODE_VAR_DECL && !vals) {
            for (int i = 0; i < (int)arrlen(vars); i++)
                if (vars[i] == d) return NULL;
            e = ((const Iron_VarDecl *)d)->init;
        } else if (d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0) {
            e = ((const Iron_ValDecl *)d)->init;
        } else {
            return NULL;
        }
    }
    return NULL;
}

static bool given_task_visit(Iron_Visitor *v, Iron_Node *n) {
    GivenTask *g = v->ctx;
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) return false;
    /* Another round is another task. */
    if (n->kind == IRON_NODE_FOR || n->kind == IRON_NODE_WHILE) g->loops++;
    if (n->kind == IRON_NODE_RETURN) {
        const Iron_Node *of = ((const Iron_ReturnStmt *)n)->value
                                  ? handle_origin(((const Iron_ReturnStmt *)n)->value, NULL, true) : NULL;
        if (!of || (g->given && g->given != of)) g->other = true;
        g->given = of;
    }
    return true;
}

/* The task a call of `fn` leaves running, when it is one, whatever `fn`
 * was given, and the call gives its handle. */
static const Iron_Node *gives_its_task(const Iron_BorrowSummaries *table, const Iron_Node *fn, int depth) {
    if (!fn || depth > 4 || !body_is_read(fn)) return NULL;
    const Iron_Node *body = fn->kind == IRON_NODE_FUNC_DECL ? ((const Iron_FuncDecl *)fn)->body
                                                            : ((const Iron_MethodDecl *)fn)->body;
    GivenTask g = { NULL, 0, false };
    Iron_Visitor v = { &g, given_task_visit, NULL };
    iron_ast_walk((Iron_Node *)body, &v);
    if (g.other || !g.given || g.loops > 0) return NULL;
    ptrdiff_t at = task_facts(table, fn);
    int left = (int)arrlen(g_task_facts[at].value.left);
    const Iron_Node *own = left == 1 ? g_task_facts[at].value.left[0] : NULL;
    const Iron_Node *from = own ? NULL : iron_borrow_call_target(table, (Iron_Node *)g.given);
    if (own ? own != g.given : left > 0 || g.given->kind != IRON_NODE_CALL || !from) return NULL;
    /* Nothing else it names, its tasks and lambdas do too, leaves one. The
     * call that gives the handle names its function twice: as the callee
     * and as a name in the text. */
    int names = 0;
    for (int i = 0; i < (int)arrlen(g_task_facts[at].value.runs); i++) {
        const Iron_Node *run = g_task_facts[at].value.runs[i];
        if (from && run == from) {
            names++;
            continue;
        }
        const Iron_Node **fns = NULL, **others = NULL;
        arrput(fns, run);
        tasks_left(table, fns, &others);
        bool none = arrlen(others) == 0;
        arrfree(fns);
        arrfree(others);
        at = task_facts(table, fn);
        if (!none) return NULL;
    }
    return own ? own : names == 2 ? gives_its_task(table, from, depth + 1) : NULL;
}

typedef struct { ViewFlow *vf; const Iron_Node *root, *handle, *inside; } SiteScan;

static bool site_visit(Iron_Visitor *v, Iron_Node *n) {
    SiteScan *t = v->ctx;
    ViewFlow *vf = t->vf;
    const Iron_BorrowSummaries *table = vf->c->summaries;
    TaskSite site;
    memset(&site, 0, sizeof(site));
    site.at = n;
    site.inside = t->inside;
    if (n->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)n)->init &&
        ((const Iron_ValDecl *)n)->init->kind == IRON_NODE_SPAWN) {
        t->handle = n;
    } else if (n->kind == IRON_NODE_SPAWN) {
        const Iron_Node *h = t->handle && ((const Iron_ValDecl *)t->handle)->init == n ? t->handle : NULL;
        /* (One a task starts and awaits is over when that task is.) */
        const Iron_Node *root = t->root, *inside = t->inside;
        if (!inside || !h || !iron_borrow_task_awaited((Iron_Node *)root, n, h, NULL)) {
            arrput(vf->sites, site);
            t->inside = n;
        }
        t->root = n;
        if (((const Iron_SpawnStmt *)n)->body) iron_ast_walk(((const Iron_SpawnStmt *)n)->body, v);
        t->root = root;
        t->inside = inside;
        return false;
    } else if (n->kind == IRON_NODE_LAMBDA) {
        const Iron_Node *root = t->root;
        t->root = n;
        if (((const Iron_LambdaExpr *)n)->body) iron_ast_walk(((const Iron_LambdaExpr *)n)->body, v);
        t->root = root;
        return false;
    } else if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
               n->kind == IRON_NODE_CONSTRUCT) {
        const Iron_Node **fns = NULL;
        const Iron_Node *callee = iron_borrow_call_target(table, n);
        if (callee) arrput(fns, callee);
        iron_borrow_operand_implementations(table, callee, &fns);
        const Iron_Node **given = NULL, **more = NULL;
        Iron_Node **args;
        int argc;
        const Iron_Node *receiver;
        call_parts(n, &receiver, &args, &argc);
        for (int i = -1; i < argc; i++) {
            const Iron_Node *a = i >= 0 ? args[i] : n->kind == IRON_NODE_CALL
                                              ? ((const Iron_CallExpr *)n)->callee : NULL;
            const Iron_Node *named = a ? val_function(a) : NULL, *kept = a && !named ? val_lambda(a) : NULL;
            const Iron_Node *fn = named ? named : kept ? kept
                                  : a && a->kind == IRON_NODE_LAMBDA ? a : NULL;
            if (!fn || fn == callee) continue;
            arrput(fns, fn);
            arrput(given, fn);
        }
        tasks_left(table, fns, &site.spawns);
        tasks_left(table, given, &more);
        site.more = arrlen(more) > 0;
        arrfree(fns);
        arrfree(given);
        arrfree(more);
        /* A `var` handle given for a `var` parameter may come back as another. */
        Iron_Node **params = NULL;
        int count = 0, recv = 0;
        if (callee) decl_params(callee, &params, &count, &recv);
        for (int i = 0; i < argc; i++) {
            if (!args[i] || args[i]->kind != IRON_NODE_IDENT) continue;
            const Iron_Node *d = iron_flow_ident_binding(args[i]).decl;
            const Iron_Node *pm = callee && count - recv == argc ? params[recv + i] : NULL;
            if (d && d->kind == IRON_NODE_VAR_DECL &&
                (!pm || pm->kind != IRON_NODE_PARAM || ((const Iron_Param *)pm)->is_var))
                arrput(vf->reassigned, d);
        }
        if (arrlen(site.spawns) > 0) arrput(vf->sites, site);
    } else if (n->kind == IRON_NODE_ASSIGN && ((const Iron_AssignStmt *)n)->target &&
               ((const Iron_AssignStmt *)n)->target->kind == IRON_NODE_IDENT) {
        const Iron_Node *d = iron_flow_ident_binding(((const Iron_AssignStmt *)n)->target).decl;
        if (d && d->kind == IRON_NODE_VAR_DECL) arrput(vf->reassigned, d);
    }
    return true;
}

/* Where the function starts a task that is not over at once. */
static bool find_sites(ViewFlow *vf) {
    Operands *c = vf->c;
    SiteScan t = { vf, c->fn->decl, NULL, NULL };
    Iron_Visitor v = { &t, site_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    vf->swords = ((int)arrlen(vf->sites) + 63) / 64;
    for (int i = 0; i < (int)arrlen(vf->sites); i++) {
        size_t size = sizeof(uint64_t) * (size_t)vf->words;
        uint64_t *bits = iron_arena_alloc(c->arena, 2 * size, _Alignof(uint64_t));
        if (!bits) return false;
        memset(bits, 0, 2 * size);
        vf->sites[i].sure = bits;
        vf->sites[i].may = bits + vf->words;
    }
    return true;
}

static bool view_spawn_visit(Iron_Visitor *v, Iron_Node *n) {
    BodyWalk *b = v->ctx;
    node_changes(b->c, b->table, n, b->sink, b->ctx);
    return true;
}

/* What the task of `spawn` changes is changed from here on, by the task
 * of `site`: written there, or in a function the call there runs. False
 * when it changes something only that function can name. */
static bool task_changes(Iron_Flow *f, uint64_t *state, TaskSite *site, const Iron_Node *spawn, bool far) {
    ViewFlow *vf = iron_flow_ctx(f);
    ViewSink s = { f, vf, state, false, site, far ? site->at : NULL, false };
    BodyWalk b = { vf->c, vf->c->summaries, view_sink, &s, 0 };
    Iron_Visitor v = { &b, view_spawn_visit, NULL };
    bool was = g_view_walk, was_loop = g_loop_walk, loops = false;
    view_changes_wanted(vf, site->at, &loops);
    g_view_walk = true;
    g_loop_walk = loops;
    if (((const Iron_SpawnStmt *)spawn)->body) iron_ast_walk(((const Iron_SpawnStmt *)spawn)->body, &v);
    g_view_walk = was;
    g_loop_walk = was_loop;
    return !s.of_callee;
}

/* A task is started at entry `i` of ViewFlow.sites. */
static void task_starts(Iron_Flow *f, uint64_t *state, int i) {
    ViewFlow *vf = iron_flow_ctx(f);
    TaskSite *site = &vf->sites[i];
    if (bit_get(site_plane(vf, state, 0), i)) bit_set(site_plane(vf, state, 1), i, true);
    bit_set(site_plane(vf, state, 0), i, true);
    if (site->at->kind == IRON_NODE_SPAWN) {
        task_changes(f, state, site, site->at, false);
        return;
    }
    bool all = true;
    for (int k = 0; k < (int)arrlen(site->spawns); k++)
        all = task_changes(f, state, site, site->spawns[k], true) && all;
    /* Its receiver, a parameter, a function given for one: what the call as
     * a whole changes. */
    bool was = g_task_walk;
    g_task_walk = true;
    if (!all) view_changes_by(f, state, (Iron_Node *)site->at, site);
    g_task_walk = was;
}

/* `await` of a handle: the task it holds is over. */
static void task_ends(ViewFlow *vf, uint64_t *state, const Iron_Node *handle) {
    const Iron_Node *task = handle_origin(handle, vf->reassigned, false);
    if (!task) return;
    for (int m = 0; m < (int)arrlen(vf->c->matches); m++) {
        const ViewMatch *vm = &vf->c->matches[m];
        if (vm->task == task && !vm->task_many) bit_set(state + 3 * vf->words, m, false);
    }
    for (int i = 0; i < (int)arrlen(vf->sites); i++)
        if (vf->sites[i].at == task && !bit_get(site_plane(vf, state, 1), i) &&
            (task->kind == IRON_NODE_SPAWN ||
             (!vf->sites[i].more && arrlen(vf->sites[i].spawns) == 1 &&
              gives_its_task(vf->c->summaries,
                             iron_borrow_call_target(vf->c->summaries, (Iron_Node *)task), 0) ==
                  vf->sites[i].spawns[0])))
            bit_set(site_plane(vf, state, 0), i, false);
}

static void view_node(Iron_Flow *f, void *state, Iron_Node *n) {
    ViewFlow *vf = iron_flow_ctx(f);
    /* The loop is entered: it copies the array as it is now. */
    for (int m = 0; vf->copied && m < (int)arrlen(vf->c->matches); m++) {
        const ViewMatch *vm = &vf->c->matches[m];
        if (vm->loop && vm->hold.round_copied && vm->hold.expr == n)
            bit_set((uint64_t *)state + 4 * vf->words, m, false);
    }
    if (n->kind == IRON_NODE_AWAIT) {
        task_ends(vf, state, ((const Iron_AwaitExpr *)n)->handle);
        return;
    }
    arrsetlen(vf->early, 0);
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL || n->kind == IRON_NODE_CONSTRUCT)
        early_lambdas(vf, n);
    view_uses(f, state, n);
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT) {
        view_changes(f, state, n);
        return;
    }
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    bool lends = false;
    for (int i = -1; i < argc && !lends; i++) {
        const Iron_Node **roots = held_views(vf->c, i < 0 ? receiver : args[i]);
        lends = arrlen(roots) > 0;
        arrfree(roots);
    }
    if (!lends) {
        view_changes(f, state, n);
    } else {
        size_t size = view_state_size(vf);
        uint64_t *before = iron_arena_alloc(iron_flow_arena(f), size, _Alignof(uint64_t));
        if (!before) { vf->c->fn->incomplete = true; return; }
        memcpy(before, state, size);
        view_changes(f, state, n);
        view_lent(f, state, before, receiver);
        for (int i = 0; i < argc; i++) view_lent(f, state, before, args[i]);
    }
    for (int i = 0; i < (int)arrlen(vf->sites); i++)
        if (vf->sites[i].at == n) task_starts(f, state, i);
    /* What the call leaves in a view variable it was given (note_given):
     * first what it no longer holds. */
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < (int)arrlen(vf->c->given); i++) {
            const ViewGiven *g = &vf->c->given[i];
            if (g->call == n && g->replaces == (pass == 0))
                view_made(vf, state, g->binding, g->source, g->replaces);
        }
}

static void view_expr(Iron_Flow *f, void *state, Iron_Node *n) {
    ViewFlow *vf = iron_flow_ctx(f);
    view_node(f, state, n);
    /* What a `for` is over, evaluated: the loop walks the view it is now. */
    ptrdiff_t at = hmlen(vf->c->headers) ? hmgeti(vf->c->headers, (const Iron_Node *)n) : -1;
    if (at < 0) return;
    Iron_FlowBinding b = { vf->c->headers[at].value, HEADER_NAME };
    view_made(vf, state, b, n, true);
}

typedef struct {
    Iron_Flow       *f;
    uint64_t        *state;
    const Iron_Node *spawn;
    const uint64_t  *before;   /* the tasks that ran before this `spawn`; NULL: not known */
    const Iron_Node **loops;   /* stb_ds: the `for` loops written in the task */
} TaskReads;

/* A view named in the body of a task: read at any time from here on. */
static bool view_task_visit(Iron_Visitor *v, Iron_Node *n) {
    TaskReads *t = v->ctx;
    ViewFlow *vf = iron_flow_ctx(t->f);
    if (n->kind == IRON_NODE_FOR) arrput(t->loops, (const Iron_Node *)n);
    if (n->kind != IRON_NODE_IDENT) return true;
    for (int k = view_next(vf->c, n, 0); k >= 0; k = view_next(vf->c, n, k + 1)) {
        int m = vf->c->views[k].match;
        ViewMatch *vm = &vf->c->matches[m];
        /* The variable of a loop that is written in the task itself: the
         * task reads its own element, round by round, and no view of
         * this function's. */
        bool own = false;
        for (int i = 0; vm->loop && i < (int)arrlen(t->loops) && !own; i++)
            own = t->loops[i] == vm->match;
        if (own) continue;
        view_report(t->f, t->state, k, n, ((const Iron_Ident *)n)->name);
        /* A task of an earlier round or of another `spawn` may still run,
         * and a task without a handle is never awaited. */
        if (!t->before || bit_get(t->before, m) || (vm->task && vm->task != t->spawn) ||
            !((const Iron_SpawnStmt *)t->spawn)->handle_name)
            vm->task_many = true;
        bit_set(t->state + 3 * vf->words, m, true);
        if (!vm->task_use) vm->task_use = n;
        if (!vm->task) vm->task = t->spawn;
    }
    return true;
}

static void view_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    ViewFlow *vf = iron_flow_ctx(f);
    if (n->kind == IRON_NODE_ASSIGN) {
        view_uses(f, state, n);
        view_changes(f, state, n);
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        if (as->op == IRON_TOK_ASSIGN && as->target && as->target->kind == IRON_NODE_IDENT)
            view_made(vf, state, iron_flow_ident_binding(as->target), as->value, true);
    } else if (n->kind == IRON_NODE_SPAWN && ((const Iron_SpawnStmt *)n)->body) {
        /* A task runs beside the arm: what it reads is read, and what it
         * changes is changed, from here on. */
        size_t size = sizeof(uint64_t) * (size_t)vf->words;
        uint64_t *before = iron_arena_alloc(iron_flow_arena(f), size, _Alignof(uint64_t));
        if (before) memcpy(before, (uint64_t *)state + 3 * vf->words, size);
        TaskReads t = { f, state, n, before, NULL };
        Iron_Visitor rv = { &t, view_task_visit, NULL };
        iron_ast_walk(((const Iron_SpawnStmt *)n)->body, &rv);
        arrfree(t.loops);
        /* (And the tasks it starts and leaves running.) */
        for (int i = 0; i < (int)arrlen(vf->sites); i++) {
            const Iron_Node *in = vf->sites[i].at;
            while (in && in != n) {
                int k = 0;
                while (k < (int)arrlen(vf->sites) && vf->sites[k].at != in) k++;
                in = k < (int)arrlen(vf->sites) ? vf->sites[k].inside : NULL;
            }
            if (in == n) task_starts(f, state, i);
        }
    } else if (n->kind == IRON_NODE_FREE && ((const Iron_FreeStmt *)n)->expr) {
        /* `free h`: every place in the object is gone. */
        Path p;
        if (path_of(vf->c, vf->c->summaries, ((const Iron_FreeStmt *)n)->expr, &p)) {
            ViewSink s = { f, vf, state, true, NULL, NULL, false };
            emit_place(view_sink, &s, &p, n, NULL, (Iron_Span){0});
        }
    }
}

static void view_declare(Iron_Flow *f, void *state, Iron_FlowBinding binding, const Iron_Node *init) {
    ViewFlow *vf = iron_flow_ctx(f);
    const ViewBinding *v = NULL;
    int m = view_of(vf->c, binding, &v);
    if (m < 0) return;
    uint64_t *bits = state;
    if (v->own && vf->c->matches[m].loop && vf->c->matches[m].hold.round_copied &&
        vf->c->matches[m].has_cause && bit_get(bits + 4 * vf->words, m)) {
        /* Another round of a loop over an array of fixed size or a bounded
         * vector, after a round that may have ended an element: this one
         * reads the bytes the loop copied when it started (#2288). */
        /* Reported when the flow is done, if no read of the variable
         * after the change in its own round was: that says more. */
        if (iron_flow_final(f)) vf->c->matches[m].next_round = true;
    }
    /* What the binding is read out of: what the loop is over, of which each
     * round reads the next element, the subject of the match, the
     * initializer. */
    int *from = NULL;
    if (binding.decl->kind == IRON_NODE_FOR) {
        /* Another round of a loop over a view reads the view again, for
         * each subject it is a view of. (Of a loop over a view bound under
         * another match too: ViewMatch.over.) It is the view the loop was
         * entered with, whatever the variable that named it was given
         * since; and the list, where it is a list under a view. */
        const Iron_Node *iterable = ((const Iron_ForStmt *)binding.decl)->iterable;
        header_entries(vf->c, binding.decl, &from);
        const Iron_Node **roots = view_roots(vf->c, iterable);
        for (int k = 0; k < (int)arrlen(from); k++) {
            int rm = vf->c->views[from[k]].match;
            if (!(v->own && rm == vf->c->matches[m].over - 1) &&
                (rm == (v->own ? m : -1) || !view_is_of(vf->c, binding.decl, binding.name, rm)))
                continue;
            const Iron_Node *use = iterable;
            for (int r = 0; r < (int)arrlen(roots) && use == iterable; r++) {
                Iron_FlowBinding b = iron_flow_ident_binding(roots[r]);
                if (view_is_of(vf->c, b.decl, b.name, rm)) use = roots[r];
            }
            view_report(f, state, from[k], use,
                        use->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)use)->name : NULL);
        }
        arrfree(roots);
    } else if (binding.decl->kind == IRON_NODE_PATTERN) {
        ptrdiff_t at = hmgeti(vf->c->subjects, binding.decl);
        source_entries(vf->c, at >= 0 ? vf->c->subjects[at].value : NULL, &from);
    } else {
        source_entries(vf->c, init, &from);
    }
    if (v->own) {
        /* The arm is entered: the subject was read just now. */
        bit_set(bits, m, false);
        bit_set(bits + vf->words, m, false);
        bit_set(bits + 2 * vf->words, m, true);
        bit_set(bits + 5 * vf->words, m, false);
    }
    view_becomes(vf, state, binding, from, true);
    arrfree(from);
}

/* The arm that bound a view is left: its list is no longer pinned, and
 * its payload no longer kept. */
static void view_scope_exit(Iron_Flow *f, void *state, const Iron_Node *scope,
                            const Iron_FlowBinding *locals, int count, Iron_FlowExitKind kind) {
    ViewFlow *vf = iron_flow_ctx(f);
    (void)scope; (void)kind;
    uint64_t *bits = state;
    for (int i = 0; i < count; i++) {
        const ViewBinding *v = NULL;
        int m = view_of(vf->c, locals[i], &v);
        if (m < 0 || !v->own) continue;
        bit_set(bits + 2 * vf->words, m, false);
        /* Nor is anything kept for it. */
        uint64_t *after = entry_plane(vf, bits, 3), *always = entry_plane(vf, bits, 1);
        for (int k = vf->first[m]; k >= 0; k = vf->next[k])
            if (bit_get(after, k)) bit_set(always, k, true);
    }
}

static Iron_FlowClosureAction view_closure(Iron_Flow *f, void *state, Iron_Node *node,
                                           Iron_FlowClosureKind kind) {
    (void)f; (void)state; (void)node;
    /* A lambda written in the arm is taken to run where it is written, any
     * number of times; a task is read when it is started (view_stmt). */
    return kind == IRON_FLOW_CLOSURE_SPAWN ? IRON_FLOW_CLOSURE_SKIP : IRON_FLOW_CLOSURE_INLINE;
}

typedef struct { const Iron_Node *loop; const char *name; bool found; } VarRead;

static bool var_read_visit(Iron_Visitor *v, Iron_Node *n) {
    VarRead *r = v->ctx;
    if (r->found) return false;
    if (n->kind == IRON_NODE_IDENT) {
        Iron_FlowBinding b = iron_flow_ident_binding(n);
        if (b.decl == r->loop && b.name && strcmp(b.name, r->name) == 0) r->found = true;
    }
    return !r->found;
}

/* Does the body of the loop name its variable at all? */
static bool loop_reads_variable(const Iron_ForStmt *fs) {
    VarRead r = { (const Iron_Node *)fs, fs->var_name, false };
    Iron_Visitor v = { &r, var_read_visit, NULL };
    if (fs->body) iron_ast_walk(fs->body, &v);
    return r.found;
}

static void check_views(Operands *c) {
    if (arrlen(c->matches) == 0) return;
    note_again(c);
    /* What each loop is over is a view as a variable is, from the moment
     * the loop is entered. */
    for (int i = 0; i < (int)hmlen(c->headers); i++) {
        const Iron_Node **roots = view_roots(c, c->headers[i].key);
        int *of = roots_matches(c, roots);
        for (int o = 0; o < (int)arrlen(of); o++)
            add_view(c, c->headers[i].value, HEADER_NAME, of[o], false, false);
        arrfree(of);
        arrfree(roots);
    }
    ViewFlow vf = { .c = c, .words = ((int)arrlen(c->matches) + 63) / 64,
                    .ewords = ((int)arrlen(c->views) + 63) / 64 };
    vf.first = iron_arena_alloc(c->arena, sizeof(int) * (size_t)arrlen(c->matches), _Alignof(int));
    vf.next = iron_arena_alloc(c->arena, sizeof(int) * (size_t)(arrlen(c->views) + 1), _Alignof(int));
    if (!vf.first || !vf.next) { c->fn->incomplete = true; return; }
    for (int m = 0; m < (int)arrlen(c->matches); m++) vf.first[m] = -1;
    for (int i = (int)arrlen(c->views) - 1; i >= 0; i--) {
        if (c->views[i].own) continue;
        vf.next[i] = vf.first[c->views[i].match];
        vf.first[c->views[i].match] = i;
    }
    for (int m = 0; m < (int)arrlen(c->matches); m++)
        if (c->matches[m].loop && c->matches[m].hold.round_copied) vf.copied = true;
    if (!find_sites(&vf)) c->fn->incomplete = true;
    Iron_FlowClient client;
    memset(&client, 0, sizeof(client));
    client.ctx = &vf;
    client.state_size = view_state_size(&vf);
    client.init = view_init;
    client.copy = view_copy;
    client.join = view_join;
    client.declare = view_declare;
    client.expr = view_expr;
    client.stmt = view_stmt;
    client.scope_exit = view_scope_exit;
    client.closure = view_closure;
    /* Not checked is not verified. */
    if (!iron_flow_run(&client, (Iron_Node *)c->fn->decl, c->arena, NULL)) c->fn->incomplete = true;
    arrfree(vf.early);
    for (int i = 0; i < (int)arrlen(vf.sites); i++) arrfree(vf.sites[i].spawns);
    arrfree(vf.sites);
    arrfree(vf.reassigned);
    hmfree(vf.late);
    for (int m = 0; m < (int)arrlen(c->matches); m++) {
        const ViewMatch *vm = &c->matches[m];
        if (!vm->next_round || vm->reported || !vm->has_cause) continue;
        const Iron_ForStmt *fs = (const Iron_ForStmt *)vm->match;
        /* A loop that never names its variable reads no element. */
        if (!loop_reads_variable(fs)) continue;
        view_emit_in(c, m, false, &vm->cause, fs->iterable, fs->var_name, VIEW_NEXT_ROUND);
    }
}

/* ── A type match that was lent its subject (#2584) ───────────────────────
 *
 * The arms of a type match on a local read the variable itself, and
 * note_match has their rule. On any other place (a field, an element, a
 * global) the match reads the value once. When every value of the interface
 * can be copied it reads a copy, which nothing changes. When one cannot
 * (iron_type_kept_nocopy_part) the match is lent the bytes of the value the
 * place keeps (hir_to_lir.c, lower_lent_subject): a value the arm replaces
 * in the place is kept for the match and the arm goes on reading it, which
 * is right, and a value that is changed where it lies is not seen to
 * change. The arm then shows a `nocopy` object, of which there is one, as
 * it was: a connection that was closed is still open.
 *
 * The rule: once the value may have been changed inside, the binding of the
 * arm is not read. What a change inside is: a method that may change its
 * receiver, called on the place or on a part of the value, here or by a
 * function this one calls (Iron_OperandWrite.inside), and an assignment to
 * a part of the value. Not one: giving the place, or a place around it,
 * another value; and nothing that is done after the arm itself did that,
 * since what is in the place then is not what it reads.
 *
 * As for a local, a change that names the same variable is an error of
 * every build and one that may reach the value through another reference
 * is E0377 with the borrow checker; indexes are not compared, but for two
 * numbers that differ while no element of the list was moved. A value that
 * the arm takes out of the place (`val o = xs.remove(0)`) is the same value
 * under another name (arm_other_name). A change this function cannot follow (a function
 * value of unknown origin, a function of a library) is not reported.
 *
 * A pointer made of the binding is the binding, and so is a value such a
 * pointer is kept in (a stored function value cannot capture the binding
 * itself: E0286, E0328). A view of a list in it or a loop over
 * one is not: it reads the list's own buffer. */
typedef struct PlaceArm {
    Iron_FlowBinding  binding;
    const Iron_Node  *subject;
    Path              path;
    bool              lent;     /* false: an arm of a match on a local, kept for the places under it */
    const Iron_Type  *type;     /* of the binding, once it was seen to be read */
    bool              reported;
    Change            sure, may;
} PlaceArm;

/* The state: a byte for each arm of each plane. */
enum {
    ARM_LENT,           /* what is in the place is what the arm reads */
    ARM_STALE,          /* it was changed inside */
    ARM_MAY_BE_STALE,   /* it may have been */
    ARM_MOVED,          /* the elements of a list on the way may have been: an index is another element */
    ARM_PLANES
};

typedef struct {
    Iron_FlowBinding binding;
    int              arm;
} ArmAlias;

/* A place the arm moved its value to. */
typedef struct {
    int  arm;
    Path path;
} ArmName;

typedef struct {
    Operands *c;
    int       count;
    ArmAlias *aliases;    /* stb_ds */
    ArmName  *names;      /* stb_ds */
    uint8_t  *before;     /* the state before the call that is read, or NULL */
} ArmFlow;

/* The place `e` names, read through the binding of a type match around it:
 * `w.inner` under `Wrap(w)` of `match h.l` is `h.l.inner`. */
static bool place_under_arms(const Operands *c, const Iron_Node *e, Path *p) {
    if (e && e->kind == IRON_NODE_IDENT) {
        Iron_FlowBinding b = iron_flow_ident_binding(e);
        for (int i = 0; b.decl && i < (int)arrlen(c->place_arms); i++)
            if (iron_flow_binding_eq(c->place_arms[i].binding, b)) {
                *p = c->place_arms[i].path;
                p->type = ((const Iron_Ident *)e)->resolved_type;
                return true;
            }
        return path_of(c, c->summaries, e, p);
    }
    if (e && e->kind == IRON_NODE_FIELD_ACCESS && ((const Iron_FieldAccess *)e)->field) {
        const Iron_FieldAccess *fa = (const Iron_FieldAccess *)e;
        if (fa->target_text || fa->simd_query || !place_under_arms(c, fa->object, p)) return false;
        extend(p, fa->field, false, fa->resolved_type);
        return true;
    }
    return path_of(c, c->summaries, e, p);
}

static void note_pin_match(Operands *c, const Iron_MatchStmt *ms, const Path *path);

static void note_place_match(Operands *c, const Iron_Node *n) {
    const Iron_MatchStmt *ms = (const Iron_MatchStmt *)n;
    if (ms->is_comptime || !ms->subject || !is_expression(ms->subject)) return;
    const Iron_Type *st = ((const Iron_ExprNode *)ms->subject)->resolved_type;
    const Iron_Type *base = strip_null(st);
    if (!base || base->kind != IRON_TYPE_INTERFACE || !iron_type_kept_nocopy_part(base) ||
        subject_is_temporary(ms->subject))
        return;
    PlaceArm arm;
    memset(&arm, 0, sizeof(arm));
    arm.subject = ms->subject;
    arm.lent = !local_ident(ms->subject);
    scan(c);
    if (!place_under_arms(c, ms->subject, &arm.path)) return;
    if (arm.lent) note_pin_match(c, ms, &arm.path);
    for (int i = 0; i < ms->case_count; i++) {
        const Iron_MatchCase *mc = (const Iron_MatchCase *)ms->cases[i];
        if (!mc || mc->kind != IRON_NODE_MATCH_CASE || !mc->pattern ||
            mc->pattern->kind != IRON_NODE_PATTERN)
            continue;
        const Iron_Pattern *p = (const Iron_Pattern *)mc->pattern;
        if (p->binding_count != 1 || !p->binding_names || !p->binding_names[0]) continue;
        arm.binding.decl = mc->pattern;
        arm.binding.name = p->binding_names[0];
        arrput(c->place_arms, arm);
    }
}

/* Can the copy of the bytes of a value of type `t` differ from the value
 * once a method changed it, in a way a copy of the value would not? A
 * `nocopy` object is one object; a list, a map or a set is shared between
 * the two, so that a part of the change is seen and a part is not. A value
 * of numbers and Strings is the value the arm matched, as for an interface
 * whose values can all be copied. */
static bool bytes_go_stale(const Iron_Type *t) {
    return !t || iron_type_kept_nocopy_part(t) || iron_type_lent_part(t) || iron_type_owns_list(t);
}

/* The arm whose binding `e` is, or is a pointer to, from entry `from` on; -1. */
static int arm_named(const ArmFlow *af, const Iron_Node *e, int from) {
    if (!e || e->kind != IRON_NODE_IDENT) return -1;
    Iron_FlowBinding b = iron_flow_ident_binding(e);
    if (!b.decl) return -1;
    for (int i = from; i < af->count; i++) {
        if (iron_flow_binding_eq(af->c->place_arms[i].binding, b)) return i;
        for (int k = 0; k < (int)arrlen(af->aliases); k++)
            if (af->aliases[k].arm == i && iron_flow_binding_eq(af->aliases[k].binding, b)) return i;
    }
    return -1;
}

typedef struct { ArmFlow *af; Iron_FlowBinding of; } AliasScan;

static bool alias_mention_visit(Iron_Visitor *v, Iron_Node *n) {
    AliasScan *s = v->ctx;
    for (int i = arm_named(s->af, n, 0); i >= 0; i = arm_named(s->af, n, i + 1)) {
        bool have = iron_flow_binding_eq(s->af->c->place_arms[i].binding, s->of);
        for (int k = 0; k < (int)arrlen(s->af->aliases) && !have; k++)
            have = s->af->aliases[k].arm == i && iron_flow_binding_eq(s->af->aliases[k].binding, s->of);
        ArmAlias a = { s->of, i };
        if (!have) arrput(s->af->aliases, a);
    }
    return true;
}

/* The call that moves a value out of a place, when `e` is one: `xs.remove(0)`,
 * `xs.pop()`, `xs.take()`. */
static const Iron_MethodCallExpr *moves_out(const Iron_Node *e) {
    if (e && e->kind == IRON_NODE_UNARY) e = ((const Iron_UnaryExpr *)e)->operand;
    if (!e || e->kind != IRON_NODE_METHOD_CALL) return NULL;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
    if (mc->moves_binding || mc->moves_place) return mc;
    if (!mc->object || !mc->method || builtin_recv(expr_type(mc->object)) < 0) return NULL;
    return strcmp(mc->method, "remove") == 0 || strcmp(mc->method, "pop") == 0 ||
                   strcmp(mc->method, "swap_remove") == 0 || strcmp(mc->method, "take") == 0
               ? mc : NULL;
}

/* `made` is given to the place `to`: when it is moved out of a place the
 * value of an arm lies in, that value is in `to` from then on. */
static void arm_other_name(ArmFlow *af, const Iron_Node *made, const Path *to) {
    const Iron_MethodCallExpr *mc = moves_out(made);
    Path from;
    if (!mc || !place_under_arms(af->c, mc->object, &from)) return;
    if (!mc->moves_binding && !mc->moves_place) {
        const Iron_Type *lt = referred(expr_type(mc->object));
        if (lt && lt->kind == IRON_TYPE_ARRAY && strcmp(mc->method, "take") != 0)
            extend(&from, NULL, true, mc->resolved_type);
    }
    for (int i = 0; i < af->count; i++) {
        const PlaceArm *arm = &af->c->place_arms[i];
        const Path *p = &arm->path;
        if (!arm->lent || p->cut || from.cut || from.depth > p->depth || !same_variable(p, &from)) continue;
        bool in = true;
        for (int k = 0; in && k < from.depth; k++) in = step_eq(p->steps[k], from.steps[k]);
        if (!in) continue;
        ArmName name = { i, *to };
        for (int k = from.depth; k < p->depth; k++)
            extend(&name.path, p->steps[k], !p->steps[k], k + 1 < p->depth ? p->types[k + 1] : p->type);
        arrput(af->names, name);
    }
}

/* The place of a declaration, which no expression names yet. */
static Path declared_place(const Iron_Node *decl, const Iron_Type *type) {
    Path p;
    memset(&p, 0, sizeof(p));
    p.handle = p.alias = p.unstable = -1;
    p.decl = decl;
    p.type = type;
    return p;
}

/* `made` is kept in `b`, a value of type `t`: a pointer to the binding of an
 * arm, or a value that holds one, is another name of it. A view is of a
 * list, whose buffer it reads. */
static void arm_kept(ArmFlow *af, const Iron_Node *made, Iron_FlowBinding b, const Iron_Type *t) {
    t = strip_null(t);
    if (!made || !b.decl || !b.name || !t || t->kind == IRON_TYPE_VIEW || !carries_reference(t, 0)) return;
    AliasScan s = { af, b };
    Iron_Visitor inner = { &s, alias_mention_visit, NULL };
    iron_ast_walk((Iron_Node *)made, &inner);
}

static const Iron_Node *place_root(const Iron_Node *e) {
    for (int guard = 0; e && guard < 64; guard++) {
        if (e->kind == IRON_NODE_IDENT) return e;
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) e = ((const Iron_IndexExpr *)e)->object;
        else return NULL;
    }
    return NULL;
}

static bool arm_type_visit(Iron_Visitor *v, Iron_Node *n) {
    ArmFlow *af = v->ctx;
    if (n->kind != IRON_NODE_IDENT) return true;
    Iron_FlowBinding b = iron_flow_ident_binding(n);
    for (int i = 0; b.decl && i < af->count; i++) {
        PlaceArm *arm = &af->c->place_arms[i];
        if (iron_flow_binding_eq(arm->binding, b)) arm->type = ((const Iron_Ident *)n)->resolved_type;
    }
    return true;
}

static bool arm_scan_visit(Iron_Visitor *v, Iron_Node *n) {
    ArmFlow *af = v->ctx;
    if ((n->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)n)->binding_count == 0) ||
        n->kind == IRON_NODE_VAR_DECL) {
        bool val = n->kind == IRON_NODE_VAL_DECL;
        const Iron_Node *made = val ? ((const Iron_ValDecl *)n)->init : ((const Iron_VarDecl *)n)->init;
        const Iron_Type *t = val ? ((const Iron_ValDecl *)n)->declared_type : ((const Iron_VarDecl *)n)->declared_type;
        if (!made || !is_expression(made)) return true;
        if (!t) t = ((const Iron_ExprNode *)made)->resolved_type;
        Iron_FlowBinding b = { n, val ? ((const Iron_ValDecl *)n)->name : ((const Iron_VarDecl *)n)->name };
        arm_kept(af, made, b, t);
        Path to = declared_place(n, t);
        arm_other_name(af, made, &to);
        return true;
    }
    const Iron_Node *into = NULL, *made = NULL;
    bool element = false;
    if (n->kind == IRON_NODE_ASSIGN) {
        into = ((const Iron_AssignStmt *)n)->target;
        made = ((const Iron_AssignStmt *)n)->value;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        if (mc->object && mc->arg_count > 0 && builtin_recv(expr_type(mc->object)) >= 0) {
            into = mc->object;
            made = mc->args[mc->arg_count - 1];
            element = true;
        }
    }
    if (!into || !made || !is_expression(made)) return true;
    const Iron_Node *root = place_root(into);
    if (root) arm_kept(af, made, iron_flow_ident_binding(root), ((const Iron_ExprNode *)made)->resolved_type);
    Path to;
    if (!moves_out(made) || !path_of(af->c, af->c->summaries, into, &to)) return true;
    if (element) extend(&to, NULL, true, ((const Iron_ExprNode *)made)->resolved_type);
    arm_other_name(af, made, &to);
    return true;
}

/* The indexes `e` is read through, the first one last (up to `max`). */
static int index_chain(const Operands *c, const Iron_Node *e, const Iron_Node **out, int max) {
    int n = 0;
    for (int guard = 0; e && guard < 64; guard++) {
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_UNARY) e = ((const Iron_UnaryExpr *)e)->operand;
        else if (e->kind == IRON_NODE_INDEX) {
            if (n >= max) return 0;
            out[n++] = ((const Iron_IndexExpr *)e)->index;
            e = ((const Iron_IndexExpr *)e)->object;
        } else if (e->kind == IRON_NODE_METHOD_CALL && is_getter(c->summaries, e)) {
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            if (n >= max) return 0;
            out[n++] = mc->arg_count == 1 ? mc->args[0] : NULL;
            e = mc->object;
        } else break;
    }
    return e && e->kind == IRON_NODE_IDENT ? n : 0;
}

/* Two places of one variable with the same steps, as they are written: is
 * one of their indexes a number that is not the number of the other? */
static bool other_element(const Operands *c, const Iron_Node *a, const Iron_Node *b) {
    const Iron_Node *ia[16], *ib[16];
    int na = index_chain(c, a, ia, 16), nb = index_chain(c, b, ib, 16);
    for (int k = 1; k <= na && k <= nb; k++) {
        const Iron_Node *x = ia[na - k], *y = ib[nb - k];
        if (x && y && x->kind == IRON_NODE_INT_LIT && y->kind == IRON_NODE_INT_LIT &&
            ((const Iron_IntLit *)x)->value && ((const Iron_IntLit *)y)->value &&
            strcmp(((const Iron_IntLit *)x)->value, ((const Iron_IntLit *)y)->value) != 0)
            return true;
    }
    return false;
}

/* A binding of this function that is never given another value. */
static bool fixed_binding(const Iron_Node *e) {
    if (((const Iron_Ident *)e)->name && strcmp(((const Iron_Ident *)e)->name, "self") == 0) return true;
    const Iron_Node *d = iron_flow_ident_binding(e).decl;
    return d && (d->kind == IRON_NODE_VAL_DECL || d->kind == IRON_NODE_FOR ||
                 (d->kind == IRON_NODE_PARAM && !((const Iron_Param *)d)->is_var));
}

/* Do `a` and `b`, evaluated at two moments, name one place for certain? */
static bool same_place_written(const Iron_Node *a, const Iron_Node *b) {
    for (int guard = 0; a && b && a->kind == b->kind && guard < 32; guard++) {
        if (a->kind == IRON_NODE_IDENT) {
            const Iron_Ident *x = (const Iron_Ident *)a, *y = (const Iron_Ident *)b;
            if (!x->name || !y->name || strcmp(x->name, y->name) != 0) return false;
            return (x->resolved_sym == y->resolved_sym) && (!is_handle(x->resolved_type) || fixed_binding(a));
        }
        const Iron_Node *oa, *ob;
        if (a->kind == IRON_NODE_FIELD_ACCESS) {
            const Iron_FieldAccess *x = (const Iron_FieldAccess *)a, *y = (const Iron_FieldAccess *)b;
            if (!x->field || !y->field || strcmp(x->field, y->field) != 0) return false;
            oa = x->object;
            ob = y->object;
        } else if (a->kind == IRON_NODE_INDEX) {
            const Iron_Node *x = ((const Iron_IndexExpr *)a)->index, *y = ((const Iron_IndexExpr *)b)->index;
            if (!x || !y || x->kind != y->kind) return false;
            if (x->kind == IRON_NODE_INT_LIT) {
                if (!((const Iron_IntLit *)x)->value || !((const Iron_IntLit *)y)->value ||
                    strcmp(((const Iron_IntLit *)x)->value, ((const Iron_IntLit *)y)->value) != 0)
                    return false;
            } else if (x->kind != IRON_NODE_IDENT || !fixed_binding(x) ||
                       !iron_flow_binding_eq(iron_flow_ident_binding(x), iron_flow_ident_binding(y))) {
                return false;
            }
            oa = ((const Iron_IndexExpr *)a)->object;
            ob = ((const Iron_IndexExpr *)b)->object;
        } else {
            return false;
        }
        /* (A handle on the way may refer to another object by now.) */
        if (oa && oa->kind != IRON_NODE_IDENT && is_expression(oa) &&
            is_handle(((const Iron_ExprNode *)oa)->resolved_type))
            return false;
        a = oa;
        b = ob;
    }
    return false;
}

/* Does an assignment to `target` give the subject of `arm`, or a place it
 * lies in, another value for certain? */
static bool gives_another(const Operands *c, const PlaceArm *arm, const Iron_Node *target) {
    const Iron_Node *e = arm->subject;
    for (int guard = 0; e && guard < 64; guard++) {
        if (same_place_written(e, target)) return true;
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_INDEX) e = ((const Iron_IndexExpr *)e)->object;
        else if (e->kind == IRON_NODE_IDENT) {
            /* A part of the binding of an arm around: the place of that. */
            Iron_FlowBinding b = iron_flow_ident_binding(e);
            const Iron_Node *of = NULL;
            for (int i = 0; b.decl && !of && i < (int)arrlen(c->place_arms); i++)
                if (iron_flow_binding_eq(c->place_arms[i].binding, b)) of = c->place_arms[i].subject;
            e = of;
        } else return false;
    }
    return false;
}

static uint8_t *arm_plane(const ArmFlow *af, void *state, int plane) {
    return (uint8_t *)state + (size_t)plane * (size_t)af->count;
}

static void arm_report(Iron_Flow *f, int i, bool always, const Iron_Node *use, const char *name,
                       bool lent) {
    ArmFlow *af = iron_flow_ctx(f);
    Operands *c = af->c;
    PlaceArm *arm = &c->place_arms[i];
    const Change *ch = always ? &arm->sure : &arm->may;
    if (!iron_flow_final(f) || arm->reported || !ch->at) return;
    arm->reported = true;
    if (iron_borrow_violation_at(c->fn, IRON_ERR_BORROW_STRUCTURAL, ch->at->span) &&
        !(always && iron_borrow_violation_yield(c->fn, IRON_ERR_BORROW_STRUCTURAL, ch->at->span)))
        return;
    if (!always && iron_borrow_told_elsewhere(ch->at)) return;
    char held[160], what[160], who[160], msg[640], label[520], where[320], used[320];
    path_text(&arm->path, held, sizeof(held));
    where[0] = who[0] = '\0';
    if (ch->cause.line != 0) {
        const char *file = ch->cause.filename ? ch->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)ch->cause.line);
    }
    if (ch->callee) callee_text(ch->callee, who, sizeof(who));
    if (ch->path.decl || ch->path.self) {
        path_text(&ch->path, what, sizeof(what));
        if (who[0]) snprintf(label, sizeof(label), "`%s` changes `%s`%s", who, what, where);
        else snprintf(label, sizeof(label), "`%s` is changed here", what);
    } else {
        snprintf(label, sizeof(label), "%s%s%s changes a value of this type through a pointer or a handle%s",
                 who[0] ? "`" : "", who[0] ? who : "this", who[0] ? "`" : "", where);
    }
    if (lent) {
        snprintf(msg, sizeof(msg),
                 "`%s` is the subject of a `match` whose arm reads the value as it was matched, and `%s` is lent to a call that changes it",
                 held, name);
        snprintf(used, sizeof(used), "`%s` is lent here until the call returns", name);
    } else {
        snprintf(msg, sizeof(msg),
                 "`%s` is the subject of a `match` whose arm reads the value as it was matched, and it is changed before the arm is done with `%s`",
                 held, name);
        snprintf(used, sizeof(used), "`%s` is read here, after the change, and shows the value as it was", name);
    }
    char hint[320];
    snprintf(hint, sizeof(hint),
             "finish with `%s` before the change, or read the value where it is kept after it", name);
    iron_borrow_note_step(c->fn, "origin", arm->subject->span,
                          "the arm's binding is the value of this place when the `match` was entered");
    if (always)
        iron_borrow_violation_always(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                     ch->at->span, msg, label, use->span, used, hint);
    else
        iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL,
                                      ch->at->span, msg, label, use->span, used, hint);
}

/* The arm's binding is read at `e`, or a part of it is that the operation
 * uses in place. */
static void arm_read(Iron_Flow *f, void *state, const Iron_Node *e, bool named) {
    ArmFlow *af = iron_flow_ctx(f);
    const Iron_Node *root = e;
    if (!named) {
        const Iron_Type *t = e && is_expression(e) ? strip_null(((const Iron_ExprNode *)e)->resolved_type) : NULL;
        if (!e || (e->kind != IRON_NODE_IDENT && t &&
                   (t->kind == IRON_TYPE_BOOL || iron_type_is_numeric(t) || t->kind == IRON_TYPE_STRING)))
            return;
        for (int guard = 0; root && root->kind != IRON_NODE_IDENT && guard < 64; guard++) {
            if (root->kind == IRON_NODE_FIELD_ACCESS) root = ((const Iron_FieldAccess *)root)->object;
            else if (root->kind == IRON_NODE_INDEX) {
                /* An element of a list lies in the list's buffer. */
                const Iron_Type *lt = expr_type(((const Iron_IndexExpr *)root)->object);
                if (!lt || lt->kind != IRON_TYPE_ARRAY || lt->array.size < 0) return;
                root = ((const Iron_IndexExpr *)root)->object;
            } else if (root->kind == IRON_NODE_UNARY) root = ((const Iron_UnaryExpr *)root)->operand;
            else return;
        }
    }
    for (int i = arm_named(af, root, 0); i >= 0; i = arm_named(af, root, i + 1)) {
        bool sure = arm_plane(af, state, ARM_STALE)[i], may = arm_plane(af, state, ARM_MAY_BE_STALE)[i];
        if (af->before) {
            sure = sure && !arm_plane(af, af->before, ARM_STALE)[i];
            may = may && !arm_plane(af, af->before, ARM_MAY_BE_STALE)[i];
        }
        if (sure || may)
            arm_report(f, i, sure, root, ((const Iron_Ident *)root)->name, af->before != NULL);
    }
}

static void arm_operand(Iron_Flow *f, uint64_t *state, const Iron_Node *e) {
    arm_read(f, state, e, false);
}

typedef struct { ArmFlow *af; void *state; } ArmSink;

/* The value the arm `i` was lent may be changed by `ch`. */
static void arm_mark(ArmFlow *af, void *state, int i, bool sure, const Change *ch) {
    PlaceArm *arm = &af->c->place_arms[i];
    uint8_t *plane = arm_plane(af, state, sure ? ARM_STALE : ARM_MAY_BE_STALE);
    if (plane[i]) return;
    plane[i] = 1;
    if (sure) arm->sure = *ch;
    else arm->may = *ch;
}

/* Is `q` a place the value of an arm that lies in `p` is changed in, by a
 * change `ch` that may have been made inside a value? */
static bool arm_hit(const Operands *c, const PlaceArm *arm, const Path *p, const Change *ch, bool *same) {
    const Path *q = &ch->path;
    *same = same_variable(p, q);
    if (!q->inside && !(*same && q->depth > p->depth && !p->cut)) return false;
    /* A method that changes a value the subject is a part of: what it does
     * to that part is an entry of its own (`o.inner`, beside `o`), which
     * says whether the part was changed or given another value. */
    if (*same && q->depth < p->depth && !q->opaque && !q->cut) return false;
    Hold h;
    memset(&h, 0, sizeof(h));
    h.how = HELD_VALUE;
    h.path = *p;
    h.expr = arm->subject;
    return change_hits(c, &h, ch);
}

static void arm_sink(void *ctx, const Change *ch) {
    ArmSink *s = ctx;
    Operands *c = s->af->c;
    if (ch->given || ch->impl) return;
    if (ch->kind == IRON_OPW_ALL && ch->path.inside) {
        /* A function that changes more than its list keeps. */
        for (int i = 0; i < s->af->count; i++)
            if (arm_plane(s->af, s->state, ARM_LENT)[i]) arm_mark(s->af, s->state, i, false, ch);
        return;
    }
    if (ch->kind != IRON_OPW_PARAM) return;
    for (int i = 0; i < s->af->count; i++) {
        const PlaceArm *arm = &c->place_arms[i];
        const Path *p = &arm->path;
        bool same;
        if (!arm->lent) continue;
        /* A list on the way, changed by a function that names it. */
        if (ch->callee && !ch->path.inside && ch->path.depth < p->depth && !p->steps[ch->path.depth] &&
            (same_variable(p, &ch->path) || (p->alias >= 0 && ch->path.alias >= 0)))
            arm_plane(s->af, s->state, ARM_MOVED)[i] = 1;
        for (int k = 0; k < (int)arrlen(s->af->names); k++)
            if (s->af->names[k].arm == i && arm_hit(c, arm, &s->af->names[k].path, ch, &same))
                arm_mark(s->af, s->state, i, same, ch);
        if (!arm_plane(s->af, s->state, ARM_LENT)[i] || !arm_hit(c, arm, p, ch, &same)) continue;
        if (same && !arm_plane(s->af, s->state, ARM_MOVED)[i]) {
            const Iron_Node *at = ch->through;
            if (!at && ch->at->kind == IRON_NODE_ASSIGN) at = ((const Iron_AssignStmt *)ch->at)->target;
            if (at && other_element(c, arm->subject, at)) continue;
        }
        arm_mark(s->af, s->state, i, same && steps_known(p) && steps_known(&ch->path), ch);
    }
}

/* Is the place `e` a list the subject of `arm` is an element of, or one
 * around such a list? */
static bool around_element(const Operands *c, const PlaceArm *arm, const Iron_Node *e) {
    const Path *p = &arm->path;
    Path q;
    if (!e || !place_under_arms(c, e, &q)) return false;
    if (!same_variable(p, &q)) return p->alias >= 0 && q.alias >= 0;
    if (q.cut || p->cut) return true;
    if (q.depth >= p->depth) return false;
    for (int k = 0; k < q.depth; k++)
        if (!step_eq(p->steps[k], q.steps[k])) return false;
    for (int k = q.depth; k < p->depth; k++)
        if (!p->steps[k]) return true;
    return false;
}

/* Makes a value of an object type (`Tcp()`), by an `init` in which nothing
 * is called but such calls and built-in methods that order no list. */
typedef struct { const Iron_BorrowSummaries *table; int depth; bool calls; } InitCalls;

static bool only_makes(const Iron_BorrowSummaries *table, const Iron_Node *n, int depth);

static bool init_calls_visit(Iron_Visitor *v, Iron_Node *n) {
    InitCalls *x = v->ctx;
    if (n->kind == IRON_NODE_CALL) {
        if (!only_makes(x->table, n, x->depth + 1)) x->calls = true;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
        /* (A method of the object may be called on a global as well.) */
        if (iron_borrow_call_target(x->table, n) || !mc->object || !mc->method ||
            builtin_recv(expr_type(mc->object)) < 0 || strcmp(mc->method, "reverse") == 0 ||
            strcmp(mc->method, "sort") == 0)
            x->calls = true;
    }
    return !x->calls;
}

static bool only_makes(const Iron_BorrowSummaries *table, const Iron_Node *n, int depth) {
    const Iron_Node *of = ((const Iron_CallExpr *)n)->callee;
    const Iron_Symbol *sym = of && of->kind == IRON_NODE_IDENT ? ((const Iron_Ident *)of)->resolved_sym : NULL;
    if (!sym || sym->sym_kind != IRON_SYM_TYPE || depth > 8) return false;
    const Iron_Node *init = iron_borrow_call_target(table, (Iron_Node *)n);
    if (!init) return true;
    if (init->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)init)->body) return false;
    InitCalls x = { table, depth, false };
    Iron_Visitor v = { &x, init_calls_visit, NULL };
    iron_ast_walk(((const Iron_MethodDecl *)init)->body, &v);
    return !x.calls;
}

/* `n` may move the elements of a list on the way to a subject: a method of
 * the list other than `push`, a call that is given the list or what it is
 * in, and any call when others can reach the list. */
static void arm_moves(ArmFlow *af, void *state, const Iron_Node *n) {
    Operands *c = af->c;
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL) return;
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    const Iron_Node *callee = iron_borrow_call_target(c->summaries, (Iron_Node *)n);
    bool builtin = !callee && receiver && builtin_recv(expr_type(receiver)) >= 0;
    if (builtin) {
        const char *m = ((const Iron_MethodCallExpr *)n)->method;
        const Iron_BorrowBuiltin *b =
            iron_borrow_builtin((Iron_BorrowBuiltinRecv)builtin_recv(expr_type(receiver)), m);
        bool orders = m && (strcmp(m, "reverse") == 0 || strcmp(m, "sort") == 0 || strcmp(m, "free") == 0);
        if (m && (strcmp(m, "push") == 0 ||
                  (!orders && b && (!b->summary || !strstr(b->summary, "restructures(self)")))))
            return;
    } else if (n->kind == IRON_NODE_CALL && !callee && !value_call((const Iron_CallExpr *)n)) {
        return;
    }
    for (int i = 0; i < af->count; i++) {
        const PlaceArm *arm = &c->place_arms[i];
        if (!arm->lent || !arm_plane(af, state, ARM_LENT)[i]) continue;
        bool element = arm->path.cut;
        for (int k = 0; !element && k < arm->path.depth; k++) element = !arm->path.steps[k];
        if (!element) continue;
        bool moved = around_element(c, arm, receiver);
        for (int k = 0; !moved && !builtin && k < argc; k++) moved = around_element(c, arm, args[k]);
        /* (Not the method of an interface or a `var` parameter given an
         * element: what they reach otherwise is a list of the program.) */
        if (!moved && !builtin && (arm->path.alias >= 0 || is_shared_local(c, &arm->path)))
            moved = n->kind != IRON_NODE_CALL || !only_makes(c->summaries, n, 0);
        if (moved) arm_plane(af, state, ARM_MOVED)[i] = 1;
    }
}

/* A change that frees nothing is in no list: a number assigned to a part of
 * the value, a method of its own type called on it (after `is`). */
static void arm_direct_change(ArmFlow *af, void *state, const Iron_Node *n) {
    Operands *c = af->c;
    const Iron_Node *place = NULL, *callee = NULL;
    if (n->kind == IRON_NODE_ASSIGN) {
        place = ((const Iron_AssignStmt *)n)->target;
    } else if (n->kind == IRON_NODE_METHOD_CALL) {
        callee = iron_borrow_call_target(c->summaries, (Iron_Node *)n);
        if (!callee || callee->kind != IRON_NODE_METHOD_DECL || ((const Iron_MethodDecl *)callee)->is_readonly ||
            iron_method_recv_count((const Iron_MethodDecl *)callee) == 0)
            return;
        place = ((const Iron_MethodCallExpr *)n)->object;
    }
    Path q;
    if (!place || !path_of(c, c->summaries, place, &q)) return;
    for (int i = 0; i < af->count; i++) {
        const PlaceArm *arm = &c->place_arms[i];
        const Path *p = &arm->path;
        if (!arm->lent || !arm_plane(af, state, ARM_LENT)[i] || !same_variable(p, &q) || p->cut || q.cut ||
            (callee ? q.depth < p->depth : q.depth <= p->depth))
            continue;
        /* What lies behind a handle or in a list of the value is one. */
        bool in = true;
        for (int k = 0; in && k < p->depth; k++) in = step_eq(p->steps[k], q.steps[k]);
        for (int k = p->depth; in && k < q.depth; k++) {
            const Iron_Type *from = q.types[k];
            in = !(is_handle(from) || (!q.steps[k] && from && from->kind == IRON_TYPE_ARRAY && from->array.size < 0));
        }
        if (in && callee && is_handle(q.type)) in = false;
        if (!in || (!arm_plane(af, state, ARM_MOVED)[i] && other_element(c, arm->subject, place))) continue;
        Change ch;
        memset(&ch, 0, sizeof(ch));
        ch.kind = IRON_OPW_PARAM;
        ch.path = q;
        ch.at = n;
        ch.callee = callee;
        arm_mark(af, state, i, steps_known(p) && steps_known(&q), &ch);
    }
}

static void place_changes(Iron_Flow *f, void *state, Iron_Node *n) {
    ArmFlow *af = iron_flow_ctx(f);
    bool any = false;
    for (int i = 0; i < af->count && !any; i++) any = arm_plane(af, state, ARM_LENT)[i];
    for (int k = 0; k < (int)arrlen(af->names) && !any; k++) any = true;
    if (!any) return;
    ArmSink s = { af, state };
    bool view = g_view_walk, place = g_place_walk;
    g_view_walk = g_place_walk = true;
    node_changes(af->c, af->c->summaries, n, arm_sink, &s);
    g_view_walk = view;
    g_place_walk = place;
    arm_direct_change(af, state, n);
    arm_moves(af, state, n);
}

static void arm_init(Iron_Flow *f, void *state) {
    memset(state, 0, (size_t)ARM_PLANES * (size_t)((ArmFlow *)iron_flow_ctx(f))->count);
}
static void arm_copy(Iron_Flow *f, void *dst, const void *src) {
    memcpy(dst, src, (size_t)ARM_PLANES * (size_t)((ArmFlow *)iron_flow_ctx(f))->count);
}
static bool arm_join(Iron_Flow *f, void *dst, const void *src) {
    size_t n = (size_t)ARM_PLANES * (size_t)((ArmFlow *)iron_flow_ctx(f))->count;
    bool changed = false;
    for (size_t i = 0; i < n; i++)
        if (((const uint8_t *)src)[i] && !((uint8_t *)dst)[i]) changed = ((uint8_t *)dst)[i] = 1;
    return changed;
}

static void arm_expr(Iron_Flow *f, void *state, Iron_Node *n) {
    ArmFlow *af = iron_flow_ctx(f);
    if (n->kind == IRON_NODE_IDENT) {
        arm_read(f, state, n, true);
        return;
    }
    operands_used(af->c, f, state, n, arm_operand);
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL && n->kind != IRON_NODE_CONSTRUCT) {
        place_changes(f, state, n);
        return;
    }
    size_t size = (size_t)ARM_PLANES * (size_t)af->count;
    uint8_t *before = malloc(size);
    if (!before) { af->c->fn->incomplete = true; return; }
    memcpy(before, state, size);
    place_changes(f, state, n);
    if (memcmp(before, state, size) != 0) {
        af->before = before;
        operands_used(af->c, f, state, n, arm_operand);
        af->before = NULL;
    }
    free(before);
}

typedef struct { Iron_Flow *f; void *state; } ArmTask;

static bool arm_task_visit(Iron_Visitor *v, Iron_Node *n) {
    ArmTask *t = v->ctx;
    if (n->kind == IRON_NODE_IDENT) arm_read(t->f, t->state, n, true);
    return true;
}

static void arm_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    ArmFlow *af = iron_flow_ctx(f);
    if (n->kind == IRON_NODE_ASSIGN) {
        const Iron_AssignStmt *as = (const Iron_AssignStmt *)n;
        place_changes(f, state, n);
        /* The arm gave the place another value: it reads the one it
         * matched, and what is done to the new one is not done to that. */
        for (int i = 0; as->op == IRON_TOK_ASSIGN && i < af->count; i++)
            if (!arm_plane(af, state, ARM_MOVED)[i] &&
                gives_another(af->c, &af->c->place_arms[i], as->target))
                arm_plane(af, state, ARM_LENT)[i] = 0;
    } else if (n->kind == IRON_NODE_SPAWN && ((const Iron_SpawnStmt *)n)->body) {
        ArmTask t = { f, state };
        Iron_Visitor v = { &t, arm_task_visit, NULL };
        iron_ast_walk(((const Iron_SpawnStmt *)n)->body, &v);
    }
}

static void arm_declare(Iron_Flow *f, void *state, Iron_FlowBinding binding, const Iron_Node *init) {
    ArmFlow *af = iron_flow_ctx(f);
    (void)init;
    for (int i = 0; i < af->count; i++) {
        const PlaceArm *arm = &af->c->place_arms[i];
        if (!iron_flow_binding_eq(arm->binding, binding)) continue;
        arm_plane(af, state, ARM_LENT)[i] = arm->lent;
        arm_plane(af, state, ARM_STALE)[i] = arm_plane(af, state, ARM_MAY_BE_STALE)[i] = 0;
        arm_plane(af, state, ARM_MOVED)[i] = 0;
    }
}

static void arm_scope_exit(Iron_Flow *f, void *state, const Iron_Node *scope,
                           const Iron_FlowBinding *locals, int count, Iron_FlowExitKind kind) {
    ArmFlow *af = iron_flow_ctx(f);
    (void)scope; (void)kind;
    for (int k = 0; k < count; k++)
        for (int i = 0; i < af->count; i++)
            if (iron_flow_binding_eq(af->c->place_arms[i].binding, locals[k]))
                arm_plane(af, state, ARM_LENT)[i] = 0;
}

static void check_place_arms(Operands *c) {
    ArmFlow af = { .c = c, .count = (int)arrlen(c->place_arms) };
    if (af.count == 0) return;
    Iron_Visitor types = { &af, arm_type_visit, NULL };
    iron_ast_walk((Iron_Node *)c->fn->decl, &types);
    bool any = false;
    for (int i = 0; i < af.count; i++) {
        PlaceArm *arm = &c->place_arms[i];
        /* (One that is never read has no type here.) */
        if (arm->lent && (!arm->type || !bytes_go_stale(arm->type))) arm->lent = false;
        any |= arm->lent;
    }
    if (any) {
        Iron_Visitor v = { &af, arm_scan_visit, NULL };
        iron_ast_walk((Iron_Node *)c->fn->decl, &v);
    }
    if (any) {
        Iron_FlowClient client;
        memset(&client, 0, sizeof(client));
        client.ctx = &af;
        client.state_size = (size_t)ARM_PLANES * (size_t)af.count;
        client.init = arm_init;
        client.copy = arm_copy;
        client.join = arm_join;
        client.declare = arm_declare;
        client.expr = arm_expr;
        client.stmt = arm_stmt;
        client.scope_exit = arm_scope_exit;
        client.closure = view_closure;
        if (!iron_flow_run(&client, (Iron_Node *)c->fn->decl, c->arena, NULL)) c->fn->incomplete = true;
    }
    arrfree(af.aliases);
    arrfree(af.names);
}

/* ── What a type match keeps in place while an arm runs (#2411) ───────────
 *
 * A type match that is lent its subject (note_place_match) holds it until
 * the match is left, and the program stops where an arm changes what the
 * hold cannot follow (hir_to_lir.c, lower_lent_subject). Here the checker
 * says so first, E0377 at the change, whether or not the arm reads its
 * binding afterwards and in an arm that binds nothing as well: the hold
 * does not wait for a read. What stops:
 *
 *   - a growable list on the way to the subject that is cleared, taken,
 *     replaced or freed, by itself or with a value around it. It may grow,
 *     be reversed, and gain and lose other elements (#2310). Kept in
 *     columns (`layout: soa`) it may not change at all;
 *   - `remove` or `pop` of the element the subject is or lies in, out of a
 *     bounded vector too. Which element that is by now is followed as a
 *     distance from the index that was matched (PinShift): an element in
 *     front of it that comes or goes moves it by one. An index that is not
 *     shown to be another element's counts as its own;
 *   - a map on the way: any change of it, of another key too;
 *   - a list, a map, a set or a builder the matched value owns, in its own
 *     bytes, that a method called on the place grows, clears or replaces.
 *     In the arm of an implementor the method is that implementor's. What
 *     lies in an element of such a list, and a String, is not held;
 *   - a part of the binding of an arm around it, or of what a map lends,
 *     that is replaced: nothing parks that value.
 *
 * A change under the same variable is reported. One that only may reach the
 * place (a function value, another handle of the type, a method of the
 * interface this cannot name) is not: such an arm is right far more often
 * than not (as in "A part of an interface value"). It leaves the function
 * not fully verified, and `strict` reports it (E0381). */

#define PIN_LEVELS 6
#define PIN_FAR    100
#define PIN_NEAR   8

typedef struct PinMatch {
    const Iron_MatchStmt *match;
    Path                  path;      /* of the subject */
    int                   under;     /* steps of the place the arm around it was lent; -1: no such arm */
    bool                  on_local;  /* that arm is of a match on a local */
    const Iron_Node      *index[PIN_LEVELS];   /* of each element step of `path`; NULL: not known */
    int                   levels;
    const Iron_Pattern   *around;    /* the pattern of that arm */
    NodeSet              *moved;     /* the variables an arm assigns or gives to a call */
    struct { const Iron_Node *key; int value; } *in;   /* a node of an arm -> the arm, case_count for `else` */
} PinMatch;

/* How far the element matched is from its index by now: between lo and hi. */
typedef struct {
    signed char lo, hi;
    signed char behind;      /* so many elements at least lie behind it, put there by the arm */
} PinShift;

typedef struct {
    bool     entered;
    bool     kept;       /* the place still holds the value that was matched, on some path */
    bool     maybe;      /* it may: a function replaced it, or an element that may be this one was */
    bool     renamed;    /* a number in a field may have changed: `self.cur` may name another element */
    PinShift at[PIN_LEVELS];
} PinState;

typedef struct { Operands *c; int count; } PinFlow;

typedef enum { PIN_OTHER_BEFORE, PIN_OTHER_BEHIND, PIN_OTHER, PIN_ITSELF, PIN_MAYBE } PinIndex;

static const Iron_Node *path_root_ident(const Operands *c, const Iron_Node *e) {
    for (int guard = 0; e && guard < 64; guard++) {
        if (e->kind == IRON_NODE_IDENT) return e;
        if (e->kind == IRON_NODE_FIELD_ACCESS) e = ((const Iron_FieldAccess *)e)->object;
        else if (e->kind == IRON_NODE_UNARY) e = ((const Iron_UnaryExpr *)e)->operand;
        else if (e->kind == IRON_NODE_INDEX) e = ((const Iron_IndexExpr *)e)->object;
        else if (e->kind == IRON_NODE_METHOD_CALL && is_getter(c->summaries, e))
            e = ((const Iron_MethodCallExpr *)e)->object;
        else return NULL;
    }
    return NULL;
}

static int element_steps(const Path *p, int depth) {
    int n = 0;
    for (int k = 0; k < depth && k < p->depth; k++) n += !p->steps[k];
    return n;
}

/* The index each of the first element steps of the place `e` is written
 * with; how many are known. A name that is not the variable the place
 * starts at (a view of a list) tells none. */
static int written_indexes(const Operands *c, const Iron_Node *e, const Path *p,
                           const Iron_Node **out, int max) {
    const Iron_Node *root = path_root_ident(c, e), *chain[16];
    if (!root || p->cut) return 0;
    bool self = ((const Iron_Ident *)root)->name && strcmp(((const Iron_Ident *)root)->name, "self") == 0;
    if (p->self ? !self : self || iron_flow_ident_binding(root).decl != p->decl) return 0;
    int n = index_chain(c, e, chain, 16);
    for (int k = 0; k < n && k < max; k++) out[k] = chain[n - 1 - k];
    return n < max ? n : max;
}

typedef struct { PinMatch *m; int arm; } ArmNodes;

static bool arm_nodes_visit(Iron_Visitor *v, Iron_Node *n) {
    ArmNodes *a = v->ctx;
    hmput(a->m->in, (const Iron_Node *)n, a->arm);
    const Iron_Node *to = n->kind == IRON_NODE_ASSIGN ? ((const Iron_AssignStmt *)n)->target : NULL;
    if (to && to->kind == IRON_NODE_IDENT) hmput(a->m->moved, iron_flow_ident_binding(to).decl, 1);
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL) {
        Iron_Node **args;
        int argc;
        const Iron_Node *receiver;
        call_parts(n, &receiver, &args, &argc);
        for (int i = 0; i < argc; i++) {
            const Iron_Node *x = args[i];
            while (x && x->kind == IRON_NODE_UNARY) x = ((const Iron_UnaryExpr *)x)->operand;
            if (x && x->kind == IRON_NODE_IDENT && !fixed_binding(x))
                hmput(a->m->moved, iron_flow_ident_binding(x).decl, 1);
        }
    }
    return true;
}

static void note_pin_match(Operands *c, const Iron_MatchStmt *ms, const Path *path) {
    PinMatch m;
    memset(&m, 0, sizeof(m));
    m.match = ms;
    m.path = *path;
    m.under = -1;
    const Iron_Node *root = path_root_ident(c, ms->subject);
    Iron_FlowBinding b = { NULL, NULL };
    if (root) b = iron_flow_ident_binding(root);
    for (int i = 0; b.decl && i < (int)arrlen(c->place_arms); i++)
        if (iron_flow_binding_eq(c->place_arms[i].binding, b)) {
            m.under = c->place_arms[i].path.depth;
            m.on_local = !c->place_arms[i].lent;
            m.around = (const Iron_Pattern *)b.decl;
        }
    m.levels = element_steps(path, path->depth);
    if (m.levels > PIN_LEVELS) m.levels = PIN_LEVELS;
    if (m.under < 0) {
        written_indexes(c, ms->subject, path, m.index, m.levels);
    } else {
        /* A part of the binding of an arm: the indexes of the match around
         * it, then its own. */
        for (int i = 0; i < (int)arrlen(c->pin_matches); i++) {
            PinMatch *o = &c->pin_matches[i];
            if (hmgeti(o->in, (const Iron_Node *)ms) < 0 || o->path.depth != m.under) continue;
            memcpy(m.index, o->index, sizeof(m.index));
        }
        const Iron_Node *chain[16];
        int n = index_chain(c, ms->subject, chain, 16), from = element_steps(path, m.under);
        for (int k = 0; k < n && from + k < m.levels; k++) m.index[from + k] = chain[n - 1 - k];
    }
    for (int i = 0; i <= ms->case_count; i++) {
        Iron_Node *body = ms->else_body;
        if (i < ms->case_count) {
            const Iron_MatchCase *mc = (const Iron_MatchCase *)ms->cases[i];
            if (!mc || mc->kind != IRON_NODE_MATCH_CASE) continue;
            body = mc->body;
        }
        if (!body) continue;
        ArmNodes a = { &m, i };
        Iron_Visitor v = { &a, arm_nodes_visit, NULL };
        iron_ast_walk(body, &v);
    }
    arrput(c->pin_matches, m);
}

static bool small_number(const Iron_Node *e, long *out) {
    const char *s = e && e->kind == IRON_NODE_INT_LIT ? ((const Iron_IntLit *)e)->value : NULL;
    size_t n = s ? strlen(s) : 0;
    if (n == 0 || n > 9 || strspn(s, "0123456789") != n) return false;
    *out = strtol(s, NULL, 10);
    return true;
}

/* Two places as they are written. */
static bool same_text(const Iron_Node *a, const Iron_Node *b) {
    for (int guard = 0; a && b && a->kind == b->kind && guard < 32; guard++) {
        if (a->kind == IRON_NODE_IDENT) {
            const Iron_Ident *x = (const Iron_Ident *)a, *y = (const Iron_Ident *)b;
            return x->resolved_sym == y->resolved_sym && x->name && y->name && strcmp(x->name, y->name) == 0;
        }
        if (a->kind != IRON_NODE_FIELD_ACCESS) return false;
        const Iron_FieldAccess *x = (const Iron_FieldAccess *)a, *y = (const Iron_FieldAccess *)b;
        if (!x->field || !y->field || strcmp(x->field, y->field) != 0) return false;
        a = x->object;
        b = y->object;
    }
    return false;
}

/* The index `e` as a name that means one number for as long as the match
 * runs, and a number added to it. The name: a binding that is never given
 * another value, a variable no arm changes, or a field while nothing that
 * may change a field has run. NULL: the number alone. */
static bool index_parts(const Operands *c, const PinMatch *m, const PinState *s, const Iron_Node *e,
                        const Iron_Node **name, long *number) {
    long sum = 0, by;
    *name = NULL;
    for (int guard = 0; e && guard < 16; guard++) {
        if (small_number(e, &by)) {
            *number = sum + by;
            return true;
        }
        if (e->kind == IRON_NODE_BINARY) {
            const Iron_BinaryExpr *b = (const Iron_BinaryExpr *)e;
            bool minus = b->op == (Iron_OpKind)IRON_TOK_MINUS;
            if ((!minus && b->op != (Iron_OpKind)IRON_TOK_PLUS) || !small_number(b->right, &by)) return false;
            sum += minus ? -by : by;
            e = b->left;
            continue;
        }
        *number = sum;
        *name = e;
        if (e->kind == IRON_NODE_FIELD_ACCESS) return !s->renamed;
        if (e->kind != IRON_NODE_IDENT) return false;
        const Iron_Node *d = iron_flow_ident_binding(e).decl;
        const Iron_Symbol *sym = ((const Iron_Ident *)e)->resolved_sym;
        if (!d && sym) d = sym->decl_node;
        if (d && d->kind == IRON_NODE_VAL_DECL && ((const Iron_ValDecl *)d)->binding_count == 0) {
            /* What the name was made of says more, when that means the same now. */
            const Iron_Node *of = ((const Iron_ValDecl *)d)->init, *root = of;
            if (root && root->kind == IRON_NODE_BINARY) root = ((const Iron_BinaryExpr *)root)->left;
            bool inner = hmgeti(((PinMatch *)m)->in, d) >= 0;
            if (small_number(of, &by) ||
                (root && root->kind == IRON_NODE_IDENT && (inner || fixed_binding(root)) &&
                 (root == of || small_number(((const Iron_BinaryExpr *)of)->right, &by)))) {
                e = of;
                continue;
            }
            return true;
        }
        if (fixed_binding(e)) return true;
        return d && d->kind == IRON_NODE_VAR_DECL && !((const Iron_VarDecl *)d)->is_global &&
               !shared_has(c, sym) && hmgeti(((PinMatch *)m)->moved, d) < 0;
    }
    return false;
}

/* Which element `index` names now, against the one that was matched with
 * `matched` and has moved by `by` since. */
static PinIndex pin_index(const Operands *c, const PinMatch *m, const PinState *s, const Iron_Node *matched,
                          const Iron_Node *index, PinShift by) {
    const Iron_Node *mn, *in;
    long mi, i;
    if (!index || !index_parts(c, m, s, index, &in, &i)) return PIN_MAYBE;
    if (matched && index_parts(c, m, s, matched, &mn, &mi) && (mn ? in && same_text(mn, in) : !in)) {
        long off = i - mi;
        if (off < by.lo) return PIN_OTHER_BEFORE;
        if (off > by.hi) return PIN_OTHER_BEHIND;
        return by.lo == by.hi ? PIN_ITSELF : PIN_MAYBE;
    }
    /* No index is below 0. */
    return !in && i < by.lo ? PIN_OTHER_BEFORE : PIN_MAYBE;
}

static void pin_shift(PinShift *s, int lo, int hi) {
    lo += s->lo;
    hi += s->hi;
    s->lo = (signed char)(lo < -PIN_NEAR ? -PIN_FAR : lo > PIN_NEAR ? PIN_NEAR : lo);
    s->hi = (signed char)(hi > PIN_NEAR ? PIN_FAR : hi < -PIN_NEAR ? -PIN_NEAR : hi);
}

static void pin_lost(PinShift *s) {
    s->behind = 0;
    s->lo = -PIN_FAR;
    s->hi = PIN_FAR;
}

typedef enum { PIN_NO, PIN_MAY, PIN_YES } PinHit;

static PinHit object_owns_growable(const Iron_ObjectDecl *od, int depth);

static bool growable(const Iron_Type *t) {
    t = referred(t);
    return t && t->kind == IRON_TYPE_ARRAY && t->array.size < 0 && !t->array.is_bounded;
}

static bool is_table(const Iron_Type *t) {
    t = referred(t);
    return named(t, "Map") || named(t, "Set");
}

/* The objects that implement the interface `it`, in the order they are declared. */
static const Iron_ObjectDecl *next_object_of(const Iron_Type *it, int *at) {
    const Iron_Program *program = iron_borrow_structural_program();
    const char *iface = it && it->kind == IRON_TYPE_INTERFACE && it->interface.decl ? it->interface.decl->name : NULL;
    while (program && iface && *at < program->decl_count + program->prelude_decl_count) {
        const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)program->decls[(*at)++];
        if (!od || od->kind != IRON_NODE_OBJECT_DECL || !od->name) continue;
        for (int k = 0; od->implements_names && k < od->implements_count; k++)
            if (od->implements_names[k] && strcmp(od->implements_names[k], iface) == 0) return od;
    }
    return NULL;
}

/* An interface value may own what one of its objects owns. An interface in
 * an interface is looked into twice, then it may own anything. */
static PinHit interface_owns_growable(const Iron_Type *t, int depth) {
    const Iron_ObjectDecl *od;
    bool any = false;
    for (int at = 0; (od = next_object_of(t, &at)) != NULL; any = true)
        if (object_owns_growable(od, depth + 5) != PIN_NO) return PIN_MAY;
    return any ? PIN_NO : PIN_MAY;
}

/* Does a value of type `t` own a buffer that is held with it: a growable
 * list, a map, a set or a builder in its own bytes? (A String is kept.) An
 * interface value may, by what it holds. */
static PinHit owns_growable(const Iron_Type *t, int depth) {
    if (!t || depth > 12) return PIN_MAY;
    switch ((int)t->kind) {
        case IRON_TYPE_NULLABLE: return owns_growable(t->nullable.inner, depth + 1);
        case IRON_TYPE_ARRAY:
            return t->array.size < 0 && !t->array.is_bounded ? PIN_YES : owns_growable(t->array.elem, depth + 1);
        case IRON_TYPE_TUPLE: {
            PinHit most = PIN_NO;
            for (int i = 0; i < t->tuple.elem_count; i++) {
                PinHit h = owns_growable(t->tuple.elem_types[i], depth + 1);
                if (h > most) most = h;
            }
            return most;
        }
        case IRON_TYPE_INTERFACE: return interface_owns_growable(t, depth);
        case IRON_TYPE_ENUM: return !t->enu.decl || t->enu.decl->has_payloads ? PIN_MAY : PIN_NO;
        case IRON_TYPE_OBJECT:
            return is_table(t) || named(t, "StringBuilder") ? PIN_YES : object_owns_growable(t->object.decl, depth + 1);
        default: return PIN_NO;
    }
}

static PinHit object_owns_growable(const Iron_ObjectDecl *od, int depth) {
    if (!od || od->generic_param_count > 0) return PIN_MAY;
    PinHit most = PIN_NO;
    for (int i = 0; i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        if (!f || f->kind != IRON_NODE_FIELD) continue;
        PinHit h = owns_growable(f->resolved_type ? f->resolved_type : f->field_type_cached, depth);
        if (h > most) most = h;
    }
    return most;
}

/* The steps `from..depth` lie in the bytes of the value they start at. */
static bool in_own_bytes(const char *const *steps, const Iron_Type *const *types, int from, int depth) {
    for (int k = from; k < depth; k++)
        if (is_handle(types[k]) || (!steps[k] && (growable(types[k]) || is_table(types[k])))) return false;
    return true;
}

/* Does the method `md` of an implementor change a buffer its receiver owns? */
static PinHit method_grows(const Iron_Node *md, const Iron_ObjectDecl *od) {
    if (object_owns_growable(od, 0) == PIN_NO) return PIN_NO;
    if (!md || md->kind != IRON_NODE_METHOD_DECL || !((const Iron_MethodDecl *)md)->body) return PIN_MAY;
    if (((const Iron_MethodDecl *)md)->is_readonly) return PIN_NO;
    const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(md);
    PinHit hit = PIN_NO;
    for (int i = 0; i < (int)arrlen(ws); i++) {
        const Iron_OperandWrite *w = &ws[i];
        if (w->kind == IRON_OPW_ALL && !w->listed) hit = PIN_MAY;
        if (w->kind != IRON_OPW_SELF || !in_own_bytes(w->steps, w->types, 0, w->depth)) continue;
        const Iron_Type *t = w->types[0];
        if (w->depth > 0) t = step_type(w->types[w->depth - 1], w->steps[w->depth - 1]);
        PinHit owns = owns_growable(t, 0);
        if (owns == PIN_YES && !w->inside && !w->opaque) return PIN_YES;
        if (owns != PIN_NO) hit = PIN_MAY;
    }
    return hit;
}

static const Iron_ObjectDecl *next_implementor(const PinMatch *m, int *at) {
    return next_object_of(strip_null(((const Iron_ExprNode *)m->match->subject)->resolved_type), at);
}

static const char *arm_names(const PinMatch *m, int arm) {
    const Iron_MatchCase *mc = arm < m->match->case_count ? (const Iron_MatchCase *)m->match->cases[arm] : NULL;
    const Iron_Node *pat = mc && mc->kind == IRON_NODE_MATCH_CASE ? mc->pattern : NULL;
    return pat && pat->kind == IRON_NODE_PATTERN ? ((const Iron_Pattern *)pat)->variant_name : NULL;
}

/* May the value be an `od` in arm `arm`? In `else`: one no other arm names. */
static bool in_arm(const PinMatch *m, int arm, const Iron_ObjectDecl *od) {
    const char *of = arm_names(m, arm);
    if (of) return strcmp(of, od->name) == 0;
    for (int k = 0; k < m->match->case_count; k++) {
        const char *name = arm_names(m, k);
        if (name && strcmp(name, od->name) == 0) return false;
    }
    return true;
}

/* The implementors the value may be of in arm `arm`, and the worst that
 * `method` (NULL: some method of the interface) does to one of them;
 * PIN_YES only when it is so for each. `owns`: does each (YES) or one
 * (MAY) of them own such a buffer? */
static PinHit arm_value(const Operands *c, const PinMatch *m, int arm, const char *method, PinHit *owns) {
    const Iron_InterfaceDecl *id = strip_null(((const Iron_ExprNode *)m->match->subject)->resolved_type)->interface.decl;
    int all = 0, yes = 0, some = 0, own = 0, any = 0;
    const Iron_ObjectDecl *od;
    for (int at = 0; (od = next_implementor(m, &at)) != NULL;) {
        if (!in_arm(m, arm, od)) continue;
        all++;
        PinHit has = object_owns_growable(od, 0);
        own += has == PIN_YES;
        any += has != PIN_NO;
        int changing = 0, grows = 0, may = 0;
        for (int k = 0; id && k < id->method_count; k++) {
            const Iron_FuncDecl *sig = (const Iron_FuncDecl *)id->method_sigs[k];
            if (!sig || !sig->name || (method && strcmp(sig->name, method) != 0)) continue;
            const Iron_Node *md = iron_borrow_method_decl(c->summaries, od->name, sig->name);
            if (md && md->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)md)->is_readonly) continue;
            PinHit h = method_grows(md, od);
            changing++;
            grows += h == PIN_YES;
            may += h != PIN_NO;
        }
        yes += changing > 0 && grows == changing;
        some += may > 0;
    }
    if (owns) *owns = all == 0 ? PIN_MAY : own == all ? PIN_YES : any > 0 ? PIN_MAY : PIN_NO;
    return all == 0 ? PIN_MAY : yes == all ? PIN_YES : some > 0 ? PIN_MAY : PIN_NO;
}

/* Does the part of an `od` that the steps `from..` of `q` lead to own a
 * buffer held with the value? No when it has no such part. */
static PinHit part_owns(const Iron_ObjectDecl *od, const Path *q, int from) {
    const Iron_Type *t = NULL;
    for (int k = from; k < q->depth; k++) {
        if (k == from) {
            for (int i = 0; q->steps[k] && i < od->field_count && !t; i++) {
                const Iron_Field *f = (const Iron_Field *)od->fields[i];
                if (f && f->kind == IRON_NODE_FIELD && f->name && strcmp(f->name, q->steps[k]) == 0)
                    t = f->resolved_type ? f->resolved_type : f->field_type_cached;
            }
        } else {
            if (is_handle(t) || (!q->steps[k] && (growable(t) || is_table(t)))) return PIN_NO;
            t = step_type(t, q->steps[k]);
        }
        if (!t) return PIN_NO;
    }
    return t ? owns_growable(t, 0) : PIN_NO;
}

/* A change of a part of the value, by a function that is given the place.
 * The list of an interface method does not say whose part it is: certain
 * when the value is of the only implementor that has it. */
static PinHit part_hit(const PinMatch *m, int arm, const Path *q) {
    int here = 0, hit = 0, may = 0, others = 0;
    const Iron_ObjectDecl *od;
    for (int at = 0; (od = next_implementor(m, &at)) != NULL;) {
        PinHit owns = part_owns(od, q, m->path.depth);
        bool in = in_arm(m, arm, od);
        here += in;
        hit += in && owns == PIN_YES;
        may += in && owns != PIN_NO;
        others += !in && owns != PIN_NO;
    }
    return may == 0 ? PIN_NO : hit == here && others == 0 ? PIN_YES : PIN_MAY;
}

/* Does letting go of a value of the arm run a `drop` block? */
static bool arm_drops(const PinMatch *m, int arm) {
    const Iron_ObjectDecl *od;
    for (int at = 0; (od = next_implementor(m, &at)) != NULL;)
        for (int i = 0; in_arm(m, arm, od) && i < od->field_count; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            const Iron_Type *t = f && f->kind == IRON_NODE_FIELD
                ? (f->resolved_type ? f->resolved_type : f->field_type_cached) : NULL;
            if (t && arrlen(blocks_of(t)) > 0) return true;
        }
    return false;
}

typedef struct { const Path *q; bool found; } SamePlace;

static void same_place_sink(void *ctx, const Change *ch) {
    SamePlace *x = ctx;
    if (ch->kind != IRON_OPW_PARAM || ch->path.depth != x->q->depth || ch->path.adds != x->q->adds ||
        !same_variable(&ch->path, x->q))
        return;
    bool eq = true;
    for (int k = 0; eq && k < x->q->depth; k++) eq = step_eq(ch->path.steps[k], x->q->steps[k]);
    x->found |= eq;
}

/* A change brought by the call of an interface method is what some
 * implementor does: does each do it that the receiver may be here? */
static bool each_does(const Operands *c, const PinMatch *m, const Change *ch) {
    if (!ch->callee || !ch->at || !iron_borrow_operand_is_signature(ch->callee)) return true;
    const Iron_Node **impls = NULL;
    iron_borrow_operand_implementations(c->summaries, ch->callee, &impls);
    const Iron_Node *to = ch->at->kind == IRON_NODE_METHOD_CALL ? ((const Iron_MethodCallExpr *)ch->at)->object : NULL;
    Path r;
    bool around = m->around && m->around->variant_name && to && path_of(c, c->summaries, to, &r) &&
                  same_variable(&r, &m->path) && r.depth == m->under;
    bool each = true;
    for (int i = 0; each && i < (int)arrlen(impls); i++) {
        if (impls[i]->kind != IRON_NODE_METHOD_DECL) continue;
        const char *of = ((const Iron_MethodDecl *)impls[i])->type_name;
        if (around && of && strcmp(of, m->around->variant_name) != 0) continue;
        SamePlace x = { &ch->path, false };
        const Iron_OperandWrite *ws = iron_borrow_structural_writes_of(impls[i]);
        write_changes(c, c->summaries, ch->at, impls[i], ws, (int)arrlen(ws), false, same_place_sink, &x);
        each = x.found;
    }
    arrfree(impls);
    return each;
}

/* The name of the method, when `ch` is made by a call of one of the
 * interface on the place `p` itself; NULL otherwise. */
static const char *pin_direct(const Operands *c, const Path *p, const Change *ch) {
    const Iron_Node *to = ch->at && ch->at->kind == IRON_NODE_METHOD_CALL
        ? ((const Iron_MethodCallExpr *)ch->at)->object : NULL;
    Path r;
    if (!to || ch->through != to || !ch->callee || ch->callee->kind != IRON_NODE_FUNC_DECL ||
        !iron_borrow_operand_is_signature(ch->callee) || !path_of(c, c->summaries, to, &r) || r.depth != p->depth)
        return NULL;
    return ((const Iron_FuncDecl *)ch->callee)->name;
}

/* What the change `ch`, made in arm `arm`, does to what match `m`
 * keeps. Moves the element in `s` when it only moves. `*level`: the step
 * of the list or map that is changed, -1 for the value itself. */
static PinHit pin_hit(const Operands *c, const PinMatch *m, int arm, PinState *s, const Change *ch,
                      int *level) {
    const Path *p = &m->path, *q = &ch->path;
    *level = -1;
    if (ch->given || ch->impl || ch->kind == IRON_OPW_CALLS || ch->kind == IRON_OPW_BLOCKS) return PIN_NO;
    /* A lambda or a function that is known here: what it changes is told apart. */
    if (ch->kind == IRON_OPW_UNKNOWN && (ch->arg_known || bound_to_function(ch->fn_decl))) return PIN_NO;
    Hold h;
    memset(&h, 0, sizeof(h));
    h.how = HELD_VALUE;
    h.path = *p;
    h.expr = m->match->subject;
    PinHit owns;
    bool lists = false, unparked = m->under >= 0;
    for (int k = 0; k < p->depth; k++)
        if (!p->steps[k]) {
            if (growable(p->types[k]) || is_table(p->types[k])) lists = true;
            if (is_table(p->types[k])) unparked = true;
        }
    bool same = ch->kind == IRON_OPW_PARAM && same_variable(p, q);
    if (!same || p->cut || q->cut || (q->opaque && q->depth <= p->depth)) {
        if (ch->kind == IRON_OPW_ALL &&
            (ch->listed || (p->alias < 0 && !is_shared_local(c, p)) || is_constant_global(p)))
            return PIN_NO;
        if (!change_hits(c, &h, ch)) return PIN_NO;
        for (int k = 0; k < m->levels; k++) {
            int behind = q->adds ? s->at[k].behind : 0, lo = q->adds ? s->at[k].lo : -PIN_FAR;
            pin_lost(&s->at[k]);
            s->at[k].behind = (signed char)behind;
            s->at[k].lo = (signed char)lo;
        }
        /* Another list of the type that is added to, or a value that is
         * replaced where it is parked. */
        if (q->adds && !p->cut && !q->cut) return PIN_NO;
        if (lists && !(ch->kind == IRON_OPW_PARAM && q->inside)) return PIN_MAY;
        arm_value(c, m, arm, NULL, &owns);
        return s->maybe && owns != PIN_NO && (q->inside || unparked || ch->kind != IRON_OPW_PARAM) ? PIN_MAY : PIN_NO;
    }
    /* The same variable: do the steps lead to the subject? */
    const Iron_Node *place = ch->through, *ix[PIN_LEVELS] = { NULL };
    if (!place && ch->at && ch->at->kind == IRON_NODE_ASSIGN) place = ((const Iron_AssignStmt *)ch->at)->target;
    if (!place && ch->at && ch->at->kind == IRON_NODE_METHOD_CALL) place = ((const Iron_MethodCallExpr *)ch->at)->object;
    if (place) written_indexes(c, place, q, ix, PIN_LEVELS);
    const Iron_MethodCallExpr *mc = !ch->callee && ch->at && ch->at->kind == IRON_NODE_METHOD_CALL
        ? (const Iron_MethodCallExpr *)ch->at : NULL;
    const char *method = mc ? mc->method : NULL;
    int last = element_steps(q, q->depth);
    if (method && strncmp(method, "set", 3) == 0 && mc->arg_count == 2 && last > 0 && last <= PIN_LEVELS)
        ix[last - 1] = mc->args[0];
    int common = p->depth < q->depth ? p->depth : q->depth, e = 0;
    bool sure = true;
    for (int k = 0; k < common; k++) {
        if (!step_eq(p->steps[k], q->steps[k])) return PIN_NO;
        if (p->steps[k]) continue;
        if (e < m->levels && !is_table(p->types[k])) {
            PinIndex at = pin_index(c, m, s, m->index[e], ix[e], s->at[e]);
            if (at < PIN_ITSELF) return PIN_NO;
            if (at == PIN_MAYBE) sure = false;
        }
        e++;
    }
    if (q->depth < p->depth && q->inside) return PIN_NO;   /* what it does to the part is an entry of its own */
    if (q->depth < p->depth && !p->steps[q->depth]) {
        /* A list or a map on the way. */
        const Iron_Type *lt = p->types[q->depth];
        *level = q->depth;
        if (is_table(lt)) return sure ? PIN_YES : PIN_MAY;
        const Iron_Type *at = referred(lt);
        bool columns = at && at->kind == IRON_TYPE_ARRAY && at->array.layout_hint == 1;
        PinShift none = { -PIN_FAR, PIN_FAR, 0 }, *shift = e < m->levels ? &s->at[e] : &none;
        const Iron_Node *matched = e < m->levels ? m->index[e] : NULL;
        const Iron_Node *arg = mc && mc->arg_count > 0 ? mc->args[0] : NULL;
        if (q->adds) {
            if (columns) return sure ? PIN_YES : PIN_MAY;
            if (method && strcmp(method, "push") == 0) {
                if (sure && shift->behind < PIN_NEAR) shift->behind++;
            } else if (method && strcmp(method, "insert") == 0) {
                long i;
                PinIndex to = pin_index(c, m, s, matched, arg, *shift);
                bool front = to == PIN_OTHER_BEFORE || to == PIN_ITSELF || (small_number(arg, &i) && i <= shift->lo);
                if (front && !sure) front = false, to = PIN_MAYBE;
                if (to != PIN_OTHER_BEHIND) pin_shift(shift, front ? 1 : 0, 1);
            } else if (!method) {
                shift->hi = PIN_FAR;
            }
            return PIN_NO;
        }
        if (method && (strcmp(method, "remove") == 0 || strcmp(method, "pop") == 0)) {
            PinIndex gone = strcmp(method, "remove") == 0 ? pin_index(c, m, s, matched, arg, *shift)
                            : shift->behind > 0 ? PIN_OTHER_BEHIND : PIN_MAYBE;
            if (columns) return sure ? PIN_YES : PIN_MAY;
            if (gone != PIN_OTHER_BEFORE && shift->behind > 0) shift->behind--;
            if (gone == PIN_OTHER_BEHIND) return PIN_NO;
            pin_shift(shift, -1, gone == PIN_OTHER_BEFORE && sure ? -1 : 0);
            if (gone == PIN_OTHER_BEFORE) return PIN_NO;
            /* The arm gave the place another value: what it was lent is
             * parked, and the element may go, unless a list further on the
             * way goes with it. */
            for (int k = q->depth + 1; k < p->depth; k++)
                if (!p->steps[k] && (growable(p->types[k]) || is_table(p->types[k])) && !is_handle(p->types[k]))
                    return sure ? PIN_YES : PIN_MAY;
            if (!sure && s->kept) return PIN_MAY;
            return s->kept ? PIN_YES : s->maybe ? PIN_MAY : PIN_NO;
        }
        if (growable(lt)) return sure ? PIN_YES : PIN_MAY;
        if (!mc && ch->callee) return PIN_MAY;   /* a bounded vector: which element it takes is not said */
        /* A vector or an array that is replaced parks the value. */
    }
    if (q->depth <= p->depth) {
        bool handle = false;
        for (int k = q->depth; k < p->depth; k++) {
            if (is_handle(p->types[k])) handle = true;
            if (k > q->depth && !p->steps[k] && (growable(p->types[k]) || is_table(p->types[k]))) {
                *level = k;
                return handle || !sure ? PIN_MAY : PIN_YES;
            }
        }
        *level = -1;
        if (!s->maybe || handle) return PIN_NO;
        PinHit most = s->kept && sure ? PIN_YES : PIN_MAY;
        /* (A local nothing else can reach is guarded as a whole.) */
        bool guarded = m->on_local && q->depth > m->under && !is_shared_local(c, p);
        if (q->inside) {
            PinHit hit = guarded ? PIN_YES : arm_value(c, m, arm, pin_direct(c, p, ch), NULL);
            return hit < most ? hit : most;
        }
        if (moves_out(ch->at) || (unparked && q->depth > m->under)) {
            arm_value(c, m, arm, NULL, &owns);
            if (owns != PIN_YES && m->under >= 0 && !moves_out(ch->at) && (guarded || arm_drops(m, arm)))
                owns = PIN_YES;
            return owns < most ? owns : most;
        }
        /* The value is parked. A `set` at the index names the element; what
         * a function did it may have done. */
        s->kept = false;
        if (sure && mc && p->depth == q->depth) s->maybe = false;
        return PIN_NO;
    }
    /* A part of the value: for a method called on the place, what the
     * method of the implementor does was asked with the place. */
    if (!s->maybe || pin_direct(c, p, ch)) return PIN_NO;
    PinHit hit = part_hit(m, arm, q);
    return hit == PIN_YES && (q->inside || !s->kept || !sure) ? PIN_MAY : hit;
}

static void pin_report(Iron_Flow *f, const PinMatch *m, const Iron_Node *n, const Change *ch, PinHit hit,
                       int level) {
    Operands *c = ((PinFlow *)iron_flow_ctx(f))->c;
    const Iron_Span at = ch->at ? ch->at->span : n->span;
    if (!iron_flow_final(f) || iron_borrow_violation_at(c->fn, IRON_ERR_BORROW_STRUCTURAL, at) ||
        iron_borrow_violation_at(c->fn, IRON_ERR_BORROW_STRUCTURAL, n->span))
        return;
    char held[160], what[160] = "", who[160] = "", where[320] = "", msg[640], label[640];
    path_text(&m->path, held, sizeof(held));
    if (ch->cause.line != 0) {
        const char *file = ch->cause.filename ? ch->cause.filename : "";
        const char *slash = strrchr(file, '/');
        snprintf(where, sizeof(where), ", %s:%u", slash ? slash + 1 : file, (unsigned)ch->cause.line);
    }
    if (ch->callee) callee_text(ch->callee, who, sizeof(who));
    if (ch->path.decl || ch->path.self) path_text(&ch->path, what, sizeof(what));
    if (hit == PIN_MAY) {
        if (iron_borrow_violation_at(c->fn, IRON_ERR_BORROW_STRICT_CALL, at)) return;
        snprintf(msg, sizeof(msg),
                 "an arm of a `match` on `%s` makes a change that may reach what the `match` keeps in place", held);
        snprintf(label, sizeof(label), "%s%s%s may change `%s`, or what it lies in%s", who[0] ? "`" : "",
                 who[0] ? who : "this", who[0] ? "`" : "", held, where);
        iron_borrow_call_unproved(c->fn, c->arena, c->diags, at, msg, label,
                                  "make the change after the `match`, or mark this function "
                                  "`//iron:noborrow` once it has been reviewed");
        return;
    }
    if (who[0]) snprintf(label, sizeof(label), "`%s` changes `%s`%s", who, what, where);
    else snprintf(label, sizeof(label), "`%s` is changed here", what);
    const Iron_Type *lt = level >= 0 ? referred(m->path.types[level]) : NULL;
    const char *hint;
    if (level < 0) {
        snprintf(msg, sizeof(msg), "`%s` is changed in place while an arm of a `match` on it runs", held);
        hint = "make the change after the `match`; while an arm runs, a list, a map, a set or a "
               "builder the matched value owns cannot grow, be cleared or be replaced";
    } else if (is_table(lt)) {
        snprintf(msg, sizeof(msg), "`%s` is changed while an arm of a `match` on `%s`, which it lends, runs", what, held);
        hint = "make the change after the `match`; a map cannot change while it lends a value";
    } else {
        snprintf(msg, sizeof(msg), "`%s` is changed while an arm of a `match` on `%s` runs", what, held);
        hint = lt && lt->kind == IRON_TYPE_ARRAY && lt->array.layout_hint == 1
            ? "make the change after the `match`; a list kept in columns cannot change while an arm runs"
            : "make the change after the `match`; while an arm runs the list can grow and lose other elements, "
              "but not the matched one, and it cannot be cleared, taken or replaced";
    }
    iron_borrow_violation_labeled(c->fn, c->arena, c->diags, IRON_ERR_BORROW_STRUCTURAL, at, msg, label,
                                  m->match->subject->span,
                                  "the `match` reads this value where it is kept, until its arm ends", hint);
}

/* `may`: the first change that only may reach what match `of` keeps, told
 * when nothing that `n` does is certain to (`sure`). */
typedef struct {
    Iron_Flow *f;
    PinState  *state;
    const Iron_Node *n;
    bool       sure;
    int        of;
    Change     may;
} PinSink;

static void pin_sink(void *ctx, const Change *ch) {
    PinSink *s = ctx;
    PinFlow *pf = iron_flow_ctx(s->f);
    for (int i = 0; i < pf->count; i++) {
        const PinMatch *m = &pf->c->pin_matches[i];
        ptrdiff_t at = s->state[i].entered ? hmgeti(((PinMatch *)m)->in, s->n) : -1;
        if (at < 0) continue;
        int level;
        PinHit hit = pin_hit(pf->c, m, m->in[at].value, &s->state[i], ch, &level);
        if (hit == PIN_YES && !(level < 0 && pin_direct(pf->c, &m->path, ch)) && !each_does(pf->c, m, ch))
            hit = PIN_MAY;
        if (hit == PIN_YES) {
            s->sure = true;
            pin_report(s->f, m, s->n, ch, hit, level);
        } else if (hit == PIN_MAY && s->of < 0) {
            s->of = i;
            s->may = *ch;
        }
    }
}

static void pin_init(Iron_Flow *f, void *state) {
    memset(state, 0, sizeof(PinState) * (size_t)((PinFlow *)iron_flow_ctx(f))->count);
}
static void pin_copy(Iron_Flow *f, void *dst, const void *src) {
    memcpy(dst, src, sizeof(PinState) * (size_t)((PinFlow *)iron_flow_ctx(f))->count);
}
static bool pin_join(Iron_Flow *f, void *dst, const void *src) {
    bool changed = false;
    for (int i = 0; i < ((PinFlow *)iron_flow_ctx(f))->count; i++) {
        PinState *d = (PinState *)dst + i;
        const PinState *s = (const PinState *)src + i;
        if (!s->entered) continue;
        if (!d->entered) { *d = *s; changed = true; continue; }
        if (s->kept && !d->kept) d->kept = changed = true;
        if (s->maybe && !d->maybe) d->maybe = changed = true;
        if (s->renamed && !d->renamed) d->renamed = changed = true;
        for (int k = 0; k < PIN_LEVELS; k++) {
            if (s->at[k].lo < d->at[k].lo) { d->at[k].lo = s->at[k].lo; changed = true; }
            if (s->at[k].hi > d->at[k].hi) { d->at[k].hi = s->at[k].hi; changed = true; }
            if (s->at[k].behind < d->at[k].behind) { d->at[k].behind = s->at[k].behind; changed = true; }
        }
    }
    return changed;
}

/* The subject was evaluated: the match keeps it from here. */
static void pin_whole(Iron_Flow *f, void *state, Iron_Node *stmt, Iron_Node *expr, bool left) {
    PinFlow *pf = iron_flow_ctx(f);
    (void)expr;
    if (stmt->kind != IRON_NODE_MATCH) return;
    for (int i = 0; i < pf->count; i++) {
        if ((const Iron_Node *)pf->c->pin_matches[i].match != stmt) continue;
        PinState *s = (PinState *)state + i;
        memset(s, 0, sizeof(*s));
        s->entered = s->kept = s->maybe = !left;
    }
}

static void pin_expr(Iron_Flow *f, void *state, Iron_Node *n) {
    PinFlow *pf = iron_flow_ctx(f);
    PinState *st = state;
    bool any = false;
    for (int i = 0; i < pf->count && !any; i++)
        any = st[i].entered && hmgeti(pf->c->pin_matches[i].in, (const Iron_Node *)n) >= 0;
    if (!any) return;
    PinSink s = { .f = f, .state = st, .n = n, .of = -1 };
    bool later = g_later_walk;
    g_pin_walk = g_later_walk = true;
    node_changes(pf->c, pf->c->summaries, n, pin_sink, &s);
    g_pin_walk = false;
    g_later_walk = later;
    const Iron_Node *called = n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL
        ? iron_borrow_call_target(pf->c->summaries, n) : NULL;
    if ((called && !(called->kind == IRON_NODE_METHOD_DECL && ((const Iron_MethodDecl *)called)->is_readonly)) ||
        (n->kind == IRON_NODE_CALL && !called && value_call((const Iron_CallExpr *)n)))
        for (int i = 0; i < pf->count; i++) st[i].renamed = true;
    if (s.of >= 0 && !s.sure) pin_report(f, &pf->c->pin_matches[s.of], n, &s.may, PIN_MAY, -1);
    /* `reverse` and `sort` release nothing and are in no list of changes. */
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (n->kind != IRON_NODE_METHOD_CALL || !mc->object || !mc->method ||
        builtin_recv(expr_type(mc->object)) != IRON_BORROW_BUILTIN_LIST ||
        (strcmp(mc->method, "reverse") != 0 && strcmp(mc->method, "sort") != 0))
        return;
    for (int i = 0; i < pf->count; i++)
        for (int k = 0; st[i].entered && k < PIN_LEVELS; k++) pin_lost(&st[i].at[k]);
}

/* Does an assignment to `target` give the subject another value for
 * certain, with the elements where they were? */
static bool pin_replaces(const Operands *c, const PinMatch *m, const PinState *s, const Iron_Node *target) {
    const Path *p = &m->path;
    Path q;
    const Iron_Node *ix[PIN_LEVELS] = { NULL };
    if (!target || !path_of(c, c->summaries, target, &q) || q.cut || p->cut || q.depth > p->depth ||
        !same_variable(p, &q))
        return false;
    written_indexes(c, target, &q, ix, PIN_LEVELS);
    for (int k = 0, e = 0; k < q.depth; k++) {
        if (!step_eq(p->steps[k], q.steps[k])) return false;
        /* (A handle on the way may refer to another object by now.) */
        const Iron_Node *root = k == 0 ? path_root_ident(c, target) : NULL;
        if (is_handle(p->types[k]) && !(root && fixed_binding(root))) return false;
        if (p->steps[k]) continue;
        if (e >= m->levels || is_table(p->types[k]) || pin_index(c, m, s, m->index[e], ix[e], s->at[e]) != PIN_ITSELF)
            return false;
        e++;
    }
    return true;
}

static void pin_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    if (n->kind != IRON_NODE_ASSIGN) return;
    PinFlow *pf = iron_flow_ctx(f);
    PinState *st = state;
    pin_expr(f, state, n);
    const Iron_Node *to = ((const Iron_AssignStmt *)n)->target;
    for (int i = 0; to && to->kind != IRON_NODE_IDENT && i < pf->count; i++) st[i].renamed = true;
    if (((const Iron_AssignStmt *)n)->op != IRON_TOK_ASSIGN) return;
    for (int i = 0; i < pf->count; i++)
        if (st[i].entered && st[i].maybe &&
            pin_replaces(pf->c, &pf->c->pin_matches[i], &st[i], ((const Iron_AssignStmt *)n)->target))
            st[i].kept = st[i].maybe = false;
}

/* The body of a lambda is read where the lambda is called (node_changes),
 * and a task is the thread rule's. */
static Iron_FlowClosureAction pin_closure(Iron_Flow *f, void *state, Iron_Node *node,
                                          Iron_FlowClosureKind kind) {
    (void)f; (void)state; (void)node;
    return kind == IRON_FLOW_CLOSURE_PARALLEL_FOR ? IRON_FLOW_CLOSURE_INLINE : IRON_FLOW_CLOSURE_SKIP;
}

/* The bodies that are read apart: a lambda, a task. */
static bool pin_bodies_visit(Iron_Visitor *v, Iron_Node *n) {
    if (n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN) arrput(*(Iron_Node ***)v->ctx, n);
    return true;
}

typedef struct { const Operands *c; bool found; } PinIn;

static bool pin_in_visit(Iron_Visitor *v, Iron_Node *n) {
    PinIn *x = v->ctx;
    for (int i = 0; n->kind == IRON_NODE_MATCH && !x->found && i < (int)arrlen(x->c->pin_matches); i++)
        x->found = (const Iron_Node *)x->c->pin_matches[i].match == n;
    return !x->found;
}

static void check_pinned_matches(Operands *c) {
    PinFlow pf = { c, (int)arrlen(c->pin_matches) };
    if (pf.count > 0) {
        Iron_FlowClient client;
        memset(&client, 0, sizeof(client));
        client.ctx = &pf;
        client.state_size = sizeof(PinState) * (size_t)pf.count;
        client.init = pin_init;
        client.copy = pin_copy;
        client.join = pin_join;
        client.expr = pin_expr;
        client.stmt = pin_stmt;
        client.full_expr = pin_whole;
        client.closure = pin_closure;
        if (!iron_flow_run(&client, (Iron_Node *)c->fn->decl, c->arena, NULL)) c->fn->incomplete = true;
        Iron_Node **bodies = NULL;
        Iron_Visitor v = { &bodies, pin_bodies_visit, NULL };
        iron_ast_walk((Iron_Node *)c->fn->decl, &v);
        for (int i = 0; i < (int)arrlen(bodies); i++) {
            PinIn x = { c, false };
            Iron_Visitor in = { &x, pin_in_visit, NULL };
            iron_ast_walk(bodies[i], &in);
            if (x.found && !iron_flow_run(&client, bodies[i], c->arena, NULL)) c->fn->incomplete = true;
        }
        arrfree(bodies);
    }
    for (int i = 0; i < pf.count; i++) {
        hmfree(c->pin_matches[i].in);
        hmfree(c->pin_matches[i].moved);
    }
    arrfree(c->pin_matches);
}


/* ── The variable of a loop over a view, for the callers (#2726) ──────────
 *
 * A function that loops over a view it was given cannot say what the view
 * is a view of: its callers can, and the rule of #1538 tells them what it
 * changes meanwhile (a clash, borrow_structural.c). A change the function
 * makes by a call whose body that rule does not read (a method called
 * through an interface) is held as the rule above holds it for a loop over
 * a list: by a read of the variable after the call in the same round, by
 * the variable lent to the call, by a task that reads it. Which calls of
 * the loop's body those are is answered here, for one function at a time,
 * with the bindings and the uses of the rule above:
 *
 *   - the variables of the loop, and every binding that views the element
 *     through them (note_match, note_bound), are the element; so are those
 *     of a loop over a part of it (`for s in h.items` in `for h in v`),
 *     which is a loop of its own as well, with rounds of its own;
 *   - a call is followed by a read when one of them is used on some path
 *     from the call before the next round starts, or is named in the
 *     receiver or an argument of the call (a lambda written there
 *     included);
 *   - a loop over an array of fixed size or a bounded vector walks the
 *     elements as they were when it was entered (#2288): there a use in
 *     any later round of the loop follows the call as well;
 *   - a task that names one of them reads it at any time: every call of
 *     the loop counts.
 *
 * A call that is not written in the body of the loop, or is written in a
 * lambda or a task there, a loop written in a task, and a function whose
 * flow does not end are answered "read": nothing is known. */

typedef struct {
    const Iron_Node *call;
    int              loop;      /* its match */
} RoundPair;

typedef struct { const Iron_Node *key; int value; } RoundFirst;

typedef struct {
    Operands    c;
    RoundPair  *pairs;      /* stb_ds: the pairs of one call lie together */
    RoundFirst *first;      /* call -> its first pair */
    NodeSet    *loops;      /* the loops that are answered */
    NodeSet    *read;       /* loops a task reads: every call */
    RoundFirst *copied;     /* iterable of a loop that walks a copy -> its match */
    bool       *live;       /* per pair */
    uint64_t  **masks;      /* per match: its pairs, or NULL */
    int         words;
    bool        unknown;    /* the flow did not end */
} RoundFacts;

typedef struct { const Iron_Node *key; RoundFacts *value; } RoundSlot;
static _Thread_local RoundSlot *g_rounds;

static void forget_rounds(void) {
    for (int i = 0; i < (int)hmlen(g_rounds); i++) {
        RoundFacts *r = g_rounds[i].value;
        for (int m = 0; m < (int)arrlen(r->masks); m++) free(r->masks[m]);
        arrfree(r->masks);
        arrfree(r->pairs);
        arrfree(r->c.matches);
        arrfree(r->c.views);
        hmfree(r->c.subjects);
        hmfree(r->c.views_first);
        hmfree(r->c.views_last);
        hmfree(r->c.shared_locals);
        hmfree(r->first);
        hmfree(r->loops);
        hmfree(r->read);
        hmfree(r->copied);
        free(r->live);
        free(r->c.fn);
        free(r);
    }
    hmfree(g_rounds);
    g_rounds = NULL;
}

static bool round_note_visit(Iron_Visitor *v, Iron_Node *n) {
    Operands *c = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_MATCH:
            note_match(c, n);
            break;
        case IRON_NODE_FOR:
            note_for(c, n);
            break;
        case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL: case IRON_NODE_ASSIGN:
            if (arrlen(c->views) > 0) note_bound(c, n);
            break;
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT:
            if (arrlen(c->views) > 0) note_given(c, n);
            break;
        default:
            break;
    }
    return true;
}

typedef struct {
    RoundFacts *r;
    int        *open;       /* stb_ds: the matches of the loops around */
    int        *open_depth; /* stb_ds: the lambdas and tasks entered when each started */
    int         depth;      /* lambdas and tasks entered */
    int         tasks;      /* tasks entered */
} RoundPairs;

static bool is_closure_node(const Iron_Node *n) {
    return n->kind == IRON_NODE_LAMBDA || n->kind == IRON_NODE_SPAWN;
}

static bool round_pairs_visit(Iron_Visitor *v, Iron_Node *n) {
    RoundPairs *x = v->ctx;
    RoundFacts *r = x->r;
    if (is_closure_node(n)) {
        x->depth++;
        if (n->kind == IRON_NODE_SPAWN) x->tasks++;
        return true;
    }
    if (n->kind == IRON_NODE_FOR) {
        for (int m = 0; m < (int)arrlen(r->c.matches); m++) {
            if (r->c.matches[m].match != n || !r->c.matches[m].noted) continue;
            arrput(x->open, m);
            arrput(x->open_depth, x->depth);
            /* A loop written in a task is not walked by the flow. */
            if (x->tasks == 0) hmput(r->loops, (const Iron_Node *)n, 1);
            break;
        }
        return true;
    }
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return true;
    bool any = false;
    for (int i = 0; i < (int)arrlen(x->open); i++) {
        if (x->open_depth[i] != x->depth) continue;
        if (!any) hmput(r->first, (const Iron_Node *)n, (int)arrlen(r->pairs));
        any = true;
        RoundPair p = { n, x->open[i] };
        arrput(r->pairs, p);
    }
    return true;
}

static void round_pairs_leave(Iron_Visitor *v, Iron_Node *n) {
    RoundPairs *x = v->ctx;
    if (is_closure_node(n)) {
        x->depth--;
        if (n->kind == IRON_NODE_SPAWN) x->tasks--;
    } else if (n->kind == IRON_NODE_FOR && arrlen(x->open) > 0 &&
               x->r->c.matches[x->open[arrlen(x->open) - 1]].match == n) {
        (void)arrpop(x->open);
        (void)arrpop(x->open_depth);
    }
}

static void round_init(Iron_Flow *f, void *state) {
    const RoundFacts *r = iron_flow_ctx(f);
    memset(state, 0, sizeof(uint64_t) * (size_t)r->words);
}

static void round_copy(Iron_Flow *f, void *dst, const void *src) {
    const RoundFacts *r = iron_flow_ctx(f);
    memcpy(dst, src, sizeof(uint64_t) * (size_t)r->words);
}

static bool round_join(Iron_Flow *f, void *dst, const void *src) {
    const RoundFacts *r = iron_flow_ctx(f);
    uint64_t *d = dst;
    const uint64_t *s = src;
    bool changed = false;
    for (int i = 0; i < r->words; i++) {
        uint64_t joined = d[i] | s[i];
        if (joined != d[i]) changed = true;
        d[i] = joined;
    }
    return changed;
}

/* A view of the element of loop `m` is used: every call of this round
 * that came before is followed by a read, and so for the loops around
 * whose element the loop is read out of. */
static void round_read(RoundFacts *r, const uint64_t *state, int m) {
    for (int guard = 0; m >= 0 && m < (int)arrlen(r->c.matches) && guard < 64; guard++) {
        const uint64_t *mask = m < (int)arrlen(r->masks) ? r->masks[m] : NULL;
        for (int w = 0; mask && w < r->words; w++) {
            uint64_t bits = state[w] & mask[w];
            for (int b = 0; bits; b++, bits >>= 1)
                if (bits & 1u) r->live[w * 64 + b] = true;
        }
        m = r->c.matches[m].noted ? r->c.matches[m].outer_round - 1 : -1;
    }
}

/* Is `m` the loop `loop`, or a loop whose iterable is read out of its
 * element? */
static bool round_within(const RoundFacts *r, int m, int loop) {
    for (int guard = 0; m >= 0 && m < (int)arrlen(r->c.matches) && guard < 64; guard++) {
        if (m == loop) return true;
        m = r->c.matches[m].noted ? r->c.matches[m].outer_round - 1 : -1;
    }
    return false;
}

static void round_operand(Iron_Flow *f, uint64_t *state, const Iron_Node *operand) {
    RoundFacts *r = iron_flow_ctx(f);
    const Iron_Node **roots = held_views(&r->c, operand);
    for (int k = 0; k < (int)arrlen(roots); k++)
        for (int i = view_next(&r->c, roots[k], 0); i >= 0; i = view_next(&r->c, roots[k], i + 1))
            round_read(r, state, r->c.views[i].match);
    arrfree(roots);
}

typedef struct { RoundFacts *r; int loop; bool found; } RoundNamed;

static bool round_named_visit(Iron_Visitor *v, Iron_Node *n) {
    RoundNamed *x = v->ctx;
    if (!x->found && n->kind == IRON_NODE_IDENT) {
        for (int i = view_next(&x->r->c, n, 0); i >= 0 && !x->found;
             i = view_next(&x->r->c, n, i + 1))
            x->found = round_within(x->r, x->r->c.views[i].match, x->loop);
    }
    return !x->found;
}

/* Is a view of the element of loop `m` named anywhere in `e`? */
static bool round_names(RoundFacts *r, const Iron_Node *e, int m) {
    RoundNamed x = { r, m, false };
    Iron_Visitor v = { &x, round_named_visit, NULL };
    if (e) iron_ast_walk((Iron_Node *)e, &v);
    return x.found;
}

static void round_expr(Iron_Flow *f, void *state, Iron_Node *n) {
    RoundFacts *r = iron_flow_ctx(f);
    uint64_t *bits = state;
    /* A loop over an array is entered: it copies the array as it is now. */
    ptrdiff_t entered = hmlen(r->copied) ? hmgeti(r->copied, (const Iron_Node *)n) : -1;
    if (entered >= 0) {
        const uint64_t *mask = r->masks[r->copied[entered].value];
        for (int w = 0; mask && w < r->words; w++) bits[w] &= ~mask[w];
    }
    operands_used(&r->c, f, bits, n, round_operand);
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return;
    ptrdiff_t at = hmgeti(r->first, (const Iron_Node *)n);
    if (at < 0) return;
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    for (int p = r->first[at].value; p < (int)arrlen(r->pairs) && r->pairs[p].call == n; p++) {
        /* Lent to the call, or named in what it is given. */
        bool lent = round_names(r, receiver, r->pairs[p].loop);
        for (int i = 0; i < argc && !lent; i++) lent = round_names(r, args[i], r->pairs[p].loop);
        if (lent) r->live[p] = true;
        bit_set(bits, p, true);
    }
}

typedef struct { RoundFacts *r; const Iron_Node **loops; } RoundTask;

static bool round_task_visit(Iron_Visitor *v, Iron_Node *n) {
    RoundTask *t = v->ctx;
    if (n->kind == IRON_NODE_FOR) arrput(t->loops, (const Iron_Node *)n);
    if (n->kind != IRON_NODE_IDENT) return true;
    for (int e = view_next(&t->r->c, n, 0); e >= 0; e = view_next(&t->r->c, n, e + 1)) {
        int m = t->r->c.views[e].match;
        for (int guard = 0; m >= 0 && guard < 64; guard++) {
            const ViewMatch *vm = &t->r->c.matches[m];
            if (!vm->noted) break;
            /* (The variable of a loop written in the task is the task's own.) */
            bool own = false;
            for (int i = 0; i < (int)arrlen(t->loops) && !own; i++) own = t->loops[i] == vm->match;
            if (!own) hmput(t->r->read, vm->match, 1);
            m = vm->outer_round - 1;
        }
    }
    return true;
}

static void round_stmt(Iron_Flow *f, void *state, Iron_Node *n) {
    RoundFacts *r = iron_flow_ctx(f);
    if (n->kind == IRON_NODE_ASSIGN) {
        operands_used(&r->c, f, state, n, round_operand);
    } else if (n->kind == IRON_NODE_SPAWN && ((const Iron_SpawnStmt *)n)->body) {
        RoundTask t = { r, NULL };
        Iron_Visitor v = { &t, round_task_visit, NULL };
        iron_ast_walk(((const Iron_SpawnStmt *)n)->body, &v);
        arrfree(t.loops);
    }
}

static void round_declare(Iron_Flow *f, void *state, Iron_FlowBinding binding, const Iron_Node *init) {
    RoundFacts *r = iron_flow_ctx(f);
    (void)init;
    const ViewBinding *v = NULL;
    int m = view_of(&r->c, binding, &v);
    if (m < 0) return;
    if (!v->own || !r->c.matches[m].noted) return;
    /* A round of the loop starts: it reads the element of the loop around
     * that its iterable is in, and its variable is the next element. */
    round_read(r, state, r->c.matches[m].outer_round - 1);
    /* (A loop that walks a copy of its array reads in every later round
     * what it copied when it was entered: round_expr.) */
    if (r->c.matches[m].round_copy) return;
    const uint64_t *mask = m < (int)arrlen(r->masks) ? r->masks[m] : NULL;
    uint64_t *bits = state;
    for (int w = 0; mask && w < r->words; w++) bits[w] &= ~mask[w];
}

static Iron_FlowClosureAction round_closure(Iron_Flow *f, void *state, Iron_Node *node,
                                            Iron_FlowClosureKind kind) {
    (void)f; (void)state; (void)node;
    return kind == IRON_FLOW_CLOSURE_SPAWN ? IRON_FLOW_CLOSURE_SKIP : IRON_FLOW_CLOSURE_INLINE;
}

static RoundFacts *round_facts(const Iron_BorrowSummaries *table, const Iron_Node *decl) {
    ptrdiff_t at = hmgeti(g_rounds, decl);
    if (at >= 0) return g_rounds[at].value;
    RoundFacts *r = calloc(1, sizeof(*r));
    Iron_BorrowFunc *fn = calloc(1, sizeof(*fn));
    if (!r || !fn) iron_oom_abort("round facts");
    fn->decl = decl;
    r->c.fn = fn;
    r->c.summaries = table;
    r->c.rounds = true;
    hmput(g_rounds, decl, r);
    Iron_Visitor notes = { &r->c, round_note_visit, NULL };
    iron_ast_walk((Iron_Node *)decl, &notes);
    note_again(&r->c);
    RoundPairs x = { r, NULL, NULL, 0, 0 };
    Iron_Visitor pairs = { &x, round_pairs_visit, round_pairs_leave };
    iron_ast_walk((Iron_Node *)decl, &pairs);
    arrfree(x.open);
    arrfree(x.open_depth);
    int count = (int)arrlen(r->pairs);
    if (count == 0) return r;
    r->words = (count + 63) / 64;
    r->live = calloc((size_t)count, sizeof(bool));
    if (!r->live) iron_oom_abort("round facts");
    arrsetlen(r->masks, arrlen(r->c.matches));
    for (int m = 0; m < (int)arrlen(r->masks); m++) r->masks[m] = NULL;
    for (int p = 0; p < count; p++) {
        int m = r->pairs[p].loop;
        if (!r->masks[m]) {
            r->masks[m] = calloc((size_t)r->words, sizeof(uint64_t));
            if (!r->masks[m]) iron_oom_abort("round facts");
        }
        bit_set(r->masks[m], p, true);
    }
    for (int m = 0; m < (int)arrlen(r->c.matches); m++) {
        const ViewMatch *vm = &r->c.matches[m];
        if (vm->noted && vm->round_copy && r->masks[m] && vm->hold.expr) hmput(r->copied, vm->hold.expr, m);
    }
    Iron_Arena scratch = iron_arena_create(4096);
    Iron_FlowClient client;
    memset(&client, 0, sizeof(client));
    client.ctx = r;
    client.state_size = sizeof(uint64_t) * (size_t)r->words;
    client.init = round_init;
    client.copy = round_copy;
    client.join = round_join;
    client.declare = round_declare;
    client.expr = round_expr;
    client.stmt = round_stmt;
    client.closure = round_closure;
    if (!iron_flow_run(&client, (Iron_Node *)decl, &scratch, NULL)) r->unknown = true;
    iron_arena_free(&scratch);
    return r;
}

/* Is the variable of `loop`, or a view of its element, named in `e` (the
 * body of a lambda a call in the loop runs)? True when it is not known. */
bool iron_borrow_operand_round_named_in(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                        const Iron_Node *loop, const Iron_Node *e) {
    if (!decl || !loop || !e) return true;
    RoundFacts *r = round_facts(table, decl);
    if (r->unknown || hmgeti(r->loops, loop) < 0) return true;
    for (int m = 0; m < (int)arrlen(r->c.matches); m++)
        if (r->c.matches[m].match == loop && r->c.matches[m].noted) return round_names(r, e, m);
    return true;
}

bool iron_borrow_operand_round_reads_after(const Iron_BorrowSummaries *table, const Iron_Node *decl,
                                           const Iron_Node *loop, const Iron_Node *call) {
    if (!decl || !loop || !call) return true;
    RoundFacts *r = round_facts(table, decl);
    if (r->unknown || hmgeti(r->loops, loop) < 0 || hmgeti(r->read, loop) >= 0) return true;
    ptrdiff_t at = hmgeti(r->first, call);
    if (at < 0) return true;
    for (int p = r->first[at].value; p < (int)arrlen(r->pairs) && r->pairs[p].call == call; p++)
        if (r->c.matches[r->pairs[p].loop].match == loop) return r->live[p];
    return true;
}

/* A call whose operands name a view that has no one list (a `var` view
 * given another view, a view chosen by a `match`) is read once for each
 * view the name may be, as the structural rule reads it (#2734). */
static void check_call_run(void *ctx, Iron_Node *n) { check_call(ctx, n); }

static void check_call_site(Operands *c, Iron_Node *n) {
    bool was = g_site_read;
    g_site_read = true;
    iron_borrow_read_site(c->fn->decl, check_call_run, c, n);
    g_site_read = was;
}

static bool walk_visit(Iron_Visitor *v, Iron_Node *n) {
    Operands *c = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_MATCH:
            note_match(c, n);
            note_place_match(c, n);
            break;
        case IRON_NODE_FOR:
            note_for(c, n);
            break;
        case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL:
            if (arrlen(c->views) > 0) note_bound(c, n);
            break;
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT:
            if (arrlen(c->views) > 0) note_given(c, n);
            break;
        default:
            break;
    }
    switch ((int)n->kind) {
        case IRON_NODE_METHOD_CALL: {
            /* A built-in method of a list, a map or a set, and `copy()`:
             * the operation ends or copies the values in its receiver. */
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
            int recv = mc->object ? builtin_recv(expr_type(mc->object)) : -1;
            bool runs = mc->is_builtin_copy || mc->is_memberwise;
            if (!runs && mc->method &&
                (recv == IRON_BORROW_BUILTIN_LIST || recv == IRON_BORROW_BUILTIN_MAP ||
                 recv == IRON_BORROW_BUILTIN_SET)) {
                /* Not a method that only reads (`len`, `get`, `contains`). */
                const Iron_BorrowBuiltin *b = iron_borrow_builtin((Iron_BorrowBuiltinRecv)recv, mc->method);
                runs = strcmp(mc->method, "free") == 0 || strcmp(mc->method, "copy") == 0 ||
                       (b && b->summary && (strstr(b->summary, "restructures(self)") ||
                                            strstr(b->summary, ">self")));
            }
            if (runs && mc->object && !iron_borrow_call_target(c->summaries, n))
                check_blocks(c, mc->object);
            check_call_site(c, n);
            break;
        }
        case IRON_NODE_CALL: case IRON_NODE_CONSTRUCT:
            check_call_site(c, n);
            break;
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *b = (Iron_BinaryExpr *)n;
            Iron_Node *ops[2] = { b->left, b->right };
            if (b->left && b->right && !trivial(b->right)) check_operands(c, n, ops, NULL, NULL, 2);
            break;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *s = (Iron_InterpString *)n;
            if (s->part_count >= 2) check_operands(c, n, s->parts, NULL, NULL, s->part_count);
            break;
        }
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *ix = (Iron_IndexExpr *)n;
            Iron_Node *ops[2] = { ix->object, ix->index };
            if (ix->object && ix->index && ix->type_arg_count == 0 && !trivial(ix->index))
                check_operands(c, n, ops, NULL, NULL, 2);
            break;
        }
        case IRON_NODE_SLICE: {
            Iron_SliceExpr *sl = (Iron_SliceExpr *)n;
            Iron_Node *ops[3] = { sl->object, sl->start, sl->end };
            if (sl->object) check_blocks(c, sl->object);   /* a slice copies the elements */
            check_operands(c, n, ops, NULL, NULL, 3);
            break;
        }
        case IRON_NODE_ASSIGN: {
            if (arrlen(c->views) > 0) note_bound(c, n);
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            if (as->op == IRON_TOK_ASSIGN || !as->target || !as->value || trivial(as->value)) break;
            /* The place first, once, then the value (manual 7.5.1). The
             * place is written through its address; its old value is read
             * as well when it owns memory. */
            Iron_Node *ops[2] = { as->target, as->value };
            Path p;
            scan(c);
            bool by_address = !path_of(c, c->summaries, as->target, &p) || !owns_memory(p.type, 0);
            bool address[2] = { by_address, false };
            check_operands(c, n, ops, address, NULL, 2);
            break;
        }
        default:
            break;
    }
    return true;
}

/* A site in a lambda that is given views, checked once more with its view
 * parameters standing for those views (given_lambda_check). */
static void given_site_run(void *ctx, Iron_Node *n) {
    Operands *c = ctx;
    switch ((int)n->kind) {
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT:
            check_call(c, n);
            break;
        case IRON_NODE_BINARY: {
            Iron_BinaryExpr *b = (Iron_BinaryExpr *)n;
            Iron_Node *ops[2] = { b->left, b->right };
            if (b->left && b->right && !trivial(b->right)) check_operands(c, n, ops, NULL, NULL, 2);
            break;
        }
        case IRON_NODE_INTERP_STRING: {
            Iron_InterpString *s = (Iron_InterpString *)n;
            if (s->part_count >= 2) check_operands(c, n, s->parts, NULL, NULL, s->part_count);
            break;
        }
        case IRON_NODE_INDEX: {
            Iron_IndexExpr *ix = (Iron_IndexExpr *)n;
            Iron_Node *ops[2] = { ix->object, ix->index };
            if (ix->object && ix->index && ix->type_arg_count == 0 && !trivial(ix->index))
                check_operands(c, n, ops, NULL, NULL, 2);
            break;
        }
        case IRON_NODE_SLICE: {
            Iron_SliceExpr *sl = (Iron_SliceExpr *)n;
            Iron_Node *ops[3] = { sl->object, sl->start, sl->end };
            check_operands(c, n, ops, NULL, NULL, 3);
            break;
        }
        case IRON_NODE_ASSIGN: {
            Iron_AssignStmt *as = (Iron_AssignStmt *)n;
            if (as->op == IRON_TOK_ASSIGN || !as->target || !as->value || trivial(as->value)) break;
            Iron_Node *ops[2] = { as->target, as->value };
            Path p;
            scan(c);
            bool by_address = !path_of(c, c->summaries, as->target, &p) || !owns_memory(p.type, 0);
            bool address[2] = { by_address, false };
            check_operands(c, n, ops, address, NULL, 2);
            break;
        }
        default:
            break;
    }
}

typedef struct { Operands *c; bool all; } GivenCheck;

static bool given_check_visit(Iron_Visitor *v, Iron_Node *n) {
    GivenCheck *g = v->ctx;
    switch ((int)n->kind) {
        case IRON_NODE_CALL: case IRON_NODE_METHOD_CALL: case IRON_NODE_CONSTRUCT:
        case IRON_NODE_BINARY: case IRON_NODE_INTERP_STRING: case IRON_NODE_INDEX:
        case IRON_NODE_SLICE: case IRON_NODE_ASSIGN: {
            /* Only a site that names such a parameter reads otherwise than
             * it did where the walk met it. */
            GivenNames names = { { NULL }, 0, false };
            Iron_Visitor nv = { &names, given_names_visit, NULL };
            iron_ast_walk(n, &nv);
            if (names.count == 0) break;
            bool was = g_site_read;
            g_site_read = true;
            if (!given_readings(g->c->fn->decl, n, given_site_run, g->c)) g->all = false;
            g_site_read = was;
            break;
        }
        default:
            break;
    }
    return true;
}

/* The lambda `lambda`, written in the function that is checked, is given
 * the views of `gv` by the callee of `n`, or by what that calls: its body
 * is checked once more with its view parameters standing for the views of
 * each call that gives them, as a call written there with the places
 * themselves would be. */
#define LAMBDA_SEEN_VIEWS 4
struct LambdaSeen {
    const Iron_Node *lambda;
    int              count;
    int              slots[LAMBDA_SEEN_VIEWS], groups[LAMBDA_SEEN_VIEWS];
    Path             paths[LAMBDA_SEEN_VIEWS];
};

/* Whether `lambda` was already checked with exactly these views (lambdas
 * that hand a view on to each other are otherwise checked once for each
 * way of reaching them); noted when not. */
static bool lambda_seen(Operands *c, const Iron_Node *lambda, const GivenView *gv) {
    int count = (int)arrlen(gv);
    if (count > LAMBDA_SEEN_VIEWS) return false;
    for (int i = 0; i < (int)arrlen(c->lambda_seen); i++) {
        const struct LambdaSeen *s = &c->lambda_seen[i];
        if (s->lambda != lambda || s->count != count) continue;
        bool same = true;
        for (int j = 0; same && j < count; j++)
            same = s->slots[j] == gv[j].slot && s->groups[j] == gv[j].group &&
                   s->paths[j].given == gv[j].path.given && path_same(&s->paths[j], &gv[j].path);
        if (same) return true;
    }
    struct LambdaSeen s;
    memset(&s, 0, sizeof(s));
    s.lambda = lambda;
    s.count = count;
    for (int j = 0; j < count; j++) {
        s.slots[j] = gv[j].slot;
        s.groups[j] = gv[j].group;
        s.paths[j] = gv[j].path;
    }
    arrput(c->lambda_seen, s);
    return false;
}

static void given_lambda_check(HeldAt *k, Iron_Node *n, const Iron_Node *callee,
                               const Iron_Node *lambda, const GivenView *gv) {
    const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)lambda;
    bool all = le->body != NULL;
    if (lambda_seen(k->c, lambda, gv)) return;
    for (int first = 0; all && first < (int)arrlen(gv); first++) {
        int group = gv[first].group;
        bool seen = false;
        for (int j = 0; !seen && j < first; j++) seen = gv[j].group == group;
        if (seen) continue;
        GivenParam *given = NULL;
        for (int g = 0; g < (int)arrlen(gv); g++) {
            if (!same_group(gv[g].group, group)) continue;
            for (int i = 0; i < le->param_count; i++) {
                const Iron_Node *param = le->params[i];
                const Iron_Type *pt = param && param->kind == IRON_NODE_PARAM
                    ? referred(((const Iron_Param *)param)->resolved_type) : NULL;
                if (!pt || pt->kind != IRON_TYPE_VIEW || (gv[g].slot >= 0 && gv[g].slot != i)) continue;
                ptrdiff_t at = hmgeti(given, param);
                Path *have = at >= 0 ? given[at].value : NULL;
                bool known = false;
                for (int j = 0; !known && j < (int)arrlen(have); j++) known = path_same(&have[j], &gv[g].path);
                if (known) continue;
                arrput(have, gv[g].path);
                hmput(given, param, have);
            }
        }
        GivenParam *outer = g_given_params;
        GivenPick *outer_pick = g_given_pick;
        g_given_params = given;
        g_given_pick = NULL;
        GivenCheck gc = { k->c, true };
        Iron_Visitor v = { &gc, given_check_visit, NULL };
        iron_ast_walk(le->body, &v);
        g_given_params = outer;
        g_given_pick = outer_pick;
        for (int i = 0; i < (int)hmlen(given); i++) arrfree(given[i].value);
        hmfree(given);
        all = gc.all;
    }
    /* Not read in full: as a function nothing is known of, at each call
     * that gives it these views (so the lambda is not counted as seen). */
    if (!all) {
        for (int i = (int)arrlen(k->c->lambda_seen) - 1; i >= 0; i--) {
            if (k->c->lambda_seen[i].lambda != lambda) continue;
            arrdel(k->c->lambda_seen, i);
        }
        unknown_function_holds(k, n, callee, NULL, gv);
    }
}

/* ── The value a place of interface type holds (#2124) ────────────────────
 *
 * A method called on a place of interface type may return a pointer into
 * `self`: into the value the place holds at the call, not into the place.
 * The loan rules (borrow_loans.c) give that value an origin of its own and
 * ask here where it ends: at every node that may give the place another
 * value. The places and the changes are the ones of the rule above, read
 * with one difference. An operand that is held by value is ended by a
 * change inside it; the value of an interface place is not: a method that
 * assigns a field of its receiver leaves the receiver where it is, and the
 * pointer reads the field's new value. So a change ends the value when it
 * writes the place itself or a place around it:
 *
 *   - an assignment, a `take()`, a callee that may write the place it was
 *     given as `var` or reaches as a global, a function value that may
 *     (the place is a global, a local a closure shares, or is reached
 *     through a reference), a lambda written at the call, a `drop` or
 *     `copy` block that runs there;
 *   - through another name, when both are references and a value of the
 *     same type lies along each (change_hits);
 *   - `reverse()`, `sort()`, `clear()`, `pop()`, `remove()`, `insert()`
 *     and `take()` of the fixed array or bounded vector the place is an
 *     element of. `push()` moves nothing there. Two elements named by
 *     different literal indices are two places, and `remove(k)` and
 *     `insert(k, v)` with a literal `k` leave the elements below `k`.
 *
 * A place behind a handle is not written by a write of the handle, or of
 * the place the handle is in: the object the pointer is into is where it
 * was (its end, when the handle was the last, is the handle's rule). */

typedef struct {
    Hold        hold;
    int         index[STEPS];   /* the literal index of an element step, or -1 */
    const char *text;
} WatchedPlace;

struct Iron_PayloadWatch {
    Operands      c;
    WatchedPlace *places;   /* stb_ds */
};

Iron_PayloadWatch *iron_payload_watch_new(Iron_BorrowFunc *fn, const Iron_BorrowSummaries *summaries,
                                          Iron_Arena *arena) {
    Iron_PayloadWatch *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->c.fn = fn;
    w->c.summaries = summaries;
    w->c.arena = arena;
    return w;
}

void iron_payload_watch_free(Iron_PayloadWatch *w) {
    if (!w) return;
    arrfree(w->places);
    hmfree(w->c.shared_locals);
    free(w);
}

/* The value of an integer literal written in decimal, or -1. */
static int literal_index(const Iron_Node *e) {
    if (!e || e->kind != IRON_NODE_INT_LIT) return -1;
    const char *v = ((const Iron_IntLit *)e)->value;
    if (!v || !*v) return -1;
    long n = 0;
    for (const char *d = v; *d; d++) {
        if (*d == '_') continue;
        if (*d < '0' || *d > '9' || n > 100000000) return -1;
        n = n * 10 + (*d - '0');
    }
    return (int)n;
}

/* The literal index of every element step of the place `e`, in the order
 * of path_of(): the number of steps. */
static int place_indices(const Iron_BorrowSummaries *table, const Iron_Node *e, int *out) {
    if (!e) return 0;
    int d, at = -1;
    switch ((int)e->kind) {
        case IRON_NODE_UNARY:
            if (((const Iron_UnaryExpr *)e)->op != (Iron_OpKind)IRON_OP_IMPLICIT_ADDRESS) return 0;
            return place_indices(table, ((const Iron_UnaryExpr *)e)->operand, out);
        case IRON_NODE_FIELD_ACCESS:
            d = place_indices(table, ((const Iron_FieldAccess *)e)->object, out);
            break;
        case IRON_NODE_INDEX:
            d = place_indices(table, ((const Iron_IndexExpr *)e)->object, out);
            at = literal_index(((const Iron_IndexExpr *)e)->index);
            break;
        case IRON_NODE_METHOD_CALL: {
            if (!is_getter(table, e)) return 0;
            const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)e;
            d = place_indices(table, mc->object, out);
            /* The key of a map is not a position. */
            if (builtin_recv(expr_type(mc->object)) == IRON_BORROW_BUILTIN_LIST && mc->arg_count > 0)
                at = literal_index(mc->args[0]);
            break;
        }
        default:
            return 0;
    }
    if (d < STEPS) out[d] = at;
    return d + 1;
}

/* The place `e` names, as it is watched. A summary is made without the
 * function being checked (`fn` NULL): its locals are then not looked at. */
static bool watched_place(Iron_PayloadWatch *w, const Iron_Node *e, WatchedPlace *wp) {
    memset(wp, 0, sizeof(*wp));
    if (w->c.fn) scan(&w->c);
    if (!path_of(w->c.fn ? &w->c : NULL, w->c.summaries, e, &wp->hold.path)) return false;
    wp->hold.how = HELD_VALUE;
    wp->hold.expr = e;
    for (int i = 0; i < STEPS; i++) wp->index[i] = -1;
    place_indices(w->c.summaries, e, wp->index);
    return true;
}

static int watch_add(Iron_PayloadWatch *w, WatchedPlace wp) {
    const Path *p = &wp.hold.path;
    for (int i = 0; i < (int)arrlen(w->places); i++) {
        const WatchedPlace *o = &w->places[i];
        const Path *q = &o->hold.path;
        if (!same_variable(p, q) || p->depth != q->depth || p->cut != q->cut) continue;
        bool same = true;
        for (int k = 0; k < p->depth && same; k++)
            same = step_eq(p->steps[k], q->steps[k]) && wp.index[k] == o->index[k];
        if (same) return i;
    }
    /* As path_text(), with the index that was written. */
    char buf[160];
    const char *root = p->self ? "self" : p->root && p->root->name ? p->root->name : global_name(p->decl);
    size_t at = (size_t)snprintf(buf, sizeof(buf), "%s", root ? root : "the result of a call");
    for (int i = 0; i < p->depth && at < sizeof(buf); i++) {
        if (p->steps[i]) at += (size_t)snprintf(buf + at, sizeof(buf) - at, ".%s", p->steps[i]);
        else if (wp.index[i] >= 0) at += (size_t)snprintf(buf + at, sizeof(buf) - at, "[%d]", wp.index[i]);
        else at += (size_t)snprintf(buf + at, sizeof(buf) - at, "[..]");
    }
    wp.text = iron_arena_strdup(w->c.arena, buf, strlen(buf));
    arrput(w->places, wp);
    return (int)arrlen(w->places) - 1;
}

int iron_payload_watch_place(Iron_PayloadWatch *w, const Iron_Node *e) {
    WatchedPlace wp;
    if (!w || !e || !watched_place(w, e, &wp)) return -1;
    return watch_add(w, wp);
}

int iron_payload_watch_into(Iron_PayloadWatch *w, const Iron_BorrowInto *in, const Iron_Node *arg) {
    if (!w || !in) return -1;
    WatchedPlace wp;
    if (in->slot >= 0) {
        if (!arg || !watched_place(w, arg, &wp)) return -1;
    } else {
        /* A private global of a library: nothing here names it. */
        if (!in->global) return -1;
        memset(&wp, 0, sizeof(wp));
        for (int i = 0; i < STEPS; i++) wp.index[i] = -1;
        wp.hold.how = HELD_VALUE;
        wp.hold.path.handle = wp.hold.path.unstable = -1;
        wp.hold.path.decl = in->global;
        wp.hold.path.type = in->types[0];
        wp.hold.path.pointee = referred(in->types[0]);
    }
    Path *p = &wp.hold.path;
    if (p->cut || p->depth + in->depth > STEPS) return -1;
    for (int k = 0; k < in->depth; k++) {
        const Iron_Type *to = in->types[k + 1] ? in->types[k + 1] : step_type(p->type, in->steps[k]);
        wp.index[p->depth] = in->index[k];
        extend(p, in->steps[k], !in->steps[k], to);
    }
    return watch_add(w, wp);
}

bool iron_payload_watch_inside(const Iron_PayloadWatch *w, int place, const Iron_Node *decl) {
    if (!w || !decl || place < 0 || place >= (int)arrlen(w->places)) return false;
    const Path *p = &w->places[place].hold.path;
    return p->decl == decl && p->handle < 0;
}

const char *iron_payload_watch_field(const Iron_PayloadWatch *w, int place) {
    if (!w || place < 0 || place >= (int)arrlen(w->places)) return NULL;
    const Path *p = &w->places[place].hold.path;
    return p->depth > 0 && !p->cut ? p->steps[0] : NULL;
}

bool iron_payload_watch_named(const Iron_PayloadWatch *w, int place, const Iron_Node *decl,
                              Iron_BorrowInto *in) {
    if (!w || !decl || place < 0 || place >= (int)arrlen(w->places)) return false;
    const WatchedPlace *wp = &w->places[place];
    const Path *p = &wp->hold.path;
    memset(in, 0, sizeof(*in));
    in->slot = -1;
    if (p->cut) return false;
    if (p->root && p->root->sym_kind == IRON_SYM_FIELD) {
        if (decl->kind != IRON_NODE_METHOD_DECL) return false;
        in->slot = 0;
        in->index[0] = -1;
        in->steps[in->depth++] = p->root->name;
    } else if (p->self) {
        if (decl->kind != IRON_NODE_METHOD_DECL) return false;
        in->slot = 0;
    } else if (p->decl && is_global_decl(p->decl)) {
        if (!is_mutable_global(p)) return false;
        in->global = p->decl;
        in->global_name = global_name(p->decl);
        if (!in->global_name) return false;
    } else if (p->decl && p->decl->kind == IRON_NODE_PARAM) {
        Iron_Node **params;
        int count, recv, at = -1;
        decl_params(decl, &params, &count, &recv);
        for (int i = 0; i < count; i++)
            if (params[i] == p->decl) at = i;
        if (at < 0) return false;   /* of a lambda in the body */
        in->slot = iron_borrow_summary_slot(NULL, decl, at);
        if (in->slot < 0) return false;
    } else {
        return false;               /* a local */
    }
    if (in->depth + p->depth > IRON_BORROW_INTO_STEPS) return false;
    for (int k = 0; k < p->depth; k++) {
        in->types[in->depth] = p->types[k];
        in->index[in->depth] = p->steps[k] ? -1 : wp->index[k];
        in->steps[in->depth++] = p->steps[k];
    }
    in->types[in->depth] = p->type;
    /* The parameter itself: `&s>result` says it, and the caller watches the
     * place it hands over. */
    if (in->slot >= 0 && in->depth == 0) return false;
    return true;
}

const char *iron_payload_watch_text(const Iron_PayloadWatch *w, int place) {
    return w && place >= 0 && place < (int)arrlen(w->places) ? w->places[place].text : NULL;
}

/* Is the place of a change, from its step `cfrom`, the watched place from
 * its step `pfrom`, or a place around it? `qindex`: the literal indices of
 * the change's element steps, when they are known. */
static bool payload_covers(const WatchedPlace *wp, int pfrom, const Path *q, int cfrom,
                           const int *qindex, bool freed) {
    const Path *p = &wp->hold.path;
    int pn = p->depth - pfrom, cn = q->depth - cfrom;
    int common = pn < cn ? pn : cn;
    for (int i = 0; i < common; i++) {
        if (!step_eq(p->steps[pfrom + i], q->steps[cfrom + i])) return false;
        if (!p->steps[pfrom + i] && qindex && wp->index[pfrom + i] >= 0 && qindex[cfrom + i] >= 0 &&
            wp->index[pfrom + i] != qindex[cfrom + i])
            return false;
    }
    /* Deeper than is kept: somewhere under the steps that agree. */
    if (p->cut || q->cut) return true;
    /* Inside the value: the place keeps it. */
    if (cn > pn) return false;
    /* The handle the place lies behind is written, or a place around
     * that handle: the object is where it was. `free` ends the object. */
    if (p->handle >= pfrom && cn <= p->handle - pfrom) return freed && cn == p->handle - pfrom;
    return !freed;
}

/* `val v = xs.view_mut()` or `xs.view()`: element `i` of the view is
 * element `i` of `xs`. A slice, a view from anywhere else or a `var` is
 * some elements of some array. */
static bool whole_view(const Iron_Node *decl) {
    const Iron_ValDecl *vd = (const Iron_ValDecl *)decl;
    const Iron_Node *init = vd->init;
    if (!init || init->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)init;
    const Iron_Type *ot = mc->object ? strip_null(expr_type(mc->object)) : NULL;
    return mc->method && mc->arg_count == 0 && ot && ot->kind == IRON_TYPE_ARRAY &&
           (strcmp(mc->method, "view_mut") == 0 || strcmp(mc->method, "view") == 0);
}

static bool payload_hit(const Operands *c, const WatchedPlace *wp, const Change *ch,
                        const int *qindex, bool freed) {
    const Path *p = &wp->hold.path;
    switch (ch->kind) {
        case IRON_OPW_ALL: return true;
        case IRON_OPW_CALLS: case IRON_OPW_BLOCKS: case IRON_OPW_LENDS: case IRON_OPW_HELD:
        case IRON_OPW_GIVES: case IRON_OPW_PASSES:
            return false;
        case IRON_OPW_GLOBALS: return is_mutable_global(p);
        case IRON_OPW_UNKNOWN:
            /* A lambda or a function named at the call: read apart. */
            if (ch->arg_known) return false;
            return is_mutable_global(p) || is_shared_local(c, p) || p->cut ||
                   (p->alias >= 0 && !is_constant_global(p));
        case IRON_OPW_PARAM: case IRON_OPW_SELF: case IRON_OPW_GLOBAL: case IRON_OPW_HANDLE:
            break;
    }
    const Path *q = &ch->path;
    if (same_variable(p, q)) return payload_covers(wp, 0, q, 0, qindex, freed);
    /* A write through a view is a write of an element of what it is a
     * view of: which array that is, the path does not say, so any inline
     * array or bounded vector of that element type the place lies in may
     * be the one. */
    for (int k = 0; k < q->depth; k++) {
        const Iron_Type *vt = strip_null(q->types[k]);
        if (q->steps[k] || !vt || vt->kind != IRON_TYPE_VIEW || !vt->view.elem) continue;
        for (int i = 0; i < p->depth; i++) {
            const Iron_Type *ct = p->steps[i] ? NULL : referred(strip_null(p->types[i]));
            if (!ct || ct->kind != IRON_TYPE_ARRAY || !ct->array.elem ||
                !iron_type_equals(ct->array.elem, vt->view.elem))
                continue;
            /* (A view of the whole array: `v[1]` is the element 1.) */
            if (wp->index[i] >= 0 && qindex && qindex[k] >= 0 && wp->index[i] != qindex[k] &&
                q->root && q->decl && q->decl->kind == IRON_NODE_VAL_DECL && whole_view(q->decl))
                continue;
            if (payload_covers(wp, i + 1, q, k + 1, NULL, freed)) return true;
        }
    }
    if (p->cut) return q->cut || q->indirect || q->alias >= 0;
    if (q->cut) return p->indirect || p->alias >= 0;
    if (p->alias < 0 || q->alias < 0 || (!p->indirect && !q->indirect)) return false;
    if ((own_storage(p) && in_shared_object(q)) || (own_storage(q) && in_shared_object(p))) return false;
    bool p_variable = variable_storage(p), q_variable = variable_storage(q);
    for (int i = p->alias; i <= p->depth; i++) {
        const Iron_Type *pt = referred(i < p->depth ? p->types[i] : p->type);
        if (!pt) continue;
        for (int j = q->alias; j <= q->depth; j++) {
            const Iron_Type *qt = referred(j < q->depth ? q->types[j] : q->type);
            if ((q_variable && j == 0 && i > 0) || (p_variable && i == 0 && j > 0)) continue;
            if (qt && iron_type_equals(pt, qt) && payload_covers(wp, i, q, j, NULL, freed)) return true;
        }
    }
    /* What the watched reference refers to may lie inside the value that
     * is replaced: a `var` parameter given `h.sh`, and `h` assigned. */
    const Iron_Type *seen[32];
    int seen_count = 0;
    const Iron_Type *referent = referred(p->alias < p->depth ? p->types[p->alias] : p->type);
    const Iron_Type *replaced = freed ? referred(q->type) : end_type(q);
    if (replaced && !owns_memory(replaced, 0)) return false;
    return p->indirect && !kept_by_handle(p) &&
           (!referent || !replaced || type_holds(replaced, referent, true, seen, &seen_count));
}

typedef struct {
    Iron_PayloadWatch *w;
    Iron_PayloadEndFn  hit;
    void              *ctx;
    const Iron_Node   *builtin;    /* a method of an inline array read here, not by its table row */
    bool               freed;
    const Iron_Node   *signature;  /* the callee, when its implementations are read one by one */
} PayloadSink;

static void payload_report(PayloadSink *s, const Change *ch, const int *qindex) {
    for (int i = 0; i < (int)arrlen(s->w->places); i++) {
        const WatchedPlace *wp = &s->w->places[i];
        if (!payload_hit(&s->w->c, wp, ch, qindex, s->freed)) continue;
        Iron_PayloadEnd e;
        memset(&e, 0, sizeof(e));
        e.place = i;
        e.at = ch->at;
        e.callee = ch->callee;
        e.cause = ch->cause;
        e.other = ch->kind == IRON_OPW_PARAM && !same_variable(&wp->hold.path, &ch->path);
        e.around = ch->kind == IRON_OPW_PARAM && !e.other && !ch->path.cut &&
                   ch->path.depth < wp->hold.path.depth;
        e.kind = s->freed ? IRON_PAYLOAD_FREED
               : ch->kind == IRON_OPW_UNKNOWN ? IRON_PAYLOAD_FUNCTION_VALUE
               : ch->kind != IRON_OPW_PARAM ? IRON_PAYLOAD_CALLEE
               : ch->callee ? IRON_PAYLOAD_CALLEE
               : ch->at && ch->at->kind == IRON_NODE_ASSIGN ? IRON_PAYLOAD_ASSIGNED
               : ch->given ? IRON_PAYLOAD_FUNCTION_VALUE : IRON_PAYLOAD_MOVED;
        s->hit(s->ctx, &e);
    }
}

static void payload_sink(void *ctx, const Change *ch) {
    PayloadSink *s = ctx;
    /* The row of the table says a list: an inline array is read by
     * payload_inline(). */
    if (s->builtin && ch->at == s->builtin && !ch->callee && ch->kind == IRON_OPW_PARAM && !ch->given)
        return;
    /* What the signature says of its receiver and its arguments is "it may
     * be written somewhere": payload_node() reads each implementation. */
    if (s->signature && ch->callee == s->signature && ch->kind == IRON_OPW_PARAM && ch->through)
        return;
    int qindex[STEPS];
    for (int i = 0; i < STEPS; i++) qindex[i] = -1;
    const Iron_Node *src = ch->through;
    if (!src && !ch->callee && ch->at && ch->at->kind == IRON_NODE_ASSIGN)
        src = ((const Iron_AssignStmt *)ch->at)->target;
    if (!src && !ch->callee && ch->at && ch->at->kind == IRON_NODE_METHOD_CALL) {
        const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)ch->at;
        src = mc->object;
        int d = place_indices(s->w->c.summaries, src, qindex);
        /* `xs.set(i, v)`: the element `i`. */
        if (mc->method && d < STEPS && d + 1 == ch->path.depth && mc->arg_count > 0 &&
            (strcmp(mc->method, "set") == 0 || strcmp(mc->method, "set_unchecked") == 0))
            qindex[d] = literal_index(mc->args[0]);
        src = NULL;
    }
    if (src) place_indices(s->w->c.summaries, src, qindex);
    payload_report(s, ch, qindex);
}

/* A built-in method of a fixed array or a bounded vector whose elements
 * hold an interface value: which elements take another value. True when
 * the call is one. */
static bool payload_inline(PayloadSink *s, Iron_Node *n) {
    if (n->kind != IRON_NODE_METHOD_CALL) return false;
    const Iron_MethodCallExpr *mc = (const Iron_MethodCallExpr *)n;
    if (!mc->object || !mc->method || iron_borrow_call_target(s->w->c.summaries, n)) return false;
    if (mc->moves_binding || mc->take_rejected || mc->moves_place) return false;
    const Iron_Type *at = referred(expr_type(mc->object));
    if (!at || at->kind != IRON_TYPE_ARRAY || at->array.size < 0 ||
        !iron_type_stores_interface(at->array.elem))
        return false;
    const char *m = mc->method;
    bool all = strcmp(m, "clear") == 0 || strcmp(m, "pop") == 0 || strcmp(m, "take") == 0 ||
               strcmp(m, "free") == 0;
    bool from = strcmp(m, "remove") == 0 || strcmp(m, "insert") == 0;
    bool one = strcmp(m, "set") == 0 || strcmp(m, "set_unchecked") == 0;
    /* `reverse()` and `sort()` are in the list of changes (builtin_changes);
     * `push()` and the methods that read move nothing. */
    if (!all && !from && !one) return strcmp(m, "push") == 0;
    Change ch;
    memset(&ch, 0, sizeof(ch));
    if (!path_of(&s->w->c, s->w->c.summaries, mc->object, &ch.path)) return true;
    extend(&ch.path, NULL, true, NULL);
    ch.kind = IRON_OPW_PARAM;
    ch.at = n;
    int qindex[STEPS];
    for (int i = 0; i < STEPS; i++) qindex[i] = -1;
    int d = place_indices(s->w->c.summaries, mc->object, qindex);
    int k = (from || one) && mc->arg_count > 0 ? literal_index(mc->args[0]) : -1;
    if (one && d < STEPS) qindex[d] = k;
    if (!from || k < 0 || d >= STEPS) {
        payload_report(s, &ch, qindex);
        return true;
    }
    /* The elements from `k` on move; those below stay. */
    for (int i = 0; i < (int)arrlen(s->w->places); i++) {
        const WatchedPlace *wp = &s->w->places[i];
        if (wp->hold.path.depth > d && !wp->hold.path.steps[d] && wp->index[d] >= 0 &&
            wp->index[d] < k && same_variable(&wp->hold.path, &ch.path))
            continue;
        if (!payload_hit(&s->w->c, wp, &ch, qindex, false)) continue;
        Iron_PayloadEnd e;
        memset(&e, 0, sizeof(e));
        e.place = i;
        e.at = n;
        e.kind = IRON_PAYLOAD_MOVED;
        s->hit(s->ctx, &e);
    }
    return true;
}

/* The changes of the node `n`. The list of an interface signature says of
 * the receiver and the `var` arguments only that a method may write them
 * somewhere, which for B3 is a change and here is not one: a method that
 * assigns a field of its receiver leaves the value in its place. So the
 * implementations the program has are read one by one, where each says
 * which place it writes. */
static void payload_node(PayloadSink *s, Iron_Node *n) {
    const Operands *c = &s->w->c;
    const Iron_Node **impls = NULL;
    const Iron_Node *callee = NULL;
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL)
        callee = iron_borrow_call_target(c->summaries, n);
    if (callee && iron_borrow_operand_is_signature(callee))
        iron_borrow_operand_implementations(c->summaries, callee, &impls);
    const Iron_Node *was_builtin = s->builtin, *was_signature = s->signature;
    s->builtin = payload_inline(s, n) ? n : NULL;
    /* (A default body is read as the signature's own: its list is kept.) */
    bool has_body = callee && callee->kind == IRON_NODE_FUNC_DECL && ((const Iron_FuncDecl *)callee)->body;
    s->signature = arrlen(impls) > 0 && !has_body ? callee : NULL;
    node_changes(c, c->summaries, n, payload_sink, s);
    s->builtin = was_builtin;
    s->signature = was_signature;
    for (int i = 0; i < (int)arrlen(impls); i++)
        callee_changes(c, c->summaries, n, impls[i], false, payload_sink, s);
    arrfree(impls);
}

static bool payload_body_visit(Iron_Visitor *v, Iron_Node *n) {
    payload_node(v->ctx, n);
    return true;
}

void iron_payload_watch_node(Iron_PayloadWatch *w, Iron_Node *n, Iron_PayloadLambdaFn followed,
                             Iron_PayloadEndFn hit, void *ctx) {
    if (!w || !n || arrlen(w->places) == 0) return;
    scan(&w->c);
    PayloadSink s = { w, hit, ctx, NULL, false, NULL };
    if (n->kind == IRON_NODE_FREE) {
        /* `free h`: every place in the object is gone. */
        Change ch;
        memset(&ch, 0, sizeof(ch));
        const Iron_Node *x = ((const Iron_FreeStmt *)n)->expr;
        if (!x || !path_of(&w->c, w->c.summaries, x, &ch.path)) return;
        ch.kind = IRON_OPW_PARAM;
        ch.at = n;
        s.freed = true;
        payload_report(&s, &ch, NULL);
        return;
    }
    if (n->kind == IRON_NODE_SPAWN) {
        /* A task runs beside the function: what it changes is changed
         * from here on. */
        Iron_Visitor v = { &s, payload_body_visit, NULL };
        if (((const Iron_SpawnStmt *)n)->body) iron_ast_walk(((const Iron_SpawnStmt *)n)->body, &v);
        return;
    }
    payload_node(&s, n);
    if (n->kind != IRON_NODE_CALL && n->kind != IRON_NODE_METHOD_CALL &&
        n->kind != IRON_NODE_CONSTRUCT)
        return;
    /* A lambda written at the call may run during it. One the caller
     * follows where it is written is read there. */
    Iron_Node **args;
    int argc;
    const Iron_Node *receiver;
    call_parts(n, &receiver, &args, &argc);
    for (int i = 0; i < argc; i++) {
        if (!args[i] || args[i]->kind != IRON_NODE_LAMBDA) continue;
        if (followed && followed(ctx, args[i])) continue;
        const Iron_LambdaExpr *le = (const Iron_LambdaExpr *)args[i];
        Iron_Visitor v = { &s, payload_body_visit, NULL };
        if (le->body) iron_ast_walk(le->body, &v);
    }
}

void iron_payload_watch_dropped(Iron_PayloadWatch *w, const Iron_Node *decl, Iron_PayloadEndFn hit,
                                void *ctx) {
    if (!w || !decl || arrlen(w->places) == 0 || !iron_borrow_operand_any_blocks()) return;
    const Iron_Type *t;
    if (decl->kind == IRON_NODE_VAL_DECL) t = ((const Iron_ValDecl *)decl)->declared_type;
    else if (decl->kind == IRON_NODE_VAR_DECL) t = ((const Iron_VarDecl *)decl)->declared_type;
    else return;   /* a parameter is the caller's; a loop variable and a pattern own nothing */
    if (!t) return;
    scan(&w->c);
    PayloadSink s = { w, hit, ctx, NULL, false, NULL };
    const Iron_Node **blocks = owned_blocks_of(t);
    for (int i = 0; i < (int)arrlen(blocks); i++)
        callee_changes(&w->c, w->c.summaries, decl, blocks[i], true, payload_sink, &s);
}

static bool kept_operands_visit(Iron_Visitor *v, Iron_Node *n) {
    Operands *c = v->ctx;
    if (n->kind == IRON_NODE_FOR) {
        /* A loop over an array of fixed size or a bounded vector runs over a
         * copy of it; a list is read where it is. */
        const Iron_ForStmt *fs = (const Iron_ForStmt *)n;
        const Iron_Type *t = fs->iterable && is_expression(fs->iterable) ? expr_type(fs->iterable)
                                                                         : NULL;
        if (!t || t->kind != IRON_TYPE_ARRAY || t->array.size < 0 || !fs->body) return true;
        Hold h = hold_of(c, c->summaries, fs->iterable, false, false);
        if (h.how == HELD_NOT) return true;
        Later l = { c, n, &h, 1, false, false };
        Iron_Visitor body = { &l, later_visit, NULL };
        iron_ast_walk(fs->body, &body);
        return true;
    }
    if (n->kind == IRON_NODE_CALL || n->kind == IRON_NODE_METHOD_CALL ||
        n->kind == IRON_NODE_CONSTRUCT)
        check_call_site(c, n);
    else if (n->kind == IRON_NODE_BINARY || n->kind == IRON_NODE_INTERP_STRING)
        return walk_visit(v, n);
    return true;
}

void iron_borrow_kept_operands(Iron_BorrowFunc *fn, const Iron_BorrowSummaries *summaries,
                               Iron_Arena *arena, Iron_DiagList *diags, Iron_KeptOperand **out) {
    if (!fn || !fn->decl || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    Operands c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.summaries = summaries;
    c.arena = arena;
    c.diags = diags;
    c.collect = out;
    Iron_Visitor v = { &c, kept_operands_visit, NULL };
    iron_ast_walk((Iron_Node *)fn->decl, &v);
    hmfree(c.shared_locals);
    hmfree(c.reported);
    arrfree(c.lambda_seen);
}

void iron_borrow_rule_operands(Iron_BorrowFunc *fn, const Iron_BorrowSummaries *summaries,
                               Iron_Arena *arena, Iron_DiagList *diags) {
    if (!fn || !fn->decl || fn->stamp == IRON_BORROW_STAMP_FOREIGN) return;
    Operands c;
    memset(&c, 0, sizeof(c));
    c.fn = fn;
    c.summaries = summaries;
    c.arena = arena;
    c.diags = diags;
    Iron_Visitor v = { &c, walk_visit, NULL };
    iron_ast_walk((Iron_Node *)fn->decl, &v);
    check_views(&c);
    check_place_arms(&c);
    check_pinned_matches(&c);
    arrfree(c.place_arms);
    arrfree(c.matches);
    arrfree(c.views);
    arrfree(c.given);
    hmfree(c.replaced);
    hmfree(c.subjects);
    hmfree(c.headers);
    hmfree(c.views_first);
    hmfree(c.views_last);
    hmfree(c.shared_locals);
    hmfree(c.reported);
    arrfree(c.lambda_seen);
}
