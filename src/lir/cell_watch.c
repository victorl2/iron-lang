/* cell_watch.c: a function whose receiver or `var` parameter lies in a `Box`
 * that is freed while the function runs (#4368).
 *
 * `g.unwrap().own(1)` and `bump(g.unwrap().r)` give the callee an address in
 * the cell of `g`. Nothing keeps the `Box` for the length of the call: a pin
 * would stop a method that frees its own `Box` as the last thing it does
 * (`func close() { g.free() }`), which is correct, and would cost every call.
 * So the callee asks, and only where it can matter: it notes the address
 * (`$cell_watch`, IronCellWatch in iron_runtime.h) while it runs what may
 * free a `Box` whose cell can hold a value of the parameter's type, if it
 * uses the address afterwards, and stops at that use if the `Box` is gone
 * (`$cell_watch_use`). The callee does not know whether it was given an
 * address in a `Box`, so the way the caller reached it makes no difference.
 *
 * A note is open from the first thing that may free the `Box`, starts a task
 * or waits for one, until the function returns (`$cell_watch_end`): a task may
 * free the `Box` at any moment in between. That the memory went stays in it.
 *
 * A lambda that captured the receiver or a `var` parameter has the same
 * address in its environment and is asked the same; in the function around it,
 * a use of the function value is a use of the place.
 *
 * Runs after the passes that decide what is kept and pinned and before
 * any function is inlined (the inliner takes no function with a parameter
 * given by address). A function that has its notes is left as it is. */

#include "lir/lir_optimize.h"
#include "lir/shared_change.h"
#include "parser/ast.h"
#include "vendor/stb_ds.h"

#include <stdlib.h>
#include <string.h>

static const char *glue_name(IronLIR_Func *fn, const IronLIR_Instr *in) {
    if (in->kind != IRON_LIR_CALL || in->call.func_decl) return NULL;
    IronLIR_ValueId f = in->call.func_ptr;
    const IronLIR_Instr *d = f != IRON_LIR_VALUE_INVALID && f < (IronLIR_ValueId)arrlen(fn->value_table)
                             ? fn->value_table[f] : NULL;
    return d && d->kind == IRON_LIR_FUNC_REF ? d->func_ref.func_name : NULL;
}

/* The end of a keep, a pin or a guard: it knows the place by its address or
 * by what it noted at the start, and reads nothing there. */
static bool ends_a_hold(const char *name) {
    static const char *const ends[] = { "$iter_unpin", "$hold_unpin", "$hold_elem_end", "$lent_unpin",
                                        "$lent_unpin_round", "$loop_unpin_at", "$loop_unpin_rest",
                                        "$lent_unguard", "$match_unhold", "$parts_unhold", "$round_unhold",
                                        "$round_unguard", "$view_unkeep", "$view_unpin", "$loop_unguard",
                                        "$arena_unkeep", "$match_unalias", "$match_unview" };
    for (size_t i = 0; name && i < sizeof ends / sizeof ends[0]; i++)
        if (strcmp(name, ends[i]) == 0) return true;
    return false;
}

/* Whether a value of type `t` shares memory with the place it was read from:
 * read and not copied, it is good only as long as the place is. Any other is
 * whole in the bytes that were read (a number, an object, an enum, an optional
 * or a tuple of them), and the C that reads it makes a variable of it. */
static bool shares_memory(const Iron_Type *t, int *budget) {
    if (!t || --*budget < 0) return true;     /* (a type that holds itself has it in a cell) */
    if (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL || t->kind == IRON_TYPE_NULL ||
        t->kind == IRON_TYPE_SIMD)
        return false;
    switch ((int)t->kind) {
    case IRON_TYPE_NULLABLE:
        return shares_memory(t->nullable.inner, budget);
    case IRON_TYPE_TUPLE:
        for (int i = 0; i < t->tuple.elem_count; i++)
            if (!t->tuple.elem_types || shares_memory(t->tuple.elem_types[i], budget)) return true;
        return false;
    case IRON_TYPE_ARRAY:
        return (t->array.size < 0 && !t->array.is_bounded) || shares_memory(t->array.elem, budget);
    case IRON_TYPE_ENUM: {
        const Iron_EnumDecl *ed = t->enu.decl;
        if (!ed) return true;
        if (!ed->has_payloads) return false;
        if (!t->enu.variant_payload_types) return true;
        for (int j = 0; j < ed->variant_count; j++) {
            const Iron_EnumVariant *ev = (const Iron_EnumVariant *)ed->variants[j];
            if (!ev || (ev->payload_count > 0 && !t->enu.variant_payload_types[j])) return true;
            for (int k = 0; k < ev->payload_count; k++)
                if (shares_memory(t->enu.variant_payload_types[j][k], budget)) return true;
        }
        return false;
    }
    case IRON_TYPE_OBJECT: {
        const Iron_ObjectDecl *od = t->object.decl;
        if (!od || t->object.elem || t->object.elem2 || od->field_count == 0) return true;
        for (int i = 0; i < od->field_count; i++) {
            const Iron_Node *f = od->fields[i];
            if (!f || f->kind != IRON_NODE_FIELD || shares_memory(((const Iron_Field *)f)->resolved_type, budget)) return true;
        }
        return false;
    }
    default:
        return true;
    }
}

