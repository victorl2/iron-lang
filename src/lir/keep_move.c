/* keep_move.c -- a copy made to keep an argument the caller was about to
 * drop is a move (#2034).
 *
 *     func add(r: Row) { self.rows.push(r.copy()) }
 *     t.add(make_row())            -- the temporary is dropped after the call
 *
 * A parameter is lent: the caller owns the argument and drops it. A callee
 * that keeps the value copies it. When the caller's argument is a
 * temporary, or a local it never uses again, the program made a copy only
 * to destroy the original a moment later. This pass makes the callee a
 * second, owning form in which the copy hands the value over, and makes
 * such a caller call it.
 *
 * It is an optimization: no program prints, returns or drops anything
 * different. That holds because it is limited to
 *
 *   - quiet types (km_quiet): copying and dropping a value runs no code of
 *     the program and releases nothing a second value could see, so "copy,
 *     then drop the original" and "move" differ only in work done;
 *   - copies after which the callee never touches the parameter again, nor
 *     anything read out of it (km_param_sites);
 *   - arguments the caller owns, drops, and neither uses nor has lent out
 *     in a way that outlives the call (km_arg_slot).
 *
 * How the two forms meet. The owning form `f__own<mask>` has the C
 * signature of `f`. Where `f` copies the parameter for the last time, the
 * owning form takes the bytes as they are and clears its own slot of the
 * parameter; before every return it drops that slot, which destroys the
 * value on the paths that did not keep it and does nothing on the paths
 * that did (dropping a cleared value of a quiet type frees nothing). The
 * caller clears its slot of the argument right after the call, so its own
 * drop, wherever it is, does nothing either. Nothing is taken out of the
 * program: no drop is removed and no flag is added, only a copy is not
 * made and two slots are cleared.
 *
 * The pass runs on the module as hir_to_lir leaves it, before SSA
 * construction: a parameter is the value `%k`, a local is an alloca, and
 * the copies of a parameter are the calls hir_to_lir marked
 * (call.param_copy). docs/dev/KEEP-MOVE.md has the argument in full. */

#include "lir/keep_move.h"
#include "lir/lir_optimize.h"
#include "lir/shared_change.h"
#include "analyzer/types.h"
#include "vendor/stb_ds.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define KM_MAX_PARAMS 32
#define KM_SUFFIX "__own"

typedef struct { char *key; bool value; } KmNames;
typedef struct { char *key; IronLIR_Func *value; } KmFuncs;
typedef struct { const IronLIR_Func *key; uint8_t value; } KmFlag;
/* The copies of one parameter that can hand it over (stb_ds), or none. */
typedef struct { IronLIR_Instr **sites; bool known; bool busy; } KmParam;
/* A call of an owning form that passes a parameter the form owns on to a
 * callee that keeps it: the argument position and the form's slot. */
typedef struct {
    const IronLIR_Instr *call;
    int                  arg;
    IronLIR_ValueId      slot;
    IronLIR_Instr       *pin, *unpin;   /* the hold around the call, or NULL */
} KmForward;
typedef struct { const IronLIR_Func *key; KmParam *value; } KmParams;

typedef struct {
    IronLIR_Module       *module;
    Iron_Program         *program;
    IronLIR_LowerAgain    lower_again;
    void                 *lower_ctx;
    FILE                 *report;
    bool                  explain;        /* say why a copy or a call stays */
    IronLIR_KeepMoveStats stats;
    KmNames              *copy_methods;   /* objects that declare a method `copy` */
    KmFuncs              *by_name;
    KmFlag               *may_addr;       /* 1: no, 2: yes */
    KmParams             *params;
    KmNames              *failed;         /* owning forms that could not be made */
    KmNames              *made;           /* the owning forms the pass made */
    KmNames              *denied;         /* passings-on refused to end a cycle */
    KmForward            *forwards;       /* stb_ds */
    IronLIR_CalleeHolds   holds;          /* which copies made for a callee stay */
} Km;

/* ── Small helpers ───────────────────────────────────────────────────────── */

static IronLIR_Instr *km_def(const IronLIR_Func *fn, IronLIR_ValueId id) {
    if (id == IRON_LIR_VALUE_INVALID || (ptrdiff_t)id >= arrlen(fn->value_table)) return NULL;
    return fn->value_table[id];
}

/* The value a call is given at `v`: where `v` is the result of a hold that
 * yields the value its operation is given (`$match_hold(place, key,
 * value)` of an interface value, #2088), the value the hold stands for;
 * `v` itself otherwise. */
static IronLIR_ValueId km_given(const IronLIR_Func *fn, IronLIR_ValueId v) {
    const IronLIR_Instr *d = km_def(fn, v);
    if (d && d->kind == IRON_LIR_CALL && d->call.arg_count == 3 && iron_lir_hold_yields(fn, d))
        return d->call.args[2];
    return v;
}

/* The name a call names its callee by, NULL for a call of a function value. */
static const char *km_call_name(const IronLIR_Func *fn, const IronLIR_Instr *call) {
    if (call->kind != IRON_LIR_CALL || call->call.func_decl) return NULL;
    IronLIR_Instr *f = km_def(fn, call->call.func_ptr);
    return f && f->kind == IRON_LIR_FUNC_REF ? f->func_ref.func_name : NULL;
}

static bool km_is_glue(const IronLIR_Func *fn, const IronLIR_Instr *in, const char *glue) {
    if (in->kind != IRON_LIR_CALL || in->call.arg_count != 1) return false;
    const char *n = km_call_name(fn, in);
    return n && strcmp(n, glue) == 0;
}

/* A local of the function: not a global's slot, not the place a `var`
 * parameter refers to, not a cell closures share. */
static bool km_plain_slot(const IronLIR_Instr *a) {
    return a && a->kind == IRON_LIR_ALLOCA && !a->alloca.global_name &&
           !a->alloca.reference_param && !a->alloca.is_boxed && a->alloca.alloc_type;
}

static bool km_scalar(const Iron_Type *t) {
    return t && (iron_type_is_integer(t) || iron_type_is_float(t) || t->kind == IRON_TYPE_BOOL);
}

static bool km_no_value(const Iron_Type *t) {
    return !t || t->kind == IRON_TYPE_VOID || t->kind == IRON_TYPE_NULL;
}

/* A value of such a type can refer to storage it does not own. (A `shared`
 * or weak handle refers to an object of its own: nothing read out of a
 * quiet value is one, so a handle made from one comes from a call.) */
static bool km_borrow_type(const Iron_Type *t) {
    switch ((int)t->kind) {
    case IRON_TYPE_PTR:
    case IRON_TYPE_VIEW:
    case IRON_TYPE_FUNC:
    case IRON_TYPE_GENERIC_PARAM:
    case IRON_TYPE_ERROR:
        return true;
    default:
        return false;
    }
}

static IronLIR_Func *km_func(Km *c, const char *name) {
    if (!name) return NULL;
    ptrdiff_t i = shgeti(c->by_name, name);
    return i >= 0 ? c->by_name[i].value : NULL;
}

/* The function is an owning form the pass made. (Not: its name looks like
 * one. A program may name a function `add__own2`.) */
static bool km_is_owning_form(Km *c, const char *name) {
    return name && shgeti(c->made, name) >= 0;
}

/* ── Quiet types ─────────────────────────────────────────────────────────── */

typedef struct {
    const Iron_ObjectDecl *seen[16];
    int depth;
    const Iron_Type *seen_enum[16];
    int enum_depth;
    const char *why;
    const Iron_Program *program;
} KmQuiet;

static bool km_loud(KmQuiet *q, const char *why) {
    if (!q->why) q->why = why;
    return false;
}

static bool km_quiet_rec(IronLIR_Module *m, KmNames *copy_methods,
                         const Iron_Type *t, KmQuiet *q);

static bool km_quiet_object(IronLIR_Module *m, KmNames *copy_methods,
                            const Iron_ObjectDecl *od, KmQuiet *q) {
    if (!od || !od->name) return km_loud(q, "a type that is not known");
    if (od->is_nocopy) return km_loud(q, "a nocopy object");
    if (od->generic_param_count > 0) return km_loud(q, "a generic object");
    if (od->extends_name || od->field_count == 0)
        return km_loud(q, "an object the runtime implements");
    if (!m->user_glue_known || shgeti(m->user_glue, od->name) >= 0)
        return km_loud(q, "a drop or a copy block");
    /* (a lookup in an empty table makes one, which only this copy of the
     * pointer would hold) */
    if (copy_methods && shgeti(copy_methods, od->name) >= 0) return km_loud(q, "a method named copy");
    /* An object that holds itself (in a list, an optional): quiet
     * unless something else in it is not. */
    for (int i = 0; i < q->depth; i++)
        if (q->seen[i] == od) return true;
    if (q->depth >= 16) return false;
    q->seen[q->depth++] = od;
    bool ok = true;
    for (int i = 0; ok && i < od->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)od->fields[i];
        const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached)
                                : NULL;
        ok = ft ? km_quiet_rec(m, copy_methods, ft, q)
                : km_loud(q, "a type that is not known");
    }
    q->depth--;
    return ok;
}

