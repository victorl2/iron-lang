/* shared_change.c: which functions may change a place that is not their
 * own (#2007). The contract is in shared_change.h.
 *
 * A seed per function from its own instructions, then a fixpoint over the
 * calls of functions that have a body. Everything that is not known to be
 * harmless counts as a change. */

#include "lir/shared_change.h"
#include "lir/lir_optimize.h"
#include "lir/lir_reach.h"
#include "parser/ast.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

/* ── Types ───────────────────────────────────────────────────────────────── */

static bool type_is_scalar(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL ||
                 t->kind == IRON_TYPE_NULL || t->kind == IRON_TYPE_VOID);
}

/* A number, a Bool, a String, a view of bytes, or an optional of one: a
 * runtime function given only these has no way to a place of the program. */
static bool type_is_plain_value(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return type_is_scalar(t) || (t && (t->kind == IRON_TYPE_STRING || t->kind == IRON_TYPE_VIEW));
}

static Iron_Type *field_type(const Iron_Node *f) {
    const Iron_Field *fd = (const Iron_Field *)f;
    if (!fd) return NULL;
    return fd->resolved_type ? fd->resolved_type : fd->field_type_cached;
}

/* The objects the runtime implements: what dropping one runs is decided by
 * its type arguments, which only Map, Set and Box carry in the type. */
static bool object_is_plain_decl(const Iron_ObjectDecl *od) {
    return od && od->name && !od->extends_name && od->generic_param_count == 0;
}

/* Whether a value of type `t` may own memory, so that replacing it frees
 * something. Unknown types do. */
static bool type_may_own(const Iron_Type *t) {
    if (!t) return true;
    if (type_is_scalar(t)) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_PTR:
    case IRON_TYPE_VIEW:
    case IRON_TYPE_SIMD:
        return false;
    case IRON_TYPE_NULLABLE:
        return type_may_own(t->nullable.inner);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || type_may_own(t->tuple.elem_types[i])) return true;
        return false;
    case IRON_TYPE_ARRAY:
        if (t->array.is_bounded || t->array.size >= 0) return type_may_own(t->array.elem);
        return true;
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) return true;
        if (!ed->has_payloads) return false;
        return true;
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!object_is_plain_decl(od) || t->object.elem || t->object.elem2) return true;
        if (od->field_count == 0) return true;      /* a type of the runtime, or nothing known */
        for (int i = 0; i < od->field_count; i++)
            if (type_may_own(field_type(od->fields[i]))) return true;
        return false;
    }
    default:
        return true;
    }
}

/* Bits of IronLIR_Module.user_glue. */
#define GLUE_DROP 1
#define GLUE_COPY 2

typedef struct {
    IronLIR_Module *module;
    Iron_TypeSeen seen;                   /* the types it was in */
    bool parts;                           /* also look for a part of type_holds_part */
    bool bytes;                           /* also look for what type_owns_bytes looks for */
    bool tasks;                           /* look for what type_waits_at_end looks for instead */
    const Iron_ObjectDecl *rows;          /* also look for a list of these (type_owns_rows) */
    const IronLIR_CellAsk *in_cell;       /* also look for memory of its own an address may lie in */
    IronLIR_SharedChangeEntry *drops;     /* with `rows`, `in_cell`: which functions change one, a `drop` block too */
} GlueWalk;

static GlueWalk glue_walk(IronLIR_Module *module) {
    GlueWalk w;
    w.module = module;
    w.parts = false;
    w.bytes = false;
    w.tasks = false;
    w.rows = NULL;
    w.in_cell = NULL;
    w.drops = NULL;
    iron_seen_init(&w.seen);
    return w;
}

/* A number of one byte, or what is not known to be another. */
static bool type_is_byte(const Iron_Type *t) {
    return !t || t->kind == IRON_TYPE_UINT8 || t->kind == IRON_TYPE_INT8;
}

/* Whether `t` is an object of the declaration `rows`, or cannot be told. The
 * name decides: two instances of a generic object are taken for one. */
static bool is_row(const Iron_Type *t, const Iron_ObjectDecl *rows) {
    if (!t) return true;
    if (t->kind != IRON_TYPE_OBJECT) return false;
    const Iron_ObjectDecl *od = t->object.decl;
    return !od || !od->name || !rows->name || strcmp(od->name, rows->name) == 0;
}

/* Whether the table `map` says that the `drop` block of `od` changes what it
 * is about, or does not know the block. */
static bool drop_block_changes(IronLIR_SharedChangeEntry *map, const Iron_ObjectDecl *od) {
    char name[256];
    int n = snprintf(name, sizeof name, "%s_drop", od->name);
    if (n < 0 || (size_t)n >= sizeof name) return true;
    for (char *c = name; *c; c++)
        if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
    return iron_lir_shared_change_lookup(map, name);
}

/* Whether one of the types `Ptr.of` gave addresses of may lie in the bytes of
 * a value of type `t` (#4372). */
static bool holds_pointed(const IronLIR_CellAsk *ask, const Iron_Type *t) {
    for (int i = 0; i < ask->pointed_count; i++)
        if (iron_lir_type_holds_in_place(t, ask->pointed[i])) return true;
    return false;
}

/* Whether dropping (or, with `copy`, copying) a value of type `t` may run
 * code of the program, or code whose effect is not known here: a `drop` or
 * `copy` block, the drop of an interface value or of what a function value
 * captured. A type met again adds nothing to what its first visit finds. */
static bool glue_runs_code(GlueWalk *w, const Iron_Type *t, bool copy) {
    if (!t) return true;
    if (type_is_scalar(t)) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_STRING:
        return w->bytes;
    case IRON_TYPE_PTR:
    case IRON_TYPE_VIEW:
    case IRON_TYPE_SIMD:
        return false;
    case IRON_TYPE_FUNC:
        return !copy;                     /* a copy retains the env; a drop may free it */
    case IRON_TYPE_WEAK_RC:
        /* Never runs the drop of what it refers to; it may free the memory
         * that lay in. */
        return w->bytes && glue_runs_code(w, t->weak_rc.inner, false);
    case IRON_TYPE_RC:
        if (copy) return false;
        return (w->in_cell && holds_pointed(w->in_cell, t->rc.inner)) || glue_runs_code(w, t->rc.inner, false);
    case IRON_TYPE_NULLABLE:
        return glue_runs_code(w, t->nullable.inner, copy);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || glue_runs_code(w, t->tuple.elem_types[i], copy))
                return true;
        return false;
    case IRON_TYPE_ARRAY:
        if (w->bytes && type_is_byte(t->array.elem)) return true;
        if (w->in_cell && t->array.size < 0 && !t->array.is_bounded && holds_pointed(w->in_cell, t->array.elem))
            return true;
        if (w->rows && t->array.size < 0 && !t->array.is_bounded && is_row(t->array.elem, w->rows)) return true;
        return glue_runs_code(w, t->array.elem, copy);
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) return true;
        if (!ed->has_payloads) return false;
        if (!t->enu.variant_payload_types) return true;
        if (!iron_type_enter(&w->seen, t)) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            if (!ev) return true;
            if (ev->payload_count > 0 && !t->enu.variant_payload_types[j]) return true;
            for (int k = 0; k < ev->payload_count; k++) {
                const Iron_Type *pt = t->enu.variant_payload_types[j][k];
                if (pt == t || (pt && pt->kind == IRON_TYPE_ENUM && pt->enu.decl == ed &&
                                (pt->enu.mangled_name == t->enu.mangled_name ||
                                 (pt->enu.mangled_name && t->enu.mangled_name &&
                                  strcmp(pt->enu.mangled_name, t->enu.mangled_name) == 0))))
                    continue;             /* the enum itself, in a cell */
                if (glue_runs_code(w, pt, copy)) return true;
            }
        }
        return false;
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od || !od->name) return true;
        if (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0) {
            if (!t->object.elem || glue_runs_code(w, t->object.elem, copy)) return true;
            if (strcmp(od->name, "Map") == 0 &&
                (!t->object.elem2 || glue_runs_code(w, t->object.elem2, copy)))
                return true;
            return false;
        }
        if (w->in_cell && strcmp(od->name, "Box") == 0 && t->object.elem)
            return iron_lir_type_holds_in_place(t->object.elem, w->in_cell->part) ||
                   holds_pointed(w->in_cell, t->object.elem) ||
                   glue_runs_code(w, t->object.elem, copy);
        if (w->tasks && (strncmp(od->name, "IronTask", 8) == 0 || strcmp(od->name, "Pool") == 0 ||
                         strcmp(od->name, "TaskGroup") == 0))
            return true;
        if (!object_is_plain_decl(od) || t->object.elem || t->object.elem2) return true;
        if (w->parts && (od->is_nocopy || strcmp(od->name, "FileHandle") == 0)) return true;
        if (w->bytes && (strcmp(od->name, "StringBuilder") == 0 || strcmp(od->name, "FileHandle") == 0))
            return true;
        if (!w->module || !w->module->user_glue_known) return true;
        ptrdiff_t gi = shgeti(w->module->user_glue, od->name);
        if (!w->tasks && gi >= 0 && (w->module->user_glue[gi].value & (copy ? GLUE_COPY : GLUE_DROP)) &&
            (copy || !(w->rows || w->in_cell) || drop_block_changes(w->drops, od)))
            return true;
        if (!iron_type_enter(&w->seen, t)) return false;
        bool runs = false;
        for (int i = 0; i < od->field_count && !runs; i++)
            runs = glue_runs_code(w, field_type(od->fields[i]), copy);
        return runs;
    }
    default:
        return true;                      /* an interface value, a generic parameter, anything else */
    }
}

static bool type_glue_runs_code(IronLIR_Module *module, const Iron_Type *t, bool copy) {
    GlueWalk w = glue_walk(module);
    bool runs = glue_runs_code(&w, t, copy);
    iron_seen_free(&w.seen);
    return runs;
}

/* Whether a value of type `t` is, or owns at any depth, a part that a guard
 * on lent bytes answers for (`$lent_guard`, #2390): an object with a `drop`
 * block, an object declared `nocopy`, a lock, a channel, a file, and what
 * cannot be told (an interface value, a function value). The run-time
 * question is written only where a value of such a type is released or moved
 * (IRON_LENT_GUARD_CHECK). */
static bool type_holds_part(IronLIR_Module *module, const Iron_Type *t) {
    GlueWalk w = glue_walk(module);
    w.parts = true;
    bool holds = glue_runs_code(&w, t, false);
    iron_seen_free(&w.seen);
    return holds;
}

/* Whether a value of type `t` owns, at any depth, memory a view of bytes
 * may read: the characters of a String, a list, an array or a bounded vector
 * of numbers of one byte, the buffer of a StringBuilder, and what cannot be
 * told (an interface value, a function value, what has a `drop` block). A
 * `Bytes` is made of nothing else by a program, and what a native gives is
 * known to natives only, which count as a change (#3508). */
static bool type_owns_bytes(IronLIR_Module *module, const Iron_Type *t) {
    GlueWalk w = glue_walk(module);
    w.bytes = true;
    bool owns = glue_runs_code(&w, t, false);
    iron_seen_free(&w.seen);
    return owns;
}

/* Whether a value of type `t` is, or owns at any depth, a growable list of
 * the objects `rows`, whose buffer goes with the value, and what cannot be
 * told (what type_holds_part counts; of a `drop` block the table `map` tells).
 * A weak handle owns no list (#3648). */
static bool type_owns_rows(IronLIR_Module *module, const Iron_Type *t, const Iron_ObjectDecl *rows,
                           IronLIR_SharedChangeEntry *map) {
    GlueWalk w = glue_walk(module);
    w.parts = true;
    w.rows = rows;
    w.drops = map;
    bool owns = !rows || glue_runs_code(&w, t, false);
    iron_seen_free(&w.seen);
    return owns;
}

/* Whether two types may be the same one. Names decide, and what has none is
 * taken for any other: two instances of a generic object are one. */
static bool type_may_be(const Iron_Type *a, const Iron_Type *b) {
    if (!a || !b) return true;
    if (a->kind == IRON_TYPE_GENERIC_PARAM || b->kind == IRON_TYPE_GENERIC_PARAM) return true;
    if (a->kind != b->kind) return false;
    if (a->kind == IRON_TYPE_OBJECT && a->object.decl && b->object.decl && a->object.decl->name &&
        b->object.decl->name)
        return strcmp(a->object.decl->name, b->object.decl->name) == 0;
    if (a->kind == IRON_TYPE_ENUM && a->enu.decl && b->enu.decl && a->enu.decl->name && b->enu.decl->name)
        return strcmp(a->enu.decl->name, b->enu.decl->name) == 0;
    return true;
}

static bool holds_in_place(const Iron_Type *t, const Iron_Type *part, Iron_TypeSeen *seen) {
    if (type_may_be(t, part)) return true;
    /* (A parameter of interface type may be given an object where it is.) */
    if (part->kind == IRON_TYPE_INTERFACE && t->kind == IRON_TYPE_OBJECT && !t->object.elem) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_INTERFACE:
        /* (A small implementor lies in the value, and any object may be one.) */
        return true;
    case IRON_TYPE_NULLABLE:
        return holds_in_place(t->nullable.inner, part, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || holds_in_place(t->tuple.elem_types[i], part, seen)) return true;
        return false;
    case IRON_TYPE_ARRAY:
        return (t->array.size >= 0 || t->array.is_bounded) && holds_in_place(t->array.elem, part, seen);
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) return true;
        if (!ed->has_payloads) return false;
        if (!t->enu.variant_payload_types) return true;
        if (!iron_type_enter(seen, t)) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            if (!ev || (ev->payload_count > 0 && !t->enu.variant_payload_types[j])) return true;
            for (int k = 0; k < ev->payload_count; k++)
                if (holds_in_place(t->enu.variant_payload_types[j][k], part, seen)) return true;
        }
        return false;
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od) return true;
        /* (`Box`, `Map`, a lock: what one holds lies elsewhere.) */
        if (!object_is_plain_decl(od) || t->object.elem || t->object.elem2) return false;
        if (!iron_type_enter(seen, t)) return false;
        for (int i = 0; i < od->field_count; i++)
            if (holds_in_place(field_type(od->fields[i]), part, seen)) return true;
        return false;
    }
    default:
        return false;
    }
}

bool iron_lir_type_holds_in_place(const Iron_Type *t, const Iron_Type *part) {
    Iron_TypeSeen seen;
    iron_seen_init(&seen);
    bool holds = holds_in_place(t, part, &seen);
    iron_seen_free(&seen);
    return holds;
}

/* Whether a value of type `t` is, or owns at any depth, memory the address
 * `ask` is about may lie in: a `Box` whose cell may hold a value of the type
 * in its own bytes (#4368), a growable list or a `shared` object that may
 * hold what `Ptr.of` gave the address of (#4372), and what cannot be told (an
 * interface value, a function value; of a `drop` block the table `map`
 * tells). */
static bool type_owns_cell(IronLIR_Module *module, const Iron_Type *t, const IronLIR_CellAsk *ask,
                           IronLIR_SharedChangeEntry *map) {
    GlueWalk w = glue_walk(module);
    w.in_cell = ask;
    w.drops = map;
    bool owns = !ask || glue_runs_code(&w, t, false);
    iron_seen_free(&w.seen);
    return owns;
}

/* Whether the release of a value of type `t` may wait for a task: the end of
 * a task handle, of a `Pool` and of a `TaskGroup` it is or owns at any depth
 * does, and what cannot be told (an interface value, a function value) may.
 * A `drop` block that waits itself is not looked for. */
static bool type_waits_at_end(IronLIR_Module *module, const Iron_Type *t) {
    GlueWalk w = glue_walk(module);
    w.tasks = true;
    bool waits = glue_runs_code(&w, t, false);
    iron_seen_free(&w.seen);
    return waits;
}

bool iron_lir_only_numbers(IronLIR_Module *module, const Iron_Type *t) {
    if (type_is_scalar(t)) return true;
    if (!t) return false;
    if (t->kind == IRON_TYPE_ARRAY)
        return t->array.size >= 0 && !t->array.is_bounded && iron_lir_only_numbers(module, t->array.elem);
    if (t->kind != IRON_TYPE_OBJECT) return false;
    const Iron_ObjectDecl *od = t->object.decl;
    if (!object_is_plain_decl(od) || t->object.elem || t->object.elem2 || od->field_count == 0) return false;
    if (!module || !module->user_glue_known) return false;
    ptrdiff_t gi = shgeti(module->user_glue, od->name);
    if (gi >= 0 && (module->user_glue[gi].value & (GLUE_DROP | GLUE_COPY))) return false;
    /* (An object holds no value of its own type but through a handle or a
     * list, which end the walk.) */
    for (int i = 0; i < od->field_count; i++)
        if (!iron_lir_only_numbers(module, field_type(od->fields[i]))) return false;
    return true;
}

/* ── Values ──────────────────────────────────────────────────────────────── */

static IronLIR_Instr *value_def(IronLIR_Func *fn, IronLIR_ValueId v) {
    if (v == IRON_LIR_VALUE_INVALID || v >= (IronLIR_ValueId)arrlen(fn->value_table)) return NULL;
    return fn->value_table[v];
}

static Iron_Type *value_type(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_Instr *d = value_def(fn, v);
    if (d) return d->kind == IRON_LIR_ALLOCA ? d->alloca.alloc_type : d->type;
    if (v >= 1 && v <= (IronLIR_ValueId)fn->param_count) return fn->params[v - 1].type;
    return NULL;
}

/* A slot of the function's own: not a global, not the place a `var`
 * parameter refers to, not a variable a closure shares. */
static bool own_slot(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_Instr *d = value_def(fn, v);
    return d && d->kind == IRON_LIR_ALLOCA && !d->alloca.global_name &&
           d->alloca.reference_param == 0 && !d->alloca.is_boxed &&
           !(d->alloca.alloc_type && d->alloca.alloc_type->kind == IRON_TYPE_PTR);
}

/* A slot of a local of the function: the slot of a parameter (flatten_func
 * gives parameter p the slot param_count + p + 1) holds what the caller
 * lent, and only the store that fills it on entry is the function's own. */
static bool own_local_slot(IronLIR_Func *fn, IronLIR_ValueId v) {
    return own_slot(fn, v) && v > (IronLIR_ValueId)(2 * fn->param_count);
}

/* A slot of the function's own that holds a value in place (not a handle
 * to one): a field or an element written through it is the function's. */
static bool own_value_slot(IronLIR_Func *fn, IronLIR_ValueId v) {
    if (!own_local_slot(fn, v)) return false;
    const Iron_Type *t = value_def(fn, v)->alloca.alloc_type;
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind != IRON_TYPE_RC && t->kind != IRON_TYPE_WEAK_RC;
}

/* Whether the block that computes `v` goes on to retain it: every path
 * to a later use of `v` then runs that retain first. */
static bool retained_where_made(IronLIR_Func *fn, IronLIR_ValueId v) {
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        bool made = false;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->id == v) { made = true; continue; }
            if (made && in->kind == IRON_LIR_RC_RETAIN && in->rc_retain.target == v) return true;
        }
        if (made) return false;
    }
    return false;
}

/* A handle this function made, read out of a slot of its own, or retained
 * where it read it (the handle a match arm binds out of its subject): the
 * release gives back a count the function itself took. */
static bool own_handle(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_Instr *d = value_def(fn, v);
    if (!d) return false;
    if (retained_where_made(fn, v)) return true;
    switch ((int)d->kind) {
    case IRON_LIR_RC_ALLOC:
    case IRON_LIR_CALL:
    case IRON_LIR_WEAK_RC_UPGRADE:
    case IRON_LIR_WEAK_RC_DOWNGRADE:
        return true;
    case IRON_LIR_LOAD:
        return own_local_slot(fn, d->load.ptr);
    default:
        return false;
    }
}

static const char *callee_name(IronLIR_Func *fn, IronLIR_Instr *in) {
    if (in->call.func_decl) return in->call.func_decl->name;
    IronLIR_Instr *d = value_def(fn, in->call.func_ptr);
    return d && d->kind == IRON_LIR_FUNC_REF ? d->func_ref.func_name : NULL;
}

static IronLIR_Func *find_func(IronLIR_Module *module, const char *name) {
    return iron_lir_module_find_func(module, name);
}

static bool has_suffix(const char *s, const char *suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && strcmp(s + n - m, suffix) == 0;
}