/* What a value has to do with the place that is asked about. */
enum { AT = 1,      /* it is the place or a part of it, for who takes its address */
       READS = 2 }; /* it shares memory with the place, so that its use reads there */

static bool same_root(const IronLIR_Func *fn, const IronLIR_Instr *in, IronLIR_ValueId root) {
    const IronLIR_Instr *r = root > (IronLIR_ValueId)fn->param_count ? fn->value_table[root] : NULL;
    return r && in->kind == IRON_LIR_ALLOCA && r->kind == IRON_LIR_ALLOCA && r->alloca.capture > 0 &&
           in->alloca.capture == r->alloca.capture;
}

static void mark_places(IronLIR_Func *fn, IronLIR_ValueId root, unsigned char *place, IronLIR_ValueId count) {
    memset(place, 0, (size_t)count);
    place[root] = AT | READS;
    for (bool more = true; more;) {
        more = false;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                if (in->kind == IRON_LIR_STORE && in->store.ptr < count && !place[in->store.ptr]) {
                    /* The slot of a receiver stands for the receiver, and a
                     * function value that captured the place has its address. */
                    const IronLIR_Instr *vd = in->store.value < count ? fn->value_table[in->store.value] : NULL;
                    bool own = bi == 0 && in->store.value == root;
                    bool closure = vd && place[in->store.value] && in->store.value != root && vd->type &&
                                   vd->type->kind == IRON_TYPE_FUNC && vd->kind == IRON_LIR_MAKE_CLOSURE;
                    if (own || closure) {
                        place[in->store.ptr] = AT | READS;
                        more = true;
                    }
                }
                if (in->id == IRON_LIR_VALUE_INVALID || in->id >= count || place[in->id]) continue;
                IronLIR_ValueId of = IRON_LIR_VALUE_INVALID;
                switch ((int)in->kind) {
                case IRON_LIR_ALLOCA:    of = same_root(fn, in, root) ? root : in->alloca.reference_param; break;
                case IRON_LIR_LOAD:      of = in->load.ptr; break;
                case IRON_LIR_GET_FIELD: of = in->field.object; break;
                case IRON_LIR_GET_INDEX: of = in->index.array; break;
                case IRON_LIR_CAST:      of = in->cast.value; break;
                case IRON_LIR_ADDR_OF:   of = in->addr_of.target; break;
                case IRON_LIR_MAKE_CLOSURE: {
                    IronLIR_Operands ops = iron_lir_operands(in);
                    /* (A `val` is captured as the value it has.) */
                    for (int i = 0; i < ops.remaining; i++) {
                        const Iron_CaptureEntry *cap = in->make_closure.capture_metadata
                                                       ? &in->make_closure.capture_metadata[i] : NULL;
                        bool lent = !cap || cap->is_mutable || cap->is_borrowed;
                        if (ops.tail[i] < count && (place[ops.tail[i]] & (lent ? AT : READS))) of = ops.tail[i];
                    }
                    break;
                }
                default: break;
                }
                if (of == IRON_LIR_VALUE_INVALID || of >= count || !place[of]) continue;
                int budget = 500;
                bool reads = in->kind == IRON_LIR_ALLOCA || shares_memory(in->type, &budget);
                place[in->id] = (unsigned char)(AT | (reads ? READS : 0));
                more = true;
            }
        }
    }
}

/* Whether the callee is given argument `i` by its address. */
static bool by_address(IronLIR_Module *module, IronLIR_Func *fn, const IronLIR_Instr *in, int i, const char *glue) {
    if (glue && glue[0] == '$') return true;
    if ((i == 0 && in->call.self_by_addr) || (in->call.args_by_addr && in->call.args_by_addr[i]) ||
        (in->call.var_scopes && in->call.var_scopes[i] >= 0))
        return true;
    const char *name = in->call.func_decl ? in->call.func_decl->name : glue_name(fn, in);
    const IronLIR_Func *cf = name ? iron_lir_module_find_func(module, name) : NULL;
    return cf && i < cf->param_count && ((cf->param_is_var && cf->param_is_var[i]) ||
                                         (i == 0 && cf->is_mut_receiver_method));
}