static bool km_quiet_rec(IronLIR_Module *m, KmNames *copy_methods,
                         const Iron_Type *t, KmQuiet *q) {
    if (!t) return km_loud(q, "a type that is not known");
    if (km_scalar(t)) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_STRING:
        return true;
    case IRON_TYPE_NULLABLE:
        return km_quiet_rec(m, copy_methods, t->nullable.inner, q);
    case IRON_TYPE_ARRAY:
        return km_quiet_rec(m, copy_methods, t->array.elem, q);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!km_quiet_rec(m, copy_methods, t->tuple.elem_types[i], q)) return false;
        return t->tuple.elem_count > 0;
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) return km_loud(q, "a type that is not known");
        if (!ed->has_payloads) return true;
        /* The glue of an enum with payloads switches on the tag and
         * copies or drops the payloads of that variant; a payload that is
         * the enum itself is kept in a box of its own, which the glue
         * copies and frees. A cleared value has tag 0 and payloads that
         * hold nothing. So the enum is quiet when its payloads are. */
        Iron_Type ***vpt = t->enu.variant_payload_types;
        if (!vpt) return km_loud(q, "an enum whose payloads are not known");
        for (int i = 0; i < q->enum_depth; i++)
            if (q->seen_enum[i] == t || (q->seen_enum[i]->enu.decl == ed &&
                                         t->enu.type_arg_count == 0))
                return true;
        if (q->enum_depth >= 16) return km_loud(q, "a type the pass does not move");
        q->seen_enum[q->enum_depth++] = t;
        bool ok = true;
        for (int j = 0; ok && j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            if (!ev || ev->payload_count == 0) continue;
            if (!vpt[j]) { ok = km_loud(q, "an enum whose payloads are not known"); break; }
            for (int k = 0; ok && k < ev->payload_count; k++) {
                bool boxed = t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                             t->enu.payload_is_boxed[j][k];
                if (boxed) continue;
                ok = vpt[j][k] ? km_quiet_rec(m, copy_methods, vpt[j][k], q)
                               : km_loud(q, "an enum whose payloads are not known");
            }
        }
        q->enum_depth--;
        return ok;
    }
    case IRON_TYPE_OBJECT:
        if (t->object.elem || t->object.elem2) return km_loud(q, "a map, a set or a runtime handle");
        return km_quiet_object(m, copy_methods, t->object.decl, q);
    case IRON_TYPE_RC:
    case IRON_TYPE_WEAK_RC:
        return km_loud(q, "a shared or weak handle");
    case IRON_TYPE_INTERFACE: {
        /* The value holds one of the objects that implement the
         * interface, inline or in a cell of its own: quiet when each of
         * them is. An interface with type arguments is left alone. */
        const Iron_InterfaceDecl *id = t->interface.decl;
        if (!id || !id->name || !q->program) return km_loud(q, "a type that is not known");
        for (int i = 0; i < q->program->decl_count; i++) {
            const Iron_Node *d = q->program->decls[i];
            if (!d || d->kind != IRON_NODE_OBJECT_DECL) continue;
            const Iron_ObjectDecl *od = (const Iron_ObjectDecl *)d;
            bool impl = false;
            for (int j = 0; !impl && j < od->implements_count; j++)
                impl = od->implements_names[j] && strcmp(od->implements_names[j], id->name) == 0;
            if (!impl) continue;
            if (!km_quiet_object(m, copy_methods, od, q)) {
                q->why = "an interface value one of whose objects is not plain";
                return false;
            }
        }
        return true;
    }
    case IRON_TYPE_FUNC:
        return km_loud(q, "a function value");
    case IRON_TYPE_PTR:
    case IRON_TYPE_VIEW:
        return km_loud(q, "a pointer or a view");
    default:
        return km_loud(q, "a type the pass does not move");
    }
}

/* Why not, in *why when it is not NULL. */
static bool km_quiet(Km *c, const Iron_Type *t, const char **why) {
    KmQuiet q = { .depth = 0, .enum_depth = 0, .why = NULL, .program = c->program };
    bool ok = km_quiet_rec(c->module, c->copy_methods, t, &q);
    if (why) *why = ok ? NULL : (q.why ? q.why : "a type the pass does not move");
    return ok;
}

static KmNames *km_copy_methods(const Iron_Program *program) {
    KmNames *set = NULL;
    for (int i = 0; program && i < program->decl_count; i++) {
        const Iron_Node *d = program->decls[i];
        if (!d || d->kind != IRON_NODE_METHOD_DECL) continue;
        const Iron_MethodDecl *md = (const Iron_MethodDecl *)d;
        if (md->type_name && md->method_name && !md->is_copy &&
            strcmp(md->method_name, "copy") == 0)
            shput(set, (char *)md->type_name, true);
    }
    return set;
}

/* ── Functions that may make a pointer ───────────────────────────────────── */

/* The runtime's collection functions take their receiver by address and
 * keep no pointer to it. */
static bool km_runtime_name(const char *n) {
    return strncmp(n, "Iron_List_", 10) == 0 || strncmp(n, "Iron_SplitList_", 15) == 0 ||
           strncmp(n, "__hash.", 7) == 0;
}

/* 0: the instruction says nothing; 1: the function may make a pointer;
 * otherwise *callee is a function of the module it calls. */
static int km_instr_addr(Km *c, const IronLIR_Func *fn, const IronLIR_Instr *in,
                         IronLIR_Func **callee) {
    *callee = NULL;
    switch ((int)in->kind) {
    case IRON_LIR_ADDR_OF:
    case IRON_LIR_PTR_LOAD:
    case IRON_LIR_PTR_STORE:
    case IRON_LIR_PTR_OFFSET:
    case IRON_LIR_PTR_DIFF:
    case IRON_LIR_MAKE_CLOSURE:
    case IRON_LIR_SPAWN:
    case IRON_LIR_PARALLEL_FOR:
        return 1;
    case IRON_LIR_CALL: {
        const char *n = km_call_name(fn, in);
        if (!n) return 1;                       /* a function value: code not seen */
        if (n[0] == '$' || km_runtime_name(n)) return 0;
        IronLIR_Func *f = km_func(c, n);
        if (!f) return 1;                       /* an interface's dispatcher, a foreign name */
        if (f->is_extern) return f->is_runtime_stub ? 0 : 1;
        *callee = f;
        return 2;
    }
    default:
        return 0;
    }
}

static void km_compute_may_addr(Km *c) {
    IronLIR_Module *m = c->module;
    for (int fi = 0; fi < m->func_count; fi++) {
        IronLIR_Func *fn = m->funcs[fi];
        bool yes = fn->takes_local_addr || fn->has_addr_of || fn->has_type_view;
        for (int b = 0; !yes && b < fn->block_count; b++) {
            IronLIR_Block *blk = fn->blocks[b];
            for (int i = 0; !yes && i < blk->instr_count; i++) {
                IronLIR_Func *callee;
                yes = km_instr_addr(c, fn, blk->instrs[i], &callee) == 1;
            }
        }
        hmput(c->may_addr, fn, (uint8_t)(yes ? 2 : 1));
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (int fi = 0; fi < m->func_count; fi++) {
            IronLIR_Func *fn = m->funcs[fi];
            if (hmget(c->may_addr, fn) == 2) continue;
            bool yes = false;
            for (int b = 0; !yes && b < fn->block_count; b++) {
                IronLIR_Block *blk = fn->blocks[b];
                for (int i = 0; !yes && i < blk->instr_count; i++) {
                    IronLIR_Func *callee;
                    if (km_instr_addr(c, fn, blk->instrs[i], &callee) == 2)
                        yes = hmgeti(c->may_addr, callee) < 0 || hmget(c->may_addr, callee) == 2;
                }
            }
            if (yes) {
                hmput(c->may_addr, fn, (uint8_t)2);
                changed = true;
            }
        }
    }
}

/* May the function named `n`, given the address of a local, keep a pointer
 * to it or into it? */
static bool km_keeps_no_pointer(Km *c, const char *n) {
    if (!n) return false;
    if (km_runtime_name(n)) return true;
    IronLIR_Func *f = km_func(c, n);
    if (!f) return false;
    if (f->is_extern) return f->is_runtime_stub;
    ptrdiff_t i = hmgeti(c->may_addr, f);
    return i >= 0 && c->may_addr[i].value == 1;
}

/* The call is of a function of the module written in Iron. */
static bool km_returns_owned(Km *c, const IronLIR_Func *fn, const IronLIR_Instr *call) {
    const char *n = km_call_name(fn, call);
    if (!n || n[0] == '$') return false;
    IronLIR_Func *f = km_func(c, n);
    return f && !f->is_extern && f->block_count > 0 && strncmp(n, "__", 2) != 0;
}