/* A function of the runtime that changes nothing a program can name. The
 * list is by name and short on purpose: a native may run a function value
 * it was given earlier (a hook, an audio callback), so "implemented by the
 * runtime" alone says nothing.
 *   - printing, `range`, the methods of String (`string_<m>` stubs), the
 *     string helpers of the runtime (`iron_string_<f>`) and the natives of
 *     json and time, given numbers, Booleans, strings and views only: they
 *     have no way to a place of the program;
 *   - the count of a list, a map or a set: one read of a header;
 *   - a lookup in a map or a set with a plain key that gives a number or a
 *     Bool;
 *   - the intrinsics that read the bytes of a string or of a view;
 *   - `min`, `max`, `clamp` and `abs` of numbers (#3409). */
static bool runtime_reads_values(IronLIR_Module *fn_module, IronLIR_Func *fn, IronLIR_Instr *in,
                                 const char *name, IronLIR_Func *cf, bool own_locals) {
    if (!name || in->call.func_decl) return false;
    /* Taking and letting go of the pin of a map (a held operand, a value a
     * getter lends) changes the pin table and no place of the program. */
    if (in->call.arg_count == 1 &&
        (strcmp(name, "__hash.pin") == 0 || strcmp(name, "iron_list_iter_unpin") == 0))
        return true;
    /* The walk of a loop over a map by entry, and its end (#4081). */
    if (in->call.arg_count == 1 &&
        (strcmp(name, "__hash.walk") == 0 || strcmp(name, "iron_table_unwalk") == 0))
        return true;
    /* The keep of the arena a view lies in, and its end (#3157): a count. */
    if (in->call.arg_count == 1 &&
        (strcmp(name, "$arena_keep") == 0 || strcmp(name, "$arena_unkeep") == 0))
        return true;
    if (in->call.arg_count == 1 &&
        ((strncmp(name, "Iron_List_", 10) == 0 &&
          (has_suffix(name, "_len") || has_suffix(name, "_is_empty"))) ||
         strcmp(name, "__hash.len") == 0))
        return true;
    /* `m.get(k)`, `m.has(k)` with a plain key and a number or a Bool for
     * result: the runtime hashes and compares the key itself and copies a
     * plain result. */
    if ((strcmp(name, "__hash.get") == 0 || strcmp(name, "__hash.has") == 0 ||
         strcmp(name, "__hash.is_empty") == 0) &&
        in->call.arg_count >= 1 && type_is_scalar(in->type) && in->type->kind != IRON_TYPE_VOID) {
        Iron_Type *mt = value_type(fn, in->call.args[0]);
        if (mt && mt->kind == IRON_TYPE_RC) mt = mt->rc.inner;
        if (!mt || mt->kind != IRON_TYPE_OBJECT || !type_is_plain_value(mt->object.elem)) return false;
        for (int i = 1; i < in->call.arg_count; i++)
            if (!type_is_plain_value(value_type(fn, in->call.args[i]))) return false;
        return true;
    }
    /* Intrinsics that read bytes through a view or a string, or make a
     * window on them (hir_to_lir.c, lower_intrinsic). */
    if (!cf && (strcmp(name, "iron_string_bytes") == 0 || strcmp(name, "iron_view_slice") == 0 ||
                strcmp(name, "iron_view_as_read") == 0 || strcmp(name, "iron_view_equals") == 0 ||
                strcmp(name, "iron_view_index_of") == 0 || strcmp(name, "iron_view_starts_with") == 0 ||
                strcmp(name, "iron_view_ends_with") == 0 || strcmp(name, "iron_sb_len") == 0 ||
                strncmp(name, "iron_view_load_", 15) == 0 || strncmp(name, "iron_hint_", 10) == 0))
        return true;
    /* The built-in functions on numbers, which keep their own names until
     * the C is written: they are given numbers, give one back and run
     * nothing of the program. */
    if (!cf && (strcmp(name, "min") == 0 || strcmp(name, "max") == 0 ||
                strcmp(name, "clamp") == 0 || strcmp(name, "abs") == 0)) {
        if (!type_is_scalar(in->type)) return false;
        for (int i = 0; i < in->call.arg_count; i++)
            if (!type_is_scalar(value_type(fn, in->call.args[i]))) return false;
        return true;
    }
    /* The range check of a `for` loop over a slice of a list (#2357):
     * three numbers compared. */
    if (!cf && strcmp(name, "iron_view_check_range") == 0) return true;
    /* Arithmetic the runtime does on numbers, lanes and the bytes of a
     * view (hir_to_lir.c, lower_intrinsic). */
    if (!cf && (strncmp(name, "iron_simd_", 10) == 0 || strncmp(name, "iron_t_simd_", 12) == 0 ||
                strncmp(name, "iron_ctz_", 9) == 0 || strncmp(name, "iron_clz_", 9) == 0 ||
                strncmp(name, "iron_add_", 9) == 0 || strncmp(name, "iron_sub_", 9) == 0 ||
                strncmp(name, "iron_mul_", 9) == 0 || strncmp(name, "iron_bswap_", 11) == 0 ||
                strncmp(name, "iron_lowest_bit_", 16) == 0 ||
                strncmp(name, "iron_popcount_", 14) == 0 || strncmp(name, "iron_rotl_", 10) == 0 ||
                strncmp(name, "iron_rotr_", 10) == 0 || strncmp(name, "iron_f64_", 9) == 0 ||
                strncmp(name, "iron_clear_lowest_", 18) == 0 || strncmp(name, "iron_lowest_bit_", 16) == 0 ||
                strncmp(name, "iron_bswap_", 11) == 0 || strncmp(name, "iron_mul_hi_", 12) == 0 ||
                strncmp(name, "iron_mul_lo_", 12) == 0 ||
                /* The built-in functions on numbers (section 9.1). */
                strcmp(name, "min") == 0 || strcmp(name, "max") == 0 ||
                strcmp(name, "clamp") == 0 || strcmp(name, "abs") == 0)) {
        if (in->call.self_by_addr || in->call.args_by_addr) return false;
        for (int i = 0; i < in->call.arg_count; i++) {
            const Iron_Type *at = value_type(fn, in->call.args[i]);
            /* (The indices of a shuffle, the lanes of a vector made from an
             * array: numbers kept in place, which own nothing, #3637.) */
            if (at && at->kind == IRON_TYPE_ARRAY && at->array.size >= 0 && type_is_scalar(at->array.elem)) continue;
            if (!type_is_plain_value(at) && !(at && at->kind == IRON_TYPE_SIMD)) return false;
        }
        return true;
    }
    /* A new empty map or set, and `fill(n, v)`, which copies `v`. */
    if (!cf && strcmp(name, "__hash.create") == 0) return true;
    if (!cf && strcmp(name, "__builtin_fill") == 0 && in->call.arg_count == 2)
        return !type_glue_runs_code(fn_module, value_type(fn, in->call.args[1]), true);
    /* The natives of json.iron and time.iron (iron_json.c, iron_time.c)
     * keep no function value: borrow_operands_memcheck.sh reads the two
     * files for one. */
    bool known = strcmp(name, "println") == 0 || strcmp(name, "print") == 0 ||
                 (!cf && strcmp(name, "range") == 0) ||
                 (!cf && strncmp(name, "iron_string_", 12) == 0) ||
                 (cf && cf->is_runtime_stub &&
                  (strncmp(name, "string_", 7) == 0 || strncmp(name, "jsonnative_", 11) == 0 ||
                   strncmp(name, "time_", 5) == 0));
    if (!known) return false;
    if (in->call.self_by_addr || in->call.self_through_handle) return false;
    for (int i = 0; i < in->call.arg_count; i++) {
        /* What a native changes it is given by address (a `var`
         * parameter): a local of this function is this function's. */
        if (in->call.args_by_addr && in->call.args_by_addr[i]) {
            if (!own_locals || !own_local_slot(fn, in->call.args[i])) return false;
            continue;
        }
        /* A handle to an object that owns nothing (the storage of a
         * native): nothing reached through it can be freed. */
        Iron_Type *at = value_type(fn, in->call.args[i]);
        if (at && at->kind == IRON_TYPE_NULLABLE) at = at->nullable.inner;
        if (at && at->kind == IRON_TYPE_RC && !type_may_own(at->rc.inner)) continue;
        if (!type_is_plain_value(value_type(fn, in->call.args[i]))) return false;
    }
    return true;
}

/* ── Instructions ────────────────────────────────────────────────────────── */

/* What a table counts as a change: the release of memory a place owns
 * (#2007), any write (#2319), or a write that may leave an optional place
 * null as well (#2336), or a write that may reach the bytes of an
 * implementor of an interface (#2490), or the release of memory a view may
 * be of (#2963: as the first, but a write through a view of values that own
 * nothing, taking a view and looking a number up in one are none, and a
 * write that may leave a bounded vector shorter is one, #3167). */
enum { CHANGE_OWNED = 0, CHANGE_WRITES = 1, CHANGE_OPTIONALS = 2, CHANGE_SHARED_BYTES = 3,
       /* (the same question asked of a callee for the table: a store
        * through one of its own `var` parameters is the caller's to
        * answer, by what it gave) */
       CHANGE_SHARED_BYTES_CALLEE = 4,
       CHANGE_IMPLEMENTOR = 5,
       CHANGE_VIEWED = 6,
       /* the release or the move of a value that is or owns a part a guard
        * answers for (type_holds_part, #3478) */
       CHANGE_PARTS = 7,
       /* what CHANGE_VIEWED counts, and only where it may release, replace
        * or move memory a view of bytes reads (type_owns_bytes, #3508) */
       CHANGE_BYTES = 8,
       /* the release, the replacement or the growth of a growable list of
        * the objects `rows_asked`, or of what owns one (type_owns_rows,
        * #3648) */
       CHANGE_ROWS = 9,
       /* the release of memory the address `cell_asked` is about may lie
        * in, or of what owns some (type_owns_cell, #4368), and an operation
        * of such a list that may move its buffer or give up elements (#4372).
        * A store alone releases nothing: the end of the value that was there
        * is an instruction of its own */
       CHANGE_CELLS = 10 };

/* The objects CHANGE_ROWS asks about and its table, for as long as that is made. */
static const Iron_ObjectDecl *rows_asked = NULL;
static IronLIR_SharedChangeEntry *rows_table = NULL;
static const IronLIR_CellAsk *cell_asked = NULL;      /* the same for CHANGE_CELLS */
static IronLIR_SharedChangeEntry *cell_table = NULL;

/* Whether the question `what` is about the type of what a place holds. */
static bool asks_type(int what) { return what == CHANGE_PARTS || what == CHANGE_BYTES || what == CHANGE_ROWS || what == CHANGE_CELLS; }

/* The type `t` as the question `what` asks about it. */
static bool type_matters(IronLIR_Module *module, const Iron_Type *t, int what) {
    return what == CHANGE_PARTS ? type_holds_part(module, t)
         : what == CHANGE_BYTES ? type_owns_bytes(module, t)
         : what == CHANGE_ROWS ? type_owns_rows(module, t, rows_asked, rows_table)
         : what == CHANGE_CELLS ? type_owns_cell(module, t, cell_asked, cell_table) : true;
}

/* A native of net.iron given values only: numbers, strings, and objects made of
 * them, which own no such list. It asks the system something and gives a new value
 * back. iron_net.c is given no function value and keeps none, so none of its
 * functions runs code of the program; rows_pin.py reads the file for one. */
static bool net_native_of_values(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                 const char *name, const IronLIR_Func *cf) {
    static const char *const objects[] = { "net_", "tcpsocket_", "tcplistener_", "udpsocket_",
                                           "ipv4addr_", "ipv6addr_", "netpollernative_" };
    if (!cf || !cf->is_runtime_stub || in->call.func_decl || in->call.self_by_addr || in->call.self_through_handle)
        return false;
    bool known = false;
    for (size_t i = 0; i < sizeof objects / sizeof objects[0] && !known; i++)
        known = strncmp(name, objects[i], strlen(objects[i])) == 0;
    for (int i = 0; i < in->call.arg_count && known; i++) {
        const Iron_Type *t = value_type(fn, in->call.args[i]);
        known = t && t->kind != IRON_TYPE_PTR && t->kind != IRON_TYPE_RC && t->kind != IRON_TYPE_WEAK_RC &&
                !(in->call.args_by_addr && in->call.args_by_addr[i]) && !type_owns_rows(module, t, rows_asked, rows_table);
    }
    return known;
}

/* An operation of iron_threads.c on the cell of an AtomicInt or AtomicBool,
 * whose address it is given as a number: one access, and nothing after it. */
static bool atomic_operation(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in) {
    const char *name = in->kind == IRON_LIR_CALL && !in->call.func_decl ? callee_name(fn, in) : NULL;
    static const char *const known[] = { "atomicnative_load", "atomicnative_store", "atomicnative_add",
                                         "atomicnative_swap", "atomicnative_cas" };
    for (size_t i = 0; name && i < sizeof known / sizeof known[0]; i++)
        if (strcmp(name, known[i]) == 0) {
            IronLIR_Func *cf = find_func(module, name);
            return cf && cf->is_runtime_stub;
        }
    return false;
}

/* The slot of an incoming `var` parameter of `fn`. */
static bool var_param_slot(IronLIR_Func *fn, IronLIR_ValueId target) {
    IronLIR_Instr *d = value_def(fn, target);
    if (!d || d->kind != IRON_LIR_ALLOCA || d->alloca.is_boxed) return false;
    IronLIR_ValueId p = d->alloca.reference_param;
    return p >= 1 && p <= (IronLIR_ValueId)fn->param_count && fn->param_is_var && fn->param_is_var[p - 1];
}

/* The bytes of a variable itself: a global, or a local that is not a
 * reference, written whole, or a field of one that is an object held in
 * place. They lie in static memory or on the stack, never in the elements
 * of a list or in the cell of a `Box` (#2876). */
static bool variable_bytes(IronLIR_Func *fn, IronLIR_ValueId target, bool part) {
    IronLIR_Instr *d = value_def(fn, target);
    if (!d || d->kind != IRON_LIR_ALLOCA || d->alloca.reference_param != 0 || d->alloca.is_boxed)
        return false;
    const Iron_Type *t = d->alloca.alloc_type;
    if (!t || t->kind == IRON_TYPE_PTR) return false;
    return !part || t->kind == IRON_TYPE_OBJECT;
}

/* ── The bytes of an implementor (#2490) ─────────────────────────────────── */

/* Adds the objects a value of type `t` holds in its own bytes. */
static void note_implementor_part(IronLIR_Module *module, const Iron_Type *t) {
    if (!t) return;
    switch ((int)t->kind) {
    case IRON_TYPE_NULLABLE:
        note_implementor_part(module, t->nullable.inner);
        return;
    case IRON_TYPE_ARRAY:
        if (t->array.is_bounded || t->array.size >= 0)
            note_implementor_part(module, t->array.elem);
        return;
    case IRON_TYPE_TUPLE:
        for (int i = 0; t->tuple.elem_types && i < t->tuple.elem_count; i++)
            note_implementor_part(module, t->tuple.elem_types[i]);
        return;
    case IRON_TYPE_ENUM:
        for (int v = 0; t->enu.decl && t->enu.variant_payload_types && v < t->enu.decl->variant_count; v++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
            for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++) {
                /* (a payload in a cell is not in the bytes) */
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[v] && t->enu.payload_is_boxed[v][k])
                    continue;
                note_implementor_part(module, t->enu.variant_payload_types[v][k]);
            }
        }
        return;
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od || hmgeti(module->implementor_parts, (const void *)od) >= 0) return;
        hmput(module->implementor_parts, (const void *)od, true);
        for (int i = 0; i < od->field_count; i++)
            note_implementor_part(module, field_type(od->fields[i]));
        return;
    }
    default:
        return;
    }
}

/* Whether an object of `od` may be, or lie in the bytes of, an implementor
 * of an interface. The objects are those the module declares; one it does
 * not (an instance of a generic object, the base of another) may. */
static bool lies_in_implementor(IronLIR_Module *module, const Iron_ObjectDecl *od) {
    if (!od || !object_is_plain_decl(od)) return true;
    if (!module->implementor_parts_known) {
        module->implementor_parts_known = true;
        for (int i = 0; i < module->type_decl_count; i++) {
            const Iron_Type *t = module->type_decls[i] ? module->type_decls[i]->type : NULL;
            if (!t || t->kind != IRON_TYPE_OBJECT || !t->object.decl) continue;
            const Iron_ObjectDecl *d = t->object.decl;
            if (d->implements_count > 0 || !object_is_plain_decl(d)) note_implementor_part(module, t);
            else if (hmgeti(module->declared_objects, (const void *)d) < 0)
                hmput(module->declared_objects, (const void *)d, true);
        }
    }
    return hmgeti(module->implementor_parts, (const void *)od) >= 0 ||
           hmgeti(module->declared_objects, (const void *)od) < 0;
}

/* Whether a write to the place `target` (a part of it, with `part`) may
 * reach the bytes of an implementor. A global, a variable a closure shares
 * and an element of a list of anything but interface values lie outside
 * every one; what is written through an address says only its type. */
static bool write_reaches_implementor(IronLIR_Module *module, IronLIR_Func *fn,
                                      IronLIR_ValueId target, bool part) {
    IronLIR_Instr *d = value_def(fn, target);
    bool slot = d && d->kind == IRON_LIR_ALLOCA && d->alloca.reference_param == 0 &&
                !(d->alloca.alloc_type && d->alloca.alloc_type->kind == IRON_TYPE_PTR);
    if (slot && !part && (d->alloca.global_name || d->alloca.is_boxed)) return false;
    const Iron_Type *t = value_type(fn, target);
    while (t) {
        if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else break;
    }
    if (!t) return true;
    if (t->kind == IRON_TYPE_OBJECT) return lies_in_implementor(module, t->object.decl);
    if (part && t->kind == IRON_TYPE_ARRAY && !t->array.is_bounded && t->array.size < 0) return false;
    return !(slot && part && d->alloca.global_name);
}

/* Storing `value` where `target` says: a change of a place of somebody
 * else when the slot is not this function's and the value owns memory. */
static bool store_changes(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_ValueId target,
                          IronLIR_ValueId value, bool own_locals, bool part, int what) {
    if (own_locals && (part ? own_value_slot(fn, target) : own_slot(fn, target))) return false;
    /* Asked whether anything is written at all (#2319): a number is. */
    /* (CHANGE_PARTS, CHANGE_ROWS: the place holds what is asked about,
     * place_matters.) */
    if (what == CHANGE_WRITES || what == CHANGE_PARTS || what == CHANGE_ROWS || what == CHANGE_CELLS) return true;
    /* Asked whether memory a lent value shares may be written (#2876): a
     * number stored in a variable is not, anything else that is written
     * is. */
    if (what == CHANGE_SHARED_BYTES_CALLEE && var_param_slot(fn, target)) {
        /* The place the caller named, written whole, or a field of it
         * where it is an object held in place. */
        const Iron_Type *pt = value_def(fn, target)->alloca.alloc_type;
        if (pt && pt->kind == IRON_TYPE_PTR) pt = pt->ptr.pointee;
        if (!part || (pt && pt->kind == IRON_TYPE_OBJECT)) what = CHANGE_OWNED;
    }
    if ((what == CHANGE_SHARED_BYTES || what == CHANGE_SHARED_BYTES_CALLEE) &&
        !variable_bytes(fn, target, part))
        return true;
    /* A number written into an implementor is seen by who reads it where it
     * lies and not by who reads a copy of its bytes (#2490). */
    if (what == CHANGE_IMPLEMENTOR && write_reaches_implementor(module, fn, target, part)) return true;
    /* A null written over a value that owns memory ends that value: the
     * type of the constant does not say what was there. */
    Iron_Type *vt = value_type(fn, value);
    if (vt && vt->kind == IRON_TYPE_NULL) return true;
    /* A value that is or holds an optional may leave a place null that
     * held a value, whether or not it owns memory (#2336). */
    if (what == CHANGE_OPTIONALS && iron_type_stores_optional(vt)) return true;
    /* A bounded vector may be shorter than the one that was there, which
     * ends a view of it whatever its elements are (#3167). */
    if (what == CHANGE_VIEWED && iron_type_stores_bounded(vt)) return true;
    return type_may_own(vt);
}

/* Whether a call gives a `var` parameter a place that is not the bytes
 * of a variable of the caller (or, for the table, not a `var` parameter
 * of the caller handed on): an element, a field reached through a
 * pointer, what a captured variable names. */