/* Whether `in` reads or writes the place, or hands its address on. */
static bool uses_place(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_Instr *in, IronLIR_ValueId root,
                       const unsigned char *place, IronLIR_ValueId count) {
#define HAS(v, bits) ((v) != IRON_LIR_VALUE_INVALID && (v) < count && (place[v] & (bits)))
    switch ((int)in->kind) {
    case IRON_LIR_ALLOCA:
    case IRON_LIR_PHI:
    case IRON_LIR_MAKE_CLOSURE:     /* (takes the address along) */
        return false;
    case IRON_LIR_STORE: {
        if (in->store.value == root || (HAS(in->store.ptr, AT) && HAS(in->store.value, AT) &&
                                        fn->value_table[in->store.value]->kind == IRON_LIR_MAKE_CLOSURE))
            return false;
        return HAS(in->store.ptr, AT) || HAS(in->store.value, READS);
    }
    case IRON_LIR_SET_FIELD:
        return HAS(in->field.object, AT) || HAS(in->field.value, READS);
    case IRON_LIR_SET_INDEX:
        return HAS(in->index.array, AT) || HAS(in->index.value, READS);
    case IRON_LIR_ADDR_OF:
        return HAS(in->addr_of.target, AT);
    case IRON_LIR_CALL: {
        const char *glue = glue_name(fn, in);
        if (ends_a_hold(glue)) return false;
        if (!in->call.func_decl && HAS(in->call.func_ptr, READS)) return true;
        /* (The end of a function value that captured the place, or its copy.) */
        if (glue && glue[0] == '$' && in->call.arg_count == 1 && HAS(in->call.args[0], AT)) {
            const IronLIR_Instr *slot = fn->value_table[in->call.args[0]];
            if (in->call.args[0] != root && slot && slot->kind == IRON_LIR_ALLOCA && !slot->alloca.reference_param &&
                !slot->alloca.capture && slot->alloca.alloc_type && slot->alloca.alloc_type->kind == IRON_TYPE_FUNC)
                return false;
        }
        for (int i = 0; i < in->call.arg_count; i++)
            if (HAS(in->call.args[i], by_address(module, fn, in, i, glue) ? AT : READS)) return true;
        return false;
    }
    default: {
        IronLIR_Operands ops = iron_lir_operands(in);
        for (int i = 0; i < ops.count; i++)
            if (HAS(ops.fixed[i], READS)) return true;
        for (int i = 0; i < ops.remaining; i++)
            if (HAS(ops.tail[i], READS)) return true;
        return false;
    }
    }
#undef HAS
}

static int block_at(IronLIR_Func *fn, IronLIR_BlockId id) {
    for (int i = 0; i < fn->block_count; i++)
        if (fn->blocks[i]->id == id) return i;
    return -1;
}

/* The blocks control may go to from the end of `blk`, as indices; true when
 * the terminator is one this does not know (every block then). */
static bool successors(IronLIR_Func *fn, IronLIR_Block *blk, int **out) {
    arrsetlen(*out, 0);
    IronLIR_Instr *t = blk->instr_count > 0 ? blk->instrs[blk->instr_count - 1] : NULL;
    if (!t) return true;
    switch ((int)t->kind) {
    case IRON_LIR_RETURN:
        return false;
    case IRON_LIR_JUMP:
        arrput(*out, block_at(fn, t->jump.target));
        return false;
    case IRON_LIR_BRANCH:
        arrput(*out, block_at(fn, t->branch.then_block));
        arrput(*out, block_at(fn, t->branch.else_block));
        return false;
    case IRON_LIR_SWITCH:
        arrput(*out, block_at(fn, t->sw.default_block));
        for (int i = 0; i < t->sw.case_count; i++) arrput(*out, block_at(fn, t->sw.case_blocks[i]));
        return false;
    default:
        return true;
    }
}

/* Put a call of the glue `name` on parameter `p` at `at` of `blk`. */
static void put_glue(IronLIR_Func *fn, IronLIR_Block *blk, int at, const char *name, IronLIR_ValueId p,
                     Iron_Span span) {
    int before = blk->instr_count;
    arrsetlen(blk->instrs, before);     /* (a pass may have left more there) */
    IronLIR_Instr *ref = iron_lir_func_ref(fn, blk, name, NULL, span);
    IronLIR_ValueId args[1] = { p };
    IronLIR_Instr *call = iron_lir_call(fn, blk, NULL, ref->id, args, 1, NULL, span);
    call->call.self_by_addr = true;
    memmove(&blk->instrs[at + 2], &blk->instrs[at], (size_t)(before - at) * sizeof(*blk->instrs));
    blk->instrs[at] = ref;
    blk->instrs[at + 1] = call;
}