/* ── What reads a value ──────────────────────────────────────────────────── */

/* The values of a function through which the bytes of one value, or
 * anything read out of it, can be reached. */
typedef struct {
    IronLIR_Func   *fn;
    bool           *in;        /* by value id */
    IronLIR_ValueId owner;     /* the slot whose drop is expected, or INVALID */
    const IronLIR_Instr *taker; /* the call the value is handed to, or NULL */
    const IronLIR_Instr *skip;  /* the end of a hold the owning form leaves out */
    bool            bad;       /* something keeps a reference: no move */
} KmReach;

static bool km_reached(const KmReach *r, IronLIR_ValueId id) {
    return id != IRON_LIR_VALUE_INVALID && (ptrdiff_t)id < arrlen(r->fn->value_table) && r->in[id];
}

static bool km_reads(const KmReach *r, const IronLIR_Instr *in) {
    IronLIR_Operands ops = iron_lir_operands(in);
    IronLIR_ValueId v;
    while (iron_lir_next_operand(&ops, &v))
        if (km_reached(r, v)) return true;
    return false;
}

/* The store at blk[i] puts a value in `slot`, and the next thing done is
 * the copy glue on the slot: the slot then holds a value of its own. */
static bool km_copied_in_place(const IronLIR_Func *fn, const IronLIR_Block *blk, int i,
                               IronLIR_ValueId slot) {
    for (int j = i + 1; j < blk->instr_count; j++) {
        const IronLIR_Instr *n = blk->instrs[j];
        if (n->kind == IRON_LIR_FUNC_REF) continue;
        return km_is_glue(fn, n, "$copy") && n->call.args[0] == slot;
    }
    return false;
}

static bool km_pin_glue(const char *n) {
    return strcmp(n, "$iter_pin") == 0 || strcmp(n, "$iter_unpin") == 0 ||
           strcmp(n, "$hold_pin") == 0 || strcmp(n, "$hold_unpin") == 0 ||
           strcmp(n, "$hold_elem") == 0 || strcmp(n, "$hold_elem_end") == 0 ||
           strcmp(n, "$match_hold") == 0 || strcmp(n, "$match_unhold") == 0;
}

static void km_reach_run(Km *c, KmReach *r) {
    IronLIR_Func *fn = r->fn;
    for (bool changed = true; changed && !r->bad;) {
        changed = false;
        for (int b = 0; b < fn->block_count && !r->bad; b++) {
            IronLIR_Block *blk = fn->blocks[b];
            for (int i = 0; i < blk->instr_count && !r->bad; i++) {
                IronLIR_Instr *in = blk->instrs[i];
                /* A value put in a reached slot is the slot's bytes. */
                if (in->kind == IRON_LIR_STORE && km_reached(r, in->store.ptr) &&
                    !km_reached(r, in->store.value) &&
                    in->store.value != IRON_LIR_VALUE_INVALID &&
                    (ptrdiff_t)in->store.value < arrlen(fn->value_table)) {
                    r->in[in->store.value] = true;
                    changed = true;
                }
                if (!km_reads(r, in)) continue;
                switch ((int)in->kind) {
                case IRON_LIR_STORE:
                    if (km_reached(r, in->store.value) && !km_reached(r, in->store.ptr)) {
                        if (!km_plain_slot(km_def(fn, in->store.ptr))) {
                            r->bad = true;
                        } else if (!km_copied_in_place(fn, blk, i, in->store.ptr)) {
                            r->in[in->store.ptr] = true;
                            changed = true;
                        }
                    }
                    break;
                case IRON_LIR_SET_FIELD:
                    if (km_reached(r, in->field.value)) r->bad = true;
                    break;
                case IRON_LIR_SET_INDEX:
                    if (km_reached(r, in->index.value)) r->bad = true;
                    break;
                case IRON_LIR_CALL: {
                    const char *n = km_call_name(fn, in);
                    if (n && n[0] == '$') {
                        /* The glue takes the address of a slot. */
                        bool own = in->call.arg_count == 1 && in->call.args[0] == r->owner &&
                                   r->owner != IRON_LIR_VALUE_INVALID;
                        if (strcmp(n, "$drop") == 0 || strcmp(n, "$copy") == 0) {
                            if (!own) r->bad = true;
                        } else if (!km_pin_glue(n)) {
                            r->bad = true;
                        } else {
                            /* A hold that is given a key (`$match_hold(place,
                             * key)`) keeps the bytes of the value in the
                             * key's slot and lets go of its parts from
                             * there: the key is the value too, and the
                             * `$match_unhold(key)` that ends the hold
                             * reads it. */
                            for (int a = 0; a < in->call.arg_count; a++) {
                                IronLIR_ValueId kv = in->call.args[a];
                                if (kv == IRON_LIR_VALUE_INVALID || km_reached(r, kv) ||
                                    (ptrdiff_t)kv >= arrlen(fn->value_table))
                                    continue;
                                r->in[kv] = true;
                                changed = true;
                            }
                        }
                        break;
                    }
                    for (int a = 0; a < in->call.arg_count && !r->bad; a++) {
                        IronLIR_ValueId av = in->call.args[a];
                        if (!km_reached(r, av)) continue;
                        IronLIR_Instr *ad = km_def(fn, av);
                        /* A slot given by address (a receiver that is
                         * changed, a `var` argument, a place lent). */
                        bool by_addr = (ad && ad->kind == IRON_LIR_ALLOCA) ||
                                       (in->call.args_by_addr && in->call.args_by_addr[a]);
                        if (by_addr && !km_keeps_no_pointer(c, n)) r->bad = true;
                    }
                    break;
                }
                case IRON_LIR_RETURN:
                case IRON_LIR_MAKE_CLOSURE:
                case IRON_LIR_SPAWN:
                case IRON_LIR_PARALLEL_FOR:
                case IRON_LIR_AWAIT:
                case IRON_LIR_ADDR_OF:
                case IRON_LIR_PTR_LOAD:
                case IRON_LIR_PTR_STORE:
                case IRON_LIR_PTR_OFFSET:
                case IRON_LIR_PTR_DIFF:
                case IRON_LIR_HEAP_ALLOC:
                case IRON_LIR_RC_ALLOC:
                case IRON_LIR_ARENA_ALLOC:
                case IRON_LIR_ARENA_PUSH:
                case IRON_LIR_FREE:
                case IRON_LIR_RC_RETAIN:
                case IRON_LIR_RC_RELEASE:
                case IRON_LIR_WEAK_RC_RETAIN:
                case IRON_LIR_WEAK_RC_RELEASE:
                case IRON_LIR_WEAK_RC_DOWNGRADE:
                case IRON_LIR_WEAK_RC_UPGRADE:
                case IRON_LIR_GENCHECK:
                case IRON_LIR_POISON:
                    r->bad = true;
                    break;
                default:
                    break;
                }
                if (r->bad) break;
                /* What the instruction makes out of a reached value is
                 * reached too, unless it is a number or a fresh copy. */
                if (in->id == IRON_LIR_VALUE_INVALID || in->kind == IRON_LIR_ALLOCA ||
                    km_reached(r, in->id) || km_no_value(in->type) || km_scalar(in->type))
                    continue;
                if (in->kind == IRON_LIR_CALL && in->call.param_copy) continue;
                if (km_borrow_type(in->type)) {
                    r->bad = true;
                    break;
                }
                /* What the call that takes the value returns owns what it
                 * holds, the value included when the callee kept it there. */
                if (in == r->taker) continue;
                /* A function of the program returns a value of its own: a
                 * place it was lent is copied on the way out (E0328), and
                 * the types that can refer to one were refused above. The
                 * runtime's accessors and a function value's code are not
                 * known to. */
                if (in->kind == IRON_LIR_CALL && km_returns_owned(c, fn, in)) continue;
                r->in[in->id] = true;
                changed = true;
            }
        }
    }
}

static KmReach km_reach_new(IronLIR_Func *fn) {
    KmReach r = { .fn = fn, .owner = IRON_LIR_VALUE_INVALID, .bad = false };
    size_t n = (size_t)arrlen(fn->value_table);
    r.in = calloc(n ? n : 1, sizeof(bool));
    if (!r.in) r.bad = true;
    return r;
}

/* ── Paths ───────────────────────────────────────────────────────────────── */

static int km_block_index(const IronLIR_Func *fn, IronLIR_BlockId id) {
    for (int i = 0; i < fn->block_count; i++)
        if (fn->blocks[i]->id == id) return i;
    return -1;
}

static bool km_position(const IronLIR_Func *fn, const IronLIR_Instr *in, int *b, int *i) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        const IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = 0; ii < blk->instr_count; ii++) {
            if (blk->instrs[ii] != in) continue;
            *b = bi;
            *i = ii;
            return true;
        }
    }
    return false;
}

/* Follows every path from the instruction after blk b, index i.
 *
 * With no owner: true when no path reads a reached value.
 * With an owner slot: true when every path drops the owner before it reads
 * a reached value and before it returns. */