static bool call_hands_shared_place(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                    bool hand_on) {
    const char *name = callee_name(fn, in);
    IronLIR_Func *cf = name ? find_func(module, name) : NULL;
    for (int i = 0; i < in->call.arg_count; i++) {
        bool by_addr = (in->call.args_by_addr && in->call.args_by_addr[i]) ||
                       (cf && cf->param_is_var && i < cf->param_count && cf->param_is_var[i]);
        if (!by_addr) continue;
        if (variable_bytes(fn, in->call.args[i], false)) continue;
        if (hand_on && var_param_slot(fn, in->call.args[i])) continue;
        return true;
    }
    return false;
}

bool iron_lir_call_hands_shared_place(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in) {
    return call_hands_shared_place(module, fn, in, false);
}

/* `v.push(x)` on a bounded vector of values that own nothing, which the
 * runtime carries out in place. */
static bool bounded_push_of_plain(IronLIR_Func *fn, IronLIR_Instr *in, const char *name, IronLIR_Func *cf) {
    if (in->call.func_decl || in->call.arg_count != 2 || (cf && !cf->is_extern && cf->block_count > 0) ||
        strncmp(name, "Iron_List_", 10) != 0 || !has_suffix(name, "_push"))
        return false;
    const Iron_Type *t = value_type(fn, in->call.args[0]);
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    return t && t->kind == IRON_TYPE_ARRAY && t->array.is_bounded && type_is_scalar(t->array.elem) &&
           type_is_scalar(value_type(fn, in->call.args[1]));
}

/* Whether what the store `in` replaces may be or own what the question `what`
 * is about (type_matters). The type of the place says it, not that of the value:
 * a null, or an implementor stored where an interface value lies, says nothing
 * about what was there. A place whose type is not found may hold one. */
static bool place_matters(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in, int what) {
    const Iron_Type *t = value_type(fn, in->kind == IRON_LIR_STORE       ? in->store.ptr
                                        : in->kind == IRON_LIR_PTR_STORE ? in->ptr_store.fp
                                        : in->kind == IRON_LIR_SET_FIELD ? in->field.object
                                                                         : in->index.array);
    if (in->kind == IRON_LIR_PTR_STORE && (!t || t->kind != IRON_TYPE_PTR)) return true;
    if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
    if (in->kind == IRON_LIR_SET_INDEX)
        return !t || (t->kind == IRON_TYPE_VIEW    ? type_matters(module, t->view.elem, what)
                      : t->kind == IRON_TYPE_ARRAY ? type_matters(module, t->array.elem, what)
                                                   : true);
    if (in->kind == IRON_LIR_SET_FIELD) {
        if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
        const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
        if (!od || t->object.elem || t->object.elem2 || !in->field.field) return true;
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Field *f = (const Iron_Field *)od->fields[i];
            if (f && f->name && strcmp(f->name, in->field.field) == 0)
                return type_matters(module, field_type(od->fields[i]), what);
        }
        return true;
    }
    return type_matters(module, t, what);
}

static bool instr_changes(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                          IronLIR_SharedChangeEntry *map, bool own_locals, int what) {
    if (what == CHANGE_CELLS && (in->kind == IRON_LIR_STORE || in->kind == IRON_LIR_SET_FIELD)) return false;
    if (asks_type(what) &&
        (in->kind == IRON_LIR_STORE || in->kind == IRON_LIR_PTR_STORE ||
         in->kind == IRON_LIR_SET_FIELD || in->kind == IRON_LIR_SET_INDEX) &&
        !place_matters(module, fn, in, what))
        return false;
    switch (in->kind) {
    case IRON_LIR_STORE:
        return store_changes(module, fn, in->store.ptr, in->store.value, own_locals, false, what);
    case IRON_LIR_SET_FIELD:
        /* An `init` writes the fields of the object it is making, which
         * nothing else has yet. Where the field held a value already, the
         * end of it is an instruction of its own (hir_to_lir.c,
         * scan_init_stores). */
        if (own_locals && fn->is_init && fn->param_count >= 1 && in->field.object == 1)
            return false;
        return store_changes(module, fn, in->field.object, in->field.value, own_locals, true, what);
    case IRON_LIR_SET_INDEX: {
        /* An element of a list of interface values is appended to the
         * array of the new value's implementor, which may grow (#1562). */
        Iron_Type *at = value_type(fn, in->index.array);
        if (at && at->kind == IRON_TYPE_PTR) at = at->ptr.pointee;
        if ((what == CHANGE_VIEWED || what == CHANGE_BYTES) && at && at->kind == IRON_TYPE_VIEW && !type_may_own(at->view.elem) &&
            !iron_type_stores_bounded(at->view.elem))
            return false;
        if (!at || at->kind != IRON_TYPE_ARRAY ||
            (at->array.elem && at->array.elem->kind == IRON_TYPE_INTERFACE))
            return true;
        return store_changes(module, fn, in->index.array, in->index.value, own_locals, true, what);
    }
    case IRON_LIR_PTR_STORE:
        if (what == CHANGE_OPTIONALS && iron_type_stores_optional(value_type(fn, in->ptr_store.value)))
            return true;
        if (what == CHANGE_IMPLEMENTOR && write_reaches_implementor(module, fn, in->ptr_store.fp, false))
            return true;
        return what == CHANGE_WRITES || what == CHANGE_PARTS || what == CHANGE_ROWS || what == CHANGE_CELLS || what == CHANGE_SHARED_BYTES ||
               what == CHANGE_SHARED_BYTES_CALLEE ||
               (what == CHANGE_VIEWED && iron_type_stores_bounded(value_type(fn, in->ptr_store.value))) ||
               type_may_own(value_type(fn, in->ptr_store.value));

    case IRON_LIR_RC_RELEASE: {
        /* The end of the keep of a handle a view operand was read through
         * (#2982) gives back the count its start took. It ends the object
         * only when something between the two let go of the place the
         * handle was read out of, and that is what changes a place. */
        if (in->view_handle != 0) return false;
        Iron_Type *t = value_type(fn, in->rc_release.target);
        if (what == CHANGE_PARTS || what == CHANGE_ROWS || what == CHANGE_CELLS) return type_matters(module, t, what);
        if (what == CHANGE_BYTES && !type_owns_bytes(module, t)) return false;
        if (!own_locals || !own_handle(fn, in->rc_release.target)) return true;
        return type_glue_runs_code(module, t, false);
    }
    case IRON_LIR_WEAK_RC_RELEASE:
        if (what == CHANGE_BYTES && !type_owns_bytes(module, value_type(fn, in->weak_rc_release.target)))
            return false;
        if (what == CHANGE_CELLS) return false;     /* (runs no drop) */
        return !own_locals || !own_handle(fn, in->weak_rc_release.target);

    case IRON_LIR_FREE:
    case IRON_LIR_ARENA_POP:
    case IRON_LIR_SPAWN:
    case IRON_LIR_PARALLEL_FOR:
    case IRON_LIR_AWAIT:
        return true;

    case IRON_LIR_INTERP_STRING:
        /* A part that is not a plain value is turned into text by code of
         * its type. */
        for (int i = 0; i < in->interp_string.part_count; i++)
            if (!type_is_plain_value(value_type(fn, in->interp_string.parts[i]))) return true;
        return false;

    case IRON_LIR_SLICE:
        /* A slice copies the elements it takes. */
        return type_glue_runs_code(module, in->type, true);

    case IRON_LIR_CALL: {
        const char *name = callee_name(fn, in);
        if (!name) return true;                                   /* a function value */
        if (name[0] == '$') {
            if (in->call.func_decl) return true;
            if (strcmp(name, "$iter_pin") == 0 || strcmp(name, "$iter_unpin") == 0 ||
                strcmp(name, "$hold_pin") == 0 || strcmp(name, "$hold_unpin") == 0 ||
                strcmp(name, "$hold_elem") == 0 || strcmp(name, "$hold_elem_end") == 0 ||
                strcmp(name, "$cell_new") == 0 || strncmp(name, "$cell_watch", 11) == 0 || strncmp(name, "$is:", 4) == 0)
                return false;
            /* Keeping what a lent value owns, and letting it go (#2027).
             * The end releases exactly what the start retained: a part is
             * freed there only when the place the value was read from let
             * its own count go while the keep lasted, and that release is
             * an instruction of this function or of what it calls, and is
             * the change. The keep adds none. */
            if (strcmp(name, "$lent_pin") == 0 || strcmp(name, "$lent_unpin") == 0 ||
                strcmp(name, "$lent_pin_round") == 0 || strcmp(name, "$lent_unpin_round") == 0 ||
                strcmp(name, "$loop_pin") == 0 || strcmp(name, "$loop_unpin_at") == 0 ||
                strcmp(name, "$loop_unpin_rest") == 0)
                return false;
            /* The positions a loop over an unordered list visits (#2286):
             * a list of the loop's own, made from the order of the list. */
            if (strcmp(name, "$group_order") == 0) return false;
            /* The guard on the bytes a lent value lies in, and its end
             * (#2390): nothing is taken, released or written. */
            if (strcmp(name, "$lent_guard") == 0 || strcmp(name, "$lent_unguard") == 0 ||
                strncmp(name, "$lent_changed", 13) == 0)
                return false;
            /* A handed-over value's lists are trimmed to their elements
             * (#2315): no count moves and nothing the program wrote runs. */
            if (strcmp(name, "$adopt") == 0)
                return (what == CHANGE_ROWS || what == CHANGE_CELLS) &&
                       (in->call.arg_count != 1 || type_matters(module, value_type(fn, in->call.args[0]), what));
            /* Holding a place and ending the hold (#1994, #2023). The end
             * releases a value only when it was parked, and a value is
             * parked by a release at the held place while the hold lasts:
             * that release is an instruction of this function or of what
             * it calls, and is the change. The hold adds none. */
            if (strcmp(name, "$match_hold") == 0 || strcmp(name, "$match_unhold") == 0 ||
                strcmp(name, "$parts_hold") == 0 || strcmp(name, "$parts_unhold") == 0)
                return false;
            /* The same for the hold a round of a `for` loop has on its
             * element (#2218). */
            if (strcmp(name, "$round_hold") == 0 || strcmp(name, "$round_unhold") == 0)
                return false;
            /* The guard a round has on its element, and its end (#2382):
             * a note of an address, taken back. */
            if (strcmp(name, "$round_guard") == 0 || strcmp(name, "$round_unguard") == 0)
                return false;
            /* The keep of what a view of a part of a `for` variable points
             * into, and its end (#2505): a count and a pin, given back. A
             * String is freed at the end only when the element let its own
             * count go while the keep lasted, and that release is an
             * instruction of this function or of what it calls. */
            if (strcmp(name, "$view_keep") == 0 || strcmp(name, "$view_unkeep") == 0 ||
                strcmp(name, "$view_pin") == 0 || strcmp(name, "$view_unpin") == 0)
                return false;
            /* As for `$round_guard`, for the guard of a loop over an
             * array of fixed size or a bounded vector (#2398). */
            if (strncmp(name, "$loop_guard", 11) == 0 || strcmp(name, "$loop_unguard") == 0)
                return false;
            /* The keep of the arena a view operand lies in, and its end
             * (#3157): a count of the memory, no place of the program. */
            if (strcmp(name, "$arena_keep") == 0 || strcmp(name, "$arena_unkeep") == 0)
                return false;
            /* A view that holds nothing, and its end (prune_match_views). */
            if (strcmp(name, "$match_alias") == 0 || strcmp(name, "$match_unalias") == 0)
                return false;
            bool drop = strcmp(name, "$drop") == 0;
            if ((!drop && strcmp(name, "$copy") != 0) || in->call.arg_count != 1) return true;
            IronLIR_ValueId slot = in->call.args[0];
            Iron_Type *t = value_type(fn, slot);
            if (drop && (what == CHANGE_ROWS || what == CHANGE_CELLS)) return type_matters(module, t, what);
            if (type_glue_runs_code(module, t, !drop)) return true;
            if (!drop) return false;       /* a copy without a block retains what the slot holds */
            if (!own_local_slot(fn, slot)) return type_matters(module, t, what);
            if (own_locals) return false;
            if (asks_type(what)) return type_matters(module, t, what);
            return !(t && (t->kind == IRON_TYPE_STRING ||
                           (t->kind == IRON_TYPE_NULLABLE && t->nullable.inner &&
                            t->nullable.inner->kind == IRON_TYPE_STRING)));
        }
        IronLIR_Func *cf = find_func(module, name);
        /* The functions of a `Box` (emit_ensure_box): only the end of one
         * releases its cell. */
        if (what == CHANGE_CELLS && !cf && strncmp(name, "Iron_Box_", 9) == 0) {
            if (!has_suffix(name, "_free") || in->call.arg_count != 1) return !has_suffix(name, "_new") &&
                !has_suffix(name, "_unwrap") && !has_suffix(name, "_is_null") && !has_suffix(name, "_null_val");
            const Iron_Type *bt = value_type(fn, in->call.args[0]);
            return type_matters(module, bt && bt->kind == IRON_TYPE_PTR ? bt->ptr.pointee : bt, what);
        }
        /* A method of a list whose elements and arguments hold nothing of the
         * kind writes that list and runs nothing. */
        if (asks_type(what) && iron_lir_list_call_runs_no_code(module, fn, in)) {
            bool part = false;
            for (int i = 0; i < in->call.arg_count && !part; i++) {
                const Iron_Type *at = value_type(fn, in->call.args[i]);
                if (at && at->kind == IRON_TYPE_PTR) at = at->ptr.pointee;
                part = type_matters(module, at, what);
            }
            if (!part) return false;
        }
        /* A view of a list or a bounded vector is its address and its
         * length: taking one releases nothing. A write through it is an
         * instruction of its own, or a call that is asked about here. */
        if ((what == CHANGE_VIEWED || what == CHANGE_OWNED || asks_type(what)) && !cf &&
            (strcmp(name, "iron_t_list_view") == 0 || strcmp(name, "iron_t_bvec_view") == 0))
            return false;
        if ((what == CHANGE_VIEWED || asks_type(what)) && !cf &&
            strcmp(name, "iron_t_view_index_of") == 0)
            return false;
        /* An operation on an atomic number writes that number. Taking a lock
         * and reading what is behind it release and replace nothing: the
         * read is a copy, which may only run a `copy` block. */
        if (what == CHANGE_BYTES &&
            (atomic_operation(module, fn, in) ||
             (!cf && strncmp(name, "Iron_MutexGuard_", 16) == 0 &&
              (has_suffix(name, "_lock") ||
               (has_suffix(name, "_get") && !type_glue_runs_code(module, in->type, true))))))
            return false;
        if (what == CHANGE_ROWS &&
            (atomic_operation(module, fn, in) || net_native_of_values(module, fn, in, name, cf)))
            return false;
        /* A number appended to a bounded vector is written after the last
         * element: nothing moves and nothing is released. */
        if ((what == CHANGE_OWNED || what == CHANGE_PARTS || what == CHANGE_ROWS || what == CHANGE_CELLS) && bounded_push_of_plain(fn, in, name, cf)) return false;
        if (!cf || cf->is_extern || cf->block_count == 0)
            return !runtime_reads_values(module, fn, in, name, cf, own_locals);
        if (iron_lir_shared_change_lookup(map, name)) return true;
        /* A callee that writes shared bytes only through its `var`
         * parameters writes what it was given (#2876). */
        if (what == CHANGE_SHARED_BYTES || what == CHANGE_SHARED_BYTES_CALLEE)
            return call_hands_shared_place(module, fn, in, what == CHANGE_SHARED_BYTES_CALLEE);
        return false;
    }

    /* Reads, arithmetic, control flow, and what builds a new value. */
    case IRON_LIR_CONST_INT:
    case IRON_LIR_CONST_FLOAT:
    case IRON_LIR_CONST_BOOL:
    case IRON_LIR_CONST_STRING:
    case IRON_LIR_CONST_NULL:
    case IRON_LIR_ADD:
    case IRON_LIR_SUB:
    case IRON_LIR_MUL:
    case IRON_LIR_DIV:
    case IRON_LIR_MOD:
    case IRON_LIR_EQ:
    case IRON_LIR_NEQ:
    case IRON_LIR_LT:
    case IRON_LIR_LTE:
    case IRON_LIR_GT:
    case IRON_LIR_GTE:
    case IRON_LIR_AND:
    case IRON_LIR_OR:
    case IRON_LIR_SHL:
    case IRON_LIR_SHR:
    case IRON_LIR_BAND:
    case IRON_LIR_BOR:
    case IRON_LIR_BXOR:
    case IRON_LIR_NEG:
    case IRON_LIR_NOT:
    case IRON_LIR_BNOT:
    case IRON_LIR_ALLOCA:
    case IRON_LIR_LOAD:
    case IRON_LIR_GET_FIELD:
    case IRON_LIR_GET_INDEX:
    case IRON_LIR_JUMP:
    case IRON_LIR_BRANCH:
    case IRON_LIR_SWITCH:
    case IRON_LIR_RETURN:
    case IRON_LIR_CAST:
    case IRON_LIR_CONSTRUCT:
    case IRON_LIR_ARRAY_LIT:
    case IRON_LIR_IS_NULL:
    case IRON_LIR_IS_NOT_NULL:
    case IRON_LIR_HEAP_ALLOC:
    case IRON_LIR_RC_ALLOC:
    case IRON_LIR_ARENA_ALLOC:
    case IRON_LIR_ARENA_PUSH:
    case IRON_LIR_SCOPE_ENTER:
    case IRON_LIR_SCOPE_LEAVE:
    case IRON_LIR_RC_RETAIN:
    case IRON_LIR_WEAK_RC_RETAIN:
    case IRON_LIR_WEAK_RC_DOWNGRADE:
    case IRON_LIR_WEAK_RC_UPGRADE:
    case IRON_LIR_MAKE_CLOSURE:
    case IRON_LIR_FUNC_REF:
    case IRON_LIR_PHI:
    case IRON_LIR_POISON:
    case IRON_LIR_ADDR_OF:
    case IRON_LIR_PTR_LOAD:
    case IRON_LIR_PTR_OFFSET:
    case IRON_LIR_PTR_DIFF:
    case IRON_LIR_GENCHECK:
    case IRON_LIR_INSTR_COUNT:
        return false;
    }
    return true;
}

bool iron_lir_instr_changes_shared(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                   IronLIR_SharedChangeEntry *map, bool own_locals) {
    return instr_changes(module, fn, in, map, own_locals, CHANGE_OWNED);
}

bool iron_lir_instr_writes_shared(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                  IronLIR_SharedChangeEntry *map, bool own_locals) {
    return instr_changes(module, fn, in, map, own_locals, CHANGE_WRITES);
}

bool iron_lir_instr_writes_shared_bytes(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                        IronLIR_SharedChangeEntry *map, bool own_locals) {
    return instr_changes(module, fn, in, map, own_locals, CHANGE_SHARED_BYTES);
}

bool iron_lir_instr_writes_implementor(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                       IronLIR_SharedChangeEntry *map) {
    return instr_changes(module, fn, in, map, true, CHANGE_IMPLEMENTOR);
}

bool iron_lir_instr_changes_viewed(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                   IronLIR_SharedChangeEntry *map, bool own_locals) {
    return instr_changes(module, fn, in, map, own_locals, CHANGE_VIEWED);
}

bool iron_lir_instr_releases_part(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                  IronLIR_SharedChangeEntry *map) {
    return instr_changes(module, fn, in, map, false, CHANGE_PARTS);
}

bool iron_lir_instr_changes_bytes(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                  IronLIR_SharedChangeEntry *map) {
    /* The end of a value the function holds itself counts: it may have come
     * out of the place the view is of. */
    const char *name = in->kind == IRON_LIR_CALL ? callee_name(fn, in) : NULL;
    bool end = in->kind == IRON_LIR_RC_RELEASE || in->kind == IRON_LIR_WEAK_RC_RELEASE ||
               (name && strcmp(name, "$drop") == 0);
    return instr_changes(module, fn, in, map, !end, CHANGE_BYTES);
}

/* ── The table ───────────────────────────────────────────────────────────── */

bool iron_lir_shared_change_lookup(IronLIR_SharedChangeEntry *map, const char *name) {
    if (!map || !name) return true;
    IronLIR_SharedChangeEntry *e = shgetp_null(map, name);
    return e ? e->value : true;
}

