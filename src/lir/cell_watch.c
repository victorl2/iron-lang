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
 * A note is open over a run of instructions of one block and is ended
 * (`$cell_watch_end`) before the next use of the address or the end of the
 * block. That it found the memory gone stays in it until the function ends.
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

static bool type_is_number(const Iron_Type *t) {
    return t && (iron_type_is_numeric(t) || t->kind == IRON_TYPE_BOOL ||
                 (t->kind == IRON_TYPE_ENUM && t->enu.decl && !t->enu.decl->has_payloads));
}

/* The values that stand for the place of parameter `p` or for a part of it
 * that is still read where it lies. A number read out of it is a value. */
static void mark_places(IronLIR_Func *fn, IronLIR_ValueId p, bool *place, IronLIR_ValueId count) {
    memset(place, 0, (size_t)count * sizeof(*place));
    place[p] = true;
    for (bool more = true; more;) {
        more = false;
        for (int bi = 0; bi < fn->block_count; bi++) {
            IronLIR_Block *blk = fn->blocks[bi];
            for (int ii = 0; ii < blk->instr_count; ii++) {
                IronLIR_Instr *in = blk->instrs[ii];
                /* (the slot of a receiver stands for the receiver) */
                if (in->kind == IRON_LIR_STORE && bi == 0 && in->store.value == p && in->store.ptr < count &&
                    !place[in->store.ptr]) {
                    place[in->store.ptr] = true;
                    more = true;
                }
                if (in->id == IRON_LIR_VALUE_INVALID || in->id >= count || place[in->id]) continue;
                IronLIR_ValueId of = IRON_LIR_VALUE_INVALID;
                switch ((int)in->kind) {
                case IRON_LIR_ALLOCA:    of = in->alloca.reference_param; break;
                case IRON_LIR_LOAD:      of = in->load.ptr; break;
                case IRON_LIR_GET_FIELD: of = in->field.object; break;
                case IRON_LIR_GET_INDEX: of = in->index.array; break;
                case IRON_LIR_CAST:      of = in->cast.value; break;
                case IRON_LIR_ADDR_OF:   of = in->addr_of.target; break;
                default: break;
                }
                if (of == IRON_LIR_VALUE_INVALID || of >= count || !place[of]) continue;
                if (in->kind != IRON_LIR_ALLOCA && type_is_number(in->type)) continue;
                place[in->id] = true;
                more = true;
            }
        }
    }
}

/* Whether `in` reads or writes the place, or hands its address on. */
static bool uses_place(IronLIR_Func *fn, IronLIR_Instr *in, IronLIR_ValueId p, const bool *place,
                       IronLIR_ValueId count) {
    if (in->kind == IRON_LIR_ALLOCA || in->kind == IRON_LIR_PHI) return false;
    if (in->kind == IRON_LIR_STORE && in->store.value == p) return false;
    if (ends_a_hold(glue_name(fn, in))) return false;
    IronLIR_Operands ops = iron_lir_operands(in);
    for (int i = 0; i < ops.count; i++)
        if (ops.fixed[i] != IRON_LIR_VALUE_INVALID && ops.fixed[i] < count && place[ops.fixed[i]]) return true;
    for (int i = 0; i < ops.remaining; i++)
        if (ops.tail[i] != IRON_LIR_VALUE_INVALID && ops.tail[i] < count && place[ops.tail[i]]) return true;
    return false;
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

/* Note the parameter `p` of type `t` of `fn` where that is needed. */
static bool watch_param(IronLIR_Module *module, IronLIR_Func *fn, IronLIR_ValueId p, const Iron_Type *t,
                        IronLIR_SharedChangeEntry *map) {
    IronLIR_ValueId count = (IronLIR_ValueId)arrlen(fn->value_table);
    if (p >= count) return false;
    int n = fn->block_count;
    enum { USES = 1, FREES = 2 };
    unsigned char **what = calloc((size_t)n, sizeof(*what));
    bool *place = calloc((size_t)count, sizeof(*place));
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
            if (uses_place(fn, fn->blocks[bi]->instrs[ii], p, place, count)) what[bi][ii] |= USES;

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
        bool open = false, g = gone[bi];
        int at = 0;
        for (int ii = 0; ii < had; ii++, at++) {
            IronLIR_Instr *in = blk->instrs[at];
            if (open && ((w[ii] & USES) || iron_lir_is_terminator(in->kind))) {
                put_glue(fn, blk, at, "$cell_watch_end", p, in->span);
                at += 2;
                open = false;
            }
            if ((w[ii] & USES) && g) {
                put_glue(fn, blk, at, "$cell_watch_use", p, in->span);
                at += 2;
                g = false;
            }
            if (!(w[ii] & FREES) || !(w[ii] & LATER)) continue;
            if (!open) {
                put_glue(fn, blk, at, "$cell_watch", p, in->span);
                at += 2;
                open = done = true;
            }
            g = true;
        }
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

void iron_lir_watch_cells(IronLIR_Module *module) {
    if (!module) return;
    bool unknown = false;
    const Iron_Type **types = box_types(module, &unknown);
    CellTable *tables = NULL;
    for (int fi = 0; (unknown || arrlen(types) > 0) && fi < module->func_count; fi++) {
        IronLIR_Func *fn = module->funcs[fi];
        if (fn->is_extern || fn->block_count == 0 || fn->watched_params) continue;
        for (int i = 0; i < fn->param_count && i < 64; i++) {
            if (!(i == 0 && fn->is_mut_receiver_method) && !(fn->param_is_var && fn->param_is_var[i])) continue;
            const Iron_Type *t = fn->params[i].type;
            if (t && t->kind == IRON_TYPE_PTR && i == 0 && fn->is_mut_receiver_method) t = t->ptr.pointee;
            ptrdiff_t at = 0;
            while (at < arrlen(tables) && !(tables[at].type == t || iron_type_equals(tables[at].type, t))) at++;
            if (at == arrlen(tables)) {
                CellTable made = { t, NULL, unknown };
                for (ptrdiff_t k = 0; k < arrlen(types) && !made.any; k++)
                    made.any = iron_lir_type_holds_in_place(types[k], t);
                if (made.any) made.map = iron_lir_cells_change_compute(module, t);
                arrput(tables, made);
            }
            if (tables[at].any && watch_param(module, fn, (IronLIR_ValueId)(i + 1), t, tables[at].map))
                fn->watched_params |= 1ULL << i;
        }
    }
    for (ptrdiff_t i = 0; i < arrlen(tables); i++) iron_lir_shared_change_free(tables[i].map);
    arrfree(tables);
    arrfree(types);
}