static bool km_dead_after(const KmReach *r, int b, int i) {
    const IronLIR_Func *fn = r->fn;
    bool *seen = calloc((size_t)fn->block_count + 1, sizeof(bool));
    int *work = NULL;
    bool ok = seen != NULL;
    int from = i + 1;
    int cur = b;
    while (ok) {
        const IronLIR_Block *blk = fn->blocks[cur];
        bool ended = false;
        for (int j = from; j < blk->instr_count && ok && !ended; j++) {
            const IronLIR_Instr *in = blk->instrs[j];
            if (in == r->skip) continue;
            if (r->owner != IRON_LIR_VALUE_INVALID && km_is_glue(fn, in, "$drop") &&
                in->call.args[0] == r->owner) {
                ended = true;
                break;
            }
            if (km_reads(r, in)) { ok = false; break; }
            switch ((int)in->kind) {
            case IRON_LIR_RETURN:
                if (r->owner != IRON_LIR_VALUE_INVALID) ok = false;
                ended = true;
                break;
            case IRON_LIR_JUMP:
                arrput(work, km_block_index(fn, in->jump.target));
                ended = true;
                break;
            case IRON_LIR_BRANCH:
                arrput(work, km_block_index(fn, in->branch.then_block));
                arrput(work, km_block_index(fn, in->branch.else_block));
                ended = true;
                break;
            case IRON_LIR_SWITCH:
                arrput(work, km_block_index(fn, in->sw.default_block));
                for (int k = 0; k < in->sw.case_count; k++)
                    arrput(work, km_block_index(fn, in->sw.case_blocks[k]));
                ended = true;
                break;
            default:
                break;
            }
        }
        /* A block that ends without a terminator: nothing is known. */
        if (ok && !ended) ok = false;
        if (!ok) break;
        cur = -1;
        while (arrlen(work) > 0) {
            int nb = arrpop(work);
            if (nb < 0) { ok = false; break; }
            if (seen[nb]) continue;
            seen[nb] = true;
            cur = nb;
            break;
        }
        if (cur < 0) break;
        from = 0;
    }
    arrfree(work);
    free(seen);
    return ok;
}

/* ── The callee ──────────────────────────────────────────────────────────── */

/* The function's own slot of parameter k: the alloca the entry block stores
 * the parameter in, under the parameter's name. */
static IronLIR_ValueId km_param_slot(const IronLIR_Func *fn, int k) {
    if (fn->block_count == 0) return IRON_LIR_VALUE_INVALID;
    const IronLIR_Block *entry = fn->blocks[0];
    IronLIR_ValueId pv = (IronLIR_ValueId)(k + 1);
    IronLIR_ValueId slot = IRON_LIR_VALUE_INVALID;
    for (int i = 0; i < entry->instr_count; i++) {
        const IronLIR_Instr *in = entry->instrs[i];
        if (in->kind != IRON_LIR_STORE || in->store.value != pv) continue;
        const IronLIR_Instr *a = km_def(fn, in->store.ptr);
        if (!km_plain_slot(a) || !a->alloca.name_hint || !fn->params[k].name ||
            strcmp(a->alloca.name_hint, fn->params[k].name) != 0)
            continue;
        if (slot != IRON_LIR_VALUE_INVALID) return IRON_LIR_VALUE_INVALID;
        slot = in->store.ptr;
    }
    return slot;
}

/* The slot is written once, by the entry block. */
static bool km_slot_written_once(const IronLIR_Func *fn, IronLIR_ValueId slot) {
    int stores = 0;
    for (int b = 0; b < fn->block_count; b++) {
        const IronLIR_Block *blk = fn->blocks[b];
        for (int i = 0; i < blk->instr_count; i++) {
            const IronLIR_Instr *in = blk->instrs[i];
            if (in->kind == IRON_LIR_STORE && in->store.ptr == slot) stores++;
        }
    }
    return stores == 1;
}

static bool km_param_candidate(Km *c, const IronLIR_Func *fn, int k) {
    if (!fn || fn->is_extern || fn->block_count == 0 || !fn->name || k < 0 ||
        k >= fn->param_count || k >= KM_MAX_PARAMS)
        return false;
    /* A lifted body is called through a closure; an owning form is not
     * given another one. */
    if (strncmp(fn->name, "__", 2) == 0 || km_is_owning_form(c, fn->name)) return false;
    if (fn->param_is_var && fn->param_is_var[k]) return false;
    if (fn->param_is_lent && fn->param_is_lent[k]) return false;
    if (fn->param_lends_source && fn->param_lends_source[k]) return false;
    if (fn->param_hold && fn->param_hold[k]) return false;
    if (k == 0 && (fn->is_mut_receiver_method || fn->is_init)) return false;
    const char *pn = fn->params[k].name;
    if (!pn || strcmp(pn, "self") == 0) return false;
    return km_quiet(c, fn->params[k].type, NULL);
}

/* A marked copy of parameter k, in one of the two shapes hir_to_lir makes:
 *
 *     store %ts, %k ; call $copy(%ts)        an object, a tuple
 *     %r = call Iron_List_T_clone(%k)        a list
 */
static bool km_copy_shape(const IronLIR_Func *fn, const IronLIR_Block *blk, int i, int k) {
    const IronLIR_Instr *in = blk->instrs[i];
    IronLIR_ValueId pv = (IronLIR_ValueId)(k + 1);
    const Iron_Type *pt = fn->params[k].type;
    if (in->call.arg_count != 1) return false;
    if (km_is_glue(fn, in, "$copy")) {
        const IronLIR_Instr *ts = km_def(fn, in->call.args[0]);
        if (!km_plain_slot(ts) || !iron_type_equals(ts->alloca.alloc_type, pt)) return false;
        int stores = 0;
        for (int b = 0; b < fn->block_count; b++)
            for (int j = 0; j < fn->blocks[b]->instr_count; j++) {
                const IronLIR_Instr *s = fn->blocks[b]->instrs[j];
                if (s->kind == IRON_LIR_STORE && s->store.ptr == in->call.args[0]) stores++;
            }
        if (stores != 1) return false;
        for (int j = i - 1; j >= 0; j--) {
            const IronLIR_Instr *p = blk->instrs[j];
            if (p->kind == IRON_LIR_FUNC_REF) continue;
            return p->kind == IRON_LIR_STORE && p->store.ptr == in->call.args[0] &&
                   p->store.value == pv;
        }
        return false;
    }
    const char *n = km_call_name(fn, in);
    size_t nl = n ? strlen(n) : 0;
    return n && strncmp(n, "Iron_List_", 10) == 0 && nl > 6 && strcmp(n + nl - 6, "_clone") == 0 &&
           in->call.args[0] == pv && in->id != IRON_LIR_VALUE_INVALID &&
           in->type && iron_type_equals(in->type, pt);
}

static KmParam *km_param(Km *c, IronLIR_Func *fn, int k);

/* The hold a function places on a parameter around the call at blk[i]
 * that passes it on:
 *
 *     call $hold_pin(%p)            a list: its buffer is pinned
 *     call g(.., %p, ..)
 *     call $hold_unpin(%p)
 *
 *     call $match_hold(%p, %key)    an enum, an interface value: the lists
 *     call g(.., %p, ..)            it owns are pinned from a copy of its
 *     call $match_unhold(%key)      bytes in the key's slot
 *
 * The hold is there because the function was lent the value: the callee
 * could run code that changes the place it came from. In the owning form
 * the value is the function's own, and it was handed over by a caller
 * that proved nothing else can reach it; a parameter cannot be changed
 * through its own name (E0266). So nothing the callee runs can touch what
 * is held, the hold never stops anything, and the owning form leaves it
 * out, which it must: the callee keeps the very buffer the hold pinned.
 *
 * False when a hold is there in a shape that is not this one; *pin and
 * *unpin are NULL when there is none. */