bool iron_lir_list_call_runs_no_code(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in) {
    if (!module || !fn || !in || in->kind != IRON_LIR_CALL || in->call.func_decl ||
        in->call.arg_count < 1)
        return false;
    const char *name = callee_name(fn, in);
    if (!name || strncmp(name, "Iron_List_", 10) != 0) return false;
    IronLIR_Func *cf = find_func(module, name);
    if (cf && !cf->is_extern && cf->block_count > 0) return false;
    Iron_Type *lt = value_type(fn, in->call.args[0]);
    if (lt && lt->kind == IRON_TYPE_PTR) lt = lt->ptr.pointee;
    if (!lt || lt->kind != IRON_TYPE_ARRAY || lt->array.size >= 0 || lt->array.is_bounded) return false;
    for (int i = 0; i < in->call.arg_count; i++) {
        const Iron_Type *t = i == 0 ? lt : value_type(fn, in->call.args[i]);
        if (!t || type_glue_runs_code(module, t, false) || type_glue_runs_code(module, t, true))
            return false;
    }
    return true;
}

void iron_lir_shared_change_free(IronLIR_SharedChangeEntry *map) {
    if (map) shfree(map);
}

static IronLIR_SharedChangeEntry *shared_compute(IronLIR_Module *module, int what);

IronLIR_SharedChangeEntry *iron_lir_shared_change_compute(IronLIR_Module *module) {
    return shared_compute(module, CHANGE_OWNED);
}

IronLIR_SharedChangeEntry *iron_lir_shared_write_compute(IronLIR_Module *module) {
    return shared_compute(module, CHANGE_WRITES);
}

IronLIR_SharedChangeEntry *iron_lir_shared_bytes_compute(IronLIR_Module *module) {
    return shared_compute(module, CHANGE_SHARED_BYTES_CALLEE);
}

IronLIR_SharedChangeEntry *iron_lir_null_change_compute(IronLIR_Module *module) {
    return shared_compute(module, CHANGE_OPTIONALS);
}

IronLIR_SharedChangeEntry *iron_lir_viewed_change_compute(IronLIR_Module *module) {
    return shared_compute(module, CHANGE_VIEWED);
}

IronLIR_SharedChangeEntry *iron_lir_part_release_compute(IronLIR_Module *module) {
    return shared_compute(module, CHANGE_PARTS);
}

IronLIR_SharedChangeEntry *iron_lir_bytes_change_compute(IronLIR_Module *module) {
    return shared_compute(module, CHANGE_BYTES);
}

IronLIR_SharedChangeEntry *iron_lir_rows_change_compute(IronLIR_Module *module, const Iron_ObjectDecl *rows) {
    rows_asked = rows;
    IronLIR_SharedChangeEntry *map = shared_compute(module, CHANGE_ROWS);
    rows_asked = NULL;
    rows_table = NULL;
    return map;
}

IronLIR_SharedChangeEntry *iron_lir_cells_change_compute(IronLIR_Module *module, const IronLIR_CellAsk *ask) {
    cell_asked = ask;
    IronLIR_SharedChangeEntry *map = shared_compute(module, CHANGE_CELLS);
    cell_asked = NULL;
    cell_table = NULL;
    return map;
}

bool iron_lir_instr_releases_cell(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                                  const IronLIR_CellAsk *ask, IronLIR_SharedChangeEntry *map) {
    cell_asked = ask;
    cell_table = map;
    bool releases = instr_changes(module, fn, in, map, false, CHANGE_CELLS);
    cell_asked = NULL;
    cell_table = NULL;
    return releases;
}

IronLIR_SharedChangeEntry *iron_lir_implementor_write_compute(IronLIR_Module *module) {
    return shared_compute(module, CHANGE_IMPLEMENTOR);
}

static IronLIR_SharedChangeEntry *shared_compute(IronLIR_Module *module, int what) {
    IronLIR_SharedChangeEntry *map = NULL;
    if (!module) return map;
    /* Start from "changes nothing" for every function with a body; a call
     * of one reads the table, so each round can only turn entries on. */
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || !fn->name) continue;
        shput(map, (char *)fn->name, false);
    }
    if (what == CHANGE_ROWS) rows_table = map;
    if (what == CHANGE_CELLS) cell_table = map;
    bool changed = true;
    for (int round = 0; changed && round <= module->func_count + 1; round++) {
        changed = false;
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (fn->is_extern || fn->block_count == 0 || !fn->name) continue;
            IronLIR_SharedChangeEntry *e = shgetp_null(map, fn->name);
            if (!e || e->value) continue;
            bool changes = false;
            for (int bi = 0; bi < fn->block_count && !changes; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count && !changes; ii++)
                    changes = instr_changes(module, fn, blk->instrs[ii], map, true, what);
            }
            if (changes) {
                e->value = true;
                changed = true;
            }
        }
    }
    return map;
}

/* ── Where a write of another task may come first unseen (#3098) ─────────── */

/* What a call of a function without a body in this module does to the order
 * of tasks: takes a lock, loads an atomic or is not known (ORDER_UNSEEN);
 * waits for a task or a message, which the record of a lent value follows
 * unless the sender was let on by a lock or an atomic itself
 * (ORDER_FOLLOWED); neither (ORDER_NONE). */
typedef enum { ORDER_NONE = 0, ORDER_FOLLOWED = 1, ORDER_UNSEEN = 2 } OrderKind;

/* The code of a value that a release, a copy, a table or a text of it runs:
 * the blocks `drop` and `copy` and the methods `hash`, `equals` and
 * `to_string`. The function a type names is not looked for: where a value
 * may run one, any the program can run that may be ordered after another task
 * (`values`) counts. */
static bool name_is_code_of_values(const char *name) {
    static const char *const ends[] = { "_drop", IRON_COPY_BLOCK_SUFFIX, "_hash", "_equals", "_to_string", NULL };
    for (int i = 0; ends[i]; i++)
        if (has_suffix(name, ends[i])) return true;
    return false;
}

static bool name_starts(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

/* Whether a call hands a native a function value it may run. */
static bool call_gives_function(IronLIR_Func *fn, IronLIR_Instr *in) {
    for (int i = 0; i < in->call.arg_count; i++) {
        const Iron_Type *t = value_type(fn, in->call.args[i]);
        if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        if (t && t->kind == IRON_TYPE_FUNC) return true;
    }
    return false;
}

/* A function of the program's `extern` declarations: its code is not Iron's.
 * A native of the standard library is a stub of the runtime, but for those
 * of a `Pool` and of a `TaskGroup`, which concurrency.iron declares the same
 * way. */
bool iron_lir_func_is_foreign(const IronLIR_Func *cf) {
    return cf && cf->is_extern && !cf->is_runtime_stub &&
           !(cf->name && (name_starts(cf->name, "iron_worker_pool_") || name_starts(cf->name, "iron_task_")));
}

/* A native that looks whether the task was asked to stop: the sleeps, the
 * waits of the network libraries, and the two `_or_stop` of a channel. */
static bool native_notices_cancel(const char *name) {
    static const char *const starts[] = { "iron_task_cancelled", "time_sleep", "net", "tcp", "udp", "http",
                                          "websocket", "mysql", NULL };
    for (int i = 0; starts[i]; i++)
        if (name_starts(name, starts[i])) return true;
    return name_starts(name, "Iron_Channel_") && has_suffix(name, "_or_stop");
}

/* A native that runs the function it is given on a thread of its own: the
 * audio callbacks of raylib (`task(cb)` in the summary of their method). */
static bool native_runs_on_thread(const char *name) {
    return has_suffix(name, "_attach_mixed_processor") || has_suffix(name, "_attach_processor") ||
           has_suffix(name, "_set_callback");
}

/* A native that asks tasks to stop: `cancel`, `await_within`, `all` and
 * `race` of a TaskGroup. */
static bool native_cancels(const char *name) {
    return strcmp(name, "iron_task_group_cancel") == 0 || strcmp(name, "iron_task_watch_within") == 0 ||
           strcmp(name, "iron_task_watch_all") == 0 || strcmp(name, "iron_task_watch_race") == 0;
}

static bool release_orders(IronLIR_Module *module, const Iron_Type *t, const IronLIR_OrderTable *table);

static bool native_ends_element(const char *name, IronLIR_Instr *in, IronLIR_Func *fn, IronLIR_Module *module,
                                const IronLIR_OrderTable *table) {
    static const char *const holders[] = { "Iron_Box_", "Iron_Mutex_", "Iron_RWLock_", "Iron_MutexGuard_",
                                           "Iron_RWReadGuard_", "Iron_RWWriteGuard_", "Iron_Channel_", NULL };
    static const char *const keep[] = { "_new", "_new_ranked", "_null_val", "_is_null", "_unwrap", "_lock",
                                        "_read", "_write", "_unlock", "_rdunlock", "_wrunlock", "_send",
                                        "_send_or_stop", NULL };
    bool holds = false;
    for (int i = 0; holders[i] && !holds; i++) holds = name_starts(name, holders[i]);
    for (int i = 0; keep[i] && holds; i++) holds = !has_suffix(name, keep[i]);
    if (!holds) return false;
    const Iron_Type *t = in->call.arg_count > 0 ? value_type(fn, in->call.args[0]) : NULL;
    while (t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_NULLABLE))
        t = t->kind == IRON_TYPE_PTR ? t->ptr.pointee : t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    const Iron_Type *e = t && t->kind == IRON_TYPE_OBJECT ? t->object.elem : NULL;
    if (!e) return table->values;
    return release_orders(module, e, table) ||
           (table->values && has_suffix(name, "_get") && type_glue_runs_code(module, e, true));
}

static OrderKind native_order(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                              const char *name, IronLIR_Func *cf, const IronLIR_OrderTable *table) {
    if (iron_lir_func_is_foreign(cf)) return ORDER_UNSEEN;
    if ((name_starts(name, "Iron_MutexGuard_") && has_suffix(name, "_lock")) ||
        (name_starts(name, "Iron_RWReadGuard_") && has_suffix(name, "_read")) ||
        (name_starts(name, "Iron_RWWriteGuard_") && has_suffix(name, "_write")))
        return ORDER_UNSEEN;
    /* The end of a `Box`, of a lock and of a channel releases what it
     * holds, `set` of a guard what it replaces, and `get` copies it. */
    if (native_ends_element(name, in, fn, module, table)) return ORDER_UNSEEN;
    if (name_starts(name, "Iron_MutexGuard_") || name_starts(name, "Iron_RWReadGuard_") ||
        name_starts(name, "Iron_RWWriteGuard_"))
        return ORDER_NONE;
    if (name_starts(name, "atomicnative_"))
        return has_suffix(name, "_load") || has_suffix(name, "_add") || has_suffix(name, "_swap") ||
               has_suffix(name, "_cas") ? ORDER_UNSEEN : ORDER_NONE;
    /* A task that notices that it was asked to stop comes after what was
     * written before the request, and when it notices depends on how fast
     * it is, as with an atomic: `Tasks.cancelled()`, and each wait that ends
     * early for the request (manual 7.6). */
    if (native_notices_cancel(name)) return table->cancels ? ORDER_UNSEEN : ORDER_FOLLOWED;
    if (name_starts(name, "Iron_Channel_") || name_starts(name, "iron_task_") ||
        name_starts(name, "irontask") || strcmp(name, "iron_worker_pool_close") == 0)
        return ORDER_FOLLOWED;
    if (call_gives_function(fn, in)) return ORDER_UNSEEN;
    /* The dispatcher of a method of an interface: which body runs is known
     * only when it does. */
    const Iron_Type *recv = in->call.arg_count > 0 ? value_type(fn, in->call.args[0]) : NULL;
    if (recv && recv->kind == IRON_TYPE_PTR) recv = recv->ptr.pointee;
    if (recv && recv->kind == IRON_TYPE_RC) recv = recv->rc.inner;
    if (recv && recv->kind == IRON_TYPE_NULLABLE) recv = recv->nullable.inner;
    if (recv && recv->kind == IRON_TYPE_INTERFACE) return ORDER_UNSEEN;
    /* The code of an element or of a key the native copies, compares or
     * releases: a `copy` or a `drop` block, `equals` and `hash`. */
    bool elems = name_starts(name, "Iron_List_") || name_starts(name, "Iron_SplitList_") ||
                 name_starts(name, "__hash.");
    if (elems) {
        Iron_Type *t = in->call.arg_count > 0 ? value_type(fn, in->call.args[0]) : in->type;
        if (t && t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        if (t && t->kind == IRON_TYPE_RC) t = t->rc.inner;
        if (!table->values) return ORDER_NONE;
        if (!t || type_glue_runs_code(module, t, true) || type_glue_runs_code(module, t, false))
            return ORDER_UNSEEN;
        const Iron_Type *k = t->kind == IRON_TYPE_OBJECT ? t->object.elem : NULL;
        return k && !type_is_plain_value(k) && k->kind != IRON_TYPE_ENUM ? ORDER_UNSEEN : ORDER_NONE;
    }
    /* Any other native of the standard library is known to take no lock of
     * the program's and to load no atomic of its. (What the system orders,
     * a byte on a socket or in a file another task wrote, is not followed.) */
    return ORDER_NONE;
}

/* The function a call names: the one the call refers to, whose name in the
 * module may differ from that of its declaration (plan_user_func_names,
 * hir_lower.c), or the body of a function value made right there. */
static const char *order_callee(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in) {
    IronLIR_Instr *d = value_def(fn, in->call.func_ptr);
    if (d && d->kind == IRON_LIR_MAKE_CLOSURE && !in->call.func_decl) return d->make_closure.lifted_func_name;
    if (d && d->kind == IRON_LIR_FUNC_REF && d->func_ref.func_name &&
        (!in->call.func_decl || find_func(module, d->func_ref.func_name)))
        return d->func_ref.func_name;
    return in->call.func_decl ? in->call.func_decl->name : NULL;
}

/* Whether the release of a value of type `t` may be ordered after another
 * task: code of the program that is, or the end of a task. */
static bool release_orders(IronLIR_Module *module, const Iron_Type *t, const IronLIR_OrderTable *table) {
    return (table->values && type_glue_runs_code(module, t, false)) ||
           (table->waits && type_waits_at_end(module, t));
}

static bool instr_orders(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                         const IronLIR_OrderTable *table) {
    switch ((int)in->kind) {
    case IRON_LIR_AWAIT:
    case IRON_LIR_PARALLEL_FOR:
        return table->waits;
    case IRON_LIR_RC_RELEASE:
        return release_orders(module, value_type(fn, in->rc_release.target), table);
    case IRON_LIR_FREE:
    case IRON_LIR_ARENA_POP:
        return table->values;
    case IRON_LIR_INTERP_STRING:
        if (!table->values) return false;
        for (int i = 0; i < in->interp_string.part_count; i++)
            if (!type_is_plain_value(value_type(fn, in->interp_string.parts[i]))) return true;
        return false;
    case IRON_LIR_SLICE:
        return table->values && type_glue_runs_code(module, in->type, true);
    case IRON_LIR_SET_INDEX: {
        /* An element of a list of interface values: the set releases the
         * one it replaces (Iron_SplitList_<I>_set). */
        const Iron_Type *at = value_type(fn, in->index.array);
        if (at && at->kind == IRON_TYPE_PTR) at = at->ptr.pointee;
        return at && at->kind == IRON_TYPE_ARRAY && at->array.elem &&
               at->array.elem->kind == IRON_TYPE_INTERFACE && release_orders(module, at->array.elem, table);
    }
    case IRON_LIR_CALL: {
        const char *name = order_callee(module, fn, in);
        if (!name) return true;
        if (name[0] == '$') {
            bool drop = strcmp(name, "$drop") == 0;
            if (!drop && strcmp(name, "$copy") != 0) return false;
            const Iron_Type *t = in->call.arg_count == 1 ? value_type(fn, in->call.args[0]) : NULL;
            return drop ? release_orders(module, t, table)
                        : table->values && type_glue_runs_code(module, t, true);
        }
        IronLIR_Func *cf = find_func(module, name);
        if (!cf || cf->is_extern || cf->block_count == 0) {
            OrderKind k = native_order(module, fn, in, name, cf, table);
            return k == ORDER_UNSEEN || (k == ORDER_FOLLOWED && table->waits);
        }
        return iron_lir_shared_change_lookup(table->map, name);
    }
    default:
        return false;
    }
}

/* The hook of a type of concurrency.iron, which is in every program. */
static bool func_is_task_hook(const IronLIR_Func *fn) {
    return fn->name && (strcmp(fn->name, "pool_drop") == 0 || strcmp(fn->name, "taskgroup_drop") == 0);
}

/* The functions that count. Every function of the prelude and of an imported
 * module is in the module, called or not (lir_reach.c drops them later), so
 * one of the standard library counts only where a function that counts names
 * it, or as the code of a value: the hook of a type, or a method called
 * through an interface, where a function that counts uses the type. What the
 * program does not use must not change what it is compiled to. */
typedef struct {
    IronLIR_ReachedFunc *in;
    IronLIR_Func **work;
} OrderReach;

static void order_reach(IronLIR_Module *module, OrderReach *r, const char *name) {
    IronLIR_Func *f = name ? find_func(module, name) : NULL;
    if (!f || f->is_extern || f->block_count == 0 || hmgeti(r->in, f) >= 0) return;
    hmput(r->in, f, true);
    arrput(r->work, f);
}

/* The function `in` makes a task, a chunk or a function value of. */
static const char *lifted_name(const IronLIR_Instr *in) {
    return in->kind == IRON_LIR_SPAWN ? in->spawn.lifted_func_name
         : in->kind == IRON_LIR_PARALLEL_FOR ? in->parallel_for.chunk_func_name
         : in->kind == IRON_LIR_MAKE_CLOSURE ? in->make_closure.lifted_func_name : NULL;
}

/* The body of a task, of a chunk or of a function value (`__spawn_3`): it does
 * not say whose it is and runs only where a function makes it, so it counts
 * with that one. A second lowering (keep_move.c) can have the body and not
 * the function, which nothing calls. */
static bool func_is_lifted(const IronLIR_Func *fn) {
    return !fn->is_user_func && !fn->is_user_method &&
           (name_starts(fn->name, "__spawn_") || name_starts(fn->name, "__pfor_") ||
            name_starts(fn->name, "__lambda_"));
}

/* Whether the program starts a task and holds something that may order one
 * after another unseen: a lock, an atomic or a request to stop (then a wait
 * counts as well, `waits`), or a foreign function. */
static void program_orders_unseen(IronLIR_Module *module, IronLIR_OrderTable *table) {
    bool tasks = false, locks = false, foreign = false, pools = false, cancels = false, notices = false;
    OrderReach r = { NULL, NULL };
    IronLIR_TypeUse *use = iron_lir_type_use_new();
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn && fn->name && !fn->from_stdlib && !func_is_lifted(fn)) order_reach(module, &r, fn->name);
    }
    for (;;) {
        if (arrlen(r.work) == 0) {
            /* The code of the values of the types in use so far. */
            for (int fi = 0; fi < module->func_count; fi++) {
                IronLIR_Func *fn = module->funcs[fi];
                if (fn && fn->name && fn->from_stdlib && !func_is_task_hook(fn) && hmgeti(r.in, fn) < 0 &&
                    (!use || iron_lir_type_use_runs(use, fn)))
                    order_reach(module, &r, fn->name);
            }
            if (arrlen(r.work) == 0) break;
        }
        IronLIR_Func *fn = arrpop(r.work);
        if (use) iron_lir_type_use_add(use, module, fn);
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_SPAWN || in->kind == IRON_LIR_PARALLEL_FOR) tasks = true;
                order_reach(module, &r, lifted_name(in));
                if (in->kind == IRON_LIR_FUNC_REF) order_reach(module, &r, in->func_ref.func_name);
                const char *name = in->kind == IRON_LIR_CALL ? order_callee(module, fn, in) : NULL;
                if (!name || name[0] == '$') continue;
                order_reach(module, &r, name);
                if (strcmp(name, "pool_init") == 0 || strcmp(name, "taskgroup_init") == 0) pools = true;
                IronLIR_Func *cf = find_func(module, name);
                if (iron_lir_func_is_foreign(cf)) {
                    foreign = true;
                    /* (one that is given a function value may run it on a
                     * thread of its own) */
                    if (call_gives_function(fn, in)) tasks = true;
                } else if (native_runs_on_thread(name) && call_gives_function(fn, in)) {
                    tasks = true;
                } else if (native_cancels(name)) {
                    cancels = true;
                } else if (native_notices_cancel(name)) {
                    notices = true;
                } else if (name_starts(name, "atomicnative_") ||
                           ((name_starts(name, "Iron_MutexGuard_") || name_starts(name, "Iron_RWReadGuard_") ||
                             name_starts(name, "Iron_RWWriteGuard_")) &&
                            native_order(module, fn, in, name, cf, table) == ORDER_UNSEEN)) {
                    locks = true;
                }
            }
        }
    }
    iron_lir_type_use_free(use);
    table->reached = r.in;
    arrfree(r.work);
    /* A library is linked into programs it does not see, and a program does
     * not see into the libraries it is linked with. */
    bool library = iron_lir_archive_abi();
    for (int fi = 0; fi < module->func_count && !library; fi++)
        library = module->funcs[fi] && module->funcs[fi]->is_library_decl;
    /* (a request no task looks for orders nothing) */
    table->cancels = library || (cancels && notices);
    locks = locks || table->cancels;
    table->any = library || (tasks && (locks || foreign));
    table->waits = library || (tasks && locks);
    table->values = library;
    table->pools = library || pools;
}