/* Note the place `p` of `fn`, of type `t`, where that is needed: a parameter,
 * or the slot of what a lambda captured. */
static bool watch_place(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_ValueId p, const Iron_Type *t,
                        IronLIR_SharedChangeEntry *map) {
    IronLIR_ValueId count = (IronLIR_ValueId)arrlen(fn->value_table);
    if (p >= count) return false;
    int n = fn->block_count;
    enum { USES = 1, FREES = 2 };
    unsigned char **what = calloc((size_t)n, sizeof(*what));
    unsigned char *place = calloc((size_t)count, 1);
    bool *live = calloc((size_t)n, sizeof(*live));       /* the place may be used from the start of the block on */
    bool *gone = calloc((size_t)n, sizeof(*gone));       /* it may be gone at the start of the block */
    if (!what || !place || !live || !gone) iron_oom_abort("cell_watch.c");
    mark_places(fn, p, place, count);
    bool frees = false, done = false;
    for (int bi = 0; bi < n; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        what[bi] = calloc((size_t)blk->instr_count + 1, 1);
        if (!what[bi]) iron_oom_abort("cell_watch.c");
        for (int ii = 0; ii < blk->instr_count; ii++) {
            IronLIR_Instr *in = blk->instrs[ii];
            if (iron_lir_instr_releases_cell(module, fn, in, t, map)) { what[bi][ii] |= FREES; frees = true; }
        }
    }
    if (!frees) goto out;
    for (int bi = 0; bi < n; bi++)
        for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++)
            if (uses_place(module, fn, fn->blocks[bi]->instrs[ii], p, place, count)) what[bi][ii] |= USES;

    int *succ = NULL;
    for (bool more = true; more;) {
        more = false;
        for (int bi = n - 1; bi >= 0; bi--) {
            if (live[bi]) continue;
            bool l = false;
            for (int ii = 0; ii < fn->blocks[bi]->instr_count && !l; ii++) l = what[bi][ii] & USES;
            if (!l) l = successors(fn, fn->blocks[bi], &succ);
            for (ptrdiff_t k = 0; k < arrlen(succ) && !l; k++) l = succ[k] < 0 || live[succ[k]];
            if (l) live[bi] = more = true;
        }
    }
    for (bool more = true; more;) {
        more = false;
        for (int bi = 0; bi < n; bi++) {
            bool g = gone[bi];
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                if (what[bi][ii] & USES) g = false;
                if (what[bi][ii] & FREES) g = true;
            }
            if (!g) continue;
            bool all = successors(fn, fn->blocks[bi], &succ);
            for (ptrdiff_t k = 0; k < (all ? n : arrlen(succ)); k++) {
                int s = all ? (int)k : succ[k];
                if (s >= 0 && !gone[s]) gone[s] = more = true;
            }
        }
    }
    for (int bi = 0; bi < n; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        int had = blk->instr_count;
        bool after = successors(fn, blk, &succ);
        for (ptrdiff_t k = 0; k < arrlen(succ) && !after; k++) after = succ[k] < 0 || live[succ[k]];
        /* Whether the place is used after each instruction. */
        unsigned char *w = what[bi];
        enum { LATER = 4 };
        for (int ii = had - 1; ii >= 0; ii--) {
            if (after) w[ii] |= LATER;
            if (w[ii] & USES) after = true;
        }
        bool g = gone[bi];
        int at = 0;
        for (int ii = 0; ii < had; ii++, at++) {
            IronLIR_Instr *in = blk->instrs[at];
            if ((w[ii] & USES) && g) {
                put_glue(fn, blk, at, "$cell_watch_use", p, in->span);
                at += 2;
                g = false;
            }
            if (!(w[ii] & FREES)) continue;
            g = true;
            if (!(w[ii] & LATER)) continue;
            put_glue(fn, blk, at, "$cell_watch", p, in->span);
            at += 2;
            done = true;
        }
    }
    for (int bi = 0; done && bi < n; bi++) {
        IronLIR_Block *blk = fn->blocks[bi];
        IronLIR_Instr *t = blk->instr_count > 0 ? blk->instrs[blk->instr_count - 1] : NULL;
        if (t && t->kind == IRON_LIR_RETURN) put_glue(fn, blk, blk->instr_count - 1, "$cell_watch_end", p, t->span);
    }
    arrfree(succ);