static bool km_forward_hold(const IronLIR_Func *fn, const IronLIR_Block *blk, int i,
                            IronLIR_ValueId pv, IronLIR_Instr **pin, IronLIR_Instr **unpin) {
    *pin = *unpin = NULL;
    /* The hold that begins before the call, nearest first. */
    for (int j = i - 1; j >= 0 && !*pin; j--) {
        IronLIR_Instr *in = blk->instrs[j];
        if (in->kind != IRON_LIR_CALL) continue;
        const char *n = km_call_name(fn, in);
        if (!n || n[0] != '$' || in->call.arg_count < 1) continue;
        if (in->call.args[0] != pv) continue;
        /* (A hold of an interface value that yields the value the call
         * is given has a third operand, that value: #2088.) */
        if ((strcmp(n, "$hold_pin") == 0 && (in->call.arg_count == 1 || in->call.pin_row)) ||
            (strcmp(n, "$match_hold") == 0 &&
             (in->call.arg_count == 2 || iron_lir_hold_yields(fn, in))))
            *pin = in;
        else
            break;                         /* an earlier hold that ended, a drop */
    }
    /* Its end: among the holds let go right after the call. */
    for (int j = i + 1; j < blk->instr_count; j++) {
        IronLIR_Instr *in = blk->instrs[j];
        if (in->kind == IRON_LIR_FUNC_REF) continue;
        if (in->kind != IRON_LIR_CALL || (in->call.arg_count != 1 && !in->call.pin_row)) break;
        const char *n = km_call_name(fn, in);
        if (!n) break;
        bool list = strcmp(n, "$hold_unpin") == 0;
        bool keyed = strcmp(n, "$match_unhold") == 0;
        if (!list && !keyed) break;
        if (list && in->call.args[0] == pv) {
            if (*unpin) return false;
            *unpin = in;
        }
        if (keyed && *pin && (*pin)->call.arg_count >= 2 && !(*pin)->call.pin_row &&
            in->call.args[0] == (*pin)->call.args[1]) {
            if (*unpin) return false;
            *unpin = in;
        }
    }
    if (!*pin && !*unpin) return true;
    if (!*pin || !*unpin) return false;
    bool keyed = (*pin)->call.arg_count >= 2 && !(*pin)->call.pin_row;
    const char *un = km_call_name(fn, *unpin);
    if (strcmp(un, keyed ? "$match_unhold" : "$hold_unpin") != 0) return false;
    /* Nothing else lets go of this hold, and the key holds nothing else. */
    IronLIR_ValueId held = keyed ? (*pin)->call.args[1] : pv;
    for (int b = 0; b < fn->block_count; b++)
        for (int j = 0; j < fn->blocks[b]->instr_count; j++) {
            const IronLIR_Instr *in = fn->blocks[b]->instrs[j];
            if (in == *pin || in == *unpin || in->kind != IRON_LIR_CALL) continue;
            const char *n = km_call_name(fn, in);
            if (!n || n[0] != '$') continue;
            if (!keyed) continue;
            for (int a = 0; a < in->call.arg_count; a++)
                if (in->call.args[a] == held) return false;
        }
    return true;
}

/* The position at which the call at blk[i] passes parameter k of fn, whole
 * and by value, on to a function that copies it to keep it (or passes it
 * on in turn); -1 when it does not.
 *
 *     func wrap(r: Row) { self.add(r) }      call table_add(%self, %r)
 *
 * In the owning form of fn the value is fn's to give, as a temporary is a
 * caller's: the call goes to the callee's owning form and fn's slot is
 * cleared after it. */
static int km_forward_arg(Km *c, IronLIR_Func *fn, const IronLIR_Block *blk, int i, int k,
                          const KmReach *r, const IronLIR_Instr **hold_end) {
    *hold_end = NULL;
    const IronLIR_Instr *in = blk->instrs[i];
    if (in->kind != IRON_LIR_CALL || in->call.param_copy) return -1;
    const char *n = km_call_name(fn, in);
    if (!n || n[0] == '$' || km_is_owning_form(c, n)) return -1;
    IronLIR_Func *g = km_func(c, n);
    if (!g || g->is_extern || g->block_count == 0 || g->param_count != in->call.arg_count)
        return -1;
    IronLIR_ValueId pv = (IronLIR_ValueId)(k + 1);
    int at = -1;
    for (int a = 0; a < in->call.arg_count; a++)
        if (km_given(fn, in->call.args[a]) == pv) {
            if (at >= 0) return -1;               /* given twice: lent */
            at = a;
        }
    if (at < 0 || at >= KM_MAX_PARAMS) return -1;
    if (in->call.args_by_addr && in->call.args_by_addr[at]) return -1;
    /* Nothing else the call is given was read out of the parameter. */
    IronLIR_Operands ops = iron_lir_operands(in);
    IronLIR_ValueId v;
    int reads = 0;
    while (iron_lir_next_operand(&ops, &v))
        if (km_reached(r, v)) reads++;
    if (reads != 1) return -1;
    if (!g->params[at].type || !iron_type_equals(g->params[at].type, fn->params[k].type))
        return -1;
    IronLIR_Instr *pin, *unpin;
    if (!km_forward_hold(fn, blk, i, pv, &pin, &unpin)) return -1;
    *hold_end = unpin;
    if (!km_param_candidate(c, g, at)) return -1;
    /* A function that passes its parameter to itself in the same position
     * (`insert(r)` that goes down a tree): the owning form calls itself,
     * and whichever call ends the descent keeps the value or drops it.
     * (The function lowered again still names the original.) */
    if (strcmp(n, fn->name) == 0 && at == k) return at;
    /* A parameter that comes back to the function through others, or in
     * another position, is lent there: the answer for the callee is being
     * worked out. The refusal is remembered, so that the function lowered
     * again is read the same way. */
    char key[512];
    snprintf(key, sizeof(key), "%s|%d|%s|%d", fn->name, k, n, at);
    if (shgeti(c->denied, key) >= 0) return -1;
    KmParam *gp = km_param(c, g, at);
    if (!gp) return -1;
    if (gp->busy) {
        size_t kl = strlen(key) + 1;
        char *kept = iron_arena_alloc(c->module->arena, kl, 1);
        if (kept) {
            memcpy(kept, key, kl);
            shput(c->denied, kept, true);
        }
        return -1;
    }
    return gp->sites ? at : -1;
}

/* The function copies parameter k whole, or gives it to a function of the
 * module: the only places a hand-over site can be. */
static bool km_param_kept_or_passed(Km *c, const IronLIR_Func *fn, int k) {
    IronLIR_ValueId pv = (IronLIR_ValueId)(k + 1);
    for (int b = 0; b < fn->block_count; b++)
        for (int i = 0; i < fn->blocks[b]->instr_count; i++) {
            const IronLIR_Instr *in = fn->blocks[b]->instrs[i];
            if (in->kind != IRON_LIR_CALL) continue;
            if (in->call.param_copy == k + 1) return true;
            const char *n = km_call_name(fn, in);
            if (!n || n[0] == '$') continue;
            for (int a = 0; a < in->call.arg_count; a++)
                if (km_given(fn, in->call.args[a]) == pv && km_func(c, n) != NULL) return true;
        }
    return false;
}

/* The copies of parameter k after which the function reads neither the
 * parameter nor anything it read out of it, and the calls that pass it on
 * to a function that keeps it under the same condition (stb_ds, NULL for
 * none). */
static IronLIR_Instr **km_param_sites(Km *c, IronLIR_Func *fn, int k) {
    if (!km_param_kept_or_passed(c, fn, k) || !km_param_candidate(c, fn, k)) return NULL;
    IronLIR_ValueId slot = km_param_slot(fn, k);
    if (slot == IRON_LIR_VALUE_INVALID || !km_slot_written_once(fn, slot)) return NULL;
    if (!iron_type_equals(km_def(fn, slot)->alloca.alloc_type, fn->params[k].type)) return NULL;

    KmReach r = km_reach_new(fn);
    IronLIR_Instr **sites = NULL;
    if (!r.bad) {
        r.in[k + 1] = true;
        km_reach_run(c, &r);
    }
    for (int b = 0; !r.bad && b < fn->block_count; b++) {
        IronLIR_Block *blk = fn->blocks[b];
        for (int i = 0; i < blk->instr_count; i++) {
            IronLIR_Instr *in = blk->instrs[i];
            if (in->kind != IRON_LIR_CALL) continue;
            r.skip = NULL;
            if (in->call.param_copy == k + 1) {
                if (!km_copy_shape(fn, blk, i, k)) continue;
            } else if (km_forward_arg(c, fn, blk, i, k, &r, &r.skip) < 0) {
                continue;
            }
            if (km_dead_after(&r, b, i)) arrput(sites, in);
            r.skip = NULL;
        }
    }
    free(r.in);
    /* A function that only ever passes the parameter to itself keeps
     * nothing: an owning form would save no copy. */
    bool keeps = false;
    for (int s = 0; s < (int)arrlen(sites) && !keeps; s++) {
        const char *n = sites[s]->call.param_copy ? NULL : km_call_name(fn, sites[s]);
        keeps = !n || strcmp(n, fn->name) != 0;
    }
    if (!keeps) {
        arrfree(sites);
        sites = NULL;
    }
    return sites;
}

static KmParam *km_param(Km *c, IronLIR_Func *fn, int k) {
    ptrdiff_t pi = hmgeti(c->params, fn);
    KmParam *ps;
    if (pi < 0) {
        ps = calloc((size_t)(fn->param_count > 0 ? fn->param_count : 1), sizeof(KmParam));
        if (!ps) return NULL;
        hmput(c->params, fn, ps);
    } else {
        ps = c->params[pi].value;
    }
    if (!ps[k].known) {
        ps[k].known = true;
        ps[k].busy = true;
        ps[k].sites = km_param_sites(c, fn, k);
        ps[k].busy = false;
        if (ps[k].sites) c->stats.params++;
    }
    return &ps[k];
}

/* ── A copy the caller made for the callee ───────────────────────────────── */