/* ── What a callee writes inside a value it was lent (#3098) ───────────────
 * A parameter that is given by value is read-only, and one way is left to
 * write what it owns: a pointer, from `unwrap()` of a `Box` or `Ptr.of` of an
 * element, and a list handed to a foreign function. The write is made to the
 * block the caller's value owns, and the pointer may be kept after the call.
 * A copy would take the write with it, and leave the pointer on freed memory.
 * So each function that does it is noted with the type of the elements or of the
 * cell, and a value that owns one is not copied for an operation that may run
 * that function. */

/* The block the pointer or the list `v` leads into: the type of its elements
 * or of its cell, when `v` was reached from a parameter of `fn` that is given
 * by value. NULL otherwise: from a global, a handle, a `var` parameter, a
 * value the function made. */
static const Iron_Type *lent_block_of(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_ValueId v,
                                      const Iron_Type *block, IronLIR_ValueId **seen) {
    for (;;) {
        for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
            if ((*seen)[i] == v) return NULL;
        arrput(*seen, v);
        if (v >= 1 && v <= (IronLIR_ValueId)fn->param_count) {
            const char *pn = fn->params[v - 1].name;
            if (fn->param_is_var && fn->param_is_var[v - 1]) return NULL;
            if (pn && strcmp(pn, "self") == 0 && !fn->is_readonly) return NULL;
            return block;
        }
        IronLIR_Instr *d = value_def(fn, v);
        if (!d) return NULL;
        const Iron_Type *from = NULL;
        switch ((int)d->kind) {
        case IRON_LIR_LOAD: v = d->load.ptr; break;
        case IRON_LIR_CAST: v = d->cast.value; break;
        case IRON_LIR_GET_FIELD:
            v = d->field.object;
            break;
        case IRON_LIR_GET_INDEX:
            v = d->index.array;
            from = value_type(fn, v);
            if (from && from->kind == IRON_TYPE_PTR) from = from->ptr.pointee;
            if (!block && from && from->kind == IRON_TYPE_ARRAY && from->array.size < 0 && !from->array.is_bounded)
                block = from->array.elem;
            if (!block && from && from->kind == IRON_TYPE_VIEW) block = from->view.elem;
            break;
        case IRON_LIR_SLICE: v = d->slice.array; break;
        case IRON_LIR_CALL: {
            /* A native or a function of the standard library that lends out of
             * its receiver (`unwrap`, `get`, `view`). */
            const char *name = order_callee(module, fn, d);
            IronLIR_Func *cf = name ? find_func(module, name) : NULL;
            if (!name || d->call.arg_count < 1 || iron_lir_func_is_foreign(cf) ||
                (cf && !cf->from_stdlib && !cf->is_runtime_stub && cf->block_count > 0))
                return NULL;
            v = d->call.args[0];
            from = value_type(fn, v);
            if (from && from->kind == IRON_TYPE_PTR) from = from->ptr.pointee;
            if (!block && from && from->kind == IRON_TYPE_OBJECT)
                block = from->object.elem2 ? from->object.elem2 : from->object.elem;
            break;
        }
        case IRON_LIR_ALLOCA:
            if (d->alloca.global_name) return NULL;
            for (int bi = 0; bi < fn->block_count; bi++)
                for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                    IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                    if (in->kind != IRON_LIR_STORE || in->store.ptr != v) continue;
                    const Iron_Type *t = lent_block_of(module, fn, in->store.value, block, seen);
                    if (t) return t;
                }
            return NULL;
        default:
            return NULL;
        }
        /* (what a handle leads to is not the parameter's) */
        const Iron_Type *vt = value_type(fn, v);
        if (vt && vt->kind == IRON_TYPE_NULLABLE) vt = vt->nullable.inner;
        if (vt && (vt->kind == IRON_TYPE_RC || vt->kind == IRON_TYPE_WEAK_RC)) return NULL;
    }
}

static bool own_binding(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_Instr *d = value_def(fn, v);
    return d && d->kind == IRON_LIR_ALLOCA && !d->alloca.global_name && !d->alloca.is_boxed &&
           d->alloca.reference_param == 0;
}

typedef struct { IronLIR_Func *fn; IronLIR_ValueId v; } PointerUse;

/* Whether the pointer `v`, or a place read through it, is written, or is given
 * to something that may write there or keep it. */
static bool pointer_written(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_ValueId v, PointerUse **seen) {
    for (ptrdiff_t i = 0; i < arrlen(*seen); i++)
        if ((*seen)[i].fn == fn && (*seen)[i].v == v) return false;
    PointerUse here = { fn, v };
    arrput(*seen, here);
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (!iron_lir_instr_uses_value(in, v)) continue;
            switch ((int)in->kind) {
            case IRON_LIR_GET_FIELD:
            case IRON_LIR_GET_INDEX:
            case IRON_LIR_LOAD:
            case IRON_LIR_PTR_LOAD:
            case IRON_LIR_CAST:
                if (in->kind == IRON_LIR_GET_INDEX && in->index.array != v) continue;
                if (type_is_plain_value(in->type) || (in->type && in->type->kind == IRON_TYPE_STRING)) continue;
                if (pointer_written(module, fn, in->id, seen)) return true;
                continue;
            case IRON_LIR_STORE:
                /* A binding of the pointer: what is read back is the pointer. */
                if (in->store.value == v && own_binding(fn, in->store.ptr)) {
                    if (pointer_written(module, fn, in->store.ptr, seen)) return true;
                    continue;
                }
                if (in->store.ptr == v && value_def(fn, v) && value_def(fn, v)->kind == IRON_LIR_ALLOCA) continue;
                return true;
            case IRON_LIR_IS_NULL:
            case IRON_LIR_IS_NOT_NULL:
            case IRON_LIR_EQ:
            case IRON_LIR_NEQ:
            case IRON_LIR_INTERP_STRING:
            case IRON_LIR_RC_RETAIN:
                continue;
            case IRON_LIR_CALL: {
                const char *name = order_callee(module, fn, in);
                if (!name) return true;
                if (name[0] == '$') continue;
                IronLIR_Func *cf = find_func(module, name);
                if (has_suffix(name, "_unwrap") && name_starts(name, "Iron_Box_")) {
                    if (pointer_written(module, fn, in->id, seen)) return true;
                    continue;
                }
                if (!cf || iron_lir_func_is_foreign(cf)) return true;
                for (int i = 0; i < in->call.arg_count; i++) {
                    if (in->call.args[i] != v) continue;
                    if (i >= cf->param_count) return true;
                    const char *pn = cf->params[i].name;
                    const Iron_Type *pt = cf->params[i].type;
                    /* A pointer handed to a function of the program: what
                     * that one does with it. */
                    if (pt && pt->kind == IRON_TYPE_PTR && !cf->is_extern && cf->block_count > 0 &&
                        !(cf->param_is_var && cf->param_is_var[i])) {
                        if (pointer_written(module, cf, (IronLIR_ValueId)(i + 1), seen)) return true;
                        continue;
                    }
                    if (!pt || pt->kind == IRON_TYPE_PTR || pt->kind == IRON_TYPE_VIEW ||
                        (cf->param_is_var && cf->param_is_var[i]) ||
                        (pn && strcmp(pn, "self") == 0 && !cf->is_readonly))
                        return true;
                }
                continue;
            }
            default:
                return true;
            }
        }
    return false;
}

/* The types of the elements and cells a function of the module writes, or
 * hands on by a pointer, inside a value it was lent. */
static IronLIR_LentWrite *lent_blocks_written(IronLIR_Module *module, IronLIR_ReachedFunc *reached) {
    IronLIR_LentWrite *out = NULL;
    IronLIR_ValueId *seen = NULL;
    PointerUse *used = NULL;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (!fn || hmgeti(reached, fn) < 0) continue;
        for (int bi = 0; !fn->is_extern && bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                const char *name = in->kind == IRON_LIR_CALL ? order_callee(module, fn, in) : NULL;
                if (!name) continue;
                bool box = name_starts(name, "Iron_Box_") && has_suffix(name, "_unwrap");
                bool address = strcmp(name, "iron_ptr_of") == 0;
                bool foreign = iron_lir_func_is_foreign(find_func(module, name));
                if (!box && !address && !foreign) continue;
                for (int i = 0; i < in->call.arg_count; i++) {
                    const Iron_Type *block = NULL;
                    if (foreign) {
                        const Iron_Type *at = value_type(fn, in->call.args[i]);
                        if (!at || at->kind != IRON_TYPE_ARRAY || at->array.size >= 0 || at->array.is_bounded) continue;
                        block = at->array.elem;
                    } else if (box) {
                        const Iron_Type *bt = value_type(fn, in->call.args[i]);
                        if (bt && bt->kind == IRON_TYPE_PTR) bt = bt->ptr.pointee;
                        block = bt && bt->kind == IRON_TYPE_OBJECT ? bt->object.elem : NULL;
                    }
                    arrsetlen(seen, 0);
                    arrsetlen(used, 0);
                    block = lent_block_of(module, fn, in->call.args[i], block, &seen);
                    if (block && (foreign || pointer_written(module, fn, in->id, &used))) {
                        IronLIR_LentWrite w = { fn, block };
                        arrput(out, w);
                    }
                }
            }
    }
    arrfree(seen);
    arrfree(used);
    return out;
}

/* Whether a value of type `t` owns, at any depth, a block of elements or a
 * cell of type `block`. */
static bool owns_block_of(const Iron_Type *t, const Iron_Type *block, Iron_TypeSeen *seen);

typedef struct { const Iron_Type *block; Iron_TypeSeen *seen; } OwnsBlock;

static bool implementor_owns_block(const Iron_Type *t, void *arg) {
    OwnsBlock *o = arg;
    return owns_block_of(t, o->block, o->seen);
}

static bool owns_block_of(const Iron_Type *t, const Iron_Type *block, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, owns_block_of(t, block, &start));
    if (!t) return true;
    const Iron_Type *elems[2] = { NULL, NULL };
    if (t->kind == IRON_TYPE_ARRAY) {
        if (t->array.size >= 0 || t->array.is_bounded) return owns_block_of(t->array.elem, block, seen);
        elems[0] = t->array.elem;
    } else if (t->kind == IRON_TYPE_OBJECT) {
        elems[0] = t->object.elem;
        elems[1] = t->object.elem2;
    }
    for (int e = 0; e < 2; e++) {
        if (elems[e] && iron_type_equals(elems[e], block)) return true;
        if (elems[e] && owns_block_of(elems[e], block, seen)) return true;
    }
    if (elems[0]) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_INTERFACE: {
        if (!iron_type_enter(seen, t)) return false;
        OwnsBlock o = { block, seen };
        return iron_type_any_implementor(t, implementor_owns_block, &o);
    }
    case IRON_TYPE_NULLABLE:
        return owns_block_of(t->nullable.inner, block, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || owns_block_of(t->tuple.elem_types[i], block, seen)) return true;
        return false;
    case IRON_TYPE_ENUM:
        if (!iron_type_enter(seen, t)) return false;
        for (int v = 0; t->enu.decl && t->enu.variant_payload_types && v < t->enu.decl->variant_count; v++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
            for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++)
                if (owns_block_of(t->enu.variant_payload_types[v][k], block, seen)) return true;
        }
        return false;
    case IRON_TYPE_OBJECT:
        if (!iron_type_enter(seen, t)) return false;
        for (int i = 0; t->object.decl && i < t->object.decl->field_count; i++)
            if (owns_block_of(field_type(t->object.decl->fields[i]), block, seen)) return true;
        return false;
    default:
        return false;
    }
}

/* Whether a value of type `t` may be, or be a part of, one that owns a block
 * of `blocks`: what is handed on by value, by address, by a handle or in the
 * captures of a function value. */
static bool may_carry(const Iron_Type *t, const Iron_Type **blocks) {
    while (t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_NULLABLE))
        t = t->kind == IRON_TYPE_PTR ? t->ptr.pointee : t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    if (t && t->kind == IRON_TYPE_VIEW) return true;
    for (ptrdiff_t i = 0; i < arrlen(blocks); i++)
        if (owns_block_of(t, blocks[i], NULL)) return true;
    return false;
}

/* Marks in `r` every function `in` may hand such a value to; true when one
 * cannot be told (a function value, a method of an interface, a foreign
 * function). A call that is given none, a task that captures none, does not
 * reach the value: a `sync()` that starts the writer. */
static bool lent_use_reaches(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                             const Iron_Type **blocks, OrderReach *r) {
    IronLIR_ValueId *given = NULL;
    int n = 0;
    const char *name = NULL;
    switch ((int)in->kind) {
    case IRON_LIR_SPAWN:
        given = in->spawn.captures; n = in->spawn.capture_count; name = in->spawn.lifted_func_name;
        break;
    case IRON_LIR_PARALLEL_FOR:
        given = in->parallel_for.captures; n = in->parallel_for.capture_count;
        name = in->parallel_for.chunk_func_name;
        break;
    case IRON_LIR_MAKE_CLOSURE:
        given = in->make_closure.captures; n = in->make_closure.capture_count;
        name = in->make_closure.lifted_func_name;
        break;
    case IRON_LIR_CALL:
        given = in->call.args; n = in->call.arg_count; name = order_callee(module, fn, in);
        if (name && name[0] == '$') return false;
        break;
    default:
        return false;
    }
    bool carries = false;
    for (int i = 0; i < n && !carries; i++) carries = may_carry(value_type(fn, given[i]), blocks);
    if (!carries) return false;
    if (!name) return true;
    IronLIR_Func *cf = find_func(module, name);
    order_reach(module, r, name);
    if (in->kind != IRON_LIR_CALL || (cf && !cf->is_extern && cf->block_count > 0)) return false;
    if (iron_lir_func_is_foreign(cf) || call_gives_function(fn, in)) return true;
    const Iron_Type *t = n > 0 ? value_type(fn, given[0]) : NULL;
    while (t && (t->kind == IRON_TYPE_PTR || t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_NULLABLE))
        t = t->kind == IRON_TYPE_PTR ? t->ptr.pointee : t->kind == IRON_TYPE_RC ? t->rc.inner : t->nullable.inner;
    return t && t->kind == IRON_TYPE_INTERFACE;
}

bool iron_lir_lent_written_inside(IronLIR_Module *module, IronLIR_Func *fn, const Iron_Type *t,
                                  IronLIR_Instr **uses, const IronLIR_OrderTable *table) {
    const Iron_Type **blocks = NULL;      /* those of `written` a value of `t` owns */
    for (ptrdiff_t i = 0; i < arrlen(table->written); i++)
        if (owns_block_of(t, table->written[i].block, NULL)) arrput(blocks, table->written[i].block);
    if (arrlen(blocks) == 0) return false;
    OrderReach r = { NULL, NULL };
    bool unseen = false;
    for (ptrdiff_t u = 0; u < arrlen(uses); u++)
        unseen = lent_use_reaches(module, fn, uses[u], blocks, &r) || unseen;
    while (!unseen && arrlen(r.work) > 0) {
        IronLIR_Func *f = arrpop(r.work);
        for (int bi = 0; bi < f->block_count && !unseen; bi++)
            for (int ii = 0; ii < f->blocks[bi]->instr_count && !unseen; ii++)
                unseen = lent_use_reaches(module, f, f->blocks[bi]->instrs[ii], blocks, &r);
    }
    bool written = unseen;
    for (ptrdiff_t i = 0; i < arrlen(table->written) && !written; i++)
        written = hmgeti(r.in, table->written[i].fn) >= 0 && owns_block_of(t, table->written[i].block, NULL);
    arrfree(blocks);
    hmfree(r.in);
    arrfree(r.work);
    return written;
}

void iron_lir_order_free(IronLIR_OrderTable *table) {
    iron_lir_shared_change_free(table->map);
    arrfree(table->written);
    hmfree(table->reached);
    table->map = NULL;
}

IronLIR_OrderTable iron_lir_order_compute(IronLIR_Module *module) {
    IronLIR_OrderTable table = { NULL, NULL, NULL, false, false, false, false, false };
    if (module) program_orders_unseen(module, &table);
    if (!table.any) return table;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || !fn->name) continue;
        shput(table.map, (char *)fn->name, false);
    }
    bool changed = true;
    for (int round = 0; changed && round <= module->func_count + 1; round++) {
        changed = false;
        for (int fi = 0; fi < module->func_count; fi++) {
            IronLIR_Func *fn = module->funcs[fi];
            if (fn->is_extern || fn->block_count == 0 || !fn->name) continue;
            IronLIR_SharedChangeEntry *e = shgetp_null(table.map, fn->name);
            if (!e || e->value) continue;
            if (!table.pools && func_is_task_hook(fn)) continue;
            for (int bi = 0; bi < fn->block_count && !e->value; bi++) {
                IronLIR_Block *blk = fn->blocks[bi];
                for (int ii = 0; ii < blk->instr_count && !e->value; ii++)
                    if (instr_orders(module, fn, blk->instrs[ii], &table)) e->value = changed = true;
            }
            if (e->value && name_is_code_of_values(fn->name) && hmgeti(table.reached, fn) >= 0) table.values = true;
        }
    }
    table.written = lent_blocks_written(module, table.reached);
    return table;
}

static bool code_owned(IronLIR_Module *module, const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, code_owned(module, t, &start));
    if (!t) return true;
    if (!iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_INTERFACE:
        return iron_type_lent_part(t);
    case IRON_TYPE_NULLABLE:
        return code_owned(module, t->nullable.inner, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || code_owned(module, t->tuple.elem_types[i], seen)) return true;
        return false;
    case IRON_TYPE_ARRAY:
        return (t->array.is_bounded || t->array.size >= 0) && code_owned(module, t->array.elem, seen);
    case IRON_TYPE_ENUM:
        for (int v = 0; t->enu.decl && t->enu.variant_payload_types && v < t->enu.decl->variant_count; v++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
            for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++) {
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[v] && t->enu.payload_is_boxed[v][k])
                    continue;
                if (code_owned(module, t->enu.variant_payload_types[v][k], seen)) return true;
            }
        }
        return false;
    case IRON_TYPE_OBJECT: {
        static const char *const counted[] = { "Map", "Set", "Box", "Mutex", "RWLock", "Channel", "Arena",
                                               "StringBuilder", NULL };
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od || !od->name || !module->user_glue_known) return true;
        for (int i = 0; counted[i]; i++)
            if (strcmp(od->name, counted[i]) == 0) return false;
        if (strcmp(od->name, "FileHandle") == 0 || t->object.elem || t->object.elem2) return true;
        ptrdiff_t gi = shgeti(module->user_glue, od->name);
        if (od->is_nocopy || (gi >= 0 && (module->user_glue[gi].value & GLUE_DROP))) return true;
        for (int i = 0; i < od->field_count; i++)
            if (code_owned(module, field_type(od->fields[i]), seen)) return true;
        return false;
    }
    default:
        return false;
    }
}

bool iron_lir_type_code_owned(IronLIR_Module *module, const Iron_Type *t) {
    return code_owned(module, t, NULL);
}

bool iron_lir_instr_may_order(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in,
                              const IronLIR_OrderTable *table) {
    return table && table->any && instr_orders(module, fn, in, table);
}

/* ── What a function was lent (#2007) ────────────────────────────────────── */

/* Move the instructions appended to `blk` since it had `before` of them to
 * position `at`. */
static void move_appended(IronLIR_Block *blk, int before, int at) {
    int added = blk->instr_count - before;
    if (added <= 0 || at >= before) return;
    IronLIR_Instr **tmp = NULL;
    for (int i = 0; i < added; i++) arrput(tmp, blk->instrs[before + i]);
    memmove(&blk->instrs[at + added], &blk->instrs[at], (size_t)(before - at) * sizeof(*blk->instrs));
    for (int i = 0; i < added; i++) blk->instrs[at + i] = tmp[i];
    arrfree(tmp);
}