out:
    for (int bi = 0; bi < n; bi++) free(what[bi]);
    free(what);
    free(place);
    free(live);
    free(gone);
    return done;
}

typedef struct { const Iron_Type *type; IronLIR_SharedChangeEntry *map; bool any; } CellTable;

/* The types of what the boxes of the program hold. A box is made by
 * `Iron_Box_<T>_new`; a library makes its own, so beside one any type may be
 * in a box (`*unknown`). */
static const Iron_Type **box_types(IronLIR_Module *module, bool *unknown) {
    const Iron_Type **types = NULL;
    *unknown = iron_lir_archive_abi();
    for (int fi = 0; fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_library_decl) *unknown = true;
        if (fn->is_extern) continue;
        for (int bi = 0; bi < fn->block_count; bi++)
            for (int ii = 0; ii < fn->blocks[bi]->instr_count; ii++) {
                IronLIR_Instr *in = fn->blocks[bi]->instrs[ii];
                const char *name = glue_name(fn, in);
                size_t len = name ? strlen(name) : 0;
                if (len < 13 || strncmp(name, "Iron_Box_", 9) != 0 || strcmp(name + len - 4, "_new") != 0) continue;
                const Iron_Type *t = in->type;
                if (t && t->kind == IRON_TYPE_OBJECT && t->object.elem) arrput(types, t->object.elem);
                else *unknown = true;
            }
    }
    return types;
}

/* The table for places of type `t`, or NULL where no `Box` can hold one. */
static CellTable *table_of(IronLIR_Module *module, CellTable **tables, const Iron_Type **types, bool unknown,
                           const Iron_Type *t) {
    for (ptrdiff_t at = 0; at < arrlen(*tables); at++)
        if ((*tables)[at].type == t || (t && (*tables)[at].type && iron_type_equals((*tables)[at].type, t)))
            return (*tables)[at].any ? &(*tables)[at] : NULL;
    CellTable made = { t, NULL, unknown };
    for (ptrdiff_t k = 0; k < arrlen(types) && !made.any; k++) made.any = iron_lir_type_holds_in_place(types[k], t);
    if (made.any) made.map = iron_lir_cells_change_compute(module, t);
    arrput(*tables, made);
    return made.any ? &(*tables)[arrlen(*tables) - 1] : NULL;
}

void iron_lir_watch_cells(IronLIR_Module *module) {
    if (!module) return;
    bool unknown = false;
    const Iron_Type **types = box_types(module, &unknown);
    CellTable *tables = NULL;
    for (int fi = 0; (unknown || arrlen(types) > 0) && fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || arrlen(fn->watched) > 0) continue;
        for (int i = 0; i < fn->param_count; i++) {
            if (!(i == 0 && fn->is_mut_receiver_method) && !(fn->param_is_var && fn->param_is_var[i])) continue;
            const Iron_Type *t = fn->params[i].type;
            if (t && t->kind == IRON_TYPE_PTR && i == 0 && fn->is_mut_receiver_method) t = t->ptr.pointee;
            CellTable *table = table_of(module, &tables, types, unknown, t);
            if (table && watch_place(module, fn, (IronLIR_ValueId)(i + 1), t, table->map))
                arrput(fn->watched, (IronLIR_ValueId)(i + 1));
        }
        /* What a lambda or the body of a task captured by its address. */
        bool *seen = fn->capture_count > 0 ? calloc((size_t)fn->capture_count, sizeof(*seen)) : NULL;
        for (ptrdiff_t v = fn->param_count + 1, had = arrlen(fn->value_table); seen && v < had; v++) {
            const IronLIR_Instr *slot = fn->value_table[v];
            const Iron_CaptureEntry *cap = iron_lir_slot_capture(fn, slot);
            if (!cap || !(cap->is_mutable || cap->is_borrowed) || seen[slot->alloca.capture - 1]) continue;
            seen[slot->alloca.capture - 1] = true;
            const Iron_Type *t = slot->alloca.alloc_type;
            CellTable *table = table_of(module, &tables, types, unknown, t);
            if (table && watch_place(module, fn, (IronLIR_ValueId)v, t, table->map))
                arrput(fn->watched, (IronLIR_ValueId)v);
        }
        free(seen);
    }
    for (ptrdiff_t i = 0; i < arrlen(tables); i++) iron_lir_shared_change_free(tables[i].map);
    arrfree(tables);
    arrfree(types);
}