/* The `$copy` into `slot` that the caller made only because the callee may
 * change the place the argument was read from (call.hold_for, #2050), or
 * NULL. iron_lir_hold_lent_params takes it out again, with the `$drop` of
 * the slot, where the callee changes no such place: the slot then has the
 * bytes of the place and owns nothing. */
static const IronLIR_Instr *km_callee_hold(const IronLIR_Func *fn, IronLIR_ValueId slot) {
    for (int b = 0; b < fn->block_count; b++)
        for (int i = 0; i < fn->blocks[b]->instr_count; i++) {
            const IronLIR_Instr *in = fn->blocks[b]->instrs[i];
            if (in->kind == IRON_LIR_CALL && in->call.hold_for && in->call.arg_count == 1 &&
                in->call.args[0] == slot && km_is_glue(fn, in, "$copy"))
                return in;
        }
    return NULL;
}

/* The value in `slot` is handed over: the copy that made the caller its
 * owner stays, whatever the callee changes (#4253). */
static void km_own_callee_hold(IronLIR_Func *fn, IronLIR_ValueId slot) {
    for (int b = 0; b < fn->block_count; b++)
        for (int i = 0; i < fn->blocks[b]->instr_count; i++) {
            IronLIR_Instr *in = fn->blocks[b]->instrs[i];
            if (in->kind == IRON_LIR_CALL && in->call.hold_for && in->call.arg_count == 1 &&
                in->call.args[0] == slot)
                in->call.hold_for = NULL;
        }
}

/* ── The caller ──────────────────────────────────────────────────────────── */

/* The slot of the caller that owns argument `a` of the call at blk b,
 * index i, when the caller drops it on every path from the call and reads
 * neither it nor anything read out of it before that; INVALID otherwise. */
static IronLIR_ValueId km_arg_slot(Km *c, IronLIR_Func *fn, int b, int i, int a,
                                   const Iron_Type *param_type, const char **why) {
    IronLIR_Block *blk = fn->blocks[b];
    IronLIR_Instr *call = blk->instrs[i];
    *why = "the argument is not a temporary or a local of the caller";
    if (call->call.args_by_addr && call->call.args_by_addr[a]) return IRON_LIR_VALUE_INVALID;
    IronLIR_ValueId av = call->call.args[a];
    IronLIR_Instr *ad = km_def(fn, av);
    if (!ad) return IRON_LIR_VALUE_INVALID;   /* a parameter of the caller: lent to it */
    if (!ad->type || !iron_type_equals(ad->type, param_type)) {
        *why = "the argument is converted to the parameter's type";
        return IRON_LIR_VALUE_INVALID;
    }

    IronLIR_ValueId slot = IRON_LIR_VALUE_INVALID;
    if (ad->kind == IRON_LIR_LOAD) {
        /* A local read where it is. */
        slot = ad->load.ptr;
    } else if (ad->kind == IRON_LIR_CALL || ad->kind == IRON_LIR_CONSTRUCT ||
               ad->kind == IRON_LIR_ARRAY_LIT) {
        /* A fresh value, kept in a temporary for the call. */
        if (ad->kind == IRON_LIR_CALL) {
            const char *n = km_call_name(fn, ad);
            if (n && n[0] == '$') return IRON_LIR_VALUE_INVALID;
        }
        for (int j = 0; j < i; j++) {
            const IronLIR_Instr *s = blk->instrs[j];
            if (s->kind != IRON_LIR_STORE || s->store.value != av) continue;
            if (slot != IRON_LIR_VALUE_INVALID) return IRON_LIR_VALUE_INVALID;
            slot = s->store.ptr;
        }
    }
    IronLIR_Instr *sd = km_def(fn, slot);
    if (!km_plain_slot(sd) || !iron_type_equals(sd->alloca.alloc_type, param_type))
        return IRON_LIR_VALUE_INVALID;

    KmReach r = km_reach_new(fn);
    bool ok = !r.bad;
    if (ok) {
        r.owner = slot;
        r.taker = call;
        r.in[slot] = true;
        r.in[av] = true;
        km_reach_run(c, &r);
        ok = !r.bad;
        if (!ok) *why = "a pointer, a view, a closure or a task may refer to the argument";
    }
    /* The call itself is given the value once. */
    if (ok) {
        IronLIR_Operands ops = iron_lir_operands(call);
        IronLIR_ValueId v;
        int reads = 0;
        while (iron_lir_next_operand(&ops, &v))
            if (km_reached(&r, v)) reads++;
        ok = reads == 1;
        if (!ok) *why = "the call is given the argument twice";
    }
    if (ok && !km_dead_after(&r, b, i)) {
        ok = false;
        *why = "the caller uses the argument after the call, or does not drop it";
    }
    free(r.in);
    /* A copy made for the callee that will be taken out: the value is the
     * place's, and the callee makes the one copy there is (#4253). */
    if (ok && c->module->has_callee_holds) {
        const IronLIR_Instr *hold = km_callee_hold(fn, slot);
        if (hold && !iron_lir_callee_hold_stays(c->module, fn, hold, &c->holds)) {
            ok = false;
            *why = "the argument is read where it is kept, which the callee does not change";
        }
    }
    return ok ? slot : IRON_LIR_VALUE_INVALID;
}

/* ── Changing the code ───────────────────────────────────────────────────── */

/* Moves the instruction a builder just appended to blk to index `at`. */
static void km_place(IronLIR_Block *blk, int at, IronLIR_Instr *in) {
    (void)arrpop(blk->instrs);
    arrins(blk->instrs, at, in);
    blk->instr_count = (int)arrlen(blk->instrs);
}

/* Clears `slot` at index `at` of blk; returns the index after it. */
static int km_clear_slot(IronLIR_Func *fn, IronLIR_Block *blk, int at, IronLIR_ValueId slot,
                         Iron_Span span) {
    Iron_Type *t = km_def(fn, slot)->alloca.alloc_type;
    IronLIR_Instr *z = iron_lir_const_null(fn, blk, t, span);
    km_place(blk, at, z);
    IronLIR_Instr *st = iron_lir_store(fn, blk, slot, z->id, span);
    km_place(blk, at + 1, st);
    return at + 2;
}

static int km_uses(const IronLIR_Func *fn, IronLIR_ValueId id) {
    int n = 0;
    for (int b = 0; b < fn->block_count; b++)
        for (int i = 0; i < fn->blocks[b]->instr_count; i++) {
            IronLIR_Operands ops = iron_lir_operands(fn->blocks[b]->instrs[i]);
            IronLIR_ValueId v;
            while (iron_lir_next_operand(&ops, &v))
                if (v == id) n++;
        }
    return n;
}

/* A value of the type can hold a list (#2315: a list that is handed over
 * is left as its copy would be, `$adopt`). Only quiet types are asked. */
static bool km_owns_list(const Iron_Type *t, int depth) {
    if (!t) return false;
    if (depth > 12) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_ARRAY:
        return (t->array.size < 0 && !t->array.is_bounded) || km_owns_list(t->array.elem, depth + 1);
    case IRON_TYPE_NULLABLE:
        return km_owns_list(t->nullable.inner, depth + 1);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (km_owns_list(t->tuple.elem_types[i], depth + 1)) return true;
        return false;
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        Iron_Type ***vpt = t->enu.variant_payload_types;
        if (!ed || !ed->has_payloads || !vpt) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            for (int k = 0; ev && vpt[j] && k < ev->payload_count; k++)
                if (km_owns_list(vpt[j][k], depth + 1)) return true;
        }
        return false;
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        for (int i = 0; od && i < od->field_count; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            const Iron_Type *ft = f ? (f->resolved_type ? f->resolved_type : f->field_type_cached)
                                    : NULL;
            if (km_owns_list(ft, depth + 1)) return true;
        }
        return false;
    }
    case IRON_TYPE_INTERFACE:
        return true;        /* one of its objects may: the emitter knows them */
    default:
        return false;
    }
}