/* A copy that only retains what the value shares leaves the value as it
 * was and costs a count, and dropping it gives the count back. One that
 * clones a list or a table, gives a recursive enum cells of its own or
 * runs a `copy` block makes another value and costs its size; an object
 * with a `drop` block is not one of these either. */
static bool copy_keeps_value(IronLIR_Module *module, const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, copy_keeps_value(module, t, &start));
    if (!t) return false;
    if (!iron_type_enter(seen, t)) return true;
    if (type_is_scalar(t)) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) return false;
        if (!ed->has_payloads) return true;
        /* A recursive payload lives in a cell, and a copy gets cells of
         * its own. */
        if (iron_type_enum_has_boxed_payload(t) || !t->enu.variant_payload_types) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            if (!ev) return false;
            if (ev->payload_count > 0 && !t->enu.variant_payload_types[j]) return false;
            for (int k = 0; k < ev->payload_count; k++)
                if (!copy_keeps_value(module, t->enu.variant_payload_types[j][k], seen))
                    return false;
        }
        return true;
    }
    case IRON_TYPE_STRING:
    case IRON_TYPE_FUNC:
    case IRON_TYPE_RC:
    case IRON_TYPE_WEAK_RC:
    case IRON_TYPE_PTR:
        return true;
    case IRON_TYPE_NULLABLE:
        return copy_keeps_value(module, t->nullable.inner, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || !copy_keeps_value(module, t->tuple.elem_types[i], seen))
                return false;
        return true;
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!object_is_plain_decl(od) || t->object.elem || t->object.elem2 || od->field_count == 0)
            return false;
        if (!module->user_glue_known) return false;
        /* A `copy` block makes another value; a `drop` block would run
         * once more for a copy the program never made (it may close a
         * file). An object parameter is not copied and neither block runs
         * in the callee (manual, "Parameters"). */
        if (shgeti(module->user_glue, od->name) >= 0) return false;
        for (int i = 0; i < od->field_count; i++)
            if (!copy_keeps_value(module, field_type(od->fields[i]), seen)) return false;
        return true;
    }
    default:
        return false;
    }
}

bool iron_lir_copy_is_retain(IronLIR_Module *module, const Iron_Type *t) {
    return module && copy_keeps_value(module, t, 0);
}

bool iron_lir_copy_runs_code(IronLIR_Module *module, const Iron_Type *t) {
    return !module || !module->user_glue_known || type_glue_runs_code(module, t, true);
}

bool iron_lir_drop_runs_code(IronLIR_Module *module, const Iron_Type *t) {
    return !module || !module->user_glue_known || type_glue_runs_code(module, t, false);
}

bool iron_lir_object_drop_runs_code(IronLIR_Module *module, const Iron_ObjectDecl *od) {
    if (!module || !module->user_glue_known || !object_is_plain_decl(od)) return true;
    ptrdiff_t gi = shgeti(module->user_glue, od->name);
    if (gi >= 0 && (module->user_glue[gi].value & GLUE_DROP)) return true;
    for (int i = 0; i < od->field_count; i++)
        if (type_glue_runs_code(module, field_type(od->fields[i]), false)) return true;
    return false;
}

/* A `Mutex`, an `RWLock`, a `Channel` or a `FileHandle`. */
static bool lent_part_is_resource(const Iron_Type *t) {
    const Iron_ObjectDecl *od = t && t->kind == IRON_TYPE_OBJECT ? t->object.decl : NULL;
    if (!od || !od->name) return false;
    if (strcmp(od->name, "FileHandle") == 0) return true;
    return t->object.elem && (strcmp(od->name, "Mutex") == 0 || strcmp(od->name, "RWLock") == 0 ||
                              strcmp(od->name, "Channel") == 0);
}

/* Whether every part a value of type `t` holds by value is one the keep
 * of a lent value answers for (emit_lent_value): a counted part it
 * retains, a buffer or the cell of a `Box` it pins, or plain bytes.
 * `*box` is set when a `Box` is among them. Not so, and nothing is known
 * here, for a lock, a channel, a file, an object declared `nocopy` other
 * than a `Box`, an object with a `copy` or a `drop` block, an interface
 * value and a type that is not resolved (an instance of a generic object
 * is an object of its own, with the types of its fields).
 * With `guarded` (#2420) a lock, a channel, a file, an object declared
 * `nocopy`, an object with a `copy` or a `drop` block and an interface
 * value pass as well, and `*guarded` says that one was met: the keep
 * reaches what such a part owns, and the guard on the bytes the value was
 * read from (`$lent_guard`, #2390) answers for its release there. */
static bool lent_parts_kept(GlueWalk *w, const Iron_Type *t, bool *box, bool *guarded) {
    if (!t) return false;
    if (type_is_scalar(t)) return true;
    switch ((int)t->kind) {
    case IRON_TYPE_STRING:
    case IRON_TYPE_FUNC:
    case IRON_TYPE_RC:
    case IRON_TYPE_WEAK_RC:
    case IRON_TYPE_PTR:
        return true;
    case IRON_TYPE_NULLABLE:
        return lent_parts_kept(w, t->nullable.inner, box, guarded);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || !lent_parts_kept(w, t->tuple.elem_types[i], box, guarded))
                return false;
        return true;
    case IRON_TYPE_ARRAY:
        /* A list is pinned and its elements stay where they are. */
        if (t->array.size < 0 && !t->array.is_bounded) return true;
        return lent_parts_kept(w, t->array.elem, box, guarded);
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) return false;
        if (!ed->has_payloads) return true;
        if (!t->enu.variant_payload_types) return false;
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            if (!ev) return false;
            if (ev->payload_count > 0 && !t->enu.variant_payload_types[j]) return false;
            for (int k = 0; k < ev->payload_count; k++) {
                /* A payload in a cell: the cell is pinned, not walked. */
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] &&
                    t->enu.payload_is_boxed[j][k])
                    continue;
                if (!lent_parts_kept(w, t->enu.variant_payload_types[j][k], box, guarded))
                    return false;
            }
        }
        return true;
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od || !od->name) return false;
        if (t->object.elem && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0))
            return true;
        if (t->object.elem && strcmp(od->name, "Box") == 0) {
            *box = true;
            return true;
        }
        /* A lock, a channel or a file: the keep takes a count of the first
         * two and a file owns no memory (emit_lent_stmt); the guard
         * answers for its release where the value lies. */
        if (guarded && lent_part_is_resource(t)) {
            *guarded = true;
            return true;
        }
        if (!object_is_plain_decl(od) || t->object.elem || t->object.elem2 || od->field_count == 0)
            return false;
        if (!w->module || !w->module->user_glue_known) return false;
        /* An object declared `nocopy`, or one with a `copy` or a `drop`
         * block: its fields are kept like any other's, and the guard
         * answers for the block. */
        if (od->is_nocopy || shgeti(w->module->user_glue, od->name) >= 0) {
            if (!guarded) return false;
            *guarded = true;
        }
        if (!iron_type_enter(&w->seen, t)) return true;
        bool kept = true;
        for (int i = 0; i < od->field_count && kept; i++)
            kept = lent_parts_kept(w, field_type(od->fields[i]), box, guarded);
        return kept;
    }
    case IRON_TYPE_INTERFACE:
        /* An interface value is kept by its own walk (the pin or the take
         * of its implementors), and guarded for the parts of them that
         * are not kept. */
        if (!guarded || !t->interface.decl) return false;
        *guarded = true;
        return true;
    default:
        return false;
    }
}

/* Does a value of type `t` hold, in its own bytes, a list or a `Box`
 * (or an interface value, whose implementors may), or a map or a set that
 * lends such a value out of its table (#3029)? */
static bool lent_holds_elements(GlueWalk *w, const Iron_Type *t) {
    if (!t) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_NULLABLE:
        return lent_holds_elements(w, t->nullable.inner);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || lent_holds_elements(w, t->tuple.elem_types[i]))
                return true;
        return false;
    case IRON_TYPE_ARRAY:
        if (t->array.size < 0 && !t->array.is_bounded) return true;
        return lent_holds_elements(w, t->array.elem);
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) return true;
        if (!ed->has_payloads) return false;
        /* (a payload may be a map of the enum itself) */
        if (!iron_type_enter(&w->seen, t)) return false;
        if (!t->enu.variant_payload_types) return true;
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            if (!ev || (ev->payload_count > 0 && !t->enu.variant_payload_types[j])) return true;
            for (int k = 0; k < ev->payload_count; k++) {
                /* (a payload in a cell may be the enum itself) */
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[j] && t->enu.payload_is_boxed[j][k])
                    return true;
                if (lent_holds_elements(w, t->enu.variant_payload_types[j][k])) return true;
            }
        }
        return false;
    }
    case IRON_TYPE_INTERFACE:
        return true;
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od || !od->name) return true;
        if (t->object.elem && strcmp(od->name, "Box") == 0) return true;
        if (t->object.elem && (strcmp(od->name, "Map") == 0 || strcmp(od->name, "Set") == 0))
            return (iron_type_map_value_lends(t->object.elem) &&
                    lent_holds_elements(w, t->object.elem)) ||
                   (t->object.elem2 && iron_type_map_value_lends(t->object.elem2) &&
                    lent_holds_elements(w, t->object.elem2));
        if (lent_part_is_resource(t)) return false;
        if (!iron_type_enter(&w->seen, t)) return false;
        bool holds = false;
        for (int i = 0; i < od->field_count && !holds; i++)
            holds = lent_holds_elements(w, field_type(od->fields[i]));
        return holds;
    }
    default:
        return false;
    }
}

bool iron_lir_lent_shares_elements(IronLIR_Module *module, const Iron_Type *t) {
    const Iron_Type *v = t;
    while (v) {
        if (v->kind == IRON_TYPE_NULLABLE) v = v->nullable.inner;
        else if (v->kind == IRON_TYPE_ARRAY && (v->array.size >= 0 || v->array.is_bounded)) v = v->array.elem;
        else break;
    }
    if (!v) return false;
    if (v->kind != IRON_TYPE_OBJECT && v->kind != IRON_TYPE_INTERFACE && v->kind != IRON_TYPE_ENUM &&
        v->kind != IRON_TYPE_TUPLE)
        return false;
    if (v->kind == IRON_TYPE_OBJECT && v->object.decl && v->object.decl->name && v->object.elem &&
        (strcmp(v->object.decl->name, "Box") == 0 || strcmp(v->object.decl->name, "Map") == 0 ||
         strcmp(v->object.decl->name, "Set") == 0))
        return false;
    GlueWalk w = glue_walk(module);
    bool holds = lent_holds_elements(&w, v);
    iron_seen_free(&w.seen);
    return holds;
}

bool iron_lir_lent_by_copy(IronLIR_Module *module, const Iron_Type *t) {
    if (!module || !t || !iron_type_lent_part(t)) return false;
    GlueWalk w = glue_walk(module);
    bool box = false;
    bool kept = lent_parts_kept(&w, t, &box, NULL);
    iron_seen_free(&w.seen);
    return kept && box;
}

bool iron_lir_lent_by_guarded_copy(IronLIR_Module *module, const Iron_Type *t) {
    if (!module || !t || !iron_type_lent_part(t)) return false;
    /* A value that is itself an object declared `nocopy`, a lock, a
     * channel or a file (or an optional one) stays borrowed. */
    const Iron_Type *v = t->kind == IRON_TYPE_NULLABLE ? t->nullable.inner : t;
    if (!v || v->kind == IRON_TYPE_INTERFACE) return false;
    if (v->kind == IRON_TYPE_OBJECT &&
        (!v->object.decl || v->object.decl->is_nocopy || lent_part_is_resource(v)))
        return false;
    GlueWalk w = glue_walk(module);
    bool box = false, guarded = false;
    bool kept = lent_parts_kept(&w, t, &box, &guarded);
    iron_seen_free(&w.seen);
    return kept && guarded;
}

static void emit_glue(IronLIR_Func *fn, IronLIR_Block *blk, const char *name, IronLIR_ValueId slot) {
    Iron_Span span = {0};
    IronLIR_Instr *ref = iron_lir_func_ref(fn, blk, name, NULL, span);
    IronLIR_ValueId args[1] = { slot };
    IronLIR_Instr *call = iron_lir_call(fn, blk, NULL, ref->id, args, 1, NULL, span);
    call->call.self_by_addr = true;
}

static void emit_hold(IronLIR_Func *fn, IronLIR_Block *blk, int p, bool release) {
    Iron_Span span = {0};
    IronLIR_ValueId pv = (IronLIR_ValueId)(p + 1);
    IronLIR_ValueId slot = (IronLIR_ValueId)(fn->param_count + p + 1);
    Iron_Type *t = fn->params[p].type;
    if (fn->param_hold[p] == IRON_LIR_PARAM_HOLD_COPY) {
        emit_glue(fn, blk, release ? "$drop" : "$copy", slot);
        return;
    }
    IronLIR_Instr *in;
    if (t->kind == IRON_TYPE_WEAK_RC)
        in = release ? iron_lir_weak_rc_release(fn, blk, pv, span) : iron_lir_weak_rc_retain(fn, blk, pv, span);
    else
        in = release ? iron_lir_rc_release(fn, blk, pv, span) : iron_lir_rc_retain(fn, blk, pv, span);
    if (in && t->kind == IRON_TYPE_NULLABLE) in->type = t;   /* released only when it holds a handle */
}

/* The slot hir_to_lir stored parameter `p` in (flatten_func, Phase B). */
static bool param_slot_ok(IronLIR_Func *fn, int p) {
    IronLIR_ValueId slot = (IronLIR_ValueId)(fn->param_count + p + 1);
    IronLIR_Instr *d = value_def(fn, slot);
    return d && d->kind == IRON_LIR_ALLOCA && d->alloca.reference_param == 0 &&
           !d->alloca.global_name && !d->alloca.is_boxed;
}

/* Whether a value of type `t` is or holds, in its own bytes, an interface
 * value. Where an implementor lies in a cell behind it, the bytes do not
 * hold what the implementor reads (#2490). */
bool iron_lir_type_holds_iface(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, iron_lir_type_holds_iface(t, &start));
    if (!t || !iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_INTERFACE: return true;
    case IRON_TYPE_NULLABLE:  return iron_lir_type_holds_iface(t->nullable.inner, seen);
    case IRON_TYPE_ARRAY:
        return (t->array.is_bounded || t->array.size >= 0) && iron_lir_type_holds_iface(t->array.elem, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; t->tuple.elem_types && i < t->tuple.elem_count; i++)
            if (iron_lir_type_holds_iface(t->tuple.elem_types[i], seen)) return true;
        return false;
    case IRON_TYPE_ENUM:
        for (int v = 0; t->enu.decl && t->enu.variant_payload_types && v < t->enu.decl->variant_count; v++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)t->enu.decl->variants[v];
            for (int k = 0; ev && t->enu.variant_payload_types[v] && k < ev->payload_count; k++) {
                /* (a payload in a cell may be the enum itself) */
                if (t->enu.payload_is_boxed && t->enu.payload_is_boxed[v] && t->enu.payload_is_boxed[v][k])
                    return true;
                if (iron_lir_type_holds_iface(t->enu.variant_payload_types[v][k], seen)) return true;
            }
        }
        return false;
    case IRON_TYPE_OBJECT:
        for (int i = 0; t->object.decl && i < t->object.decl->field_count; i++) {
            const Iron_Type *ft = field_type(t->object.decl->fields[i]);
            if (iron_lir_type_holds_iface(ft, seen)) return true;
        }
        return false;
    default:
        return false;
    }
}

/* Whether `in` names a value of `set`. */
static bool names_one_of(IronLIR_Instr *in, const bool *set, IronLIR_ValueId count) {
    IronLIR_Operands ops = iron_lir_operands(in);
    IronLIR_ValueId o;
    while (iron_lir_next_operand(&ops, &o))
        if (o != IRON_LIR_VALUE_INVALID && o < count && set[o]) return true;
    return false;
}

/* Whether the call `in` is given the address of a place besides values of
 * `set`: the callee may leave there what it reads out of them. */
static bool call_may_hand_back(IronLIR_Func *fn, IronLIR_Instr *in, const bool *set, IronLIR_ValueId count) {
    if (in->kind != IRON_LIR_CALL) return false;
    for (int i = 0; i < in->call.arg_count; i++) {
        IronLIR_ValueId a = in->call.args[i];
        if (a != IRON_LIR_VALUE_INVALID && a < count && set[a]) continue;
        IronLIR_Instr *d = value_def(fn, a);
        const Iron_Type *t = value_type(fn, a);
        if (!t || t->kind == IRON_TYPE_PTR || (d && d->kind == IRON_LIR_ALLOCA)) return true;
    }
    return false;
}

/* Whether the body reads parameter `p`, or something it read out of it, at or
 * after an instruction that may change a place of somebody else (`map`,
 * CHANGE_OWNED). Where it does not, the parameter is the caller's for as long
 * as it is read, and needs no count of its own (#3497): an operation on an
 * atomic number reads the address of the number out of its handle, and the
 * native that is given the address is the last thing the method does.
 * What is read out of the parameter is followed from value to value, numbers
 * too: one can be the address a native works at, which another task may free
 * once the native has let it go on. Only an operation on an atomic number is
 * over with its one access. A value of these that is stored anywhere but in
 * the slot of the parameter, or given to a call beside the address of a
 * place, is not followed: the parameter is held. */
static bool param_read_after_change(IronLIR_Module *module, IronLIR_Func *fn, int p,
                                    IronLIR_SharedChangeEntry *map) {
    IronLIR_ValueId count = (IronLIR_ValueId)arrlen(fn->value_table);
    IronLIR_ValueId param = (IronLIR_ValueId)(p + 1), slot = param + (IronLIR_ValueId)fn->param_count;
    if (slot >= count) return true;
    bool *from = calloc(count, sizeof *from);
    bool *after = calloc((size_t)fn->block_count, sizeof *after);
    struct { IronLIR_BlockId key; int value; } *at = NULL;
    if (!from || !after) iron_oom_abort("shared_change.c:param_read_after_change");
    from[param] = from[slot] = true;
    bool read = false;
    for (bool grew = true; grew && !read;) {
        grew = false;
        for (int bi = 0; bi < fn->block_count && !read; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count && !read; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                if (in->id == slot || !names_one_of(in, from, count)) continue;
                if (in->kind == IRON_LIR_STORE && in->store.ptr == slot && in->store.value == param) continue;
                if (in->kind == IRON_LIR_STORE || in->kind == IRON_LIR_SET_FIELD ||
                    in->kind == IRON_LIR_SET_INDEX || in->kind == IRON_LIR_PTR_STORE ||
                    in->kind == IRON_LIR_MAKE_CLOSURE || call_may_hand_back(fn, in, from, count))
                    read = true;
                if (in->id == IRON_LIR_VALUE_INVALID || in->id >= count || from[in->id] ||
                    atomic_operation(module, fn, in))
                    continue;
                from[in->id] = grew = true;
            }
    }
    /* The blocks that may run after a change, and what reads in them. */
    for (int bi = 0; bi < fn->block_count; bi++) hmput(at, fn->blocks[bi]->id, bi);
    for (bool grew = true; grew && !read;) {
        grew = false;
        for (int bi = 0; bi < fn->block_count && !read; bi++) {
            bool changed = after[bi];
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count && !read; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                bool first = !changed && instr_changes(module, fn, in, map, true, CHANGE_OWNED);
                changed |= first;
                if (changed && !(first && atomic_operation(module, fn, in)) && names_one_of(in, from, count))
                    read = true;
            }
            if (!changed || read || blk->instr_count == 0) continue;
            IronLIR_Instr *last = blk->instrs[blk->instr_count - 1];
            IronLIR_BlockId to[2];
            int ns = 0;
            if (last->kind == IRON_LIR_JUMP) to[ns++] = last->jump.target;
            else if (last->kind == IRON_LIR_BRANCH) {
                to[ns++] = last->branch.then_block;
                to[ns++] = last->branch.else_block;
            } else if (last->kind != IRON_LIR_RETURN) {
                read = true;                 /* not followed */
            }
            for (int k = 0; k < ns; k++) {
                ptrdiff_t next = hmgeti(at, to[k]);
                if (next < 0) { read = true; break; }
                if (!after[at[next].value]) after[at[next].value] = grew = true;
            }
        }
    }
    hmfree(at);
    free(after);
    free(from);
    return read;
}

/* ── What the callers hold (#3526) ───────────────────────────────────────── */

/* A parameter that is held for the body needs no count of its own when every
 * call of the function is known and each lends a value that stays for the
 * call. Starts from "every caller holds it" and takes back what a call does
 * not grant, until nothing changes. */
typedef struct {
    IronLIR_Module *module;
    struct { char *key; int value; } *by_name;      /* holders_key -> function, -1: more than one */
    bool *open;                                     /* reached in a way that is not a call seen here */
    bool *called;
    bool **given;                                   /* by value: every caller holds it */
    bool **kept;                                    /* by address: the object stays where it is */
    bool **unsteady;                                /* per slot: its address goes further than a call */
    struct { const void *key; bool value; } *replaced;  /* objects that are written whole where they lie */
    bool replaced_any;
    struct { const void *key; bool value; } *freed; /* objects a `heap` or arena binding may name: such a
                                                     * binding has the type of the object and is a pointer */
} Holders;

/* Names the emitter could resolve to one C symbol share a key (lir_reach.c). */
static const char *holders_key(const char *name, char *buf, size_t cap) {
    if (strncmp(name, "Iron_", 5) == 0) name += 5;
    size_t n = 0;
    for (; name[n] && n + 1 < cap; n++)
        buf[n] = name[n] >= 'A' && name[n] <= 'Z' ? (char)(name[n] - 'A' + 'a') : name[n];
    buf[n] = '\0';
    return buf;
}

static int holders_find(Holders *h, const char *name) {
    char buf[512];
    if (!name) return -1;
    ptrdiff_t i = shgeti(h->by_name, holders_key(name, buf, sizeof buf));
    return i < 0 ? -1 : h->by_name[i].value;
}

static void holders_open(Holders *h, const char *name) {
    int fi = holders_find(h, name);
    if (fi >= 0) h->open[fi] = true;
}

/* A parameter the function is given the address of. */
static bool param_by_address(const IronLIR_Func *fn, int p) {
    return (fn->param_is_lent && fn->param_is_lent[p]) || (fn->param_is_var && fn->param_is_var[p]) ||
           (fn->param_lends_source && fn->param_lends_source[p]) ||
           (p == 0 && (fn->is_mut_receiver_method || fn->is_init));
}

static bool arg_by_address(const IronLIR_Instr *call, int i) {
    return (i == 0 && call->call.self_by_addr) || (call->call.args_by_addr && call->call.args_by_addr[i]);
}

/* Notes the objects a value of type `t` holds in its own bytes. */
static void note_replaced(Holders *h, const Iron_Type *t) {
    if (!t) { h->replaced_any = true; return; }
    switch ((int)t->kind) {
    case IRON_TYPE_NULLABLE: note_replaced(h, t->nullable.inner); return;
    case IRON_TYPE_ARRAY:
        if (t->array.is_bounded || t->array.size >= 0) note_replaced(h, t->array.elem);
        return;
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            note_replaced(h, t->tuple.elem_types ? t->tuple.elem_types[i] : NULL);
        return;
    case IRON_TYPE_ENUM:
        /* (what lies in an enum or an interface value is never the object a
         * chain of fields goes through) */
        return;
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od) { h->replaced_any = true; return; }
        if (hmgeti(h->replaced, (const void *)od) >= 0) return;
        hmput(h->replaced, (const void *)od, true);
        for (int i = 0; i < od->field_count; i++) note_replaced(h, field_type(od->fields[i]));
        return;
    }
    default: return;
    }
}

/* The type behind handles, pointers and optionals. */
static const Iron_Type *type_behind(const Iron_Type *t) {
    while (t) {
        if (t->kind == IRON_TYPE_PTR) t = t->ptr.pointee;
        else if (t->kind == IRON_TYPE_RC) t = t->rc.inner;
        else if (t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
        else break;
    }
    return t;
}

static const Iron_Field *plain_field(const Iron_Type *t, const char *name) {
    if (!t || t->kind != IRON_TYPE_OBJECT || !name || !object_is_plain_decl(t->object.decl) ||
        t->object.elem || t->object.elem2)
        return NULL;
    for (int i = 0; i < t->object.decl->field_count; i++) {
        const Iron_Field *f = (const Iron_Field *)t->object.decl->fields[i];
        if (f && f->name && strcmp(f->name, name) == 0) return f;
    }
    return NULL;
}

/* The objects `in` may write whole at a place that is not a variable of its
 * own function: the `val` fields of such an object do not stay. */
static void note_writes(Holders *h, IronLIR_Func *fn, IronLIR_Instr *in) {
    switch ((int)in->kind) {
    case IRON_LIR_HEAP_ALLOC:
    case IRON_LIR_ARENA_ALLOC:
    case IRON_LIR_FREE: {
        const Iron_Type *ft = type_behind(in->kind == IRON_LIR_FREE ? value_type(fn, in->free_instr.value)
                                                                    : in->type);
        if (ft && ft->kind == IRON_TYPE_OBJECT && ft->object.decl)
            hmput(h->freed, (const void *)ft->object.decl, true);
        note_replaced(h, ft);
        return;
    }
    case IRON_LIR_STORE:
        if (own_slot(fn, in->store.ptr)) return;
        note_replaced(h, type_behind(value_type(fn, in->store.ptr)));
        return;
    case IRON_LIR_PTR_STORE:
        note_replaced(h, type_behind(value_type(fn, in->ptr_store.fp)));
        return;
    case IRON_LIR_SET_FIELD: {
        const Iron_Type *ot = type_behind(value_type(fn, in->field.object));
        const Iron_Field *f = plain_field(ot, in->field.field);
        note_replaced(h, f ? field_type((const Iron_Node *)f) : value_type(fn, in->field.value));
        return;
    }
    case IRON_LIR_SET_INDEX:
        note_replaced(h, value_type(fn, in->index.value));
        return;
    case IRON_LIR_CALL: {
        /* Code without a body here: what it is given by address. */
        const char *name = callee_name(fn, in);
        IronLIR_Func *cf = name ? find_func(h->module, name) : NULL;
        if (cf && !cf->is_extern && cf->block_count > 0) return;
        for (int i = 0; i < in->call.arg_count; i++) {
            IronLIR_ValueId a = in->call.args[i];
            IronLIR_Instr *d = value_def(fn, a);
            bool glue = name && name[0] == '$';
            if (!arg_by_address(in, i) && !(d && d->kind == IRON_LIR_ALLOCA) && !glue) continue;
            if (own_slot(fn, a)) continue;
            /* (a keep and its end write nothing) */
            if (glue && (strstr(name, "hold") || strstr(name, "pin") || strstr(name, "guard"))) continue;
            note_replaced(h, type_behind(value_type(fn, a)));
        }
        return;
    }
    default: return;
    }
}

static bool holders_replaced(Holders *h, const Iron_ObjectDecl *od) {
    return h->replaced_any || hmgeti(h->replaced, (const void *)od) >= 0;
}

/* Whether what the slot `slot` holds may be a pointer to an object that is
 * freed by a statement and not by the end of the variable. */
static bool slot_may_name_freed(Holders *h, IronLIR_Func *fn, IronLIR_ValueId slot) {
    const Iron_Type *t = type_behind(value_type(fn, slot));
    return !t || (t->kind == IRON_TYPE_OBJECT && hmgeti(h->freed, (const void *)t->object.decl) >= 0);
}

/* The slot of `fn` the address `v` lies in, INVALID behind a handle. */
static IronLIR_ValueId slot_of_address(IronLIR_Func *fn, IronLIR_ValueId v) {
    for (int guard = 0; guard < 64; guard++) {
        IronLIR_Instr *d = value_def(fn, v);
        if (!d) return IRON_LIR_VALUE_INVALID;
        if (d->kind == IRON_LIR_ALLOCA) return v;
        const Iron_Type *t = value_type(fn, v);
        if (guard > 0 && t && (t->kind == IRON_TYPE_RC || t->kind == IRON_TYPE_PTR))
            return IRON_LIR_VALUE_INVALID;
        if (d->kind == IRON_LIR_LOAD) v = d->load.ptr;
        else if (d->kind == IRON_LIR_GET_FIELD) v = d->field.object;
        else if (d->kind == IRON_LIR_GET_INDEX) v = d->index.array;
        else if (d->kind == IRON_LIR_CAST) v = d->cast.value;
        else return IRON_LIR_VALUE_INVALID;
    }
    return IRON_LIR_VALUE_INVALID;
}

/* The slots of `fn` whose address is used by more than loads, stores and
 * calls, and the slots of parameters that are written again. */
static bool *unsteady_slots(IronLIR_Func *fn) {
    size_t n = (size_t)arrlen(fn->value_table);
    bool *out = calloc(n ? n : 1, sizeof *out);
    if (!out) iron_oom_abort("shared_change.c:unsteady_slots");
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->kind == IRON_LIR_STORE) {
                IronLIR_ValueId s = in->store.ptr;
                if (s > (IronLIR_ValueId)fn->param_count && s <= (IronLIR_ValueId)(2 * fn->param_count) &&
                    in->store.value != s - (IronLIR_ValueId)fn->param_count)
                    out[s] = true;
                if (value_def(fn, in->store.value) &&
                    value_def(fn, in->store.value)->kind == IRON_LIR_ALLOCA)
                    out[in->store.value] = true;
                continue;
            }
            if (in->kind == IRON_LIR_CALL) {
                for (int i = 0; i < in->call.arg_count; i++) {
                    IronLIR_ValueId s = slot_of_address(fn, in->call.args[i]);
                    if (s <= (IronLIR_ValueId)(2 * fn->param_count) && s != IRON_LIR_VALUE_INVALID &&
                        (s == in->call.args[i] || arg_by_address(in, i)))
                        out[s] = true;
                }
                continue;
            }
            if (in->kind == IRON_LIR_LOAD || in->kind == IRON_LIR_GET_FIELD ||
                in->kind == IRON_LIR_GET_INDEX || in->kind == IRON_LIR_SET_FIELD ||
                in->kind == IRON_LIR_SET_INDEX)
                continue;
            if (in->kind == IRON_LIR_ADDR_OF) {
                IronLIR_ValueId s = slot_of_address(fn, in->addr_of.target);
                if (s != IRON_LIR_VALUE_INVALID) out[s] = true;
                continue;
            }
            IronLIR_Operands ops = iron_lir_operands(in);
            IronLIR_ValueId o;
            while (iron_lir_next_operand(&ops, &o)) {
                IronLIR_Instr *d = value_def(fn, o);
                if (d && d->kind == IRON_LIR_ALLOCA) out[o] = true;
            }
        }
    return out;
}

static bool type_is_handle(const Iron_Type *t) {
    if (t && t->kind == IRON_TYPE_NULLABLE) t = t->nullable.inner;
    return t && t->kind == IRON_TYPE_RC;
}

/* Whether a value of type `t` has an array in its own bytes: a view of it
 * is a way to the elements that names no slot. */
static bool type_has_inline_array(const Iron_Type *t, Iron_TypeSeen *seen) {
    IRON_TYPE_WALK_START(bool, seen, type_has_inline_array(t, &start));
    if (!t) return true;
    if (!iron_type_enter(seen, t)) return false;
    switch ((int)t->kind) {
    case IRON_TYPE_ARRAY:    return t->array.is_bounded || t->array.size >= 0;
    case IRON_TYPE_NULLABLE: return type_has_inline_array(t->nullable.inner, seen);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || type_has_inline_array(t->tuple.elem_types[i], seen)) return true;
        return false;
    case IRON_TYPE_ENUM:     return !t->enu.decl || t->enu.decl->has_payloads;
    case IRON_TYPE_OBJECT:
        if (!object_is_plain_decl(t->object.decl)) return true;
        for (int i = 0; i < t->object.decl->field_count; i++)
            if (type_has_inline_array(field_type(t->object.decl->fields[i]), seen)) return true;
        return false;
    default: return false;
    }
}

/* Whether the temporary `v` is released, or the slot it was stored in is
 * dropped, after `call` in the same block: it is this function's until then. */
static bool released_after(IronLIR_Func *fn, IronLIR_ValueId v, const IronLIR_Instr *call) {
    IronLIR_ValueId slot = IRON_LIR_VALUE_INVALID;
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        bool after = false;
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in == call) { after = true; continue; }
            if (!after) {
                if (in->kind == IRON_LIR_STORE && in->store.value == v && own_local_slot(fn, in->store.ptr))
                    slot = in->store.ptr;
                else if (in->kind == IRON_LIR_STORE && in->store.ptr == slot)
                    slot = IRON_LIR_VALUE_INVALID;
                continue;
            }
            if (in->kind == IRON_LIR_RC_RELEASE && in->rc_release.target == v) return true;
            if (slot == IRON_LIR_VALUE_INVALID) continue;
            if (in->kind == IRON_LIR_STORE && in->store.ptr == slot) return false;
            const char *name = in->kind == IRON_LIR_CALL ? callee_name(fn, in) : NULL;
            if (name && strcmp(name, "$drop") == 0 && in->call.arg_count == 1 && in->call.args[0] == slot)
                return true;
        }
        if (after) return false;
    }
    return false;
}

/* Whether `slot` is a variable of `fn` that owns its value and that nothing
 * but the statements of `fn` can reach while `call` runs. */
static bool owned_slot_stays(Holders *h, int fi, IronLIR_ValueId slot, const IronLIR_Instr *call) {
    IronLIR_Func *fn = h->module->funcs[fi];
    IronLIR_Instr *d = value_def(fn, slot);
    if (!call || !own_local_slot(fn, slot) || d->round_keep != 0 || d->round_at != -1 ||
        d->alloca.capture != 0 || d->alloca.for_variable || h->unsteady[fi][slot] || slot_may_name_freed(h, fn, slot))
        return false;
    for (int i = 0; i < call->call.arg_count; i++) {
        IronLIR_ValueId a = call->call.args[i];
        if (a != slot && !arg_by_address(call, i)) continue;
        if (slot_of_address(fn, a) == slot) return false;
    }
    return true;
}

/* The parameter `v` is, or is read from the slot of; -1 for anything else. */
static int parameter_of(IronLIR_Func *fn, IronLIR_ValueId v) {
    IronLIR_ValueId n = (IronLIR_ValueId)fn->param_count;
    if (v >= 1 && v <= n) return (int)v - 1;
    IronLIR_Instr *d = value_def(fn, v);
    IronLIR_ValueId s = d && d->kind == IRON_LIR_LOAD ? d->load.ptr : v;
    d = value_def(fn, s);
    if (!d || d->kind != IRON_LIR_ALLOCA || d->alloca.global_name || d->alloca.is_boxed) return -1;
    if (d->alloca.reference_param >= 1 && d->alloca.reference_param <= n)
        return (int)d->alloca.reference_param - 1;
    return s > n && s <= 2 * n ? (int)(s - n) - 1 : -1;
}

/* Whether the value `v` of `fn` keeps what it owns while `call` runs, or for
 * as long as `fn` runs when `call` is NULL:
 *   - a parameter given by value that is held, by `fn` or by its callers;
 *   - a variable of `fn` that owns its value, and that the call is not given
 *     by address;
 *   - a temporary that `fn` releases after the call;
 *   - a `val` field of one of these, in place or behind a handle, where no
 *     object of the type the field is in is ever written whole. */
static bool value_stays(Holders *h, int fi, IronLIR_ValueId v, const IronLIR_Instr *call, int depth) {
    IronLIR_Func *fn = h->module->funcs[fi];
    if (depth > 16 || v == IRON_LIR_VALUE_INVALID) return false;
    int p = parameter_of(fn, v);
    if (p >= 0) {
        IronLIR_ValueId slot = (IronLIR_ValueId)(fn->param_count + p + 1);
        return !param_by_address(fn, p) && fn->param_hold &&
               fn->param_hold[p] != IRON_LIR_PARAM_HOLD_NONE && param_slot_ok(fn, p) &&
               !h->unsteady[fi][slot];
    }
    IronLIR_Instr *d = value_def(fn, v);
    if (!d) return false;
    const Iron_Type *t = value_type(fn, v);
    /* A `val` without a slot, which owns the value it was bound to until its
     * scope ends (round_mark_owned): nothing can write it. */
    if (call && d->kind != IRON_LIR_ALLOCA && d->round_keep == 0 && d->round_at == -1 && type_is_handle(t))
        return true;
    switch ((int)d->kind) {
    case IRON_LIR_CONST_STRING:
    case IRON_LIR_CONST_NULL:
        return true;
    case IRON_LIR_LOAD:
        return owned_slot_stays(h, fi, d->load.ptr, call);
    case IRON_LIR_CALL:
    case IRON_LIR_RC_ALLOC:
    case IRON_LIR_INTERP_STRING:
        return call && released_after(fn, v, call);
    case IRON_LIR_CAST:
        return type_is_handle(t) && type_is_handle(value_type(fn, d->cast.value)) &&
               value_stays(h, fi, d->cast.value, call, depth + 1);
    case IRON_LIR_GET_FIELD: {
        IronLIR_ValueId o = d->field.object;
        const Iron_Type *ot = value_type(fn, o);
        bool behind = ot && ot->kind == IRON_TYPE_RC;
        const Iron_Type *in = behind ? ot->rc.inner : ot;
        const Iron_Field *f = plain_field(in, d->field.field);
        if (!f || f->is_var) return false;
        int q = parameter_of(fn, o);
        if (q >= 0 && !behind && param_by_address(fn, q))
            return h->kept[fi] && h->kept[fi][q] && !holders_replaced(h, in->object.decl);
        if (behind && holders_replaced(h, in->object.decl)) return false;
        IronLIR_Instr *od = value_def(fn, o);
        if (od && od->kind == IRON_LIR_ALLOCA) return owned_slot_stays(h, fi, o, call);
        return value_stays(h, fi, o, call, depth + 1);
    }
    default:
        return false;
    }
}

/* Whether the object argument `i` of `call` is the address of stays where it
 * is while the call runs. Its `val` fields are asked about by type. */
static bool address_stays(Holders *h, int fi, IronLIR_Instr *call, int i, IronLIR_ValueId v, int depth) {
    IronLIR_Func *fn = h->module->funcs[fi];
    const Iron_Type *t = value_type(fn, v);
    if (depth > 16 || !t) return false;
    IronLIR_Instr *d = value_def(fn, v);
    if (t->kind == IRON_TYPE_RC) {
        /* (The emitter keeps a receiver read out of a field or an element
         * for the call, emit_rc_receiver_needs_pin.) */
        if (depth == 0 && i == 0 && call->call.self_by_addr && d &&
            (d->kind == IRON_LIR_GET_FIELD || d->kind == IRON_LIR_GET_INDEX))
            return true;
        return value_stays(h, fi, v, call, 0);
    }
    if (t->kind != IRON_TYPE_OBJECT) return false;
    int q = parameter_of(fn, v);
    if (q >= 0)
        return param_by_address(fn, q) ? h->kept[fi] && h->kept[fi][q] : value_stays(h, fi, v, call, 0);
    if (!d) return false;
    IronLIR_ValueId s = d->kind == IRON_LIR_LOAD ? d->load.ptr : v;
    IronLIR_Instr *sd = value_def(fn, s);
    if (sd && sd->kind == IRON_LIR_ALLOCA)
        return own_local_slot(fn, s) && sd->round_keep == 0 && sd->round_at == -1 &&
               sd->alloca.capture == 0 && !sd->alloca.for_variable && !h->unsteady[fi][s] && !slot_may_name_freed(h, fn, s);
    /* (a field of a plain object: replacing the object notes the types of
     * its fields, which it cannot for a generic one) */
    if (d->kind == IRON_LIR_GET_FIELD &&
        plain_field(type_behind(value_type(fn, d->field.object)), d->field.field))
        return address_stays(h, fi, call, i, d->field.object, depth + 1);
    return false;
}

/* Whether the emitter or the runtime may call `fn` without a call in the
 * module: main, a lifted body, a hook of a type, and a method named like one
 * of an interface (the roots of lir_reach.c, taken by name alone). */
static bool names_method(const char *key, const char *method) {
    size_t n = strlen(key), m = strlen(method);
    return n > m + 1 && key[n - m - 1] == '_' && strcmp(key + n - m, method) == 0;
}