/* Makes the copy at `site` hand parameter k over. */
static bool km_patch_site(IronLIR_Func *fn, IronLIR_Instr *site, IronLIR_ValueId slot) {
    int b, i;
    if (!km_position(fn, site, &b, &i)) return false;
    IronLIR_Block *blk = fn->blocks[b];
    IronLIR_ValueId fref = site->call.func_ptr;
    Iron_Span span = site->span;
    bool lists = km_owns_list(km_def(fn, slot)->alloca.alloc_type, 0);
    if (km_is_glue(fn, site, "$copy")) {
        /* The bytes stored in the copy's slot are the value: no copy. Its
         * lists are left as those of a copy would be (#2315). */
        if (lists) {
            IronLIR_Instr *fr = iron_lir_func_ref(fn, blk, "$adopt", NULL, span);
            km_place(blk, i, fr);
            site->call.func_ptr = fr->id;
            i += 2;
        } else {
            arrdel(blk->instrs, i);
            blk->instr_count = (int)arrlen(blk->instrs);
        }
        km_clear_slot(fn, blk, i, slot, span);
    } else {
        /* The list as it was given, in place of its clone. */
        Iron_Type *t = site->type;
        IronLIR_ValueId id = site->id;
        arrfree(site->call.args);
        memset(&site->call, 0, sizeof(site->call));
        site->kind = IRON_LIR_LOAD;
        site->id = id;
        site->type = t;
        site->load.ptr = slot;
        if (lists) {
            IronLIR_Instr *fr = iron_lir_func_ref(fn, blk, "$adopt", NULL, span);
            km_place(blk, i, fr);
            IronLIR_ValueId args[1] = { slot };
            IronLIR_Instr *call = iron_lir_call(fn, blk, NULL, fr->id, args, 1, NULL, span);
            call->call.self_by_addr = true;
            km_place(blk, i + 1, call);
            i += 2;
        }
        km_clear_slot(fn, blk, i + 1, slot, span);
    }
    /* The reference to the glue or the clone function named nothing else. */
    if (km_uses(fn, fref) == 0) {
        for (int j = 0; j < blk->instr_count; j++) {
            if (blk->instrs[j]->id != fref || blk->instrs[j]->kind != IRON_LIR_FUNC_REF) continue;
            arrdel(blk->instrs, j);
            blk->instr_count = (int)arrlen(blk->instrs);
            break;
        }
    }
    return true;
}

/* Drops the function's slot of an owned parameter before every return. */
static void km_drop_at_returns(IronLIR_Func *fn, IronLIR_ValueId slot) {
    for (int b = 0; b < fn->block_count; b++) {
        IronLIR_Block *blk = fn->blocks[b];
        if (blk->instr_count == 0) continue;
        IronLIR_Instr *last = blk->instrs[blk->instr_count - 1];
        if (last->kind != IRON_LIR_RETURN) continue;
        int at = blk->instr_count - 1;
        IronLIR_Instr *fr = iron_lir_func_ref(fn, blk, "$drop", NULL, last->span);
        km_place(blk, at, fr);
        IronLIR_ValueId args[1] = { slot };
        IronLIR_Instr *call = iron_lir_call(fn, blk, NULL, fr->id, args, 1, NULL, last->span);
        call->call.self_by_addr = true;
        km_place(blk, at + 1, call);
    }
}

/* The owning form of fn for the parameters of mask, made on first use. */
static IronLIR_Func *km_owning_form(Km *c, IronLIR_Func *fn, uint32_t mask) {
    char suffix[32];
    snprintf(suffix, sizeof(suffix), KM_SUFFIX "%x", (unsigned)mask);
    size_t nl = strlen(fn->name) + strlen(suffix) + 1;
    char *name = iron_arena_alloc(c->module->arena, nl, 1);
    if (!name) return NULL;
    snprintf(name, nl, "%s%s", fn->name, suffix);
    IronLIR_Func *have = km_func(c, name);
    if (have) {
        /* A function of the program with the very name the form would
         * take is not the form: the callers keep calling the original. */
        return km_is_owning_form(c, name) ? have : NULL;
    }
    if (shgeti(c->failed, name) >= 0) return NULL;

    IronLIR_Func *vf = c->lower_again ? c->lower_again(c->lower_ctx, fn, name) : NULL;
    bool ok = vf && vf != fn && vf->block_count == fn->block_count &&
              vf->param_count == fn->param_count;
    /* The same analysis on the same instructions gives the same copies. */
    IronLIR_Instr **sites[KM_MAX_PARAMS] = { 0 };
    IronLIR_ValueId slots[KM_MAX_PARAMS];
    for (int k = 0; ok && k < fn->param_count && k < KM_MAX_PARAMS; k++) {
        if (!(mask & (1u << k))) continue;
        /* (The denials of km_forward_arg are kept under the name of the
         * original: ask under it.) */
        const char *vn = vf->name;
        vf->name = fn->name;
        sites[k] = km_param_sites(c, vf, k);
        vf->name = vn;
        slots[k] = km_param_slot(vf, k);
        KmParam *orig = km_param(c, fn, k);
        ok = sites[k] && orig && orig->sites && arrlen(sites[k]) == arrlen(orig->sites) &&
             slots[k] != IRON_LIR_VALUE_INVALID;
    }
    for (int k = 0; ok && k < fn->param_count && k < KM_MAX_PARAMS; k++) {
        if (!(mask & (1u << k))) continue;
        for (int s = 0; ok && s < (int)arrlen(sites[k]); s++) {
            IronLIR_Instr *site = sites[k][s];
            if (site->call.param_copy) {
                ok = km_patch_site(vf, site, slots[k]);
                continue;
            }
            /* A call that passes the parameter on: handed over when the
             * calls of the form are visited (km_visit_call). */
            IronLIR_ValueId pv = (IronLIR_ValueId)(k + 1);
            for (int a = 0; a < site->call.arg_count; a++) {
                if (km_given(vf, site->call.args[a]) != pv) continue;
                /* The owning form leaves the hold out and hands on the
                 * parameter itself: a hold that yields the value the call
                 * is given (#2088) gives the call the parameter again
                 * first, and is then the hold km_forward_hold knows. */
                if (site->call.args[a] != pv)
                    iron_lir_hold_yield_place(vf, km_def(vf, site->call.args[a]));
                if (site->call.args[a] != pv) { ok = false; break; }
                KmForward f = { .call = site, .arg = a, .slot = slots[k] };
                int sb, si;
                ok = km_position(vf, site, &sb, &si) &&
                     km_forward_hold(vf, vf->blocks[sb], si, pv, &f.pin, &f.unpin);
                if (ok) arrput(c->forwards, f);
            }
        }
        if (ok) km_drop_at_returns(vf, slots[k]);
    }
    for (int k = 0; k < KM_MAX_PARAMS; k++) arrfree(sites[k]);
    if (!ok) {
        if (c->report) fprintf(c->report, "keep-move: no owning form %s\n", name);
        /* Nothing calls it: it is dropped with the unreachable functions.
         * (A half-changed body is never called either.) */
        shput(c->failed, name, true);
        return NULL;
    }
    shput(c->by_name, name, vf);
    shput(c->made, name, true);
    /* It makes a pointer exactly where fn does. */
    ptrdiff_t ai = hmgeti(c->may_addr, fn);
    hmput(c->may_addr, vf, (uint8_t)(ai >= 0 ? c->may_addr[ai].value : 2));
    c->stats.variants++;
    if (c->report) fprintf(c->report, "keep-move: owning form %s\n", name);
    return vf;
}

/* The call at blk b, index i of fn: hand over what the callee would copy
 * and the caller would drop. Returns the index to go on from. */
static int km_visit_call(Km *c, IronLIR_Func *fn, int b, int i) {
    IronLIR_Block *blk = fn->blocks[b];
    IronLIR_Instr *call = blk->instrs[i];
    const char *n = km_call_name(fn, call);
    if (!n || n[0] == '$' || km_is_owning_form(c, n)) return i + 1;
    IronLIR_Func *callee = km_func(c, n);
    if (!callee || callee->is_extern || callee->block_count == 0 ||
        callee->param_count != call->call.arg_count)
        return i + 1;

    uint32_t mask = 0;
    IronLIR_ValueId slots[KM_MAX_PARAMS];
    ptrdiff_t fwd[KM_MAX_PARAMS];           /* index in c->forwards, or -1 */
    for (int k = 0; k < KM_MAX_PARAMS; k++) fwd[k] = -1;
    for (int k = 0; k < callee->param_count && k < KM_MAX_PARAMS; k++) {
        if (!km_param_candidate(c, callee, k)) continue;
        KmParam *p = km_param(c, callee, k);
        if (!p || !p->sites) continue;
        const char *why = NULL;
        slots[k] = km_arg_slot(c, fn, b, i, k, callee->params[k].type, &why);
        /* A parameter this owning form owns and passes on here. */
        for (ptrdiff_t f = 0; f < arrlen(c->forwards); f++)
            if (c->forwards[f].call == call && c->forwards[f].arg == k) {
                slots[k] = c->forwards[f].slot;
                fwd[k] = f;
            }
        /* Two arguments are not handed over out of one slot. */
        for (int j = 0; j < k && slots[k] != IRON_LIR_VALUE_INVALID; j++)
            if ((mask & (1u << j)) && slots[j] == slots[k]) {
                slots[k] = IRON_LIR_VALUE_INVALID;
                why = "the call is given the argument twice";
            }
        if (slots[k] != IRON_LIR_VALUE_INVALID) {
            mask |= 1u << k;
        } else if (c->explain) {
            fprintf(c->report, "keep-move: %s:%u: %s lends `%s` to %s: %s\n",
                    call->span.filename ? call->span.filename : "?", (unsigned)call->span.line,
                    fn->name, callee->params[k].name ? callee->params[k].name : "?", n, why);
        }
    }
    if (!mask) return i + 1;
    IronLIR_Func *vf = km_owning_form(c, callee, mask);
    if (!vf) return i + 1;

    /* The function lowered again is a new entry of the module's list. */
    blk = fn->blocks[b];
    IronLIR_Instr *fref = km_def(fn, call->call.func_ptr);
    if (km_uses(fn, fref->id) == 1) {
        fref->func_ref.func_name = vf->name;
    } else {
        IronLIR_Instr *nf = iron_lir_func_ref(fn, blk, vf->name, fref->type, call->span);
        km_place(blk, i, nf);
        call->call.func_ptr = nf->id;
        i++;
    }
    int at = i + 1;
    for (int k = 0; k < callee->param_count && k < KM_MAX_PARAMS; k++) {
        if (!(mask & (1u << k))) continue;
        km_own_callee_hold(fn, slots[k]);
        at = km_clear_slot(fn, blk, at, slots[k], call->span);
        c->stats.calls++;
        if (c->report)
            fprintf(c->report, "keep-move: %s:%u: %s hands `%s` to %s\n",
                    call->span.filename ? call->span.filename : "?", (unsigned)call->span.line,
                    fn->name, callee->params[k].name ? callee->params[k].name : "?", n);
    }
    /* The hold the function placed on what it now hands on is left out
     * (km_forward_hold). */
    bool removed = false;
    for (int k = 0; k < callee->param_count && k < KM_MAX_PARAMS; k++) {
        if (!(mask & (1u << k)) || fwd[k] < 0 || !c->forwards[fwd[k]].pin) continue;
        IronLIR_Instr *gone[2] = { c->forwards[fwd[k]].pin, c->forwards[fwd[k]].unpin };
        for (int g = 0; g < 2; g++) {
            IronLIR_ValueId fr = gone[g]->call.func_ptr;
            for (int j = 0; j < blk->instr_count; j++) {
                if (blk->instrs[j] != gone[g]) continue;
                arrdel(blk->instrs, j);
                blk->instr_count = (int)arrlen(blk->instrs);
                break;
            }
            if (km_uses(fn, fr) == 0)
                for (int j = 0; j < blk->instr_count; j++) {
                    if (blk->instrs[j]->id != fr || blk->instrs[j]->kind != IRON_LIR_FUNC_REF)
                        continue;
                    arrdel(blk->instrs, j);
                    blk->instr_count = (int)arrlen(blk->instrs);
                    break;
                }
        }
        c->forwards[fwd[k]].pin = c->forwards[fwd[k]].unpin = NULL;
        removed = true;
    }
    if (removed) {
        int cb, ci;
        return km_position(fn, call, &cb, &ci) && cb == b ? ci + 1 : blk->instr_count;
    }
    return at;
}

/* One line for a call of fn that passes a parameter of fn, whole, to a
 * function that keeps it: whether the owning form of fn hands it on. */
static void km_explain_passing(Km *c, IronLIR_Func *fn, IronLIR_Instr *in) {
    const char *n = km_call_name(fn, in);
    if (!n || n[0] == '$') return;
    IronLIR_Func *g = km_func(c, n);
    if (!g || g->is_extern || g->block_count == 0 || g->param_count != in->call.arg_count) return;
    for (int a = 0; a < in->call.arg_count && a < KM_MAX_PARAMS; a++) {
        IronLIR_ValueId av = km_given(fn, in->call.args[a]);
        if (av == IRON_LIR_VALUE_INVALID || av > (IronLIR_ValueId)fn->param_count ||
            km_def(fn, av) != NULL)
            continue;
        int k = (int)av - 1;
        if (!km_param_candidate(c, g, a)) continue;
        KmParam *gp = km_param(c, g, a);
        if (!gp || !gp->sites) continue;
        bool moves = false;
        if (km_param_candidate(c, fn, k)) {
            KmParam *p = km_param(c, fn, k);
            for (int s = 0; p && s < (int)arrlen(p->sites); s++)
                if (p->sites[s] == in) moves = true;
        }
        fprintf(c->report, "keep-move: %s:%u: %s passes `%s` on to %s: %s\n",
                in->span.filename ? in->span.filename : "?", (unsigned)in->span.line, fn->name,
                fn->params[k].name ? fn->params[k].name : "?", n,
                moves ? "can hand it over"
                      : "stays lent: the parameter is used after the call, may be referred "
                        "to, or is not one the function is lent by value");
    }
}

/* One line for each copy of a whole parameter in fn: whether it can hand
 * the parameter over, and why not. */
static void km_explain_copies(Km *c, IronLIR_Func *fn) {
    if (fn->is_extern || !fn->name || km_is_owning_form(c, fn->name)) return;
    for (int b = 0; b < fn->block_count; b++) {
        IronLIR_Block *blk = fn->blocks[b];
        for (int i = 0; i < blk->instr_count; i++) {
            IronLIR_Instr *in = blk->instrs[i];
            if (in->kind != IRON_LIR_CALL) continue;
            if (!in->call.param_copy) {
                km_explain_passing(c, fn, in);
                continue;
            }
            int k = in->call.param_copy - 1;
            if (k >= fn->param_count) continue;
            const char *why = NULL;
            bool moves = false;
            if (!km_param_candidate(c, fn, k)) {
                if (!km_quiet(c, fn->params[k].type, &why)) {
                    /* why says which part */
                } else {
                    why = "the parameter is not one the function is lent by value";
                }
            } else {
                KmParam *p = km_param(c, fn, k);
                for (int s = 0; p && s < (int)arrlen(p->sites); s++)
                    if (p->sites[s] == in) moves = true;
                if (!moves)
                    why = p && p->sites ? "the parameter is read after this copy"
                        : "the parameter, or something read out of it, is used after the copy "
                          "or may be referred to";
            }
            fprintf(c->report, "keep-move: %s:%u: copy of `%s` in %s: %s%s\n",
                    in->span.filename ? in->span.filename : "?", (unsigned)in->span.line,
                    fn->params[k].name ? fn->params[k].name : "?", fn->name,
                    moves ? "can hand it over" : "stays a copy: ", moves ? "" : why);
        }
    }
}

void iron_lir_move_kept_copies(IronLIR_Module *module, Iron_Program *program,
                               IronLIR_LowerAgain lower_again, void *lower_ctx,
                               FILE *report, bool explain, IronLIR_KeepMoveStats *stats) {
    if (stats) memset(stats, 0, sizeof(*stats));
    if (!module || !program || !lower_again || !module->user_glue_known) return;
    Km c;
    memset(&c, 0, sizeof(c));
    c.module = module;
    c.program = program;
    c.lower_again = lower_again;
    c.lower_ctx = lower_ctx;
    c.report = report;
    c.explain = explain && report;
    c.copy_methods = km_copy_methods(program);

    /* Nothing to do in a program no function of which copies a parameter. */
    bool any = false;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->name) shput(c.by_name, (char *)fn->name, fn);
        for (int b = 0; !any && b < fn->block_count; b++)
            for (int i = 0; !any && i < fn->blocks[b]->instr_count; i++) {
                const IronLIR_Instr *in = fn->blocks[b]->instrs[i];
                any = in->kind == IRON_LIR_CALL && in->call.param_copy != 0;
            }
    }
    if (any) {
        km_compute_may_addr(&c);
        /* Every parameter is read before any call is changed: a call
         * that already goes to an owning form (a temporary given beside
         * the parameter) would no longer be read as one that passes the
         * parameter on, and what the pass does would depend on the order
         * of the functions and on whether it reports. */
        int first_count = module->func_count;
        for (int fi = 0; fi < first_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (fn->is_extern || fn->block_count == 0) continue;
            for (int k = 0; k < fn->param_count && k < KM_MAX_PARAMS; k++)
                if (km_param_kept_or_passed(&c, fn, k) && km_param_candidate(&c, fn, k))
                    (void)km_param(&c, fn, k);
        }
        for (int fi = 0; c.explain && fi < first_count; fi++)
            km_explain_copies(&c, module->funcs[fi]);
        /* The list grows by the owning forms, whose calls are visited too. */
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (fn->is_extern) continue;
            for (int b = 0; b < fn->block_count; b++)
                for (int i = 0; i < fn->blocks[b]->instr_count;) {
                    if (fn->blocks[b]->instrs[i]->kind == IRON_LIR_CALL)
                        i = km_visit_call(&c, fn, b, i);
                    else
                        i++;
                }
        }
    }
    if (stats) *stats = c.stats;
    for (ptrdiff_t i = 0; i < hmlen(c.params); i++) {
        KmParam *ps = c.params[i].value;
        for (int k = 0; k < c.params[i].key->param_count; k++) arrfree(ps[k].sites);
        free(ps);
    }
    hmfree(c.params);
    hmfree(c.may_addr);
    shfree(c.by_name);
    shfree(c.copy_methods);
    shfree(c.failed);
    shfree(c.made);
    shfree(c.denied);
    arrfree(c.forwards);
    iron_lir_callee_holds_free(&c.holds);
}