static bool called_unseen(const Iron_Program *program, IronLIR_Func *fn) {
    static const char *const hooks[] = { "drop", "copy", "hash", "equals", "to_string" };
    char key[512], method[256];
    if (fn->dispatch_of || strncmp(fn->name, "__", 2) == 0 || strncmp(fn->name, "lambda_", 7) == 0 ||
        strncmp(fn->name, "spawn_", 6) == 0 || strncmp(fn->name, "parallel_", 9) == 0)
        return true;
    holders_key(fn->name, key, sizeof key);
    if (strcmp(key, "main") == 0) return true;
    for (size_t i = 0; i < sizeof hooks / sizeof hooks[0]; i++)
        if (names_method(key, hooks[i])) return true;
    for (int di = 0; di < program->decl_count; di++) {
        if (!program->decls[di] || program->decls[di]->kind != IRON_NODE_INTERFACE_DECL) continue;
        const Iron_InterfaceDecl *id = (const Iron_InterfaceDecl *)program->decls[di];
        for (int m = 0; m < id->method_count; m++) {
            const Iron_FuncDecl *sig = (const Iron_FuncDecl *)id->method_sigs[m];
            if (sig && sig->name && names_method(key, holders_key(sig->name, method, sizeof method)))
                return true;
        }
    }
    return false;
}

static void holders_scan(Holders *h, int fi) {
    IronLIR_Func *fn = h->module->funcs[fi];
    h->unsteady[fi] = unsteady_slots(fn);
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            note_writes(h, fn, in);
            if (in->kind == IRON_LIR_MAKE_CLOSURE) holders_open(h, in->make_closure.lifted_func_name);
            if (in->kind == IRON_LIR_SPAWN) holders_open(h, in->spawn.lifted_func_name);
            if (in->kind == IRON_LIR_PARALLEL_FOR) holders_open(h, in->parallel_for.chunk_func_name);
            if (in->kind == IRON_LIR_CALL) {
                if (in->call.func_decl) holders_open(h, in->call.func_decl->name);
                else {
                    int cf = holders_find(h, callee_name(fn, in));
                    if (cf >= 0) h->called[cf] = true;
                }
                for (int i = 0; i < in->call.arg_count; i++) {
                    IronLIR_Instr *d = value_def(fn, in->call.args[i]);
                    if (d && d->kind == IRON_LIR_FUNC_REF) holders_open(h, d->func_ref.func_name);
                }
                continue;
            }
            /* A function used as a value. */
            IronLIR_Operands ops = iron_lir_operands(in);
            IronLIR_ValueId o;
            while (iron_lir_next_operand(&ops, &o)) {
                IronLIR_Instr *d = value_def(fn, o);
                if (d && d->kind == IRON_LIR_FUNC_REF) holders_open(h, d->func_ref.func_name);
            }
        }
}

/* Takes back what the calls written in function `fi` do not grant. */
static bool holders_take_back(Holders *h, int fi) {
    IronLIR_Func *fn = h->module->funcs[fi];
    bool changed = false;
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->kind != IRON_LIR_CALL) continue;
            int ci = holders_find(h, callee_name(fn, in));
            if (ci < 0 || !h->given[ci]) continue;
            IronLIR_Func *cf = h->module->funcs[ci];
            for (int p = 0; p < cf->param_count; p++) {
                bool ok = in->call.arg_count == cf->param_count;
                IronLIR_ValueId a = ok ? in->call.args[p] : IRON_LIR_VALUE_INVALID;
                if (h->given[ci][p] &&
                    !(ok && !arg_by_address(in, p) &&
                      iron_type_equals(value_type(fn, a), cf->params[p].type) &&
                      value_stays(h, fi, a, in, 0)))
                    h->given[ci][p] = false, changed = true;
                if (h->kept[ci][p] && !(ok && address_stays(h, fi, in, p, a, 0)))
                    h->kept[ci][p] = false, changed = true;
            }
        }
    return changed;
}

/* A count taken and given back in one block, of a value that stays for as
 * long as the function runs, is taken for nothing.
 *
 * The block is read from its end, so a release goes with the last count taken
 * before it. A count that is not given back here belongs to an object or a
 * list the value was stored in, which gives it back when it is dropped. With
 * such a count before a pair,
 *
 *     retain v    -- owned by the list, given back where the list is freed
 *     free(list)
 *     retain v    -- held for a call
 *     release v
 *
 * the first retain and the release leave the second retain too late: the
 * list has given back a count that nobody took, and v is freed under its
 * owner. */
static void drop_pairs_of_kept(Holders *h, int fi) {
    IronLIR_Func *fn = h->module->funcs[fi];
    for (int bi = 0; bi < fn->block_count; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        for (int ii = blk->instr_count - 1; ii >= 0; ii--) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (in->kind != IRON_LIR_RC_RETAIN || in->rc_retain.for_kept_receiver ||
                !value_stays(h, fi, in->rc_retain.target, NULL, 0))
                continue;
            for (int k = ii + 1; k < blk->instr_count; k++) {
                IronLIR_Instr *rel = blk->instrs[k];
                if (rel->kind != IRON_LIR_RC_RELEASE || rel->rc_release.for_kept_receiver ||
                    rel->rc_release.target != in->rc_retain.target)
                    continue;
                arrdel(blk->instrs, k);
                arrdel(blk->instrs, ii);
                blk->instr_count -= 2;
                break;
            }
        }
    }
}

/* ── What a held lock keeps ─────────────────────────────────────────────── */

static bool calls_guard(IronLIR_Func *fn, IronLIR_Instr *in, const char *what) {
    char name[64] = "Iron_MutexGuard_%s_";
    if (in->kind != IRON_LIR_CALL || in->call.func_decl || in->call.arg_count < 1) return false;
    strcat(name, what);
    const char *called = callee_name(fn, in);
    return called && strcmp(called, name) == 0;
}

static void call_instead(IronLIR_Func *fn, IronLIR_Instr *call, const char *name) {
    IronLIR_Instr *ref = value_def(fn, call->call.func_ptr);
    if (ref && ref->kind == IRON_LIR_FUNC_REF) ref->func_ref.func_name = name;
}

/* A variable `slot` that holds the guard of a lock from its declaration to
 * its unlock, and is given to nothing but the calls of the guard itself: the
 * one store that fills it, or NULL. */
static IronLIR_Instr *guard_of_own(Holders *h, int fi, IronLIR_ValueId slot) {
    IronLIR_Func *fn = h->module->funcs[fi];
    IronLIR_Instr *store = NULL;
    if (!own_local_slot(fn, slot) || value_def(fn, slot)->alloca.capture != 0 || h->unsteady[fi][slot])
        return NULL;
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->kind == IRON_LIR_LOAD && in->load.ptr == slot) continue;
            if (in->kind == IRON_LIR_STORE && in->store.ptr == slot) {
                if (store) return NULL;
                store = in;
                continue;
            }
            IronLIR_Operands ops = iron_lir_operands(in);
            IronLIR_ValueId o;
            for (int k = 0; iron_lir_next_operand(&ops, &o); k++) {
                IronLIR_Instr *d = value_def(fn, o);
                if (o != slot && !(d && d->kind == IRON_LIR_LOAD && d->load.ptr == slot)) continue;
                bool own = k == 1 && (calls_guard(fn, in, "get") || calls_guard(fn, in, "lent_get") ||
                                      calls_guard(fn, in, "set") || calls_guard(fn, in, "unlock") ||
                                      calls_guard(fn, in, "lent_unlock"));
                if (!own) return NULL;
            }
        }
    return store;
}

/* The handle that `get` reads is the one the lock protects, which only a
 * `set` of the guard replaces: when it is let go in the same block, before
 * the guard is used again, it takes no count. */
static void lend_from_guard(IronLIR_Func *fn, IronLIR_Block *blk, int at, IronLIR_ValueId slot) {
    IronLIR_Instr *get = blk->instrs[at];
    if (!type_is_handle(get->type)) return;
    for (int k = at + 1; k < blk->instr_count; k++) {
        IronLIR_Instr *in = blk->instrs[k];
        if (in->kind == IRON_LIR_RC_RELEASE && in->rc_release.target == get->id) {
            call_instead(fn, get, "Iron_MutexGuard_%s_lent_get");
            arrdel(blk->instrs, k);
            blk->instr_count--;
            return;
        }
        if (in->kind != IRON_LIR_CALL) continue;
        for (int i = 0; i < in->call.arg_count; i++) {
            IronLIR_Instr *d = value_def(fn, in->call.args[i]);
            if (in->call.args[i] == slot || (d && d->kind == IRON_LIR_LOAD && d->load.ptr == slot)) return;
        }
    }
}

/* The guard of a lock counts the lock, so that it can be unlocked when
 * nothing else keeps it, and what `get` gives out is counted. Neither is
 * needed where the lock is a `val` field of an object that stays for as long
 * as the function runs, and for a handle read under the lock. */
static void lend_locks(Holders *h, int fi) {
    IronLIR_Func *fn = h->module->funcs[fi];
    for (int bi = 0; bi < fn->block_count; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
            IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
            if (in->kind == IRON_LIR_STORE) {
                IronLIR_Instr *lock = value_def(fn, in->store.value);
                if (!lock || !calls_guard(fn, lock, "lock") || guard_of_own(h, fi, in->store.ptr) != in ||
                    !value_stays(h, fi, lock->call.args[0], NULL, 0))
                    continue;
                call_instead(fn, lock, "Iron_MutexGuard_%s_lent_lock");
                for (int b = 0; b < fn->block_count; b++)
                    for (int i = 0; i < fn->blocks[b]->instr_count; i++) {
                        IronLIR_Instr *u = fn->blocks[b]->instrs[i];
                        if (calls_guard(fn, u, "unlock") && u->call.args[0] == in->store.ptr)
                            call_instead(fn, u, "Iron_MutexGuard_%s_lent_unlock");
                    }
            }
            if (calls_guard(fn, in, "get")) {
                IronLIR_Instr *d = value_def(fn, in->call.args[0]);
                IronLIR_ValueId slot = d && d->kind == IRON_LIR_LOAD ? d->load.ptr : in->call.args[0];
                IronLIR_Instr *store = value_def(fn, slot) ? guard_of_own(h, fi, slot) : NULL;
                if (store) lend_from_guard(fn, fn->blocks[bi], ii, slot);
            }
        }
}

/* Marks the parameters every caller holds (IRON_LIR_PARAM_HOLD_GIVEN). The
 * parameters each function is to hold are decided by now. */
static void mark_held_by_callers(IronLIR_Module *module, const Iron_Program *program) {
    /* A library is called by programs this build does not see. */
    if (!program || iron_lir_archive_abi()) return;
    int n = module->func_count;
    Holders h = { 0 };
    h.module = module;
    h.open = calloc((size_t)n, sizeof *h.open);
    h.called = calloc((size_t)n, sizeof *h.called);
    h.given = calloc((size_t)n, sizeof *h.given);
    h.kept = calloc((size_t)n, sizeof *h.kept);
    h.unsteady = calloc((size_t)n, sizeof *h.unsteady);
    if (!h.open || !h.called || !h.given || !h.kept || !h.unsteady)
        iron_oom_abort("shared_change.c:mark_held_by_callers");
    sh_new_strdup(h.by_name);
    for (int fi = 0; fi < n; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        char buf[512];
        if (!fn->name) { h.open[fi] = true; continue; }
        ptrdiff_t i = shgeti(h.by_name, holders_key(fn->name, buf, sizeof buf));
        if (i >= 0) {
            h.open[fi] = true;
            if (h.by_name[i].value >= 0) h.open[h.by_name[i].value] = true;
            h.by_name[i].value = -1;
        } else {
            shput(h.by_name, buf, fi);
        }
        if (fn->is_extern || fn->is_library_decl || fn->block_count == 0) h.open[fi] = true;
    }
    for (int fi = 0; fi < n; fi++)
        if (module->funcs[fi]->block_count > 0) holders_scan(&h, fi);
    for (int fi = 0; fi < n; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (h.open[fi] || !h.called[fi] || fn->param_count == 0 || called_unseen(program, fn)) continue;
        h.given[fi] = calloc((size_t)fn->param_count, sizeof **h.given);
        h.kept[fi] = calloc((size_t)fn->param_count, sizeof **h.kept);
        if (!h.given[fi] || !h.kept[fi]) iron_oom_abort("shared_change.c:mark_held_by_callers");
        for (int p = 0; p < fn->param_count; p++) {
            const Iron_Type *t = fn->params[p].type;
            if (param_by_address(fn, p))
                h.kept[fi][p] = t && t->kind == IRON_TYPE_OBJECT && object_is_plain_decl(t->object.decl) &&
                                !t->object.elem && !t->object.elem2;
            else if (fn->param_hold && fn->param_hold[p] != IRON_LIR_PARAM_HOLD_NONE)
                h.given[fi][p] = param_slot_ok(fn, p) && !type_has_inline_array(t, 0) &&
                                 !iron_lir_type_holds_iface(t, 0) &&
                                 !h.unsteady[fi][fn->param_count + p + 1];
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (int fi = 0; fi < n; fi++)
            if (module->funcs[fi]->block_count > 0 && holders_take_back(&h, fi)) changed = true;
    }
    for (int fi = 0; fi < n; fi++)
        if (module->funcs[fi]->block_count > 0) {
            drop_pairs_of_kept(&h, fi);
            lend_locks(&h, fi);
        }
    for (int fi = 0; fi < n; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        for (int p = 0; h.given[fi] && p < fn->param_count; p++) {
            const Iron_Type *t = fn->params[p].type;
            bool kept = h.kept[fi][p] && !holders_replaced(&h, t->object.decl);
            if (!h.given[fi][p] && !kept) continue;
            if (!fn->param_hold) {
                fn->param_hold = iron_arena_alloc(fn->arena, (size_t)fn->param_count, 1);
                if (!fn->param_hold) iron_oom_abort("shared_change.c:mark_held_by_callers");
                memset(fn->param_hold, 0, (size_t)fn->param_count);
            }
            fn->param_hold[p] = IRON_LIR_PARAM_HOLD_GIVEN;
        }
        free(h.given[fi]);
        free(h.kept[fi]);
        free(h.unsteady[fi]);
    }
    shfree(h.by_name);
    hmfree(h.replaced);
    hmfree(h.freed);
    free(h.open);
    free(h.called);
    free(h.given);
    free(h.kept);
    free(h.unsteady);
}

/* Whether `fn` holds parameter `p` itself: a caller may not. */
static bool holds_for_body(const IronLIR_Func *fn, int p) {
    return fn->param_hold[p] == IRON_LIR_PARAM_HOLD_RC || fn->param_hold[p] == IRON_LIR_PARAM_HOLD_COPY;
}

bool iron_lir_callee_hold_stays(IronLIR_Module *module, IronLIR_Func *fn, const IronLIR_Instr *in,
                                IronLIR_CalleeHolds *t) {
    if (!t->computed) {
        t->map = iron_lir_shared_change_compute(module);
        t->computed = true;
    }
    if (iron_lir_shared_change_lookup(t->map, in->call.hold_for)) return true;
    IronLIR_Instr *slot = in->call.arg_count == 1 ? value_def(fn, in->call.args[0]) : NULL;
    if (!slot || slot->kind != IRON_LIR_ALLOCA) return false;
    if (iron_lir_type_holds_iface(slot->alloca.alloc_type, 0)) {
        if (!t->written) t->written = iron_lir_implementor_write_compute(module);
        if (iron_lir_shared_change_lookup(t->written, in->call.hold_for)) return true;
    }
    /* A copy of a value that shares the elements of a list or the cell of a
     * `Box` with the place it was read from (an array of values that own
     * lists): the callee that writes a number there would read it back
     * through the bytes it was given (#2876), so the copy stays by the
     * table of writes too. */
    if (!iron_lir_lent_shares_elements(module, slot->alloca.alloc_type)) return false;
    if (!t->writes) t->writes = iron_lir_shared_bytes_compute(module);
    /* (a callee with a `var` parameter may write through it what the table
     * leaves to its caller) */
    IronLIR_Func *hf = find_func(module, in->call.hold_for);
    if (!hf || iron_lir_shared_change_lookup(t->writes, in->call.hold_for)) return true;
    for (int vp = 0; hf->param_is_var && vp < hf->param_count; vp++)
        if (hf->param_is_var[vp]) return true;
    return false;
}

void iron_lir_callee_holds_free(IronLIR_CalleeHolds *t) {
    iron_lir_shared_change_free(t->map);
    iron_lir_shared_change_free(t->writes);
    iron_lir_shared_change_free(t->written);
    memset(t, 0, sizeof(*t));
}

int iron_lir_hold_lent_params(IronLIR_Module *module, const Iron_Program *program) {
    if (!module) return 0;
    IronLIR_SharedChangeEntry *map = NULL;
    /* An interface value in the held one: its implementor may lie behind a
     * pointer, and is then read where it lies without the copy, so a number
     * written into an implementor keeps the copy too (#2490). */
    IronLIR_SharedChangeEntry *written = NULL;
    bool computed = false, wanted = false;
    int held = 0;
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || !fn->param_hold || !fn->name) continue;
        bool any = false;
        for (int p = 0; p < fn->param_count; p++)
            if (fn->param_hold[p] != IRON_LIR_PARAM_HOLD_NONE) any = true;
        if (!any) continue;
        if (!computed) {
            map = iron_lir_shared_change_compute(module);
            computed = true;
        }
        if (!iron_lir_shared_change_lookup(map, fn->name)) {
            any = false;
            for (int p = 0; p < fn->param_count; p++) {
                if (fn->param_hold[p] == IRON_LIR_PARAM_HOLD_NONE) continue;
                if (iron_lir_type_holds_iface(fn->params[p].type, 0)) {
                    if (!written) written = iron_lir_implementor_write_compute(module);
                    if (iron_lir_shared_change_lookup(written, fn->name)) {
                        any = true;
                        continue;
                    }
                }
                fn->param_hold[p] = IRON_LIR_PARAM_HOLD_NONE;
            }
            if (!any) continue;
        } else {
            for (int p = 0; p < fn->param_count; p++)
                if (fn->param_hold[p] != IRON_LIR_PARAM_HOLD_NONE &&
                    !iron_lir_type_holds_iface(fn->params[p].type, 0) &&
                    !param_read_after_change(module, fn, p, map))
                    fn->param_hold[p] = IRON_LIR_PARAM_HOLD_NONE;
        }
        for (int p = 0; p < fn->param_count; p++) {
            /* The body reads the parameter itself, and the copy is made in
             * the parameter's slot: that is one value only when the copy
             * leaves the value as it was. */
            if (fn->param_hold[p] == IRON_LIR_PARAM_HOLD_COPY &&
                (!param_slot_ok(fn, p) || !copy_keeps_value(module, fn->params[p].type, 0)))
                fn->param_hold[p] = IRON_LIR_PARAM_HOLD_NONE;
            if (fn->param_hold[p] != IRON_LIR_PARAM_HOLD_NONE) wanted = true;
        }
    }
    if (wanted) mark_held_by_callers(module, program);
    for (int fi = 0; wanted && fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || !fn->param_hold || !fn->name) continue;
        IronLIR_Block *entry = fn->blocks[0];
        /* After the stores that fill the parameters' slots. */
        int at = 0;
        for (int ii = 0; ii < entry->instr_count; ii++) {
            IronLIR_Instr *in = entry->instrs[ii];
            if (in->kind == IRON_LIR_STORE && in->store.value >= 1 &&
                in->store.value <= (IronLIR_ValueId)fn->param_count &&
                in->store.ptr == in->store.value + (IronLIR_ValueId)fn->param_count)
                at = ii + 1;
        }
        for (int p = 0; p < fn->param_count; p++) {
            if (!holds_for_body(fn, p)) continue;
            int before = entry->instr_count;
            emit_hold(fn, entry, p, false);
            int added = entry->instr_count - before;
            move_appended(entry, before, at);
            at += added;
            held++;
        }
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                if (blk->instrs[ii]->kind != IRON_LIR_RETURN) continue;
                int before = blk->instr_count;
                /* Released in the reverse of the order they were held. */
                for (int p = fn->param_count - 1; p >= 0; p--)
                    if (holds_for_body(fn, p)) emit_hold(fn, blk, p, true);
                int added = blk->instr_count - before;
                move_appended(blk, before, ii);
                ii += added;
            }
        }
    }
    /* The copies made at a call for the callee's sake (#2050). */
    IronLIR_CalleeHolds tables = { map, NULL, written, computed };
    for (int fi = 0; module->has_callee_holds && fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0) continue;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            int kept = 0;
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_CALL && in->call.hold_for &&
                    !iron_lir_callee_hold_stays(module, fn, in, &tables))
                    continue;
                blk->instrs[kept++] = in;
            }
            if (kept != blk->instr_count) {
                arrsetlen(blk->instrs, kept);
                blk->instr_count = kept;
            }
        }
    }
    iron_lir_callee_holds_free(&tables);
    return held;
}
